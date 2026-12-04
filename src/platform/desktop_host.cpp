#include "platform/desktop_host.hpp"

#include "core/log.hpp"
#include "platform/win32_raii.hpp"

#include <knownfolders.h>
#include <shlobj.h>

#include <atomic>
#include <filesystem>
#include <format>
#include <fstream>

namespace peek::platform {

namespace {

std::atomic<HWND> g_hidden_def_view{nullptr};

std::filesystem::path GetNativeIconsBackupPath() {
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw)) && raw != nullptr) {
        UniqueCoTaskMem<wchar_t> guard(raw);
        std::filesystem::path dir = std::filesystem::path(raw) / L"PeekDeck";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir / L"native_icons_hidden.bak";
    }
    return L"native_icons_hidden.bak";
}

HWND FindShellDefViewReadOnly() noexcept {
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (progman != nullptr) {
        if (HWND direct = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr); direct != nullptr) {
            return direct;
        }
    }
    DesktopWindowRefs refs{};
    EnumWindows(
        [](HWND top_hwnd, LPARAM lp) -> BOOL {
            auto* r = reinterpret_cast<DesktopWindowRefs*>(lp);
            if (HWND dv = FindWindowExW(top_hwnd, nullptr, L"SHELLDLL_DefView", nullptr); dv != nullptr) {
                r->shell_def_view = dv;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&refs));
    return refs.shell_def_view;
}

BOOL CALLBACK FindWorkerWCallback(HWND top_hwnd, LPARAM lparam) noexcept {
    auto* refs = reinterpret_cast<DesktopWindowRefs*>(lparam);
    HWND def_view = FindWindowExW(top_hwnd, nullptr, L"SHELLDLL_DefView", nullptr);
    if (def_view != nullptr) {
        refs->shell_def_view = def_view;
        refs->wallpaper_workerw = FindWindowExW(nullptr, top_hwnd, L"WorkerW", nullptr);
        return FALSE;
    }
    return TRUE;
}

} // namespace

DesktopHost::~DesktopHost() {
    RestoreNativeIconsFailSafe();
}

DesktopWindowRefs DesktopHost::DiscoverDesktopWindows() const noexcept {
    DesktopWindowRefs refs{};
    refs.progman = FindWindowW(L"Progman", nullptr);
    if (refs.progman == nullptr) {
        return refs;
    }

    // Trigger Windows to spawn/ensure the desktop WorkerW layer.
    DWORD_PTR result = 0;
    SendMessageTimeoutW(
        refs.progman,
        0x052C,
        0x0D,
        0x01,
        SMTO_NORMAL,
        1000,
        &result);

    // Win11 24H2 / 25H2 hierarchy: SHELLDLL_DefView and WorkerW are direct children of Progman.
    HWND direct_def_view = FindWindowExW(refs.progman, nullptr, L"SHELLDLL_DefView", nullptr);
    HWND direct_workerw = FindWindowExW(refs.progman, nullptr, L"WorkerW", nullptr);
    if (direct_def_view != nullptr && direct_workerw != nullptr) {
        refs.shell_def_view = direct_def_view;
        refs.wallpaper_workerw = direct_workerw;
        refs.is_win11_progman_layout = true;
        return refs;
    }

    // Legacy Win10 / Win11 23H2 hierarchy: SHELLDLL_DefView under top-level WorkerW.
    EnumWindows(FindWorkerWCallback, reinterpret_cast<LPARAM>(&refs));
    if (refs.shell_def_view == nullptr && direct_def_view != nullptr) {
        refs.shell_def_view = direct_def_view;
        refs.is_win11_progman_layout = true;
    }
    return refs;
}

core::Result<DesktopAttachMode> DesktopHost::AttachToDesktop(
    HWND host_hwnd,
    bool hide_native_icons) noexcept {
    if (host_hwnd == nullptr || !IsWindow(host_hwnd)) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::InvalidArgument,
            "Invalid host_hwnd passed to AttachToDesktop"));
    }

    refs_ = DiscoverDesktopWindows();
    const core::PxRect work = GetPrimaryWorkAreaPx();

    if (refs_.progman != nullptr && refs_.is_win11_progman_layout) {
        // Win11 24H2/25H2: Attach as child of Progman, sitting above wallpaper WorkerW.
        const LONG_PTR style = GetWindowLongPtrW(host_hwnd, GWL_STYLE);
        SetWindowLongPtrW(host_hwnd, GWL_STYLE, (style & ~WS_POPUP) | WS_CHILD);
        SetParent(host_hwnd, refs_.progman);

        HWND insert_after = refs_.shell_def_view != nullptr ? refs_.shell_def_view : HWND_TOP;
        SetWindowPos(
            host_hwnd,
            insert_after,
            work.x,
            work.y,
            work.width,
            work.height,
            SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW);

        attach_mode_ = DesktopAttachMode::Win11ProgmanChild;
        core::LogInfo("Attached DesktopHost in Win11 24H2/25H2 Progman child mode.");
    } else if (refs_.wallpaper_workerw != nullptr) {
        // Legacy Win10/23H2 WorkerW child mode.
        const LONG_PTR style = GetWindowLongPtrW(host_hwnd, GWL_STYLE);
        SetWindowLongPtrW(host_hwnd, GWL_STYLE, (style & ~WS_POPUP) | WS_CHILD);
        SetParent(host_hwnd, refs_.wallpaper_workerw);
        SetWindowPos(
            host_hwnd,
            HWND_TOP,
            work.x,
            work.y,
            work.width,
            work.height,
            SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW);

        attach_mode_ = DesktopAttachMode::LegacyWorkerWChild;
        core::LogInfo("Attached DesktopHost in legacy WorkerW child mode.");
    } else {
        // Headless/restricted desktop fallback: stay at HWND_BOTTOM without crashing.
        SetWindowPos(
            host_hwnd,
            HWND_BOTTOM,
            work.x,
            work.y,
            work.width,
            work.height,
            SWP_NOACTIVATE | SWP_SHOWWINDOW);
        attach_mode_ = DesktopAttachMode::FallbackBottommost;
        core::LogWarn("Progman/WorkerW unavailable; using FallbackBottommost desktop mode.");
    }

    if (hide_native_icons && refs_.shell_def_view != nullptr) {
        SetNativeIconsHidden(true);
    }

    return attach_mode_;
}

void DesktopHost::SetNativeIconsHidden(bool hidden) noexcept {
    if (refs_.shell_def_view == nullptr || !IsWindow(refs_.shell_def_view)) {
        refs_ = DiscoverDesktopWindows();
    }
    if (refs_.shell_def_view == nullptr) {
        return;
    }

    if (hidden) {
        {
            std::ofstream out(GetNativeIconsBackupPath(), std::ios::out | std::ios::trunc);
            if (out) {
                out << 1 << '\n';
            }
        }
        ShowWindow(refs_.shell_def_view, SW_HIDE);
        g_hidden_def_view.store(refs_.shell_def_view, std::memory_order_release);
        native_icons_hidden_ = true;
        core::LogInfo("Native SHELLDLL_DefView icons hidden.");
    } else {
        ShowWindow(refs_.shell_def_view, SW_SHOW);
        g_hidden_def_view.store(nullptr, std::memory_order_release);
        native_icons_hidden_ = false;
        std::error_code ec;
        std::filesystem::remove(GetNativeIconsBackupPath(), ec);
        core::LogInfo("Native SHELLDLL_DefView icons restored.");
    }
}

void DesktopHost::RestoreNativeIconsFailSafe() noexcept {
    HWND def_view = g_hidden_def_view.exchange(nullptr, std::memory_order_acq_rel);
    if (def_view != nullptr && IsWindow(def_view)) {
        ShowWindow(def_view, SW_SHOW);
        std::error_code ec;
        std::filesystem::remove(GetNativeIconsBackupPath(), ec);
    }
}

void DesktopHost::RecoverStaleNativeIconsOnStartup() noexcept {
    if (FindWindowW(L"Progman", nullptr) == nullptr) {
        return;
    }
    std::error_code ec;
    const auto bak = GetNativeIconsBackupPath();
    if (!std::filesystem::exists(bak, ec)) {
        return;
    }
    if (HWND def_view = FindShellDefViewReadOnly(); def_view != nullptr && IsWindow(def_view)) {
        ShowWindow(def_view, SW_SHOW);
    }
    std::filesystem::remove(bak, ec);
}

core::PxRect DesktopHost::GetPrimaryMonitorRectPx() noexcept {
    const HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi)) {
        return {
            mi.rcMonitor.left,
            mi.rcMonitor.top,
            mi.rcMonitor.right - mi.rcMonitor.left,
            mi.rcMonitor.bottom - mi.rcMonitor.top,
        };
    }
    return {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
}

core::PxRect DesktopHost::GetPrimaryWorkAreaPx() noexcept {
    const HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi)) {
        return {
            mi.rcWork.left,
            mi.rcWork.top,
            mi.rcWork.right - mi.rcWork.left,
            mi.rcWork.bottom - mi.rcWork.top,
        };
    }
    RECT r{};
    if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &r, 0)) {
        return {r.left, r.top, r.right - r.left, r.bottom - r.top};
    }
    return GetPrimaryMonitorRectPx();
}

float DesktopHost::GetWindowDpiScale(HWND hwnd) noexcept {
    const UINT dpi = hwnd != nullptr ? GetDpiForWindow(hwnd) : 96U;
    return dpi > 0U ? static_cast<float>(dpi) / 96.0f : 1.0f;
}

UINT DesktopHost::TaskbarCreatedMessage() noexcept {
    static const UINT msg = RegisterWindowMessageW(L"TaskbarCreated");
    return msg;
}

} // namespace peek::platform
