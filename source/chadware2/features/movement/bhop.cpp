#include "bhop.h"

#include <Windows.h>
#include <timeapi.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>

#include "../../../patterns.h"
#include "../../chadware2.h"
#include "../../config/config.h"
#include "../../globals/globals.h"
#include "../../utils/memory/patternscan/patternscan.h"
#include "../../utils/schema/schema.h"
#include "../../../cs2/entity/C_CSPlayerPawn/C_CSPlayerPawn.h"

#pragma comment(lib, "winmm.lib")

namespace
{
    constexpr std::uint32_t JUMP_PRESS = 65537;
    constexpr std::uint32_t JUMP_RELEASE = 256;
    constexpr std::uint32_t FL_ONGROUND = 1u << 0;
    constexpr std::ptrdiff_t BUTTON_STATE = 0x30;
    constexpr float GRAVITY = 800.0f;
    constexpr double JUMP_COUNT_COOLDOWN_MS = 120.0;

    struct Player
    {
        std::uint8_t* pawn = nullptr;
        bool alive = false;
        std::uint32_t flags = 0;
        float yaw = 0.0f;
        bool yawOk = false;

        float posX = 0.0f;
        float posY = 0.0f;
        float posZ = 0.0f;
        bool posOk = false;

        float velX = 0.0f;
        float velY = 0.0f;
        float velZ = 0.0f;
        bool velOk = false;

        bool physicsOk = false;
    };

    std::atomic_bool g_running{ false };
    std::atomic_bool g_shutdownRequested{ false };
    std::atomic_bool g_wasOnGround{ false };
    std::thread g_thread;

    std::uint32_t* g_jumpState = nullptr;
    unsigned long long g_nextJumpLookup = 0;
    bool g_holding = false;

    // Физика / предсказание
    float  g_prevVelZ = 0.0f;
    bool   g_havePhysicsSample = false;
    double g_lastPhysicsTime = 0.0;
    double g_physicsInterval = 15.625;

    float g_lastGroundZ = 0.0f;
    bool  g_haveGroundZ = false;

    // Уклон / ступени (по фактическому dZ/dH на земле)
    float  g_groundSlope = 0.0f;
    float  g_slopeAccumDist = 0.0f;
    float  g_slopeAccumDZ = 0.0f;
    float  g_groundPrevX = 0.0f;
    float  g_groundPrevY = 0.0f;
    float  g_groundPrevZ = 0.0f;
    bool   g_haveGroundPrev = false;

    // Данные отрыва от земли для экстраполяции
    float  g_takeoffX = 0.0f;
    float  g_takeoffY = 0.0f;
    float  g_takeoffGroundZ = 0.0f;
    float  g_takeoffSlope = 0.0f;
    bool   g_haveTakeoff = false;

    bool   g_cyclePressed = false;
    double g_cycleChangeTime = 0.0;

    // Ctrl buffer
    bool   g_ctrlBufferedPress = false;

    // Fallback скорость по дельте позиции
    float  g_prevPosX = 0.0f;
    float  g_prevPosY = 0.0f;
    double g_prevPosTime = 0.0;
    bool   g_havePrevPos = false;

    double g_groundStartTime = 0.0;
    double g_lastJumpCountTime = 0.0;
    double g_lastDistTime = 0.0;

    bool SafeCopy(void* destination, const void* source, std::size_t size)
    {
        __try { std::memcpy(destination, source, size); return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    double NowMs()
    {
        static LARGE_INTEGER frequency{};
        LARGE_INTEGER now{};
        if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&now);
        return static_cast<double>(now.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart);
    }

    bool GameFocused()
    {
        DWORD pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        return pid == GetCurrentProcessId();
    }

    using SdlGetKeyboardFocusFn = void* (*)();
    using SdlTextInputActiveFn = bool (*)(void*);
    std::atomic<SdlGetKeyboardFocusFn> g_sdlKeyboardFocus{ nullptr };
    std::atomic<SdlTextInputActiveFn>  g_sdlTextInputActive{ nullptr };
    std::atomic_bool g_sdlResolved{ false };

    bool TypingInGame()
    {
        if (!g_sdlResolved.load(std::memory_order_acquire))
        {
            if (const HMODULE sdl = GetModuleHandleW(L"SDL3.dll"))
            {
                g_sdlKeyboardFocus.store(reinterpret_cast<SdlGetKeyboardFocusFn>(GetProcAddress(sdl, "SDL_GetKeyboardFocus")));
                g_sdlTextInputActive.store(reinterpret_cast<SdlTextInputActiveFn>(GetProcAddress(sdl, "SDL_TextInputActive")));
            }
            g_sdlResolved.store(true, std::memory_order_release);
        }
        const SdlGetKeyboardFocusFn focus = g_sdlKeyboardFocus.load();
        const SdlTextInputActiveFn  active = g_sdlTextInputActive.load();
        if (!focus || !active) return false;
        void* window = focus();
        return window && active(window);
    }

    std::uint32_t GetVelocityOffset()
    {
        static std::uint32_t offset = 0;
        static bool searched = false;
        if (!searched)
        {
            searched = true;
            if (auto off = SchemaFinder::GetCached<hash_32_fnv1a_const("C_BaseEntity->m_vecAbsVelocity")>())
                offset = off;
            else if (auto off2 = SchemaFinder::GetCached<hash_32_fnv1a_const("C_CSPlayerPawn->m_vecAbsVelocity")>())
                offset = off2;
            else if (auto off3 = SchemaFinder::GetCached<hash_32_fnv1a_const("C_BaseEntity->m_vecVelocity")>())
                offset = off3;
            else if (auto off4 = SchemaFinder::GetCached<hash_32_fnv1a_const("C_CSPlayerPawn->m_vecVelocity")>())
                offset = off4;
            else if (auto off5 = SchemaFinder::GetCached<hash_32_fnv1a_const("C_BasePlayerPawn->m_vecVelocity")>())
                offset = off5;
        }
        return offset;
    }

    std::uint32_t GetOriginOffset()
    {
        static std::uint32_t offset = 0;
        static bool searched = false;
        if (!searched)
        {
            searched = true;
            if (auto off = SchemaFinder::GetCached<hash_32_fnv1a_const("C_BaseEntity->m_vecAbsOrigin")>())
                offset = off;
            else if (auto off2 = SchemaFinder::GetCached<hash_32_fnv1a_const("C_CSPlayerPawn->m_vecAbsOrigin")>())
                offset = off2;
            else if (auto off3 = SchemaFinder::GetCached<hash_32_fnv1a_const("C_BasePlayerPawn->m_vecAbsOrigin")>())
                offset = off3;
        }
        return offset;
    }

    std::uint32_t* FindButtonState(const char* wanted)
    {
        std::uint8_t* match = M::scan("client.dll", Patterns::ButtonRegistration);
        if (!match) return nullptr;

        const auto target = [](std::uint8_t* instruction) {
            return instruction + 7 + *reinterpret_cast<std::int32_t*>(instruction + 3);
            };

        std::uint8_t* nameField = target(match + 10);
        std::uint8_t* head = target(match + 22);
        std::uint8_t* nextField = target(match + 36);
        std::uint8_t* button = target(match + 43);

        const std::ptrdiff_t nameOffset = nameField - button;
        const std::ptrdiff_t nextOffset = nextField - button;
        if (nameOffset < 0 || nameOffset > 0x100 || nextOffset <= BUTTON_STATE || nextOffset > 0x400)
            return nullptr;

        std::uint8_t* node = nullptr;
        if (!SafeCopy(&node, head, sizeof(node))) return nullptr;

        for (int i = 0; node && i < 512; ++i)
        {
            const char* name = nullptr;
            char text[32]{};
            if (SafeCopy(&name, node + nameOffset, sizeof(name)) && name &&
                SafeCopy(text, name, sizeof(text) - 1) && std::strcmp(text, wanted) == 0)
                return reinterpret_cast<std::uint32_t*>(node + BUTTON_STATE);

            if (!SafeCopy(&node, node + nextOffset, sizeof(node))) break;
        }
        return nullptr;
    }

    std::uint32_t* JumpState()
    {
        if (!g_jumpState && GetTickCount64() >= g_nextJumpLookup)
        {
            g_jumpState = FindButtonState("jump");
            g_nextJumpLookup = GetTickCount64() + 5000;
        }
        return g_jumpState;
    }

    void ReleaseJump()
    {
        if (!g_holding) return;
        if (g_jumpState) *g_jumpState = JUMP_RELEASE;
        g_holding = false;
    }

    Player ReadPlayerThread()
    {
        Player p;
        std::uint8_t* pawn = nullptr;
        __try {
            if (g_ctx) pawn = reinterpret_cast<std::uint8_t*>(g_ctx->local_pawn);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { pawn = nullptr; }
        if (!pawn) return p;

        const auto healthOffset = SchemaFinder::GetCached<hash_32_fnv1a_const("C_BaseEntity->m_iHealth")>();
        const auto flagsOffset = SchemaFinder::GetCached<hash_32_fnv1a_const("C_BaseEntity->m_fFlags")>();
        std::int32_t health = 0;
        if (!healthOffset || !flagsOffset ||
            !SafeCopy(&health, pawn + healthOffset, sizeof(health)) ||
            !SafeCopy(&p.flags, pawn + flagsOffset, sizeof(p.flags)))
            return Player{};

        p.pawn = pawn;
        p.alive = health > 0;

        if (const auto anglesOffset = SchemaFinder::GetCached<hash_32_fnv1a_const("C_CSPlayerPawn->m_angEyeAngles")>())
            p.yawOk = SafeCopy(&p.yaw, pawn + anglesOffset + sizeof(float), sizeof(p.yaw)) && std::isfinite(p.yaw);

        if (const auto velOffset = GetVelocityOffset())
        {
            float vx = 0.0f, vy = 0.0f, vz = 0.0f;
            if (SafeCopy(&vx, pawn + velOffset, sizeof(vx)) &&
                SafeCopy(&vy, pawn + velOffset + sizeof(float), sizeof(vy)) &&
                SafeCopy(&vz, pawn + velOffset + sizeof(float) * 2, sizeof(vz)) &&
                std::isfinite(vx) && std::isfinite(vy) && std::isfinite(vz))
            {
                p.velX = vx;
                p.velY = vy;
                p.velZ = vz;
                p.velOk = true;
            }
        }

        if (const auto originOffset = GetOriginOffset())
        {
            float x = 0.0f, y = 0.0f, z = 0.0f;
            if (SafeCopy(&x, pawn + originOffset, sizeof(x)) &&
                SafeCopy(&y, pawn + originOffset + sizeof(float), sizeof(y)) &&
                SafeCopy(&z, pawn + originOffset + sizeof(float) * 2, sizeof(z)) &&
                std::isfinite(x) && std::isfinite(y) && std::isfinite(z))
            {
                p.posX = x;
                p.posY = y;
                p.posZ = z;
                p.posOk = true;
            }
        }

        p.physicsOk = p.velOk || p.posOk;
        return p;
    }

    void UpdatePhysicsTick(const float velZ, const double now)
    {
        if (!g_havePhysicsSample)
        {
            g_prevVelZ = velZ;
            g_lastPhysicsTime = now;
            g_havePhysicsSample = true;
            return;
        }

        if (std::fabs(velZ - g_prevVelZ) > 3.0f)
        {
            const double delta = now - g_lastPhysicsTime;
            if (delta > 3.0 && delta < 50.0)
            {
                g_physicsInterval = g_physicsInterval * 0.85 + delta * 0.15;
                g_physicsInterval = std::clamp(g_physicsInterval, 14.0, 17.5);
            }
            g_lastPhysicsTime = now;
            g_prevVelZ = velZ;
        }
    }

    void UpdateGroundSlope(const Player& p)
    {
        if (!p.posOk)
            return;

        if (!g_haveGroundPrev)
        {
            g_groundPrevX = p.posX;
            g_groundPrevY = p.posY;
            g_groundPrevZ = p.posZ;
            g_haveGroundPrev = true;
            g_slopeAccumDist = 0.0f;
            g_slopeAccumDZ = 0.0f;
            return;
        }

        const float dx = p.posX - g_groundPrevX;
        const float dy = p.posY - g_groundPrevY;
        const float dz = p.posZ - g_groundPrevZ;
        const float dH = std::sqrt(dx * dx + dy * dy);

        g_groundPrevX = p.posX;
        g_groundPrevY = p.posY;
        g_groundPrevZ = p.posZ;

        if (dH > 0.1f)
        {
            g_slopeAccumDist += dH;
            g_slopeAccumDZ += dz;

            if (g_slopeAccumDist >= 30.0f)
            {
                float slope = g_slopeAccumDZ / g_slopeAccumDist;
                slope = std::clamp(slope, -1.0f, 1.0f);
                g_groundSlope = g_groundSlope * 0.65f + slope * 0.35f;
                g_slopeAccumDist = 0.0f;
                g_slopeAccumDZ = 0.0f;
            }
        }
    }

    void ResetInternalState()
    {
        g_wasOnGround.store(false, std::memory_order_relaxed);
        g_prevPosX = 0.0f;
        g_prevPosY = 0.0f;
        g_prevPosTime = 0.0;
        g_havePrevPos = false;
        g_groundStartTime = 0.0;
        g_cyclePressed = false;
        g_cycleChangeTime = 0.0;
        g_ctrlBufferedPress = false;
        g_prevVelZ = 0.0f;
        g_havePhysicsSample = false;
        g_lastPhysicsTime = 0.0;
        g_physicsInterval = 15.625;
        g_lastGroundZ = 0.0f;
        g_haveGroundZ = false;
        g_groundSlope = 0.0f;
        g_slopeAccumDist = 0.0f;
        g_slopeAccumDZ = 0.0f;
        g_haveGroundPrev = false;
        g_haveTakeoff = false;
        g_lastJumpCountTime = 0.0;
        g_lastDistTime = 0.0;
    }

    void RunBhop(const Player& p)
    {
        const double now = NowMs();

        const bool ctrlJump = Bhop::ctrlJumpEnabled.load(std::memory_order_relaxed) &&
            (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;

        const bool jumpKeyHeld =
            (GetAsyncKeyState(VK_SPACE) & 0x8000) != 0 || ctrlJump;

        const bool bhopOn = Bhop::bhopEnabled.load(std::memory_order_relaxed);
        const bool hudOn = Bhop::showSpeedHud.load(std::memory_order_relaxed);
        const bool wanted = bhopOn && p.alive && GameFocused() && !TypingInGame() && jumpKeyHeld;

        if (p.velOk && p.velZ != 0.0f)
            UpdatePhysicsTick(p.velZ, now);

        float horizSpeed = 0.0f;
        if (p.velOk)
            horizSpeed = std::sqrt(p.velX * p.velX + p.velY * p.velY);

        if (p.posOk)
        {
            if (g_havePrevPos)
            {
                const double dt = (now - g_prevPosTime) / 1000.0;
                if (dt > 0.0005 && dt < 0.25)
                {
                    const float dx = p.posX - g_prevPosX;
                    const float dy = p.posY - g_prevPosY;
                    const float posSpeed = std::sqrt(dx * dx + dy * dy) / static_cast<float>(dt);

                    if ((!p.velOk || horizSpeed < 1.0f) && posSpeed > 5.0f)
                        horizSpeed = posSpeed;
                }
            }
            g_prevPosX = p.posX;
            g_prevPosY = p.posY;
            g_prevPosTime = now;
            g_havePrevPos = true;
        }

        const bool focusedAndAlive = p.alive && GameFocused() && !TypingInGame();

        if (focusedAndAlive && (bhopOn || hudOn))
            Bhop::currentSpeed.store(horizSpeed, std::memory_order_relaxed);
        else if (!focusedAndAlive)
            Bhop::currentSpeed.store(0.0f, std::memory_order_relaxed);

        if (bhopOn && focusedAndAlive)
        {
            const bool onGround = (p.flags & FL_ONGROUND) != 0;

            if (onGround)
            {
                if (g_groundStartTime == 0.0)
                    g_groundStartTime = now;
                else if (now - g_groundStartTime > 150.0)
                    Bhop::jumpStreak.store(0, std::memory_order_relaxed);
            }
            else
            {
                g_groundStartTime = 0.0;
            }

            float prevMax = Bhop::maxSpeed.load(std::memory_order_relaxed);
            while (horizSpeed > prevMax && !Bhop::maxSpeed.compare_exchange_weak(prevMax, horizSpeed))
            {
            }

            if (g_lastDistTime > 0.0)
            {
                const double dt = (now - g_lastDistTime) / 1000.0;
                if (dt > 0.0 && dt < 0.25)
                    Bhop::distanceTraveled.fetch_add(horizSpeed * static_cast<float>(dt), std::memory_order_relaxed);
            }
            g_lastDistTime = now;
        }
        else
        {
            g_groundStartTime = 0.0;
        }

        std::uint32_t* state = JumpState();

        if (!wanted || !state)
        {
            ReleaseJump();
            g_cyclePressed = false;
            g_cycleChangeTime = 0.0;
            g_ctrlBufferedPress = false;
            g_haveGroundPrev = false;
            return;
        }

        g_holding = true;

        const bool onGround = (p.flags & FL_ONGROUND) != 0;

        if (onGround)
        {
            UpdateGroundSlope(p);

            // На ровной земле (velZ ~ 0) обнуляем накопленный уклон,
            // чтобы он не портил предсказание после рамп.
            if (p.velOk && horizSpeed > 30.0f && std::fabs(p.velZ) < 10.0f)
                g_groundSlope = 0.0f;

            if (p.posOk)
            {
                bool updateGroundZ = true;
                if (p.velOk && std::fabs(p.velZ) >= 150.0f)
                {
                    if (g_haveGroundZ && std::fabs(p.posZ - g_lastGroundZ) > 3.0f)
                        updateGroundZ = false;
                }

                if (updateGroundZ)
                {
                    g_lastGroundZ = p.posZ;
                    g_haveGroundZ = true;
                }
            }

            g_wasOnGround.store(true, std::memory_order_relaxed);
            g_cyclePressed = false;
            g_cycleChangeTime = 0.0;
            g_ctrlBufferedPress = false;

            *state = JUMP_PRESS;
            return;
        }

        // --- В ВОЗДУХЕ ---
        bool jumpedThisTick = false;
        if (g_wasOnGround.exchange(false, std::memory_order_relaxed))
            jumpedThisTick = true;

        if (jumpedThisTick)
        {
            g_takeoffX = g_haveGroundPrev ? g_groundPrevX : p.posX;
            g_takeoffY = g_haveGroundPrev ? g_groundPrevY : p.posY;

            float takeoffZ = 0.0f;
            if (g_haveGroundZ)
                takeoffZ = g_lastGroundZ;
            else if (g_haveGroundPrev)
                takeoffZ = g_groundPrevZ;
            else if (p.posOk)
                takeoffZ = p.posZ;

            g_takeoffGroundZ = takeoffZ;
            g_takeoffSlope = g_groundSlope;
            g_haveTakeoff = true;

            g_haveGroundPrev = false;

            if (now - g_lastJumpCountTime >= JUMP_COUNT_COOLDOWN_MS)
            {
                g_lastJumpCountTime = now;
                Bhop::jumpCount.fetch_add(1, std::memory_order_relaxed);
                Bhop::lastJumpSpeed.store(horizSpeed, std::memory_order_relaxed);

                const int streak = Bhop::jumpStreak.fetch_add(1, std::memory_order_relaxed) + 1;
                if (streak > Bhop::bestStreak.load(std::memory_order_relaxed))
                    Bhop::bestStreak.store(streak, std::memory_order_relaxed);
            }
        }

        float predGroundZ = g_lastGroundZ;
        if (g_haveTakeoff && p.posOk)
        {
            const float dx = p.posX - g_takeoffX;
            const float dy = p.posY - g_takeoffY;
            const float airDist = std::min(std::sqrt(dx * dx + dy * dy), 350.0f);
            const float slopeDelta = std::clamp(g_takeoffSlope * airDist, -200.0f, 200.0f);
            predGroundZ = g_takeoffGroundZ + slopeDelta;
        }

        float timeToLandMs = -1.0f;
        if (p.velOk && p.posOk && p.velZ < -20.0f)
        {
            const float distToGround = p.posZ - predGroundZ;

            if (distToGround <= 4.0f)
            {
                timeToLandMs = 0.0f;
            }
            else if (distToGround < 500.0f)
            {
                const float disc = p.velZ * p.velZ + 2.0f * GRAVITY * distToGround;

                if (disc >= 0.0f)
                {
                    const float b = -p.velZ;
                    const float t = (b + std::sqrt(disc)) / GRAVITY;
                    if (t > 0.0f && t < 0.5f)
                        timeToLandMs = t * 1000.0f;
                }
            }
        }

        if (ctrlJump)
        {
            if (timeToLandMs >= 0.0f && timeToLandMs <= g_physicsInterval * 2.5)
            {
                if (!g_ctrlBufferedPress)
                {
                    g_ctrlBufferedPress = true;
                    g_cycleChangeTime = now;
                }
                *state = JUMP_PRESS;
                return;
            }

            if (g_ctrlBufferedPress && (timeToLandMs < 0.0f || timeToLandMs > g_physicsInterval * 3.5))
            {
                g_ctrlBufferedPress = false;
                *state = JUMP_RELEASE;
                return;
            }
        }
        else
        {
            g_ctrlBufferedPress = false;
        }

        bool shouldPressNow = false;
        bool shouldCycle = false;

        // Окно "PRESS" сужено до 1 тика: на ровной предсказание точное,
        // поэтому ставим PRESS ровно перед тиком приземления, а не за 20 мс.
        if (timeToLandMs >= 0.0f && timeToLandMs <= g_physicsInterval * 1.0f)
        {
            shouldPressNow = true;
        }
        else if (timeToLandMs >= 0.0f && timeToLandMs <= g_physicsInterval * 5.5f)
        {
            shouldCycle = true;
        }
        else if (p.posOk && p.posZ < predGroundZ - 5.5f)
        {
            shouldCycle = true;
        }

        if (shouldPressNow)
        {
            if (!g_cyclePressed)
            {
                g_cyclePressed = true;
                g_cycleChangeTime = now;
            }
            *state = JUMP_PRESS;
        }
        else if (shouldCycle)
        {
            const double phase = g_cyclePressed ? 1.0 : 0.5;
            if (now - g_cycleChangeTime >= g_physicsInterval * phase)
            {
                g_cyclePressed = !g_cyclePressed;
                g_cycleChangeTime = now;
            }
            *state = g_cyclePressed ? JUMP_PRESS : JUMP_RELEASE;
        }
        else
        {
            *state = JUMP_RELEASE;
            if (g_cyclePressed && now - g_cycleChangeTime >= g_physicsInterval * 0.5)
            {
                g_cyclePressed = false;
                g_cycleChangeTime = now;
            }
        }
    }

    void ThreadMain()
    {
        timeBeginPeriod(1);
        while (!g_shutdownRequested.load(std::memory_order_acquire))
        {
            const Player player = ReadPlayerThread();
            RunBhop(player);
            Sleep(1);
        }
        ReleaseJump();
        timeEndPeriod(1);
    }
}

namespace Bhop
{
    void ResetStats()
    {
        currentSpeed.store(0.0f);
        maxSpeed.store(0.0f);
        lastJumpSpeed.store(0.0f);
        distanceTraveled.store(0.0f);
        jumpCount.store(0);
        jumpStreak.store(0);
        bestStreak.store(0);
        ResetInternalState();
    }

    void UpdateStats(float speed, bool jumpedThisTick)
    {
        if (!bhopEnabled.load())
            return;

        currentSpeed.store(speed, std::memory_order_relaxed);

        float prev = maxSpeed.load(std::memory_order_relaxed);
        while (speed > prev && !maxSpeed.compare_exchange_weak(prev, speed))
        {
        }

        (void)jumpedThisTick;
    }
}

void Bhop::Initialize()
{
    if (g_running.exchange(true, std::memory_order_acq_rel)) return;
    g_shutdownRequested.store(false, std::memory_order_release);
    g_thread = std::thread(ThreadMain);
}

void Bhop::Shutdown()
{
    g_shutdownRequested.store(true, std::memory_order_release);
    if (g_thread.joinable()) g_thread.join();
    g_running.store(false, std::memory_order_release);
}