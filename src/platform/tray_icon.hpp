#pragma once

#include "core/error.hpp"
#include "core/shell_models.hpp"

#include <windows.h>
#include <shellapi.h>

namespace peek::platform {

inline constexpr UINT kWmTrayCallback = WM_APP + 101;
inline constexpr UINT kTrayCmdToggleNative = 2001;
inline constexpr UINT kTrayCmdToggleHud = 2002;
inline constexpr UINT kTrayCmdRescan = 2003;
inline constexpr UINT kTrayCmdExit = 2004;
inline constexpr UINT kTrayCmdOpenRibbon = 2005;
inline constexpr UINT kTrayCmdToggleDock = 2006;
inline constexpr UINT kTrayCmdToggleHideTaskbar = 2010;
inline constexpr UINT kTrayCmdPanicSwitchNow = 2011;
inline constexpr UINT kTrayCmdRelaunchAdmin = 2012;

class TrayIcon {
public:
    TrayIcon() = default;
    ~TrayIcon();

    TrayIcon(const TrayIcon&) = delete;
    TrayIcon& operator=(const TrayIcon&) = delete;

    [[nodiscard]] core::Status Create(HWND owner_hwnd, bool peek_desktop_active = true) noexcept;
    void UpdateTooltip(bool peek_desktop_active) noexcept;
    void Remove() noexcept;
    void ShowContextMenu(
        HWND owner_hwnd,
        bool peek_desktop_active,
        bool hud_visible,
        bool is_admin,
        const core::ShellModulesConfig& cfg) const noexcept;

private:
    NOTIFYICONDATAW nid_{};
    bool added_{false};
};

} // namespace peek::platform
