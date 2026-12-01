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
constexpr float kBaseIconDip = 30.0f;
constexpr float kIconGapDip = 10.0f;
constexpr float kDockCardH = 46.0f;
constexpr float kDockRadius = 16.0f;
constexpr float kStatusCardH = 42.0f;
constexpr float kStatusRadius = 15.0f;

constexpr float kPreviewW = 252.0f;
constexpr float kPreviewH = 178.0f;
constexpr float kPreviewHeaderH = 32.0f;

constexpr UINT_PTR kTimerPreviewDelay = 8101;
constexpr UINT_PTR kTimerPreviewDismiss = 8102;
constexpr UINT_PTR kTimerFlyoutLiveTick = 8103;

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

std::string StemKeyFromPath(std::string_view path_utf8) {
    if (path_utf8.empty()) return {};
    const std::filesystem::path p(platform::Utf8ToWide(path_utf8));
    const std::wstring stem = p.stem().wstring();
    if (!stem.empty()) {
        return LowerAscii(platform::WideToUtf8(stem));
    }
    return core::DockPinStore::NormalizePathKey(path_utf8);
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
    preview_thumb_.Reset();
    if (sys_flyout_hwnd_ != nullptr && IsWindow(sys_flyout_hwnd_)) {
        KillTimer(sys_flyout_hwnd_, kTimerFlyoutLiveTick);
        DestroyWindow(sys_flyout_hwnd_);
        sys_flyout_hwnd_ = nullptr;
    }
    if (preview_hwnd_ != nullptr && IsWindow(preview_hwnd_)) {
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
    status_hwnd_ = CreateWindowExW(ex_noact, kStatusClass, L"PeekDeck Status", WS_POPUP, 0, 0, 320, 90, nullptr, nullptr, instance_, this);
    preview_hwnd_ = CreateWindowExW(ex_noact, kPreviewClass, L"PeekDeck Preview", WS_POPUP, 0, 0, 290, 216, nullptr, nullptr, instance_, this);
    sys_flyout_hwnd_ = CreateWindowExW(ex_act, kSysFlyoutClass, L"PeekDeck Flyout", WS_POPUP, 0, 0, 380, 380, nullptr, nullptr, instance_, this);

    if (!dock_hwnd_ || !status_hwnd_ || !preview_hwnd_ || !sys_flyout_hwnd_) {
        return std::unexpected(platform::LastWin32Error("CreateWindowExW for BottomDockBar failed"));
    }

    PEEK_TRY(dock_surface_.Bind(*gfx_, dock_hwnd_, {420, 140}));
    PEEK_TRY(status_surface_.Bind(*gfx_, status_hwnd_, {320, 90}));
    PEEK_TRY(preview_surface_.Bind(*gfx_, preview_hwnd_, {290, 216}));
    PEEK_TRY(sys_flyout_surface_.Bind(*gfx_, sys_flyout_hwnd_, {380, 380}));
    PEEK_TRY(EnsureResources());

    LoadPins();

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

void BottomDockBar::LoadPins() {
    pinned_apps_.clear();
    const std::string p = platform::SystemControls::GetAppDataFileUtf8("dock_pins.json");
    std::ifstream in(platform::Utf8ToWide(p).c_str(), std::ios::binary);
    if (in) {
        std::ostringstream ss;
        ss << in.rdbuf();
        pinned_apps_ = core::DockPinStore::DeserializeJson(ss.str());
    }

    if (pinned_apps_.empty()) {
        wchar_t win_dir[MAX_PATH]{};
        GetWindowsDirectoryW(win_dir, MAX_PATH);
        const std::string explorer_exe = platform::WideToUtf8(std::wstring(win_dir) + L"\\explorer.exe");
        pinned_apps_.push_back({"explorer", "文件资源管理器", explorer_exe});

        for (auto& discovered : platform::SystemControls::DiscoverWindowsPinnedTaskbarApps()) {
            const bool dup = std::any_of(pinned_apps_.begin(), pinned_apps_.end(), [&](const auto& existing) {
                return existing.key_lower == discovered.key_lower;
            });
            if (!dup) {
                pinned_apps_.push_back(std::move(discovered));
            }
        }
        SavePins();
    }
}

void BottomDockBar::SavePins() const {
    const std::string p = platform::SystemControls::GetAppDataFileUtf8("dock_pins.json");
    std::ofstream out(platform::Utf8ToWide(p).c_str(), std::ios::binary | std::ios::trunc);
    if (out) {
        out << core::DockPinStore::SerializeJson(pinned_apps_);
    }
}

bool BottomDockBar::IsPathPinned(std::string_view path_or_key_utf8) const noexcept {
    if (path_or_key_utf8.empty()) return false;
    const std::string norm_path = core::DockPinStore::NormalizePathKey(path_or_key_utf8);
    const std::string stem_key = StemKeyFromPath(path_or_key_utf8);
    for (const auto& p : pinned_apps_) {
        if (p.key_lower == norm_path ||
            p.key_lower == stem_key ||
            core::DockPinStore::NormalizePathKey(p.launch_path_utf8) == norm_path) {
            return true;
        }
    }
    return false;
}

void BottomDockBar::PinAppOrFile(std::string_view launch_path_utf8, std::string_view label_utf8) {
    if (launch_path_utf8.empty() || IsPathPinned(launch_path_utf8)) {
        return;
    }
    const std::string stem_key = StemKeyFromPath(launch_path_utf8);
    std::string label = label_utf8.empty() ? stem_key : std::string(label_utf8);
    pinned_apps_.push_back({stem_key, std::move(label), std::string(launch_path_utf8)});
    SavePins();
    RefreshState();
}

void BottomDockBar::UnpinByKeyOrPath(std::string_view key_or_path_utf8) {
    const std::string norm = core::DockPinStore::NormalizePathKey(key_or_path_utf8);
    const std::string stem = StemKeyFromPath(key_or_path_utf8);
    const auto prev_n = pinned_apps_.size();
    std::erase_if(pinned_apps_, [&](const core::DockPinnedApp& p) {
        return p.key_lower == norm ||
               p.key_lower == stem ||
               core::DockPinStore::NormalizePathKey(p.launch_path_utf8) == norm;
    });
    if (pinned_apps_.size() != prev_n) {
        SavePins();
        RefreshState();
    }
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

void BottomDockBar::UpdateAutoDodge(POINT cursor_px) {
    if (!enabled_ || suppressed_) {
        return;
    }

    const core::PxRect mon = platform::DesktopHost::GetPrimaryMonitorRectPx();
    const float dpi = dock_surface_.DpiScale();
    const int bottom_zone_px = static_cast<int>(std::lround(58.0f * dpi));
    const int reveal_keep_px = static_cast<int>(std::lround(96.0f * dpi));
    const int mon_bottom = mon.y + mon.height;

    const bool has_fullscreen_or_max = platform::WindowTracker::HasMaximizedOrBottomOverlappingWindow(
        bottom_zone_px,
        GetCurrentProcessId());

    if (!has_fullscreen_or_max) {
        auto_dodged_ = false;
        edge_revealed_ = false;
        hide_grace_ticks_ = 0;
        UpdateVisibility();
        return;
    }

    // Foreground window is maximized or fullscreen -> macOS auto-hide with instant bottom-edge reveal!
    const bool at_bottom_edge =
        cursor_px.x >= mon.x && cursor_px.x <= mon.x + mon.width &&
        cursor_px.y >= mon_bottom - 4;
    const bool in_dock_band =
        cursor_px.x >= mon.x && cursor_px.x <= mon.x + mon.width &&
        cursor_px.y >= mon_bottom - reveal_keep_px;
    const bool interaction_active =
        dock_hovering_ || status_hovering_ || preview_visible_ || (flyout_mode_ != FlyoutMode::None);

    if (at_bottom_edge) {
        edge_revealed_ = true;
        hide_grace_ticks_ = 0;
    } else if (edge_revealed_) {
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

void BottomDockBar::RefreshState() {
    if (!enabled_) return;

    telemetry_ = platform::SystemControls::QueryTelemetry();

    entries_.clear();
    for (const auto& pin : pinned_apps_) {
        DockEntry de{};
        de.key_lower = pin.key_lower;
        de.label_utf8 = pin.label_utf8;
        de.launch_path_utf8 = pin.launch_path_utf8;
        de.is_pinned = true;
        de.icon_bmp = GetOrLoadIcon("pin:" + pin.launch_path_utf8, nullptr, pin.launch_path_utf8);
        entries_.push_back(std::move(de));
    }

    auto live_wins = platform::WindowTracker::EnumerateUserWindows(GetCurrentProcessId());
    for (const auto& tw : live_wins) {
        const std::string proc_key = LowerAscii(!tw.process_name_utf8.empty() ? tw.process_name_utf8 : tw.title_utf8);
        bool merged = false;
        for (auto& e : entries_) {
            if (e.key_lower == proc_key ||
                (!tw.exe_path_utf8.empty() && core::DockPinStore::NormalizePathKey(e.launch_path_utf8) == core::DockPinStore::NormalizePathKey(tw.exe_path_utf8))) {
                e.hwnds.push_back(tw.hwnd);
                if (tw.is_active) e.is_active = true;
                if (!e.icon_bmp) {
                    e.icon_bmp = GetOrLoadIcon("run:" + proc_key, tw.hwnd, tw.exe_path_utf8);
                }
                merged = true;
                break;
            }
        }
        if (merged || entries_.size() >= 14) continue;

        DockEntry de{};
        de.key_lower = proc_key;
        de.label_utf8 = !tw.process_name_utf8.empty() ? tw.process_name_utf8 : tw.title_utf8;
        de.launch_path_utf8 = tw.exe_path_utf8;
        de.hwnds.push_back(tw.hwnd);
        de.is_active = tw.is_active;
        de.icon_bmp = GetOrLoadIcon("run:" + proc_key, tw.hwnd, tw.exe_path_utf8);
        entries_.push_back(std::move(de));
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

    // Bottom-Right Liquid Glass Capsule (4 crisp zones: ModeDot | 2-line Clock/Date | Wi-Fi+Vol+Bat% | Power)
    const bool has_bat = telemetry_.battery_percent >= 0;
    const float st_w = has_bat ? 244.0f : 198.0f;
    status_card_dip_ = {st_w, kStatusCardH};

    // Main Center Tahoe Liquid Glass Dock (sleek compact proportions)
    const std::size_t n = entries_.size();
    constexpr float kPadX = 12.0f;
    constexpr float kDividerSpace = 14.0f;
    constexpr float kFolderBtn = 30.0f;
    const float apps_w = static_cast<float>(n) * kBaseIconDip +
                         static_cast<float>(n > 0 ? n - 1 : 0) * kIconGapDip;
    const float dock_w = std::clamp(
        kPadX * 2.0f + apps_w + kDividerSpace + kFolderBtn,
        130.0f,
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
    SetWindowPos(
        dock_hwnd_,
        HWND_TOPMOST,
        dock_outer_px.x,
        dock_outer_px.y,
        dock_outer_px.width,
        dock_outer_px.height,
        SWP_NOACTIVATE | (visible_ ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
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
    SetWindowPos(
        status_hwnd_,
        HWND_TOPMOST,
        st_outer_px.x,
        st_outer_px.y,
        st_outer_px.width,
        st_outer_px.height,
        SWP_NOACTIVATE | (visible_ ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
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
    const float max_scale = 1.0f + 0.18f * mag_amt;
    const float baseline_y = h - 8.5f;

    icon_slots_ = core::DockLayoutMath::ComputeMagnifiedSlots(
        entries_.size(),
        12.0f,
        kBaseIconDip,
        kIconGapDip,
        baseline_y,
        dock_hovering_ || mag_amt > 0.01f,
        dock_pointer_x_dip_,
        max_scale,
        56.0f);

    for (std::size_t i = 0; i < entries_.size() && i < icon_slots_.size(); ++i) {
        const auto& e = entries_[i];
        const auto& s = icon_slots_[i];

        if (hovered_entry_.has_value() && *hovered_entry_ == i) {
            const core::DipRect glow{s.rect_dip.x - 3.0f, s.rect_dip.y - 3.0f, s.rect_dip.width + 6.0f, s.rect_dip.height + 6.0f};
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
            if (e.is_active) {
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

    folder_btn_rect_ = {w - 12.0f - 30.0f, (h - 30.0f) * 0.5f - 0.5f, 30.0f, 30.0f};
    const float div_x = folder_btn_rect_.x - 7.5f;
    dc->DrawLine(D2D1::Point2F(div_x, 11.0f), D2D1::Point2F(div_x, h - 11.0f), tile_border.Get(), 0.85f);

    const D2D1_ROUNDED_RECT frr = D2D1::RoundedRect(ToD2D(folder_btn_rect_), 9.0f, 9.0f);
    dc->FillRoundedRectangle(frr, soft_tile.Get());
    dc->DrawRoundedRectangle(frr, hover_folder_btn_ ? accent.Get() : tile_border.Get(), hover_folder_btn_ ? 1.25f : 0.9f);
    const wchar_t fld_g[] = L"\uE8B7";
    dc->DrawTextW(fld_g, 1, icon_format_.Get(), ToD2D(folder_btn_rect_), hover_folder_btn_ ? accent.Get() : text.Get());

    if (!preview_visible_ && (hovered_entry_.has_value() || hover_folder_btn_)) {
        std::string tip_utf8;
        float tip_cx = 0.0f;
        float tip_bottom = -8.0f;
        if (hovered_entry_.has_value() && *hovered_entry_ < entries_.size() && *hovered_entry_ < icon_slots_.size()) {
            tip_utf8 = entries_[*hovered_entry_].label_utf8;
            tip_cx = icon_slots_[*hovered_entry_].center_x_dip;
            tip_bottom = icon_slots_[*hovered_entry_].rect_dip.Top() - 7.0f;
        } else if (hover_folder_btn_) {
            tip_utf8 = "收纳卡片";
            tip_cx = folder_btn_rect_.Center().x;
            tip_bottom = -8.0f;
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

    // Compute 4 distinct interactive zones with individual hover/active capsules
    const bool has_bat = telemetry_.battery_percent >= 0;
    st_mode_rect_ = {5.0f, 6.0f, 20.0f, h - 12.0f};
    st_clock_rect_ = {26.0f, 4.0f, 62.0f, h - 8.0f};
    st_power_rect_ = {w - 34.0f, 5.0f, 29.0f, h - 10.0f};
    st_quick_rect_ = {st_clock_rect_.Right() + 5.0f, 4.0f, st_power_rect_.x - 8.0f - (st_clock_rect_.Right() + 5.0f), h - 8.0f};

    // Zone 1: Mode dot
    if (hov_status_zone_ == StatusZone::ModeDot) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(st_mode_rect_), 8.0f, 8.0f), hover_bg.Get());
    }
    dc->FillEllipse(
        D2D1::Ellipse(D2D1::Point2F(st_mode_rect_.Center().x, h * 0.5f), 3.6f, 3.6f),
        peek_desktop_active_ ? accent.Get() : muted.Get());

    // Zone 2: Two-line Clock + Short Date (Click -> Liquid Glass Calendar Flyout!)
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

    // Zone 3: Wi-Fi + Volume + Battery% Cluster (Click -> Rich Liquid Glass Quick Hub!)
    if (flyout_mode_ == FlyoutMode::QuickHub) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(st_quick_rect_), 9.0f, 9.0f), active_bg.Get());
    } else if (hov_status_zone_ == StatusZone::QuickCluster) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(st_quick_rect_), 9.0f, 9.0f), hover_bg.Get());
    }
    float qx = st_quick_rect_.x + 3.0f;
    const wchar_t wifi_g[] = {telemetry_.wifi_connected ? L'\uE701' : L'\uF384', L'\0'};
    dc->DrawTextW(wifi_g, 1, status_icon_format_.Get(), D2D1::RectF(qx, 0.0f, qx + 21.0f, h), telemetry_.wifi_connected ? text.Get() : muted.Get());
    qx += 22.0f;

    const wchar_t vol_g[] = {telemetry_.master_muted || telemetry_.master_volume < 0.01f ? L'\uE74F' : L'\uE767', L'\0'};
    dc->DrawTextW(vol_g, 1, status_icon_format_.Get(), D2D1::RectF(qx, 0.0f, qx + 21.0f, h), text.Get());
    qx += 22.0f;

    if (has_bat) {
        const wchar_t bat_g[] = {telemetry_.battery_charging ? L'\uE83E' : L'\uE83F', L'\0'};
        dc->DrawTextW(bat_g, 1, status_icon_format_.Get(), D2D1::RectF(qx, 0.0f, qx + 20.0f, h), telemetry_.battery_charging ? accent.Get() : text.Get());
        const std::wstring pct = platform::Utf8ToWide(std::format("{}%", telemetry_.battery_percent));
        dc->DrawTextW(pct.c_str(), static_cast<UINT32>(pct.size()), status_pct_format_.Get(), D2D1::RectF(qx + 19.5f, 0.0f, st_quick_rect_.Right() - 2.0f, h), muted.Get());
    }

    // Subtle divider + Zone 4: Dedicated Power / System T1 Button
    dc->DrawLine(D2D1::Point2F(st_power_rect_.x - 4.0f, 11.0f), D2D1::Point2F(st_power_rect_.x - 4.0f, h - 11.0f), div_brush.Get(), 0.8f);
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
    telemetry_ = platform::SystemControls::QueryTelemetry();
    if (mode == FlyoutMode::QuickHub) {
        media_ = platform::SystemControls::QueryMediaSession();
        const float h = media_.has_session ? 366.0f : 284.0f;
        flyout_size_dip_ = {340.0f, h};
    } else if (mode == FlyoutMode::Calendar) {
        cal_year_ = telemetry_.year;
        cal_month_ = telemetry_.month;
        flyout_size_dip_ = {312.0f, 326.0f};
    } else {
        flyout_size_dip_ = {308.0f, 148.0f};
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

    const core::DipRect outer{
        fx - kPadShadow,
        fy - kPadShadow,
        flyout_size_dip_.width + kPadShadow * 2.0f,
        flyout_size_dip_.height + kPadShadow * 2.0f,
    };
    const core::PxRect outer_px = core::ToPx(outer, dpi);

    SetWindowPos(sys_flyout_hwnd_, HWND_TOPMOST, outer_px.x, outer_px.y, outer_px.width, outer_px.height, SWP_SHOWWINDOW);
    (void)sys_flyout_surface_.Resize({outer_px.width, outer_px.height});
    sys_flyout_surface_.SetGlassCardRect({kPadShadow, kPadShadow, flyout_size_dip_.width, flyout_size_dip_.height}, 18.0f);

    flyout_mode_ = mode;
    hov_power_btn_.reset();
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

    if (mode == FlyoutMode::QuickHub || mode == FlyoutMode::Calendar) {
        SetTimer(sys_flyout_hwnd_, kTimerFlyoutLiveTick, 1000, nullptr);
    } else {
        KillTimer(sys_flyout_hwnd_, kTimerFlyoutLiveTick);
    }

    flyout_spring_.SnapTo(0.0f);
    flyout_spring_.SetTarget(1.0f);
    sys_flyout_surface_.SetVisualTransform(0.95f, static_cast<float>(outer_px.width) * 0.5f, static_cast<float>(outer_px.height), 0.0f);

    SetForegroundWindow(sys_flyout_hwnd_);
    SetFocus(sys_flyout_hwnd_);
    RenderStatus();
    RenderFlyout();
}

void BottomDockBar::HideSystemFlyout() noexcept {
    if (flyout_mode_ == FlyoutMode::None) return;
    flyout_mode_ = FlyoutMode::None;
    active_slider_ = DragSlider::None;
    armed_danger_btn_.reset();
    flyout_spring_.SnapTo(0.0f);
    if (sys_flyout_hwnd_) {
        KillTimer(sys_flyout_hwnd_, kTimerFlyoutLiveTick);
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
    } else if (flyout_mode_ == FlyoutMode::Power) {
        RenderPowerFlyout(dc, w, h);
    }

    (void)sys_flyout_surface_.EndDrawAndPresent(false);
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
    platform::ComPtr<ID2D1SolidColorBrush> tile_bg, hov_bg, danger_bg, danger_armed_bg, text, muted, accent, danger_txt, div_b;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.075f), &tile_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &hov_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.94f, 0.26f, 0.28f, 0.24f), &danger_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.92f, 0.20f, 0.24f, 0.72f), &danger_armed_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.97f, 0.98f, 1.0f, 0.98f), &text);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.78f, 0.84f, 0.94f, 0.82f), &muted);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.30f, 0.86f, 1.0f, 0.98f), &accent);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.62f, 0.62f, 0.98f), &danger_txt);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.15f), &div_b);

    struct SysItem {
        const wchar_t* glyph;
        const wchar_t* label;
        const wchar_t* armed_label;
        bool destructive;
    };
    const SysItem items[8] = {
        {L"\uE713", L"系统设置", L"系统设置", false},
        {L"\uE9D9", L"任务管理", L"任务管理", false},
        {L"\uE7A8", L"屏幕截图", L"屏幕截图", false},
        {L"\uE8AB", L"原生桌面", L"原生桌面", false},
        {L"\uE72E", L"锁定屏幕", L"锁定屏幕", false},
        {L"\uE708", L"睡眠", L"睡眠", false},
        {L"\uE777", L"重启", L"确认重启", true},
        {L"\uE7E8", L"关机", L"确认关机", true},
    };

    constexpr float kPad = 12.0f;
    constexpr float kGap = 8.0f;
    const float btn_w = (w - kPad * 2.0f - kGap * 3.0f) / 4.0f;
    constexpr float kBtnH = 54.0f;

    for (std::size_t i = 0; i < 8; ++i) {
        const std::size_t row = i / 4;
        const std::size_t col = i % 4;
        const float bx = kPad + static_cast<float>(col) * (btn_w + kGap);
        const float by = kPad + static_cast<float>(row) * (kBtnH + 16.0f);
        power_btn_rects_[i] = {bx, by, btn_w, kBtnH};

        const bool hov = hov_power_btn_.has_value() && *hov_power_btn_ == i;
        const bool armed = armed_danger_btn_.has_value() && *armed_danger_btn_ == i;

        ID2D1SolidColorBrush* bg = tile_bg.Get();
        if (armed) bg = danger_armed_bg.Get();
        else if (hov) bg = items[i].destructive ? danger_bg.Get() : hov_bg.Get();

        const D2D1_ROUNDED_RECT brr = D2D1::RoundedRect(ToD2D(power_btn_rects_[i]), 12.0f, 12.0f);
        dc->FillRoundedRectangle(brr, bg);
        if (armed) {
            dc->DrawRoundedRectangle(brr, danger_txt.Get(), 1.2f);
        }

        ID2D1SolidColorBrush* fg = armed
            ? text.Get()
            : (items[i].destructive && hov ? danger_txt.Get() : (hov ? accent.Get() : text.Get()));

        dc->DrawTextW(items[i].glyph, 1, sys_icon_format_.Get(), D2D1::RectF(bx, by + 5.0f, bx + btn_w, by + 33.0f), fg);
        const wchar_t* lbl = armed ? items[i].armed_label : items[i].label;
        dc->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), sys_label_format_.Get(), D2D1::RectF(bx, by + 32.0f, bx + btn_w, by + kBtnH - 3.0f), armed ? text.Get() : (hov ? fg : muted.Get()));
    }

    const float div_y = kPad + kBtnH + 8.0f;
    dc->DrawLine(D2D1::Point2F(16.0f, div_y), D2D1::Point2F(w - 16.0f, div_y), div_b.Get(), 0.85f);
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

void BottomDockBar::ShowHoverPreviewFor(std::size_t entry_idx) {
    if (flyout_mode_ != FlyoutMode::None || entry_idx >= entries_.size() || entries_[entry_idx].hwnds.empty() || entry_idx >= icon_slots_.size()) {
        HideHoverPreview();
        return;
    }

    HWND target = entries_[entry_idx].hwnds.front();
    if (!IsWindow(target)) {
        HideHoverPreview();
        return;
    }

    preview_target_hwnd_ = target;
    wchar_t tbuf[256]{};
    const int tlen = GetWindowTextW(target, tbuf, static_cast<int>(std::size(tbuf)));
    preview_title_utf8_ = tlen > 0 ? platform::WideToUtf8(std::wstring(tbuf, static_cast<std::size_t>(tlen))) : entries_[entry_idx].label_utf8;

    RECT dock_rc{};
    GetWindowRect(dock_hwnd_, &dock_rc);
    const float dpi = dock_surface_.DpiScale();
    const float icon_screen_cx_dip = static_cast<float>(dock_rc.left) / dpi + kPadShadow + icon_slots_[entry_idx].center_x_dip;
    const float dock_top_dip = static_cast<float>(dock_rc.top) / dpi + kPadShadow + kTopHeadroom;

    const core::PxRect area_px = platform::DesktopHost::GetPrimaryMonitorRectPx();
    const core::DipRect area_dip = core::ToDip(area_px, dpi);
    const float px = std::clamp(icon_screen_cx_dip - kPreviewW * 0.5f, area_dip.Left() + 12.0f, area_dip.Right() - kPreviewW - 12.0f);
    const float py = std::max(area_dip.Top() + 12.0f, dock_top_dip - kPreviewH - 14.0f);

    const core::DipRect outer{px - kPadShadow, py - kPadShadow, kPreviewW + kPadShadow * 2.0f, kPreviewH + kPadShadow * 2.0f};
    const core::PxRect outer_px = core::ToPx(outer, dpi);

    SetWindowPos(preview_hwnd_, HWND_TOPMOST, outer_px.x, outer_px.y, outer_px.width, outer_px.height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    (void)preview_surface_.Resize({outer_px.width, outer_px.height});
    preview_surface_.SetGlassCardRect({kPadShadow, kPadShadow, kPreviewW, kPreviewH}, 15.0f);

    (void)preview_thumb_.Register(preview_hwnd_, target);
    preview_visible_ = true;
    preview_close_hover_ = false;
    RenderDock();
    RenderPreview();
}

void BottomDockBar::HideHoverPreview() noexcept {
    if (dock_hwnd_ != nullptr) {
        KillTimer(dock_hwnd_, kTimerPreviewDelay);
        KillTimer(dock_hwnd_, kTimerPreviewDismiss);
    }
    preview_thumb_.Hide();
    preview_thumb_.Reset();
    preview_visible_ = false;
    preview_target_hwnd_ = nullptr;
    if (preview_hwnd_ != nullptr) {
        ShowWindow(preview_hwnd_, SW_HIDE);
    }
}

void BottomDockBar::RenderPreview() {
    if (!preview_visible_) return;
    ID2D1DeviceContext* dc = preview_surface_.BeginDraw();
    if (!dc) return;

    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    dc->SetTransform(D2D1::Matrix3x2F::Translation(kPadShadow, kPadShadow));

    DrawLiquidGlassCapsule(dc, preview_surface_.HasLiveBackdropBlur(), kPreviewW, kPreviewH, 15.0f);

    platform::ComPtr<ID2D1SolidColorBrush> inner_b, text_b, danger_b;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.04f, 0.06f, 0.10f, 0.88f), &inner_b);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.96f, 0.98f, 1.0f, 0.97f), &text_b);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.94f, 0.28f, 0.30f, 0.36f), &danger_b);

    const std::wstring wt = platform::Utf8ToWide(preview_title_utf8_);
    dc->DrawTextW(wt.c_str(), static_cast<UINT32>(wt.size()), preview_title_format_.Get(), D2D1::RectF(12.0f, 0.0f, kPreviewW - 34.0f, kPreviewHeaderH), text_b.Get());

    const core::DipRect cls_rc{kPreviewW - 28.0f, 4.0f, 22.0f, 22.0f};
    if (preview_close_hover_) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(cls_rc), 6.0f, 6.0f), danger_b.Get());
    }
    const wchar_t xg[] = L"\uE711";
    dc->DrawTextW(xg, 1, status_icon_format_.Get(), ToD2D(cls_rc), text_b.Get());

    const core::DipRect inner{8.0f, kPreviewHeaderH, kPreviewW - 16.0f, kPreviewH - kPreviewHeaderH - 8.0f};
    dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(inner), 9.0f, 9.0f), inner_b.Get());

    (void)preview_surface_.EndDrawAndPresent(false);

    if (preview_thumb_.IsValid()) {
        const core::PxSize src = preview_thumb_.QuerySourceSize();
        if (src.width > 0 && src.height > 0) {
            const float dpi = preview_surface_.DpiScale();
            const core::PxRect dest_px = core::ToPx(core::DipRect{kPadShadow + inner.x, kPadShadow + inner.y, inner.width, inner.height}, dpi);
            const double sc = std::min(
                static_cast<double>(dest_px.width) / static_cast<double>(src.width),
                static_cast<double>(dest_px.height) / static_cast<double>(src.height));
            const int fw = std::max(4, static_cast<int>(std::lround(src.width * sc)));
            const int fh = std::max(4, static_cast<int>(std::lround(src.height * sc)));
            const core::PxRect fit{
                dest_px.x + (dest_px.width - fw) / 2,
                dest_px.y + (dest_px.height - fh) / 2,
                fw,
                fh,
            };
            preview_thumb_.Update(fit, {0, 0, src.width, src.height}, 255, true);
        }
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
                    if (hit.has_value() && !entries_[*hit].hwnds.empty()) {
                        SetTimer(dock_hwnd_, kTimerPreviewDelay, 260, nullptr);
                    } else {
                        KillTimer(dock_hwnd_, kTimerPreviewDelay);
                        HideHoverPreview();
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
                if (preview_visible_) {
                    SetTimer(dock_hwnd_, kTimerPreviewDismiss, 220, nullptr);
                }
                RenderDock();
                return 0;

            case WM_TIMER:
                if (wp == kTimerPreviewDelay) {
                    KillTimer(dock_hwnd_, kTimerPreviewDelay);
                    if (hovered_entry_.has_value()) {
                        ShowHoverPreviewFor(*hovered_entry_);
                    }
                    return 0;
                }
                if (wp == kTimerPreviewDismiss) {
                    KillTimer(dock_hwnd_, kTimerPreviewDismiss);
                    HideHoverPreview();
                    return 0;
                }
                break;

            case WM_LBUTTONUP: {
                const core::DipPoint raw = core::ToDip(core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, dock_surface_.DpiScale());
                const core::DipPoint pt{raw.x - kPadShadow, raw.y - (kPadShadow + kTopHeadroom)};
                HideHoverPreview();

                if (folder_btn_rect_.Contains(pt)) {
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
                        if (!e.hwnds.empty()) {
                            HWND target = e.hwnds.front();
                            if (e.is_active && GetForegroundWindow() == target && !IsIconic(target)) {
                                ShowWindow(target, SW_MINIMIZE);
                            } else {
                                platform::WindowTracker::ActivateWindow(target);
                            }
                        } else if (!e.launch_path_utf8.empty()) {
                            (void)platform::ShellScanner::LaunchItem(e.launch_path_utf8);
                        }
                        return 0;
                    }
                }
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
                        info.primary_hwnd = e.hwnds.empty() ? nullptr : e.hwnds.front();
                        info.is_pinned = e.is_pinned;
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
                        platform::WindowTracker::CloseWindowGracefully(entries_[i].hwnds.front());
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
                        if (callbacks_.on_toggle_desktop_mode) callbacks_.on_toggle_desktop_mode();
                        break;
                    case StatusZone::ClockDate:
                        OpenFlyout(FlyoutMode::Calendar);
                        break;
                    case StatusZone::QuickCluster:
                        OpenFlyout(FlyoutMode::QuickHub);
                        break;
                    case StatusZone::PowerBtn:
                        OpenFlyout(FlyoutMode::Power);
                        break;
                    case StatusZone::None:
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

            case WM_MOUSEMOVE: {
                KillTimer(dock_hwnd_, kTimerPreviewDismiss);
                const core::DipPoint raw = core::ToDip(core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, preview_surface_.DpiScale());
                const core::DipPoint pt{raw.x - kPadShadow, raw.y - kPadShadow};
                const core::DipRect cls_rc{kPreviewW - 28.0f, 4.0f, 22.0f, 22.0f};
                const bool ch = cls_rc.Contains(pt);
                if (ch != preview_close_hover_) {
                    preview_close_hover_ = ch;
                    RenderPreview();
                }
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, preview_hwnd_, 0};
                TrackMouseEvent(&tme);
                return 0;
            }

            case WM_MOUSELEAVE:
                preview_close_hover_ = false;
                SetTimer(dock_hwnd_, kTimerPreviewDismiss, 180, nullptr);
                return 0;

            case WM_LBUTTONUP: {
                const core::DipPoint raw = core::ToDip(core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, preview_surface_.DpiScale());
                const core::DipPoint pt{raw.x - kPadShadow, raw.y - kPadShadow};
                const core::DipRect cls_rc{kPreviewW - 28.0f, 4.0f, 22.0f, 22.0f};
                HWND target = preview_target_hwnd_;
                HideHoverPreview();
                if (target != nullptr) {
                    if (cls_rc.Contains(pt)) {
                        platform::WindowTracker::CloseWindowGracefully(target);
                    } else {
                        platform::WindowTracker::ActivateWindow(target);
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
            case WM_ACTIVATE:
                if (LOWORD(wp) == WA_INACTIVE && flyout_mode_ != FlyoutMode::None) {
                    HideSystemFlyout();
                }
                return 0;

            case WM_TIMER:
                if (wp == kTimerFlyoutLiveTick && flyout_mode_ != FlyoutMode::None) {
                    telemetry_ = platform::SystemControls::QueryTelemetry();
                    if (flyout_mode_ == FlyoutMode::QuickHub) {
                        media_ = platform::SystemControls::QueryMediaSession();
                    }
                    RenderFlyout();
                    return 0;
                }
                break;

            case WM_KEYDOWN:
                if (wp == VK_ESCAPE) {
                    HideSystemFlyout();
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
                    for (std::size_t i = 0; i < power_btn_rects_.size(); ++i) {
                        if (power_btn_rects_[i].Contains(pt)) { nh = i; break; }
                    }
                    if (nh != hov_power_btn_) {
                        hov_power_btn_ = nh;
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
                    for (std::size_t i = 0; i < power_btn_rects_.size(); ++i) {
                        if (!power_btn_rects_[i].Contains(pt)) continue;
                        if (i == 6 || i == 7) {
                            if (!armed_danger_btn_.has_value() || *armed_danger_btn_ != i) {
                                armed_danger_btn_ = i;
                                RenderFlyout();
                                return 0;
                            }
                            HideSystemFlyout();
                            if (i == 6) platform::SystemControls::RestartSystem();
                            else platform::SystemControls::ShutdownSystem();
                            return 0;
                        }
                        HideSystemFlyout();
                        if (i == 0) (void)platform::ShellScanner::OpenWindowsSettings("ms-settings:");
                        else if (i == 1) platform::SystemControls::OpenTaskManager();
                        else if (i == 2) platform::SystemControls::TriggerScreenSnip();
                        else if (i == 3 && callbacks_.on_toggle_desktop_mode) callbacks_.on_toggle_desktop_mode();
                        else if (i == 4) platform::SystemControls::LockScreen();
                        else if (i == 5) platform::SystemControls::SleepSystem();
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
                }

                if (!core::DipRect{0.0f, 0.0f, flyout_size_dip_.width, flyout_size_dip_.height}.Contains(pt)) {
                    HideSystemFlyout();
                }
                return 0;
            }
        }
    } catch (...) {
    }
    return DefWindowProcW(sys_flyout_hwnd_, msg, wp, lp);
}

} // namespace peek::ui
