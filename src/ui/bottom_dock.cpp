#include "ui/bottom_dock.hpp"

#include "platform/desktop_host.hpp"
#include "platform/encoding.hpp"
#include "platform/shell_scanner.hpp"
#include "platform/win32_raii.hpp"

#include <windowsx.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>

namespace peek::ui {

namespace {

constexpr wchar_t kDockClass[] = L"PeekDeckLiquidDockClass";
constexpr wchar_t kStatusClass[] = L"PeekDeckLiquidStatusClass";
constexpr wchar_t kPreviewClass[] = L"PeekDeckLiquidPreviewClass";
constexpr wchar_t kSysFlyoutClass[] = L"PeekDeckLiquidSysFlyoutClass";

constexpr float kPadShadow = 16.0f;
constexpr float kTopHeadroom = 32.0f;
constexpr float kBaseIconDip = 28.0f;
constexpr float kIconGapDip = 10.0f;
constexpr float kDockCardH = 46.0f;
constexpr float kDockRadius = 16.0f;
constexpr float kStatusCardH = 42.0f;
constexpr float kStatusRadius = 15.0f;

constexpr UINT_PTR kTimerPreviewDelay = 8101;
constexpr UINT_PTR kTimerPreviewDismiss = 8102;
constexpr UINT_PTR kTimerFlyoutLiveTick = 8103;
constexpr UINT_PTR kTimerLivePeekDelay = 8104;
constexpr UINT_PTR kTimerPreviewPinnedWatch = 8105;
constexpr UINT_PTR kTimerFlyoutWatch = 8106;

bool AnyMouseButtonDown() noexcept {
    return (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
           (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0 ||
           (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0;
}

core::PxSize FallbackNormalWindowSize(HWND hwnd) noexcept {
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (GetWindowPlacement(hwnd, &wp)) {
        const int w = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
        const int h = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
        if (w >= 160 && h >= 90) {
            return {w, h};
        }
    }
    return {1280, 800};
}

D2D1_RECT_F ToD2D(core::DipRect r) noexcept {
    return D2D1::RectF(r.Left(), r.Top(), r.Right(), r.Bottom());
}

std::string LowerAscii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) {
        out.push_back(c < 128U ? static_cast<char>(std::tolower(c)) : static_cast<char>(c));
    }
    return out;
}

std::uint64_t QueryWindowProcessStartTime(HWND hwnd) noexcept {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) return UINT64_MAX;
    platform::UniqueHandle proc(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!proc) return UINT64_MAX;
    FILETIME create_ft{}, exit_ft{}, kernel_ft{}, user_ft{};
    if (!GetProcessTimes(proc.get(), &create_ft, &exit_ft, &kernel_ft, &user_ft)) {
        return UINT64_MAX;
    }
    return (static_cast<std::uint64_t>(create_ft.dwHighDateTime) << 32U) |
           static_cast<std::uint64_t>(create_ft.dwLowDateTime);
}

int DaysInMonth(int year, int month) noexcept {
    static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) return 30;
    if (month == 2) {
        const bool leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
        return leap ? 29 : 28;
    }
    return kDays[month - 1];
}

// Returns 0=Monday .. 6=Sunday for (year, month, 1) using Sakamoto's algorithm
int FirstWeekdayMondayZero(int year, int month) noexcept {
    static constexpr int t[12] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    int y = year;
    if (month < 3) --y;
    const int sun0 = (y + y / 4 - y / 100 + y / 400 + t[(month - 1) % 12] + 1) % 7;
    return (sun0 + 6) % 7;
}

} // namespace

BottomDockBar::~BottomDockBar() {
    live_peek_.Deactivate();
    preview_items_.clear();
    if (sys_flyout_hwnd_ != nullptr && IsWindow(sys_flyout_hwnd_)) {
        KillTimer(sys_flyout_hwnd_, kTimerFlyoutLiveTick);
        KillTimer(sys_flyout_hwnd_, kTimerFlyoutWatch);
        DestroyWindow(sys_flyout_hwnd_);
        sys_flyout_hwnd_ = nullptr;
    }
    if (preview_hwnd_ != nullptr && IsWindow(preview_hwnd_)) {
        KillTimer(preview_hwnd_, kTimerLivePeekDelay);
        KillTimer(preview_hwnd_, kTimerPreviewPinnedWatch);
        DestroyWindow(preview_hwnd_);
        preview_hwnd_ = nullptr;
    }
    if (status_hwnd_ != nullptr && IsWindow(status_hwnd_)) {
        DestroyWindow(status_hwnd_);
        status_hwnd_ = nullptr;
    }
    if (dock_hwnd_ != nullptr && IsWindow(dock_hwnd_)) {
        DestroyWindow(dock_hwnd_);
        dock_hwnd_ = nullptr;
    }
}

core::Status BottomDockBar::Create(
    HINSTANCE instance,
    render::GraphicsDevice& gfx,
    BottomDockCallbacks callbacks) {
    instance_ = instance;
    gfx_ = &gfx;
    callbacks_ = std::move(callbacks);

    auto reg = [&](const wchar_t* cls, WNDPROC proc) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = proc;
        wc.hInstance = instance_;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = cls;
        RegisterClassExW(&wc);
    };
    reg(kDockClass, &BottomDockBar::DockWndProcStatic);
    reg(kStatusClass, &BottomDockBar::StatusWndProcStatic);
    reg(kPreviewClass, &BottomDockBar::PreviewWndProcStatic);
    reg(kSysFlyoutClass, &BottomDockBar::SysFlyoutWndProcStatic);

    const DWORD ex_noact = WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE;
    const DWORD ex_act = WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST;
    dock_hwnd_ = CreateWindowExW(ex_noact, kDockClass, L"PeekDeck Dock", WS_POPUP, 0, 0, 420, 140, nullptr, nullptr, instance_, this);
    status_hwnd_ = CreateWindowExW(ex_noact, kStatusClass, L"PeekDeck Status", WS_POPUP, 0, 0, 380, 90, nullptr, nullptr, instance_, this);
    preview_hwnd_ = CreateWindowExW(ex_noact, kPreviewClass, L"PeekDeck Preview", WS_POPUP, 0, 0, 290, 216, nullptr, nullptr, instance_, this);
    sys_flyout_hwnd_ = CreateWindowExW(ex_act, kSysFlyoutClass, L"PeekDeck Flyout", WS_POPUP, 0, 0, 380, 380, nullptr, nullptr, instance_, this);

    if (!dock_hwnd_ || !status_hwnd_ || !preview_hwnd_ || !sys_flyout_hwnd_) {
        return std::unexpected(platform::LastWin32Error("CreateWindowExW for BottomDockBar failed"));
    }

    // Protect PeekDeck shell windows from turning translucent during DWM Aero Peek
    platform::DwmThumbnail::SetExcludedFromPeek(dock_hwnd_, true);
    platform::DwmThumbnail::SetExcludedFromPeek(status_hwnd_, true);
    platform::DwmThumbnail::SetExcludedFromPeek(preview_hwnd_, true);
    platform::DwmThumbnail::SetExcludedFromPeek(sys_flyout_hwnd_, true);

    PEEK_TRY(dock_surface_.Bind(*gfx_, dock_hwnd_, {420, 140}));
    PEEK_TRY(status_surface_.Bind(*gfx_, status_hwnd_, {380, 90}));
    PEEK_TRY(preview_surface_.Bind(*gfx_, preview_hwnd_, {290, 216}));
    PEEK_TRY(sys_flyout_surface_.Bind(*gfx_, sys_flyout_hwnd_, {380, 380}));
    PEEK_TRY(EnsureResources());

    ShowWindow(dock_hwnd_, SW_HIDE);
    ShowWindow(status_hwnd_, SW_HIDE);
    ShowWindow(preview_hwnd_, SW_HIDE);
    ShowWindow(sys_flyout_hwnd_, SW_HIDE);
    visible_ = false;
    return {};
}

core::Status BottomDockBar::EnsureResources() {
    auto mk = [&](const wchar_t* fam, float sz, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT ta, DWRITE_PARAGRAPH_ALIGNMENT pa, bool ellipsis = false)
        -> core::Result<platform::ComPtr<IDWriteTextFormat>> {
        auto tf = gfx_->CreateTextFormat(fam, sz, w);
        if (!tf) return std::unexpected(std::move(tf.error()));
        (*tf)->SetTextAlignment(ta);
        (*tf)->SetParagraphAlignment(pa);
        (*tf)->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        if (ellipsis) {
            DWRITE_TRIMMING trim{};
            trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
            platform::ComPtr<IDWriteInlineObject> ell;
            if (SUCCEEDED(gfx_->DWriteFactory()->CreateEllipsisTrimmingSign((*tf).Get(), &ell))) {
                (*tf)->SetTrimming(&trim, ell.Get());
            }
        }
        return tf;
    };

    auto r1 = mk(L"Segoe Fluent Icons", 15.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (!r1) return std::unexpected(std::move(r1.error()));
    icon_format_ = std::move(*r1);

    auto r2 = mk(L"Microsoft YaHei UI", 11.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    if (!r2) return std::unexpected(std::move(r2.error()));
    tooltip_format_ = std::move(*r2);

    auto r_ime = mk(L"Microsoft YaHei UI", 13.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (!r_ime) return std::unexpected(std::move(r_ime.error()));
    status_ime_format_ = std::move(*r_ime);

    auto r3 = mk(L"Segoe UI", 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (!r3) return std::unexpected(std::move(r3.error()));
    status_time_format_ = std::move(*r3);

    auto r4 = mk(L"Microsoft YaHei UI", 9.2f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (!r4) return std::unexpected(std::move(r4.error()));
    status_date_format_ = std::move(*r4);

    auto r5 = mk(L"Segoe UI", 10.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (!r5) return std::unexpected(std::move(r5.error()));
    status_pct_format_ = std::move(*r5);

    auto r6 = mk(L"Segoe Fluent Icons", 12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (!r6) return std::unexpected(std::move(r6.error()));
    status_icon_format_ = std::move(*r6);

    auto r7 = mk(L"Microsoft YaHei UI", 11.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    if (!r7) return std::unexpected(std::move(r7.error()));
    preview_title_format_ = std::move(*r7);

    auto r8 = mk(L"Microsoft YaHei UI", 11.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (!r8) return std::unexpected(std::move(r8.error()));
    sys_label_format_ = std::move(*r8);

    auto r9 = mk(L"Segoe Fluent Icons", 16.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (!r9) return std::unexpected(std::move(r9.error()));
    sys_icon_format_ = std::move(*r9);

    auto r10 = mk(L"Microsoft YaHei UI", 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    if (!r10) return std::unexpected(std::move(r10.error()));
    flyout_title_format_ = std::move(*r10);

    auto r11 = mk(L"Microsoft YaHei UI", 10.8f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    if (!r11) return std::unexpected(std::move(r11.error()));
    flyout_sub_format_ = std::move(*r11);

    auto r12 = mk(L"Segoe UI", 24.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (!r12) return std::unexpected(std::move(r12.error()));
    cal_clock_format_ = std::move(*r12);

    auto r13 = mk(L"Segoe UI", 12.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (!r13) return std::unexpected(std::move(r13.error()));
    cal_day_format_ = std::move(*r13);
    return {};
}

platform::ComPtr<ID2D1Bitmap1> BottomDockBar::GetOrLoadIcon(
    const std::string& cache_key,
    HWND hwnd,
    const std::string& launch_path) {
    if (auto it = icon_cache_.find(cache_key); it != icon_cache_.end()) {
        return it->second;
    }
    ID2D1DeviceContext* dc = dock_surface_.D2DContext();
    if (!dc) return {};

    platform::UniqueHbitmap hbmp;
    if (!launch_path.empty()) {
        if (auto res = platform::ShellScanner::ExtractShellIconBitmap(launch_path, 64); res) {
            hbmp = std::move(*res);
        }
    }
    if (!hbmp && hwnd != nullptr) {
        hbmp = platform::WindowTracker::ExtractWindowIconBitmap(hwnd, launch_path, 64);
    }
    if (!hbmp) return {};
    if (auto bmp = gfx_->CreateBitmapFromHBitmap(dc, hbmp.get()); bmp) {
        icon_cache_.insert_or_assign(cache_key, *bmp);
        return *bmp;
    }
    return {};
}

void BottomDockBar::SetEnabled(bool enabled) noexcept {
    enabled_ = enabled;
    UpdateVisibility();
    if (visible_) {
        RefreshState();
    }
}

void BottomDockBar::SetSuppressed(bool suppressed) noexcept {
    if (suppressed_ == suppressed) return;
    suppressed_ = suppressed;
    UpdateVisibility();
}

void BottomDockBar::SetPeekDesktopActive(bool active) noexcept {
    peek_desktop_active_ = active;
    if (visible_) {
        RenderStatus();
    }
}

void BottomDockBar::SetContextMenuOpen(bool open) noexcept {
    context_menu_open_ = open;
    if (open) {
        HideHoverPreview();
    }
}

void BottomDockBar::SetFavoritesPopupOpen(bool open) noexcept {
    if (favorites_popup_open_ == open) return;
    favorites_popup_open_ = open;
    if (visible_) {
        RenderDock();
    }
}

void BottomDockBar::UpdateAutoDodge(POINT cursor_px) {
    platform::SystemControls::SyncHiddenTaskbarAfterOverflow();

    if (!enabled_ || suppressed_) {
        return;
    }

    ++ime_poll_div_;
    if (visible_ && ime_poll_div_ >= 2) {
        ime_poll_div_ = 0;
        RefreshInputMethodFast();
    }

    const core::PxRect mon = platform::DesktopHost::GetPrimaryMonitorRectPx();
    const float dpi = dock_surface_.DpiScale();
    const int bottom_zone_px = static_cast<int>(std::lround(58.0f * dpi));
    const int ime_zone_px = static_cast<int>(std::lround(78.0f * dpi));
    const int reveal_keep_px = static_cast<int>(std::lround(76.0f * dpi));
    const int mon_bottom = mon.y + mon.height;

    // Immediately dodge out of the way whenever a Chinese IME candidate bar appears near the bottom!
    if (platform::WindowTracker::IsImeCandidateOverlappingBottom(ime_zone_px, GetCurrentProcessId())) {
        edge_dwell_ticks_ = 0;
        undodge_clear_ticks_ = 0;
        hide_grace_ticks_ = 0;
        edge_revealed_ = false;
        if (!auto_dodged_) {
            auto_dodged_ = true;
            UpdateVisibility();
        }
        return;
    }

    const bool native_overflow_open = platform::SystemControls::IsNativeTrayOverflowOpen();

    // Preserve current dodge state across transient Win32 menus / null focus frames
    const HWND fg = GetForegroundWindow();
    if (auto_dodged_ && !native_overflow_open) {
        if (fg == nullptr) {
            return;
        }
        wchar_t fg_cls[64]{};
        if (GetClassNameW(fg, fg_cls, static_cast<int>(std::size(fg_cls))) > 0 &&
            wcscmp(fg_cls, L"#32768") == 0) {
            return;
        }
    }

    // Fullscreen game / borderless fullscreen / F11 / fullscreen video:
    // Match native Windows taskbar behavior — stay hidden and NEVER pop up on bottom-edge hover!
    if (!native_overflow_open &&
        platform::WindowTracker::IsForegroundFullscreenApp(GetCurrentProcessId())) {
        edge_dwell_ticks_ = 0;
        undodge_clear_ticks_ = 0;
        hide_grace_ticks_ = 0;
        edge_revealed_ = false;
        if (!auto_dodged_) {
            auto_dodged_ = true;
            UpdateVisibility();
        }
        return;
    }

    const bool has_fullscreen_or_max = platform::WindowTracker::HasMaximizedOrBottomOverlappingWindow(
        bottom_zone_px,
        GetCurrentProcessId());

    if (!has_fullscreen_or_max) {
        edge_dwell_ticks_ = 0;
        hide_grace_ticks_ = 0;
        if (auto_dodged_) {
            ++undodge_clear_ticks_;
            if (undodge_clear_ticks_ < 2) { // ~160ms stability check against transient popup flicker
                return;
            }
        }
        undodge_clear_ticks_ = 0;
        auto_dodged_ = false;
        edge_revealed_ = false;
        UpdateVisibility();
        return;
    }
    undodge_clear_ticks_ = 0;

    // Foreground window is maximized or fullscreen -> macOS auto-hide with gentle bottom-edge dwell!
    const bool mouse_down =
        (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
    const bool at_bottom_edge =
        !mouse_down &&
        cursor_px.x >= mon.x && cursor_px.x <= mon.x + mon.width &&
        cursor_px.y >= mon_bottom - 2;
    const bool in_dock_band =
        cursor_px.x >= mon.x && cursor_px.x <= mon.x + mon.width &&
        cursor_px.y >= mon_bottom - reveal_keep_px;
    const bool interaction_active =
        dock_hovering_ || status_hovering_ || preview_visible_ || context_menu_open_ ||
        favorites_popup_open_ || (flyout_mode_ != FlyoutMode::None) || native_overflow_open;

    if (at_bottom_edge) {
        if (!edge_revealed_) {
            ++edge_dwell_ticks_;
            if (edge_dwell_ticks_ >= 2) { // ~160ms gentle dwell prevents accidental brush-by popups
                edge_revealed_ = true;
                edge_dwell_ticks_ = 0;
            }
        }
        hide_grace_ticks_ = 0;
    } else {
        edge_dwell_ticks_ = 0;
        if (edge_revealed_) {
            if (in_dock_band || interaction_active) {
                hide_grace_ticks_ = 0;
            } else {
                ++hide_grace_ticks_;
                if (hide_grace_ticks_ >= 4) { // ~320ms smooth grace before auto-hiding
                    edge_revealed_ = false;
                    hide_grace_ticks_ = 0;
                }
            }
        }
    }

    const bool should_dodge = !edge_revealed_ && !interaction_active;
    if (should_dodge != auto_dodged_) {
        auto_dodged_ = should_dodge;
        UpdateVisibility();
        if (visible_) {
            RefreshState();
        }
    }
}

void BottomDockBar::UpdateVisibility() noexcept {
    const bool should_show = enabled_ && !suppressed_ && !auto_dodged_;
    if (should_show == visible_) {
        return;
    }
    visible_ = should_show;
    if (!visible_) {
        HideHoverPreview();
        HideSystemFlyout();
        if (dock_hwnd_) ShowWindow(dock_hwnd_, SW_HIDE);
        if (status_hwnd_) ShowWindow(status_hwnd_, SW_HIDE);
    } else {
        RepositionWindows();
        if (dock_hwnd_) {
            SetWindowPos(dock_hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        if (status_hwnd_) {
            SetWindowPos(status_hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        RenderDock();
        RenderStatus();
    }
}

void BottomDockBar::RefreshInputMethodFast() {
    const auto next = platform::SystemControls::QueryActiveInputMethod(GetCurrentProcessId());
    if (next != ime_snapshot_) {
        ime_snapshot_ = next;
        if (visible_) {
            RenderStatus();
        }
    }
}

void BottomDockBar::RefreshState() {
    if (!enabled_) return;

    telemetry_ = platform::SystemControls::QueryTelemetry();
    ime_snapshot_ = platform::SystemControls::QueryActiveInputMethod(GetCurrentProcessId());

    struct PolledGroup {
        std::string key_lower;
        std::string label_utf8;
        std::string launch_path_utf8;
        std::vector<HWND> live_hwnds;
        HWND mru_hwnd{nullptr};
        bool is_active{false};
        bool matched{false};
        std::uint64_t start_time_100ns{UINT64_MAX};
    };

    // 1. Poll live windows (returned in front-to-back Z-order, so first hit is MRU window)
    std::vector<PolledGroup> groups;
    auto live_wins = platform::WindowTracker::EnumerateUserWindows(GetCurrentProcessId());
    for (const auto& tw : live_wins) {
        if (callbacks_.is_window_in_active_space && !callbacks_.is_window_in_active_space(tw.hwnd)) {
            continue;
        }
        const std::string proc_key = LowerAscii(!tw.process_name_utf8.empty() ? tw.process_name_utf8 : tw.title_utf8);
        const std::string exe_norm = core::DockPinStore::NormalizePathKey(tw.exe_path_utf8);
        bool merged = false;
        for (auto& g : groups) {
            if (g.key_lower == proc_key ||
                (!exe_norm.empty() && core::DockPinStore::NormalizePathKey(g.launch_path_utf8) == exe_norm)) {
                g.live_hwnds.push_back(tw.hwnd);
                if (tw.is_active) g.is_active = true;
                merged = true;
                break;
            }
        }
        if (!merged) {
            PolledGroup g{};
            g.key_lower = proc_key;
            g.label_utf8 = !tw.process_name_utf8.empty() ? tw.process_name_utf8 : tw.title_utf8;
            g.launch_path_utf8 = tw.exe_path_utf8;
            g.live_hwnds.push_back(tw.hwnd);
            g.mru_hwnd = tw.hwnd;
            g.is_active = tw.is_active;
            groups.push_back(std::move(g));
        }
    }

    // 2. Update existing Dock entries IN-PLACE so app slot positions NEVER jump on focus change!
    std::vector<DockEntry> updated;
    updated.reserve(std::max<std::size_t>(entries_.size(), groups.size()));

    for (auto& existing : entries_) {
        const std::string existing_exe = core::DockPinStore::NormalizePathKey(existing.launch_path_utf8);
        PolledGroup* match = nullptr;
        for (auto& g : groups) {
            if (g.matched) continue;
            if (g.key_lower == existing.key_lower ||
                (!existing_exe.empty() && core::DockPinStore::NormalizePathKey(g.launch_path_utf8) == existing_exe)) {
                match = &g;
                break;
            }
        }
        if (match == nullptr) {
            continue; // App closed all windows -> remove cleanly without reordering survivors
        }
        match->matched = true;

        // Preserve stable discovery order of existing HWNDs; append newly opened HWNDs at the end
        std::vector<HWND> stable_hwnds;
        stable_hwnds.reserve(match->live_hwnds.size());
        for (HWND old_h : existing.hwnds) {
            if (std::find(match->live_hwnds.begin(), match->live_hwnds.end(), old_h) != match->live_hwnds.end()) {
                stable_hwnds.push_back(old_h);
            }
        }
        for (HWND cur_h : match->live_hwnds) {
            if (std::find(stable_hwnds.begin(), stable_hwnds.end(), cur_h) == stable_hwnds.end()) {
                stable_hwnds.push_back(cur_h);
            }
        }

        existing.hwnds = std::move(stable_hwnds);
        existing.mru_hwnd = match->mru_hwnd;
        existing.is_active = match->is_active;
        if (existing.launch_path_utf8.empty() && !match->launch_path_utf8.empty()) {
            existing.launch_path_utf8 = match->launch_path_utf8;
        }
        if (!existing.icon_bmp) {
            existing.icon_bmp = GetOrLoadIcon("run:" + existing.key_lower, existing.mru_hwnd, existing.launch_path_utf8);
        }
        updated.push_back(std::move(existing));
    }

    // 3. Append newly discovered apps at the right end (sorted by process start time on initial populate)
    std::vector<PolledGroup*> new_groups;
    for (auto& g : groups) {
        if (!g.matched) {
            g.start_time_100ns = QueryWindowProcessStartTime(g.mru_hwnd);
            new_groups.push_back(&g);
        }
    }
    std::stable_sort(new_groups.begin(), new_groups.end(), [](const PolledGroup* a, const PolledGroup* b) {
        if (a->start_time_100ns != b->start_time_100ns) {
            return a->start_time_100ns < b->start_time_100ns;
        }
        return a->key_lower < b->key_lower;
    });

    for (PolledGroup* g : new_groups) {
        if (updated.size() >= 14) break;
        DockEntry de{};
        de.key_lower = g->key_lower;
        de.label_utf8 = g->label_utf8;
        de.launch_path_utf8 = g->launch_path_utf8;
        // Reverse initial live_hwnds so older windows precede newer windows
        de.hwnds.assign(g->live_hwnds.rbegin(), g->live_hwnds.rend());
        de.mru_hwnd = g->mru_hwnd;
        de.is_active = g->is_active;
        de.icon_bmp = GetOrLoadIcon("run:" + de.key_lower, de.mru_hwnd, de.launch_path_utf8);
        updated.push_back(std::move(de));
    }

    entries_ = std::move(updated);

    // If a preview strip is currently open and its app closed all windows, dismiss cleanly
    if (preview_visible_ && preview_entry_idx_.has_value()) {
        if (*preview_entry_idx_ >= entries_.size() || entries_[*preview_entry_idx_].hwnds.empty()) {
            HideHoverPreview();
        } else {
            // Refresh live titles on open preview cards without disrupting Aero Peek
            const HWND fg = GetForegroundWindow();
            bool need_redraw = false;
            for (auto& card : preview_items_) {
                if (!IsWindow(card.hwnd)) continue;
                wchar_t tbuf[256]{};
                const int tlen = GetWindowTextW(card.hwnd, tbuf, static_cast<int>(std::size(tbuf)));
                std::string next_title = tlen > 0
                    ? platform::WideToUtf8(std::wstring(tbuf, static_cast<std::size_t>(tlen)))
                    : entries_[*preview_entry_idx_].label_utf8;
                const bool next_fg = (card.hwnd == fg && !IsIconic(card.hwnd));
                if (next_title != card.title_utf8 || next_fg != card.is_active_foreground) {
                    card.title_utf8 = std::move(next_title);
                    card.is_active_foreground = next_fg;
                    need_redraw = true;
                }
            }
            if (need_redraw) {
                RenderPreview();
            }
        }
    }

    if (visible_) {
        RepositionWindows();
        RenderDock();
        RenderStatus();
    }
}

void BottomDockBar::RepositionWindows() {
    const float dpi = platform::DesktopHost::GetWindowDpiScale(dock_hwnd_);
    dock_surface_.SetDpiScale(dpi);
    status_surface_.SetDpiScale(dpi);
    preview_surface_.SetDpiScale(dpi);
    sys_flyout_surface_.SetDpiScale(dpi);

    const core::PxRect area_px = platform::SystemControls::IsNativeTaskbarHidden()
        ? platform::DesktopHost::GetPrimaryMonitorRectPx()
        : platform::DesktopHost::GetPrimaryWorkAreaPx();
    const core::DipRect area_dip = core::ToDip(area_px, dpi);

    // Bottom-Right Liquid Glass Capsule (Native Win11 side-by-side IME Mode + Language | 2-line Clock/Date | Wi-Fi+Vol+Bat% | Power)
    float quick_w = 51.0f;
    if (telemetry_.battery_percent >= 100) {
        quick_w = 99.5f;
    } else if (telemetry_.battery_percent >= 10) {
        quick_w = 93.5f;
    } else if (telemetry_.battery_percent >= 0) {
        quick_w = 87.5f;
    }
    const float st_w = 208.0f + quick_w;
    status_card_dip_ = {st_w, kStatusCardH};

    // Main Center Tahoe Liquid Glass Dock (pure running apps + right-side Favorites button)
    const std::size_t n = entries_.size();
    constexpr float kPadX = 14.0f;
    constexpr float kDividerSpace = 14.0f;
    constexpr float kFolderBtn = 30.0f;
    const float apps_w = static_cast<float>(n) * kBaseIconDip +
                         static_cast<float>(n > 0 ? n - 1 : 0) * kIconGapDip;
    const float raw_w = n > 0
        ? (kPadX * 2.0f + apps_w + kDividerSpace + kFolderBtn)
        : (kPadX * 2.0f + kFolderBtn);
    const float dock_w = std::clamp(
        raw_w,
        54.0f,
        area_dip.width - st_w - 40.0f);
    dock_card_dip_ = {dock_w, kDockCardH};

    const float dock_card_x = area_dip.Left() + (area_dip.width - dock_w) * 0.5f;
    const float dock_card_y = area_dip.Bottom() - kDockCardH - 8.0f;

    const core::DipRect dock_outer{
        dock_card_x - kPadShadow,
        dock_card_y - kPadShadow - kTopHeadroom,
        dock_w + kPadShadow * 2.0f,
        kDockCardH + kPadShadow * 2.0f + kTopHeadroom,
    };
    const core::PxRect dock_outer_px = core::ToPx(dock_outer, dpi);
    const bool dock_already_vis = visible_ && dock_hwnd_ != nullptr && IsWindowVisible(dock_hwnd_);
    SetWindowPos(
        dock_hwnd_,
        dock_already_vis ? nullptr : HWND_TOPMOST,
        dock_outer_px.x,
        dock_outer_px.y,
        dock_outer_px.width,
        dock_outer_px.height,
        SWP_NOACTIVATE | (dock_already_vis ? SWP_NOZORDER : 0U) | (visible_ ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    (void)dock_surface_.Resize({dock_outer_px.width, dock_outer_px.height});
    dock_surface_.SetGlassCardRect({kPadShadow, kPadShadow + kTopHeadroom, dock_w, kDockCardH}, kDockRadius);

    const float st_x = area_dip.Right() - st_w - 14.0f;
    const float st_y = dock_card_y + (kDockCardH - kStatusCardH) * 0.5f;
    const core::DipRect st_outer{
        st_x - kPadShadow,
        st_y - kPadShadow,
        st_w + kPadShadow * 2.0f,
        kStatusCardH + kPadShadow * 2.0f,
    };
    const core::PxRect st_outer_px = core::ToPx(st_outer, dpi);
    const bool st_already_vis = visible_ && status_hwnd_ != nullptr && IsWindowVisible(status_hwnd_);
    SetWindowPos(
        status_hwnd_,
        st_already_vis ? nullptr : HWND_TOPMOST,
        st_outer_px.x,
        st_outer_px.y,
        st_outer_px.width,
        st_outer_px.height,
        SWP_NOACTIVATE | (st_already_vis ? SWP_NOZORDER : 0U) | (visible_ ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    (void)status_surface_.Resize({st_outer_px.width, st_outer_px.height});
    status_surface_.SetGlassCardRect({kPadShadow, kPadShadow, st_w, kStatusCardH}, kStatusRadius);
}

bool BottomDockBar::IsAnimating() const noexcept {
    return (visible_ && !hover_spring_.IsSettled()) ||
           (flyout_mode_ != FlyoutMode::None && !flyout_spring_.IsSettled());
}

bool BottomDockBar::TickAnimation(float dt_seconds) {
    bool moved = false;
    if (visible_ && hover_spring_.Step(dt_seconds)) {
        RenderDock();
        moved = true;
    }
    if (flyout_mode_ != FlyoutMode::None && flyout_spring_.Step(dt_seconds)) {
        const float p = std::clamp(flyout_spring_.Value(), 0.0f, 1.0f);
        const core::PxSize sz = sys_flyout_surface_.SizePx();
        sys_flyout_surface_.SetVisualTransform(
            0.95f + 0.05f * p,
            static_cast<float>(sz.width) * 0.5f,
            static_cast<float>(sz.height),
            p);
        moved = true;
    }
    return moved;
}

void BottomDockBar::DrawLiquidGlassCapsule(
    ID2D1DeviceContext* dc,
    bool has_live_blur,
    float w,
    float h,
    float radius) const noexcept {
    platform::ComPtr<ID2D1SolidColorBrush> sh;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.14f), &sh);
    for (int layer = 5; layer >= 1; --layer) {
        const float sp = static_cast<float>(layer) * 2.5f;
        const float yo = static_cast<float>(layer) * 2.1f;
        sh->SetOpacity(0.11f - static_cast<float>(layer) * 0.017f);
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(-sp, -sp + yo, w + sp, h + sp + yo), radius + sp * 0.35f, radius + sp * 0.35f),
            sh.Get());
    }

    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(0.0f, 0.0f, w, h), radius, radius);

    platform::ComPtr<ID2D1SolidColorBrush> base;
    dc->CreateSolidColorBrush(
        D2D1::ColorF(0.07f, 0.10f, 0.18f, has_live_blur ? 0.38f : 0.90f),
        &base);
    dc->FillRoundedRectangle(rr, base.Get());

    const D2D1_GRADIENT_STOP sheen_stops[3] = {
        {0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, has_live_blur ? 0.18f : 0.11f)},
        {0.42f, D2D1::ColorF(0.85f, 0.92f, 1.0f, 0.03f)},
        {1.00f, D2D1::ColorF(0.00f, 0.02f, 0.06f, 0.10f)},
    };
    platform::ComPtr<ID2D1GradientStopCollection> sheen_sc;
    if (SUCCEEDED(dc->CreateGradientStopCollection(sheen_stops, 3, &sheen_sc)) && sheen_sc) {
        platform::ComPtr<ID2D1LinearGradientBrush> sheen;
        if (SUCCEEDED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(0.0f, h)),
                sheen_sc.Get(),
                &sheen)) &&
            sheen) {
            dc->FillRoundedRectangle(rr, sheen.Get());
        }
    }

    platform::ComPtr<ID2D1SolidColorBrush> dark_ring;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.30f), &dark_ring);
    dc->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(-0.5f, -0.5f, w + 0.5f, h + 0.5f), radius + 0.5f, radius + 0.5f),
        dark_ring.Get(),
        1.0f);

    const D2D1_GRADIENT_STOP rim_stops[3] = {
        {0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.62f)},
        {0.35f, D2D1::ColorF(0.90f, 0.95f, 1.0f, 0.24f)},
        {1.00f, D2D1::ColorF(0.80f, 0.90f, 1.0f, 0.18f)},
    };
    platform::ComPtr<ID2D1GradientStopCollection> rim_sc;
    if (SUCCEEDED(dc->CreateGradientStopCollection(rim_stops, 3, &rim_sc)) && rim_sc) {
        platform::ComPtr<ID2D1LinearGradientBrush> rim;
        if (SUCCEEDED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(0.0f, h)),
                rim_sc.Get(),
                &rim)) &&
            rim) {
            dc->DrawRoundedRectangle(rr, rim.Get(), 1.25f);
        }
    }
}

void BottomDockBar::RenderDock() {
    if (!visible_) return;
    ID2D1DeviceContext* dc = dock_surface_.BeginDraw();
    if (!dc) return;

    const float w = dock_card_dip_.width;
    const float h = dock_card_dip_.height;
    const float ox = kPadShadow;
    const float oy = kPadShadow + kTopHeadroom;

    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    dc->SetTransform(D2D1::Matrix3x2F::Translation(ox, oy));

    DrawLiquidGlassCapsule(dc, dock_surface_.HasLiveBackdropBlur(), w, h, kDockRadius);

    platform::ComPtr<ID2D1SolidColorBrush> accent, text, soft_tile, tile_border, tooltip_bg;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.30f, 0.86f, 1.0f, 0.98f), &accent);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.97f, 0.98f, 1.0f, 0.98f), &text);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &soft_tile);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.26f), &tile_border);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.11f, 0.18f, 0.88f), &tooltip_bg);

    const float mag_amt = std::clamp(hover_spring_.Value(), 0.0f, 1.0f);
    const float max_scale = 1.0f + 0.10f * mag_amt;
    const float icon_cy = 21.0f; // Centered cleanly inside 46 DIP bar above running dot at y=42.5

    icon_slots_ = core::DockLayoutMath::ComputeMagnifiedSlots(
        entries_.size(),
        14.0f,
        kBaseIconDip,
        kIconGapDip,
        35.0f,
        dock_hovering_ || mag_amt > 0.01f,
        dock_pointer_x_dip_,
        max_scale,
        48.0f);

    for (std::size_t i = 0; i < entries_.size() && i < icon_slots_.size(); ++i) {
        const auto& e = entries_[i];
        auto& s = icon_slots_[i];
        const float sz = s.rect_dip.width;
        // Keep magnified icon strictly centered in-place so it NEVER overflows the 46 DIP Dock bar!
        s.rect_dip = {s.center_x_dip - sz * 0.5f, icon_cy - sz * 0.5f, sz, sz};

        const bool show_tile =
            (hovered_entry_.has_value() && *hovered_entry_ == i) ||
            (preview_visible_ && preview_entry_idx_.has_value() && *preview_entry_idx_ == i);
        if (show_tile) {
            const core::DipRect glow{s.center_x_dip - 17.0f, 4.0f, 34.0f, 34.0f};
            dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(glow), 9.0f, 9.0f), soft_tile.Get());
        }

        if (e.icon_bmp != nullptr) {
            dc->DrawBitmap(e.icon_bmp.Get(), ToD2D(s.rect_dip), 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        } else {
            dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(s.rect_dip), 8.5f, 8.5f), soft_tile.Get());
            const wchar_t app_g[] = L"\uE737";
            dc->DrawTextW(app_g, 1, icon_format_.Get(), ToD2D(s.rect_dip), text.Get());
        }

        if (!e.hwnds.empty()) {
            const float dy = h - 3.6f;
            if (e.is_active && e.hwnds.size() >= 2) {
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(s.center_x_dip - 7.5f, dy - 1.3f, s.center_x_dip + 2.5f, dy + 1.3f), 1.3f, 1.3f),
                    accent.Get());
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(s.center_x_dip + 6.0f, dy), 1.55f, 1.55f), accent.Get());
            } else if (e.is_active) {
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(s.center_x_dip - 6.0f, dy - 1.3f, s.center_x_dip + 6.0f, dy + 1.3f), 1.3f, 1.3f),
                    accent.Get());
            } else if (e.hwnds.size() >= 2) {
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(s.center_x_dip - 3.0f, dy), 1.6f, 1.6f), text.Get());
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(s.center_x_dip + 3.0f, dy), 1.6f, 1.6f), text.Get());
            } else {
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(s.center_x_dip, dy), 1.75f, 1.75f), text.Get());
            }
        }
    }

    folder_btn_rect_ = {w - 14.0f - 30.0f, (h - 30.0f) * 0.5f, 30.0f, 30.0f};
    if (!entries_.empty()) {
        const float div_x = folder_btn_rect_.x - 7.5f;
        dc->DrawLine(D2D1::Point2F(div_x, 11.0f), D2D1::Point2F(div_x, h - 11.0f), tile_border.Get(), 0.85f);
    }

    const bool fav_lit = hover_folder_btn_ || favorites_popup_open_;
    const D2D1_ROUNDED_RECT frr = D2D1::RoundedRect(ToD2D(folder_btn_rect_), 9.0f, 9.0f);
    dc->FillRoundedRectangle(frr, soft_tile.Get());
    dc->DrawRoundedRectangle(frr, fav_lit ? accent.Get() : tile_border.Get(), fav_lit ? 1.25f : 0.9f);
    const wchar_t fld_g[] = L"\uE8A9";
    dc->DrawTextW(fld_g, 1, icon_format_.Get(), ToD2D(folder_btn_rect_), fav_lit ? accent.Get() : text.Get());

    if (!preview_visible_ && (hovered_entry_.has_value() || hover_folder_btn_)) {
        std::string tip_utf8;
        float tip_cx = 0.0f;
        constexpr float tip_bottom = -6.0f;
        if (hovered_entry_.has_value() && *hovered_entry_ < entries_.size() && *hovered_entry_ < icon_slots_.size()) {
            tip_utf8 = entries_[*hovered_entry_].label_utf8;
            tip_cx = icon_slots_[*hovered_entry_].center_x_dip;
        } else if (hover_folder_btn_) {
            tip_utf8 = "常用应用";
            tip_cx = folder_btn_rect_.Center().x;
        }
        if (!tip_utf8.empty()) {
            const std::wstring wtip = platform::Utf8ToWide(tip_utf8);
            const float tip_w = std::clamp(static_cast<float>(wtip.size()) * 9.5f + 22.0f, 56.0f, 150.0f);
            const float tip_h = 24.0f;
            const float tx = std::clamp(tip_cx - tip_w * 0.5f, 2.0f, w - tip_w - 2.0f);
            const float ty = std::max(-kTopHeadroom + 2.0f, tip_bottom - tip_h);
            const D2D1_ROUNDED_RECT trr = D2D1::RoundedRect(D2D1::RectF(tx, ty, tx + tip_w, ty + tip_h), 12.0f, 12.0f);
            dc->FillRoundedRectangle(trr, tooltip_bg.Get());
            dc->DrawRoundedRectangle(trr, tile_border.Get(), 0.9f);
            dc->DrawTextW(wtip.c_str(), static_cast<UINT32>(wtip.size()), tooltip_format_.Get(), trr.rect, text.Get());
        }
    }

    (void)dock_surface_.EndDrawAndPresent(false);
}

BottomDockBar::StatusZone BottomDockBar::HitTestStatusZone(core::DipPoint pt) const noexcept {
    if (st_mode_rect_.Contains(pt)) return StatusZone::ModeDot;
    if (st_tray_rect_.Contains(pt)) return StatusZone::TrayOverflow;
    if (st_ime_mode_rect_.width > 0.5f && st_ime_mode_rect_.Contains(pt)) return StatusZone::ImeMode;
    if (st_ime_lang_rect_.Contains(pt)) return StatusZone::ImeLang;
    if (st_clock_rect_.Contains(pt)) return StatusZone::ClockDate;
    if (st_quick_rect_.Contains(pt)) return StatusZone::QuickCluster;
    if (st_power_rect_.Contains(pt)) return StatusZone::PowerBtn;
    return StatusZone::None;
}

void BottomDockBar::RenderStatus() {
    if (!visible_) return;
    ID2D1DeviceContext* dc = status_surface_.BeginDraw();
    if (!dc) return;

    const float w = status_card_dip_.width;
    const float h = status_card_dip_.height;
    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    dc->SetTransform(D2D1::Matrix3x2F::Translation(kPadShadow, kPadShadow));

    DrawLiquidGlassCapsule(dc, status_surface_.HasLiveBackdropBlur(), w, h, kStatusRadius);

    platform::ComPtr<ID2D1SolidColorBrush> accent, text, muted, hover_bg, active_bg, div_brush;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.30f, 0.86f, 1.0f, 0.98f), &accent);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.97f, 0.98f, 1.0f, 0.98f), &text);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.76f, 0.82f, 0.92f, 0.80f), &muted);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &hover_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.22f, 0.64f, 0.88f, 0.28f), &active_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.20f), &div_brush);

    // Compute distinct interactive zones aligned with Native Windows 11 SystemTray
    const bool has_bat = telemetry_.battery_percent >= 0;
    st_mode_rect_ = {5.0f, 6.0f, 18.0f, h - 12.0f};
    st_tray_rect_ = {24.0f, 5.0f, 24.0f, h - 10.0f};
    if (ime_snapshot_.has_mode_badge && !ime_snapshot_.mode_badge_utf8.empty()) {
        st_ime_mode_rect_ = {49.0f, 5.0f, 24.0f, h - 10.0f};
        st_ime_lang_rect_ = {74.0f, 5.0f, 26.0f, h - 10.0f};
    } else {
        st_ime_mode_rect_ = {};
        st_ime_lang_rect_ = {51.0f, 5.0f, 47.0f, h - 10.0f};
    }
    st_clock_rect_ = {105.0f, 4.0f, 60.0f, h - 8.0f};
    st_power_rect_ = {w - 33.0f, 5.0f, 28.0f, h - 10.0f};
    st_quick_rect_ = {170.0f, 4.0f, st_power_rect_.x - 5.0f - 170.0f, h - 8.0f};

    // Zone 1: Mode dot
    if (hov_status_zone_ == StatusZone::ModeDot) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(st_mode_rect_), 8.0f, 8.0f), hover_bg.Get());
    }
    dc->FillEllipse(
        D2D1::Ellipse(D2D1::Point2F(st_mode_rect_.Center().x, h * 0.5f), 3.6f, 3.6f),
        peek_desktop_active_ ? accent.Get() : muted.Get());

    // Zone 2: ^ Background Tray Overflow (Left-click -> Native Win11 Overflow; Right-click -> Liquid Glass Background Apps)
    const bool tray_active =
        flyout_mode_ == FlyoutMode::BackgroundApps || platform::SystemControls::IsNativeTrayOverflowOpen();
    if (tray_active) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(st_tray_rect_), 8.0f, 8.0f), active_bg.Get());
    } else if (hov_status_zone_ == StatusZone::TrayOverflow) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(st_tray_rect_), 8.0f, 8.0f), hover_bg.Get());
    }
    const wchar_t tray_g[] = L"\uE70E";
    dc->DrawTextW(
        tray_g,
        1,
        status_icon_format_.Get(),
        ToD2D(st_tray_rect_),
        (tray_active || hov_status_zone_ == StatusZone::TrayOverflow) ? accent.Get() : text.Get());

    // Zone 3: Native Windows 11 Side-by-Side Input Indicator (SystemTray.IMEButton + SystemTray.InputIndicatorButton)
    if (st_ime_mode_rect_.width > 0.5f) {
        if (hov_status_zone_ == StatusZone::ImeMode) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(st_ime_mode_rect_), 8.0f, 8.0f), hover_bg.Get());
        }
        const std::wstring wmode = platform::Utf8ToWide(ime_snapshot_.mode_badge_utf8);
        dc->DrawTextW(
            wmode.c_str(),
            static_cast<UINT32>(wmode.size()),
            status_ime_format_.Get(),
            ToD2D(st_ime_mode_rect_),
            hov_status_zone_ == StatusZone::ImeMode ? accent.Get() : text.Get());
    }

    if (hov_status_zone_ == StatusZone::ImeLang) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(st_ime_lang_rect_), 8.0f, 8.0f), hover_bg.Get());
    }
    const std::wstring wl1 = platform::Utf8ToWide(
        ime_snapshot_.lang_line1_utf8.empty() ? "ENG" : ime_snapshot_.lang_line1_utf8);
    if (!ime_snapshot_.lang_line2_utf8.empty()) {
        const std::wstring wl2 = platform::Utf8ToWide(ime_snapshot_.lang_line2_utf8);
        dc->DrawTextW(
            wl1.c_str(),
            static_cast<UINT32>(wl1.size()),
            status_date_format_.Get(),
            D2D1::RectF(st_ime_lang_rect_.x, st_ime_lang_rect_.y + 1.0f, st_ime_lang_rect_.Right(), st_ime_lang_rect_.y + 16.5f),
            hov_status_zone_ == StatusZone::ImeLang ? accent.Get() : text.Get());
        dc->DrawTextW(
            wl2.c_str(),
            static_cast<UINT32>(wl2.size()),
            status_date_format_.Get(),
            D2D1::RectF(st_ime_lang_rect_.x, st_ime_lang_rect_.y + 15.0f, st_ime_lang_rect_.Right(), st_ime_lang_rect_.Bottom() - 0.5f),
            muted.Get());
    } else {
        const bool is_ascii_code = wl1.size() >= 2 && wl1[0] < 128U;
        dc->DrawTextW(
            wl1.c_str(),
            static_cast<UINT32>(wl1.size()),
            is_ascii_code ? status_time_format_.Get() : status_ime_format_.Get(),
            ToD2D(st_ime_lang_rect_),
            hov_status_zone_ == StatusZone::ImeLang ? accent.Get() : text.Get());
    }

    // Subtle divider between Native Input Indicator and Clock
    dc->DrawLine(
        D2D1::Point2F(102.5f, 12.0f),
        D2D1::Point2F(102.5f, h - 12.0f),
        div_brush.Get(),
        0.75f);

    // Zone 4: Two-line Clock + Short Date (Click -> Liquid Glass Calendar Flyout!)
    if (flyout_mode_ == FlyoutMode::Calendar) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(st_clock_rect_), 9.0f, 9.0f), active_bg.Get());
    } else if (hov_status_zone_ == StatusZone::ClockDate) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(st_clock_rect_), 9.0f, 9.0f), hover_bg.Get());
    }
    const std::wstring wtime = platform::Utf8ToWide(telemetry_.time_hhmm.empty() ? "00:00" : telemetry_.time_hhmm);
    const std::wstring wshort = platform::Utf8ToWide(telemetry_.short_date);
    dc->DrawTextW(wtime.c_str(), static_cast<UINT32>(wtime.size()), status_time_format_.Get(), D2D1::RectF(st_clock_rect_.x, st_clock_rect_.y + 1.5f, st_clock_rect_.Right(), st_clock_rect_.y + 18.0f), text.Get());
    dc->DrawTextW(wshort.c_str(), static_cast<UINT32>(wshort.size()), status_date_format_.Get(), D2D1::RectF(st_clock_rect_.x, st_clock_rect_.y + 16.5f, st_clock_rect_.Right(), st_clock_rect_.Bottom() - 1.0f), muted.Get());

    // Subtle divider between Clock and Quick Cluster
    dc->DrawLine(D2D1::Point2F(st_clock_rect_.Right() + 2.5f, 11.0f), D2D1::Point2F(st_clock_rect_.Right() + 2.5f, h - 11.0f), div_brush.Get(), 0.8f);

    // Zone 5: Wi-Fi + Volume + Battery% Cluster (Click -> Rich Liquid Glass Quick Hub!)
    if (flyout_mode_ == FlyoutMode::QuickHub) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(st_quick_rect_), 9.0f, 9.0f), active_bg.Get());
    } else if (hov_status_zone_ == StatusZone::QuickCluster) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(st_quick_rect_), 9.0f, 9.0f), hover_bg.Get());
    }
    float qx = st_quick_rect_.x + 4.0f;
    const wchar_t wifi_g[] = {telemetry_.wifi_connected ? L'\uE701' : L'\uF384', L'\0'};
    dc->DrawTextW(wifi_g, 1, status_icon_format_.Get(), D2D1::RectF(qx, 0.0f, qx + 21.0f, h), telemetry_.wifi_connected ? text.Get() : muted.Get());
    qx += 21.5f;

    const wchar_t vol_g[] = {telemetry_.master_muted || telemetry_.master_volume < 0.01f ? L'\uE74F' : L'\uE767', L'\0'};
    dc->DrawTextW(vol_g, 1, status_icon_format_.Get(), D2D1::RectF(qx, 0.0f, qx + 21.0f, h), text.Get());
    qx += 21.5f;

    if (has_bat) {
        const wchar_t bat_g[] = {telemetry_.battery_charging ? L'\uE83E' : L'\uE83F', L'\0'};
        dc->DrawTextW(bat_g, 1, status_icon_format_.Get(), D2D1::RectF(qx, 0.0f, qx + 19.0f, h), telemetry_.battery_charging ? accent.Get() : text.Get());
        const std::wstring pct = platform::Utf8ToWide(std::format("{}%", telemetry_.battery_percent));
        dc->DrawTextW(pct.c_str(), static_cast<UINT32>(pct.size()), status_pct_format_.Get(), D2D1::RectF(qx + 18.5f, 0.0f, st_quick_rect_.Right() - 2.0f, h), muted.Get());
    }

    // Subtle divider + Zone 6: Dedicated Power / System T1 Button
    dc->DrawLine(D2D1::Point2F(st_power_rect_.x - 2.5f, 11.0f), D2D1::Point2F(st_power_rect_.x - 2.5f, h - 11.0f), div_brush.Get(), 0.8f);
    if (flyout_mode_ == FlyoutMode::Power) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(st_power_rect_), 9.0f, 9.0f), active_bg.Get());
    } else if (hov_status_zone_ == StatusZone::PowerBtn) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(st_power_rect_), 9.0f, 9.0f), hover_bg.Get());
    }
    const wchar_t pwr_g[] = L"\uE7E8";
    dc->DrawTextW(pwr_g, 1, status_icon_format_.Get(), ToD2D(st_power_rect_), (flyout_mode_ == FlyoutMode::Power || hov_status_zone_ == StatusZone::PowerBtn) ? accent.Get() : text.Get());

    (void)status_surface_.EndDrawAndPresent(false);
}

void BottomDockBar::OpenFlyout(FlyoutMode mode) {
    if (mode == FlyoutMode::None || flyout_mode_ == mode) {
        HideSystemFlyout();
        return;
    }

    HideHoverPreview();
    platform::SystemControls::DismissNativeShellFlyouts();
    telemetry_ = platform::SystemControls::QueryTelemetry();
    ime_snapshot_ = platform::SystemControls::QueryActiveInputMethod(GetCurrentProcessId());
    if (mode == FlyoutMode::QuickHub) {
        media_ = platform::SystemControls::QueryMediaSession();
        const float h = media_.has_session ? 366.0f : 284.0f;
        flyout_size_dip_ = {340.0f, h};
    } else if (mode == FlyoutMode::Calendar) {
        cal_year_ = telemetry_.year;
        cal_month_ = telemetry_.month;
        flyout_size_dip_ = {312.0f, 326.0f};
    } else if (mode == FlyoutMode::BackgroundApps) {
        bg_apps_.clear();
        auto apps = platform::SystemControls::QueryBackgroundTrayApps();
        const std::size_t cap = std::min<std::size_t>(apps.size(), 16);
        bg_apps_.reserve(cap);
        for (std::size_t i = 0; i < cap; ++i) {
            BgAppRow row{};
            row.icon_bmp = GetOrLoadIcon("bg:" + apps[i].exe_path_utf8, apps[i].hwnd, apps[i].exe_path_utf8);
            row.app = std::move(apps[i]);
            bg_apps_.push_back(std::move(row));
        }
        const std::size_t rows = bg_apps_.empty() ? 1 : (bg_apps_.size() + 3) / 4;
        const float grid_h = static_cast<float>(rows) * 50.0f + static_cast<float>(rows > 0 ? rows - 1 : 0) * 8.0f;
        flyout_size_dip_ = {252.0f, std::clamp(40.0f + grid_h + 18.0f, 114.0f, 340.0f)};
    } else {
        // P1: macOS Tahoe Apple-Menu-Style Vertical Liquid Glass System & Power Menu
        power_dropdown_open_ = false;
        flyout_size_dip_ = {248.0f, 240.0f};
    }

    const float dpi = status_surface_.DpiScale();
    RECT st_rc{};
    GetWindowRect(status_hwnd_, &st_rc);
    const float st_right_dip = static_cast<float>(st_rc.right) / dpi - kPadShadow;
    const float st_top_dip = static_cast<float>(st_rc.top) / dpi + kPadShadow;

    const core::PxRect area_px = platform::DesktopHost::GetPrimaryMonitorRectPx();
    const core::DipRect area_dip = core::ToDip(area_px, dpi);
    const float fx = std::clamp(st_right_dip - flyout_size_dip_.width, area_dip.Left() + 12.0f, area_dip.Right() - flyout_size_dip_.width - 12.0f);
    const float fy = std::max(area_dip.Top() + 12.0f, st_top_dip - flyout_size_dip_.height - 12.0f);

    flyout_screen_card_dip_ = {fx, fy, flyout_size_dip_.width, flyout_size_dip_.height};

    const core::DipRect outer{
        fx - kPadShadow,
        fy - kPadShadow,
        flyout_size_dip_.width + kPadShadow * 2.0f,
        flyout_size_dip_.height + kPadShadow * 2.0f,
    };
    const core::PxRect outer_px = core::ToPx(outer, dpi);

    SetWindowPos(sys_flyout_hwnd_, HWND_TOPMOST, outer_px.x, outer_px.y, outer_px.width, outer_px.height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    (void)sys_flyout_surface_.Resize({outer_px.width, outer_px.height});
    sys_flyout_surface_.SetGlassCardRect({kPadShadow, kPadShadow, flyout_size_dip_.width, flyout_size_dip_.height}, 18.0f);

    flyout_mode_ = mode;
    hov_power_btn_.reset();
    hov_power_combo_ = false;
    hov_power_drop_.reset();
    armed_danger_btn_.reset();
    hov_qh_tile_.reset();
    hov_qh_media_.reset();
    hov_qh_vol_icon_ = false;
    hov_qh_native_qs_ = false;
    hov_qh_all_settings_ = false;
    active_slider_ = DragSlider::None;
    hov_cal_prev_ = false;
    hov_cal_next_ = false;
    hov_cal_today_ = false;
    hov_cal_notif_ = false;
    hov_bg_row_.reset();
    hov_bg_close_.reset();
    armed_bg_kill_.reset();
    hov_bg_native_tray_ = false;
    hov_bg_settings_ = false;

    if (mode == FlyoutMode::QuickHub || mode == FlyoutMode::Calendar) {
        SetTimer(sys_flyout_hwnd_, kTimerFlyoutLiveTick, 1000, nullptr);
    } else {
        KillTimer(sys_flyout_hwnd_, kTimerFlyoutLiveTick);
    }
    flyout_prev_mouse_down_ = AnyMouseButtonDown();
    flyout_opened_tick_ = GetTickCount64();
    SetTimer(sys_flyout_hwnd_, kTimerFlyoutWatch, 35, nullptr);

    flyout_spring_.SnapTo(0.0f);
    flyout_spring_.SetTarget(1.0f);
    sys_flyout_surface_.SetVisualTransform(0.95f, static_cast<float>(outer_px.width) * 0.5f, static_cast<float>(outer_px.height), 0.0f);

    platform::WindowTracker::ActivateWindow(sys_flyout_hwnd_);
    if (GetForegroundWindow() == sys_flyout_hwnd_) {
        SetFocus(sys_flyout_hwnd_);
    }
    RenderStatus();
    RenderFlyout();
}

void BottomDockBar::SetPowerDropdownOpen(bool open) {
    if (flyout_mode_ != FlyoutMode::Power || power_dropdown_open_ == open) {
        return;
    }
    power_dropdown_open_ = open;
    armed_danger_btn_.reset();
    hov_power_drop_.reset();
    flyout_size_dip_ = {248.0f, open ? 372.0f : 240.0f};

    const float dpi = status_surface_.DpiScale();
    RECT st_rc{};
    GetWindowRect(status_hwnd_, &st_rc);
    const float st_right_dip = static_cast<float>(st_rc.right) / dpi - kPadShadow;
    const float st_top_dip = static_cast<float>(st_rc.top) / dpi + kPadShadow;

    const core::PxRect area_px = platform::DesktopHost::GetPrimaryMonitorRectPx();
    const core::DipRect area_dip = core::ToDip(area_px, dpi);
    const float fx = std::clamp(
        st_right_dip - flyout_size_dip_.width,
        area_dip.Left() + 12.0f,
        area_dip.Right() - flyout_size_dip_.width - 12.0f);
    const float fy = std::max(
        area_dip.Top() + 12.0f,
        st_top_dip - flyout_size_dip_.height - 12.0f);

    flyout_screen_card_dip_ = {fx, fy, flyout_size_dip_.width, flyout_size_dip_.height};
    const core::DipRect outer{
        fx - kPadShadow,
        fy - kPadShadow,
        flyout_size_dip_.width + kPadShadow * 2.0f,
        flyout_size_dip_.height + kPadShadow * 2.0f,
    };
    const core::PxRect outer_px = core::ToPx(outer, dpi);

    SetWindowPos(
        sys_flyout_hwnd_,
        HWND_TOPMOST,
        outer_px.x,
        outer_px.y,
        outer_px.width,
        outer_px.height,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);
    (void)sys_flyout_surface_.Resize({outer_px.width, outer_px.height});
    sys_flyout_surface_.SetGlassCardRect(
        {kPadShadow, kPadShadow, flyout_size_dip_.width, flyout_size_dip_.height},
        18.0f);

    const float p = std::clamp(flyout_spring_.Value(), 0.0f, 1.0f);
    sys_flyout_surface_.SetVisualTransform(
        0.95f + 0.05f * p,
        static_cast<float>(outer_px.width) * 0.5f,
        static_cast<float>(outer_px.height),
        p);

    RenderFlyout();
    POINT cur{};
    if (GetCursorPos(&cur)) {
        ScreenToClient(sys_flyout_hwnd_, &cur);
        const core::DipPoint raw = core::ToDip(core::PxPoint{cur.x, cur.y}, sys_flyout_surface_.DpiScale());
        const core::DipPoint pt{raw.x - kPadShadow, raw.y - kPadShadow};
        hov_power_btn_.reset();
        for (std::size_t i = 0; i < power_sys_rects_.size(); ++i) {
            if (power_sys_rects_[i].Contains(pt)) {
                hov_power_btn_ = i;
                break;
            }
        }
        hov_power_combo_ = power_combo_rect_.Contains(pt);
        hov_power_drop_.reset();
        if (power_dropdown_open_) {
            for (std::size_t i = 0; i < power_drop_rects_.size(); ++i) {
                if (power_drop_rects_[i].Contains(pt)) {
                    hov_power_drop_ = i;
                    break;
                }
            }
        }
        RenderFlyout();
    }
}

void BottomDockBar::HideSystemFlyout() noexcept {
    if (flyout_mode_ == FlyoutMode::None) return;
    flyout_mode_ = FlyoutMode::None;
    active_slider_ = DragSlider::None;
    power_dropdown_open_ = false;
    hov_power_combo_ = false;
    hov_power_drop_.reset();
    armed_danger_btn_.reset();
    flyout_spring_.SnapTo(0.0f);
    if (sys_flyout_hwnd_) {
        KillTimer(sys_flyout_hwnd_, kTimerFlyoutLiveTick);
        KillTimer(sys_flyout_hwnd_, kTimerFlyoutWatch);
        ShowWindow(sys_flyout_hwnd_, SW_HIDE);
    }
    if (visible_) {
        RenderStatus();
    }
}

void BottomDockBar::RenderFlyout() {
    if (flyout_mode_ == FlyoutMode::None) return;
    ID2D1DeviceContext* dc = sys_flyout_surface_.BeginDraw();
    if (!dc) return;

    const float w = flyout_size_dip_.width;
    const float h = flyout_size_dip_.height;
    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    dc->SetTransform(D2D1::Matrix3x2F::Translation(kPadShadow, kPadShadow));

    DrawLiquidGlassCapsule(dc, sys_flyout_surface_.HasLiveBackdropBlur(), w, h, 18.0f);

    if (flyout_mode_ == FlyoutMode::QuickHub) {
        RenderQuickHubFlyout(dc, w, h);
    } else if (flyout_mode_ == FlyoutMode::Calendar) {
        RenderCalendarFlyout(dc, w, h);
    } else if (flyout_mode_ == FlyoutMode::BackgroundApps) {
        RenderBackgroundAppsFlyout(dc, w, h);
    } else if (flyout_mode_ == FlyoutMode::Power) {
        RenderPowerFlyout(dc, w, h);
    }

    (void)sys_flyout_surface_.EndDrawAndPresent(false);
}

void BottomDockBar::RenderBackgroundAppsFlyout(ID2D1DeviceContext* dc, float w, float h) {
    platform::ComPtr<ID2D1SolidColorBrush> tile_bg, hov_bg, text, muted, accent, div_b;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.065f), &tile_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.17f), &hov_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.97f, 0.98f, 1.0f, 0.98f), &text);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.75f, 0.82f, 0.92f, 0.80f), &muted);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.30f, 0.86f, 1.0f, 0.98f), &accent);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &div_b);

    constexpr float kPad = 14.0f;
    constexpr float kCell = 50.0f;
    constexpr float kGap = 8.0f;
    float y = 10.0f;

    // Header: shows hovered app name cleanly, or default "后台应用"
    const std::wstring hdr = (hov_bg_row_.has_value() && *hov_bg_row_ < bg_apps_.size())
        ? platform::Utf8ToWide(bg_apps_[*hov_bg_row_].app.name_utf8)
        : L"后台应用";
    dc->DrawTextW(
        hdr.c_str(),
        static_cast<UINT32>(hdr.size()),
        flyout_title_format_.Get(),
        D2D1::RectF(kPad, y, w - kPad - 26.0f, y + 20.0f),
        hov_bg_row_.has_value() ? accent.Get() : text.Get());

    // Compact top-right gear icon -> Taskbar tray settings
    bg_settings_rect_ = {w - kPad - 22.0f, y - 1.0f, 22.0f, 22.0f};
    bg_native_tray_rect_ = {};
    if (hov_bg_settings_) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(bg_settings_rect_), 6.0f, 6.0f), hov_bg.Get());
    }
    const wchar_t gear_g[] = L"\uE713";
    dc->DrawTextW(gear_g, 1, status_icon_format_.Get(), ToD2D(bg_settings_rect_), hov_bg_settings_ ? text.Get() : muted.Get());

    y += 26.0f;
    dc->DrawLine(D2D1::Point2F(kPad, y), D2D1::Point2F(w - kPad, y), div_b.Get(), 0.75f);
    y += 10.0f;

    if (bg_apps_.empty()) {
        const std::wstring empty_txt = L"暂无后台应用";
        dc->DrawTextW(empty_txt.c_str(), static_cast<UINT32>(empty_txt.size()), sys_label_format_.Get(), D2D1::RectF(kPad, y, w - kPad, h - 10.0f), muted.Get());
        return;
    }

    // 4-column Liquid Glass Tray Icon Grid (Windows 11 overflow layout, zero native taskbar flash!)
    for (std::size_t i = 0; i < bg_apps_.size(); ++i) {
        auto& r = bg_apps_[i];
        const std::size_t col = i % 4;
        const std::size_t row = i / 4;
        const float cx = kPad + static_cast<float>(col) * (kCell + kGap);
        const float cy = y + static_cast<float>(row) * (kCell + kGap);
        r.row_rect = {cx, cy, kCell, kCell};
        r.close_rect = {};

        const bool hov = hov_bg_row_.has_value() && *hov_bg_row_ == i;
        const D2D1_ROUNDED_RECT trr = D2D1::RoundedRect(ToD2D(r.row_rect), 12.0f, 12.0f);
        dc->FillRoundedRectangle(trr, hov ? hov_bg.Get() : tile_bg.Get());
        if (hov) {
            dc->DrawRoundedRectangle(trr, div_b.Get(), 0.9f);
        }

        const D2D1_RECT_F icon_rc = D2D1::RectF(cx + 11.0f, cy + 9.0f, cx + 39.0f, cy + 37.0f);
        if (r.icon_bmp != nullptr) {
            dc->DrawBitmap(r.icon_bmp.Get(), icon_rc, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        } else {
            const wchar_t g[] = L"\uE737";
            dc->DrawTextW(g, 1, icon_format_.Get(), icon_rc, text.Get());
        }

        // Subtle bottom dot for tray-resident background apps
        if (r.app.is_background_only) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + kCell * 0.5f, cy + kCell - 5.5f), 2.0f, 2.0f), accent.Get());
        }
    }
}

void BottomDockBar::RenderQuickHubFlyout(ID2D1DeviceContext* dc, float w, float h) {
    platform::ComPtr<ID2D1SolidColorBrush> tile_bg, active_tile, hov_bg, track_bg, text, muted, accent, div_b;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.075f), &tile_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.14f, 0.48f, 0.84f, 0.50f), &active_tile);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &hov_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &track_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.97f, 0.98f, 1.0f, 0.98f), &text);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.75f, 0.82f, 0.92f, 0.82f), &muted);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.30f, 0.86f, 1.0f, 0.98f), &accent);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &div_b);

    constexpr float kPad = 14.0f;
    constexpr float kGap = 10.0f;
    const float inner_w = w - kPad * 2.0f;
    const float col_w = (inner_w - kGap) * 0.5f;
    float y = kPad;

    // 1. 2x2 Real Live Status Tiles (Wi-Fi SSID, Bluetooth, Battery+Time, CPU/RAM)
    const std::string wifi_sub = telemetry_.wifi_connected
        ? (!telemetry_.wifi_ssid_utf8.empty() ? telemetry_.wifi_ssid_utf8 : "已连接")
        : "未连接";
    std::string bat_sub = "交流电源";
    if (telemetry_.battery_percent >= 0) {
        if (telemetry_.battery_charging) {
            bat_sub = std::format("{}% · 充电中", telemetry_.battery_percent);
        } else if (telemetry_.battery_life_minutes > 0) {
            const int hrs = telemetry_.battery_life_minutes / 60;
            const int mins = telemetry_.battery_life_minutes % 60;
            bat_sub = hrs > 0
                ? std::format("{}% · {}h{}m", telemetry_.battery_percent, hrs, mins)
                : std::format("{}% · {}分钟", telemetry_.battery_percent, mins);
        } else {
            bat_sub = std::format("{}% · 使用电池", telemetry_.battery_percent);
        }
    }
    const std::string sys_sub = std::format("CPU {:.0f}% · RAM {:.0f}%", telemetry_.cpu_percent, telemetry_.ram_percent);

    struct HubTile {
        const wchar_t* glyph;
        std::string title;
        std::string sub;
        bool active;
    };
    const HubTile tiles[4] = {
        {telemetry_.wifi_connected ? L"\uE701" : L"\uF384", "Wi-Fi", wifi_sub, telemetry_.wifi_connected},
        {L"\uE702", "蓝牙", "设备与连接", false},
        {telemetry_.battery_charging ? L"\uE83E" : L"\uE83F", "电池与电源", bat_sub, telemetry_.battery_charging},
        {L"\uE9D9", "系统性能", sys_sub, false},
    };

    for (std::size_t i = 0; i < 4; ++i) {
        const float tx = kPad + static_cast<float>(i % 2) * (col_w + kGap);
        const float ty = y + static_cast<float>(i / 2) * (56.0f + kGap);
        qh_tile_rects_[i] = {tx, ty, col_w, 56.0f};
        const bool hov = hov_qh_tile_.has_value() && *hov_qh_tile_ == i;
        const D2D1_ROUNDED_RECT trr = D2D1::RoundedRect(ToD2D(qh_tile_rects_[i]), 13.0f, 13.0f);
        dc->FillRoundedRectangle(trr, tiles[i].active ? active_tile.Get() : (hov ? hov_bg.Get() : tile_bg.Get()));
        if (tiles[i].active || hov) {
            dc->DrawRoundedRectangle(trr, tiles[i].active ? accent.Get() : div_b.Get(), 0.9f);
        }

        dc->DrawTextW(tiles[i].glyph, 1, sys_icon_format_.Get(), D2D1::RectF(tx + 8.0f, ty, tx + 38.0f, ty + 56.0f), text.Get());
        const std::wstring wt = platform::Utf8ToWide(tiles[i].title);
        const std::wstring ws = platform::Utf8ToWide(tiles[i].sub);
        dc->DrawTextW(wt.c_str(), static_cast<UINT32>(wt.size()), flyout_title_format_.Get(), D2D1::RectF(tx + 40.0f, ty + 8.0f, tx + col_w - 8.0f, ty + 28.0f), text.Get());
        dc->DrawTextW(ws.c_str(), static_cast<UINT32>(ws.size()), flyout_sub_format_.Get(), D2D1::RectF(tx + 40.0f, ty + 28.0f, tx + col_w - 8.0f, ty + 48.0f), tiles[i].active ? text.Get() : muted.Get());
    }
    y += 56.0f * 2.0f + kGap + 12.0f;

    // 2. Conditional Live Media Card (only takes space when an active media session exists!)
    if (media_.has_session) {
        const core::DipRect mrc{kPad, y, inner_w, 70.0f};
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(mrc), 13.0f, 13.0f), tile_bg.Get());
        const std::wstring mt = platform::Utf8ToWide(!media_.title_utf8.empty() ? media_.title_utf8 : "媒体播放");
        const std::wstring ma = platform::Utf8ToWide(!media_.artist_utf8.empty() ? media_.artist_utf8 : "正在播放");
        dc->DrawTextW(mt.c_str(), static_cast<UINT32>(mt.size()), flyout_title_format_.Get(), D2D1::RectF(mrc.x + 12.0f, mrc.y + 10.0f, mrc.Right() - 120.0f, mrc.y + 34.0f), text.Get());
        dc->DrawTextW(ma.c_str(), static_cast<UINT32>(ma.size()), flyout_sub_format_.Get(), D2D1::RectF(mrc.x + 12.0f, mrc.y + 34.0f, mrc.Right() - 120.0f, mrc.y + 56.0f), muted.Get());

        const wchar_t* mg[3] = {L"\uE892", media_.is_playing ? L"\uE769" : L"\uE768", L"\uE893"};
        const float bx0 = mrc.Right() - 112.0f;
        const float by = mrc.y + 19.0f;
        for (std::size_t i = 0; i < 3; ++i) {
            qh_media_rects_[i] = {bx0 + static_cast<float>(i) * 35.0f, by, 31.0f, 32.0f};
            if (hov_qh_media_.has_value() && *hov_qh_media_ == i) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(qh_media_rects_[i]), 9.0f, 9.0f), hov_bg.Get());
            }
            dc->DrawTextW(mg[i], 1, status_icon_format_.Get(), ToD2D(qh_media_rects_[i]), text.Get());
        }
        y += 70.0f + 12.0f;
    } else {
        qh_media_rects_ = {};
    }

    // 3. Volume & Brightness Pill Sliders with live % readout
    {
        const core::DipRect src{kPad, y, inner_w, 84.0f};
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(src), 13.0f, 13.0f), tile_bg.Get());

        auto draw_slider = [&](float sy, const wchar_t* glyph, float val, bool enabled, core::DipRect& out_track, bool icon_hov, core::DipRect* out_icon) {
            const core::DipRect irc{src.x + 8.0f, sy, 30.0f, 30.0f};
            if (out_icon) *out_icon = irc;
            if (icon_hov) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(irc), 8.0f, 8.0f), hov_bg.Get());
            }
            dc->DrawTextW(glyph, 1, status_icon_format_.Get(), ToD2D(irc), enabled ? text.Get() : muted.Get());

            const float pct_w = 38.0f;
            out_track = {irc.Right() + 8.0f, sy + 11.0f, src.Right() - 10.0f - pct_w - (irc.Right() + 8.0f), 8.0f};
            dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(out_track), 4.0f, 4.0f), track_bg.Get());
            const float fw = std::max(8.0f, out_track.width * std::clamp(val, 0.0f, 1.0f));
            dc->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(out_track.x, out_track.y, out_track.x + fw, out_track.Bottom()), 4.0f, 4.0f),
                enabled ? accent.Get() : muted.Get());
            dc->FillEllipse(
                D2D1::Ellipse(D2D1::Point2F(out_track.x + fw, out_track.Center().y), 7.0f, 7.0f),
                enabled ? text.Get() : muted.Get());

            const std::wstring pct = enabled
                ? platform::Utf8ToWide(std::format("{:.0f}%", std::clamp(val, 0.0f, 1.0f) * 100.0f))
                : L"--";
            dc->DrawTextW(pct.c_str(), static_cast<UINT32>(pct.size()), status_pct_format_.Get(), D2D1::RectF(out_track.Right() + 8.0f, sy, src.Right() - 6.0f, sy + 30.0f), muted.Get());
        };

        const wchar_t vol_g[] = {telemetry_.master_muted || telemetry_.master_volume < 0.01f ? L'\uE74F' : L'\uE767', L'\0'};
        draw_slider(src.y + 8.0f, vol_g, telemetry_.master_muted ? 0.0f : telemetry_.master_volume, true, qh_vol_track_rect_, hov_qh_vol_icon_, &qh_vol_icon_rect_);
        draw_slider(src.y + 44.0f, L"\uE706", telemetry_.brightness, telemetry_.brightness_supported, qh_bright_track_rect_, false, nullptr);
        y += 84.0f + 10.0f;
    }

    // 4. Bottom Quick Footer Row: Native Win+A Quick Settings | All Settings
    const float foot_h = std::max(30.0f, h - y - kPad);
    qh_native_qs_rect_ = {kPad, y, col_w, foot_h};
    qh_all_settings_rect_ = {kPad + col_w + kGap, y, col_w, foot_h};

    dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(qh_native_qs_rect_), 10.0f, 10.0f), hov_qh_native_qs_ ? hov_bg.Get() : tile_bg.Get());
    dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(qh_all_settings_rect_), 10.0f, 10.0f), hov_qh_all_settings_ ? hov_bg.Get() : tile_bg.Get());

    const std::wstring nqs = L"原生快捷面板";
    const std::wstring as = L"全部系统设置";
    dc->DrawTextW(nqs.c_str(), static_cast<UINT32>(nqs.size()), sys_label_format_.Get(), ToD2D(qh_native_qs_rect_), hov_qh_native_qs_ ? accent.Get() : text.Get());
    dc->DrawTextW(as.c_str(), static_cast<UINT32>(as.size()), sys_label_format_.Get(), ToD2D(qh_all_settings_rect_), hov_qh_all_settings_ ? accent.Get() : text.Get());
}

void BottomDockBar::RenderCalendarFlyout(ID2D1DeviceContext* dc, float w, float h) {
    platform::ComPtr<ID2D1SolidColorBrush> tile_bg, hov_bg, text, muted, accent, div_b;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.075f), &tile_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &hov_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.97f, 0.98f, 1.0f, 0.98f), &text);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.75f, 0.82f, 0.92f, 0.80f), &muted);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.24f, 0.78f, 0.98f, 0.95f), &accent);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &div_b);

    constexpr float kPad = 16.0f;
    float y = 14.0f;

    // Live seconds clock + full Chinese date
    const std::wstring clk = platform::Utf8ToWide(telemetry_.time_hhmmss.empty() ? telemetry_.time_hhmm : telemetry_.time_hhmmss);
    const std::wstring dch = platform::Utf8ToWide(telemetry_.date_chinese);
    dc->DrawTextW(clk.c_str(), static_cast<UINT32>(clk.size()), cal_clock_format_.Get(), D2D1::RectF(kPad, y, w - kPad, y + 32.0f), text.Get());
    dc->DrawTextW(dch.c_str(), static_cast<UINT32>(dch.size()), flyout_sub_format_.Get(), D2D1::RectF(kPad, y + 32.0f, w - kPad, y + 52.0f), accent.Get());
    y += 58.0f;

    dc->DrawLine(D2D1::Point2F(kPad, y), D2D1::Point2F(w - kPad, y), div_b.Get(), 0.85f);
    y += 8.0f;

    // Month header + < / > arrows
    const std::wstring ym = platform::Utf8ToWide(std::format("{}年 {}月", cal_year_, cal_month_));
    dc->DrawTextW(ym.c_str(), static_cast<UINT32>(ym.size()), flyout_title_format_.Get(), D2D1::RectF(kPad, y, w - 82.0f, y + 26.0f), text.Get());

    cal_prev_rect_ = {w - kPad - 58.0f, y, 26.0f, 26.0f};
    cal_next_rect_ = {w - kPad - 28.0f, y, 26.0f, 26.0f};
    if (hov_cal_prev_) dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(cal_prev_rect_), 8.0f, 8.0f), hov_bg.Get());
    if (hov_cal_next_) dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(cal_next_rect_), 8.0f, 8.0f), hov_bg.Get());
    const wchar_t prev_g[] = L"\uE76B";
    const wchar_t next_g[] = L"\uE76C";
    dc->DrawTextW(prev_g, 1, status_icon_format_.Get(), ToD2D(cal_prev_rect_), text.Get());
    dc->DrawTextW(next_g, 1, status_icon_format_.Get(), ToD2D(cal_next_rect_), text.Get());
    y += 30.0f;

    // Weekday headers (一..日)
    const float cell_w = (w - kPad * 2.0f) / 7.0f;
    static constexpr const wchar_t* kWk[7] = {L"一", L"二", L"三", L"四", L"五", L"六", L"日"};
    for (int c = 0; c < 7; ++c) {
        dc->DrawTextW(kWk[c], 1, status_date_format_.Get(), D2D1::RectF(kPad + static_cast<float>(c) * cell_w, y, kPad + static_cast<float>(c + 1) * cell_w, y + 20.0f), muted.Get());
    }
    y += 22.0f;

    // Monthly Day Grid (6 rows max)
    const int first_col = FirstWeekdayMondayZero(cal_year_, cal_month_);
    const int days = DaysInMonth(cal_year_, cal_month_);
    constexpr float kRowH = 26.0f;
    for (int d = 1; d <= days; ++d) {
        const int idx = first_col + (d - 1);
        const int r = idx / 7;
        const int c = idx % 7;
        const float dx = kPad + static_cast<float>(c) * cell_w;
        const float dy = y + static_cast<float>(r) * kRowH;
        const bool is_today = (cal_year_ == telemetry_.year && cal_month_ == telemetry_.month && d == telemetry_.day);
        if (is_today) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dx + cell_w * 0.5f, dy + kRowH * 0.5f), 11.5f, 11.5f), accent.Get());
        }
        const std::wstring ds = std::to_wstring(d);
        dc->DrawTextW(ds.c_str(), static_cast<UINT32>(ds.size()), cal_day_format_.Get(), D2D1::RectF(dx, dy, dx + cell_w, dy + kRowH), is_today ? text.Get() : (c >= 5 ? muted.Get() : text.Get()));
    }

    // Bottom footer: Notifications (Win+N) | Today
    const float fy = h - 44.0f;
    const float btn_w = (w - kPad * 2.0f - 10.0f) * 0.5f;
    cal_notif_rect_ = {kPad, fy, btn_w, 30.0f};
    cal_today_rect_ = {kPad + btn_w + 10.0f, fy, btn_w, 30.0f};
    dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(cal_notif_rect_), 10.0f, 10.0f), hov_cal_notif_ ? hov_bg.Get() : tile_bg.Get());
    dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(cal_today_rect_), 10.0f, 10.0f), hov_cal_today_ ? hov_bg.Get() : tile_bg.Get());

    const std::wstring ln = L"通知中心";
    const std::wstring lt = L"回到今天";
    dc->DrawTextW(ln.c_str(), static_cast<UINT32>(ln.size()), sys_label_format_.Get(), ToD2D(cal_notif_rect_), hov_cal_notif_ ? accent.Get() : text.Get());
    dc->DrawTextW(lt.c_str(), static_cast<UINT32>(lt.size()), sys_label_format_.Get(), ToD2D(cal_today_rect_), hov_cal_today_ ? accent.Get() : text.Get());
}

void BottomDockBar::RenderPowerFlyout(ID2D1DeviceContext* dc, float w, float h) {
    (void)h;
    platform::ComPtr<ID2D1SolidColorBrush> hov_blue, hov_border, combo_bg, combo_open_bg, tray_well_bg, tray_well_border;
    platform::ComPtr<ID2D1SolidColorBrush> danger_armed_bg, danger_ring, accent, text, muted, shortcut_b, div_b;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.20f, 0.56f, 0.90f, 0.44f), &hov_blue);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.45f, 0.80f, 1.0f, 0.34f), &hov_border);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.065f), &combo_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.16f, 0.50f, 0.84f, 0.34f), &combo_open_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.03f, 0.05f, 0.10f, 0.58f), &tray_well_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &tray_well_border);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.88f, 0.24f, 0.28f, 0.82f), &danger_armed_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.56f, 0.56f, 0.90f), &danger_ring);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.30f, 0.86f, 1.0f, 0.98f), &accent);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.97f, 0.98f, 1.0f, 0.98f), &text);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.74f, 0.81f, 0.92f, 0.78f), &muted);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.68f, 0.76f, 0.88f, 0.62f), &shortcut_b);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.13f), &div_b);

    // 1. Compact User + Uptime micro-header (macOS Tahoe style)
    wchar_t user_buf[64]{};
    const DWORD ulen = GetEnvironmentVariableW(L"USERNAME", user_buf, static_cast<DWORD>(std::size(user_buf)));
    const std::wstring uname = (ulen > 0 && ulen < std::size(user_buf)) ? std::wstring(user_buf, ulen) : L"User";
    const std::uint64_t up_mins = GetTickCount64() / 60000ULL;
    const std::wstring uptime_str = (up_mins >= 60)
        ? std::format(L"{} · 运行 {}h {}m", uname, up_mins / 60ULL, up_mins % 60ULL)
        : std::format(L"{} · 运行 {}m", uname, up_mins);

    const wchar_t usr_g[] = L"\uE77B";
    dc->DrawTextW(usr_g, 1, status_icon_format_.Get(), D2D1::RectF(12.0f, 8.0f, 34.0f, 32.0f), muted.Get());
    dc->DrawTextW(
        uptime_str.c_str(),
        static_cast<UINT32>(uptime_str.size()),
        flyout_sub_format_.Get(),
        D2D1::RectF(35.0f, 8.0f, w - 12.0f, 32.0f),
        muted.Get());

    float y = 36.0f;
    dc->DrawLine(D2D1::Point2F(12.0f, y), D2D1::Point2F(w - 12.0f, y), div_b.Get(), 0.75f);
    y += 5.0f;

    // 2. Five System Action Rows (starting with Start Menu button to open Native Windows 11 Start Menu!)
    struct SysMenuRow {
        const wchar_t* glyph; // empty -> draw crisp Windows 11 4-squares Start emblem
        const wchar_t* label;
        const wchar_t* shortcut;
    };
    const SysMenuRow sys_rows[5] = {
        {L"", L"开始菜单", L"Win"},
        {L"\uE713", L"系统设置...", L"Win+I"},
        {L"\uE9D9", L"任务管理器", L"Ctrl+Shift+Esc"},
        {L"\uE756", L"终端", L""},
        {L"\uE8AB", L"切换原生桌面", L"Ctrl+Alt+D"},
    };

    constexpr float kRowPadX = 6.0f;
    constexpr float kRowH = 29.0f;

    for (std::size_t i = 0; i < 5; ++i) {
        power_sys_rects_[i] = {kRowPadX, y, w - kRowPadX * 2.0f, kRowH};
        const D2D1_RECT_F rc = ToD2D(power_sys_rects_[i]);
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rc, 7.5f, 7.5f);
        const bool hov = hov_power_btn_.has_value() && *hov_power_btn_ == i;

        if (hov) {
            dc->FillRoundedRectangle(rr, hov_blue.Get());
            dc->DrawRoundedRectangle(rr, hov_border.Get(), 0.75f);
        }

        if (sys_rows[i].glyph[0] == L'\0') {
            // Crisp Windows 11 2x2 rounded 4-squares Start emblem matching Segoe Fluent Icons stroke weight
            const float cx = rc.left + 17.0f;
            const float cy = (rc.top + rc.bottom) * 0.5f;
            constexpr float sq = 5.0f;
            constexpr float gap = 1.6f;
            ID2D1Brush* sb = hov ? accent.Get() : text.Get();
            for (int r = 0; r < 2; ++r) {
                for (int c = 0; c < 2; ++c) {
                    const float sx = cx - sq - gap * 0.5f + static_cast<float>(c) * (sq + gap);
                    const float sy = cy - sq - gap * 0.5f + static_cast<float>(r) * (sq + gap);
                    dc->DrawRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(sx, sy, sx + sq, sy + sq), 1.15f, 1.15f),
                        sb,
                        1.15f);
                }
            }
        } else {
            dc->DrawTextW(
                sys_rows[i].glyph,
                1,
                status_icon_format_.Get(),
                D2D1::RectF(rc.left + 6.0f, rc.top, rc.left + 28.0f, rc.bottom),
                text.Get());
        }

        const float shortcut_reserve = (sys_rows[i].shortcut[0] != L'\0') ? 88.0f : 8.0f;
        dc->DrawTextW(
            sys_rows[i].label,
            static_cast<UINT32>(wcslen(sys_rows[i].label)),
            preview_title_format_.Get(),
            D2D1::RectF(rc.left + 31.0f, rc.top, rc.right - shortcut_reserve, rc.bottom),
            text.Get());

        if (sys_rows[i].shortcut[0] != L'\0') {
            status_pct_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            dc->DrawTextW(
                sys_rows[i].shortcut,
                static_cast<UINT32>(wcslen(sys_rows[i].shortcut)),
                status_pct_format_.Get(),
                D2D1::RectF(rc.right - 92.0f, rc.top, rc.right - 9.0f, rc.bottom),
                hov ? text.Get() : shortcut_b.Get());
            status_pct_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }

        y += kRowH + 1.0f;
    }

    y += 3.5f;
    dc->DrawLine(D2D1::Point2F(12.0f, y), D2D1::Point2F(w - 12.0f, y), div_b.Get(), 0.75f);
    y += 5.5f;

    // 3. Merged Power Dropdown Selector Button (collapses Sleep / Restart / Shutdown / Lock into 1 dropdown button!)
    power_combo_rect_ = {kRowPadX, y, w - kRowPadX * 2.0f, 31.0f};
    {
        const D2D1_RECT_F crc = ToD2D(power_combo_rect_);
        const D2D1_ROUNDED_RECT crr = D2D1::RoundedRect(crc, 8.5f, 8.5f);
        if (hov_power_combo_) {
            dc->FillRoundedRectangle(crr, hov_blue.Get());
            dc->DrawRoundedRectangle(crr, hov_border.Get(), 0.9f);
        } else if (power_dropdown_open_) {
            dc->FillRoundedRectangle(crr, combo_open_bg.Get());
            dc->DrawRoundedRectangle(crr, hov_border.Get(), 0.85f);
        } else {
            dc->FillRoundedRectangle(crr, combo_bg.Get());
            dc->DrawRoundedRectangle(crr, div_b.Get(), 0.8f);
        }

        const wchar_t pwr_g[] = L"\uE7E8";
        dc->DrawTextW(
            pwr_g,
            1,
            status_icon_format_.Get(),
            D2D1::RectF(crc.left + 6.0f, crc.top, crc.left + 28.0f, crc.bottom),
            (power_dropdown_open_ || hov_power_combo_) ? accent.Get() : text.Get());

        const wchar_t combo_lbl[] = L"电源选项";
        dc->DrawTextW(
            combo_lbl,
            static_cast<UINT32>(wcslen(combo_lbl)),
            preview_title_format_.Get(),
            D2D1::RectF(crc.left + 31.0f, crc.top, crc.right - 96.0f, crc.bottom),
            text.Get());

        const wchar_t* hint_lbl = power_dropdown_open_ ? L"收起" : L"关机 / 睡眠";
        status_pct_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        dc->DrawTextW(
            hint_lbl,
            static_cast<UINT32>(wcslen(hint_lbl)),
            status_pct_format_.Get(),
            D2D1::RectF(crc.right - 102.0f, crc.top, crc.right - 25.0f, crc.bottom),
            hov_power_combo_ ? text.Get() : shortcut_b.Get());
        status_pct_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

        const wchar_t chev_g[] = {power_dropdown_open_ ? L'\uE70E' : L'\uE70D', L'\0'};
        dc->DrawTextW(
            chev_g,
            1,
            status_icon_format_.Get(),
            D2D1::RectF(crc.right - 24.0f, crc.top, crc.right - 5.0f, crc.bottom),
            (power_dropdown_open_ || hov_power_combo_) ? accent.Get() : muted.Get());
    }

    if (!power_dropdown_open_) {
        power_drop_rects_ = {};
        return;
    }

    // 4. Expanded Dropdown Menu Well: Sleep / Restart / Shutdown / Lock Screen
    y += 31.0f + 5.0f;
    const core::DipRect well_rc{kRowPadX, y, w - kRowPadX * 2.0f, 127.0f};
    dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(well_rc), 10.0f, 10.0f), tray_well_bg.Get());
    dc->DrawRoundedRectangle(D2D1::RoundedRect(ToD2D(well_rc), 10.0f, 10.0f), tray_well_border.Get(), 0.85f);

    struct DropActionRow {
        const wchar_t* glyph;
        const wchar_t* label;
        const wchar_t* armed_label;
        const wchar_t* shortcut;
        bool destructive;
    };
    const DropActionRow drop_rows[4] = {
        {L"\uE708", L"睡眠", L"睡眠", L"", false},
        {L"\uE777", L"重新启动...", L"再次点击确认重启", L"", true},
        {L"\uE7E8", L"关机...", L"再次点击确认关机", L"", true},
        {L"\uE72E", L"锁定屏幕", L"锁定屏幕", L"Win+L", false},
    };

    float dy = well_rc.y + 4.0f;
    for (std::size_t i = 0; i < 4; ++i) {
        power_drop_rects_[i] = {well_rc.x + 4.0f, dy, well_rc.width - 8.0f, kRowH};
        const D2D1_RECT_F rc = ToD2D(power_drop_rects_[i]);
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rc, 7.0f, 7.0f);

        const bool hov = hov_power_drop_.has_value() && *hov_power_drop_ == i;
        const bool armed = armed_danger_btn_.has_value() && *armed_danger_btn_ == i;

        if (armed) {
            dc->FillRoundedRectangle(rr, danger_armed_bg.Get());
            dc->DrawRoundedRectangle(rr, danger_ring.Get(), 0.9f);
        } else if (hov && drop_rows[i].destructive) {
            const D2D1_GRADIENT_STOP stops[2] = {
                {0.0f, D2D1::ColorF(0.22f, 0.56f, 0.80f, 0.64f)},
                {1.0f, D2D1::ColorF(0.92f, 0.43f, 0.39f, 0.74f)},
            };
            platform::ComPtr<ID2D1GradientStopCollection> sc;
            if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 2, &sc)) && sc) {
                platform::ComPtr<ID2D1LinearGradientBrush> grad;
                if (SUCCEEDED(dc->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(rc.left, rc.top), D2D1::Point2F(rc.right, rc.top)),
                        sc.Get(),
                        &grad)) &&
                    grad) {
                    dc->FillRoundedRectangle(rr, grad.Get());
                }
            }
        } else if (hov) {
            dc->FillRoundedRectangle(rr, hov_blue.Get());
            dc->DrawRoundedRectangle(rr, hov_border.Get(), 0.75f);
        }

        dc->DrawTextW(
            drop_rows[i].glyph,
            1,
            status_icon_format_.Get(),
            D2D1::RectF(rc.left + 5.0f, rc.top, rc.left + 26.0f, rc.bottom),
            text.Get());

        const wchar_t* lbl = armed ? drop_rows[i].armed_label : drop_rows[i].label;
        const float shortcut_reserve = (drop_rows[i].shortcut[0] != L'\0' && !armed) ? 62.0f : 8.0f;
        dc->DrawTextW(
            lbl,
            static_cast<UINT32>(wcslen(lbl)),
            preview_title_format_.Get(),
            D2D1::RectF(rc.left + 29.0f, rc.top, rc.right - shortcut_reserve, rc.bottom),
            text.Get());

        if (drop_rows[i].shortcut[0] != L'\0' && !armed) {
            status_pct_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            dc->DrawTextW(
                drop_rows[i].shortcut,
                static_cast<UINT32>(wcslen(drop_rows[i].shortcut)),
                status_pct_format_.Get(),
                D2D1::RectF(rc.right - 66.0f, rc.top, rc.right - 8.0f, rc.bottom),
                hov ? text.Get() : shortcut_b.Get());
            status_pct_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }

        dy += kRowH + 1.0f;
    }
}

void BottomDockBar::ApplySliderAt(DragSlider slider, float local_x_dip) {
    if (slider == DragSlider::Volume && qh_vol_track_rect_.width > 1.0f) {
        const float v = std::clamp((local_x_dip - qh_vol_track_rect_.x) / qh_vol_track_rect_.width, 0.0f, 1.0f);
        platform::SystemControls::SetMasterVolume(v);
        telemetry_.master_volume = v;
        telemetry_.master_muted = false;
        RenderFlyout();
        RenderStatus();
    } else if (slider == DragSlider::Brightness && telemetry_.brightness_supported && qh_bright_track_rect_.width > 1.0f) {
        const float b = std::clamp((local_x_dip - qh_bright_track_rect_.x) / qh_bright_track_rect_.width, 0.0f, 1.0f);
        platform::SystemControls::SetMonitorBrightness(b);
        telemetry_.brightness = b;
        RenderFlyout();
    }
}

void BottomDockBar::ShowHoverPreviewFor(std::size_t entry_idx, bool pinned_by_click) {
    if (context_menu_open_ || flyout_mode_ != FlyoutMode::None ||
        entry_idx >= entries_.size() || entries_[entry_idx].hwnds.empty() || entry_idx >= icon_slots_.size()) {
        HideHoverPreview();
        return;
    }

    if (dock_hwnd_ != nullptr) {
        KillTimer(dock_hwnd_, kTimerPreviewDelay);
        KillTimer(dock_hwnd_, kTimerPreviewDismiss);
    }

    // Already showing this exact app's thumbnail strip -> optionally upgrade to click-pinned mode without flicker
    if (preview_visible_ && preview_entry_idx_.has_value() && *preview_entry_idx_ == entry_idx &&
        !preview_items_.empty()) {
        if (pinned_by_click && !preview_pinned_by_click_) {
            preview_pinned_by_click_ = true;
            preview_prev_mouse_down_ = AnyMouseButtonDown();
            if (preview_hwnd_ != nullptr) {
                SetTimer(preview_hwnd_, kTimerPreviewPinnedWatch, 35, nullptr);
            }
            RenderPreview();
        }
        return;
    }

    // Switching from another app's strip -> cleanly stop any active Aero Peek & release previous thumbnails
    live_peek_.Deactivate();
    if (preview_hwnd_ != nullptr) {
        KillTimer(preview_hwnd_, kTimerLivePeekDelay);
        KillTimer(preview_hwnd_, kTimerPreviewPinnedWatch);
    }
    pending_peek_hwnd_ = nullptr;
    hovered_preview_card_.reset();
    preview_close_hover_ = false;
    preview_items_.clear();

    const auto& entry = entries_[entry_idx];
    const HWND fg = GetForegroundWindow();
    constexpr std::size_t kMaxPreviewCards = 8;

    for (HWND h : entry.hwnds) {
        if (h == nullptr || !IsWindow(h)) continue;
        PreviewCardItem card{};
        card.hwnd = h;
        card.is_active_foreground = (h == fg && !IsIconic(h));

        wchar_t tbuf[256]{};
        const int tlen = GetWindowTextW(h, tbuf, static_cast<int>(std::size(tbuf)));
        card.title_utf8 = tlen > 0
            ? platform::WideToUtf8(std::wstring(tbuf, static_cast<std::size_t>(tlen)))
            : entry.label_utf8;

        (void)card.thumb.Register(preview_hwnd_, h);
        const core::PxSize qsz = card.thumb.QuerySourceSize();
        card.source_size_px = (qsz.width >= 160 && qsz.height >= 90) ? qsz : FallbackNormalWindowSize(h);

        preview_items_.push_back(std::move(card));
        if (preview_items_.size() >= kMaxPreviewCards) break;
    }

    if (preview_items_.empty()) {
        HideHoverPreview();
        return;
    }

    preview_entry_idx_ = entry_idx;
    preview_visible_ = true;
    preview_pinned_by_click_ = pinned_by_click;
    if (pinned_by_click && preview_hwnd_ != nullptr) {
        preview_prev_mouse_down_ = AnyMouseButtonDown();
        SetTimer(preview_hwnd_, kTimerPreviewPinnedWatch, 35, nullptr);
    }

    ReflowAndPositionPreviewStrip();
    RenderDock();
    RenderPreview();
}

void BottomDockBar::ReflowAndPositionPreviewStrip() {
    if (!preview_visible_ || preview_items_.empty() || !preview_entry_idx_.has_value() ||
        *preview_entry_idx_ >= icon_slots_.size() || dock_hwnd_ == nullptr || preview_hwnd_ == nullptr) {
        return;
    }

    const float dpi = dock_surface_.DpiScale();
    preview_surface_.SetDpiScale(dpi);

    const core::PxRect area_px = platform::DesktopHost::GetPrimaryMonitorRectPx();
    const core::DipRect area_dip = core::ToDip(area_px, dpi);

    std::vector<core::PxSize> src_sizes;
    src_sizes.reserve(preview_items_.size());
    for (auto& card : preview_items_) {
        const core::PxSize live_q = card.thumb.QuerySourceSize();
        if (live_q.width >= 160 && live_q.height >= 90) {
            card.source_size_px = live_q;
        }
        src_sizes.push_back(card.source_size_px);
    }

    const core::DockThumbnailStripLayout strip =
        core::DockLayoutMath::ComputeThumbnailStripLayout(src_sizes, area_dip.width - 24.0f);
    preview_strip_dip_ = strip.strip_size_dip;

    for (std::size_t i = 0; i < preview_items_.size() && i < strip.cards.size(); ++i) {
        preview_items_[i].card_rect = strip.cards[i].card_rect;
        preview_items_[i].close_rect = strip.cards[i].close_rect;
        preview_items_[i].thumb_box_rect = strip.cards[i].thumb_box_rect;
        preview_items_[i].fitted_thumb_rect = strip.cards[i].fitted_thumb_rect;
    }

    RECT dock_rc{};
    GetWindowRect(dock_hwnd_, &dock_rc);
    const float icon_screen_cx_dip =
        static_cast<float>(dock_rc.left) / dpi + kPadShadow + icon_slots_[*preview_entry_idx_].center_x_dip;
    const float dock_top_dip = static_cast<float>(dock_rc.top) / dpi + kPadShadow + kTopHeadroom;

    const float strip_w = preview_strip_dip_.width;
    const float strip_h = preview_strip_dip_.height;
    const float px = std::clamp(
        icon_screen_cx_dip - strip_w * 0.5f,
        area_dip.Left() + 12.0f,
        std::max(area_dip.Left() + 12.0f, area_dip.Right() - strip_w - 12.0f));
    const float py = std::max(area_dip.Top() + 12.0f, dock_top_dip - strip_h - 10.0f);

    preview_screen_card_dip_ = {px, py, strip_w, strip_h};

    const core::DipRect outer{
        px - kPadShadow,
        py - kPadShadow,
        strip_w + kPadShadow * 2.0f,
        strip_h + kPadShadow * 2.0f,
    };
    const core::PxRect outer_px = core::ToPx(outer, dpi);

    SetWindowPos(
        preview_hwnd_,
        HWND_TOPMOST,
        outer_px.x,
        outer_px.y,
        outer_px.width,
        outer_px.height,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);
    (void)preview_surface_.Resize({outer_px.width, outer_px.height});
    preview_surface_.SetGlassCardRect({kPadShadow, kPadShadow, strip_w, strip_h}, 15.0f);
}

void BottomDockBar::ClosePreviewCardAt(std::size_t card_idx) {
    if (card_idx >= preview_items_.size()) {
        return;
    }

    live_peek_.Deactivate();
    if (preview_hwnd_ != nullptr) {
        KillTimer(preview_hwnd_, kTimerLivePeekDelay);
    }
    pending_peek_hwnd_ = nullptr;

    HWND target = preview_items_[card_idx].hwnd;
    preview_items_[card_idx].thumb.Hide();
    preview_items_[card_idx].thumb.Reset();
    preview_items_.erase(preview_items_.begin() + static_cast<std::ptrdiff_t>(card_idx));

    if (preview_entry_idx_.has_value() && *preview_entry_idx_ < entries_.size()) {
        auto& vec = entries_[*preview_entry_idx_].hwnds;
        std::erase(vec, target);
    }

    if (target != nullptr && IsWindow(target)) {
        platform::WindowTracker::CloseWindowGracefully(target);
    }

    hovered_preview_card_.reset();
    preview_close_hover_ = false;

    if (preview_items_.empty()) {
        HideHoverPreview();
        RefreshState();
        return;
    }

    ReflowAndPositionPreviewStrip();
    RenderDock();
    RenderPreview();
}

void BottomDockBar::HideHoverPreview() noexcept {
    live_peek_.Deactivate();
    pending_peek_hwnd_ = nullptr;
    if (dock_hwnd_ != nullptr) {
        KillTimer(dock_hwnd_, kTimerPreviewDelay);
        KillTimer(dock_hwnd_, kTimerPreviewDismiss);
    }
    if (preview_hwnd_ != nullptr) {
        KillTimer(preview_hwnd_, kTimerLivePeekDelay);
        KillTimer(preview_hwnd_, kTimerPreviewPinnedWatch);
    }
    for (auto& card : preview_items_) {
        card.thumb.Hide();
        card.thumb.Reset();
    }
    preview_items_.clear();
    const bool was_visible = preview_visible_;
    preview_visible_ = false;
    preview_pinned_by_click_ = false;
    preview_entry_idx_.reset();
    hovered_preview_card_.reset();
    preview_close_hover_ = false;
    if (preview_hwnd_ != nullptr) {
        ShowWindow(preview_hwnd_, SW_HIDE);
    }
    if (was_visible && visible_) {
        RenderDock();
    }
}

void BottomDockBar::RenderPreview() {
    if (!preview_visible_ || preview_items_.empty()) return;
    ID2D1DeviceContext* dc = preview_surface_.BeginDraw();
    if (!dc) return;

    const float strip_w = preview_strip_dip_.width;
    const float strip_h = preview_strip_dip_.height;

    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    dc->SetTransform(D2D1::Matrix3x2F::Translation(kPadShadow, kPadShadow));

    DrawLiquidGlassCapsule(dc, preview_surface_.HasLiveBackdropBlur(), strip_w, strip_h, 15.0f);

    platform::ComPtr<ID2D1SolidColorBrush> card_hov_b, card_act_border, inner_b, text_b, muted_b, danger_b;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f), &card_hov_b);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.32f, 0.84f, 1.0f, 0.58f), &card_act_border);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.04f, 0.06f, 0.10f, 0.86f), &inner_b);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.96f, 0.98f, 1.0f, 0.98f), &text_b);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.82f, 0.86f, 0.94f, 0.88f), &muted_b);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.92f, 0.25f, 0.28f, 0.88f), &danger_b);

    ID2D1Bitmap1* app_icon = nullptr;
    if (preview_entry_idx_.has_value() && *preview_entry_idx_ < entries_.size()) {
        app_icon = entries_[*preview_entry_idx_].icon_bmp.Get();
    }

    for (std::size_t i = 0; i < preview_items_.size(); ++i) {
        const auto& card = preview_items_[i];
        const bool is_hov = hovered_preview_card_.has_value() && *hovered_preview_card_ == i;

        const D2D1_ROUNDED_RECT card_rr = D2D1::RoundedRect(ToD2D(card.card_rect), 10.5f, 10.5f);
        if (is_hov) {
            dc->FillRoundedRectangle(card_rr, card_hov_b.Get());
        }
        if (is_hov || card.is_active_foreground) {
            dc->DrawRoundedRectangle(
                card_rr,
                card_act_border.Get(),
                is_hov ? 1.2f : 0.85f);
        }

        // Left 16x16 app icon inside card header (matching Windows 11 TaskListThumbnailWnd!)
        float title_left = card.card_rect.x + 9.0f;
        if (app_icon != nullptr) {
            const D2D1_RECT_F ico_rc = D2D1::RectF(
                card.card_rect.x + 8.0f,
                card.card_rect.y + 7.0f,
                card.card_rect.x + 24.0f,
                card.card_rect.y + 23.0f);
            dc->DrawBitmap(app_icon, ico_rc, 0.96f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            title_left = card.card_rect.x + 29.0f;
        }

        // Show top-right 'x' close button on hovered card (or single-card hover), giving full title width otherwise
        const float title_right = is_hov ? (card.close_rect.x - 4.0f) : (card.card_rect.Right() - 8.0f);
        const std::wstring wt = platform::Utf8ToWide(card.title_utf8);
        dc->DrawTextW(
            wt.c_str(),
            static_cast<UINT32>(wt.size()),
            preview_title_format_.Get(),
            D2D1::RectF(title_left, card.card_rect.y, std::max(title_left + 12.0f, title_right), card.card_rect.y + 30.0f),
            is_hov ? text_b.Get() : muted_b.Get());

        if (is_hov) {
            if (preview_close_hover_) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(card.close_rect), 6.0f, 6.0f), danger_b.Get());
            }
            const wchar_t xg[] = L"\uE711";
            dc->DrawTextW(xg, 1, status_icon_format_.Get(), ToD2D(card.close_rect), text_b.Get());
        }

        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(card.thumb_box_rect), 8.0f, 8.0f), inner_b.Get());
    }

    (void)preview_surface_.EndDrawAndPresent(false);

    const float dpi = preview_surface_.DpiScale();
    for (const auto& card : preview_items_) {
        if (!card.thumb.IsValid()) continue;
        const core::PxSize src = card.thumb.QuerySourceSize();
        if (src.width <= 0 || src.height <= 0) {
            card.thumb.Hide();
            continue;
        }
        const core::PxRect box_px = core::ToPx(
            core::DipRect{
                kPadShadow + card.thumb_box_rect.x,
                kPadShadow + card.thumb_box_rect.y,
                card.thumb_box_rect.width,
                card.thumb_box_rect.height,
            },
            dpi);
        const double sc = std::min(
            static_cast<double>(box_px.width) / static_cast<double>(src.width),
            static_cast<double>(box_px.height) / static_cast<double>(src.height));
        const int fw = std::max(4, static_cast<int>(std::lround(src.width * sc)));
        const int fh = std::max(4, static_cast<int>(std::lround(src.height * sc)));
        const core::PxRect fit{
            box_px.x + (box_px.width - fw) / 2,
            box_px.y + (box_px.height - fh) / 2,
            fw,
            fh,
        };
        card.thumb.Update(fit, {0, 0, src.width, src.height}, 255, true);
    }
}

LRESULT CALLBACK BottomDockBar::DockWndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    if (msg == WM_NCCREATE) {
        auto* self = static_cast<BottomDockBar*>(reinterpret_cast<const CREATESTRUCTW*>(lp)->lpCreateParams);
        if (self) self->dock_hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return TRUE;
    }
    if (auto* self = reinterpret_cast<BottomDockBar*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
        return self->HandleDockMessage(msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK BottomDockBar::StatusWndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    if (msg == WM_NCCREATE) {
        auto* self = static_cast<BottomDockBar*>(reinterpret_cast<const CREATESTRUCTW*>(lp)->lpCreateParams);
        if (self) self->status_hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return TRUE;
    }
    if (auto* self = reinterpret_cast<BottomDockBar*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
        return self->HandleStatusMessage(msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK BottomDockBar::PreviewWndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    if (msg == WM_NCCREATE) {
        auto* self = static_cast<BottomDockBar*>(reinterpret_cast<const CREATESTRUCTW*>(lp)->lpCreateParams);
        if (self) self->preview_hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return TRUE;
    }
    if (auto* self = reinterpret_cast<BottomDockBar*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
        return self->HandlePreviewMessage(msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK BottomDockBar::SysFlyoutWndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    if (msg == WM_NCCREATE) {
        auto* self = static_cast<BottomDockBar*>(reinterpret_cast<const CREATESTRUCTW*>(lp)->lpCreateParams);
        if (self) self->sys_flyout_hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return TRUE;
    }
    if (auto* self = reinterpret_cast<BottomDockBar*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
        return self->HandleSysFlyoutMessage(msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT BottomDockBar::HandleDockMessage(UINT msg, WPARAM wp, LPARAM lp) noexcept {
    try {
        switch (msg) {
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATE;

            case WM_NCHITTEST: {
                POINT sp{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(dock_hwnd_, &sp);
                const core::DipPoint pt = core::ToDip(core::PxPoint{sp.x, sp.y}, dock_surface_.DpiScale());
                const core::DipRect active{
                    kPadShadow - 4.0f,
                    kPadShadow + kTopHeadroom - 12.0f,
                    dock_card_dip_.width + 8.0f,
                    dock_card_dip_.height + 16.0f,
                };
                return active.Contains(pt) ? HTCLIENT : HTTRANSPARENT;
            }

            case WM_MOUSEMOVE: {
                const core::DipPoint raw = core::ToDip(core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, dock_surface_.DpiScale());
                const core::DipPoint pt{raw.x - kPadShadow, raw.y - (kPadShadow + kTopHeadroom)};
                dock_hovering_ = true;
                dock_pointer_x_dip_ = pt.x;
                hover_spring_.SetTarget(1.0f);
                KillTimer(dock_hwnd_, kTimerPreviewDismiss);

                std::optional<std::size_t> hit;
                for (std::size_t i = 0; i < icon_slots_.size(); ++i) {
                    const core::DipRect hit_rc{
                        icon_slots_[i].center_x_dip - kBaseIconDip * 0.5f - 5.0f,
                        -16.0f,
                        kBaseIconDip + 10.0f,
                        kDockCardH + 16.0f,
                    };
                    if (hit_rc.Contains(pt)) {
                        hit = i;
                        break;
                    }
                }
                const bool hf = folder_btn_rect_.Contains(pt);

                if (hit != hovered_entry_) {
                    hovered_entry_ = hit;
                    if (!context_menu_open_ && !favorites_popup_open_ &&
                        hit.has_value() && !entries_[*hit].hwnds.empty()) {
                        if (preview_visible_ && !preview_pinned_by_click_) {
                            // Instant 0ms scrub across adjacent Dock icons when preview strip is already open
                            ShowHoverPreviewFor(*hit, false);
                        } else if (!preview_visible_) {
                            SetTimer(dock_hwnd_, kTimerPreviewDelay, 240, nullptr);
                        }
                    } else if (!preview_pinned_by_click_) {
                        KillTimer(dock_hwnd_, kTimerPreviewDelay);
                        if (preview_visible_) {
                            SetTimer(dock_hwnd_, kTimerPreviewDismiss, 200, nullptr);
                        }
                    }
                }
                hover_folder_btn_ = hf;
                RenderDock();

                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, dock_hwnd_, 0};
                TrackMouseEvent(&tme);
                return 0;
            }

            case WM_MOUSELEAVE:
                dock_hovering_ = false;
                hovered_entry_.reset();
                hover_folder_btn_ = false;
                hover_spring_.SetTarget(0.0f);
                KillTimer(dock_hwnd_, kTimerPreviewDelay);
                if (preview_visible_ && !preview_pinned_by_click_) {
                    SetTimer(dock_hwnd_, kTimerPreviewDismiss, 220, nullptr);
                }
                RenderDock();
                return 0;

            case WM_TIMER:
                if (wp == kTimerPreviewDelay) {
                    KillTimer(dock_hwnd_, kTimerPreviewDelay);
                    if (hovered_entry_.has_value()) {
                        ShowHoverPreviewFor(*hovered_entry_, false);
                    }
                    return 0;
                }
                if (wp == kTimerPreviewDismiss) {
                    KillTimer(dock_hwnd_, kTimerPreviewDismiss);
                    if (!preview_pinned_by_click_) {
                        HideHoverPreview();
                    }
                    return 0;
                }
                break;

            case WM_LBUTTONUP: {
                const core::DipPoint raw = core::ToDip(core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, dock_surface_.DpiScale());
                const core::DipPoint pt{raw.x - kPadShadow, raw.y - (kPadShadow + kTopHeadroom)};

                if (folder_btn_rect_.Contains(pt)) {
                    HideHoverPreview();
                    if (callbacks_.on_open_folder_stack) callbacks_.on_open_folder_stack();
                    return 0;
                }
                for (std::size_t i = 0; i < icon_slots_.size() && i < entries_.size(); ++i) {
                    const core::DipRect hit_rc{
                        icon_slots_[i].center_x_dip - kBaseIconDip * 0.5f - 5.0f,
                        -16.0f,
                        kBaseIconDip + 10.0f,
                        kDockCardH + 16.0f,
                    };
                    if (hit_rc.Contains(pt)) {
                        const auto& e = entries_[i];
                        if (e.hwnds.size() >= 2) {
                            // Native Windows 11 multi-window behavior: toggle side-by-side thumbnail picker!
                            if (preview_visible_ && preview_entry_idx_.has_value() &&
                                *preview_entry_idx_ == i && preview_pinned_by_click_) {
                                HideHoverPreview();
                            } else {
                                ShowHoverPreviewFor(i, true);
                            }
                        } else if (!e.hwnds.empty()) {
                            HideHoverPreview();
                            HWND target = (e.mru_hwnd != nullptr && IsWindow(e.mru_hwnd)) ? e.mru_hwnd : e.hwnds.front();
                            if (e.is_active && GetForegroundWindow() == target && !IsIconic(target)) {
                                ShowWindow(target, SW_MINIMIZE);
                            } else {
                                platform::WindowTracker::ActivateWindow(target);
                            }
                        } else if (!e.launch_path_utf8.empty()) {
                            HideHoverPreview();
                            (void)platform::ShellScanner::LaunchItem(e.launch_path_utf8);
                        }
                        return 0;
                    }
                }
                HideHoverPreview();
                return 0;
            }

            case WM_RBUTTONUP: {
                const core::DipPoint raw = core::ToDip(core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, dock_surface_.DpiScale());
                const core::DipPoint pt{raw.x - kPadShadow, raw.y - (kPadShadow + kTopHeadroom)};
                HideHoverPreview();
                POINT sp{};
                GetCursorPos(&sp);

                for (std::size_t i = 0; i < icon_slots_.size() && i < entries_.size(); ++i) {
                    const core::DipRect hit_rc{
                        icon_slots_[i].center_x_dip - kBaseIconDip * 0.5f - 5.0f,
                        -16.0f,
                        kBaseIconDip + 10.0f,
                        kDockCardH + 16.0f,
                    };
                    if (hit_rc.Contains(pt) && callbacks_.on_request_item_menu) {
                        const auto& e = entries_[i];
                        DockItemContextInfo info{};
                        info.key_lower = e.key_lower;
                        info.label_utf8 = e.label_utf8;
                        info.launch_path_utf8 = e.launch_path_utf8;
                        info.primary_hwnd = (e.mru_hwnd != nullptr && IsWindow(e.mru_hwnd))
                            ? e.mru_hwnd
                            : (e.hwnds.empty() ? nullptr : e.hwnds.front());
                        info.is_running = !e.hwnds.empty();
                        callbacks_.on_request_item_menu(info, {sp.x, sp.y});
                        return 0;
                    }
                }
                return 0;
            }

            case WM_MBUTTONUP: {
                const core::DipPoint raw = core::ToDip(core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, dock_surface_.DpiScale());
                const core::DipPoint pt{raw.x - kPadShadow, raw.y - (kPadShadow + kTopHeadroom)};
                for (std::size_t i = 0; i < icon_slots_.size() && i < entries_.size(); ++i) {
                    const core::DipRect hit_rc{
                        icon_slots_[i].center_x_dip - kBaseIconDip * 0.5f - 5.0f,
                        -16.0f,
                        kBaseIconDip + 10.0f,
                        kDockCardH + 16.0f,
                    };
                    if (hit_rc.Contains(pt) && !entries_[i].hwnds.empty()) {
                        HideHoverPreview();
                        HWND target = (entries_[i].mru_hwnd != nullptr && IsWindow(entries_[i].mru_hwnd))
                            ? entries_[i].mru_hwnd
                            : entries_[i].hwnds.front();
                        platform::WindowTracker::CloseWindowGracefully(target);
                        return 0;
                    }
                }
                return 0;
            }
        }
    } catch (...) {
    }
    return DefWindowProcW(dock_hwnd_, msg, wp, lp);
}

LRESULT BottomDockBar::HandleStatusMessage(UINT msg, WPARAM wp, LPARAM lp) noexcept {
    try {
        switch (msg) {
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATE;

            case WM_MOUSEMOVE: {
                const core::DipPoint raw = core::ToDip(core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, status_surface_.DpiScale());
                const core::DipPoint pt{raw.x - kPadShadow, raw.y - kPadShadow};
                const StatusZone z = HitTestStatusZone(pt);
                if (!status_hovering_ || z != hov_status_zone_) {
                    status_hovering_ = true;
                    hov_status_zone_ = z;
                    RenderStatus();
                }
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, status_hwnd_, 0};
                TrackMouseEvent(&tme);
                return 0;
            }

            case WM_MOUSELEAVE:
                status_hovering_ = false;
                hov_status_zone_ = StatusZone::None;
                RenderStatus();
                return 0;

            case WM_MOUSEWHEEL: {
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                if (delta != 0) {
                    platform::SystemControls::AdjustMasterVolume(delta > 0 ? 0.04f : -0.04f);
                    telemetry_ = platform::SystemControls::QueryTelemetry();
                    RenderStatus();
                    if (flyout_mode_ == FlyoutMode::QuickHub) {
                        RenderFlyout();
                    }
                }
                return 0;
            }

            case WM_LBUTTONUP: {
                const core::DipPoint raw = core::ToDip(core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, status_surface_.DpiScale());
                const core::DipPoint pt{raw.x - kPadShadow, raw.y - kPadShadow};
                switch (HitTestStatusZone(pt)) {
                    case StatusZone::ModeDot:
                        HideSystemFlyout();
                        platform::SystemControls::DismissNativeShellFlyouts();
                        if (callbacks_.on_show_desktop) callbacks_.on_show_desktop();
                        break;
                    case StatusZone::TrayOverflow:
                        if (flyout_mode_ == FlyoutMode::BackgroundApps) {
                            HideSystemFlyout();
                        } else if (!platform::SystemControls::ToggleNativeTrayOverflow()) {
                            OpenFlyout(FlyoutMode::BackgroundApps);
                        } else {
                            HideSystemFlyout();
                            RenderStatus();
                        }
                        break;
                    case StatusZone::ImeMode:
                        platform::SystemControls::ToggleImeConversionMode(GetCurrentProcessId());
                        RefreshInputMethodFast();
                        break;
                    case StatusZone::ImeLang:
                        HideSystemFlyout();
                        platform::SystemControls::DismissNativeShellFlyouts();
                        platform::SystemControls::SwitchInputLanguageOverlay();
                        break;
                    case StatusZone::ClockDate:
                        OpenFlyout(FlyoutMode::Calendar);
                        break;
                    case StatusZone::QuickCluster:
                        HideSystemFlyout();
                        platform::SystemControls::OpenNativeQuickSettings();
                        break;
                    case StatusZone::PowerBtn:
                        OpenFlyout(FlyoutMode::Power);
                        break;
                    case StatusZone::None:
                        break;
                }
                return 0;
            }

            case WM_RBUTTONUP: {
                const core::DipPoint raw = core::ToDip(core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, status_surface_.DpiScale());
                const core::DipPoint pt{raw.x - kPadShadow, raw.y - kPadShadow};
                switch (HitTestStatusZone(pt)) {
                    case StatusZone::TrayOverflow:
                        OpenFlyout(FlyoutMode::BackgroundApps);
                        break;
                    case StatusZone::ImeMode:
                    case StatusZone::ImeLang:
                        HideSystemFlyout();
                        platform::SystemControls::DismissNativeShellFlyouts();
                        platform::SystemControls::OpenImeSettings(GetCurrentProcessId());
                        break;
                    case StatusZone::QuickCluster:
                        OpenFlyout(FlyoutMode::QuickHub);
                        break;
                    case StatusZone::PowerBtn:
                        HideSystemFlyout();
                        platform::SystemControls::DismissNativeShellFlyouts();
                        platform::SystemControls::OpenNativePowerUserMenu();
                        break;
                    default:
                        break;
                }
                return 0;
            }
        }
    } catch (...) {
    }
    return DefWindowProcW(status_hwnd_, msg, wp, lp);
}

LRESULT BottomDockBar::HandlePreviewMessage(UINT msg, WPARAM wp, LPARAM lp) noexcept {
    try {
        switch (msg) {
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATE;

            case WM_TIMER:
                if (wp == kTimerLivePeekDelay) {
                    KillTimer(preview_hwnd_, kTimerLivePeekDelay);
                    if (preview_visible_ && hovered_preview_card_.has_value() &&
                        pending_peek_hwnd_ != nullptr && IsWindow(pending_peek_hwnd_)) {
                        live_peek_.Activate(pending_peek_hwnd_, preview_hwnd_);
                    }
                    return 0;
                }
                if (wp == kTimerPreviewPinnedWatch && preview_visible_ && preview_pinned_by_click_) {
                    if ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) {
                        HideHoverPreview();
                        return 0;
                    }
                    const bool cur_down = AnyMouseButtonDown();
                    if (cur_down && !preview_prev_mouse_down_) {
                        POINT pt{};
                        if (GetCursorPos(&pt)) {
                            const float dpi = preview_surface_.DpiScale();
                            const core::DipPoint p_dip = core::ToDip(core::PxPoint{pt.x, pt.y}, dpi);
                            const bool in_strip = preview_screen_card_dip_.Contains(p_dip);
                            bool in_dock = false;
                            if (!in_strip && dock_hwnd_ != nullptr) {
                                RECT drc{};
                                if (GetWindowRect(dock_hwnd_, &drc)) {
                                    in_dock = PtInRect(&drc, pt) != FALSE;
                                }
                            }
                            if (!in_strip && !in_dock) {
                                HideHoverPreview();
                                return 0;
                            }
                        }
                    }
                    preview_prev_mouse_down_ = cur_down;
                    return 0;
                }
                break;

            case WM_MOUSEMOVE: {
                KillTimer(dock_hwnd_, kTimerPreviewDismiss);
                const core::DipPoint raw = core::ToDip(core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, preview_surface_.DpiScale());
                const core::DipPoint pt{raw.x - kPadShadow, raw.y - kPadShadow};

                std::optional<std::size_t> hit_card;
                bool hit_close = false;
                for (std::size_t i = 0; i < preview_items_.size(); ++i) {
                    if (preview_items_[i].card_rect.Contains(pt)) {
                        hit_card = i;
                        hit_close = preview_items_[i].close_rect.Contains(pt);
                        break;
                    }
                }

                if (hit_card != hovered_preview_card_ || hit_close != preview_close_hover_) {
                    const bool card_changed = (hit_card != hovered_preview_card_);
                    hovered_preview_card_ = hit_card;
                    preview_close_hover_ = hit_close;

                    if (card_changed) {
                        if (hovered_preview_card_.has_value()) {
                            pending_peek_hwnd_ = preview_items_[*hovered_preview_card_].hwnd;
                            if (live_peek_.IsActive()) {
                                // Instant 0ms switch when sliding between sibling window thumbnails!
                                KillTimer(preview_hwnd_, kTimerLivePeekDelay);
                                live_peek_.Activate(pending_peek_hwnd_, preview_hwnd_);
                            } else {
                                SetTimer(preview_hwnd_, kTimerLivePeekDelay, 85, nullptr);
                            }
                        } else {
                            KillTimer(preview_hwnd_, kTimerLivePeekDelay);
                            pending_peek_hwnd_ = nullptr;
                            live_peek_.Deactivate();
                        }
                    }
                    RenderPreview();
                }

                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, preview_hwnd_, 0};
                TrackMouseEvent(&tme);
                return 0;
            }

            case WM_MOUSELEAVE:
                KillTimer(preview_hwnd_, kTimerLivePeekDelay);
                pending_peek_hwnd_ = nullptr;
                live_peek_.Deactivate();
                if (hovered_preview_card_.has_value() || preview_close_hover_) {
                    hovered_preview_card_.reset();
                    preview_close_hover_ = false;
                    RenderPreview();
                }
                if (!preview_pinned_by_click_) {
                    SetTimer(dock_hwnd_, kTimerPreviewDismiss, 200, nullptr);
                }
                return 0;

            case WM_LBUTTONUP: {
                const core::DipPoint raw = core::ToDip(core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, preview_surface_.DpiScale());
                const core::DipPoint pt{raw.x - kPadShadow, raw.y - kPadShadow};

                for (std::size_t i = 0; i < preview_items_.size(); ++i) {
                    if (preview_items_[i].card_rect.Contains(pt)) {
                        if (preview_items_[i].close_rect.Contains(pt)) {
                            ClosePreviewCardAt(i);
                            return 0;
                        }
                        HWND target = preview_items_[i].hwnd;
                        HideHoverPreview();
                        if (target != nullptr && IsWindow(target)) {
                            platform::WindowTracker::ActivateWindow(target);
                        }
                        return 0;
                    }
                }
                HideHoverPreview();
                return 0;
            }

            case WM_MBUTTONUP: {
                const core::DipPoint raw = core::ToDip(core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, preview_surface_.DpiScale());
                const core::DipPoint pt{raw.x - kPadShadow, raw.y - kPadShadow};
                for (std::size_t i = 0; i < preview_items_.size(); ++i) {
                    if (preview_items_[i].card_rect.Contains(pt)) {
                        ClosePreviewCardAt(i);
                        return 0;
                    }
                }
                return 0;
            }
        }
    } catch (...) {
    }
    return DefWindowProcW(preview_hwnd_, msg, wp, lp);
}

LRESULT BottomDockBar::HandleSysFlyoutMessage(UINT msg, WPARAM wp, LPARAM lp) noexcept {
    try {
        switch (msg) {
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATE;

            case WM_TIMER:
                if (wp == kTimerFlyoutLiveTick && flyout_mode_ != FlyoutMode::None) {
                    telemetry_ = platform::SystemControls::QueryTelemetry();
                    if (flyout_mode_ == FlyoutMode::QuickHub) {
                        media_ = platform::SystemControls::QueryMediaSession();
                    }
                    RenderFlyout();
                    return 0;
                }
                if (wp == kTimerFlyoutWatch && flyout_mode_ != FlyoutMode::None) {
                    if ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) {
                        HideSystemFlyout();
                        return 0;
                    }
                    if (GetTickCount64() - flyout_opened_tick_ >= 350ULL &&
                        platform::SystemControls::IsNativeShellFlyoutOpen()) {
                        HideSystemFlyout();
                        return 0;
                    }
                    const bool cur_down = AnyMouseButtonDown();
                    if (cur_down && !flyout_prev_mouse_down_ && active_slider_ == DragSlider::None) {
                        POINT pt{};
                        if (GetCursorPos(&pt)) {
                            const float dpi = sys_flyout_surface_.DpiScale();
                            const core::DipPoint p_dip = core::ToDip(core::PxPoint{pt.x, pt.y}, dpi);
                            const bool in_flyout = flyout_screen_card_dip_.Contains(p_dip);
                            bool in_status = false;
                            if (!in_flyout && status_hwnd_ != nullptr) {
                                RECT src{};
                                if (GetWindowRect(status_hwnd_, &src)) {
                                    const core::DipRect st_card_screen{
                                        static_cast<float>(src.left) / dpi + kPadShadow,
                                        static_cast<float>(src.top) / dpi + kPadShadow,
                                        status_card_dip_.width,
                                        status_card_dip_.height,
                                    };
                                    in_status = st_card_screen.Contains(p_dip);
                                }
                            }
                            if (!in_flyout && !in_status) {
                                HideSystemFlyout();
                                return 0;
                            }
                        }
                    }
                    flyout_prev_mouse_down_ = cur_down;
                    return 0;
                }
                break;

            case WM_KEYDOWN:
                if (wp == VK_ESCAPE) {
                    HideSystemFlyout();
                } else if (flyout_mode_ == FlyoutMode::Power) {
                    if (wp == VK_DOWN) {
                        hov_power_btn_ = hov_power_btn_.has_value() ? ((*hov_power_btn_ + 1) % 5) : 0;
                        RenderFlyout();
                    } else if (wp == VK_UP) {
                        hov_power_btn_ = hov_power_btn_.has_value() ? ((*hov_power_btn_ + 4) % 5) : 4;
                        RenderFlyout();
                    }
                }
                return 0;

            case WM_MOUSEWHEEL: {
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                if (delta != 0 && flyout_mode_ == FlyoutMode::QuickHub) {
                    platform::SystemControls::AdjustMasterVolume(delta > 0 ? 0.04f : -0.04f);
                    telemetry_ = platform::SystemControls::QueryTelemetry();
                    RenderFlyout();
                    RenderStatus();
                    return 0;
                }
                break;
            }

            case WM_LBUTTONDOWN: {
                if (flyout_mode_ == FlyoutMode::QuickHub) {
                    const core::DipPoint raw = core::ToDip(core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, sys_flyout_surface_.DpiScale());
                    const core::DipPoint pt{raw.x - kPadShadow, raw.y - kPadShadow};
                    const core::DipRect vol_hit{qh_vol_track_rect_.x - 8.0f, qh_vol_track_rect_.y - 10.0f, qh_vol_track_rect_.width + 16.0f, 28.0f};
                    const core::DipRect br_hit{qh_bright_track_rect_.x - 8.0f, qh_bright_track_rect_.y - 10.0f, qh_bright_track_rect_.width + 16.0f, 28.0f};
                    if (vol_hit.Contains(pt)) {
                        active_slider_ = DragSlider::Volume;
                        SetCapture(sys_flyout_hwnd_);
                        ApplySliderAt(DragSlider::Volume, pt.x);
                        return 0;
                    }
                    if (telemetry_.brightness_supported && br_hit.Contains(pt)) {
                        active_slider_ = DragSlider::Brightness;
                        SetCapture(sys_flyout_hwnd_);
                        ApplySliderAt(DragSlider::Brightness, pt.x);
                        return 0;
                    }
                }
                return 0;
            }

            case WM_MOUSEMOVE: {
                const core::DipPoint raw = core::ToDip(core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, sys_flyout_surface_.DpiScale());
                const core::DipPoint pt{raw.x - kPadShadow, raw.y - kPadShadow};

                if (active_slider_ != DragSlider::None) {
                    ApplySliderAt(active_slider_, pt.x);
                    return 0;
                }

                if (flyout_mode_ == FlyoutMode::Power) {
                    std::optional<std::size_t> nh;
                    for (std::size_t i = 0; i < power_sys_rects_.size(); ++i) {
                        if (power_sys_rects_[i].Contains(pt)) { nh = i; break; }
                    }
                    const bool nc = power_combo_rect_.Contains(pt);
                    std::optional<std::size_t> nd;
                    if (power_dropdown_open_) {
                        for (std::size_t i = 0; i < power_drop_rects_.size(); ++i) {
                            if (power_drop_rects_[i].Contains(pt)) { nd = i; break; }
                        }
                    }
                    if (nh != hov_power_btn_ || nc != hov_power_combo_ || nd != hov_power_drop_) {
                        hov_power_btn_ = nh;
                        hov_power_combo_ = nc;
                        hov_power_drop_ = nd;
                        RenderFlyout();
                    }
                } else if (flyout_mode_ == FlyoutMode::QuickHub) {
                    std::optional<std::size_t> nt;
                    for (std::size_t i = 0; i < 4; ++i) {
                        if (qh_tile_rects_[i].Contains(pt)) { nt = i; break; }
                    }
                    std::optional<std::size_t> nm;
                    if (media_.has_session) {
                        for (std::size_t i = 0; i < 3; ++i) {
                            if (qh_media_rects_[i].Contains(pt)) { nm = i; break; }
                        }
                    }
                    const bool nv = qh_vol_icon_rect_.Contains(pt);
                    const bool nqs = qh_native_qs_rect_.Contains(pt);
                    const bool nas = qh_all_settings_rect_.Contains(pt);
                    if (nt != hov_qh_tile_ || nm != hov_qh_media_ || nv != hov_qh_vol_icon_ || nqs != hov_qh_native_qs_ || nas != hov_qh_all_settings_) {
                        hov_qh_tile_ = nt;
                        hov_qh_media_ = nm;
                        hov_qh_vol_icon_ = nv;
                        hov_qh_native_qs_ = nqs;
                        hov_qh_all_settings_ = nas;
                        RenderFlyout();
                    }
                } else if (flyout_mode_ == FlyoutMode::Calendar) {
                    const bool p = cal_prev_rect_.Contains(pt);
                    const bool nx = cal_next_rect_.Contains(pt);
                    const bool td = cal_today_rect_.Contains(pt);
                    const bool nf = cal_notif_rect_.Contains(pt);
                    if (p != hov_cal_prev_ || nx != hov_cal_next_ || td != hov_cal_today_ || nf != hov_cal_notif_) {
                        hov_cal_prev_ = p;
                        hov_cal_next_ = nx;
                        hov_cal_today_ = td;
                        hov_cal_notif_ = nf;
                        RenderFlyout();
                    }
                } else if (flyout_mode_ == FlyoutMode::BackgroundApps) {
                    std::optional<std::size_t> nr;
                    std::optional<std::size_t> nc;
                    for (std::size_t i = 0; i < bg_apps_.size(); ++i) {
                        if (bg_apps_[i].close_rect.Contains(pt)) {
                            nr = i;
                            nc = i;
                            break;
                        }
                        if (bg_apps_[i].row_rect.Contains(pt)) {
                            nr = i;
                            break;
                        }
                    }
                    const bool bn = bg_native_tray_rect_.Contains(pt);
                    const bool bs = bg_settings_rect_.Contains(pt);
                    if (nr != hov_bg_row_ || nc != hov_bg_close_ || bn != hov_bg_native_tray_ || bs != hov_bg_settings_) {
                        hov_bg_row_ = nr;
                        hov_bg_close_ = nc;
                        hov_bg_native_tray_ = bn;
                        hov_bg_settings_ = bs;
                        RenderFlyout();
                    }
                }
                return 0;
            }

            case WM_LBUTTONUP: {
                if (active_slider_ != DragSlider::None) {
                    active_slider_ = DragSlider::None;
                    ReleaseCapture();
                    return 0;
                }

                const core::DipPoint raw = core::ToDip(core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, sys_flyout_surface_.DpiScale());
                const core::DipPoint pt{raw.x - kPadShadow, raw.y - kPadShadow};

                if (flyout_mode_ == FlyoutMode::Power) {
                    for (std::size_t i = 0; i < power_sys_rects_.size(); ++i) {
                        if (!power_sys_rects_[i].Contains(pt)) continue;
                        HideSystemFlyout();
                        if (i == 0) platform::SystemControls::OpenNativeStartMenu();
                        else if (i == 1) (void)platform::ShellScanner::OpenWindowsSettings("ms-settings:");
                        else if (i == 2) platform::SystemControls::OpenTaskManager();
                        else if (i == 3) (void)platform::ShellScanner::OpenTerminalAtDesktop();
                        else if (i == 4 && callbacks_.on_toggle_desktop_mode) callbacks_.on_toggle_desktop_mode();
                        return 0;
                    }
                    if (power_combo_rect_.Contains(pt)) {
                        SetPowerDropdownOpen(!power_dropdown_open_);
                        return 0;
                    }
                    if (power_dropdown_open_) {
                        for (std::size_t i = 0; i < power_drop_rects_.size(); ++i) {
                            if (!power_drop_rects_[i].Contains(pt)) continue;
                            if (i == 1 || i == 2) {
                                if (!armed_danger_btn_.has_value() || *armed_danger_btn_ != i) {
                                    armed_danger_btn_ = i;
                                    RenderFlyout();
                                    return 0;
                                }
                                HideSystemFlyout();
                                if (i == 1) platform::SystemControls::RestartSystem();
                                else platform::SystemControls::ShutdownSystem();
                                return 0;
                            }
                            HideSystemFlyout();
                            if (i == 0) platform::SystemControls::SleepSystem();
                            else if (i == 3) platform::SystemControls::LockScreen();
                            return 0;
                        }
                    }
                    if (armed_danger_btn_.has_value()) {
                        armed_danger_btn_.reset();
                        RenderFlyout();
                        return 0;
                    }
                } else if (flyout_mode_ == FlyoutMode::QuickHub) {
                    if (qh_vol_icon_rect_.Contains(pt)) {
                        platform::SystemControls::ToggleMasterMute();
                        telemetry_ = platform::SystemControls::QueryTelemetry();
                        RenderFlyout();
                        RenderStatus();
                        return 0;
                    }
                    if (media_.has_session) {
                        for (std::size_t i = 0; i < 3; ++i) {
                            if (qh_media_rects_[i].Contains(pt)) {
                                if (i == 0) platform::SystemControls::MediaPrevTrack();
                                else if (i == 1) platform::SystemControls::MediaPlayPause();
                                else platform::SystemControls::MediaNextTrack();
                                media_ = platform::SystemControls::QueryMediaSession();
                                RenderFlyout();
                                return 0;
                            }
                        }
                    }
                    for (std::size_t i = 0; i < 4; ++i) {
                        if (qh_tile_rects_[i].Contains(pt)) {
                            HideSystemFlyout();
                            if (i == 0) platform::SystemControls::OpenNativeWifiFlyout();
                            else if (i == 1) (void)platform::ShellScanner::OpenWindowsSettings("ms-settings:bluetooth");
                            else if (i == 2) (void)platform::ShellScanner::OpenWindowsSettings("ms-settings:powersleep");
                            else platform::SystemControls::OpenTaskManager();
                            return 0;
                        }
                    }
                    if (qh_native_qs_rect_.Contains(pt)) {
                        HideSystemFlyout();
                        platform::SystemControls::OpenNativeQuickSettings();
                        return 0;
                    }
                    if (qh_all_settings_rect_.Contains(pt)) {
                        HideSystemFlyout();
                        (void)platform::ShellScanner::OpenWindowsSettings("ms-settings:");
                        return 0;
                    }
                } else if (flyout_mode_ == FlyoutMode::Calendar) {
                    if (cal_prev_rect_.Contains(pt)) {
                        --cal_month_;
                        if (cal_month_ < 1) { cal_month_ = 12; --cal_year_; }
                        RenderFlyout();
                        return 0;
                    }
                    if (cal_next_rect_.Contains(pt)) {
                        ++cal_month_;
                        if (cal_month_ > 12) { cal_month_ = 1; ++cal_year_; }
                        RenderFlyout();
                        return 0;
                    }
                    if (cal_today_rect_.Contains(pt)) {
                        cal_year_ = telemetry_.year;
                        cal_month_ = telemetry_.month;
                        RenderFlyout();
                        return 0;
                    }
                    if (cal_notif_rect_.Contains(pt)) {
                        HideSystemFlyout();
                        platform::SystemControls::OpenNativeNotifications();
                        return 0;
                    }
                } else if (flyout_mode_ == FlyoutMode::BackgroundApps) {
                    if (bg_native_tray_rect_.Contains(pt)) {
                        HideSystemFlyout();
                        (void)platform::SystemControls::ToggleNativeTrayOverflow();
                        return 0;
                    }
                    if (bg_settings_rect_.Contains(pt)) {
                        HideSystemFlyout();
                        platform::SystemControls::OpenTaskbarSettings();
                        return 0;
                    }
                    for (std::size_t i = 0; i < bg_apps_.size(); ++i) {
                        if (bg_apps_[i].close_rect.Contains(pt)) {
                            if (armed_bg_kill_.has_value() && *armed_bg_kill_ == i) {
                                platform::SystemControls::CloseBackgroundApp(bg_apps_[i].app, true);
                                bg_apps_.erase(bg_apps_.begin() + static_cast<std::ptrdiff_t>(i));
                                armed_bg_kill_.reset();
                                RenderFlyout();
                            } else {
                                platform::SystemControls::CloseBackgroundApp(bg_apps_[i].app, false);
                                armed_bg_kill_ = i;
                                RenderFlyout();
                            }
                            return 0;
                        }
                        if (bg_apps_[i].row_rect.Contains(pt)) {
                            const auto target = bg_apps_[i].app;
                            HideSystemFlyout();
                            platform::SystemControls::WakeBackgroundApp(target);
                            return 0;
                        }
                    }
                }

                if (!core::DipRect{0.0f, 0.0f, flyout_size_dip_.width, flyout_size_dip_.height}.Contains(pt)) {
                    HideSystemFlyout();
                }
                return 0;
            }

            case WM_RBUTTONUP: {
                if (flyout_mode_ == FlyoutMode::BackgroundApps) {
                    const core::DipPoint raw = core::ToDip(core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, sys_flyout_surface_.DpiScale());
                    const core::DipPoint pt{raw.x - kPadShadow, raw.y - kPadShadow};
                    POINT sp{};
                    GetCursorPos(&sp);
                    for (std::size_t i = 0; i < bg_apps_.size(); ++i) {
                        if (bg_apps_[i].row_rect.Contains(pt)) {
                            const auto target = bg_apps_[i].app;
                            HideSystemFlyout();
                            if (callbacks_.on_request_bg_app_menu) {
                                callbacks_.on_request_bg_app_menu(target, {sp.x, sp.y});
                            }
                            return 0;
                        }
                    }
                }
                return 0;
            }
        }
    } catch (...) {
    }
    return DefWindowProcW(sys_flyout_hwnd_, msg, wp, lp);
}

} // namespace peek::ui
