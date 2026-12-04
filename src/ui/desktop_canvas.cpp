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
constexpr int kHotKeyPanicBackup = 1004;

constexpr UINT_PTR kTimerHotCorner = 9001;
constexpr UINT_PTR kTimerShellRefresh = 9002;
constexpr UINT_PTR kTimerCalibrateComposites = 9003;
constexpr UINT_PTR kTimerVerifyComposites = 9004;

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
constexpr UINT kDeskCmdAddPage = 3022;
constexpr UINT kDeskCmdRemoveEmptyPage = 3023;
constexpr UINT kDeskCmdPanicSwitch = 3024;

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
constexpr UINT kItemCmdMoveToPageBase = 3270;
constexpr UINT kItemCmdMoveToSpaceBase = 3285;

// 2x2 FolderDeck frosted menu IDs
constexpr UINT kDeckCmdRename = 3301;
constexpr UINT kDeckCmdDissolve = 3303;
constexpr UINT kDeckCmdMoveToPageBase = 3320;
constexpr UINT kDeckCmdMoveToSpaceBase = 3340;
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

std::vector<HWND> ToHwndList(const std::vector<std::uint64_t>& ids) {
    std::vector<HWND> out;
    out.reserve(ids.size());
    for (std::uint64_t id : ids) {
        HWND h = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(id));
        if (h != nullptr && IsWindow(h)) {
            out.push_back(h);
        }
    }
    return out;
}

} // namespace

DesktopCanvasWindow::~DesktopCanvasWindow() {
    watcher_.Stop();
    composite_guard_.Stop();
    panic_detector_.Unregister();
    StopAsyncIconLoading();
    if (hot_corner_timer_active_ && hwnd_ != nullptr) {
        KillTimer(hwnd_, kTimerHotCorner);
        hot_corner_timer_active_ = false;
    }
    if (shell_refresh_timer_active_ && hwnd_ != nullptr) {
        KillTimer(hwnd_, kTimerShellRefresh);
        shell_refresh_timer_active_ = false;
    }
    if (calibrate_timer_active_ && hwnd_ != nullptr) {
        KillTimer(hwnd_, kTimerCalibrateComposites);
        calibrate_timer_active_ = false;
    }
    if (verify_timer_active_ && hwnd_ != nullptr) {
        KillTimer(hwnd_, kTimerVerifyComposites);
        verify_timer_active_ = false;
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
    if (panic_backup_hotkey_registered_ && hwnd_ != nullptr) {
        UnregisterHotKey(hwnd_, kHotKeyPanicBackup);
        panic_backup_hotkey_registered_ = false;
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
    platform::WindowTracker::RestoreIsolatedWindowsFailSafe();
    platform::SystemControls::RestoreMutedProcessesFailSafe();
    platform::SystemControls::RestoreNativeTaskbarFailSafe();
    desktop_host_.SetNativeIconsHidden(false);
    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

double DesktopCanvasWindow::MonotonicSeconds() noexcept {
    using Clock = std::chrono::steady_clock;
    return std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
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
        auto& ws = CurrentWorkspace();
        if (layout_engine_.ExtractItemFromDeckToDesktop(
                ws,
                deck_idx,
                item_idx,
                target_cell,
                CurrentMaxGridBounds())) {
            SaveLayout();
            if (popup_.IsVisible() && deck_idx < ws.decks.size()) {
                popup_.RefreshDeck(ws.decks[deck_idx], icons_);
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

    WindowRibbonCallbacks ribbon_cb{};
    ribbon_cb.on_commit_transition = [this](
        std::size_t origin_space_idx,
        bool space_or_workflow_changed,
        std::uint64_t preferred_focus_wid,
        std::optional<std::uint32_t> activate_composite_id) {
        CommitOverviewTransition(
            origin_space_idx,
            space_or_workflow_changed,
            preferred_focus_wid,
            activate_composite_id);
    };
    ribbon_cb.on_snap_composite_preview = [this](std::uint32_t composite_id) {
        if (auto* cg = spaces_.FindCompositeByIdAnywhereMut(composite_id); cg != nullptr) {
            platform::WindowTracker::ApplyCompositeGroupAtomic(*cg, 10.0f, false);
            ScheduleCompositeCalibration();
            SyncCompositeGuardWatchList();
        }
    };
    ribbon_cb.on_destroy_space_confirmed = [this](std::size_t space_idx) {
        DestroyConfirmedSpace(space_idx);
    };
    ribbon_cb.on_state_mutated = [this]() {
        SyncPagerWithActiveSpace(false);
        SyncHoverSprings();
        SyncCompositeGuardWatchList();
        SaveLayout();
        if (shell_cfg_.enable_bottom_dock && !window_ribbon_.IsVisible()) {
            bottom_dock_.RefreshState();
        }
        dirty_ = true;
        if (peek_mode_active_) {
            (void)RenderDesktop();
        }
    };

    PEEK_TRY(window_ribbon_.Create(instance_, gfx_, spaces_, std::move(ribbon_cb)));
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

        const auto live_wins = platform::WindowTracker::EnumerateUserWindows(GetCurrentProcessId());
        std::vector<core::WindowCardEntry> entries;
        entries.reserve(live_wins.size());
        for (const auto& w : live_wins) {
            entries.push_back(w.ToCardEntry());
        }
        (void)spaces_.ReconcileAllWindows(entries);

        auto& active_sp = spaces_.ActiveSpace();
        auto& cur_wfs = active_sp.workflows;
        if (cur_wfs.Count() == 0) {
            return;
        }
        const std::size_t active_wf_idx = cur_wfs.ActiveIndex();
        auto& active_wf = cur_wfs.Workflows()[active_wf_idx];
        const std::vector<HWND> allowed_hwnds = ToHwndList(active_wf.window_ids);

        const bool restored = platform::WindowTracker::ToggleShowDesktopForSpace(
            active_sp.id,
            active_wf_idx,
            allowed_hwnds,
            GetCurrentProcessId());

        if (restored && !active_wf.composites.empty()) {
            for (auto& cg : active_wf.composites) {
                platform::WindowTracker::ApplyCompositeGroupAtomic(cg, 10.0f, true);
            }
            ScheduleCompositeCalibration();
        }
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
    dock_cb.is_window_in_active_space = [this](HWND win_hwnd) -> bool {
        if (win_hwnd == nullptr) return false;
        const auto wid = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(win_hwnd));
        return spaces_.IsWindowInActiveSpace(wid);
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
        // Kernel-level backup emergency Panic Switch shortcut: Ctrl+Alt+Space
        if (RegisterHotKey(hwnd_, kHotKeyPanicBackup, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_SPACE)) {
            panic_backup_hotkey_registered_ = true;
        }
        // Anti-cheat friendly read-only RawInput detector for Triple-Tap Win key!
        if (!panic_detector_.Register(hwnd_)) {
            core::LogWarn("PanicRawInputDetector registration failed; backup Ctrl+Alt+Space remains active.");
        }
        // Zero-polling WinEventHook watcher for Composite Spec Page auto-downgrade / dissolve
        composite_guard_.Start(hwnd_, kWmCompositeWinEvent);

        // Lightweight bottom-dock auto-dodge detector (80ms cadence)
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
        desktop_host_.SetNativeIconsHidden(true);
        if (hwnd_ != nullptr) {
            ShowWindow(hwnd_, SW_SHOWNA);
        }
        dirty_ = true;
        (void)RenderDesktop();
    } else {
        FinishInlineDeckRename(false);
        context_menu_.Close();
        popup_.HideImmediate();
        swipe_pager_.CancelPointer();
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
        // Restore any isolated taskbar tabs & muted audio when dropping back to full Native Windows Desktop
        platform::WindowTracker::RestoreIsolatedWindowsFailSafe();
        platform::SystemControls::RestoreMutedProcessesFailSafe();
        desktop_host_.SetNativeIconsHidden(false);
    }

    tray_icon_.UpdateTooltip(peek_mode_active_);
    ApplyShellConfig();
    if (peek_mode_active_) {
        dirty_ = true;
        (void)RenderDesktop();
    }
}

void DesktopCanvasWindow::TriggerPanicSwitch() noexcept {
    FinishInlineDeckRename(false);
    context_menu_.Close();
    popup_.HideImmediate();
    bottom_dock_.HideSystemFlyout();
    swipe_pager_.CancelPointer();
    if (internal_drag_.has_value()) {
        internal_drag_.reset();
        ReleaseCapture();
    }
    if (window_ribbon_.IsVisible()) {
        window_ribbon_.Close();
    }

    if (!peek_mode_active_) {
        SetPeekDesktopActive(true);
    }

    const auto live_wins = platform::WindowTracker::EnumerateUserWindows(GetCurrentProcessId());
    std::vector<core::WindowCardEntry> entries;
    entries.reserve(live_wins.size());
    for (const auto& w : live_wins) {
        entries.push_back(w.ToCardEntry());
    }

    const std::size_t safe_idx = spaces_.SafeTargetSpaceIndex();
    core::SpaceSwitchPlan plan =
        spaces_.BuildSwitchToSpacePlan(safe_idx, entries, /*prefer_composite_workflow_for_panic=*/true);

    // If user triggered Panic Switch while already inside the Safe Space (e.g. from another workflow),
    // also mute the outgoing inactive workflow windows being hidden!
    std::vector<HWND> outgoing_mute_hwnds = ToHwndList(plan.outgoing_space_window_ids);
    if (plan.prev_space_index == plan.next_space_index && !plan.inactive_window_ids.empty()) {
        outgoing_mute_hwnds = ToHwndList(plan.inactive_window_ids);
    }
    const std::vector<HWND> incoming_space_hwnds = ToHwndList(plan.incoming_space_window_ids);

    // 1. Stealth per-PID audio mute (master volume icon unchanged, study desktop audio unaffected!)
    platform::SystemControls::ApplySpaceAudioIsolation(outgoing_mute_hwnds, incoming_space_hwnds);

    // 2. Collect all windows belonging to non-active spaces for taskbar isolation
    std::vector<HWND> other_spaces_hwnds;
    for (std::size_t si = 0; si < spaces_.Count(); ++si) {
        if (si == spaces_.ActiveSpaceIndex()) continue;
        for (const auto& wf : spaces_.Spaces()[si].workflows.Workflows()) {
            for (std::uint64_t wid : wf.window_ids) {
                HWND h = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(wid));
                if (h != nullptr && IsWindow(h)) {
                    other_spaces_hwnds.push_back(h);
                }
            }
        }
    }

    const std::vector<HWND> active_wf_hwnds = ToHwndList(plan.active_workflow_window_ids);
    const std::vector<HWND> inactive_hwnds = ToHwndList(plan.inactive_window_ids);
    const HWND focus_hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(plan.preferred_focus_window_id));

    // 3. Zero-animation <2ms window evacuation + active study workflow activation
    platform::WindowTracker::ApplySpaceIsolationSwitch(
        active_wf_hwnds,
        inactive_hwnds,
        incoming_space_hwnds,
        other_spaces_hwnds,
        focus_hwnd,
        /*instant_no_animation=*/true);

    // 4. If target study workflow has a Composite Spec Page (e.g. 1x2 / 2x2 terminals), snap & raise atomically!
    if (plan.active_composite_id.has_value()) {
        if (auto* cg = spaces_.FindCompositeByIdAnywhereMut(*plan.active_composite_id); cg != nullptr) {
            platform::WindowTracker::ApplyCompositeGroupAtomic(*cg, 10.0f, true);
            ScheduleCompositeCalibration();
        }
    }

    // 5. Ensure Windows 11 Start Menu (if woken by Win-key tap) closes with zero SendInput injection!
    if (active_wf_hwnds.empty()) {
        platform::SystemControls::DismissStartMenuZeroInjection(hwnd_);
    } else if (focus_hwnd != nullptr && IsWindow(focus_hwnd)) {
        platform::SystemControls::DismissStartMenuZeroInjection(focus_hwnd);
    }

    // 6. Sync desktop page view, composite WinEvent guard, and isolated Bottom Dock
    SyncPagerWithActiveSpace(false);
    SyncHoverSprings();
    SyncCompositeGuardWatchList();
    SaveLayout();
    bottom_dock_.SetSuppressed(false);
    if (shell_cfg_.enable_bottom_dock) {
        bottom_dock_.RefreshState();
    }
    dirty_ = true;
    (void)RenderDesktop();
}

void DesktopCanvasWindow::CommitOverviewTransition(
    std::size_t origin_space_idx,
    bool space_or_workflow_changed,
    std::uint64_t preferred_focus_wid,
    std::optional<std::uint32_t> activate_composite_id) {
    const std::size_t target_space_idx = spaces_.ActiveSpaceIndex();
    const bool space_changed = (origin_space_idx != target_space_idx);

    const auto live_wins = platform::WindowTracker::EnumerateUserWindows(GetCurrentProcessId());
    std::vector<core::WindowCardEntry> entries;
    entries.reserve(live_wins.size());
    for (const auto& w : live_wins) {
        entries.push_back(w.ToCardEntry());
    }
    (void)spaces_.ReconcileAllWindows(entries);

    if (space_changed && origin_space_idx < spaces_.Count()) {
        std::vector<std::uint64_t> out_ids;
        for (const auto& wf : spaces_.Spaces()[origin_space_idx].workflows.Workflows()) {
            for (std::uint64_t wid : wf.window_ids) out_ids.push_back(wid);
        }
        std::vector<std::uint64_t> in_ids;
        for (const auto& wf : spaces_.ActiveSpace().workflows.Workflows()) {
            for (std::uint64_t wid : wf.window_ids) in_ids.push_back(wid);
        }
        platform::SystemControls::ApplySpaceAudioIsolation(ToHwndList(out_ids), ToHwndList(in_ids));
    }

    const auto& cur_wfs = spaces_.ActiveSpace().workflows;
    const auto& active_wf = cur_wfs.Workflows()[cur_wfs.ActiveIndex()];
    std::unordered_set<std::uint64_t> active_wf_set(active_wf.window_ids.begin(), active_wf.window_ids.end());

    const bool multi_context = (spaces_.Count() >= 2U) || (cur_wfs.Count() >= 2U) || space_or_workflow_changed;

    if (multi_context) {
        std::vector<HWND> active_wf_hwnds;
        std::vector<HWND> inactive_hwnds;
        for (const auto& w : live_wins) {
            const auto wid = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(w.hwnd));
            if (active_wf_set.contains(wid)) {
                active_wf_hwnds.push_back(w.hwnd);
            } else {
                inactive_hwnds.push_back(w.hwnd);
            }
        }

        std::vector<HWND> active_space_all_hwnds;
        std::vector<HWND> other_spaces_hwnds;
        for (std::size_t si = 0; si < spaces_.Count(); ++si) {
            for (const auto& wf : spaces_.Spaces()[si].workflows.Workflows()) {
                for (std::uint64_t wid : wf.window_ids) {
                    HWND h = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(wid));
                    if (h == nullptr || !IsWindow(h)) continue;
                    if (si == target_space_idx) {
                        active_space_all_hwnds.push_back(h);
                    } else {
                        other_spaces_hwnds.push_back(h);
                    }
                }
            }
        }

        HWND focus_h = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(preferred_focus_wid));
        platform::WindowTracker::ApplySpaceIsolationSwitch(
            active_wf_hwnds,
            inactive_hwnds,
            active_space_all_hwnds,
            other_spaces_hwnds,
            focus_h,
            /*instant_no_animation=*/space_changed);
    } else if (preferred_focus_wid != 0) {
        HWND focus_h = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(preferred_focus_wid));
        platform::WindowTracker::ActivateWindow(focus_h);
    }

    // If user clicked a Composite Spec Card (or switched to a workflow containing composites), snap & bring all panes up!
    if (activate_composite_id.has_value()) {
        if (auto* cg = spaces_.FindCompositeByIdAnywhereMut(*activate_composite_id); cg != nullptr) {
            platform::WindowTracker::ApplyCompositeGroupAtomic(*cg, 10.0f, true);
            ScheduleCompositeCalibration();
        }
    } else if (space_or_workflow_changed && !active_wf.composites.empty()) {
        auto& wf_mut = spaces_.ActiveSpace().workflows.Workflows()[spaces_.ActiveSpace().workflows.ActiveIndex()];
        for (auto& cg : wf_mut.composites) {
            platform::WindowTracker::ApplyCompositeGroupAtomic(cg, 10.0f, preferred_focus_wid == 0);
        }
        ScheduleCompositeCalibration();
    }

    SyncPagerWithActiveSpace(false);
    SyncHoverSprings();
    SyncCompositeGuardWatchList();
    SaveLayout();
    bottom_dock_.SetSuppressed(false);
    if (shell_cfg_.enable_bottom_dock) {
        bottom_dock_.RefreshState();
    }
    dirty_ = true;
    if (peek_mode_active_) {
        (void)RenderDesktop();
    }
}

void DesktopCanvasWindow::SyncPagerWithActiveSpace(bool animate) noexcept {
    auto& sp = spaces_.ActiveSpace();
    sp.EnsureValidPages();
    swipe_pager_.SetPageCount(sp.pages.size());
    swipe_pager_.JumpToPage(sp.active_page, animate);
}

void DesktopCanvasWindow::SyncCompositeGuardWatchList() {
    std::vector<HWND> watched;
    for (const auto& sp : spaces_.Spaces()) {
        for (const auto& wf : sp.workflows.Workflows()) {
            for (const auto& cg : wf.composites) {
                for (const auto& pane : cg.panes) {
                    HWND h = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(pane.native_id));
                    if (h != nullptr && IsWindow(h)) {
                        watched.push_back(h);
                    }
                }
            }
        }
    }
    platform::WinEventCompositeGuard::SetWatchedHwnds(watched);
}

void DesktopCanvasWindow::ScheduleCompositeCalibration() noexcept {
    if (hwnd_ == nullptr) return;
    if (SetTimer(hwnd_, kTimerCalibrateComposites, 75, nullptr) != 0) {
        calibrate_timer_active_ = true;
    }
}

void DesktopCanvasWindow::ScheduleCompositeVerification() noexcept {
    if (hwnd_ == nullptr) return;
    if (SetTimer(hwnd_, kTimerVerifyComposites, 55, nullptr) != 0) {
        verify_timer_active_ = true;
    }
}

void DesktopCanvasWindow::CalibrateActiveCompositesNow() noexcept {
    auto& cur_wfs = spaces_.ActiveSpace().workflows;
    auto& wf = cur_wfs.Workflows()[cur_wfs.ActiveIndex()];
    for (auto& cg : wf.composites) {
        platform::WindowTracker::CalibrateCompositeGroupBounds(cg);
    }
}

void DesktopCanvasWindow::HandleCompositeWindowDestroyed(HWND destroyed_hwnd) {
    if (destroyed_hwnd == nullptr) return;
    const auto wid = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(destroyed_hwnd));

    bool any_changed = false;
    for (std::size_t si = 0; si < spaces_.Count(); ++si) {
        auto& wfs = spaces_.Spaces()[si].workflows;
        std::uint32_t affected_cid = 0;
        const auto outcome = wfs.HandleWindowSpecViolation(wid, &affected_cid);
        wfs.DetachWindowCompletely(wid);
        if (outcome != core::CompositeDemoteOutcome::Unchanged) {
            any_changed = true;
            if (outcome == core::CompositeDemoteOutcome::DowngradedKeepComposite &&
                si == spaces_.ActiveSpaceIndex() &&
                !window_ribbon_.IsVisible()) {
                if (auto* cg = wfs.FindCompositeByIdMut(affected_cid); cg != nullptr) {
                    platform::WindowTracker::ApplyCompositeGroupAtomic(*cg, 10.0f, false);
                    ScheduleCompositeCalibration();
                }
            }
        }
    }

    if (any_changed) {
        SyncCompositeGuardWatchList();
        if (window_ribbon_.IsVisible()) {
            window_ribbon_.NotifyExternalCompositeChange();
        }
    }
}

void DesktopCanvasWindow::VerifyActiveCompositesNow() {
    if (window_ribbon_.IsVisible() || platform::ScopedProgrammaticWindowOp::IsSuppressedNow()) {
        return;
    }

    auto& cur_wfs = spaces_.ActiveSpace().workflows;
    if (cur_wfs.Count() == 0) return;
    auto& wf = cur_wfs.Workflows()[cur_wfs.ActiveIndex()];
    if (wf.composites.empty()) return;

    const core::PxRect cur_work = platform::DesktopHost::GetPrimaryWorkAreaPx();
    std::vector<std::uint64_t> violating_ids;

    for (auto& cg : wf.composites) {
        // If monitor work-area changed (e.g. DPI / resolution / taskbar toggle), re-snap instead of dissolving!
        if (cg.work_area_snapshot_px.width > 0 && cg.work_area_snapshot_px != cur_work) {
            platform::WindowTracker::ApplyCompositeGroupAtomic(cg, 10.0f, false);
            ScheduleCompositeCalibration();
            continue;
        }

        for (const auto& pane : cg.panes) {
            HWND h = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(pane.native_id));
            if (h == nullptr || !IsWindow(h) || IsIconic(h) || IsZoomed(h)) {
                violating_ids.push_back(pane.native_id);
                continue;
            }
            const core::PxRect live_vis = platform::WindowTracker::GetWindowVisualBoundsPx(h);
            if (!core::CompositeLayoutEngine::SatisfiesPaneSpec(pane, live_vis)) {
                violating_ids.push_back(pane.native_id);
            }
        }
    }

    if (violating_ids.empty()) {
        return;
    }

    for (std::uint64_t vid : violating_ids) {
        std::uint32_t affected_cid = 0;
        const auto outcome = cur_wfs.HandleWindowSpecViolation(vid, &affected_cid);
        if (!IsWindow(reinterpret_cast<HWND>(static_cast<std::uintptr_t>(vid)))) {
            cur_wfs.DetachWindowCompletely(vid);
        }
        if (outcome == core::CompositeDemoteOutcome::DowngradedKeepComposite) {
            if (auto* cg = cur_wfs.FindCompositeByIdMut(affected_cid); cg != nullptr) {
                platform::WindowTracker::ApplyCompositeGroupAtomic(*cg, 10.0f, false);
                ScheduleCompositeCalibration();
            }
        }
    }

    SyncCompositeGuardWatchList();
}

void DesktopCanvasWindow::ApplyDraggedItemEdgePageFlip(core::EdgeFlipAction flip_action) {
    if (!internal_drag_.has_value() || !internal_drag_->active) {
        return;
    }
    if (flip_action == core::EdgeFlipAction::None) {
        return;
    }

    auto& sp = spaces_.ActiveSpace();
    const std::size_t prev_page = sp.active_page;
    std::size_t target_page = prev_page;

    if (flip_action == core::EdgeFlipAction::RequestCreateNextPage) {
        target_page = spaces_.AddPageToActiveSpace();
        swipe_pager_.SetPageCount(sp.pages.size());
        swipe_pager_.JumpToPage(target_page, true);
    } else {
        target_page = swipe_pager_.ActivePage();
    }

    if (target_page == prev_page || target_page >= sp.pages.size() || prev_page >= sp.pages.size()) {
        return;
    }

    const core::GridCell bounds = CurrentMaxGridBounds();
    const core::GridCell pref = layout_engine_.PointToGridCell(internal_drag_->current_dip);

    if (internal_drag_->source.kind == core::DesktopHitKind::Standalone) {
        if (spaces_.MoveStandaloneToPage(
                prev_page,
                internal_drag_->source.index,
                target_page,
                pref,
                layout_engine_,
                bounds)) {
            sp.active_page = target_page;
            internal_drag_->source.index = sp.pages[target_page].standalone_items.size() - 1U;
            SyncHoverSprings();
            SaveLayout();
        }
    } else if (internal_drag_->source.kind == core::DesktopHitKind::Deck) {
        if (spaces_.MoveDeckToPage(
                prev_page,
                internal_drag_->source.index,
                target_page,
                pref,
                layout_engine_,
                bounds)) {
            sp.active_page = target_page;
            internal_drag_->source.index = sp.pages[target_page].decks.size() - 1U;
            SyncHoverSprings();
            SaveLayout();
        }
    }
    dirty_ = true;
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

    auto tf_hud = gfx_.CreateTextFormat(L"Consolas", 12.0f, DWRITE_FONT_WEIGHT_NORMAL);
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
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.34f), &dot_inactive_brush_);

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

std::string DesktopCanvasWindow::SpacesFilePathUtf8() const {
    return platform::ShellScanner::GetAppDataDirUtf8() + "\\spaces.json";
}

std::string DesktopCanvasWindow::SpaceTargetDirUtf8(std::size_t space_idx) const {
    if (space_idx >= spaces_.Count()) {
        return {};
    }
    const auto& sp = spaces_.Spaces()[space_idx];
    if (sp.IsPrimarySystemDesktop()) {
        return {};
    }
    return platform::ShellScanner::GetIsolatedSpaceDesktopDirUtf8(sp.storage_key_utf8);
}

std::string DesktopCanvasWindow::ActiveSpaceTargetDirUtf8() const {
    return SpaceTargetDirUtf8(spaces_.ActiveSpaceIndex());
}

void DesktopCanvasWindow::DestroyConfirmedSpace(std::size_t space_idx) {
    if (spaces_.Count() <= 1U || space_idx >= spaces_.Count()) {
        return;
    }

    if (space_idx == spaces_.ActiveSpaceIndex()) {
        FinishInlineDeckRename(false);
        context_menu_.Close();
        popup_.HideImmediate();
    }

    const auto live_wins = platform::WindowTracker::EnumerateUserWindows(GetCurrentProcessId());
    std::vector<core::WindowCardEntry> entries;
    entries.reserve(live_wins.size());
    for (const auto& w : live_wins) {
        entries.push_back(w.ToCardEntry());
    }
    (void)spaces_.ReconcileAllWindows(entries);

    const auto& victim_sp = spaces_.Spaces()[space_idx];
    std::vector<HWND> victim_hwnds;
    for (const auto& wf : victim_sp.workflows.Workflows()) {
        for (std::uint64_t wid : wf.window_ids) {
            HWND h = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(wid));
            if (h != nullptr && IsWindow(h)) {
                victim_hwnds.push_back(h);
            }
        }
    }

    // Restore taskbar visibility & audio before sending WM_CLOSE so no app with unsaved changes gets stuck hidden
    if (!victim_hwnds.empty()) {
        platform::WindowTracker::UnisolateWindows(victim_hwnds);
        platform::SystemControls::ApplySpaceAudioIsolation({}, victim_hwnds);
        for (HWND h : victim_hwnds) {
            platform::WindowTracker::CloseWindowGracefully(h);
        }
    }

    // Clean up isolated disk directory (moves any isolated files safely to Recycle Bin; never touches System Desktop!)
    if (!victim_sp.IsPrimarySystemDesktop()) {
        const std::string iso_dir =
            platform::ShellScanner::GetIsolatedSpaceDesktopDirUtf8(victim_sp.storage_key_utf8);
        if (!iso_dir.empty()) {
            (void)platform::ShellScanner::RecycleDirectoryContentsAndRemove(iso_dir);
        }
    }

    if (!spaces_.RemoveSpace(space_idx)) {
        return;
    }

    platform::WindowTracker::ResetShowDesktopState();
    SyncPagerWithActiveSpace(false);
    SyncHoverSprings();
    SyncCompositeGuardWatchList();
    SaveLayout();
    if (shell_cfg_.enable_bottom_dock && !window_ribbon_.IsVisible()) {
        bottom_dock_.RefreshState();
    }
    dirty_ = true;
    if (peek_mode_active_) {
        (void)RenderDesktop();
    }
}

void DesktopCanvasWindow::SaveLayout() const {
    const std::string spaces_json = spaces_.SerializeJson();
    if (auto st = platform::ShellScanner::AtomicWriteTextFileUtf8(SpacesFilePathUtf8(), spaces_json); !st) {
        core::LogWarn(st.error().Format());
    }
}

void DesktopCanvasWindow::SyncHoverSprings() {
    hover_springs_.resize(
        CurrentWorkspace().decks.size(),
        core::Spring1D(0.0f, {360.0f, 28.0f, 1.0f, 0.002f, 0.002f}));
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
    auto matches_prefix = [&](std::string dir) {
        if (dir.empty()) return false;
        std::string d = core::DockPinStore::NormalizePathKey(dir);
        if (!d.empty() && d.back() != '\\') d.push_back('\\');
        return item_norm.starts_with(d);
    };
    return matches_dir(platform::ShellScanner::GetUserDesktopDirUtf8()) ||
           matches_dir(platform::ShellScanner::GetPublicDesktopDirUtf8()) ||
           matches_prefix(platform::ShellScanner::GetAppDataDirUtf8() + "\\IsolatedSpaces");
}

std::optional<std::size_t> DesktopCanvasWindow::FindFavoritesDeckIndex() const noexcept {
    const auto& ws = CurrentWorkspace();
    for (std::size_t i = 0; i < ws.decks.size(); ++i) {
        if (ws.decks[i].title_utf8 == "常用应用") {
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
        layout_engine_.CreateEmptyDeckAt(CurrentWorkspace(), {0, 0}, "常用应用", CurrentMaxGridBounds());
    SyncHoverSprings();
    SaveLayout();
    dirty_ = true;
    return created;
}

bool DesktopCanvasWindow::IsPathInFavoritesDeck(std::string_view launch_path_utf8) const noexcept {
    if (launch_path_utf8.empty()) return false;
    const auto fav_idx = FindFavoritesDeckIndex();
    const auto& ws = CurrentWorkspace();
    if (!fav_idx.has_value() || *fav_idx >= ws.decks.size()) {
        return false;
    }
    const std::string norm = core::DockPinStore::NormalizePathKey(launch_path_utf8);
    for (const auto& it : ws.decks[*fav_idx].items) {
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
    auto& ws = CurrentWorkspace();
    const std::string norm = core::DockPinStore::NormalizePathKey(launch_path_utf8);

    bool moved = false;
    for (std::size_t i = 0; i < ws.standalone_items.size(); ++i) {
        if (core::DockPinStore::NormalizePathKey(ws.standalone_items[i].item.launch_path_utf8) == norm) {
            moved = layout_engine_.MoveStandaloneIntoDeck(ws, i, fav_idx);
            break;
        }
    }

    if (!moved) {
        for (std::size_t d = 0; d < ws.decks.size(); ++d) {
            if (d == fav_idx) continue;
            auto& items = ws.decks[d].items;
            for (std::size_t k = 0; k < items.size(); ++k) {
                if (core::DockPinStore::NormalizePathKey(items[k].launch_path_utf8) == norm) {
                    core::DeckItem extracted = std::move(items[k]);
                    items.erase(items.begin() + static_cast<std::ptrdiff_t>(k));
                    ws.decks[fav_idx].items.push_back(std::move(extracted));
                    moved = true;
                    break;
                }
            }
            if (moved) break;
        }
    }

    if (!moved) {
        auto item_res = platform::ShellScanner::MakeItemFromPath(launch_path_utf8, ws.next_item_id++);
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
        ws.decks[fav_idx].items.push_back(std::move(*item_res));

        if (!IsPathUnderDesktopDir(launch_path_utf8)) {
            std::erase_if(favorites_extra_, [&](const core::DockPinnedApp& p) {
                return core::DockPinStore::NormalizePathKey(p.launch_path_utf8) == norm;
            });
            favorites_extra_.push_back({norm, clean_label, std::string(launch_path_utf8)});
            SaveFavoritesExtra();
        }
    }

    SaveLayout();
    if (popup_.IsVisible() && popup_.ActiveDeckIndex() < ws.decks.size()) {
        popup_.RefreshDeck(ws.decks[popup_.ActiveDeckIndex()], icons_);
    }
    dirty_ = true;
    (void)RenderDesktop();
}

void DesktopCanvasWindow::RemovePathFromFavoritesDeck(std::string_view launch_path_utf8) {
    if (launch_path_utf8.empty()) return;
    const auto fav_opt = FindFavoritesDeckIndex();
    auto& ws = CurrentWorkspace();
    if (!fav_opt.has_value() || *fav_opt >= ws.decks.size()) {
        return;
    }
    const std::size_t fav_idx = *fav_opt;
    const std::string norm = core::DockPinStore::NormalizePathKey(launch_path_utf8);

    auto& items = ws.decks[fav_idx].items;
    bool changed = false;
    for (std::size_t k = 0; k < items.size();) {
        if (core::DockPinStore::NormalizePathKey(items[k].launch_path_utf8) == norm) {
            if (IsPathUnderDesktopDir(items[k].launch_path_utf8)) {
                const core::GridCell pref{ws.decks[fav_idx].grid_col, ws.decks[fav_idx].grid_row + 2};
                (void)layout_engine_.ExtractItemFromDeckToDesktop(
                    ws, fav_idx, k, pref, CurrentMaxGridBounds());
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
            popup_.RefreshDeck(ws.decks[fav_idx], icons_);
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
    std::string spaces_txt;
    if (auto s = platform::ShellScanner::ReadTextFileUtf8(SpacesFilePathUtf8()); s) {
        spaces_txt = std::move(*s);
    }
    std::string legacy_txt;
    if (spaces_txt.empty()) {
        if (auto l = platform::ShellScanner::ReadTextFileUtf8(LayoutFilePathUtf8()); l) {
            legacy_txt = std::move(*l);
        }
    }

    const auto scan_isolated_fn = [](std::string_view storage_key) {
        const std::string iso_dir = platform::ShellScanner::GetIsolatedSpaceDesktopDirUtf8(storage_key);
        return platform::ShellScanner::ScanIsolatedDirectoryItems(iso_dir);
    };

    if (!spaces_txt.empty() || !legacy_txt.empty()) {
        spaces_.LoadAndReconcileDesktopItems(
            spaces_txt,
            legacy_txt,
            live_items,
            layout_engine_,
            bounds,
            scan_isolated_fn);
    } else {
        for (auto& sp : spaces_.Spaces()) {
            if (sp.IsPrimarySystemDesktop()) {
                sp.pages.clear();
                sp.pages.push_back(
                    platform::ShellScanner::BuildDefaultWorkspace(live_items, layout_engine_, bounds));
                sp.active_page = 0;
                break;
            }
        }
    }

    SyncPagerWithActiveSpace(false);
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

    for (const auto& sp : spaces_.Spaces()) {
        for (const auto& page : sp.pages) {
            for (const auto& deck : page.decks) {
                for (const auto& item : deck.items) load_one(item);
            }
            for (const auto& entry : page.standalone_items) {
                load_one(entry.item);
            }
        }
    }
    dirty_ = true;
}

void DesktopCanvasWindow::StartAsyncIconLoading() {
    struct IconJob {
        std::uint64_t key;
        std::string path;
    };
    std::vector<IconJob> jobs;
    std::unordered_set<std::uint64_t> queued;

    auto enqueue = [&](const core::DeckItem& item) {
        if (!icons_.contains(item.icon_key.Raw()) && queued.insert(item.icon_key.Raw()).second) {
            jobs.push_back({item.icon_key.Raw(), item.launch_path_utf8});
        }
    };
    for (const auto& sp : spaces_.Spaces()) {
        for (const auto& page : sp.pages) {
            for (const auto& deck : page.decks) {
                for (const auto& item : deck.items) enqueue(item);
            }
            for (const auto& entry : page.standalone_items) {
                enqueue(entry.item);
            }
        }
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
        bottom_dock_.IsAnimating() || swipe_pager_.IsAnimating()) {
        return true;
    }
    if (internal_drag_.has_value() && internal_drag_->active) {
        const core::DipSize view_dip = core::ToDip(surface_.SizePx(), surface_.DpiScale());
        if (internal_drag_->current_dip.x <= core::SwipePager::kEdgeZoneWidthDip ||
            internal_drag_->current_dip.x >= view_dip.width - core::SwipePager::kEdgeZoneWidthDip) {
            return true;
        }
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

    if (swipe_pager_.StepAnimation(dt_seconds)) {
        any_active = true;
        desktop_needs_draw = true;
    }

    if (internal_drag_.has_value() && internal_drag_->active) {
        const core::DipSize view_dip = core::ToDip(surface_.SizePx(), surface_.DpiScale());
        const auto flip = swipe_pager_.UpdateIconEdgeDwell(
            internal_drag_->current_dip,
            view_dip.width,
            dt_seconds,
            /*can_create_trailing_page=*/true);
        if (flip != core::EdgeFlipAction::None) {
            ApplyDraggedItemEdgePageFlip(flip);
            any_active = true;
            desktop_needs_draw = true;
        }
    }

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
    auto& ws = CurrentWorkspace();
    if (index >= ws.decks.size()) return;
    const core::DipRect anchor = layout_engine_.ComputeDeckCardRect(ws.decks[index]);
    const core::PxRect work_px = platform::DesktopHost::GetPrimaryWorkAreaPx();
    const core::DipRect work_dip = core::ToDip(work_px, surface_.DpiScale());

    const core::DipRect screen_anchor{
        anchor.x + work_dip.x,
        anchor.y + work_dip.y,
        anchor.width,
        anchor.height,
    };
    popup_.OpenForDeck(index, ws.decks[index], screen_anchor, work_dip, icons_);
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
    auto& ws = CurrentWorkspace();
    const auto target_deck = layout_engine_.HitTestDeck(ws.decks, drop_dip);

    auto imported = platform::ShellScanner::ImportFilesToDesktop(
        files_utf8,
        copy_mode,
        ActiveSpaceTargetDirUtf8());
    if (!imported) {
        core::LogError(imported.error().Format());
        dirty_ = true;
        (void)RenderDesktop();
        return;
    }

    const core::GridCell bounds = CurrentMaxGridBounds();
    for (const auto& path : *imported) {
        if (auto item_res = platform::ShellScanner::MakeItemFromPath(path, ws.next_item_id++); item_res) {
            LoadSingleItemIconAsync(*item_res);
            if (target_deck.has_value() && *target_deck < ws.decks.size()) {
                ws.decks[*target_deck].items.push_back(std::move(*item_res));
            } else {
                layout_engine_.PlaceNewItemAt(ws, std::move(*item_res), target_cell, bounds);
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
    dc->SetTransform(D2D1::Matrix3x2F::Identity());

    const core::DipSize view_dip = core::ToDip(surface_.SizePx(), surface_.DpiScale());
    const auto& active_sp = spaces_.ActiveSpace();
    const std::size_t active_page_idx = active_sp.active_page;
    const auto& cur_ws = CurrentWorkspace();

    auto draw_frosted_rounded_rect = [&](
        D2D1_ROUNDED_RECT rr,
        float world_tx_dip,
        ID2D1Brush* tint_brush,
        ID2D1Brush* border_b,
        float border_w) {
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
                    (rr.rect.left + world_tx_dip) * s * rx,
                    rr.rect.top * s * ry,
                    (rr.rect.right + world_tx_dip) * s * rx,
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
                if (const auto d_hit = layout_engine_.HitTestDeck(cur_ws.decks, dp); d_hit.has_value()) {
                    merge_target_deck = d_hit;
                    drag_badge_text = L"拖入文件夹";
                } else if (internal_dragging) {
                    for (std::size_t i = 0; i < cur_ws.standalone_items.size(); ++i) {
                        if (i == internal_drag_->source.index) continue;
                        if (layout_engine_.ComputeStandaloneRect(cur_ws.standalone_items[i]).Contains(dp)) {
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
                    cur_ws, pref, 1, 1, CurrentMaxGridBounds(), ign);
                snap_slot_rect = layout_engine_.ComputeStandaloneCellRect(free_c);
            }
        } else if (internal_dragging && internal_drag_->source.kind == core::DesktopHitKind::Deck) {
            const core::DipPoint top_left{
                dp.x - internal_drag_->grab_offset_dip.x,
                dp.y - internal_drag_->grab_offset_dip.y,
            };
            const core::GridCell pref = layout_engine_.PointToGridCell(top_left);
            const core::GridCell free_c = layout_engine_.FindNearestFreeCell(
                cur_ws, pref, 2, 2, CurrentMaxGridBounds(), internal_drag_->source);
            core::DipRect r = layout_engine_.ComputeCellSpanRect(free_c.col, free_c.row, 2, 2);
            r.height -= layout_engine_.Config().label_height_dip;
            snap_slot_rect = r;
        }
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
        float world_tx_dip,
        ID2D1Brush* tint_b,
        ID2D1Brush* border_b,
        float border_w,
        float lift) {
        draw_elevated_shadow(card, 24.0f, lift);

        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToD2DRect(card), 24.0f, 24.0f);
        draw_frosted_rounded_rect(rr, world_tx_dip, tint_b, border_b, border_w);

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

    // Render visible pages within the CURRENT IsolatedDesktop (strictly intra-space tablet horizontal paging!)
    const float vis_page = swipe_pager_.VisualPagePosition();
    for (std::size_t pi = 0; pi < active_sp.pages.size(); ++pi) {
        const float page_tx = (static_cast<float>(pi) - vis_page) * view_dip.width;
        if (std::fabs(page_tx) >= view_dip.width + 24.0f) {
            continue;
        }

        const bool is_cur_page = (pi == active_page_idx);
        const auto& page_ws = active_sp.pages[pi];
        dc->SetTransform(D2D1::Matrix3x2F::Translation(page_tx, 0.0f));

        if (is_cur_page && snap_slot_rect.has_value()) {
            const D2D1_ROUNDED_RECT slot_rr = D2D1::RoundedRect(ToD2DRect(*snap_slot_rect), 18.0f, 18.0f);
            dc->FillRoundedRectangle(slot_rr, drop_slot_fill_brush_.Get());
            dc->DrawRoundedRectangle(slot_rr, drop_slot_border_brush_.Get(), 1.6f);
        }

        for (std::size_t i = 0; i < page_ws.decks.size(); ++i) {
            const auto& deck = page_ws.decks[i];
            const bool is_drag_src = is_cur_page && internal_dragging &&
                                     internal_drag_->source.kind == core::DesktopHitKind::Deck &&
                                     internal_drag_->source.index == i;
            const bool is_merge_target = is_cur_page && merge_target_deck.has_value() && *merge_target_deck == i;

            const float hover = (is_cur_page && i < hover_springs_.size())
                ? std::clamp(hover_springs_[i].Value(), 0.0f, 1.0f)
                : 0.0f;
            core::DipRect card = layout_engine_.ComputeDeckCardRect(deck);

            const float inflate = (is_merge_target ? 5.0f : hover * 3.0f);
            card.x -= inflate;
            card.y -= inflate;
            card.width += inflate * 2.0f;
            card.height += inflate * 2.0f;

            if (is_drag_src) {
                const D2D1_ROUNDED_RECT recess_rr = D2D1::RoundedRect(ToD2DRect(card), 24.0f, 24.0f);
                dc->FillRoundedRectangle(recess_rr, drag_recess_brush_.Get());
                dc->DrawRoundedRectangle(recess_rr, card_border_brush_.Get(), 1.0f);
                continue;
            }

            const bool is_renaming = is_cur_page && renaming_deck_idx_.has_value() && *renaming_deck_idx_ == i;
            draw_deck_card_full(
                deck,
                card,
                is_renaming ? core::DipRect{} : layout_engine_.ComputeDeckLabelRect(deck),
                page_tx,
                (hover > 0.35f || is_merge_target) ? card_hover_brush_.Get() : card_bg_brush_.Get(),
                is_merge_target ? drop_slot_border_brush_.Get() : card_border_brush_.Get(),
                is_merge_target ? 2.4f : (1.15f + hover * 0.5f),
                0.0f);
        }

        for (std::size_t i = 0; i < page_ws.standalone_items.size(); ++i) {
            const auto& entry = page_ws.standalone_items[i];
            const bool is_drag_src = is_cur_page && internal_dragging &&
                                     internal_drag_->source.kind == core::DesktopHitKind::Standalone &&
                                     internal_drag_->source.index == i;
            if (is_drag_src) continue;

            const bool hov = is_cur_page && !internal_dragging && !swipe_pager_.IsPanning() &&
                             hovered_hit_.kind == core::DesktopHitKind::Standalone &&
                             hovered_hit_.index == i;
            const bool sel = is_cur_page &&
                             selected_hit_.kind == core::DesktopHitKind::Standalone &&
                             selected_hit_.index == i;
            const bool mrg = is_cur_page && merge_target_standalone.has_value() && *merge_target_standalone == i;
            draw_standalone_tile(entry.item, layout_engine_.ComputeStandaloneRect(entry), hov, sel, mrg, 1.0f);
        }
    }

    dc->SetTransform(D2D1::Matrix3x2F::Identity());

    // Draw iPadOS-style horizontal Page Indicator Dots when current desktop has >= 2 pages (or while swiping)
    if (active_sp.pages.size() >= 2U || std::fabs(vis_page - static_cast<float>(active_page_idx)) > 0.02f) {
        const float bottom_res = shell_cfg_.enable_bottom_dock ? 76.0f : 14.0f;
        const core::PageDotsLayout dots = swipe_pager_.ComputeDotsLayout(view_dip, bottom_res);
        const D2D1_ROUNDED_RECT pill_rr = D2D1::RoundedRect(
            ToD2DRect(dots.pill_rect),
            dots.pill_rect.height * 0.5f,
            dots.pill_rect.height * 0.5f);
        draw_frosted_rounded_rect(pill_rr, 0.0f, hud_bg_brush_.Get(), card_border_brush_.Get(), 0.9f);

        for (std::size_t i = 0; i < dots.dot_visual_rects.size(); ++i) {
            const auto& dr = dots.dot_visual_rects[i];
            const bool active = (i == active_page_idx);
            dc->FillRoundedRectangle(
                D2D1::RoundedRect(ToD2DRect(dr), dr.height * 0.5f, dr.height * 0.5f),
                active ? drop_slot_border_brush_.Get() : dot_inactive_brush_.Get());
        }
    }

    // Lifted & tilted floating card/icon right under the cursor (stays fixed in screen space even across page flips!)
    const float lift = std::clamp(drag_lift_spring_.Value(), 0.0f, 1.15f);
    const float tilt_deg = std::clamp(drag_tilt_spring_.Value(), -8.0f, 8.0f);

    if (internal_dragging) {
        if (internal_drag_->source.kind == core::DesktopHitKind::Standalone &&
            internal_drag_->source.index < cur_ws.standalone_items.size()) {
            const auto& entry = cur_ws.standalone_items[internal_drag_->source.index];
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
            draw_frosted_rounded_rect(D2D1::RoundedRect(ToD2DRect(ghost), 16.0f, 16.0f), 0.0f, card_hover_brush_.Get(), drop_slot_border_brush_.Get(), 1.6f);
            draw_standalone_tile(entry.item, ghost, false, false, false, 0.98f);
            dc->SetTransform(D2D1::Matrix3x2F::Identity());
        } else if (internal_drag_->source.kind == core::DesktopHitKind::Deck &&
                   internal_drag_->source.index < cur_ws.decks.size()) {
            const auto& deck = cur_ws.decks[internal_drag_->source.index];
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
                0.0f,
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
        draw_frosted_rounded_rect(D2D1::RoundedRect(ToD2DRect(ghost), 16.0f, 16.0f), 0.0f, card_hover_brush_.Get(), drop_slot_border_brush_.Get(), 1.6f);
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

    // Optional Debug HUD (F12 or tray to toggle)
    if (show_hud_) {
        const platform::ProcessMemoryStats mem = platform::QueryProcessMemory();
        const PerfTelemetry tel = Telemetry();

        constexpr float kHudW = 390.0f;
        constexpr float kHudH = 112.0f;
        const core::DipRect hud_rc{std::max(16.0f, view_dip.width - kHudW - 24.0f), 20.0f, kHudW, kHudH};
        const D2D1_ROUNDED_RECT hud_rr = D2D1::RoundedRect(ToD2DRect(hud_rc), 14.0f, 14.0f);
        draw_frosted_rounded_rect(hud_rr, 0.0f, hud_bg_brush_.Get(), card_border_brush_.Get(), 1.0f);

        const std::string hud_utf8 = std::format(
            "PeekDeck C++23 | {} | Space {}/{} ({}{})\n"
            "Page {}/{} | RAM {:.1f} MB | Draw {:.2f} ms\n"
            "Decks {} | Standalone {} | Icons {}",
            AttachModeName(tel.attach_mode),
            spaces_.ActiveSpaceIndex() + 1U,
            spaces_.Count(),
            active_sp.name_utf8,
            active_sp.is_safe_target ? " ★" : "",
            active_page_idx + 1U,
            active_sp.pages.size(),
            mem.working_set_mb,
            last_render_ms_,
            cur_ws.decks.size(),
            cur_ws.standalone_items.size(),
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
    const auto& ws = CurrentWorkspace();
    std::size_t total = ws.standalone_items.size();
    for (const auto& d : ws.decks) {
        total += d.items.size();
    }
    return {
        last_render_ms_,
        popup_.LastRenderMs(),
        render_count_,
        ws.decks.size(),
        total,
        icons_.size(),
        desktop_host_.AttachMode(),
        desktop_host_.AreNativeIconsHidden(),
    };
}

void DesktopCanvasWindow::ApplyIconScalePreset(int preset) noexcept {
    icon_size_preset_ = std::clamp(preset, 0, 2);
    core::DesktopGridConfig cfg{};
    if (icon_size_preset_ == 0) {
        cfg.cell_width_dip = 78.0f;
        cfg.cell_height_dip = 82.0f;
        cfg.cell_gap_dip = 12.0f;
    } else if (icon_size_preset_ == 2) {
        cfg.cell_width_dip = 110.0f;
        cfg.cell_height_dip = 114.0f;
        cfg.cell_gap_dip = 20.0f;
    }
    layout_engine_ = core::DesktopLayoutEngine(cfg);
    dirty_ = true;
    (void)RenderDesktop();
}

void DesktopCanvasWindow::SortStandaloneItems(int mode) {
    auto& ws = CurrentWorkspace();
    auto& items = ws.standalone_items;
    std::sort(items.begin(), items.end(), [mode](const core::StandaloneDesktopItem& a, const core::StandaloneDesktopItem& b) {
        if (mode == 1) {
            if (a.item.payload.index() != b.item.payload.index()) {
                return a.item.payload.index() < b.item.payload.index();
            }
        }
        return a.item.display_name_utf8 < b.item.display_name_utf8;
    });

    std::vector<core::DeckItem> extracted;
    extracted.reserve(items.size());
    for (auto& s : items) extracted.push_back(std::move(s.item));
    items.clear();

    const core::GridCell bounds = CurrentMaxGridBounds();
    for (auto& it : extracted) {
        layout_engine_.PlaceNewItemAt(ws, std::move(it), {0, 0}, bounds);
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

    const auto& active_sp = spaces_.ActiveSpace();
    const auto& cur_ws = CurrentWorkspace();
    const bool can_add_page = active_sp.pages.size() < core::SwipePager::kMaxPagesPerDesktop;
    const bool can_del_empty_page =
        active_sp.pages.size() >= 2U && cur_ws.decks.empty() && cur_ws.standalone_items.empty();

    model.items = {
        {kDeskCmdNewPeekDeck, L"\uF12B", "新建 PeekDeck 大文件夹", "", false, false, true, false, {}},
        {kDeskCmdAddPage, L"\uE8A9", "新建当前桌面分页（左右滑屏）", "", false, false, can_add_page, false, {}},
    };
    if (can_del_empty_page) {
        model.items.push_back(
            {kDeskCmdRemoveEmptyPage, L"\uE74D", "删除当前空白分页", "", false, false, true, true, {}});
    }
    model.items.push_back(std::move(new_item));
    model.items.push_back(ContextMenuItem::Separator());
    model.items.push_back(std::move(view_item));
    model.items.push_back(std::move(sort_item));
    model.items.push_back(ContextMenuItem::Separator());
    model.items.push_back({kDeskCmdOpenRibbon, L"\uE8A9", "隔离桌面与工作流总览", "Alt+~", false, false, true, false, {}});
    model.items.push_back({kDeskCmdPanicSwitch, L"\uE945", "紧急切往安全桌面", "Esc×3", false, false, true, false, {}});
    model.items.push_back({kDeskCmdDisplaySettings, L"\uE7F4", "显示设置", "", false, false, true, false, {}});
    model.items.push_back({kDeskCmdPersonalize, L"\uE790", "个性化", "", false, false, true, false, {}});
    model.items.push_back({kDeskCmdToggleNative, L"\uE8AB", "切换到原生桌面", "Ctrl+Alt+D", false, false, true, false, {}});
    model.items.push_back(ContextMenuItem::Separator());
    model.items.push_back({kDeskCmdShowMoreNative, L"\uE712", "显示更多系统选项", "", false, false, true, false, {}});

    const core::GridCell cell = layout_engine_.PointToGridCell(click_dip);
    context_menu_.Open(
        std::move(model),
        {sp.x, sp.y},
        [this, cell, sp](std::uint32_t cmd) {
            const core::GridCell bounds = CurrentMaxGridBounds();
            auto place_created = [&](core::Result<std::string> path_res) {
                if (!path_res) return;
                auto& ws = CurrentWorkspace();
                if (auto item = platform::ShellScanner::MakeItemFromPath(*path_res, ws.next_item_id++); item) {
                    LoadSingleItemIconAsync(*item);
                    layout_engine_.PlaceNewItemAt(ws, std::move(*item), cell, bounds);
                    SaveLayout();
                    dirty_ = true;
                    (void)RenderDesktop();
                }
            };

            const std::string target_dir = ActiveSpaceTargetDirUtf8();
            switch (cmd) {
                case kDeskCmdPaste:
                    if (auto pasted = platform::ShellScanner::PasteClipboardFilesToDesktop(target_dir); pasted) {
                        for (const auto& p : *pasted) {
                            place_created(p);
                        }
                    }
                    break;
                case kDeskCmdNewPeekDeck:
                    layout_engine_.CreateEmptyDeckAt(CurrentWorkspace(), cell, "新建收纳盒", bounds);
                    SyncHoverSprings();
                    SaveLayout();
                    dirty_ = true;
                    (void)RenderDesktop();
                    break;
                case kDeskCmdAddPage: {
                    const std::size_t new_pg = spaces_.AddPageToActiveSpace();
                    spaces_.ActiveSpace().active_page = new_pg;
                    swipe_pager_.SetPageCount(spaces_.ActiveSpace().pages.size());
                    swipe_pager_.JumpToPage(new_pg, true);
                    SyncHoverSprings();
                    SaveLayout();
                    dirty_ = true;
                    (void)RenderDesktop();
                    break;
                }
                case kDeskCmdRemoveEmptyPage: {
                    const std::size_t cur_pg = spaces_.ActiveSpace().active_page;
                    if (spaces_.RemoveEmptyPageFromActiveSpace(cur_pg)) {
                        SyncPagerWithActiveSpace(true);
                        SyncHoverSprings();
                        SaveLayout();
                        dirty_ = true;
                        (void)RenderDesktop();
                    }
                    break;
                }
                case kDeskCmdNewSysFolder:
                    place_created(platform::ShellScanner::CreateNewDesktopFolder("新建文件夹", target_dir));
                    break;
                case kDeskCmdNewTxt:
                    place_created(platform::ShellScanner::CreateNewDesktopFile("新建文本文档", ".txt", target_dir));
                    break;
                case kDeskCmdNewMd:
                    place_created(platform::ShellScanner::CreateNewDesktopFile("新建笔记", ".md", target_dir));
                    break;
                case kDeskCmdNewDocx:
                    place_created(platform::ShellScanner::CreateNewDesktopFile("新建 Word 文档", ".docx", target_dir));
                    break;
                case kDeskCmdNewXlsx:
                    place_created(platform::ShellScanner::CreateNewDesktopFile("新建 Excel 表格", ".xlsx", target_dir));
                    break;
                case kDeskCmdNewPptx:
                    place_created(platform::ShellScanner::CreateNewDesktopFile("新建 PPT 演示", ".pptx", target_dir));
                    break;
                case kDeskCmdNewZip:
                    place_created(platform::ShellScanner::CreateNewDesktopFile("新建压缩文件", ".zip", target_dir));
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
                    (void)platform::ShellScanner::OpenTerminalAtDesktop(target_dir);
                    break;
                case kDeskCmdDisplaySettings:
                    (void)platform::ShellScanner::OpenWindowsSettings("ms-settings:display");
                    break;
                case kDeskCmdPersonalize:
                    (void)platform::ShellScanner::OpenWindowsSettings("ms-settings:personalization");
                    break;
                case kDeskCmdOpenRibbon:
                    window_ribbon_.Toggle();
                    bottom_dock_.SetSuppressed(window_ribbon_.IsVisible());
                    break;
                case kDeskCmdPanicSwitch:
                    TriggerPanicSwitch();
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
    auto& cur_ws = CurrentWorkspace();
    if (standalone_idx >= cur_ws.standalone_items.size()) return;

    const auto item_copy = cur_ws.standalone_items[standalone_idx].item;
    const core::GridCell item_cell{
        cur_ws.standalone_items[standalone_idx].grid_col,
        cur_ws.standalone_items[standalone_idx].grid_row,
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

    if (!cur_ws.decks.empty()) {
        ContextMenuItem move_item{0, L"\uE8F4", "移入大文件夹", "", false, false, true, false, {}};
        for (std::size_t i = 0; i < cur_ws.decks.size() && i < 64; ++i) {
            move_item.submenu.push_back({
                kItemCmdMoveToDeckBase + static_cast<std::uint32_t>(i),
                L"\uE8B7",
                cur_ws.decks[i].title_utf8,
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

    const auto& active_sp = spaces_.ActiveSpace();
    if (active_sp.pages.size() >= 2U) {
        ContextMenuItem page_sub{0, L"\uE8A9", "移至本桌面其他页", "", false, false, true, false, {}};
        for (std::size_t pi = 0; pi < active_sp.pages.size(); ++pi) {
            if (pi == active_sp.active_page) continue;
            page_sub.submenu.push_back({
                kItemCmdMoveToPageBase + static_cast<std::uint32_t>(pi),
                L"\uE7C3",
                std::format("第 {} 页", pi + 1U),
                "",
                false,
                false,
                true,
                false,
                {},
            });
        }
        model.items.push_back(std::move(page_sub));
    }

    if (spaces_.Count() >= 2U) {
        ContextMenuItem space_sub{0, L"\uE7F4", "移至其他隔离桌面", "", false, false, true, false, {}};
        for (std::size_t si = 0; si < spaces_.Count(); ++si) {
            if (si == spaces_.ActiveSpaceIndex()) continue;
            const auto& target_sp = spaces_.Spaces()[si];
            space_sub.submenu.push_back({
                kItemCmdMoveToSpaceBase + static_cast<std::uint32_t>(si),
                target_sp.is_safe_target ? L"\uE735" : L"\uE7F4",
                target_sp.name_utf8 + (target_sp.is_safe_target ? " ★" : ""),
                "",
                false,
                false,
                true,
                false,
                {},
            });
        }
        model.items.push_back(std::move(space_sub));
    }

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
            auto& ws = CurrentWorkspace();
            const core::GridCell bounds = CurrentMaxGridBounds();
            if (cmd == kItemCmdOpen) {
                (void)platform::ShellScanner::LaunchItem(item_copy.launch_path_utf8);
            } else if (cmd == kItemCmdCut) {
                (void)platform::ShellScanner::CopyFileToClipboard(item_copy.launch_path_utf8, true);
            } else if (cmd == kItemCmdCopy) {
                (void)platform::ShellScanner::CopyFileToClipboard(item_copy.launch_path_utf8, false);
            } else if (cmd == kItemCmdCopyPath) {
                (void)platform::ShellScanner::CopyTextToClipboard(item_copy.launch_path_utf8);
            } else if (cmd == kItemCmdDelete) {
                if (standalone_idx < ws.standalone_items.size()) {
                    if (auto res = platform::ShellScanner::DeleteToRecycleBin(item_copy.launch_path_utf8); res) {
                        ws.standalone_items.erase(
                            ws.standalone_items.begin() + static_cast<std::ptrdiff_t>(standalone_idx));
                        SaveLayout();
                        dirty_ = true;
                        (void)RenderDesktop();
                    }
                }
            } else if (cmd == kItemCmdProperties) {
                (void)platform::ShellScanner::ShowProperties(hwnd_, item_copy.launch_path_utf8);
            } else if (cmd == kItemCmdOpenExplorer) {
                const std::string iso_dir = ActiveSpaceTargetDirUtf8();
                if (!iso_dir.empty()) {
                    std::error_code ec;
                    std::filesystem::create_directories(platform::Utf8ToWide(iso_dir), ec);
                    (void)platform::ShellScanner::OpenInExplorer(iso_dir);
                } else {
                    (void)platform::ShellScanner::OpenInExplorer(platform::ShellScanner::GetUserDesktopDirUtf8());
                }
            } else if (cmd == kItemCmdCreateDeckAndMove && standalone_idx < ws.standalone_items.size()) {
                const std::size_t new_deck =
                    layout_engine_.CreateEmptyDeckAt(ws, item_cell, "新建收纳盒", bounds);
                layout_engine_.MoveStandaloneIntoDeck(ws, standalone_idx, new_deck);
                SyncHoverSprings();
                SaveLayout();
                dirty_ = true;
                (void)RenderDesktop();
            } else if (cmd >= kItemCmdMoveToDeckBase &&
                       cmd < kItemCmdMoveToDeckBase + ws.decks.size() &&
                       standalone_idx < ws.standalone_items.size()) {
                const std::size_t target_deck = cmd - kItemCmdMoveToDeckBase;
                layout_engine_.MoveStandaloneIntoDeck(ws, standalone_idx, target_deck);
                SaveLayout();
                dirty_ = true;
                (void)RenderDesktop();
            } else if (cmd >= kItemCmdMoveToPageBase &&
                       cmd < kItemCmdMoveToPageBase + core::SwipePager::kMaxPagesPerDesktop) {
                const std::size_t dst_pg = cmd - kItemCmdMoveToPageBase;
                if (spaces_.MoveStandaloneToPage(
                        spaces_.ActiveSpace().active_page,
                        standalone_idx,
                        dst_pg,
                        item_cell,
                        layout_engine_,
                        bounds)) {
                    SaveLayout();
                    dirty_ = true;
                    (void)RenderDesktop();
                }
            } else if (cmd >= kItemCmdMoveToSpaceBase &&
                       cmd < kItemCmdMoveToSpaceBase + core::SpaceManager::kMaxSpaces) {
                const std::size_t src_sp = spaces_.ActiveSpaceIndex();
                const std::size_t src_pg = spaces_.ActiveSpace().active_page;
                const std::size_t dst_sp = cmd - kItemCmdMoveToSpaceBase;
                if (dst_sp != src_sp && dst_sp < spaces_.Count() && standalone_idx < ws.standalone_items.size()) {
                    auto& item_ref = ws.standalone_items[standalone_idx].item;
                    if (SpaceTargetDirUtf8(src_sp) != SpaceTargetDirUtf8(dst_sp) &&
                        IsPathUnderDesktopDir(item_ref.launch_path_utf8)) {
                        const std::string dst_dir = SpaceTargetDirUtf8(dst_sp);
                        auto moved = platform::ShellScanner::ImportFilesToDesktop(
                            {item_ref.launch_path_utf8}, /*copy_mode=*/false, dst_dir);
                        if (!moved) {
                            moved = platform::ShellScanner::ImportFilesToDesktop(
                                {item_ref.launch_path_utf8}, /*copy_mode=*/true, dst_dir);
                        }
                        if (moved && !moved->empty()) {
                            item_ref.launch_path_utf8 = (*moved)[0];
                        }
                    }
                    if (spaces_.MoveStandaloneToSpace(src_sp, src_pg, standalone_idx, dst_sp, layout_engine_, bounds)) {
                        SaveLayout();
                        dirty_ = true;
                        (void)RenderDesktop();
                    }
                }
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
    auto& cur_ws = CurrentWorkspace();
    if (deck_idx >= cur_ws.decks.size()) return;
    const core::GridCell deck_cell{cur_ws.decks[deck_idx].grid_col, cur_ws.decks[deck_idx].grid_row};

    POINT sp{};
    GetCursorPos(&sp);

    ContextMenuModel model{};
    model.items.push_back({kDeckCmdRename, L"\uE8AC", "改名", "", false, false, true, false, {}});

    const auto& active_sp = spaces_.ActiveSpace();
    if (active_sp.pages.size() >= 2U) {
        ContextMenuItem page_sub{0, L"\uE8A9", "移至本桌面其他页", "", false, false, true, false, {}};
        for (std::size_t pi = 0; pi < active_sp.pages.size(); ++pi) {
            if (pi == active_sp.active_page) continue;
            page_sub.submenu.push_back({
                kDeckCmdMoveToPageBase + static_cast<std::uint32_t>(pi),
                L"\uE7C3",
                std::format("第 {} 页", pi + 1U),
                "",
                false,
                false,
                true,
                false,
                {},
            });
        }
        model.items.push_back(std::move(page_sub));
    }

    if (spaces_.Count() >= 2U) {
        ContextMenuItem space_sub{0, L"\uE7F4", "移至其他隔离桌面", "", false, false, true, false, {}};
        for (std::size_t si = 0; si < spaces_.Count(); ++si) {
            if (si == spaces_.ActiveSpaceIndex()) continue;
            const auto& target_sp = spaces_.Spaces()[si];
            space_sub.submenu.push_back({
                kDeckCmdMoveToSpaceBase + static_cast<std::uint32_t>(si),
                target_sp.is_safe_target ? L"\uE735" : L"\uE7F4",
                target_sp.name_utf8 + (target_sp.is_safe_target ? " ★" : ""),
                "",
                false,
                false,
                true,
                false,
                {},
            });
        }
        model.items.push_back(std::move(space_sub));
    }

    model.items.push_back(ContextMenuItem::Separator());
    model.items.push_back({kDeckCmdDissolve, L"\uE8DE", "解散", "", false, false, true, true, {}});

    context_menu_.Open(
        std::move(model),
        {sp.x, sp.y},
        [this, deck_idx, deck_cell](std::uint32_t cmd) {
            const core::GridCell bounds = CurrentMaxGridBounds();
            if (cmd == kDeckCmdRename) {
                BeginInlineDeckRename(deck_idx);
            } else if (cmd == kDeckCmdDissolve) {
                if (layout_engine_.DissolveDeckToDesktop(CurrentWorkspace(), deck_idx, bounds)) {
                    SyncHoverSprings();
                    SaveLayout();
                    dirty_ = true;
                    (void)RenderDesktop();
                }
            } else if (cmd >= kDeckCmdMoveToPageBase &&
                       cmd < kDeckCmdMoveToPageBase + core::SwipePager::kMaxPagesPerDesktop) {
                const std::size_t dst_pg = cmd - kDeckCmdMoveToPageBase;
                if (spaces_.MoveDeckToPage(
                        spaces_.ActiveSpace().active_page,
                        deck_idx,
                        dst_pg,
                        deck_cell,
                        layout_engine_,
                        bounds)) {
                    SyncHoverSprings();
                    SaveLayout();
                    dirty_ = true;
                    (void)RenderDesktop();
                }
            } else if (cmd >= kDeckCmdMoveToSpaceBase &&
                       cmd < kDeckCmdMoveToSpaceBase + core::SpaceManager::kMaxSpaces) {
                const std::size_t src_sp = spaces_.ActiveSpaceIndex();
                const std::size_t src_pg = spaces_.ActiveSpace().active_page;
                const std::size_t dst_sp = cmd - kDeckCmdMoveToSpaceBase;
                auto& cur = CurrentWorkspace();
                if (dst_sp != src_sp && dst_sp < spaces_.Count() && deck_idx < cur.decks.size()) {
                    if (SpaceTargetDirUtf8(src_sp) != SpaceTargetDirUtf8(dst_sp)) {
                        const std::string dst_dir = SpaceTargetDirUtf8(dst_sp);
                        for (auto& it : cur.decks[deck_idx].items) {
                            if (!IsPathUnderDesktopDir(it.launch_path_utf8)) continue;
                            auto moved = platform::ShellScanner::ImportFilesToDesktop(
                                {it.launch_path_utf8}, /*copy_mode=*/false, dst_dir);
                            if (!moved) {
                                moved = platform::ShellScanner::ImportFilesToDesktop(
                                    {it.launch_path_utf8}, /*copy_mode=*/true, dst_dir);
                            }
                            if (moved && !moved->empty()) {
                                it.launch_path_utf8 = (*moved)[0];
                            }
                        }
                    }
                    if (spaces_.MoveDeckToSpace(src_sp, src_pg, deck_idx, dst_sp, layout_engine_, bounds)) {
                        SyncHoverSprings();
                        SaveLayout();
                        dirty_ = true;
                        (void)RenderDesktop();
                    }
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
    auto& ws = CurrentWorkspace();
    if (deck_idx >= ws.decks.size() || hwnd_ == nullptr) return;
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
    const core::DipRect lbl_dip = layout_engine_.ComputeDeckLabelRect(ws.decks[deck_idx]);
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
    const std::wstring init_txt = platform::Utf8ToWide(ws.decks[deck_idx].title_utf8);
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
    auto& ws = CurrentWorkspace();
    if (commit && renaming_deck_idx_.has_value() && *renaming_deck_idx_ < ws.decks.size() &&
        rename_edit_hwnd_ != nullptr && IsWindow(rename_edit_hwnd_)) {
        wchar_t buf[128]{};
        const int len = GetWindowTextW(rename_edit_hwnd_, buf, static_cast<int>(std::size(buf)));
        std::wstring wnew = len > 0 ? std::wstring(buf, static_cast<std::size_t>(len)) : L"";
        while (!wnew.empty() && (wnew.front() == L' ' || wnew.front() == L'\t')) wnew.erase(wnew.begin());
        while (!wnew.empty() && (wnew.back() == L' ' || wnew.back() == L'\t')) wnew.pop_back();
        if (!wnew.empty()) {
            const std::size_t idx = *renaming_deck_idx_;
            ws.decks[idx].title_utf8 = platform::WideToUtf8(wnew);
            SaveLayout();
            if (popup_.IsVisible()) {
                popup_.RefreshDeck(ws.decks[idx], icons_);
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
    auto& ws = CurrentWorkspace();
    if (deck_idx >= ws.decks.size() || item_idx >= ws.decks[deck_idx].items.size()) {
        popup_.SetContextMenuOpen(false);
        return;
    }

    const core::DeckItem chosen = ws.decks[deck_idx].items[item_idx];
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
            auto& cur = CurrentWorkspace();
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
                        cur,
                        deck_idx,
                        item_idx,
                        layout_engine_.PointToGridCell(dip),
                        CurrentMaxGridBounds())) {
                    SaveLayout();
                    if (popup_.IsVisible() && deck_idx < cur.decks.size()) {
                        popup_.RefreshDeck(cur.decks[deck_idx], icons_);
                    }
                    dirty_ = true;
                    (void)RenderDesktop();
                }
            } else if (cmd == kItemCmdDelete) {
                if (deck_idx < cur.decks.size() && item_idx < cur.decks[deck_idx].items.size()) {
                    if (auto res = platform::ShellScanner::DeleteToRecycleBin(chosen.launch_path_utf8); res) {
                        cur.decks[deck_idx].items.erase(
                            cur.decks[deck_idx].items.begin() + static_cast<std::ptrdiff_t>(item_idx));
                        SaveLayout();
                        if (popup_.IsVisible()) {
                            popup_.RefreshDeck(cur.decks[deck_idx], icons_);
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
            case WM_INPUT:
                if (panic_detector_.OnRawInput(lp, GetTickCount64())) {
                    if (renaming_deck_idx_.has_value() || window_ribbon_.IsRenamingTab()) {
                        break;
                    }
                    // If user is already inside the ★ Safe Target desktop & active study workflow typing `...`,
                    // do not yank focus away from their active study window!
                    const std::size_t safe_idx = spaces_.SafeTargetSpaceIndex();
                    bool already_in_safe_study_window = false;
                    if (peek_mode_active_ && !window_ribbon_.IsVisible() &&
                        spaces_.ActiveSpaceIndex() == safe_idx && safe_idx < spaces_.Count()) {
                        const auto& safe_wfs = spaces_.Spaces()[safe_idx].workflows;
                        const std::size_t cur_wf = safe_wfs.ActiveIndex();
                        bool other_wf_has_composite = false;
                        if (safe_wfs.Workflows()[cur_wf].composites.empty()) {
                            for (std::size_t wi = 0; wi < safe_wfs.Count(); ++wi) {
                                if (!safe_wfs.Workflows()[wi].composites.empty()) {
                                    other_wf_has_composite = true;
                                    break;
                                }
                            }
                        }
                        if (!other_wf_has_composite) {
                            HWND fg = GetForegroundWindow();
                            if (fg != nullptr && IsWindow(fg) && !IsIconic(fg)) {
                                const auto fg_id = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(fg));
                                const auto& wf_ids = safe_wfs.Workflows()[cur_wf].window_ids;
                                if (std::find(wf_ids.begin(), wf_ids.end(), fg_id) != wf_ids.end()) {
                                    already_in_safe_study_window = true;
                                }
                            }
                        }
                    }
                    if (!already_in_safe_study_window) {
                        TriggerPanicSwitch();
                    }
                }
                break;

            case WM_HOTKEY:
                if (wp == kHotKeyToggleDesktop) {
                    ToggleDesktopMode();
                } else if (wp == kHotKeyRibbonAltTilde || wp == kHotKeyRibbonCtrlAltTab) {
                    context_menu_.Close();
                    popup_.HideImmediate();
                    bottom_dock_.HideSystemFlyout();
                    window_ribbon_.Toggle();
                    bottom_dock_.SetSuppressed(window_ribbon_.IsVisible());
                } else if (wp == kHotKeyPanicBackup) {
                    TriggerPanicSwitch();
                }
                return 0;

            case WM_TIMER:
                if (wp == kTimerShellRefresh) {
                    platform::SystemControls::MaintainHiddenTaskbarWorkArea();
                    const bool ribbon_open = window_ribbon_.IsVisible();
                    bottom_dock_.SetSuppressed(ribbon_open);
                    if (!ribbon_open) {
                        const auto live_wins = platform::WindowTracker::EnumerateUserWindows(GetCurrentProcessId());
                        std::vector<core::WindowCardEntry> entries;
                        entries.reserve(live_wins.size());
                        for (const auto& w : live_wins) entries.push_back(w.ToCardEntry());
                        const auto downgraded = spaces_.ReconcileAllWindows(entries);
                        for (std::uint32_t cid : downgraded) {
                            if (auto* cg = spaces_.FindCompositeByIdAnywhereMut(cid); cg != nullptr) {
                                platform::WindowTracker::ApplyCompositeGroupAtomic(*cg, 10.0f, false);
                                ScheduleCompositeCalibration();
                            }
                        }
                        SyncCompositeGuardWatchList();
                        if (shell_cfg_.enable_bottom_dock) {
                            bottom_dock_.RefreshState();
                        }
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
                if (wp == kTimerCalibrateComposites) {
                    KillTimer(hwnd_, kTimerCalibrateComposites);
                    calibrate_timer_active_ = false;
                    CalibrateActiveCompositesNow();
                    return 0;
                }
                if (wp == kTimerVerifyComposites) {
                    KillTimer(hwnd_, kTimerVerifyComposites);
                    verify_timer_active_ = false;
                    VerifyActiveCompositesNow();
                    return 0;
                }
                break;

            case kWmCompositeWinEvent:
                if (lp != 0) {
                    HandleCompositeWindowDestroyed(reinterpret_cast<HWND>(wp));
                } else {
                    ScheduleCompositeVerification();
                }
                return 0;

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
                    tray_icon_.ShowContextMenu(
                        hwnd_,
                        peek_mode_active_,
                        show_hud_,
                        platform::SystemControls::IsRunningAsAdministrator(),
                        shell_cfg_);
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
                    case platform::kTrayCmdPanicSwitchNow:
                        TriggerPanicSwitch();
                        return 0;
                    case platform::kTrayCmdRelaunchAdmin:
                        (void)platform::SystemControls::RelaunchAsAdministrator(hwnd_);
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
                if (wp == VK_LEFT && spaces_.ActiveSpace().active_page > 0U) {
                    const std::size_t prev = spaces_.ActiveSpace().active_page - 1U;
                    spaces_.ActiveSpace().active_page = prev;
                    swipe_pager_.JumpToPage(prev, true);
                    SyncHoverSprings();
                    SaveLayout();
                    dirty_ = true;
                    (void)RenderDesktop();
                    return 0;
                }
                if (wp == VK_RIGHT && spaces_.ActiveSpace().active_page + 1U < spaces_.ActiveSpace().pages.size()) {
                    const std::size_t next = spaces_.ActiveSpace().active_page + 1U;
                    spaces_.ActiveSpace().active_page = next;
                    swipe_pager_.JumpToPage(next, true);
                    SyncHoverSprings();
                    SaveLayout();
                    dirty_ = true;
                    (void)RenderDesktop();
                    return 0;
                }
                break;

            case WM_MOUSEHWHEEL: {
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                if (swipe_pager_.OnHorizontalWheel(delta, GetTickCount64())) {
                    if (popup_.IsVisible()) popup_.CloseAnimated();
                    spaces_.ActiveSpace().active_page = swipe_pager_.ActivePage();
                    SyncHoverSprings();
                    SaveLayout();
                    dirty_ = true;
                    (void)RenderDesktop();
                }
                return 0;
            }

            case WM_MOUSEWHEEL: {
                if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) {
                    const int delta = -GET_WHEEL_DELTA_WPARAM(wp);
                    if (swipe_pager_.OnHorizontalWheel(delta, GetTickCount64())) {
                        if (popup_.IsVisible()) popup_.CloseAnimated();
                        spaces_.ActiveSpace().active_page = swipe_pager_.ActivePage();
                        SyncHoverSprings();
                        SaveLayout();
                        dirty_ = true;
                        (void)RenderDesktop();
                    }
                    return 0;
                }
                break;
            }

            case WM_POINTERDOWN: {
                POINTER_INFO pi{};
                if (GetPointerInfo(GET_POINTERID_WPARAM(wp), &pi) && pi.pointerType == PT_TOUCH) {
                    POINT client_pt = pi.ptPixelLocation;
                    ScreenToClient(hwnd_, &client_pt);
                    const core::DipPoint pt = core::ToDip(core::PxPoint{client_pt.x, client_pt.y}, surface_.DpiScale());
                    if (layout_engine_.HitTestWorkspace(CurrentWorkspace(), pt).kind == core::DesktopHitKind::None) {
                        if (popup_.IsVisible()) popup_.CloseAnimated();
                        swipe_pager_.BeginPointer(pt, MonotonicSeconds());
                        return 0;
                    }
                }
                break;
            }

            case WM_POINTERUPDATE: {
                if (swipe_pager_.IsPointerTracking()) {
                    POINTER_INFO pi{};
                    if (GetPointerInfo(GET_POINTERID_WPARAM(wp), &pi) && pi.pointerType == PT_TOUCH) {
                        POINT client_pt = pi.ptPixelLocation;
                        ScreenToClient(hwnd_, &client_pt);
                        const core::DipPoint pt = core::ToDip(core::PxPoint{client_pt.x, client_pt.y}, surface_.DpiScale());
                        const core::DipSize view_dip = core::ToDip(surface_.SizePx(), surface_.DpiScale());
                        if (swipe_pager_.UpdatePointer(pt, view_dip.width, MonotonicSeconds())) {
                            dirty_ = true;
                            (void)RenderDesktop();
                        }
                        return 0;
                    }
                }
                break;
            }

            case WM_POINTERUP: {
                if (swipe_pager_.IsPointerTracking()) {
                    const core::DipSize view_dip = core::ToDip(surface_.SizePx(), surface_.DpiScale());
                    if (swipe_pager_.EndPointer(view_dip.width)) {
                        spaces_.ActiveSpace().active_page = swipe_pager_.ActivePage();
                        SyncHoverSprings();
                        SaveLayout();
                    }
                    dirty_ = true;
                    (void)RenderDesktop();
                    return 0;
                }
                break;
            }

            case WM_LBUTTONDOWN: {
                if (renaming_deck_idx_.has_value()) {
                    FinishInlineDeckRename(true);
                }
                const core::DipPoint pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    surface_.DpiScale());
                const core::DipSize view_dip = core::ToDip(surface_.SizePx(), surface_.DpiScale());

                // Check click on bottom Page Indicator Dots first!
                if (spaces_.ActiveSpace().pages.size() >= 2U) {
                    const float bottom_res = shell_cfg_.enable_bottom_dock ? 76.0f : 14.0f;
                    const core::PageDotsLayout dots = swipe_pager_.ComputeDotsLayout(view_dip, bottom_res);
                    if (const auto dot_idx = core::SwipePager::HitTestDot(dots, pt); dot_idx.has_value()) {
                        if (popup_.IsVisible()) popup_.CloseAnimated();
                        spaces_.ActiveSpace().active_page = *dot_idx;
                        swipe_pager_.JumpToPage(*dot_idx, true);
                        SyncHoverSprings();
                        SaveLayout();
                        dirty_ = true;
                        (void)RenderDesktop();
                        return 0;
                    }
                }

                auto& cur_ws = CurrentWorkspace();
                const core::DesktopHit hit = layout_engine_.HitTestWorkspace(cur_ws, pt);
                selected_hit_ = hit;

                if (hit.kind != core::DesktopHitKind::None) {
                    core::DipRect src_rect = hit.kind == core::DesktopHitKind::Deck
                        ? layout_engine_.ComputeDeckCardRect(cur_ws.decks[hit.index])
                        : layout_engine_.ComputeStandaloneRect(cur_ws.standalone_items[hit.index]);
                    InternalDragState st{};
                    st.source = hit;
                    st.press_dip = pt;
                    st.current_dip = pt;
                    st.prev_dip = pt;
                    st.grab_offset_dip = {pt.x - src_rect.x, pt.y - src_rect.y};
                    st.active = false;
                    internal_drag_ = st;
                    swipe_pager_.ResetEdgeDwell();
                    SetCapture(hwnd_);
                } else {
                    if (popup_.IsVisible()) {
                        popup_.CloseAnimated();
                    }
                    // Blank desktop drag initiates smooth tablet-style horizontal page swipe!
                    swipe_pager_.BeginPointer(pt, MonotonicSeconds());
                    SetCapture(hwnd_);
                }
                dirty_ = true;
                (void)RenderDesktop();
                return 0;
            }

            case WM_LBUTTONDBLCLK: {
                const core::DipPoint pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    surface_.DpiScale());
                const auto& cur_ws = CurrentWorkspace();
                const core::DesktopHit hit = layout_engine_.HitTestWorkspace(cur_ws, pt);
                if (hit.kind == core::DesktopHitKind::Standalone && hit.index < cur_ws.standalone_items.size()) {
                    (void)platform::ShellScanner::LaunchItem(cur_ws.standalone_items[hit.index].item.launch_path_utf8);
                }
                return 0;
            }

            case WM_MOUSEMOVE: {
                const core::DipPoint pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    surface_.DpiScale());

                if (swipe_pager_.IsPointerTracking()) {
                    const core::DipSize view_dip = core::ToDip(surface_.SizePx(), surface_.DpiScale());
                    if (swipe_pager_.UpdatePointer(pt, view_dip.width, MonotonicSeconds())) {
                        SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                        dirty_ = true;
                        (void)RenderDesktop();
                    }
                    return 0;
                }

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

                const core::DesktopHit hit = layout_engine_.HitTestWorkspace(CurrentWorkspace(), pt);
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
                if (!internal_drag_.has_value() && !swipe_pager_.IsPointerTracking() &&
                    hovered_hit_.kind != core::DesktopHitKind::None) {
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

                if (swipe_pager_.IsPointerTracking()) {
                    ReleaseCapture();
                    const core::DipSize view_dip = core::ToDip(surface_.SizePx(), surface_.DpiScale());
                    if (swipe_pager_.EndPointer(view_dip.width)) {
                        spaces_.ActiveSpace().active_page = swipe_pager_.ActivePage();
                        SyncHoverSprings();
                        SaveLayout();
                    }
                    dirty_ = true;
                    (void)RenderDesktop();
                    return 0;
                }

                if (internal_drag_.has_value()) {
                    const InternalDragState drag = *internal_drag_;
                    internal_drag_.reset();
                    swipe_pager_.ResetEdgeDwell();
                    drag_lift_spring_.SnapTo(0.0f);
                    drag_tilt_spring_.SnapTo(0.0f);
                    ReleaseCapture();

                    if (drag.active) {
                        auto& cur_ws = CurrentWorkspace();
                        const core::GridCell bounds = CurrentMaxGridBounds();
                        bool changed = false;
                        if (drag.source.kind == core::DesktopHitKind::Deck &&
                            drag.source.index < cur_ws.decks.size()) {
                            const core::DipPoint top_left{
                                pt.x - drag.grab_offset_dip.x,
                                pt.y - drag.grab_offset_dip.y,
                            };
                            changed = layout_engine_.MoveDeck(
                                cur_ws,
                                drag.source.index,
                                layout_engine_.PointToGridCell(top_left),
                                bounds);
                        } else if (drag.source.kind == core::DesktopHitKind::Standalone &&
                                   drag.source.index < cur_ws.standalone_items.size()) {
                            changed = layout_engine_.DropStandaloneAt(
                                cur_ws,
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
                if (swipe_pager_.IsPointerTracking()) {
                    swipe_pager_.CancelPointer();
                    ReleaseCapture();
                }
                const core::DipPoint pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    surface_.DpiScale());
                const core::DesktopHit hit = layout_engine_.HitTestWorkspace(CurrentWorkspace(), pt);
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
                ScheduleCompositeVerification();
                dirty_ = true;
                (void)RenderDesktop();
                return 0;
            }

            case WM_DPICHANGED: {
                const UINT new_dpi = HIWORD(wp);
                if (new_dpi > 0U) {
                    surface_.SetDpiScale(static_cast<float>(new_dpi) / 96.0f);
                    ScheduleCompositeVerification();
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
                    platform::WindowTracker::RestoreIsolatedWindowsFailSafe();
                    platform::SystemControls::RestoreMutedProcessesFailSafe();
                    platform::DesktopHost::RestoreNativeIconsFailSafe();
                    platform::SystemControls::RestoreNativeTaskbarFailSafe();
                }
                return 0;

            case WM_DESTROY:
                platform::WindowTracker::RestoreIsolatedWindowsFailSafe();
                platform::SystemControls::RestoreMutedProcessesFailSafe();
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
