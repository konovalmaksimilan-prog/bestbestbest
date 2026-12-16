#pragma once

#include <atomic>
#include <cstdint>

namespace Bhop
{
    // Конфиг-переменные
    inline std::atomic<bool> bhopEnabled{ false };
    inline std::atomic<bool> ctrlJumpEnabled{ false };
    inline std::atomic<bool> autoStrafeEnabled{ false }; // для совместимости конфигов

    // UI: показывать текущую скорость при закрытом меню
    inline std::atomic<bool> showSpeedHud{ false };

    // Статистика
    inline std::atomic<float> currentSpeed{ 0.0f };
    inline std::atomic<float> maxSpeed{ 0.0f };
    inline std::atomic<float> lastJumpSpeed{ 0.0f };
    inline std::atomic<float> distanceTraveled{ 0.0f };
    inline std::atomic<int> jumpCount{ 0 };
    inline std::atomic<int> jumpStreak{ 0 };
    inline std::atomic<int> bestStreak{ 0 };

    void Initialize();
    void Shutdown();
    void ResetStats();
    void UpdateStats(float currentSpeed, bool jumpedThisTick);
}