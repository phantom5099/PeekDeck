#pragma once

#include "core/error.hpp"
#include "core/types.hpp"

#include <windows.h>

#include <cstdint>

namespace peek::platform {

enum class DesktopAttachMode : std::uint8_t {
    NotAttached = 0,
    Win11ProgmanChild,
    LegacyWorkerWChild,
    FallbackBottommost,
};

struct DesktopWindowRefs {
    HWND progman{nullptr};
    HWND shell_def_view{nullptr};
    HWND wallpaper_workerw{nullptr};
    bool is_win11_progman_layout{false};
};

class DesktopHost {
public:
    DesktopHost() = default;
    ~DesktopHost();

    DesktopHost(const DesktopHost&) = delete;
    DesktopHost& operator=(const DesktopHost&) = delete;

    [[nodiscard]] DesktopWindowRefs DiscoverDesktopWindows() const noexcept;

    [[nodiscard]] core::Result<DesktopAttachMode> AttachToDesktop(
        HWND host_hwnd,
        bool hide_native_icons) noexcept;

    void SetNativeIconsHidden(bool hidden) noexcept;
    [[nodiscard]] bool AreNativeIconsHidden() const noexcept { return native_icons_hidden_; }
    [[nodiscard]] DesktopAttachMode AttachMode() const noexcept { return attach_mode_; }

    // Safe to call from crash handler / atexit / destructor.
    static void RestoreNativeIconsFailSafe() noexcept;
    static void RecoverStaleNativeIconsOnStartup() noexcept;

    [[nodiscard]] static core::PxRect GetPrimaryMonitorRectPx() noexcept;
    [[nodiscard]] static core::PxRect GetPrimaryWorkAreaPx() noexcept;
    [[nodiscard]] static float GetWindowDpiScale(HWND hwnd) noexcept;
    [[nodiscard]] static UINT TaskbarCreatedMessage() noexcept;

private:
    DesktopWindowRefs refs_{};
    DesktopAttachMode attach_mode_{DesktopAttachMode::NotAttached};
    bool native_icons_hidden_{false};
};

} // namespace peek::platform
