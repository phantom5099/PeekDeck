#pragma once

#include "core/shell_models.hpp"

#include <windows.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace peek::platform {

struct SystemTelemetrySnapshot {
    float cpu_percent{0.0f};
    float ram_percent{0.0f};
    int battery_percent{-1}; // -1 when desktop / no battery
    bool battery_charging{false};
    int battery_life_minutes{-1}; // -1 when unknown or charging
    bool wifi_connected{false};
    std::string wifi_ssid_utf8;
    float master_volume{0.5f}; // 0.0 .. 1.0
    bool master_muted{false};
    float brightness{0.8f}; // 0.0 .. 1.0
    bool brightness_supported{false};
    std::string time_hhmm;
    std::string time_hhmmss;
    std::string short_date;
    std::string date_chinese;
    int year{2026};
    int month{1};
    int day{1};
};

struct MediaSessionSnapshot {
    bool has_session{false};
    bool is_playing{false};
    std::string title_utf8;
    std::string artist_utf8;
};

class SystemControls {
public:
    static SystemTelemetrySnapshot QueryTelemetry() noexcept;

    static void SetMasterVolume(float volume_0_to_1) noexcept;
    static void AdjustMasterVolume(float delta) noexcept;
    static void ToggleMasterMute() noexcept;

    static void SetMonitorBrightness(float brightness_0_to_1) noexcept;

    static MediaSessionSnapshot QueryMediaSession() noexcept;
    static void MediaPlayPause() noexcept;
    static void MediaNextTrack() noexcept;
    static void MediaPrevTrack() noexcept;

    // Safe native Windows taskbar visibility control with guaranteed fail-safe restore.
    static void SetNativeTaskbarHidden(bool hidden) noexcept;
    static void MaintainHiddenTaskbarWorkArea() noexcept;
    [[nodiscard]] static bool IsNativeTaskbarHidden() noexcept;
    static void RestoreNativeTaskbarFailSafe() noexcept;

    // Native Windows system-level actions for the bottom-right T1 System Command Flyout
    static void LockScreen() noexcept;
    static void SleepSystem() noexcept;
    static void RestartSystem() noexcept;
    static void ShutdownSystem() noexcept;
    static void OpenTaskManager() noexcept;
    static void TriggerScreenSnip() noexcept;
    static void OpenNativeWifiFlyout() noexcept;
    static void OpenNativeQuickSettings() noexcept;
    static void OpenNativeNotifications() noexcept;

    // Reads user's real pinned Windows taskbar apps as initial Dock favorites
    [[nodiscard]] static std::vector<core::DockPinnedApp> DiscoverWindowsPinnedTaskbarApps();

    // App data helper for shell_config.json / dock_pins.json
    [[nodiscard]] static std::string GetAppDataFileUtf8(std::string_view filename);
};

} // namespace peek::platform
