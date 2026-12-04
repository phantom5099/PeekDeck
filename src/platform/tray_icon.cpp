#include "platform/tray_icon.hpp"

#include "platform/desktop_host.hpp"
#include "platform/win32_raii.hpp"

namespace peek::platform {

TrayIcon::~TrayIcon() {
    Remove();
}

core::Status TrayIcon::Create(HWND owner_hwnd, bool peek_desktop_active) noexcept {
    Remove();

    nid_ = {};
    nid_.cbSize = sizeof(nid_);
    nid_.hWnd = owner_hwnd;
    nid_.uID = 1;
    nid_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid_.uCallbackMessage = kWmTrayCallback;
    nid_.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(
        nid_.szTip,
        peek_desktop_active
            ? L"PeekDeck（连按三下 Esc 紧急切回安全桌面 · Alt+~ 总览）"
            : L"PeekDeck（当前：原生桌面 · 左键或 Ctrl+Alt+D 切换）");

    if (!Shell_NotifyIconW(NIM_ADD, &nid_)) {
        return std::unexpected(LastWin32Error("Shell_NotifyIconW(NIM_ADD) failed"));
    }
    added_ = true;
    return {};
}

void TrayIcon::UpdateTooltip(bool peek_desktop_active) noexcept {
    if (!added_) return;
    nid_.uFlags = NIF_TIP;
    wcscpy_s(
        nid_.szTip,
        peek_desktop_active
            ? L"PeekDeck（连按三下 Esc 紧急切回安全桌面 · Alt+~ 总览）"
            : L"PeekDeck（当前：原生桌面 · 左键或 Ctrl+Alt+D 切换）");
    Shell_NotifyIconW(NIM_MODIFY, &nid_);
}

void TrayIcon::Remove() noexcept {
    if (added_) {
        Shell_NotifyIconW(NIM_DELETE, &nid_);
        added_ = false;
    }
}

void TrayIcon::ShowContextMenu(
    HWND owner_hwnd,
    bool peek_desktop_active,
    bool hud_visible,
    bool is_admin,
    const core::ShellModulesConfig& cfg) const noexcept {
    UniqueHmenu menu(CreatePopupMenu());
    if (!menu) {
        return;
    }

    AppendMenuW(menu.get(), MF_STRING, kTrayCmdOpenRibbon, L"隔离桌面与工作流总览 (Alt+~)");
    AppendMenuW(menu.get(), MF_STRING, kTrayCmdPanicSwitchNow, L"⚡ 紧急切换至安全桌面 (连按三下 Esc / Ctrl+Alt+Space)");
    if (!is_admin) {
        AppendMenuW(menu.get(), MF_STRING, kTrayCmdRelaunchAdmin, L"🛡️ 以管理员身份重启（兼容管理员权限游戏）");
    } else {
        AppendMenuW(menu.get(), MF_STRING | MF_GRAYED, 0, L"🛡️ 当前已运行于管理员权限（反作弊零钩子模式）");
    }
    AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
    AppendMenuW(
        menu.get(),
        MF_STRING | (cfg.enable_bottom_dock ? MF_CHECKED : MF_UNCHECKED),
        kTrayCmdToggleDock,
        L"启用底部液态玻璃 Dock");
    AppendMenuW(
        menu.get(),
        MF_STRING | (cfg.auto_hide_native_taskbar ? MF_CHECKED : MF_UNCHECKED),
        kTrayCmdToggleHideTaskbar,
        L"隐藏 Windows 原生任务栏");
    AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
    AppendMenuW(
        menu.get(),
        MF_STRING,
        kTrayCmdToggleNative,
        peek_desktop_active
            ? L"切换到 Windows 原生桌面 (Ctrl+Alt+D)"
            : L"切换到 PeekDeck 桌面 (Ctrl+Alt+D)");
    AppendMenuW(menu.get(), MF_STRING, kTrayCmdRescan, L"重新扫描桌面应用");
    AppendMenuW(
        menu.get(),
        MF_STRING | (hud_visible ? MF_CHECKED : MF_UNCHECKED),
        kTrayCmdToggleHud,
        L"显示性能监控 HUD (F12)");
    AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu.get(), MF_STRING, kTrayCmdExit, L"退出 PeekDeck（恢复原生桌面）");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(owner_hwnd);
    TrackPopupMenu(menu.get(), TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, owner_hwnd, nullptr);
    PostMessageW(owner_hwnd, WM_NULL, 0, 0);
}

} // namespace peek::platform
