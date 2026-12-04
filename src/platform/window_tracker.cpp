#include "platform/window_tracker.hpp"

#include "platform/desktop_host.hpp"
#include "platform/encoding.hpp"
#include "platform/win_event_guard.hpp"

#include <dwmapi.h>
#include <knownfolders.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_set>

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
    if (SetForegroundWindow(hwnd) != FALSE || GetForegroundWindow() == hwnd) {
        SetActiveWindow(hwnd);
    }

    if (attached_target) AttachThreadInput(cur_tid, target_tid, FALSE);
    if (attached_fg) AttachThreadInput(cur_tid, fg_tid, FALSE);
}

namespace {

std::uint32_t g_show_desktop_space_id = 0;
std::size_t g_show_desktop_wf_idx = 0;
std::vector<HWND> g_show_desktop_saved_z_order;

} // namespace

void WindowTracker::ResetShowDesktopState() noexcept {
    g_show_desktop_space_id = 0;
    g_show_desktop_wf_idx = 0;
    g_show_desktop_saved_z_order.clear();
}

void WindowTracker::ToggleShowDesktop(DWORD exclude_pid) noexcept {
    struct CollectCtx {
        DWORD exclude_pid;
        std::vector<HWND> visible_hwnds;
    } ctx{exclude_pid, {}};

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<CollectCtx*>(lp);
            if (!IsUserAltTabWindow(hwnd, c->exclude_pid) || IsIconic(hwnd)) {
                return TRUE;
            }
            c->visible_hwnds.push_back(hwnd);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    if (!ctx.visible_hwnds.empty()) {
        g_show_desktop_space_id = 0;
        g_show_desktop_wf_idx = 0;
        g_show_desktop_saved_z_order = std::move(ctx.visible_hwnds);
        for (HWND h : g_show_desktop_saved_z_order) {
            if (IsWindow(h) && !IsIconic(h)) {
                ShowWindow(h, SW_SHOWMINNOACTIVE);
            }
        }
        return;
    }

    if (g_show_desktop_space_id == 0 && !g_show_desktop_saved_z_order.empty()) {
        HWND top_focus = nullptr;
        for (auto it = g_show_desktop_saved_z_order.rbegin(); it != g_show_desktop_saved_z_order.rend(); ++it) {
            HWND h = *it;
            if (h != nullptr && IsWindow(h)) {
                if (IsIconic(h)) {
                    ShowWindow(h, SW_RESTORE);
                }
                top_focus = h;
            }
        }
        g_show_desktop_saved_z_order.clear();
        if (top_focus != nullptr) {
            ActivateWindow(top_focus);
        }
    }
}

bool WindowTracker::ToggleShowDesktopForSpace(
    std::uint32_t space_id,
    std::size_t workflow_index,
    const std::vector<HWND>& allowed_workflow_hwnds,
    DWORD exclude_pid) noexcept {
    std::unordered_set<std::uintptr_t> allowed_set;
    allowed_set.reserve(allowed_workflow_hwnds.size());
    for (HWND h : allowed_workflow_hwnds) {
        if (h != nullptr && IsWindow(h)) {
            allowed_set.insert(reinterpret_cast<std::uintptr_t>(h));
        }
    }

    // Strict isolation: if the active desktop's active workflow has ZERO windows, do NOTHING!
    // Never touch or restore windows belonging to any other isolated desktop or workflow!
    if (allowed_set.empty()) {
        if (g_show_desktop_space_id == space_id && g_show_desktop_wf_idx == workflow_index) {
            ResetShowDesktopState();
        }
        return false;
    }

    struct ScopedCollectCtx {
        DWORD exclude_pid;
        const std::unordered_set<std::uintptr_t>* allowed;
        std::vector<HWND> visible_hwnds;
    } ctx{exclude_pid, &allowed_set, {}};

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<ScopedCollectCtx*>(lp);
            if (!c->allowed->contains(reinterpret_cast<std::uintptr_t>(hwnd))) {
                return TRUE;
            }
            if (!IsUserAltTabWindow(hwnd, c->exclude_pid) || IsIconic(hwnd)) {
                return TRUE;
            }
            c->visible_hwnds.push_back(hwnd);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    ScopedProgrammaticWindowOp guard(320ULL);

    if (!ctx.visible_hwnds.empty()) {
        g_show_desktop_space_id = space_id;
        g_show_desktop_wf_idx = workflow_index;
        g_show_desktop_saved_z_order = std::move(ctx.visible_hwnds);
        for (HWND h : g_show_desktop_saved_z_order) {
            if (IsWindow(h) && !IsIconic(h)) {
                ShowWindow(h, SW_SHOWMINNOACTIVE);
            }
        }
        return false;
    }

    if (g_show_desktop_space_id == space_id &&
        g_show_desktop_wf_idx == workflow_index &&
        !g_show_desktop_saved_z_order.empty()) {
        HWND top_focus = nullptr;
        for (auto it = g_show_desktop_saved_z_order.rbegin(); it != g_show_desktop_saved_z_order.rend(); ++it) {
            HWND h = *it;
            if (h != nullptr && IsWindow(h) && allowed_set.contains(reinterpret_cast<std::uintptr_t>(h))) {
                if (IsIconic(h)) {
                    ShowWindow(h, SW_RESTORE);
                }
                top_focus = h;
            }
        }
        ResetShowDesktopState();
        if (top_focus != nullptr) {
            ActivateWindow(top_focus);
            return true;
        }
    }
    return false;
}

void WindowTracker::ApplyWorkflowSwitch(
    const std::vector<HWND>& active_workflow_hwnds,
    const std::vector<HWND>& other_workflow_hwnds,
    HWND focus_hwnd) noexcept {
    ResetShowDesktopState();
    ScopedProgrammaticWindowOp guard;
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

namespace {

std::mutex g_isolated_tabs_mutex;
std::unordered_set<std::uintptr_t> g_isolated_tab_hwnds;

std::filesystem::path GetIsolatedTabsBackupPath() noexcept {
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw)) && raw != nullptr) {
        UniqueCoTaskMem<wchar_t> guard(raw);
        std::filesystem::path dir = std::filesystem::path(raw) / L"PeekDeck";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir / L"isolated_tabs.bak";
    }
    return L"isolated_tabs.bak";
}

void PersistIsolatedTabsSnapshotLocked() noexcept {
    const auto p = GetIsolatedTabsBackupPath();
    if (g_isolated_tab_hwnds.empty()) {
        std::error_code ec;
        std::filesystem::remove(p, ec);
        return;
    }
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) return;
    for (std::uintptr_t v : g_isolated_tab_hwnds) {
        out << static_cast<unsigned long long>(v) << "\n";
    }
}

ComPtr<ITaskbarList> CreateTaskbarListInstance() noexcept {
    ComPtr<ITaskbarList> tbl;
    if (SUCCEEDED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&tbl))) && tbl) {
        if (SUCCEEDED(tbl->HrInit())) {
            return tbl;
        }
    }
    return {};
}

void MinimizeWindowInstantOrSmooth(HWND hwnd, bool instant_no_animation) noexcept {
    if (hwnd == nullptr || !IsWindow(hwnd) || IsIconic(hwnd)) {
        return;
    }
    BOOL disable_trans = TRUE;
    if (instant_no_animation) {
        (void)DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &disable_trans, sizeof(disable_trans));
    }

    ShowWindow(hwnd, SW_SHOWMINNOACTIVE);
    if (!IsIconic(hwnd)) {
        // Fallback for stubborn fullscreen borderless / DX12 / Vulkan game windows
        PostMessageW(hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0);
    }

    if (instant_no_animation) {
        BOOL restore_trans = FALSE;
        (void)DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &restore_trans, sizeof(restore_trans));
    }
}

RECT CompensateWin11FrameBounds(HWND hwnd, core::PxRect desired_visual) noexcept {
    RECT win_rc{};
    RECT ext_rc{};
    int pad_left = 0;
    int pad_top = 0;
    int pad_right = 0;
    int pad_bottom = 0;
    if (GetWindowRect(hwnd, &win_rc) &&
        SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &ext_rc, sizeof(ext_rc))) &&
        ext_rc.right > ext_rc.left && ext_rc.bottom > ext_rc.top) {
        pad_left = ext_rc.left - win_rc.left;
        pad_top = ext_rc.top - win_rc.top;
        pad_right = win_rc.right - ext_rc.right;
        pad_bottom = win_rc.bottom - ext_rc.bottom;
    }
    return RECT{
        desired_visual.x - pad_left,
        desired_visual.y - pad_top,
        desired_visual.x + desired_visual.width + pad_right,
        desired_visual.y + desired_visual.height + pad_bottom,
    };
}

} // namespace

core::PxRect WindowTracker::GetWindowVisualBoundsPx(HWND hwnd) noexcept {
    if (hwnd == nullptr || !IsWindow(hwnd)) {
        return {};
    }
    const RECT rc = GetVisualBounds(hwnd);
    return {rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top};
}

void WindowTracker::ApplySpaceIsolationSwitch(
    const std::vector<HWND>& active_workflow_hwnds,
    const std::vector<HWND>& inactive_hwnds,
    const std::vector<HWND>& active_space_all_hwnds,
    const std::vector<HWND>& other_spaces_hwnds,
    HWND focus_hwnd,
    bool instant_no_animation) noexcept {
    ResetShowDesktopState();
    ScopedProgrammaticWindowOp guard(280ULL);

    for (HWND h : inactive_hwnds) {
        MinimizeWindowInstantOrSmooth(h, instant_no_animation);
    }

    if (auto tbl = CreateTaskbarListInstance(); tbl) {
        std::scoped_lock lk(g_isolated_tabs_mutex);
        for (HWND h : other_spaces_hwnds) {
            if (h != nullptr && IsWindow(h)) {
                (void)tbl->DeleteTab(h);
                g_isolated_tab_hwnds.insert(reinterpret_cast<std::uintptr_t>(h));
            }
        }
        for (HWND h : active_space_all_hwnds) {
            const auto key = reinterpret_cast<std::uintptr_t>(h);
            if (g_isolated_tab_hwnds.erase(key) > 0 && h != nullptr && IsWindow(h)) {
                (void)tbl->AddTab(h);
            }
        }
        PersistIsolatedTabsSnapshotLocked();
    }

    for (auto it = active_workflow_hwnds.rbegin(); it != active_workflow_hwnds.rend(); ++it) {
        HWND h = *it;
        if (h != nullptr && IsWindow(h) && h != focus_hwnd && IsIconic(h)) {
            if (instant_no_animation) {
                BOOL dis = TRUE;
                (void)DwmSetWindowAttribute(h, DWMWA_TRANSITIONS_FORCEDISABLED, &dis, sizeof(dis));
                ShowWindow(h, SW_SHOWNOACTIVATE);
                BOOL en = FALSE;
                (void)DwmSetWindowAttribute(h, DWMWA_TRANSITIONS_FORCEDISABLED, &en, sizeof(en));
            } else {
                ShowWindow(h, SW_SHOWNOACTIVATE);
            }
        }
    }

    if (focus_hwnd != nullptr && IsWindow(focus_hwnd)) {
        ActivateWindow(focus_hwnd);
    } else if (!active_workflow_hwnds.empty() && IsWindow(active_workflow_hwnds.front())) {
        ActivateWindow(active_workflow_hwnds.front());
    }
}

void WindowTracker::ApplyCompositeGroupAtomic(
    core::CompositeGroup& group,
    float gap_dip,
    bool activate_focused_pane) noexcept {
    if (group.panes.size() < core::CompositeLayoutEngine::kMinCompositePanes) {
        return;
    }
    ScopedProgrammaticWindowOp guard(300ULL);

    HWND ref_hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(group.panes.front().native_id));
    HMONITOR mon = (ref_hwnd != nullptr && IsWindow(ref_hwnd))
        ? MonitorFromWindow(ref_hwnd, MONITOR_DEFAULTTONEAREST)
        : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    core::PxRect work_px = DesktopHost::GetPrimaryWorkAreaPx();
    if (GetMonitorInfoW(mon, &mi)) {
        work_px = {
            mi.rcWork.left,
            mi.rcWork.top,
            mi.rcWork.right - mi.rcWork.left,
            mi.rcWork.bottom - mi.rcWork.top,
        };
    }

    const float dpi = (ref_hwnd != nullptr && IsWindow(ref_hwnd))
        ? DesktopHost::GetWindowDpiScale(ref_hwnd)
        : 1.0f;
    const std::int32_t gap_px = std::max<std::int32_t>(4, static_cast<std::int32_t>(std::lround(gap_dip * dpi)));
    const auto targets = core::CompositeLayoutEngine::ComputeTargetVisualRects(group.spec, work_px, gap_px);
    if (targets.size() != group.panes.size()) {
        return;
    }

    group.work_area_snapshot_px = work_px;

    // 1. Restore any minimized or maximized panes cleanly without animation lag
    for (auto& pane : group.panes) {
        HWND h = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(pane.native_id));
        if (h == nullptr || !IsWindow(h)) continue;
        if (IsIconic(h) || IsZoomed(h)) {
            BOOL dis = TRUE;
            (void)DwmSetWindowAttribute(h, DWMWA_TRANSITIONS_FORCEDISABLED, &dis, sizeof(dis));
            ShowWindow(h, SW_SHOWNOACTIVATE);
            if (IsZoomed(h) || IsIconic(h)) {
                ShowWindow(h, SW_RESTORE);
            }
            BOOL en = FALSE;
            (void)DwmSetWindowAttribute(h, DWMWA_TRANSITIONS_FORCEDISABLED, &en, sizeof(en));
        }
    }

    // 2. Single atomic DeferWindowPos pass positioning all 2/3/4 panes at HWND_TOP together
    HDWP hdwp = BeginDeferWindowPos(static_cast<int>(group.panes.size()));
    for (std::size_t i = 0; i < group.panes.size(); ++i) {
        auto& pane = group.panes[i];
        pane.expected_visual_px = targets[i];
        pane.has_calibrated = false;

        HWND h = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(pane.native_id));
        if (h == nullptr || !IsWindow(h)) continue;
        const RECT win_rc = CompensateWin11FrameBounds(h, targets[i]);
        const int x = win_rc.left;
        const int y = win_rc.top;
        const int w = std::max<int>(60, win_rc.right - win_rc.left);
        const int h_px = std::max<int>(40, win_rc.bottom - win_rc.top);

        if (hdwp != nullptr) {
            hdwp = DeferWindowPos(
                hdwp,
                h,
                HWND_TOP,
                x,
                y,
                w,
                h_px,
                SWP_NOACTIVATE | SWP_FRAMECHANGED);
        } else {
            SetWindowPos(h, HWND_TOP, x, y, w, h_px, SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
    }
    if (hdwp != nullptr) {
        (void)EndDeferWindowPos(hdwp);
    }

    if (activate_focused_pane && !group.panes.empty()) {
        const std::size_t fp = std::min(group.focused_pane, group.panes.size() - 1U);
        HWND focus_h = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(group.panes[fp].native_id));
        if (focus_h != nullptr && IsWindow(focus_h)) {
            ActivateWindow(focus_h);
        }
    }
}

void WindowTracker::CalibrateCompositeGroupBounds(core::CompositeGroup& group) noexcept {
    for (auto& pane : group.panes) {
        HWND h = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(pane.native_id));
        if (h == nullptr || !IsWindow(h) || IsIconic(h) || IsZoomed(h)) {
            continue;
        }
        const core::PxRect live = GetWindowVisualBoundsPx(h);
        if (live.width > 20 && live.height > 20 &&
            std::abs(live.x - pane.expected_visual_px.x) <= 48 &&
            std::abs(live.y - pane.expected_visual_px.y) <= 48 &&
            std::abs(live.width - pane.expected_visual_px.width) <= 64 &&
            std::abs(live.height - pane.expected_visual_px.height) <= 64) {
            pane.calibrated_visual_px = live;
            pane.has_calibrated = true;
        }
    }
}

void WindowTracker::RestoreIsolatedWindowsFailSafe() noexcept {
    std::vector<HWND> to_restore;
    {
        std::scoped_lock lk(g_isolated_tabs_mutex);
        to_restore.reserve(g_isolated_tab_hwnds.size());
        for (std::uintptr_t v : g_isolated_tab_hwnds) {
            to_restore.push_back(reinterpret_cast<HWND>(v));
        }
        g_isolated_tab_hwnds.clear();
        std::error_code ec;
        std::filesystem::remove(GetIsolatedTabsBackupPath(), ec);
    }
    if (to_restore.empty()) {
        return;
    }

    const bool com_init = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    if (auto tbl = CreateTaskbarListInstance(); tbl) {
        for (HWND h : to_restore) {
            if (h != nullptr && IsWindow(h)) {
                (void)tbl->AddTab(h);
            }
        }
    }
    if (com_init) {
        CoUninitialize();
    }
}

void WindowTracker::RecoverStaleIsolatedWindowsOnStartup() noexcept {
    const auto p = GetIsolatedTabsBackupPath();
    std::error_code ec;
    if (!std::filesystem::exists(p, ec)) {
        return;
    }
    std::ifstream in(p, std::ios::binary);
    std::vector<HWND> stale;
    unsigned long long raw_val = 0;
    while (in >> raw_val) {
        if (raw_val != 0) {
            stale.push_back(reinterpret_cast<HWND>(static_cast<std::uintptr_t>(raw_val)));
        }
    }
    in.close();
    std::filesystem::remove(p, ec);

    if (!stale.empty()) {
        if (auto tbl = CreateTaskbarListInstance(); tbl) {
            for (HWND h : stale) {
                if (h != nullptr && IsWindow(h)) {
                    (void)tbl->AddTab(h);
                }
            }
        }
    }
}

void WindowTracker::UnisolateWindows(const std::vector<HWND>& hwnds) noexcept {
    if (hwnds.empty()) {
        return;
    }
    if (auto tbl = CreateTaskbarListInstance(); tbl) {
        std::scoped_lock lk(g_isolated_tabs_mutex);
        bool changed = false;
        for (HWND h : hwnds) {
            const auto key = reinterpret_cast<std::uintptr_t>(h);
            if (g_isolated_tab_hwnds.erase(key) > 0) {
                changed = true;
                if (h != nullptr && IsWindow(h)) {
                    (void)tbl->AddTab(h);
                }
            }
        }
        if (changed) {
            PersistIsolatedTabsSnapshotLocked();
        }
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
        if (state == QUNS_RUNNING_D3D_FULL_SCREEN ||
            state == QUNS_PRESENTATION_MODE ||
            state == QUNS_APP) {
            return true;
        }
    }

    HWND fg = GetForegroundWindow();
    if (fg == nullptr) {
        return false;
    }
    if (HWND root = GetAncestor(fg, GA_ROOT); root != nullptr && IsWindow(root)) {
        fg = root;
    }
    if (!IsWindowVisible(fg) || IsIconic(fg)) {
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

    const HMONITOR primary_mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    const HMONITOR mon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    if (mon != primary_mon) {
        return false;
    }

    // Standard maximized desktop apps (Chrome, Edge, VS Code, Explorer, etc.) have WS_MAXIMIZE
    // with a resizable thick frame & maximize box (not WS_POPUP). Keep bottom-edge reveal enabled
    // for those, while treating borderless / popup / non-maximized full-monitor windows (99% of
    // DX11/DX12/Vulkan/Unity/UE5 fullscreen games, F11 apps, and fullscreen video) as true fullscreen!
    const LONG_PTR style = GetWindowLongPtrW(fg, GWL_STYLE);
    if (IsZoomed(fg) &&
        (style & WS_POPUP) == 0 &&
        (style & WS_THICKFRAME) != 0 &&
        (style & WS_MAXIMIZEBOX) != 0) {
        return false;
    }

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        return false;
    }

    const RECT vis = GetVisualBounds(fg);
    if (vis.left <= mi.rcMonitor.left + 2 &&
        vis.top <= mi.rcMonitor.top + 2 &&
        vis.right >= mi.rcMonitor.right - 2 &&
        vis.bottom >= mi.rcMonitor.bottom - 2) {
        return true;
    }

    // Also catch SDL2 / GLFW / Unity fullscreen windows that push WS_CAPTION off-screen while
    // stretching their client area across the entire monitor.
    RECT cli{};
    if (GetClientRect(fg, &cli)) {
        POINT tl{cli.left, cli.top};
        POINT br{cli.right, cli.bottom};
        ClientToScreen(fg, &tl);
        ClientToScreen(fg, &br);
        if (tl.x <= mi.rcMonitor.left + 2 &&
            tl.y <= mi.rcMonitor.top + 2 &&
            br.x >= mi.rcMonitor.right - 2 &&
            br.y >= mi.rcMonitor.bottom - 2) {
            return true;
        }
    }
    return false;
}

bool WindowTracker::HasMaximizedOrBottomOverlappingWindow(
    int /*bottom_zone_px*/,
    DWORD ignore_pid) noexcept {
    HWND fg = GetForegroundWindow();
    if (fg == nullptr || !IsWindowVisible(fg) || IsIconic(fg)) {
        return false;
    }

    // Trace owned popups / dialogs / menus back to their root owner window so opening a dialog
    // or context menu inside a maximized app does NOT falsely pop up the Bottom Dock.
    if (HWND root = GetAncestor(fg, GA_ROOTOWNER);
        root != nullptr && IsWindow(root) && IsWindowVisible(root) && !IsIconic(root)) {
        fg = root;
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

bool WindowTracker::IsImeCandidateOverlappingBottom(
    int bottom_zone_px,
    DWORD ignore_pid) noexcept {
    const core::PxRect mon = DesktopHost::GetPrimaryMonitorRectPx();
    const int mon_right = mon.x + mon.width;
    const int mon_bottom = mon.y + mon.height;
    const int threshold_y = mon_bottom - std::max(40, bottom_zone_px);

    // Walk ALL top-level windows across all Win32 Z-order bands (including ZBID_IMMERSIVE_IHM
    // used by Windows 11 TextInputHost, plus ZBID_DESKTOP used by Sogou / WeType / Weasel).
    HWND hwnd = nullptr;
    while ((hwnd = FindWindowExW(nullptr, hwnd, nullptr, nullptr)) != nullptr) {
        if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || IsWindowCloaked(hwnd)) {
            continue;
        }
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == 0 || pid == ignore_pid) {
            continue;
        }

        RECT rc{};
        if (!GetWindowRect(hwnd, &rc)) {
            continue;
        }
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        // Active IME candidate bars are compact horizontal popups (never full-screen hosts or tiny 1x1 stubs)
        if (w < 60 || h < 20 || h > 240 || w > mon.width - 40) {
            continue;
        }
        if (rc.bottom <= threshold_y || rc.top >= mon_bottom ||
            rc.right <= mon.x || rc.left >= mon_right) {
            continue;
        }

        wchar_t cls_buf[96]{};
        const int clen = GetClassNameW(hwnd, cls_buf, static_cast<int>(std::size(cls_buf)));
        std::wstring cls_lower(cls_buf, clen > 0 ? static_cast<std::size_t>(clen) : 0);
        for (wchar_t& ch : cls_lower) {
            if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }

        // Ignore desktop/taskbar/menus/tooltips AND permanent floating IME status/language bars (e.g. SoPY_status)
        if (cls_lower == L"progman" ||
            cls_lower == L"workerw" ||
            cls_lower == L"shell_traywnd" ||
            cls_lower == L"shell_secondarytraywnd" ||
            cls_lower == L"#32768" ||
            cls_lower == L"tooltips_class32" ||
            cls_lower == L"ime" ||
            cls_lower == L"msctfime ui" ||
            cls_lower == L"toplevelwindowforoverflowxamlisland" ||
            cls_lower.find(L"status") != std::wstring::npos ||
            cls_lower.find(L"toolbar") != std::wstring::npos ||
            cls_lower.find(L"langbar") != std::wstring::npos ||
            cls_lower.find(L"cicero") != std::wstring::npos) {
            continue;
        }

        const ULONG_PTR cls_style = GetClassLongPtrW(hwnd, GCL_STYLE);
        const bool has_cs_ime = (cls_style & CS_IME) != 0;
        const bool is_ime_class =
            cls_lower.find(L"sopy") != std::wstring::npos ||
            cls_lower.find(L"sogou") != std::wstring::npos ||
            cls_lower.find(L"cand") != std::wstring::npos ||
            cls_lower.find(L"comp") != std::wstring::npos ||
            cls_lower.find(L"wetype") != std::wstring::npos ||
            cls_lower.find(L"weasel") != std::wstring::npos ||
            cls_lower.find(L"pinyin") != std::wstring::npos ||
            cls_lower.find(L"baidu") != std::wstring::npos ||
            cls_lower.find(L"qqpy") != std::wstring::npos ||
            cls_lower.find(L"ifly") != std::wstring::npos ||
            cls_lower.find(L"huayu") != std::wstring::npos ||
            cls_lower.find(L"rime") != std::wstring::npos ||
            cls_lower.find(L"inputsite") != std::wstring::npos;

        if (has_cs_ime || is_ime_class) {
            return true;
        }

        // Also check process image name for out-of-process IMEs (Win11 TextInputHost / ChsIME / WeType / Weasel)
        std::wstring exe_lower = QueryExePathForPid(pid);
        for (wchar_t& ch : exe_lower) {
            if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
        if (exe_lower.find(L"textinputhost.exe") != std::wstring::npos ||
            exe_lower.find(L"chsime.exe") != std::wstring::npos ||
            exe_lower.find(L"sogou") != std::wstring::npos ||
            exe_lower.find(L"wetype") != std::wstring::npos ||
            exe_lower.find(L"weasel") != std::wstring::npos ||
            exe_lower.find(L"baidupinyin") != std::wstring::npos ||
            exe_lower.find(L"qqpy") != std::wstring::npos ||
            exe_lower.find(L"iflyime") != std::wstring::npos ||
            exe_lower.find(L"huayupy") != std::wstring::npos) {
            return true;
        }
    }

    return false;
}

} // namespace peek::platform
