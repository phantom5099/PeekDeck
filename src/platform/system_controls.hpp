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

struct BackgroundTrayApp {
    DWORD pid{0};
    HWND hwnd{nullptr};
    std::string name_utf8;
    std::string exe_path_utf8;
    bool is_background_only{false}; // true when app is minimized/hidden to tray with no visible window
};

struct InputMethodSnapshot {
    bool has_mode_badge{true};
    std::string mode_badge_utf8{"中"};
    std::string lang_line1_utf8{"拼"};
    std::string lang_line2_utf8;
    bool is_native_conversion{true};

    bool operator==(const InputMethodSnapshot&) const = default;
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

    // Safe native Windows taskbar visibility control with guaranteed fail-safe restore
    // (NEVER modifies Windows' persistent `ABS_AUTOHIDE` user setting!).
    static void SetNativeTaskbarHidden(bool hidden) noexcept;
    static void MaintainHiddenTaskbarWorkArea() noexcept;
    static void SyncHiddenTaskbarAfterOverflow() noexcept;
    [[nodiscard]] static bool IsNativeTaskbarHidden() noexcept;
    static void RestoreNativeTaskbarFailSafe() noexcept;
    static void RecoverStaleTaskbarOnStartup() noexcept;

    // Native Windows 11 System Tray Overflow (^) + Background Tray Apps management
    static bool ToggleNativeTrayOverflow() noexcept;
    [[nodiscard]] static bool IsNativeTrayOverflowOpen() noexcept;
    [[nodiscard]] static std::vector<BackgroundTrayApp> QueryBackgroundTrayApps();
    static void WakeBackgroundApp(const BackgroundTrayApp& app) noexcept;
    static void CloseBackgroundApp(const BackgroundTrayApp& app, bool force_terminate = false) noexcept;
    static void OpenTaskbarSettings() noexcept;

    // Native Windows system-level actions for the bottom-right T1 System Command Flyout
    static void DismissNativeShellFlyouts() noexcept;
    [[nodiscard]] static bool IsNativeShellFlyoutOpen() noexcept;
    [[nodiscard]] static InputMethodSnapshot QueryActiveInputMethod(DWORD ignore_pid) noexcept;
    static void SwitchInputLanguageOverlay() noexcept;
    static void ToggleImeConversionMode(DWORD ignore_pid) noexcept;
    static void OpenImeSettings(DWORD ignore_pid) noexcept;
    static void LockScreen() noexcept;
    static void SleepSystem() noexcept;
    static void RestartSystem() noexcept;
    static void ShutdownSystem() noexcept;
    static void OpenTaskManager() noexcept;
    static void TriggerScreenSnip() noexcept;
    static void OpenNativeWifiFlyout() noexcept;
    static void OpenNativeQuickSettings() noexcept;
    static void OpenNativeNotifications() noexcept;
    static void OpenNativeStartMenu() noexcept;
    static void OpenNativePowerUserMenu() noexcept;

    // Reads user's real pinned Windows taskbar apps as initial Dock favorites
    [[nodiscard]] static std::vector<core::DockPinnedApp> DiscoverWindowsPinnedTaskbarApps();

    // Per-process stealth audio session muter for Isolated Desktops & Panic Switch:
    // Mutes ONLY processes owning `outgoing_space_hwnds` (leaving master volume icon untouched!)
    // and automatically unmutes processes returning to focus in `incoming_space_hwnds`.
    static void ApplySpaceAudioIsolation(
        const std::vector<HWND>& outgoing_space_hwnds,
        const std::vector<HWND>& incoming_space_hwnds) noexcept;
    static void RestoreMutedProcessesFailSafe() noexcept;

    // Zero-SendInput Start Menu dismissal (anti-cheat clean) + Administrator elevation helpers
    static void DismissStartMenuZeroInjection(HWND fallback_focus_hwnd) noexcept;
    [[nodiscard]] static bool IsRunningAsAdministrator() noexcept;
    static bool RelaunchAsAdministrator(HWND main_hwnd) noexcept;

    // App data helper for shell_config.json / dock_pins.json
    [[nodiscard]] static std::string GetAppDataFileUtf8(std::string_view filename);
};

} // namespace peek::platform
