#include "platform/window_tracker.hpp"

#include "platform/desktop_host.hpp"
#include "platform/encoding.hpp"

#include <dwmapi.h>
#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>

namespace peek::platform {

namespace {

bool IsSystemShellClass(const std::wstring& cls) noexcept {
    return cls == L"Progman" ||
           cls == L"WorkerW" ||
           cls == L"Shell_TrayWnd" ||
           cls == L"Shell_SecondaryTrayWnd" ||
           cls == L"Windows.UI.Core.CoreWindow" ||
           cls == L"ApplicationManager_ImmersiveShellWindow" ||
           cls == L"MultitaskingViewFrame" ||
           cls == L"TaskListThumbnailWnd";
}

bool IsWindowCloaked(HWND hwnd) noexcept {
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))) {
        return cloaked != 0;
    }
    return false;
}

bool IsUserAltTabWindow(HWND hwnd, DWORD exclude_pid) noexcept {
    if (hwnd == nullptr || !IsWindowVisible(hwnd)) {
        return false;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == exclude_pid) {
        return false;
    }

    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) != 0 && (ex & WS_EX_APPWINDOW) == 0) {
        return false;
    }
    if ((ex & WS_EX_NOACTIVATE) != 0 && (ex & WS_EX_APPWINDOW) == 0) {
        return false;
    }

    if (IsWindowCloaked(hwnd)) {
        return false;
    }

    // Walk owner chain the same way Windows Alt+Tab does
    HWND walk = GetAncestor(hwnd, GA_ROOTOWNER);
    HWND last_popup = nullptr;
    while (walk != nullptr) {
        last_popup = GetLastActivePopup(walk);
        if (last_popup == walk || IsWindowVisible(last_popup)) {
            break;
        }
        walk = last_popup;
    }
    if (last_popup != nullptr && last_popup != hwnd && (ex & WS_EX_APPWINDOW) == 0) {
        return false;
    }

    wchar_t class_buf[128]{};
    const int clen = GetClassNameW(hwnd, class_buf, static_cast<int>(std::size(class_buf)));
    if (clen > 0 && IsSystemShellClass(std::wstring(class_buf, static_cast<std::size_t>(clen)))) {
        return false;
    }

    const int title_len = GetWindowTextLengthW(hwnd);
    if (title_len <= 0) {
        return false;
    }

    if (!IsIconic(hwnd)) {
        RECT rc{};
        if (!GetWindowRect(hwnd, &rc) || (rc.right - rc.left) < 40 || (rc.bottom - rc.top) < 30) {
            return false;
        }
    }

    return true;
}

std::wstring QueryExePathForPid(DWORD pid) {
    UniqueHandle proc(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!proc) {
        return {};
    }
    wchar_t buf[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(buf));
    if (QueryFullProcessImageNameW(proc.get(), 0, buf, &len) && len > 0) {
        return std::wstring(buf, len);
    }
    return {};
}

UniqueHbitmap RenderHiconToDib32(HICON icon, int size_px) noexcept {
    if (icon == nullptr || size_px <= 0) {
        return {};
    }
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = size_px;
    bmi.bmiHeader.biHeight = -size_px;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC screen_dc = GetDC(nullptr);
    HBITMAP dib = CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dib != nullptr && bits != nullptr) {
        std::memset(bits, 0, static_cast<std::size_t>(size_px) * static_cast<std::size_t>(size_px) * 4U);
        HDC mem_dc = CreateCompatibleDC(screen_dc);
        HGDIOBJ old_obj = SelectObject(mem_dc, dib);
        DrawIconEx(mem_dc, 0, 0, icon, size_px, size_px, 0, nullptr, DI_NORMAL);
        SelectObject(mem_dc, old_obj);
        DeleteDC(mem_dc);
        ReleaseDC(nullptr, screen_dc);
        return UniqueHbitmap(dib);
    }
    if (dib != nullptr) DeleteObject(dib);
    ReleaseDC(nullptr, screen_dc);
    return {};
}

RECT GetVisualBounds(HWND hwnd) noexcept {
    RECT rc{};
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc))) &&
        (rc.right > rc.left) && (rc.bottom > rc.top)) {
        return rc;
    }
    GetWindowRect(hwnd, &rc);
    return rc;
}

} // namespace

std::vector<TrackedWindow> WindowTracker::EnumerateUserWindows(DWORD exclude_pid) {
    struct EnumCtx {
        DWORD exclude_pid;
        HWND fg_hwnd;
        std::vector<TrackedWindow> out;
    } ctx{exclude_pid, GetForegroundWindow(), {}};

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lp);
            if (!IsUserAltTabWindow(hwnd, c->exclude_pid)) {
                return TRUE;
            }

            const int title_len = GetWindowTextLengthW(hwnd);
            std::wstring title_w(static_cast<std::size_t>(title_len) + 1U, L'\0');
            const int copied = GetWindowTextW(hwnd, title_w.data(), title_len + 1);
            if (copied <= 0) {
                return TRUE;
            }
            title_w.resize(static_cast<std::size_t>(copied));

            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            const std::wstring exe_w = QueryExePathForPid(pid);
            std::wstring proc_stem_w;
            if (!exe_w.empty()) {
                proc_stem_w = std::filesystem::path(exe_w).stem().wstring();
            }

            const bool iconic = IsIconic(hwnd) != FALSE;
            const bool zoomed = IsZoomed(hwnd) != FALSE;
            const bool topmost = (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;

            float aspect = 1.6f;
            if (iconic) {
                WINDOWPLACEMENT wp{};
                wp.length = sizeof(wp);
                if (GetWindowPlacement(hwnd, &wp)) {
                    const int w = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
                    const int h = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
                    if (w > 20 && h > 20) {
                        aspect = std::clamp(static_cast<float>(w) / static_cast<float>(h), 0.7f, 2.3f);
                    }
                }
            } else {
                const RECT rc = GetVisualBounds(hwnd);
                const int w = rc.right - rc.left;
                const int h = rc.bottom - rc.top;
                if (w > 20 && h > 20) {
                    aspect = std::clamp(static_cast<float>(w) / static_cast<float>(h), 0.7f, 2.3f);
                }
            }

            TrackedWindow tw{};
            tw.hwnd = hwnd;
            tw.title_utf8 = WideToUtf8(title_w);
            tw.process_name_utf8 = WideToUtf8(proc_stem_w);
            tw.exe_path_utf8 = WideToUtf8(exe_w);
            tw.is_minimized = iconic;
            tw.is_maximized = zoomed;
            tw.is_topmost = topmost;
            tw.is_active = (hwnd == c->fg_hwnd);
            tw.aspect_ratio = aspect;
            c->out.push_back(std::move(tw));
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    return ctx.out;
}

UniqueHbitmap WindowTracker::ExtractWindowIconBitmap(
    HWND hwnd,
    const std::string& exe_path_utf8,
    int icon_size_px) noexcept {
    HICON borrowed = nullptr;
    if (hwnd != nullptr && IsWindow(hwnd)) {
        DWORD_PTR res = 0;
        if (SendMessageTimeoutW(hwnd, WM_GETICON, ICON_BIG, 0, SMTO_ABORTIFHUNG, 35, &res) != 0 && res != 0) {
            borrowed = reinterpret_cast<HICON>(res);
        }
        if (borrowed == nullptr &&
            SendMessageTimeoutW(hwnd, WM_GETICON, ICON_SMALL2, 0, SMTO_ABORTIFHUNG, 35, &res) != 0 && res != 0) {
            borrowed = reinterpret_cast<HICON>(res);
        }
        if (borrowed == nullptr) {
            borrowed = reinterpret_cast<HICON>(GetClassLongPtrW(hwnd, GCLP_HICON));
        }
        if (borrowed == nullptr) {
            borrowed = reinterpret_cast<HICON>(GetClassLongPtrW(hwnd, GCLP_HICONSM));
        }
    }

    if (borrowed != nullptr) {
        if (auto bmp = RenderHiconToDib32(borrowed, icon_size_px); bmp) {
            return bmp;
        }
    }

    if (!exe_path_utf8.empty()) {
        const std::wstring wexe = Utf8ToWide(exe_path_utf8);
        SHFILEINFOW sfi{};
        if (SHGetFileInfoW(wexe.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) != 0 &&
            sfi.hIcon != nullptr) {
            UniqueHicon guard(sfi.hIcon);
            return RenderHiconToDib32(guard.get(), icon_size_px);
        }
    }
    return {};
}

void WindowTracker::ActivateWindow(HWND hwnd) noexcept {
    if (hwnd == nullptr || !IsWindow(hwnd)) {
        return;
    }
    if (IsIconic(hwnd)) {
        ShowWindow(hwnd, SW_RESTORE);
    }

    const HWND fg = GetForegroundWindow();
    const DWORD cur_tid = GetCurrentThreadId();
    const DWORD fg_tid = fg != nullptr ? GetWindowThreadProcessId(fg, nullptr) : 0;
    const DWORD target_tid = GetWindowThreadProcessId(hwnd, nullptr);

    bool attached_fg = false;
    bool attached_target = false;
    if (fg_tid != 0 && fg_tid != cur_tid) {
        attached_fg = AttachThreadInput(cur_tid, fg_tid, TRUE) != FALSE;
    }
    if (target_tid != 0 && target_tid != cur_tid && target_tid != fg_tid) {
        attached_target = AttachThreadInput(cur_tid, target_tid, TRUE) != FALSE;
    }

    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    SetActiveWindow(hwnd);

    if (attached_target) AttachThreadInput(cur_tid, target_tid, FALSE);
    if (attached_fg) AttachThreadInput(cur_tid, fg_tid, FALSE);
}

void WindowTracker::ApplyWorkflowSwitch(
    const std::vector<HWND>& active_workflow_hwnds,
    const std::vector<HWND>& other_workflow_hwnds,
    HWND focus_hwnd) noexcept {
    // 100% crash-safe: minimize inactive workflows instead of hiding them,
    // so windows are NEVER lost from the Windows taskbar even on abrupt termination.
    for (HWND h : other_workflow_hwnds) {
        if (h != nullptr && IsWindow(h) && !IsIconic(h)) {
            ShowWindow(h, SW_SHOWMINNOACTIVE);
        }
    }

    for (auto it = active_workflow_hwnds.rbegin(); it != active_workflow_hwnds.rend(); ++it) {
        HWND h = *it;
        if (h != nullptr && IsWindow(h) && h != focus_hwnd && IsIconic(h)) {
            ShowWindow(h, SW_SHOWNOACTIVATE);
        }
    }

    if (focus_hwnd != nullptr && IsWindow(focus_hwnd)) {
        ActivateWindow(focus_hwnd);
    } else if (!active_workflow_hwnds.empty() && IsWindow(active_workflow_hwnds.front())) {
        ActivateWindow(active_workflow_hwnds.front());
    }
}

void WindowTracker::SnapWindowAesthetic(HWND hwnd, WindowSnapSide side, float gap_dip) noexcept {
    if (hwnd == nullptr || !IsWindow(hwnd)) {
        return;
    }
    if (IsIconic(hwnd) || IsZoomed(hwnd)) {
        ShowWindow(hwnd, SW_RESTORE);
    }

    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        return;
    }

    const float dpi = DesktopHost::GetWindowDpiScale(hwnd);
    const int gap_px = std::max(4, static_cast<int>(std::lround(gap_dip * dpi)));

    const RECT wa = mi.rcWork;
    const int wa_w = wa.right - wa.left;
    const int wa_h = wa.bottom - wa.top;
    const int half_w = (wa_w - gap_px * 3) / 2;
    const int target_h = wa_h - gap_px * 2;

    RECT desired_visual{};
    desired_visual.top = wa.top + gap_px;
    desired_visual.bottom = desired_visual.top + target_h;
    if (side == WindowSnapSide::LeftHalf) {
        desired_visual.left = wa.left + gap_px;
        desired_visual.right = desired_visual.left + half_w;
    } else {
        desired_visual.left = wa.left + gap_px * 2 + half_w;
        desired_visual.right = wa.right - gap_px;
    }

    // Compensate for invisible Windows 11 DWM extended frame borders so gaps look razor-sharp!
    RECT win_rc{};
    RECT ext_rc{};
    int pad_left = 0;
    int pad_top = 0;
    int pad_right = 0;
    int pad_bottom = 0;
    if (GetWindowRect(hwnd, &win_rc) &&
        SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &ext_rc, sizeof(ext_rc)))) {
        pad_left = ext_rc.left - win_rc.left;
        pad_top = ext_rc.top - win_rc.top;
        pad_right = win_rc.right - ext_rc.right;
        pad_bottom = win_rc.bottom - ext_rc.bottom;
    }

    const int final_x = desired_visual.left - pad_left;
    const int final_y = desired_visual.top - pad_top;
    const int final_w = (desired_visual.right - desired_visual.left) + pad_left + pad_right;
    const int final_h = (desired_visual.bottom - desired_visual.top) + pad_top + pad_bottom;

    SetWindowPos(
        hwnd,
        nullptr,
        final_x,
        final_y,
        final_w,
        final_h,
        SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

void WindowTracker::ToggleMaximizeWindow(HWND hwnd) noexcept {
    if (hwnd == nullptr || !IsWindow(hwnd)) {
        return;
    }
    if (IsIconic(hwnd) || !IsZoomed(hwnd)) {
        ShowWindow(hwnd, SW_MAXIMIZE);
    } else {
        ShowWindow(hwnd, SW_RESTORE);
    }
}

bool WindowTracker::TogglePinWindowTopmost(HWND hwnd) noexcept {
    if (hwnd == nullptr || !IsWindow(hwnd)) {
        return false;
    }
    const bool currently_top = (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    const bool next_top = !currently_top;
    SetWindowPos(
        hwnd,
        next_top ? HWND_TOPMOST : HWND_NOTOPMOST,
        0,
        0,
        0,
        0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    return next_top;
}

void WindowTracker::CloseWindowGracefully(HWND hwnd) noexcept {
    if (hwnd != nullptr && IsWindow(hwnd)) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
}

bool WindowTracker::IsForegroundFullscreenApp(DWORD ignore_pid) noexcept {
    QUERY_USER_NOTIFICATION_STATE state = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&state))) {
        // NOTE: Never treat QUNS_BUSY as fullscreen; Windows 11 reports QUNS_BUSY during normal
        // desktop usage whenever taskbar is hidden or Focus Assist is active.
        if (state == QUNS_RUNNING_D3D_FULL_SCREEN || state == QUNS_PRESENTATION_MODE) {
            return true;
        }
    }

    const HWND fg = GetForegroundWindow();
    if (fg == nullptr || !IsWindowVisible(fg) || IsIconic(fg)) {
        return false;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == ignore_pid) {
        return false;
    }

    wchar_t cls[64]{};
    const int len = GetClassNameW(fg, cls, static_cast<int>(std::size(cls)));
    if (len > 0 && IsSystemShellClass(std::wstring(cls, static_cast<std::size_t>(len)))) {
        return false;
    }

    // A normal maximized app window with a caption bar is maximized, not exclusive fullscreen.
    const LONG_PTR style = GetWindowLongPtrW(fg, GWL_STYLE);
    if (IsZoomed(fg) && (style & WS_CAPTION) == WS_CAPTION) {
        return false;
    }

    HMONITOR mon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        return false;
    }
    RECT rc{};
    if (!GetWindowRect(fg, &rc)) {
        return false;
    }
    return rc.left <= mi.rcMonitor.left &&
           rc.top <= mi.rcMonitor.top &&
           rc.right >= mi.rcMonitor.right &&
           rc.bottom >= mi.rcMonitor.bottom;
}

bool WindowTracker::HasMaximizedOrBottomOverlappingWindow(
    int /*bottom_zone_px*/,
    DWORD ignore_pid) noexcept {
    const HWND fg = GetForegroundWindow();
    if (fg == nullptr || !IsWindowVisible(fg) || IsIconic(fg)) {
        return false;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == ignore_pid) {
        return false;
    }

    wchar_t cls[64]{};
    const int len = GetClassNameW(fg, cls, static_cast<int>(std::size(cls)));
    if (len > 0 && IsSystemShellClass(std::wstring(cls, static_cast<std::size_t>(len)))) {
        return false;
    }

    // Only auto-hide the primary-monitor dock when the foreground window is on the primary monitor.
    const HMONITOR primary_mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST) != primary_mon) {
        return false;
    }

    // 1. Maximized foreground window (covers 100% of primary monitor)
    if (IsZoomed(fg)) {
        return true;
    }

    // 2. True fullscreen / F11 / fullscreen video / borderless-maximized foreground window
    const core::PxRect mon = DesktopHost::GetPrimaryMonitorRectPx();
    const RECT rc = GetVisualBounds(fg);
    const int mon_right = mon.x + mon.width;
    const int mon_bottom = mon.y + mon.height;

    return rc.left <= mon.x + 4 &&
           rc.top <= mon.y + 4 &&
           rc.right >= mon_right - 4 &&
           rc.bottom >= mon_bottom - 4;
}

} // namespace peek::platform
