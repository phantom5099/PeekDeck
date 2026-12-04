#pragma once

#include "core/deck_model.hpp"
#include "core/error.hpp"
#include "core/shell_models.hpp"
#include "core/space_manager.hpp"
#include "core/spring.hpp"
#include "core/swipe_pager.hpp"
#include "platform/desktop_host.hpp"
#include "platform/desktop_watcher.hpp"
#include "platform/drop_target.hpp"
#include "platform/panic_raw_input.hpp"
#include "platform/tray_icon.hpp"
#include "platform/win_event_guard.hpp"
#include "render/dcomp_window.hpp"
#include "render/graphics_device.hpp"
#include "ui/bottom_dock.hpp"
#include "ui/context_menu.hpp"
#include "ui/popup_card.hpp"
#include "ui/window_ribbon.hpp"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace peek::ui {

inline constexpr UINT kWmIconsBatchReady = WM_APP + 120;
inline constexpr UINT kWmDesktopFilesChanged = WM_APP + 121;
inline constexpr UINT kWmFinishDeckRename = WM_APP + 122;
inline constexpr UINT kWmCompositeWinEvent = WM_APP + 123;

struct PerfTelemetry {
    double last_desktop_render_ms{0.0};
    double last_popup_render_ms{0.0};
    std::uint64_t desktop_render_count{0};
    std::size_t deck_count{0};
    std::size_t total_items{0};
    std::size_t loaded_icons{0};
    platform::DesktopAttachMode attach_mode{platform::DesktopAttachMode::NotAttached};
    bool native_icons_hidden{false};
};

class DesktopCanvasWindow {
public:
    DesktopCanvasWindow() = default;
    ~DesktopCanvasWindow();

    DesktopCanvasWindow(const DesktopCanvasWindow&) = delete;
    DesktopCanvasWindow& operator=(const DesktopCanvasWindow&) = delete;

    [[nodiscard]] core::Status Initialize(
        HINSTANCE instance,
        bool start_in_peek_mode,
        bool create_tray_icon);

    void SetPeekDesktopActive(bool active) noexcept;
    void ToggleDesktopMode() noexcept { SetPeekDesktopActive(!peek_mode_active_); }
    [[nodiscard]] bool IsPeekDesktopActive() const noexcept { return peek_mode_active_; }

    // Instant <16ms emergency switch to the ★ Safe Target isolated desktop & study workflow
    void TriggerPanicSwitch() noexcept;

    void RescanDesktopAndLoadIcons();
    void LoadIconsSynchronouslyForBench();

    bool TickFrame(float dt_seconds);
    [[nodiscard]] core::Status RenderDesktop();

    void OpenDeckForBench(std::size_t deck_index);
    void ClosePopupImmediate() noexcept { popup_.HideImmediate(); }

    [[nodiscard]] bool IsAnimating() const noexcept;
    [[nodiscard]] HWND Hwnd() const noexcept { return hwnd_; }
    [[nodiscard]] PerfTelemetry Telemetry() const noexcept;
    [[nodiscard]] PopupCardWindow& Popup() noexcept { return popup_; }

private:
    struct PendingIconBitmap {
        std::uint64_t icon_key{0};
        platform::UniqueHbitmap hbitmap;
    };

    struct InternalDragState {
        core::DesktopHit source{};
        core::DipPoint press_dip{};
        core::DipPoint current_dip{};
        core::DipPoint prev_dip{};
        core::DipPoint grab_offset_dip{};
        bool active{false};
    };

    struct PopupOutDragGhost {
        core::DeckItem item{};
        core::DipPoint current_dip{};
        core::DipPoint prev_dip{};
    };

    static LRESULT CALLBACK WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept;
    LRESULT HandleMessage(UINT msg, WPARAM wp, LPARAM lp) noexcept;

    [[nodiscard]] core::DesktopWorkspace& CurrentWorkspace() noexcept {
        return spaces_.ActiveSpace().CurrentPage();
    }
    [[nodiscard]] const core::DesktopWorkspace& CurrentWorkspace() const noexcept {
        return spaces_.ActiveSpace().CurrentPage();
    }

    [[nodiscard]] core::Status EnsureResources();
    [[nodiscard]] core::GridCell CurrentMaxGridBounds() const noexcept;
    [[nodiscard]] std::string LayoutFilePathUtf8() const;
    [[nodiscard]] std::string SpacesFilePathUtf8() const;
    [[nodiscard]] std::string SpaceTargetDirUtf8(std::size_t space_idx) const;
    [[nodiscard]] std::string ActiveSpaceTargetDirUtf8() const;
    void DestroyConfirmedSpace(std::size_t space_idx);
    [[nodiscard]] static double MonotonicSeconds() noexcept;

    void SaveLayout() const;
    void SyncHoverSprings();
    void SyncPagerWithActiveSpace(bool animate) noexcept;
    void SyncCompositeGuardWatchList();
    void ScheduleCompositeCalibration() noexcept;
    void ScheduleCompositeVerification() noexcept;
    void CalibrateActiveCompositesNow() noexcept;
    void VerifyActiveCompositesNow();
    void HandleCompositeWindowDestroyed(HWND destroyed_hwnd);

    void CommitOverviewTransition(
        std::size_t origin_space_idx,
        bool space_or_workflow_changed,
        std::uint64_t preferred_focus_wid,
        std::optional<std::uint32_t> activate_composite_id);

    void ApplyDraggedItemEdgePageFlip(core::EdgeFlipAction flip_action);

    void DrainPendingIcons();
    void StartAsyncIconLoading();
    void StopAsyncIconLoading();
    void LoadSingleItemIconAsync(const core::DeckItem& item);
    void OpenDeckAt(std::size_t index);

    void HandleExternalDragOver(core::PxPoint screen_pt);
    void HandleExternalDragLeave();
    void HandleExternalDrop(std::vector<std::string> files_utf8, core::PxPoint screen_pt, bool copy_mode);

    void ShowBlankDesktopMenu(core::DipPoint click_dip) noexcept;
    void ShowStandaloneContextMenu(std::size_t standalone_idx) noexcept;
    void ShowDeckContextMenu(std::size_t deck_idx) noexcept;
    void BeginInlineDeckRename(std::size_t deck_idx) noexcept;
    void FinishInlineDeckRename(bool commit) noexcept;
    static LRESULT CALLBACK RenameHostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept;
    static LRESULT CALLBACK RenameEditSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept;
    void ShowPopupItemContextMenu(std::size_t deck_idx, std::size_t item_idx, core::PxPoint screen_pt) noexcept;
    void ShowDockItemContextMenu(const DockItemContextInfo& info, core::PxPoint screen_pt) noexcept;
    void ShowBackgroundAppContextMenu(const platform::BackgroundTrayApp& app, core::PxPoint screen_pt) noexcept;
    void ApplyIconScalePreset(int preset) noexcept;
    void SortStandaloneItems(int mode);
    void LoadShellConfig();
    void SaveShellConfig() const;
    void ApplyShellConfig();
    void LoadFavoritesExtra();
    void SaveFavoritesExtra() const;
    [[nodiscard]] std::optional<std::size_t> FindFavoritesDeckIndex() const noexcept;
    [[nodiscard]] std::size_t EnsureFavoritesDeckIndex();
    [[nodiscard]] bool IsPathInFavoritesDeck(std::string_view launch_path_utf8) const noexcept;
    void AddPathToFavoritesDeck(std::string_view launch_path_utf8, std::string_view preferred_label_utf8);
    void RemovePathFromFavoritesDeck(std::string_view launch_path_utf8);
    [[nodiscard]] static bool IsPathUnderDesktopDir(std::string_view launch_path_utf8);

    HINSTANCE instance_{nullptr};
    HWND hwnd_{nullptr};
    UINT taskbar_created_msg_{0};
    bool drop_registered_{false};
    bool hotkey_registered_{false};
    bool ribbon_hotkey_alt_tilde_{false};
    bool ribbon_hotkey_ctrl_alt_tab_{false};
    bool panic_backup_hotkey_registered_{false};
    bool hot_corner_timer_active_{false};
    bool shell_refresh_timer_active_{false};
    bool calibrate_timer_active_{false};
    bool verify_timer_active_{false};
    bool peek_mode_active_{true};
    int icon_size_preset_{1}; // 0=Small, 1=Medium, 2=Large
    core::ShellModulesConfig shell_cfg_{};

    platform::DesktopHost desktop_host_;
    platform::TrayIcon tray_icon_;
    platform::DesktopWatcher watcher_;
    platform::PanicRawInputDetector panic_detector_;
    platform::WinEventCompositeGuard composite_guard_;
    platform::ComPtr<platform::DesktopDropTarget> drop_target_;
    render::GraphicsDevice gfx_;
    render::DCompSurfaceWindow surface_;
    PopupCardWindow popup_;
    FrostedContextMenu context_menu_;
    WindowRibbonOverview window_ribbon_;
    BottomDockBar bottom_dock_;

    core::DesktopLayoutEngine layout_engine_{};
    core::SpaceManager spaces_{};
    core::SwipePager swipe_pager_{};
    std::vector<core::DockPinnedApp> favorites_extra_;
    std::vector<core::Spring1D> hover_springs_;
    IconAtlas icons_;

    core::DesktopHit hovered_hit_{};
    core::DesktopHit selected_hit_{};
    std::optional<InternalDragState> internal_drag_;
    std::optional<PopupOutDragGhost> popup_drag_ghost_;
    std::optional<core::DipPoint> external_drag_dip_;

    // Inline 2x2 FolderDeck rename overlay (full Chinese IME support)
    HWND rename_hwnd_{nullptr};
    HWND rename_edit_hwnd_{nullptr};
    WNDPROC orig_edit_proc_{nullptr};
    HFONT rename_font_{nullptr};
    HBRUSH rename_bg_brush_{nullptr};
    std::optional<std::size_t> renaming_deck_idx_;
    bool closing_rename_{false};

    core::Spring1D drag_lift_spring_{0.0f, {520.0f, 34.0f, 1.0f, 0.002f, 0.002f}};
    core::Spring1D drag_tilt_spring_{0.0f, {300.0f, 24.0f, 1.0f, 0.01f, 0.01f}};

    bool show_hud_{false};
    bool dirty_{true};
    double last_render_ms_{0.0};
    std::uint64_t render_count_{0};

    std::mutex pending_mutex_;
    std::vector<PendingIconBitmap> pending_icons_;
    std::atomic<bool> cancel_icon_loader_{false};
    std::jthread icon_worker_;

    platform::ComPtr<IDWriteTextFormat> folder_title_format_;
    platform::ComPtr<IDWriteTextFormat> standalone_label_format_;
    platform::ComPtr<IDWriteTextFormat> hud_format_;
    platform::ComPtr<IDWriteTextFormat> pill_format_;
    platform::ComPtr<ID2D1Bitmap1> blurred_wallpaper_;
    platform::ComPtr<ID2D1SolidColorBrush> card_bg_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> card_hover_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> card_border_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> drag_shadow_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> drag_recess_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> standalone_hover_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> standalone_select_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> drop_slot_fill_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> drop_slot_border_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> text_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> text_shadow_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> hud_bg_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> hud_accent_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> placeholder_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> dot_inactive_brush_;
};

} // namespace peek::ui
