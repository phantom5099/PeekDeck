#include "ui/desktop_canvas.hpp"

#include "core/layout_store.hpp"
#include "core/log.hpp"
#include "platform/encoding.hpp"
#include "platform/shell_context_menu.hpp"
#include "platform/shell_scanner.hpp"
#include "platform/system_controls.hpp"

#include <dwmapi.h>
#include <ole2.h>
#include <windowsx.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace peek::ui {

namespace {

constexpr wchar_t kDesktopClassName[] = L"PeekDeckDesktopCanvasWindowClass";
constexpr float kDragStartThresholdDip = 6.0f;
constexpr int kHotKeyToggleDesktop = 1001;
constexpr int kHotKeyRibbonAltTilde = 1002;
constexpr int kHotKeyRibbonCtrlAltTab = 1003;
constexpr UINT_PTR kTimerHotCorner = 9001;
constexpr UINT_PTR kTimerShellRefresh = 9002;

// Desktop blank-area frosted menu IDs
constexpr UINT kDeskCmdNewPeekDeck = 3001;
constexpr UINT kDeskCmdViewLarge = 3002;
constexpr UINT kDeskCmdViewMedium = 3003;
constexpr UINT kDeskCmdViewSmall = 3004;
constexpr UINT kDeskCmdSortName = 3005;
constexpr UINT kDeskCmdSortType = 3006;
constexpr UINT kDeskCmdRefresh = 3007;
constexpr UINT kDeskCmdPaste = 3008;
constexpr UINT kDeskCmdOpenTerminal = 3009;
constexpr UINT kDeskCmdToggleNative = 3010;
constexpr UINT kDeskCmdDisplaySettings = 3011;
constexpr UINT kDeskCmdPersonalize = 3012;
constexpr UINT kDeskCmdNewSysFolder = 3013;
constexpr UINT kDeskCmdNewTxt = 3014;
constexpr UINT kDeskCmdNewMd = 3015;
constexpr UINT kDeskCmdNewDocx = 3016;
constexpr UINT kDeskCmdNewXlsx = 3017;
constexpr UINT kDeskCmdNewPptx = 3018;
constexpr UINT kDeskCmdNewZip = 3019;
constexpr UINT kDeskCmdShowMoreNative = 3020;
constexpr UINT kDeskCmdOpenRibbon = 3021;

// Standalone / Popup item frosted menu IDs
constexpr UINT kItemCmdOpen = 3101;
constexpr UINT kItemCmdCreateDeckAndMove = 3102;
constexpr UINT kItemCmdCut = 3103;
constexpr UINT kItemCmdCopy = 3104;
constexpr UINT kItemCmdCopyPath = 3105;
constexpr UINT kItemCmdDelete = 3106;
constexpr UINT kItemCmdProperties = 3107;
constexpr UINT kItemCmdExtractToDesktop = 3108;
constexpr UINT kItemCmdOpenExplorer = 3109;
constexpr UINT kItemCmdShowMoreNative = 3110;
constexpr UINT kItemCmdToggleDockPin = 3111;
constexpr UINT kItemCmdMoveToDeckBase = 3200;

// 2x2 FolderDeck frosted menu IDs
constexpr UINT kDeckCmdRename = 3301;
constexpr UINT kDeckCmdDissolve = 3303;
constexpr wchar_t kRenameHostClass[] = L"PeekDeckInlineRenameHostClass";

// Bottom Dock frosted menu IDs
constexpr UINT kDockCmdOpen = 3401;
constexpr UINT kDockCmdTogglePin = 3402;
constexpr UINT kDockCmdCloseWin = 3403;

// Background Tray App frosted menu IDs
constexpr UINT kBgAppCmdOpen = 3501;
constexpr UINT kBgAppCmdClose = 3502;
constexpr UINT kBgAppCmdForceQuit = 3503;
constexpr UINT kBgAppCmdOpenFolder = 3504;
constexpr UINT kBgAppCmdToggleFav = 3505;

D2D1_RECT_F ToD2DRect(core::DipRect r) noexcept {
    return D2D1::RectF(r.Left(), r.Top(), r.Right(), r.Bottom());
}

const char* AttachModeName(platform::DesktopAttachMode mode) noexcept {
    switch (mode) {
        case platform::DesktopAttachMode::Win11ProgmanChild: return "Win11 Progman";
        case platform::DesktopAttachMode::LegacyWorkerWChild: return "WorkerW";
        case platform::DesktopAttachMode::FallbackBottommost: return "Bottommost";
        case platform::DesktopAttachMode::NotAttached: return "Detached";
    }
    return "Unknown";
}

} // namespace

DesktopCanvasWindow::~DesktopCanvasWindow() {
    watcher_.Stop();
    StopAsyncIconLoading();
    if (hot_corner_timer_active_ && hwnd_ != nullptr) {
        KillTimer(hwnd_, kTimerHotCorner);
        hot_corner_timer_active_ = false;
    }
    if (shell_refresh_timer_active_ && hwnd_ != nullptr) {
        KillTimer(hwnd_, kTimerShellRefresh);
        shell_refresh_timer_active_ = false;
    }
    if (hotkey_registered_ && hwnd_ != nullptr) {
        UnregisterHotKey(hwnd_, kHotKeyToggleDesktop);
        hotkey_registered_ = false;
    }
    if (ribbon_hotkey_alt_tilde_ && hwnd_ != nullptr) {
        UnregisterHotKey(hwnd_, kHotKeyRibbonAltTilde);
        ribbon_hotkey_alt_tilde_ = false;
    }
    if (ribbon_hotkey_ctrl_alt_tab_ && hwnd_ != nullptr) {
        UnregisterHotKey(hwnd_, kHotKeyRibbonCtrlAltTab);
        ribbon_hotkey_ctrl_alt_tab_ = false;
    }
    if (drop_registered_ && hwnd_ != nullptr) {
        RevokeDragDrop(hwnd_);
        drop_registered_ = false;
    }
    drop_target_.Reset();
    FinishInlineDeckRename(false);
    bottom_dock_.SetEnabled(false);
    window_ribbon_.Close();
    context_menu_.Close();
    popup_.HideImmediate();
    tray_icon_.Remove();
    platform::SystemControls::RestoreNativeTaskbarFailSafe();
    desktop_host_.SetNativeIconsHidden(false);
    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

core::Status DesktopCanvasWindow::Initialize(
    HINSTANCE instance,
    bool start_in_peek_mode,
    bool create_tray_icon) {
    instance_ = instance;
    taskbar_created_msg_ = platform::DesktopHost::TaskbarCreatedMessage();
    peek_mode_active_ = start_in_peek_mode;

    PEEK_TRY(gfx_.Initialize());

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = &DesktopCanvasWindow::WndProcStatic;
    wc.hInstance = instance_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kDesktopClassName;
    RegisterClassExW(&wc);

    const core::PxRect work = platform::DesktopHost::GetPrimaryWorkAreaPx();
    hwnd_ = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kDesktopClassName,
        L"PeekDeck Desktop Canvas",
        WS_POPUP,
        work.x,
        work.y,
        std::max(1, work.width),
        std::max(1, work.height),
        nullptr,
        nullptr,
        instance_,
        this);

    if (hwnd_ == nullptr) {
        return std::unexpected(platform::LastWin32Error("CreateWindowExW for DesktopCanvasWindow failed"));
    }

    auto attach_res = desktop_host_.AttachToDesktop(hwnd_, start_in_peek_mode);
    if (!attach_res) {
        return std::unexpected(std::move(attach_res.error()));
    }
    if (!start_in_peek_mode) {
        ShowWindow(hwnd_, SW_HIDE);
    }

    PEEK_TRY(surface_.Bind(gfx_, hwnd_, {work.width, work.height}));
    PEEK_TRY(EnsureResources());

    PopupCallbacks popup_cb{};
    popup_cb.on_launch_item = [](const core::DeckItem& item) {
        if (auto res = platform::ShellScanner::LaunchItem(item.launch_path_utf8); !res) {
            core::LogError(res.error().Format());
        }
    };
    popup_cb.on_drag_move = [this](const core::DeckItem& item, core::PxPoint screen_pt) {
        POINT pt{screen_pt.x, screen_pt.y};
        ScreenToClient(hwnd_, &pt);
        const core::DipPoint dip = core::ToDip(core::PxPoint{pt.x, pt.y}, surface_.DpiScale());
        if (!popup_drag_ghost_.has_value()) {
            popup_drag_ghost_ = PopupOutDragGhost{item, dip, dip};
            drag_lift_spring_.SnapTo(0.3f);
            drag_lift_spring_.SetTarget(1.0f);
            drag_tilt_spring_.SnapTo(0.0f);
        } else {
            const float vx = dip.x - popup_drag_ghost_->current_dip.x;
            popup_drag_ghost_->prev_dip = popup_drag_ghost_->current_dip;
            popup_drag_ghost_->current_dip = dip;
            drag_tilt_spring_.SetTarget(std::clamp(vx * 0.45f, -7.0f, 7.0f));
        }
        dirty_ = true;
        (void)RenderDesktop();
    };
    popup_cb.on_drag_end = [this]() {
        if (popup_drag_ghost_.has_value()) {
            popup_drag_ghost_.reset();
            drag_lift_spring_.SnapTo(0.0f);
            drag_tilt_spring_.SnapTo(0.0f);
            dirty_ = true;
            (void)RenderDesktop();
        }
    };
    popup_cb.on_extract_to_desktop = [this](std::size_t deck_idx, std::size_t item_idx, core::PxPoint screen_pt) {
        POINT pt{screen_pt.x, screen_pt.y};
        ScreenToClient(hwnd_, &pt);
        const core::DipPoint drop_dip = core::ToDip(core::PxPoint{pt.x, pt.y}, surface_.DpiScale());
        const core::GridCell target_cell = layout_engine_.PointToGridCell(drop_dip);
        if (layout_engine_.ExtractItemFromDeckToDesktop(
                workspace_,
                deck_idx,
                item_idx,
                target_cell,
                CurrentMaxGridBounds())) {
            SaveLayout();
            if (popup_.IsVisible() && deck_idx < workspace_.decks.size()) {
                popup_.RefreshDeck(workspace_.decks[deck_idx], icons_);
            }
            dirty_ = true;
            (void)RenderDesktop();
        }
    };
    popup_cb.on_request_item_menu = [this](std::size_t deck_idx, std::size_t item_idx, core::PxPoint screen_pt) {
        ShowPopupItemContextMenu(deck_idx, item_idx, screen_pt);
    };

    PEEK_TRY(popup_.Create(instance_, gfx_, std::move(popup_cb)));
    PEEK_TRY(context_menu_.Create(instance_, gfx_));
    PEEK_TRY(window_ribbon_.Create(instance_, gfx_));
    platform::DwmThumbnail::SetExcludedFromPeek(hwnd_, true);
    platform::DwmThumbnail::SetExcludedFromPeek(popup_.Hwnd(), true);

    LoadShellConfig();

    BottomDockCallbacks dock_cb{};
    dock_cb.on_open_folder_stack = [this]() {
        context_menu_.Close();
        bottom_dock_.HideSystemFlyout();
        platform::SystemControls::DismissNativeShellFlyouts();
        const std::size_t fav_idx = EnsureFavoritesDeckIndex();
        if (popup_.IsVisible() && !popup_.IsClosing() && popup_.ActiveDeckIndex() == fav_idx) {
            popup_.CloseAnimated();
            bottom_dock_.SetFavoritesPopupOpen(false);
        } else {
            OpenDeckAt(fav_idx);
            bottom_dock_.SetFavoritesPopupOpen(true);
        }
    };
    dock_cb.on_show_desktop = [this]() {
        context_menu_.Close();
        popup_.HideImmediate();
        window_ribbon_.Close();
        bottom_dock_.SetSuppressed(false);
        platform::WindowTracker::ToggleShowDesktop(GetCurrentProcessId());
    };
    dock_cb.on_toggle_desktop_mode = [this]() {
        ToggleDesktopMode();
    };
    dock_cb.on_request_item_menu = [this](const DockItemContextInfo& info, core::PxPoint screen_pt) {
        ShowDockItemContextMenu(info, screen_pt);
    };
    dock_cb.on_request_bg_app_menu = [this](const platform::BackgroundTrayApp& app, core::PxPoint screen_pt) {
        ShowBackgroundAppContextMenu(app, screen_pt);
    };
    PEEK_TRY(bottom_dock_.Create(instance_, gfx_, std::move(dock_cb)));

    // Register OLE IDropTarget for external drag & drop (Explorer / Browser -> PeekDeck).
    platform::DropTargetCallbacks drop_cb{};
    drop_cb.on_drag_over = [this](core::PxPoint screen_pt) { HandleExternalDragOver(screen_pt); };
    drop_cb.on_drag_leave = [this]() { HandleExternalDragLeave(); };
    drop_cb.on_drop = [this](std::vector<std::string> files, core::PxPoint screen_pt, bool copy_mode) {
        HandleExternalDrop(std::move(files), screen_pt, copy_mode);
    };
    drop_target_.Attach(new platform::DesktopDropTarget(std::move(drop_cb)));
    if (SUCCEEDED(RegisterDragDrop(hwnd_, drop_target_.Get()))) {
        drop_registered_ = true;
    } else {
        core::LogWarn("RegisterDragDrop failed (OLE may not be initialized in this session).");
    }

    if (create_tray_icon) {
        if (auto tray_res = tray_icon_.Create(hwnd_, peek_mode_active_); !tray_res) {
            core::LogWarn(tray_res.error().Format());
        }
        // Global shortcut Ctrl+Alt+D to toggle seamlessly between PeekDeck <-> Native Windows Desktop
        if (RegisterHotKey(hwnd_, kHotKeyToggleDesktop, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'D')) {
            hotkey_registered_ = true;
        }
        // Global shortcuts for Horizontal Window Ribbon Overview: Alt+~ and Ctrl+Alt+Tab
        if (RegisterHotKey(hwnd_, kHotKeyRibbonAltTilde, MOD_ALT | MOD_NOREPEAT, VK_OEM_3)) {
            ribbon_hotkey_alt_tilde_ = true;
        }
        if (RegisterHotKey(hwnd_, kHotKeyRibbonCtrlAltTab, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_TAB)) {
            ribbon_hotkey_ctrl_alt_tab_ = true;
        }
        // Lightweight top-left hot-corner + macOS bottom-dock auto-dodge detector (80ms cadence)
        if (SetTimer(hwnd_, kTimerHotCorner, 80, nullptr) != 0) {
            hot_corner_timer_active_ = true;
        }
        if (SetTimer(hwnd_, kTimerShellRefresh, 1200, nullptr) != 0) {
            shell_refresh_timer_active_ = true;
        }
        ApplyShellConfig();
    }

    RescanDesktopAndLoadIcons();
    watcher_.Start(hwnd_, kWmDesktopFilesChanged, platform::ShellScanner::GetUserDesktopDirUtf8());
    PEEK_TRY(RenderDesktop());
    return {};
}

void DesktopCanvasWindow::SetPeekDesktopActive(bool active) noexcept {
    if (peek_mode_active_ == active) {
        return;
    }
    peek_mode_active_ = active;

    if (peek_mode_active_) {
        // Switch to PeekDeck Desktop: hide native icons, show PeekDeck canvas
        desktop_host_.SetNativeIconsHidden(true);
        if (hwnd_ != nullptr) {
            ShowWindow(hwnd_, SW_SHOWNA);
        }
        dirty_ = true;
        (void)RenderDesktop();
    } else {
        // Switch to Native Windows Desktop: dismiss menus/popup/drag, hide PeekDeck canvas completely, restore native icons
        FinishInlineDeckRename(false);
        context_menu_.Close();
        popup_.HideImmediate();
        if (internal_drag_.has_value()) {
            internal_drag_.reset();
            ReleaseCapture();
        }
        popup_drag_ghost_.reset();
        external_drag_dip_.reset();
        drag_lift_spring_.SnapTo(0.0f);
        drag_tilt_spring_.SnapTo(0.0f);
        if (hwnd_ != nullptr) {
            ShowWindow(hwnd_, SW_HIDE);
        }
        desktop_host_.SetNativeIconsHidden(false);
    }

    tray_icon_.UpdateTooltip(peek_mode_active_);
    ApplyShellConfig();
    if (peek_mode_active_) {
        dirty_ = true;
        (void)RenderDesktop();
    }
}

void DesktopCanvasWindow::LoadShellConfig() {
    const std::string p = platform::SystemControls::GetAppDataFileUtf8("shell_config.json");
    std::ifstream in(platform::Utf8ToWide(p).c_str(), std::ios::binary);
    if (!in) return;
    std::ostringstream ss;
    ss << in.rdbuf();
    shell_cfg_ = core::ShellConfigStore::DeserializeJson(ss.str());
}

void DesktopCanvasWindow::SaveShellConfig() const {
    const std::string p = platform::SystemControls::GetAppDataFileUtf8("shell_config.json");
    std::ofstream out(platform::Utf8ToWide(p).c_str(), std::ios::binary | std::ios::trunc);
    if (out) {
        out << core::ShellConfigStore::SerializeJson(shell_cfg_);
    }
}

void DesktopCanvasWindow::ApplyShellConfig() {
    const bool show_dock = peek_mode_active_ && shell_cfg_.enable_bottom_dock;
    const bool hide_tb = show_dock && shell_cfg_.auto_hide_native_taskbar;
    platform::SystemControls::SetNativeTaskbarHidden(hide_tb);
    if (hwnd_ != nullptr) {
        const core::PxRect work = platform::DesktopHost::GetPrimaryWorkAreaPx();
        SetWindowPos(hwnd_, nullptr, work.x, work.y, std::max(1, work.width), std::max(1, work.height), SWP_NOZORDER | SWP_NOACTIVATE);
        (void)surface_.Resize({std::max(1, work.width), std::max(1, work.height)});
        dirty_ = true;
    }
    bottom_dock_.SetPeekDesktopActive(peek_mode_active_);
    bottom_dock_.SetEnabled(show_dock);
    if (show_dock) {
        bottom_dock_.RefreshState();
        POINT pt{};
        if (GetCursorPos(&pt)) {
            bottom_dock_.UpdateAutoDodge(pt);
        }
    }
}

core::Status DesktopCanvasWindow::EnsureResources() {
    ID2D1DeviceContext* dc = surface_.D2DContext();
    if (dc == nullptr) {
        return {};
    }

    auto tf_folder = gfx_.CreateTextFormat(L"Microsoft YaHei UI", 13.0f, DWRITE_FONT_WEIGHT_MEDIUM);
    if (!tf_folder) return std::unexpected(std::move(tf_folder.error()));
    folder_title_format_ = std::move(*tf_folder);
    folder_title_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    folder_title_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    auto tf_single = gfx_.CreateTextFormat(L"Microsoft YaHei UI", 11.5f, DWRITE_FONT_WEIGHT_NORMAL);
    if (!tf_single) return std::unexpected(std::move(tf_single.error()));
    standalone_label_format_ = std::move(*tf_single);
    standalone_label_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    standalone_label_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    DWRITE_TRIMMING trim{};
    trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
    platform::ComPtr<IDWriteInlineObject> ellipsis;
    if (SUCCEEDED(gfx_.DWriteFactory()->CreateEllipsisTrimmingSign(standalone_label_format_.Get(), &ellipsis))) {
        standalone_label_format_->SetTrimming(&trim, ellipsis.Get());
    }

    auto tf_hud = gfx_.CreateTextFormat(L"Consolas", 12.5f, DWRITE_FONT_WEIGHT_NORMAL);
    if (!tf_hud) return std::unexpected(std::move(tf_hud.error()));
    hud_format_ = std::move(*tf_hud);

    auto tf_pill = gfx_.CreateTextFormat(L"Microsoft YaHei UI", 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    if (!tf_pill) return std::unexpected(std::move(tf_pill.error()));
    pill_format_ = std::move(*tf_pill);
    pill_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    pill_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    dc->CreateSolidColorBrush(D2D1::ColorF(0.10f, 0.13f, 0.20f, 0.36f), &card_bg_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.15f, 0.19f, 0.30f, 0.48f), &card_hover_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.30f), &card_border_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.18f), &drag_shadow_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.07f), &drag_recess_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &standalone_hover_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.28f, 0.65f, 1.0f, 0.26f), &standalone_select_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.26f, 0.72f, 1.0f, 0.18f), &drop_slot_fill_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.36f, 0.80f, 1.0f, 0.90f), &drop_slot_border_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.98f, 1.0f, 0.98f), &text_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.70f), &text_shadow_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.08f, 0.13f, 0.52f), &hud_bg_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.46f, 0.90f, 0.72f, 0.98f), &hud_accent_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.32f, 0.50f, 0.86f, 0.72f), &placeholder_brush_);

    const core::PxRect mon = platform::DesktopHost::GetPrimaryMonitorRectPx();
    if (auto wb = gfx_.CreateBlurredWallpaperBitmap(dc, {mon.width, mon.height}, 22.0f); wb) {
        blurred_wallpaper_ = std::move(*wb);
    }
    return {};
}

core::GridCell DesktopCanvasWindow::CurrentMaxGridBounds() const noexcept {
    const core::DipSize view_dip = core::ToDip(surface_.SizePx(), surface_.DpiScale());
    return layout_engine_.ComputeMaxGridBounds(view_dip);
}

std::string DesktopCanvasWindow::LayoutFilePathUtf8() const {
    return platform::ShellScanner::GetAppDataDirUtf8() + "\\layout.json";
}

void DesktopCanvasWindow::SaveLayout() const {
    const std::string json = core::LayoutSerializer::Serialize(workspace_);
    if (auto st = platform::ShellScanner::AtomicWriteTextFileUtf8(LayoutFilePathUtf8(), json); !st) {
        core::LogWarn(st.error().Format());
    }
}

void DesktopCanvasWindow::SyncHoverSprings() {
    hover_springs_.resize(workspace_.decks.size(), core::Spring1D(0.0f, {360.0f, 28.0f, 1.0f, 0.002f, 0.002f}));
}

void DesktopCanvasWindow::LoadFavoritesExtra() {
    favorites_extra_.clear();
    const std::string p = platform::SystemControls::GetAppDataFileUtf8("favorites_extra.json");
    std::ifstream in(platform::Utf8ToWide(p).c_str(), std::ios::binary);
    if (!in) return;
    std::ostringstream ss;
    ss << in.rdbuf();
    favorites_extra_ = core::DockPinStore::DeserializeJson(ss.str());
}

void DesktopCanvasWindow::SaveFavoritesExtra() const {
    const std::string p = platform::SystemControls::GetAppDataFileUtf8("favorites_extra.json");
    std::ofstream out(platform::Utf8ToWide(p).c_str(), std::ios::binary | std::ios::trunc);
    if (out) {
        out << core::DockPinStore::SerializeJson(favorites_extra_);
    }
}

bool DesktopCanvasWindow::IsPathUnderDesktopDir(std::string_view launch_path_utf8) {
    if (launch_path_utf8.empty()) return false;
    const std::string item_norm = core::DockPinStore::NormalizePathKey(launch_path_utf8);
    auto matches_dir = [&](std::string dir) {
        if (dir.empty()) return false;
        std::string d = core::DockPinStore::NormalizePathKey(dir);
        if (!d.empty() && d.back() != '\\') d.push_back('\\');
        return item_norm.starts_with(d) &&
               item_norm.find('\\', d.size()) == std::string::npos;
    };
    return matches_dir(platform::ShellScanner::GetUserDesktopDirUtf8()) ||
           matches_dir(platform::ShellScanner::GetPublicDesktopDirUtf8());
}

std::optional<std::size_t> DesktopCanvasWindow::FindFavoritesDeckIndex() const noexcept {
    for (std::size_t i = 0; i < workspace_.decks.size(); ++i) {
        if (workspace_.decks[i].title_utf8 == "常用应用") {
            return i;
        }
    }
    return std::nullopt;
}

std::size_t DesktopCanvasWindow::EnsureFavoritesDeckIndex() {
    if (const auto idx = FindFavoritesDeckIndex(); idx.has_value()) {
        return *idx;
    }
    const std::size_t created =
        layout_engine_.CreateEmptyDeckAt(workspace_, {0, 0}, "常用应用", CurrentMaxGridBounds());
    SyncHoverSprings();
    SaveLayout();
    dirty_ = true;
    return created;
}

bool DesktopCanvasWindow::IsPathInFavoritesDeck(std::string_view launch_path_utf8) const noexcept {
    if (launch_path_utf8.empty()) return false;
    const auto fav_idx = FindFavoritesDeckIndex();
    if (!fav_idx.has_value() || *fav_idx >= workspace_.decks.size()) {
        return false;
    }
    const std::string norm = core::DockPinStore::NormalizePathKey(launch_path_utf8);
    for (const auto& it : workspace_.decks[*fav_idx].items) {
        if (core::DockPinStore::NormalizePathKey(it.launch_path_utf8) == norm) {
            return true;
        }
    }
    return false;
}

void DesktopCanvasWindow::AddPathToFavoritesDeck(
    std::string_view launch_path_utf8,
    std::string_view preferred_label_utf8) {
    if (launch_path_utf8.empty() || IsPathInFavoritesDeck(launch_path_utf8)) {
        return;
    }

    const std::size_t fav_idx = EnsureFavoritesDeckIndex();
    const std::string norm = core::DockPinStore::NormalizePathKey(launch_path_utf8);

    // 1. If the item is currently sitting on the Desktop as a 1x1 standalone icon, move it into 常用应用.
    bool moved = false;
    for (std::size_t i = 0; i < workspace_.standalone_items.size(); ++i) {
        if (core::DockPinStore::NormalizePathKey(workspace_.standalone_items[i].item.launch_path_utf8) == norm) {
            moved = layout_engine_.MoveStandaloneIntoDeck(workspace_, i, fav_idx);
            break;
        }
    }

    // 2. Else if the item is inside another FolderDeck, move it into 常用应用.
    if (!moved) {
        for (std::size_t d = 0; d < workspace_.decks.size(); ++d) {
            if (d == fav_idx) continue;
            auto& items = workspace_.decks[d].items;
            for (std::size_t k = 0; k < items.size(); ++k) {
                if (core::DockPinStore::NormalizePathKey(items[k].launch_path_utf8) == norm) {
                    core::DeckItem extracted = std::move(items[k]);
                    items.erase(items.begin() + static_cast<std::ptrdiff_t>(k));
                    workspace_.decks[fav_idx].items.push_back(std::move(extracted));
                    moved = true;
                    break;
                }
            }
            if (moved) break;
        }
    }

    // 3. Else create a new DeckItem for an external app/file (e.g. from Bottom Dock or Background Apps).
    if (!moved) {
        auto item_res = platform::ShellScanner::MakeItemFromPath(launch_path_utf8, workspace_.next_item_id++);
        if (!item_res) {
            return;
        }
        std::string clean_label(preferred_label_utf8);
        if (clean_label.empty()) {
            clean_label = item_res->display_name_utf8;
        }
        if (clean_label.size() > 4) {
            const std::string tail = core::DockPinStore::NormalizePathKey(clean_label.substr(clean_label.size() - 4));
            if (tail == ".exe" || tail == ".lnk" || tail == ".url") {
                clean_label.resize(clean_label.size() - 4);
            }
        }
        if (!clean_label.empty()) {
            item_res->display_name_utf8 = clean_label;
        }
        LoadSingleItemIconAsync(*item_res);
        workspace_.decks[fav_idx].items.push_back(std::move(*item_res));

        if (!IsPathUnderDesktopDir(launch_path_utf8)) {
            std::erase_if(favorites_extra_, [&](const core::DockPinnedApp& p) {
                return core::DockPinStore::NormalizePathKey(p.launch_path_utf8) == norm;
            });
            favorites_extra_.push_back({norm, clean_label, std::string(launch_path_utf8)});
            SaveFavoritesExtra();
        }
    }

    SaveLayout();
    if (popup_.IsVisible() && popup_.ActiveDeckIndex() < workspace_.decks.size()) {
        popup_.RefreshDeck(workspace_.decks[popup_.ActiveDeckIndex()], icons_);
    }
    dirty_ = true;
    (void)RenderDesktop();
}

void DesktopCanvasWindow::RemovePathFromFavoritesDeck(std::string_view launch_path_utf8) {
    if (launch_path_utf8.empty()) return;
    const auto fav_opt = FindFavoritesDeckIndex();
    if (!fav_opt.has_value() || *fav_opt >= workspace_.decks.size()) {
        return;
    }
    const std::size_t fav_idx = *fav_opt;
    const std::string norm = core::DockPinStore::NormalizePathKey(launch_path_utf8);

    auto& items = workspace_.decks[fav_idx].items;
    bool changed = false;
    for (std::size_t k = 0; k < items.size();) {
        if (core::DockPinStore::NormalizePathKey(items[k].launch_path_utf8) == norm) {
            if (IsPathUnderDesktopDir(items[k].launch_path_utf8)) {
                const core::GridCell pref{workspace_.decks[fav_idx].grid_col, workspace_.decks[fav_idx].grid_row + 2};
                (void)layout_engine_.ExtractItemFromDeckToDesktop(
                    workspace_, fav_idx, k, pref, CurrentMaxGridBounds());
            } else {
                items.erase(items.begin() + static_cast<std::ptrdiff_t>(k));
            }
            changed = true;
        } else {
            ++k;
        }
    }

    const auto prev_extra = favorites_extra_.size();
    std::erase_if(favorites_extra_, [&](const core::DockPinnedApp& p) {
        return core::DockPinStore::NormalizePathKey(p.launch_path_utf8) == norm;
    });
    if (favorites_extra_.size() != prev_extra) {
        SaveFavoritesExtra();
    }

    if (changed) {
        SaveLayout();
        if (popup_.IsVisible() && popup_.ActiveDeckIndex() == fav_idx) {
            popup_.RefreshDeck(workspace_.decks[fav_idx], icons_);
        }
        dirty_ = true;
        (void)RenderDesktop();
    }
}

void DesktopCanvasWindow::RescanDesktopAndLoadIcons() {
    StopAsyncIconLoading();
    LoadFavoritesExtra();
    auto items_res = platform::ShellScanner::ScanAllDesktopItems();
    if (!items_res) {
        core::LogError(items_res.error().Format());
        return;
    }

    std::vector<core::DeckItem> live_items = std::move(*items_res);
    std::unordered_set<std::string> seen_paths;
    std::uint64_t max_id = 1;
    for (const auto& it : live_items) {
        seen_paths.insert(core::DockPinStore::NormalizePathKey(it.launch_path_utf8));
        max_id = std::max(max_id, it.id.Raw() + 1);
    }
    for (const auto& extra : favorites_extra_) {
        const std::string key = core::DockPinStore::NormalizePathKey(extra.launch_path_utf8);
        if (key.empty() || seen_paths.contains(key)) continue;
        if (auto extra_item = platform::ShellScanner::MakeItemFromPath(extra.launch_path_utf8, max_id++); extra_item) {
            if (!extra.label_utf8.empty()) {
                extra_item->display_name_utf8 = extra.label_utf8;
            }
            seen_paths.insert(key);
            live_items.push_back(std::move(*extra_item));
        }
    }

    const core::GridCell bounds = CurrentMaxGridBounds();
    if (auto saved_txt = platform::ShellScanner::ReadTextFileUtf8(LayoutFilePathUtf8()); saved_txt) {
        if (auto snap = core::LayoutSerializer::Deserialize(*saved_txt); snap) {
            workspace_ = core::LayoutSerializer::Reconcile(*snap, live_items, layout_engine_, bounds);
        } else {
            workspace_ = platform::ShellScanner::BuildDefaultWorkspace(live_items, layout_engine_, bounds);
        }
    } else {
        workspace_ = platform::ShellScanner::BuildDefaultWorkspace(live_items, layout_engine_, bounds);
    }

    SyncHoverSprings();
    dirty_ = true;
    StartAsyncIconLoading();
}

void DesktopCanvasWindow::LoadIconsSynchronouslyForBench() {
    StopAsyncIconLoading();
    ID2D1DeviceContext* dc = surface_.D2DContext();
    if (dc == nullptr) return;
    const int icon_px = std::max(48, static_cast<int>(std::lround(64.0f * surface_.DpiScale())));

    auto load_one = [&](const core::DeckItem& item) {
        if (icons_.contains(item.icon_key.Raw())) return;
        if (auto bmp_res = platform::ShellScanner::ExtractShellIconBitmap(item.launch_path_utf8, icon_px); bmp_res) {
            if (auto d2d_res = gfx_.CreateBitmapFromHBitmap(dc, bmp_res->get()); d2d_res) {
                icons_.emplace(item.icon_key.Raw(), std::move(*d2d_res));
            }
        }
    };

    for (const auto& deck : workspace_.decks) {
        for (const auto& item : deck.items) load_one(item);
    }
    for (const auto& entry : workspace_.standalone_items) {
        load_one(entry.item);
    }
    dirty_ = true;
}

void DesktopCanvasWindow::StartAsyncIconLoading() {
    struct IconJob {
        std::uint64_t key;
        std::string path;
    };
    std::vector<IconJob> jobs;

    auto enqueue = [&](const core::DeckItem& item) {
        if (!icons_.contains(item.icon_key.Raw())) {
            jobs.push_back({item.icon_key.Raw(), item.launch_path_utf8});
        }
    };
    for (const auto& deck : workspace_.decks) {
        for (const auto& item : deck.items) enqueue(item);
    }
    for (const auto& entry : workspace_.standalone_items) {
        enqueue(entry.item);
    }
    if (jobs.empty()) return;

    const int icon_px = std::max(48, static_cast<int>(std::lround(64.0f * surface_.DpiScale())));
    HWND target_hwnd = hwnd_;
    cancel_icon_loader_.store(false, std::memory_order_release);

    icon_worker_ = std::jthread([this, jobs = std::move(jobs), icon_px, target_hwnd]() {
        platform::ScopedCoInit co(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        std::vector<PendingIconBitmap> batch;
        batch.reserve(8);

        for (const auto& job : jobs) {
            if (cancel_icon_loader_.load(std::memory_order_acquire)) return;
            if (auto bmp = platform::ShellScanner::ExtractShellIconBitmap(job.path, icon_px); bmp) {
                batch.push_back({job.key, std::move(*bmp)});
            }
            if (batch.size() >= 6) {
                {
                    std::scoped_lock lock(pending_mutex_);
                    for (auto& b : batch) pending_icons_.push_back(std::move(b));
                    batch.clear();
                }
                if (target_hwnd != nullptr && IsWindow(target_hwnd)) {
                    PostMessageW(target_hwnd, kWmIconsBatchReady, 0, 0);
                }
            }
        }
        if (!batch.empty()) {
            {
                std::scoped_lock lock(pending_mutex_);
                for (auto& b : batch) pending_icons_.push_back(std::move(b));
            }
            if (target_hwnd != nullptr && IsWindow(target_hwnd)) {
                PostMessageW(target_hwnd, kWmIconsBatchReady, 0, 0);
            }
        }
    });
}

void DesktopCanvasWindow::LoadSingleItemIconAsync(const core::DeckItem& item) {
    if (icons_.contains(item.icon_key.Raw())) return;
    ID2D1DeviceContext* dc = surface_.D2DContext();
    if (dc == nullptr) return;
    const int icon_px = std::max(48, static_cast<int>(std::lround(64.0f * surface_.DpiScale())));
    if (auto bmp = platform::ShellScanner::ExtractShellIconBitmap(item.launch_path_utf8, icon_px); bmp) {
        if (auto d2d = gfx_.CreateBitmapFromHBitmap(dc, bmp->get()); d2d) {
            icons_.insert_or_assign(item.icon_key.Raw(), std::move(*d2d));
        }
    }
}

void DesktopCanvasWindow::StopAsyncIconLoading() {
    cancel_icon_loader_.store(true, std::memory_order_release);
    if (icon_worker_.joinable()) {
        icon_worker_.join();
    }
    std::scoped_lock lock(pending_mutex_);
    pending_icons_.clear();
}

void DesktopCanvasWindow::DrainPendingIcons() {
    std::vector<PendingIconBitmap> ready;
    {
        std::scoped_lock lock(pending_mutex_);
        ready.swap(pending_icons_);
    }

    ID2D1DeviceContext* dc = surface_.D2DContext();
    if (dc == nullptr || ready.empty()) return;

    for (auto& entry : ready) {
        if (auto bmp = gfx_.CreateBitmapFromHBitmap(dc, entry.hbitmap.get()); bmp) {
            icons_.insert_or_assign(entry.icon_key, std::move(*bmp));
        }
    }
    dirty_ = true;
    (void)RenderDesktop();
    if (popup_.IsVisible()) {
        (void)popup_.Render();
    }
}

bool DesktopCanvasWindow::IsAnimating() const noexcept {
    if (popup_.IsAnimating() || context_menu_.IsAnimating() || window_ribbon_.IsAnimating() ||
        bottom_dock_.IsAnimating()) {
        return true;
    }
    if (!drag_lift_spring_.IsSettled() || !drag_tilt_spring_.IsSettled()) return true;
    for (const auto& sp : hover_springs_) {
        if (!sp.IsSettled()) return true;
    }
    return false;
}

bool DesktopCanvasWindow::TickFrame(float dt_seconds) {
    bool any_active = false;
    bool desktop_needs_draw = dirty_;

    // Gently decay tilt target back toward 0° when cursor pauses during a drag!
    if ((internal_drag_.has_value() && internal_drag_->active) || popup_drag_ghost_.has_value()) {
        drag_tilt_spring_.SetTarget(drag_tilt_spring_.Target() * 0.80f);
    }
    if (drag_lift_spring_.Step(dt_seconds)) {
        any_active = true;
        desktop_needs_draw = true;
    }
    if (drag_tilt_spring_.Step(dt_seconds)) {
        any_active = true;
        desktop_needs_draw = true;
    }

    for (auto& sp : hover_springs_) {
        if (sp.Step(dt_seconds)) {
            any_active = true;
            desktop_needs_draw = true;
        }
    }
    if (desktop_needs_draw) {
        (void)RenderDesktop();
    }
    if (popup_.TickAnimation(dt_seconds)) {
        any_active = true;
    }
    if (context_menu_.TickAnimation(dt_seconds)) {
        any_active = true;
    }
    if (window_ribbon_.TickAnimation(dt_seconds)) {
        any_active = true;
    }
    const bool ribbon_open = window_ribbon_.IsVisible();
    const auto fav_idx = FindFavoritesDeckIndex();
    const bool fav_popup_open =
        popup_.IsVisible() && !popup_.IsClosing() &&
        fav_idx.has_value() && popup_.ActiveDeckIndex() == *fav_idx;
    bottom_dock_.SetFavoritesPopupOpen(fav_popup_open);
    bottom_dock_.SetSuppressed(ribbon_open);
    if (bottom_dock_.TickAnimation(dt_seconds)) {
        any_active = true;
    }
    return any_active;
}

void DesktopCanvasWindow::OpenDeckAt(std::size_t index) {
    if (index >= workspace_.decks.size()) return;
    const core::DipRect anchor = layout_engine_.ComputeDeckCardRect(workspace_.decks[index]);
    const core::PxRect work_px = platform::DesktopHost::GetPrimaryWorkAreaPx();
    const core::DipRect work_dip = core::ToDip(work_px, surface_.DpiScale());

    const core::DipRect screen_anchor{
        anchor.x + work_dip.x,
        anchor.y + work_dip.y,
        anchor.width,
        anchor.height,
    };
    popup_.OpenForDeck(index, workspace_.decks[index], screen_anchor, work_dip, icons_);
}

void DesktopCanvasWindow::OpenDeckForBench(std::size_t deck_index) {
    OpenDeckAt(deck_index);
}

void DesktopCanvasWindow::HandleExternalDragOver(core::PxPoint screen_pt) {
    POINT pt{screen_pt.x, screen_pt.y};
    ScreenToClient(hwnd_, &pt);
    external_drag_dip_ = core::ToDip(core::PxPoint{pt.x, pt.y}, surface_.DpiScale());
    dirty_ = true;
    (void)RenderDesktop();
}

void DesktopCanvasWindow::HandleExternalDragLeave() {
    external_drag_dip_.reset();
    dirty_ = true;
    (void)RenderDesktop();
}

void DesktopCanvasWindow::HandleExternalDrop(
    std::vector<std::string> files_utf8,
    core::PxPoint screen_pt,
    bool copy_mode) {
    external_drag_dip_.reset();
    POINT pt{screen_pt.x, screen_pt.y};
    ScreenToClient(hwnd_, &pt);
    const core::DipPoint drop_dip = core::ToDip(core::PxPoint{pt.x, pt.y}, surface_.DpiScale());
    const core::GridCell target_cell = layout_engine_.PointToGridCell(drop_dip);
    const auto target_deck = layout_engine_.HitTestDeck(workspace_.decks, drop_dip);

    auto imported = platform::ShellScanner::ImportFilesToDesktop(files_utf8, copy_mode);
    if (!imported) {
        core::LogError(imported.error().Format());
        dirty_ = true;
        (void)RenderDesktop();
        return;
    }

    const core::GridCell bounds = CurrentMaxGridBounds();
    for (const auto& path : *imported) {
        if (auto item_res = platform::ShellScanner::MakeItemFromPath(path, workspace_.next_item_id++); item_res) {
            LoadSingleItemIconAsync(*item_res);
            if (target_deck.has_value() && *target_deck < workspace_.decks.size()) {
                workspace_.decks[*target_deck].items.push_back(std::move(*item_res));
            } else {
                layout_engine_.PlaceNewItemAt(workspace_, std::move(*item_res), target_cell, bounds);
            }
        }
    }

    SaveLayout();
    SyncHoverSprings();
    dirty_ = true;
    (void)RenderDesktop();
}

core::Status DesktopCanvasWindow::RenderDesktop() {
    const auto t0 = std::chrono::steady_clock::now();
    ID2D1DeviceContext* dc = surface_.BeginDraw();
    if (dc == nullptr) return {};

    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    auto draw_frosted_rounded_rect = [&](D2D1_ROUNDED_RECT rr, ID2D1Brush* tint_brush, ID2D1Brush* border_b, float border_w) {
        if (blurred_wallpaper_) {
            platform::ComPtr<ID2D1RoundedRectangleGeometry> geom;
            if (SUCCEEDED(gfx_.D2DFactory()->CreateRoundedRectangleGeometry(rr, &geom))) {
                dc->PushLayer(D2D1::LayerParameters1(rr.rect, geom.Get()), nullptr);
                const float s = surface_.DpiScale();
                const core::PxRect mon = platform::DesktopHost::GetPrimaryMonitorRectPx();
                const D2D1_SIZE_F wall_sz = blurred_wallpaper_->GetSize();
                const float rx = wall_sz.width / std::max(1.0f, static_cast<float>(mon.width));
                const float ry = wall_sz.height / std::max(1.0f, static_cast<float>(mon.height));
                const D2D1_RECT_F src_px = D2D1::RectF(
                    rr.rect.left * s * rx,
                    rr.rect.top * s * ry,
                    rr.rect.right * s * rx,
                    rr.rect.bottom * s * ry);
                dc->DrawBitmap(
                    blurred_wallpaper_.Get(),
                    rr.rect,
                    1.0f,
                    D2D1_INTERPOLATION_MODE_LINEAR,
                    src_px);
                dc->PopLayer();
            }
        }
        dc->FillRoundedRectangle(rr, tint_brush);
        dc->DrawRoundedRectangle(rr, border_b, border_w);
    };

    // Determine active drop target feedback (for internal drag, popup drag-out, OR external OLE drag!)
    const bool internal_dragging = internal_drag_.has_value() && internal_drag_->active;
    std::optional<core::DipPoint> drag_pt_opt;
    if (internal_dragging) {
        drag_pt_opt = internal_drag_->current_dip;
    } else if (popup_drag_ghost_.has_value()) {
        drag_pt_opt = popup_drag_ghost_->current_dip;
    } else if (external_drag_dip_.has_value()) {
        drag_pt_opt = external_drag_dip_;
    }

    std::optional<std::size_t> merge_target_deck;
    std::optional<std::size_t> merge_target_standalone;
    std::optional<core::DipRect> snap_slot_rect;
    std::wstring drag_badge_text;

    if (drag_pt_opt.has_value()) {
        const core::DipPoint dp = *drag_pt_opt;
        const bool dragging_1x1 =
            (internal_dragging && internal_drag_->source.kind == core::DesktopHitKind::Standalone) ||
            popup_drag_ghost_.has_value() ||
            external_drag_dip_.has_value();

        if (dragging_1x1) {
            if (!popup_drag_ghost_.has_value()) {
                if (const auto d_hit = layout_engine_.HitTestDeck(workspace_.decks, dp); d_hit.has_value()) {
                    merge_target_deck = d_hit;
                    drag_badge_text = L"拖入文件夹";
                } else if (internal_dragging) {
                    for (std::size_t i = 0; i < workspace_.standalone_items.size(); ++i) {
                        if (i == internal_drag_->source.index) continue;
                        if (layout_engine_.ComputeStandaloneRect(workspace_.standalone_items[i]).Contains(dp)) {
                            merge_target_standalone = i;
                            drag_badge_text = L"合并新建大文件夹";
                            break;
                        }
                    }
                }
            }
            if (!merge_target_deck.has_value() && !merge_target_standalone.has_value()) {
                const core::GridCell pref = layout_engine_.PointToGridCell(dp);
                const core::DesktopHit ign = internal_dragging ? internal_drag_->source : core::DesktopHit{};
                const core::GridCell free_c = layout_engine_.FindNearestFreeCell(
                    workspace_, pref, 1, 1, CurrentMaxGridBounds(), ign);
                snap_slot_rect = layout_engine_.ComputeStandaloneCellRect(free_c);
            }
        } else if (internal_dragging && internal_drag_->source.kind == core::DesktopHitKind::Deck) {
            const core::DipPoint top_left{
                dp.x - internal_drag_->grab_offset_dip.x,
                dp.y - internal_drag_->grab_offset_dip.y,
            };
            const core::GridCell pref = layout_engine_.PointToGridCell(top_left);
            const core::GridCell free_c = layout_engine_.FindNearestFreeCell(
                workspace_, pref, 2, 2, CurrentMaxGridBounds(), internal_drag_->source);
            core::DipRect r = layout_engine_.ComputeCellSpanRect(free_c.col, free_c.row, 2, 2);
            r.height -= layout_engine_.Config().label_height_dip;
            snap_slot_rect = r;
        }
    }

    // Draw snap slot preview underneath everything
    if (snap_slot_rect.has_value()) {
        const D2D1_ROUNDED_RECT slot_rr = D2D1::RoundedRect(ToD2DRect(*snap_slot_rect), 18.0f, 18.0f);
        dc->FillRoundedRectangle(slot_rr, drop_slot_fill_brush_.Get());
        dc->DrawRoundedRectangle(slot_rr, drop_slot_border_brush_.Get(), 1.6f);
    }

    auto draw_elevated_shadow = [&](core::DipRect rc, float radius, float lift) {
        if (lift <= 0.01f) return;
        for (int layer = 4; layer >= 1; --layer) {
            const float spread = static_cast<float>(layer) * (2.6f + lift * 1.6f);
            const float y_off = static_cast<float>(layer) * (2.0f + lift * 2.2f) + lift * 6.0f;
            drag_shadow_brush_->SetOpacity((0.15f - static_cast<float>(layer) * 0.025f) * lift);
            const D2D1_ROUNDED_RECT sh_rr = D2D1::RoundedRect(
                D2D1::RectF(rc.Left() - spread, rc.Top() - spread + y_off, rc.Right() + spread, rc.Bottom() + spread + y_off),
                radius + spread * 0.45f,
                radius + spread * 0.45f);
            dc->FillRoundedRectangle(sh_rr, drag_shadow_brush_.Get());
        }
    };

    auto draw_deck_card_full = [&](
        const core::FolderDeck& deck,
        core::DipRect card,
        core::DipRect label,
        ID2D1Brush* tint_b,
        ID2D1Brush* border_b,
        float border_w,
        float lift) {
        draw_elevated_shadow(card, 24.0f, lift);

        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToD2DRect(card), 24.0f, 24.0f);
        draw_frosted_rounded_rect(rr, tint_b, border_b, border_w);

        constexpr float kPad = 14.0f;
        constexpr float kGap = 8.0f;
        const float inner_w = card.width - kPad * 2.0f;
        const float inner_h = card.height - kPad * 2.0f;
        const float cell_w = (inner_w - kGap * 2.0f) / 3.0f;
        const float cell_h = (inner_h - kGap * 2.0f) / 3.0f;
        const float icon_sz = std::min(cell_w, cell_h);

        const std::size_t preview_count = std::min<std::size_t>(deck.items.size(), 9U);
        for (std::size_t k = 0; k < preview_count; ++k) {
            const int r = static_cast<int>(k / 3U);
            const int c = static_cast<int>(k % 3U);
            const float ix = card.x + kPad + static_cast<float>(c) * (cell_w + kGap) + (cell_w - icon_sz) * 0.5f;
            const float iy = card.y + kPad + static_cast<float>(r) * (cell_h + kGap) + (cell_h - icon_sz) * 0.5f;
            const D2D1_RECT_F irc = D2D1::RectF(ix, iy, ix + icon_sz, iy + icon_sz);

            if (auto it = icons_.find(deck.items[k].icon_key.Raw()); it != icons_.end()) {
                dc->DrawBitmap(it->second.Get(), irc, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            } else {
                const D2D1_ROUNDED_RECT ph = D2D1::RoundedRect(irc, 8.0f, 8.0f);
                dc->FillRoundedRectangle(ph, placeholder_brush_.Get());
            }
        }

        const std::wstring wtitle = platform::Utf8ToWide(deck.title_utf8);
        if (label.width > 1.0f && label.height > 1.0f) {
            const D2D1_RECT_F shadow_rc = D2D1::RectF(label.Left() + 1.0f, label.Top() + 1.0f, label.Right() + 1.0f, label.Bottom() + 1.0f);
            dc->DrawTextW(wtitle.c_str(), static_cast<UINT32>(wtitle.size()), folder_title_format_.Get(), shadow_rc, text_shadow_brush_.Get());
            dc->DrawTextW(wtitle.c_str(), static_cast<UINT32>(wtitle.size()), folder_title_format_.Get(), ToD2DRect(label), text_brush_.Get());
        }
    };

    // 1. Render 2x2 Frosted Large Folder Decks
    for (std::size_t i = 0; i < workspace_.decks.size(); ++i) {
        const auto& deck = workspace_.decks[i];
        const bool is_drag_src = internal_dragging &&
                                 internal_drag_->source.kind == core::DesktopHitKind::Deck &&
                                 internal_drag_->source.index == i;
        const bool is_merge_target = merge_target_deck.has_value() && *merge_target_deck == i;

        const float hover = i < hover_springs_.size() ? std::clamp(hover_springs_[i].Value(), 0.0f, 1.0f) : 0.0f;
        core::DipRect card = layout_engine_.ComputeDeckCardRect(deck);

        const float inflate = (is_merge_target ? 5.0f : hover * 3.0f);
        card.x -= inflate;
        card.y -= inflate;
        card.width += inflate * 2.0f;
        card.height += inflate * 2.0f;

        if (is_drag_src) {
            // Recessed dashed/translucent placeholder where the card was picked up from
            const D2D1_ROUNDED_RECT recess_rr = D2D1::RoundedRect(ToD2DRect(card), 24.0f, 24.0f);
            dc->FillRoundedRectangle(recess_rr, drag_recess_brush_.Get());
            dc->DrawRoundedRectangle(recess_rr, card_border_brush_.Get(), 1.0f);
            continue;
        }

        const bool is_renaming = renaming_deck_idx_.has_value() && *renaming_deck_idx_ == i;
        draw_deck_card_full(
            deck,
            card,
            is_renaming ? core::DipRect{} : layout_engine_.ComputeDeckLabelRect(deck),
            (hover > 0.35f || is_merge_target) ? card_hover_brush_.Get() : card_bg_brush_.Get(),
            is_merge_target ? drop_slot_border_brush_.Get() : card_border_brush_.Get(),
            is_merge_target ? 2.4f : (1.15f + hover * 0.5f),
            0.0f);
    }

    // 2. Render 1x1 Standalone Desktop Icons
    auto draw_standalone_tile = [&](const core::DeckItem& item, core::DipRect rc, bool hovered, bool selected, bool merge_ring, float alpha) {
        if (merge_ring) {
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToD2DRect(rc), 16.0f, 16.0f);
            dc->FillRoundedRectangle(rr, drop_slot_fill_brush_.Get());
            dc->DrawRoundedRectangle(rr, drop_slot_border_brush_.Get(), 2.0f);
        } else if (selected) {
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToD2DRect(rc), 14.0f, 14.0f);
            dc->FillRoundedRectangle(rr, standalone_select_brush_.Get());
            dc->DrawRoundedRectangle(rr, drop_slot_border_brush_.Get(), 1.1f);
        } else if (hovered) {
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToD2DRect(rc), 14.0f, 14.0f);
            dc->FillRoundedRectangle(rr, standalone_hover_brush_.Get());
        }

        constexpr float kIconSz = 46.0f;
        const float ix = rc.x + (rc.width - kIconSz) * 0.5f;
        const float iy = rc.y + 8.0f;
        const D2D1_RECT_F irc = D2D1::RectF(ix, iy, ix + kIconSz, iy + kIconSz);

        if (auto it = icons_.find(item.icon_key.Raw()); it != icons_.end()) {
            dc->DrawBitmap(it->second.Get(), irc, alpha, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        } else {
            placeholder_brush_->SetOpacity(alpha);
            dc->FillRoundedRectangle(D2D1::RoundedRect(irc, 10.0f, 10.0f), placeholder_brush_.Get());
            placeholder_brush_->SetOpacity(1.0f);
        }

        const std::wstring wname = platform::Utf8ToWide(item.display_name_utf8);
        const D2D1_RECT_F lbl = D2D1::RectF(rc.x + 2.0f, iy + kIconSz + 5.0f, rc.Right() - 2.0f, rc.Bottom() - 2.0f);
        const D2D1_RECT_F lbl_sh = D2D1::RectF(lbl.left + 1.0f, lbl.top + 1.0f, lbl.right + 1.0f, lbl.bottom + 1.0f);
        text_shadow_brush_->SetOpacity(alpha * 0.7f);
        text_brush_->SetOpacity(alpha);
        dc->DrawTextW(wname.c_str(), static_cast<UINT32>(wname.size()), standalone_label_format_.Get(), lbl_sh, text_shadow_brush_.Get());
        dc->DrawTextW(wname.c_str(), static_cast<UINT32>(wname.size()), standalone_label_format_.Get(), lbl, text_brush_.Get());
        text_shadow_brush_->SetOpacity(0.70f);
        text_brush_->SetOpacity(1.0f);
    };

    for (std::size_t i = 0; i < workspace_.standalone_items.size(); ++i) {
        const auto& entry = workspace_.standalone_items[i];
        const bool is_drag_src = internal_dragging &&
                                 internal_drag_->source.kind == core::DesktopHitKind::Standalone &&
                                 internal_drag_->source.index == i;
        if (is_drag_src) continue;

        const bool hov = !internal_dragging &&
                         hovered_hit_.kind == core::DesktopHitKind::Standalone &&
                         hovered_hit_.index == i;
        const bool sel = selected_hit_.kind == core::DesktopHitKind::Standalone &&
                         selected_hit_.index == i;
        const bool mrg = merge_target_standalone.has_value() && *merge_target_standalone == i;
        draw_standalone_tile(entry.item, layout_engine_.ComputeStandaloneRect(entry), hov, sel, mrg, 1.0f);
    }

    // 3. Draw tactile lifted & tilted floating card/icon right under the cursor!
    const float lift = std::clamp(drag_lift_spring_.Value(), 0.0f, 1.15f);
    const float tilt_deg = std::clamp(drag_tilt_spring_.Value(), -8.0f, 8.0f);

    if (internal_dragging) {
        if (internal_drag_->source.kind == core::DesktopHitKind::Standalone &&
            internal_drag_->source.index < workspace_.standalone_items.size()) {
            const auto& entry = workspace_.standalone_items[internal_drag_->source.index];
            const core::DipRect base = layout_engine_.ComputeStandaloneRect(entry);
            const core::DipRect ghost{
                internal_drag_->current_dip.x - internal_drag_->grab_offset_dip.x,
                internal_drag_->current_dip.y - internal_drag_->grab_offset_dip.y,
                base.width,
                base.height,
            };
            const D2D1_POINT_2F center = D2D1::Point2F(ghost.Center().x, ghost.Center().y);
            const float sc = 1.0f + lift * 0.11f;
            dc->SetTransform(
                D2D1::Matrix3x2F::Scale(sc, sc, center) *
                D2D1::Matrix3x2F::Rotation(tilt_deg, center));
            draw_elevated_shadow(ghost, 16.0f, lift);
            draw_frosted_rounded_rect(D2D1::RoundedRect(ToD2DRect(ghost), 16.0f, 16.0f), card_hover_brush_.Get(), drop_slot_border_brush_.Get(), 1.6f);
            draw_standalone_tile(entry.item, ghost, false, false, false, 0.98f);
            dc->SetTransform(D2D1::Matrix3x2F::Identity());
        } else if (internal_drag_->source.kind == core::DesktopHitKind::Deck &&
                   internal_drag_->source.index < workspace_.decks.size()) {
            const auto& deck = workspace_.decks[internal_drag_->source.index];
            const core::DipRect base = layout_engine_.ComputeDeckCardRect(deck);
            const core::DipRect ghost{
                internal_drag_->current_dip.x - internal_drag_->grab_offset_dip.x,
                internal_drag_->current_dip.y - internal_drag_->grab_offset_dip.y,
                base.width,
                base.height,
            };
            const core::DipRect ghost_label{ghost.x, ghost.Bottom() + 4.0f, ghost.width, layout_engine_.Config().label_height_dip};
            const D2D1_POINT_2F center = D2D1::Point2F(ghost.Center().x, ghost.Center().y);
            const float sc = 1.0f + lift * 0.06f;
            dc->SetTransform(
                D2D1::Matrix3x2F::Scale(sc, sc, center) *
                D2D1::Matrix3x2F::Rotation(tilt_deg * 0.7f, center));
            draw_deck_card_full(
                deck,
                ghost,
                ghost_label,
                card_hover_brush_.Get(),
                drop_slot_border_brush_.Get(),
                2.0f,
                lift);
            dc->SetTransform(D2D1::Matrix3x2F::Identity());
        }
    } else if (popup_drag_ghost_.has_value()) {
        constexpr float kGhostW = 92.0f;
        constexpr float kGhostH = 96.0f;
        const core::DipRect ghost{
            popup_drag_ghost_->current_dip.x - kGhostW * 0.5f,
            popup_drag_ghost_->current_dip.y - kGhostH * 0.5f,
            kGhostW,
            kGhostH,
        };
        const D2D1_POINT_2F center = D2D1::Point2F(ghost.Center().x, ghost.Center().y);
        const float sc = 1.0f + lift * 0.11f;
        dc->SetTransform(
            D2D1::Matrix3x2F::Scale(sc, sc, center) *
            D2D1::Matrix3x2F::Rotation(tilt_deg, center));
        draw_elevated_shadow(ghost, 16.0f, lift);
        draw_frosted_rounded_rect(D2D1::RoundedRect(ToD2DRect(ghost), 16.0f, 16.0f), card_hover_brush_.Get(), drop_slot_border_brush_.Get(), 1.6f);
        draw_standalone_tile(popup_drag_ghost_->item, ghost, false, false, false, 0.98f);
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
    }

    if (!drag_badge_text.empty() && drag_pt_opt.has_value()) {
        const float px = drag_pt_opt->x;
        const float py = drag_pt_opt->y + 28.0f;
        const D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(
            D2D1::RectF(px - 68.0f, py, px + 68.0f, py + 24.0f),
            12.0f,
            12.0f);
        dc->FillRoundedRectangle(pill, drop_slot_border_brush_.Get());
        dc->DrawTextW(drag_badge_text.c_str(), static_cast<UINT32>(drag_badge_text.size()), pill_format_.Get(), pill.rect, text_brush_.Get());
    }

    // 4. Optional Debug HUD (hidden by default; F12 or tray to toggle)
    if (show_hud_) {
        const core::DipSize view_dip = core::ToDip(surface_.SizePx(), surface_.DpiScale());
        const platform::ProcessMemoryStats mem = platform::QueryProcessMemory();
        const PerfTelemetry tel = Telemetry();

        constexpr float kHudW = 350.0f;
        constexpr float kHudH = 96.0f;
        const core::DipRect hud_rc{std::max(16.0f, view_dip.width - kHudW - 24.0f), 20.0f, kHudW, kHudH};
        const D2D1_ROUNDED_RECT hud_rr = D2D1::RoundedRect(ToD2DRect(hud_rc), 14.0f, 14.0f);
        draw_frosted_rounded_rect(hud_rr, hud_bg_brush_.Get(), card_border_brush_.Get(), 1.0f);

        const std::string hud_utf8 = std::format(
            "PeekDeck C++23 | Mode: {}\n"
            "RAM: {:.1f} MB (Priv {:.1f} MB) | Draw: {:.2f} ms\n"
            "Decks: {} | Standalone: {} | Icons: {}",
            AttachModeName(tel.attach_mode),
            mem.working_set_mb,
            mem.private_usage_mb,
            last_render_ms_,
            workspace_.decks.size(),
            workspace_.standalone_items.size(),
            tel.loaded_icons);

        const std::wstring hud_w = platform::Utf8ToWide(hud_utf8);
        const D2D1_RECT_F hud_txt = D2D1::RectF(hud_rc.Left() + 14.0f, hud_rc.Top() + 10.0f, hud_rc.Right() - 10.0f, hud_rc.Bottom() - 8.0f);
        dc->DrawTextW(hud_w.c_str(), static_cast<UINT32>(hud_w.size()), hud_format_.Get(), hud_txt, hud_accent_brush_.Get());
    }

    auto st = surface_.EndDrawAndPresent(false);
    (void)surface_.CommitComposition();
    dirty_ = false;
    ++render_count_;

    const auto t1 = std::chrono::steady_clock::now();
    last_render_ms_ = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return st;
}

PerfTelemetry DesktopCanvasWindow::Telemetry() const noexcept {
    std::size_t total = workspace_.standalone_items.size();
    for (const auto& d : workspace_.decks) {
        total += d.items.size();
    }
    return {
        last_render_ms_,
        popup_.LastRenderMs(),
        render_count_,
        workspace_.decks.size(),
        total,
        icons_.size(),
        desktop_host_.AttachMode(),
        desktop_host_.AreNativeIconsHidden(),
    };
}

void DesktopCanvasWindow::ApplyIconScalePreset(int preset) noexcept {
    icon_size_preset_ = std::clamp(preset, 0, 2);
    core::DesktopGridConfig cfg{};
    if (icon_size_preset_ == 0) { // Small
        cfg.cell_width_dip = 78.0f;
        cfg.cell_height_dip = 82.0f;
        cfg.cell_gap_dip = 12.0f;
    } else if (icon_size_preset_ == 2) { // Large
        cfg.cell_width_dip = 110.0f;
        cfg.cell_height_dip = 114.0f;
        cfg.cell_gap_dip = 20.0f;
    }
    layout_engine_ = core::DesktopLayoutEngine(cfg);
    dirty_ = true;
    (void)RenderDesktop();
}

void DesktopCanvasWindow::SortStandaloneItems(int mode) {
    auto& items = workspace_.standalone_items;
    std::sort(items.begin(), items.end(), [mode](const core::StandaloneDesktopItem& a, const core::StandaloneDesktopItem& b) {
        if (mode == 1) {
            if (a.item.payload.index() != b.item.payload.index()) {
                return a.item.payload.index() < b.item.payload.index();
            }
        }
        return a.item.display_name_utf8 < b.item.display_name_utf8;
    });

    // Re-pack standalone items cleanly into free cells below/beside decks
    std::vector<core::DeckItem> extracted;
    extracted.reserve(items.size());
    for (auto& s : items) extracted.push_back(std::move(s.item));
    items.clear();

    const core::GridCell bounds = CurrentMaxGridBounds();
    for (auto& it : extracted) {
        layout_engine_.PlaceNewItemAt(workspace_, std::move(it), {0, 0}, bounds);
    }
    SaveLayout();
    dirty_ = true;
    (void)RenderDesktop();
}

void DesktopCanvasWindow::ShowBlankDesktopMenu(core::DipPoint click_dip) noexcept {
    POINT sp{};
    GetCursorPos(&sp);

    ContextMenuModel model{};
    const bool has_clip = platform::ShellScanner::HasClipboardFiles();
    model.quick_actions = {
        {kDeskCmdPaste, L"\uE77F", "粘贴", has_clip, false},
        {kDeskCmdNewSysFolder, L"\uE8F4", "新目录", true, false},
        {kDeskCmdRefresh, L"\uE72C", "刷新", true, false},
        {kDeskCmdOpenTerminal, L"\uE756", "终端", true, false},
        {kDeskCmdToggleNative, L"\uE7F4", "原生", true, false},
    };

    ContextMenuItem new_item{0, L"\uE710", "新建文件", "", false, false, true, false, {}};
    new_item.submenu = {
        {kDeskCmdNewSysFolder, L"\uE8B7", "系统文件夹", "", false, false, true, false, {}},
        ContextMenuItem::Separator(),
        {kDeskCmdNewTxt, L"\uE8A5", "文本文档 (.txt)", "", false, false, true, false, {}},
        {kDeskCmdNewMd, L"\uE70B", "Markdown 笔记 (.md)", "", false, false, true, false, {}},
        {kDeskCmdNewDocx, L"\uE8A5", "Word 文档 (.docx)", "", false, false, true, false, {}},
        {kDeskCmdNewXlsx, L"\uE9F9", "Excel 表格 (.xlsx)", "", false, false, true, false, {}},
        {kDeskCmdNewPptx, L"\uE786", "PPT 演示 (.pptx)", "", false, false, true, false, {}},
        {kDeskCmdNewZip, L"\uF012", "ZIP 压缩包 (.zip)", "", false, false, true, false, {}},
    };

    ContextMenuItem view_item{0, L"\uF0E2", "查看", "", false, false, true, false, {}};
    view_item.submenu = {
        {kDeskCmdViewLarge, L"\uE737", "大图标", "", false, icon_size_preset_ == 2, true, false, {}},
        {kDeskCmdViewMedium, L"\uE738", "中等图标", "", false, icon_size_preset_ == 1, true, false, {}},
        {kDeskCmdViewSmall, L"\uE739", "小图标", "", false, icon_size_preset_ == 0, true, false, {}},
    };

    ContextMenuItem sort_item{0, L"\uE8CB", "排序方式", "", false, false, true, false, {}};
    sort_item.submenu = {
        {kDeskCmdSortName, L"\uE8CB", "按名称排序", "", false, false, true, false, {}},
        {kDeskCmdSortType, L"\uE8EC", "按项目类型排序", "", false, false, true, false, {}},
    };

    model.items = {
        {kDeskCmdNewPeekDeck, L"\uF12B", "新建 PeekDeck 大文件夹", "", false, false, true, false, {}},
        std::move(new_item),
        ContextMenuItem::Separator(),
        std::move(view_item),
        std::move(sort_item),
        ContextMenuItem::Separator(),
        {kDeskCmdDisplaySettings, L"\uE7F4", "显示设置", "", false, false, true, false, {}},
        {kDeskCmdPersonalize, L"\uE790", "个性化", "", false, false, true, false, {}},
        {kDeskCmdOpenRibbon, L"\uE8A9", "窗口流总览", "Alt+~", false, false, true, false, {}},
        {kDeskCmdToggleNative, L"\uE8AB", "切换到原生桌面", "Ctrl+Alt+D", false, false, true, false, {}},
        ContextMenuItem::Separator(),
        {kDeskCmdShowMoreNative, L"\uE712", "显示更多系统选项", "", false, false, true, false, {}},
    };

    const core::GridCell cell = layout_engine_.PointToGridCell(click_dip);
    context_menu_.Open(
        std::move(model),
        {sp.x, sp.y},
        [this, cell, sp](std::uint32_t cmd) {
            const core::GridCell bounds = CurrentMaxGridBounds();
            auto place_created = [&](core::Result<std::string> path_res) {
                if (!path_res) return;
                if (auto item = platform::ShellScanner::MakeItemFromPath(*path_res, workspace_.next_item_id++); item) {
                    LoadSingleItemIconAsync(*item);
                    layout_engine_.PlaceNewItemAt(workspace_, std::move(*item), cell, bounds);
                    SaveLayout();
                    dirty_ = true;
                    (void)RenderDesktop();
                }
            };

            switch (cmd) {
                case kDeskCmdPaste:
                    if (auto pasted = platform::ShellScanner::PasteClipboardFilesToDesktop(); pasted) {
                        for (const auto& p : *pasted) {
                            place_created(p);
                        }
                    }
                    break;
                case kDeskCmdNewPeekDeck:
                    layout_engine_.CreateEmptyDeckAt(workspace_, cell, "新建收纳盒", bounds);
                    SyncHoverSprings();
                    SaveLayout();
                    dirty_ = true;
                    (void)RenderDesktop();
                    break;
                case kDeskCmdNewSysFolder:
                    place_created(platform::ShellScanner::CreateNewDesktopFolder("新建文件夹"));
                    break;
                case kDeskCmdNewTxt:
                    place_created(platform::ShellScanner::CreateNewDesktopFile("新建文本文档", ".txt"));
                    break;
                case kDeskCmdNewMd:
                    place_created(platform::ShellScanner::CreateNewDesktopFile("新建笔记", ".md"));
                    break;
                case kDeskCmdNewDocx:
                    place_created(platform::ShellScanner::CreateNewDesktopFile("新建 Word 文档", ".docx"));
                    break;
                case kDeskCmdNewXlsx:
                    place_created(platform::ShellScanner::CreateNewDesktopFile("新建 Excel 表格", ".xlsx"));
                    break;
                case kDeskCmdNewPptx:
                    place_created(platform::ShellScanner::CreateNewDesktopFile("新建 PPT 演示", ".pptx"));
                    break;
                case kDeskCmdNewZip:
                    place_created(platform::ShellScanner::CreateNewDesktopFile("新建压缩文件", ".zip"));
                    break;
                case kDeskCmdViewLarge:
                    ApplyIconScalePreset(2);
                    break;
                case kDeskCmdViewMedium:
                    ApplyIconScalePreset(1);
                    break;
                case kDeskCmdViewSmall:
                    ApplyIconScalePreset(0);
                    break;
                case kDeskCmdSortName:
                    SortStandaloneItems(0);
                    break;
                case kDeskCmdSortType:
                    SortStandaloneItems(1);
                    break;
                case kDeskCmdRefresh:
                    RescanDesktopAndLoadIcons();
                    (void)RenderDesktop();
                    break;
                case kDeskCmdOpenTerminal:
                    (void)platform::ShellScanner::OpenTerminalAtDesktop();
                    break;
                case kDeskCmdDisplaySettings:
                    (void)platform::ShellScanner::OpenWindowsSettings("ms-settings:display");
                    break;
                case kDeskCmdPersonalize:
                    (void)platform::ShellScanner::OpenWindowsSettings("ms-settings:personalization");
                    break;
                case kDeskCmdOpenRibbon:
                    window_ribbon_.Toggle();
                    break;
                case kDeskCmdToggleNative:
                    ToggleDesktopMode();
                    break;
                case kDeskCmdShowMoreNative:
                    (void)platform::ShowDesktopBackgroundShellMenu(hwnd_, sp, nullptr);
                    break;
            }
        });
}

void DesktopCanvasWindow::ShowStandaloneContextMenu(std::size_t standalone_idx) noexcept {
    if (standalone_idx >= workspace_.standalone_items.size()) return;

    const auto item_copy = workspace_.standalone_items[standalone_idx].item;
    const core::GridCell item_cell{
        workspace_.standalone_items[standalone_idx].grid_col,
        workspace_.standalone_items[standalone_idx].grid_row,
    };

    POINT sp{};
    GetCursorPos(&sp);

    ContextMenuModel model{};
    model.quick_actions = {
        {kItemCmdCut, L"\uE8C6", "剪切", true, false},
        {kItemCmdCopy, L"\uE8C8", "复制", true, false},
        {kItemCmdCopyPath, L"\uE71B", "路径", true, false},
        {kItemCmdDelete, L"\uE74D", "删除", true, true},
        {kItemCmdProperties, L"\uE946", "属性", true, false},
    };

    model.items.push_back({kItemCmdOpen, L"\uE8E5", "打开", "Enter", false, false, true, false, {}});
    model.items.push_back(ContextMenuItem::Separator());

    if (!workspace_.decks.empty()) {
        ContextMenuItem move_item{0, L"\uE8F4", "移入大文件夹", "", false, false, true, false, {}};
        for (std::size_t i = 0; i < workspace_.decks.size() && i < 64; ++i) {
            move_item.submenu.push_back({
                kItemCmdMoveToDeckBase + static_cast<std::uint32_t>(i),
                L"\uE8B7",
                workspace_.decks[i].title_utf8,
                "",
                false,
                false,
                true,
                false,
                {},
            });
        }
        model.items.push_back(std::move(move_item));
    }
    model.items.push_back({kItemCmdCreateDeckAndMove, L"\uF12B", "新建大文件夹并移入", "", false, false, true, false, {}});
    const bool in_fav = IsPathInFavoritesDeck(item_copy.launch_path_utf8);
    model.items.push_back({
        kItemCmdToggleDockPin,
        in_fav ? L"\uE735" : L"\uE734",
        in_fav ? "从常用应用移除" : "加入常用应用",
        "",
        false,
        false,
        true,
        false,
        {},
    });
    model.items.push_back(ContextMenuItem::Separator());
    model.items.push_back({kItemCmdOpenExplorer, L"\uEC50", "在资源管理器中查看", "", false, false, true, false, {}});
    model.items.push_back({kItemCmdShowMoreNative, L"\uE712", "显示更多系统选项", "", false, false, true, false, {}});

    context_menu_.Open(
        std::move(model),
        {sp.x, sp.y},
        [this, standalone_idx, item_copy, item_cell, sp](std::uint32_t cmd) {
            if (cmd == kItemCmdOpen) {
                (void)platform::ShellScanner::LaunchItem(item_copy.launch_path_utf8);
            } else if (cmd == kItemCmdCut) {
                (void)platform::ShellScanner::CopyFileToClipboard(item_copy.launch_path_utf8, true);
            } else if (cmd == kItemCmdCopy) {
                (void)platform::ShellScanner::CopyFileToClipboard(item_copy.launch_path_utf8, false);
            } else if (cmd == kItemCmdCopyPath) {
                (void)platform::ShellScanner::CopyTextToClipboard(item_copy.launch_path_utf8);
            } else if (cmd == kItemCmdDelete) {
                if (standalone_idx < workspace_.standalone_items.size()) {
                    if (auto res = platform::ShellScanner::DeleteToRecycleBin(item_copy.launch_path_utf8); res) {
                        workspace_.standalone_items.erase(
                            workspace_.standalone_items.begin() + static_cast<std::ptrdiff_t>(standalone_idx));
                        SaveLayout();
                        dirty_ = true;
                        (void)RenderDesktop();
                    }
                }
            } else if (cmd == kItemCmdProperties) {
                (void)platform::ShellScanner::ShowProperties(hwnd_, item_copy.launch_path_utf8);
            } else if (cmd == kItemCmdOpenExplorer) {
                (void)platform::ShellScanner::OpenInExplorer(platform::ShellScanner::GetUserDesktopDirUtf8());
            } else if (cmd == kItemCmdCreateDeckAndMove && standalone_idx < workspace_.standalone_items.size()) {
                const std::size_t new_deck =
                    layout_engine_.CreateEmptyDeckAt(workspace_, item_cell, "新建收纳盒", CurrentMaxGridBounds());
                layout_engine_.MoveStandaloneIntoDeck(workspace_, standalone_idx, new_deck);
                SyncHoverSprings();
                SaveLayout();
                dirty_ = true;
                (void)RenderDesktop();
            } else if (cmd >= kItemCmdMoveToDeckBase &&
                       cmd < kItemCmdMoveToDeckBase + workspace_.decks.size() &&
                       standalone_idx < workspace_.standalone_items.size()) {
                const std::size_t target_deck = cmd - kItemCmdMoveToDeckBase;
                layout_engine_.MoveStandaloneIntoDeck(workspace_, standalone_idx, target_deck);
                SaveLayout();
                dirty_ = true;
                (void)RenderDesktop();
            } else if (cmd == kItemCmdToggleDockPin) {
                if (IsPathInFavoritesDeck(item_copy.launch_path_utf8)) {
                    RemovePathFromFavoritesDeck(item_copy.launch_path_utf8);
                } else {
                    AddPathToFavoritesDeck(item_copy.launch_path_utf8, item_copy.display_name_utf8);
                }
            } else if (cmd == kItemCmdShowMoreNative) {
                (void)platform::ShowItemShellContextMenu(hwnd_, item_copy.launch_path_utf8, sp, nullptr);
            }
        });
}

void DesktopCanvasWindow::ShowDeckContextMenu(std::size_t deck_idx) noexcept {
    if (deck_idx >= workspace_.decks.size()) return;
    POINT sp{};
    GetCursorPos(&sp);

    ContextMenuModel model{};
    model.items = {
        {kDeckCmdRename, L"\uE8AC", "改名", "", false, false, true, false, {}},
        {kDeckCmdDissolve, L"\uE8DE", "解散", "", false, false, true, true, {}},
    };

    context_menu_.Open(
        std::move(model),
        {sp.x, sp.y},
        [this, deck_idx](std::uint32_t cmd) {
            if (cmd == kDeckCmdRename) {
                BeginInlineDeckRename(deck_idx);
            } else if (cmd == kDeckCmdDissolve) {
                if (layout_engine_.DissolveDeckToDesktop(workspace_, deck_idx, CurrentMaxGridBounds())) {
                    SyncHoverSprings();
                    SaveLayout();
                    dirty_ = true;
                    (void)RenderDesktop();
                }
            }
        });
}

LRESULT CALLBACK DesktopCanvasWindow::RenameHostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    auto* self = reinterpret_cast<DesktopCanvasWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        self = static_cast<DesktopCanvasWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return TRUE;
    }
    if (self != nullptr) {
        if (msg == WM_CTLCOLOREDIT) {
            HDC hdc = reinterpret_cast<HDC>(wp);
            SetTextColor(hdc, RGB(248, 250, 255));
            SetBkColor(hdc, RGB(22, 28, 42));
            return reinterpret_cast<LRESULT>(self->rename_bg_brush_);
        }
        if (msg == WM_PAINT) {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect(hdc, &rc, self->rename_bg_brush_);
            HPEN pen = CreatePen(PS_SOLID, 1, RGB(78, 208, 255));
            HGDIOBJ old_pen = SelectObject(hdc, pen);
            HGDIOBJ old_br = SelectObject(hdc, GetStockObject(NULL_BRUSH));
            Rectangle(hdc, rc.left, rc.top, rc.right, rc.bottom);
            SelectObject(hdc, old_br);
            SelectObject(hdc, old_pen);
            DeleteObject(pen);
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK DesktopCanvasWindow::RenameEditSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    auto* self = reinterpret_cast<DesktopCanvasWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self == nullptr || self->orig_edit_proc_ == nullptr) {
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (msg == WM_KEYDOWN) {
        if (wp == VK_RETURN) {
            if (!self->closing_rename_) {
                self->closing_rename_ = true;
                PostMessageW(self->hwnd_, kWmFinishDeckRename, 1, 0);
            }
            return 0;
        }
        if (wp == VK_ESCAPE) {
            if (!self->closing_rename_) {
                self->closing_rename_ = true;
                PostMessageW(self->hwnd_, kWmFinishDeckRename, 0, 0);
            }
            return 0;
        }
    }
    if (msg == WM_CHAR && (wp == L'\r' || wp == L'\n' || wp == 27)) {
        return 0;
    }
    if (msg == WM_KILLFOCUS && !self->closing_rename_) {
        self->closing_rename_ = true;
        PostMessageW(self->hwnd_, kWmFinishDeckRename, 1, 0);
    }
    return CallWindowProcW(self->orig_edit_proc_, hwnd, msg, wp, lp);
}

void DesktopCanvasWindow::BeginInlineDeckRename(std::size_t deck_idx) noexcept {
    if (deck_idx >= workspace_.decks.size() || hwnd_ == nullptr) return;
    FinishInlineDeckRename(false);
    popup_.HideImmediate();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &DesktopCanvasWindow::RenameHostWndProc;
    wc.hInstance = instance_;
    wc.hCursor = LoadCursorW(nullptr, IDC_IBEAM);
    wc.lpszClassName = kRenameHostClass;
    RegisterClassExW(&wc);

    const float dpi = surface_.DpiScale();
    const core::DipRect lbl_dip = layout_engine_.ComputeDeckLabelRect(workspace_.decks[deck_idx]);
    const float box_w_dip = std::max(148.0f, lbl_dip.width + 14.0f);
    const float box_h_dip = 28.0f;
    const core::DipRect box_dip{
        lbl_dip.Center().x - box_w_dip * 0.5f,
        lbl_dip.Center().y - box_h_dip * 0.5f,
        box_w_dip,
        box_h_dip,
    };
    const core::PxRect local_px = core::ToPx(box_dip, dpi);
    POINT tl{local_px.x, local_px.y};
    ClientToScreen(hwnd_, &tl);

    rename_bg_brush_ = CreateSolidBrush(RGB(22, 28, 42));
    const int font_h = -std::max(12, static_cast<int>(std::lround(13.0f * dpi)));
    rename_font_ = CreateFontW(
        font_h, 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");

    renaming_deck_idx_ = deck_idx;
    closing_rename_ = false;

    rename_hwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kRenameHostClass,
        L"",
        WS_POPUP | WS_CLIPCHILDREN,
        tl.x,
        tl.y,
        local_px.width,
        local_px.height,
        nullptr,
        nullptr,
        instance_,
        this);
    if (rename_hwnd_ == nullptr) {
        FinishInlineDeckRename(false);
        return;
    }

    const DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_ROUNDSMALL;
    (void)DwmSetWindowAttribute(rename_hwnd_, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));

    const int pad_x = std::max(4, static_cast<int>(std::lround(6.0f * dpi)));
    const int pad_y = std::max(2, static_cast<int>(std::lround(4.0f * dpi)));
    const std::wstring init_txt = platform::Utf8ToWide(workspace_.decks[deck_idx].title_utf8);
    rename_edit_hwnd_ = CreateWindowExW(
        0,
        L"EDIT",
        init_txt.c_str(),
        WS_CHILD | WS_VISIBLE | ES_CENTER | ES_AUTOHSCROLL,
        pad_x,
        pad_y,
        std::max(20, local_px.width - pad_x * 2),
        std::max(14, local_px.height - pad_y * 2),
        rename_hwnd_,
        nullptr,
        instance_,
        nullptr);
    if (rename_edit_hwnd_ == nullptr) {
        FinishInlineDeckRename(false);
        return;
    }

    SendMessageW(rename_edit_hwnd_, WM_SETFONT, reinterpret_cast<WPARAM>(rename_font_), TRUE);
    SendMessageW(rename_edit_hwnd_, EM_SETLIMITTEXT, 40, 0);
    SetWindowLongPtrW(rename_edit_hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    orig_edit_proc_ = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(rename_edit_hwnd_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&DesktopCanvasWindow::RenameEditSubclassProc)));

    dirty_ = true;
    (void)RenderDesktop();

    ShowWindow(rename_hwnd_, SW_SHOW);
    SetForegroundWindow(rename_hwnd_);
    SetFocus(rename_edit_hwnd_);
    SendMessageW(rename_edit_hwnd_, EM_SETSEL, 0, -1);
}

void DesktopCanvasWindow::FinishInlineDeckRename(bool commit) noexcept {
    closing_rename_ = true;
    if (commit && renaming_deck_idx_.has_value() && *renaming_deck_idx_ < workspace_.decks.size() &&
        rename_edit_hwnd_ != nullptr && IsWindow(rename_edit_hwnd_)) {
        wchar_t buf[128]{};
        const int len = GetWindowTextW(rename_edit_hwnd_, buf, static_cast<int>(std::size(buf)));
        std::wstring wnew = len > 0 ? std::wstring(buf, static_cast<std::size_t>(len)) : L"";
        while (!wnew.empty() && (wnew.front() == L' ' || wnew.front() == L'\t')) wnew.erase(wnew.begin());
        while (!wnew.empty() && (wnew.back() == L' ' || wnew.back() == L'\t')) wnew.pop_back();
        if (!wnew.empty()) {
            const std::size_t idx = *renaming_deck_idx_;
            workspace_.decks[idx].title_utf8 = platform::WideToUtf8(wnew);
            SaveLayout();
            if (popup_.IsVisible()) {
                popup_.RefreshDeck(workspace_.decks[idx], icons_);
            }
        }
    }

    if (rename_edit_hwnd_ != nullptr && IsWindow(rename_edit_hwnd_) && orig_edit_proc_ != nullptr) {
        SetWindowLongPtrW(rename_edit_hwnd_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig_edit_proc_));
    }
    rename_edit_hwnd_ = nullptr;
    orig_edit_proc_ = nullptr;

    if (rename_hwnd_ != nullptr && IsWindow(rename_hwnd_)) {
        DestroyWindow(rename_hwnd_);
    }
    rename_hwnd_ = nullptr;

    if (rename_font_ != nullptr) {
        DeleteObject(rename_font_);
        rename_font_ = nullptr;
    }
    if (rename_bg_brush_ != nullptr) {
        DeleteObject(rename_bg_brush_);
        rename_bg_brush_ = nullptr;
    }

    const bool was_active = renaming_deck_idx_.has_value();
    renaming_deck_idx_.reset();
    closing_rename_ = false;
    if (was_active) {
        dirty_ = true;
        (void)RenderDesktop();
    }
}

void DesktopCanvasWindow::ShowPopupItemContextMenu(
    std::size_t deck_idx,
    std::size_t item_idx,
    core::PxPoint screen_pt) noexcept {
    if (deck_idx >= workspace_.decks.size() || item_idx >= workspace_.decks[deck_idx].items.size()) {
        popup_.SetContextMenuOpen(false);
        return;
    }

    const core::DeckItem chosen = workspace_.decks[deck_idx].items[item_idx];
    ContextMenuModel model{};
    model.quick_actions = {
        {kItemCmdCut, L"\uE8C6", "剪切", true, false},
        {kItemCmdCopy, L"\uE8C8", "复制", true, false},
        {kItemCmdCopyPath, L"\uE71B", "路径", true, false},
        {kItemCmdDelete, L"\uE74D", "删除", true, true},
        {kItemCmdProperties, L"\uE946", "属性", true, false},
    };
    const bool in_fav = IsPathInFavoritesDeck(chosen.launch_path_utf8);
    model.items = {
        {kItemCmdOpen, L"\uE8E5", "打开", "", false, false, true, false, {}},
        {kItemCmdExtractToDesktop, L"\uE8A7", "移出到桌面（单独摆放）", "", false, false, true, false, {}},
        {kItemCmdToggleDockPin, in_fav ? L"\uE735" : L"\uE734", in_fav ? "从常用应用移除" : "加入常用应用", "", false, false, true, false, {}},
        ContextMenuItem::Separator(),
        {kItemCmdShowMoreNative, L"\uE712", "显示更多系统选项", "", false, false, true, false, {}},
    };

    context_menu_.Open(
        std::move(model),
        screen_pt,
        [this, deck_idx, item_idx, chosen, screen_pt](std::uint32_t cmd) {
            if (cmd == kItemCmdOpen) {
                popup_.CloseAnimated();
                (void)platform::ShellScanner::LaunchItem(chosen.launch_path_utf8);
            } else if (cmd == kItemCmdCut) {
                (void)platform::ShellScanner::CopyFileToClipboard(chosen.launch_path_utf8, true);
            } else if (cmd == kItemCmdCopy) {
                (void)platform::ShellScanner::CopyFileToClipboard(chosen.launch_path_utf8, false);
            } else if (cmd == kItemCmdCopyPath) {
                (void)platform::ShellScanner::CopyTextToClipboard(chosen.launch_path_utf8);
            } else if (cmd == kItemCmdExtractToDesktop) {
                POINT pt{screen_pt.x, screen_pt.y};
                ScreenToClient(hwnd_, &pt);
                const core::DipPoint dip = core::ToDip(core::PxPoint{pt.x, pt.y}, surface_.DpiScale());
                if (layout_engine_.ExtractItemFromDeckToDesktop(
                        workspace_,
                        deck_idx,
                        item_idx,
                        layout_engine_.PointToGridCell(dip),
                        CurrentMaxGridBounds())) {
                    SaveLayout();
                    if (popup_.IsVisible() && deck_idx < workspace_.decks.size()) {
                        popup_.RefreshDeck(workspace_.decks[deck_idx], icons_);
                    }
                    dirty_ = true;
                    (void)RenderDesktop();
                }
            } else if (cmd == kItemCmdDelete) {
                if (deck_idx < workspace_.decks.size() && item_idx < workspace_.decks[deck_idx].items.size()) {
                    if (auto res = platform::ShellScanner::DeleteToRecycleBin(chosen.launch_path_utf8); res) {
                        workspace_.decks[deck_idx].items.erase(
                            workspace_.decks[deck_idx].items.begin() + static_cast<std::ptrdiff_t>(item_idx));
                        SaveLayout();
                        if (popup_.IsVisible()) {
                            popup_.RefreshDeck(workspace_.decks[deck_idx], icons_);
                        }
                        dirty_ = true;
                        (void)RenderDesktop();
                    }
                }
            } else if (cmd == kItemCmdToggleDockPin) {
                if (IsPathInFavoritesDeck(chosen.launch_path_utf8)) {
                    RemovePathFromFavoritesDeck(chosen.launch_path_utf8);
                } else {
                    AddPathToFavoritesDeck(chosen.launch_path_utf8, chosen.display_name_utf8);
                }
            } else if (cmd == kItemCmdProperties) {
                (void)platform::ShellScanner::ShowProperties(hwnd_, chosen.launch_path_utf8);
            } else if (cmd == kItemCmdShowMoreNative) {
                popup_.SetContextMenuOpen(true);
                const auto res = platform::ShowItemShellContextMenu(
                    popup_.Hwnd(),
                    chosen.launch_path_utf8,
                    POINT{screen_pt.x, screen_pt.y},
                    nullptr);
                popup_.SetContextMenuOpen(false);
                if (res.invoked_shell_command) {
                    popup_.CloseAnimated();
                }
            }
        },
        [this]() {
            popup_.SetContextMenuOpen(false);
        });
}

void DesktopCanvasWindow::ShowDockItemContextMenu(
    const DockItemContextInfo& info,
    core::PxPoint screen_pt) noexcept {
    const bool in_fav = IsPathInFavoritesDeck(info.launch_path_utf8);
    ContextMenuModel model{};
    model.items.push_back({
        kDockCmdOpen,
        L"\uE8E5",
        info.is_running ? "新建窗口 / 打开" : "打开",
        "",
        false,
        false,
        !info.launch_path_utf8.empty(),
        false,
        {},
    });
    model.items.push_back({
        kDockCmdTogglePin,
        in_fav ? L"\uE735" : L"\uE734",
        in_fav ? "从常用应用移除" : "加入常用应用",
        "",
        false,
        false,
        in_fav || !info.launch_path_utf8.empty(),
        false,
        {},
    });
    if (info.is_running && info.primary_hwnd != nullptr) {
        model.items.push_back(ContextMenuItem::Separator());
        model.items.push_back({
            kDockCmdCloseWin,
            L"\uE711",
            "关闭窗口",
            "",
            false,
            false,
            true,
            true,
            {},
        });
    }

    bottom_dock_.SetContextMenuOpen(true);
    context_menu_.Open(
        std::move(model),
        screen_pt,
        [this, info](std::uint32_t cmd) {
            if (cmd == kDockCmdOpen && !info.launch_path_utf8.empty()) {
                (void)platform::ShellScanner::LaunchItem(info.launch_path_utf8);
            } else if (cmd == kDockCmdTogglePin && !info.launch_path_utf8.empty()) {
                if (IsPathInFavoritesDeck(info.launch_path_utf8)) {
                    RemovePathFromFavoritesDeck(info.launch_path_utf8);
                } else {
                    AddPathToFavoritesDeck(info.launch_path_utf8, info.label_utf8);
                }
            } else if (cmd == kDockCmdCloseWin && info.primary_hwnd != nullptr) {
                platform::WindowTracker::CloseWindowGracefully(info.primary_hwnd);
            }
        },
        [this]() {
            bottom_dock_.SetContextMenuOpen(false);
        });
}

void DesktopCanvasWindow::ShowBackgroundAppContextMenu(
    const platform::BackgroundTrayApp& app,
    core::PxPoint screen_pt) noexcept {
    const bool in_fav = IsPathInFavoritesDeck(app.exe_path_utf8);
    ContextMenuModel model{};
    model.items.push_back({
        kBgAppCmdOpen,
        L"\uE8E5",
        "打开 " + app.name_utf8,
        "",
        false,
        false,
        true,
        false,
        {},
    });
    if (!app.exe_path_utf8.empty()) {
        model.items.push_back({
            kBgAppCmdToggleFav,
            in_fav ? L"\uE735" : L"\uE734",
            in_fav ? "从常用应用移除" : "加入常用应用",
            "",
            false,
            false,
            true,
            false,
            {},
        });
        model.items.push_back({
            kBgAppCmdOpenFolder,
            L"\uEC50",
            "打开文件位置",
            "",
            false,
            false,
            true,
            false,
            {},
        });
    }
    model.items.push_back(ContextMenuItem::Separator());
    model.items.push_back({
        kBgAppCmdClose,
        L"\uE8BB",
        "关闭窗口",
        "",
        false,
        false,
        true,
        false,
        {},
    });
    model.items.push_back({
        kBgAppCmdForceQuit,
        L"\uE7E8",
        "彻底退出",
        "",
        false,
        false,
        true,
        true,
        {},
    });

    bottom_dock_.SetContextMenuOpen(true);
    context_menu_.Open(
        std::move(model),
        screen_pt,
        [this, app](std::uint32_t cmd) {
            if (cmd == kBgAppCmdOpen) {
                platform::SystemControls::WakeBackgroundApp(app);
            } else if (cmd == kBgAppCmdToggleFav && !app.exe_path_utf8.empty()) {
                if (IsPathInFavoritesDeck(app.exe_path_utf8)) {
                    RemovePathFromFavoritesDeck(app.exe_path_utf8);
                } else {
                    AddPathToFavoritesDeck(app.exe_path_utf8, app.name_utf8);
                }
            } else if (cmd == kBgAppCmdOpenFolder && !app.exe_path_utf8.empty()) {
                const std::wstring arg = L"/select,\"" + platform::Utf8ToWide(app.exe_path_utf8) + L"\"";
                ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
            } else if (cmd == kBgAppCmdClose) {
                platform::SystemControls::CloseBackgroundApp(app, false);
            } else if (cmd == kBgAppCmdForceQuit) {
                platform::SystemControls::CloseBackgroundApp(app, true);
            }
        },
        [this]() {
            bottom_dock_.SetContextMenuOpen(false);
        });
}

LRESULT CALLBACK DesktopCanvasWindow::WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        auto* self = static_cast<DesktopCanvasWindow*>(cs->lpCreateParams);
        if (self != nullptr) {
            self->hwnd_ = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return TRUE;
    }
    auto* self = reinterpret_cast<DesktopCanvasWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self != nullptr) {
        return self->HandleMessage(msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT DesktopCanvasWindow::HandleMessage(UINT msg, WPARAM wp, LPARAM lp) noexcept {
    try {
        if (taskbar_created_msg_ != 0 && msg == taskbar_created_msg_) {
            core::LogInfo("Explorer restarted (TaskbarCreated); re-attaching DesktopHost and tray.");
            (void)desktop_host_.AttachToDesktop(hwnd_, peek_mode_active_);
            if (!peek_mode_active_) {
                ShowWindow(hwnd_, SW_HIDE);
            }
            (void)tray_icon_.Create(hwnd_, peek_mode_active_);
            if (peek_mode_active_) {
                dirty_ = true;
                (void)RenderDesktop();
            }
            return 0;
        }

        switch (msg) {
            case WM_HOTKEY:
                if (wp == kHotKeyToggleDesktop) {
                    ToggleDesktopMode();
                } else if (wp == kHotKeyRibbonAltTilde || wp == kHotKeyRibbonCtrlAltTab) {
                    context_menu_.Close();
                    popup_.HideImmediate();
                    bottom_dock_.HideSystemFlyout();
                    window_ribbon_.Toggle();
                    bottom_dock_.SetSuppressed(window_ribbon_.IsVisible());
                }
                return 0;

            case WM_TIMER:
                if (wp == kTimerShellRefresh) {
                    platform::SystemControls::MaintainHiddenTaskbarWorkArea();
                    const bool ribbon_open = window_ribbon_.IsVisible();
                    bottom_dock_.SetSuppressed(ribbon_open);
                    if (shell_cfg_.enable_bottom_dock && !ribbon_open) {
                        bottom_dock_.RefreshState();
                    }
                    return 0;
                }
                if (wp == kTimerHotCorner) {
                    POINT pt{};
                    if (GetCursorPos(&pt)) {
                        if (shell_cfg_.enable_bottom_dock && !window_ribbon_.IsVisible()) {
                            bottom_dock_.UpdateAutoDodge(pt);
                        }
                    }
                    return 0;
                }
                break;

            case kWmIconsBatchReady:
                DrainPendingIcons();
                return 0;

            case kWmDesktopFilesChanged:
                RescanDesktopAndLoadIcons();
                if (peek_mode_active_) {
                    (void)RenderDesktop();
                }
                return 0;

            case kWmFinishDeckRename:
                FinishInlineDeckRename(wp != 0);
                return 0;

            case platform::kWmTrayCallback:
                if (lp == WM_LBUTTONUP) {
                    ToggleDesktopMode();
                } else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
                    tray_icon_.ShowContextMenu(hwnd_, peek_mode_active_, show_hud_, shell_cfg_);
                }
                return 0;

            case WM_COMMAND:
                switch (LOWORD(wp)) {
                    case platform::kTrayCmdOpenRibbon:
                        context_menu_.Close();
                        popup_.HideImmediate();
                        bottom_dock_.HideSystemFlyout();
                        window_ribbon_.Toggle();
                        bottom_dock_.SetSuppressed(window_ribbon_.IsVisible());
                        return 0;
                    case platform::kTrayCmdToggleDock:
                        shell_cfg_.enable_bottom_dock = !shell_cfg_.enable_bottom_dock;
                        ApplyShellConfig();
                        SaveShellConfig();
                        return 0;
                    case platform::kTrayCmdToggleHideTaskbar:
                        shell_cfg_.auto_hide_native_taskbar = !shell_cfg_.auto_hide_native_taskbar;
                        ApplyShellConfig();
                        SaveShellConfig();
                        return 0;
                    case platform::kTrayCmdToggleNative:
                        ToggleDesktopMode();
                        return 0;
                    case platform::kTrayCmdToggleHud:
                        show_hud_ = !show_hud_;
                        dirty_ = true;
                        (void)RenderDesktop();
                        return 0;
                    case platform::kTrayCmdRescan:
                        RescanDesktopAndLoadIcons();
                        (void)RenderDesktop();
                        return 0;
                    case platform::kTrayCmdExit:
                        PostQuitMessage(0);
                        return 0;
                }
                break;

            case WM_KEYDOWN:
                if (wp == VK_F12) {
                    show_hud_ = !show_hud_;
                    dirty_ = true;
                    (void)RenderDesktop();
                    return 0;
                }
                if (wp == VK_F2 && selected_hit_.kind == core::DesktopHitKind::Deck) {
                    BeginInlineDeckRename(selected_hit_.index);
                    return 0;
                }
                break;

            case WM_LBUTTONDOWN: {
                if (renaming_deck_idx_.has_value()) {
                    FinishInlineDeckRename(true);
                }
                const core::DipPoint pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    surface_.DpiScale());
                const core::DesktopHit hit = layout_engine_.HitTestWorkspace(workspace_, pt);
                selected_hit_ = hit;

                if (hit.kind != core::DesktopHitKind::None) {
                    core::DipRect src_rect = hit.kind == core::DesktopHitKind::Deck
                        ? layout_engine_.ComputeDeckCardRect(workspace_.decks[hit.index])
                        : layout_engine_.ComputeStandaloneRect(workspace_.standalone_items[hit.index]);
                    InternalDragState st{};
                    st.source = hit;
                    st.press_dip = pt;
                    st.current_dip = pt;
                    st.prev_dip = pt;
                    st.grab_offset_dip = {pt.x - src_rect.x, pt.y - src_rect.y};
                    st.active = false;
                    internal_drag_ = st;
                    SetCapture(hwnd_);
                } else if (popup_.IsVisible()) {
                    popup_.CloseAnimated();
                }
                dirty_ = true;
                (void)RenderDesktop();
                return 0;
            }

            case WM_LBUTTONDBLCLK: {
                const core::DipPoint pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    surface_.DpiScale());
                const core::DesktopHit hit = layout_engine_.HitTestWorkspace(workspace_, pt);
                if (hit.kind == core::DesktopHitKind::Standalone && hit.index < workspace_.standalone_items.size()) {
                    (void)platform::ShellScanner::LaunchItem(workspace_.standalone_items[hit.index].item.launch_path_utf8);
                }
                return 0;
            }

            case WM_MOUSEMOVE: {
                const core::DipPoint pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    surface_.DpiScale());

                if (internal_drag_.has_value()) {
                    const float vx = pt.x - internal_drag_->current_dip.x;
                    internal_drag_->prev_dip = internal_drag_->current_dip;
                    internal_drag_->current_dip = pt;
                    const float dx = pt.x - internal_drag_->press_dip.x;
                    const float dy = pt.y - internal_drag_->press_dip.y;
                    if (!internal_drag_->active && std::hypot(dx, dy) > kDragStartThresholdDip) {
                        internal_drag_->active = true;
                        drag_lift_spring_.SnapTo(0.0f);
                        drag_lift_spring_.SetTarget(1.0f);
                        drag_tilt_spring_.SnapTo(0.0f);
                        SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                        if (popup_.IsVisible()) popup_.HideImmediate();
                    }
                    if (internal_drag_->active) {
                        drag_tilt_spring_.SetTarget(std::clamp(vx * 0.45f, -6.5f, 6.5f));
                        dirty_ = true;
                        (void)RenderDesktop();
                    }
                    return 0;
                }

                const core::DesktopHit hit = layout_engine_.HitTestWorkspace(workspace_, pt);
                if (hit != hovered_hit_) {
                    if (hovered_hit_.kind == core::DesktopHitKind::Deck && hovered_hit_.index < hover_springs_.size()) {
                        hover_springs_[hovered_hit_.index].SetTarget(0.0f);
                    }
                    hovered_hit_ = hit;
                    if (hovered_hit_.kind == core::DesktopHitKind::Deck && hovered_hit_.index < hover_springs_.size()) {
                        hover_springs_[hovered_hit_.index].SetTarget(1.0f);
                    }
                    dirty_ = true;
                    if (hovered_hit_.kind == core::DesktopHitKind::Standalone || !IsAnimating()) {
                        (void)RenderDesktop();
                    }
                }
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
                TrackMouseEvent(&tme);
                return 0;
            }

            case WM_MOUSELEAVE:
                if (!internal_drag_.has_value() && hovered_hit_.kind != core::DesktopHitKind::None) {
                    if (hovered_hit_.kind == core::DesktopHitKind::Deck && hovered_hit_.index < hover_springs_.size()) {
                        hover_springs_[hovered_hit_.index].SetTarget(0.0f);
                    }
                    hovered_hit_ = {};
                    dirty_ = true;
                    (void)RenderDesktop();
                }
                return 0;

            case WM_LBUTTONUP: {
                const core::DipPoint pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    surface_.DpiScale());

                if (internal_drag_.has_value()) {
                    const InternalDragState drag = *internal_drag_;
                    internal_drag_.reset();
                    drag_lift_spring_.SnapTo(0.0f);
                    drag_tilt_spring_.SnapTo(0.0f);
                    ReleaseCapture();

                    if (drag.active) {
                        const core::GridCell bounds = CurrentMaxGridBounds();
                        bool changed = false;
                        if (drag.source.kind == core::DesktopHitKind::Deck) {
                            const core::DipPoint top_left{
                                pt.x - drag.grab_offset_dip.x,
                                pt.y - drag.grab_offset_dip.y,
                            };
                            changed = layout_engine_.MoveDeck(
                                workspace_,
                                drag.source.index,
                                layout_engine_.PointToGridCell(top_left),
                                bounds);
                        } else if (drag.source.kind == core::DesktopHitKind::Standalone) {
                            changed = layout_engine_.DropStandaloneAt(
                                workspace_,
                                drag.source.index,
                                pt,
                                bounds);
                        }
                        if (changed) {
                            SyncHoverSprings();
                            SaveLayout();
                        }
                        dirty_ = true;
                        (void)RenderDesktop();
                        return 0;
                    }

                    // Clean click (did not drag): single-click on 2x2 FolderDeck opens popup card!
                    if (drag.source.kind == core::DesktopHitKind::Deck) {
                        OpenDeckAt(drag.source.index);
                    }
                    return 0;
                }
                return 0;
            }

            case WM_RBUTTONUP: {
                if (renaming_deck_idx_.has_value()) {
                    FinishInlineDeckRename(true);
                }
                const core::DipPoint pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    surface_.DpiScale());
                const core::DesktopHit hit = layout_engine_.HitTestWorkspace(workspace_, pt);
                selected_hit_ = hit;
                dirty_ = true;
                (void)RenderDesktop();

                if (hit.kind == core::DesktopHitKind::Deck) {
                    ShowDeckContextMenu(hit.index);
                } else if (hit.kind == core::DesktopHitKind::Standalone) {
                    ShowStandaloneContextMenu(hit.index);
                } else {
                    ShowBlankDesktopMenu(pt);
                }
                return 0;
            }

            case WM_DISPLAYCHANGE: {
                const core::PxRect work = platform::DesktopHost::GetPrimaryWorkAreaPx();
                SetWindowPos(hwnd_, nullptr, work.x, work.y, work.width, work.height, SWP_NOZORDER | SWP_NOACTIVATE);
                (void)surface_.Resize({work.width, work.height});
                dirty_ = true;
                (void)RenderDesktop();
                return 0;
            }

            case WM_DPICHANGED: {
                const UINT new_dpi = HIWORD(wp);
                if (new_dpi > 0U) {
                    surface_.SetDpiScale(static_cast<float>(new_dpi) / 96.0f);
                    dirty_ = true;
                    (void)RenderDesktop();
                }
                return 0;
            }

            case WM_CLOSE:
                DestroyWindow(hwnd_);
                return 0;

            case WM_QUERYENDSESSION:
                return TRUE;

            case WM_ENDSESSION:
                if (wp != FALSE) {
                    platform::DesktopHost::RestoreNativeIconsFailSafe();
                    platform::SystemControls::RestoreNativeTaskbarFailSafe();
                }
                return 0;

            case WM_DESTROY:
                platform::DesktopHost::RestoreNativeIconsFailSafe();
                platform::SystemControls::RestoreNativeTaskbarFailSafe();
                PostQuitMessage(0);
                return 0;
        }
    } catch (...) {
        // Never cross Win32 WndProc ABI boundary with C++ exceptions.
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

} // namespace peek::ui
