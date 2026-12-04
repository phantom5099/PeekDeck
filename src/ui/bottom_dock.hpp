#pragma once

#include "core/error.hpp"
#include "core/shell_models.hpp"
#include "core/spring.hpp"
#include "core/types.hpp"
#include "platform/dwm_thumbnail.hpp"
#include "platform/system_controls.hpp"
#include "platform/window_tracker.hpp"
#include "render/frosted_surface.hpp"
#include "render/graphics_device.hpp"

#include <windows.h>

#include <array>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace peek::ui {

struct DockItemContextInfo {
    std::string key_lower;
    std::string label_utf8;
    std::string launch_path_utf8;
    HWND primary_hwnd{nullptr};
    bool is_running{false};
};

struct BottomDockCallbacks {
    std::function<void()> on_open_folder_stack;
    std::function<void()> on_show_desktop;
    std::function<void()> on_toggle_desktop_mode;
    std::function<void(const DockItemContextInfo&, core::PxPoint)> on_request_item_menu;
    std::function<void(const platform::BackgroundTrayApp&, core::PxPoint)> on_request_bg_app_menu;
    std::function<bool(HWND)> is_window_in_active_space;
};

class BottomDockBar {
public:
    BottomDockBar() = default;
    ~BottomDockBar();

    BottomDockBar(const BottomDockBar&) = delete;
    BottomDockBar& operator=(const BottomDockBar&) = delete;

    [[nodiscard]] core::Status Create(
        HINSTANCE instance,
        render::GraphicsDevice& gfx,
        BottomDockCallbacks callbacks);

    void SetEnabled(bool enabled) noexcept;
    void SetSuppressed(bool suppressed) noexcept;
    void SetPeekDesktopActive(bool active) noexcept;
    void SetContextMenuOpen(bool open) noexcept;
    void SetFavoritesPopupOpen(bool open) noexcept;
    void RefreshState();

    // True macOS intelligent auto-hide: hides when any maximized/overlapping window exists,
    // and glides smoothly up the instant cursor touches the bottom screen edge.
    void UpdateAutoDodge(POINT cursor_px);

    void HideSystemFlyout() noexcept;
    bool TickAnimation(float dt_seconds);

    [[nodiscard]] bool IsVisible() const noexcept { return visible_; }
    [[nodiscard]] bool IsAnimating() const noexcept;

private:
    enum class FlyoutMode : std::uint8_t {
        None = 0,
        QuickHub,       // Wi-Fi / Bluetooth / Battery / CPU-RAM / Media / Volume / Brightness / Win+A
        Calendar,       // Interactive Monthly Calendar + Live Seconds Clock + Notifications (Win+N)
        Power,          // Settings / TaskMgr / Snip / Native + Lock / Sleep / Restart / Shutdown
        BackgroundApps, // Liquid Glass background / tray-resident apps panel (open / quit / native ^)
    };

    enum class StatusZone : std::uint8_t {
        None = 0,
        ModeDot,
        TrayOverflow,
        ImeMode,
        ImeLang,
        ClockDate,
        QuickCluster,
        PowerBtn,
    };

    enum class DragSlider : std::uint8_t { None, Volume, Brightness };

    struct DockEntry {
        std::string key_lower;
        std::string label_utf8;
        std::string launch_path_utf8;
        std::vector<HWND> hwnds; // Stable window order (never reshuffled by Z-order!)
        HWND mru_hwnd{nullptr};  // Most recently active window in Z-order
        bool is_active{false};
        platform::ComPtr<ID2D1Bitmap1> icon_bmp;
    };

    static LRESULT CALLBACK DockWndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept;
    static LRESULT CALLBACK StatusWndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept;
    static LRESULT CALLBACK PreviewWndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept;
    static LRESULT CALLBACK SysFlyoutWndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept;

    LRESULT HandleDockMessage(UINT msg, WPARAM wp, LPARAM lp) noexcept;
    LRESULT HandleStatusMessage(UINT msg, WPARAM wp, LPARAM lp) noexcept;
    LRESULT HandlePreviewMessage(UINT msg, WPARAM wp, LPARAM lp) noexcept;
    LRESULT HandleSysFlyoutMessage(UINT msg, WPARAM wp, LPARAM lp) noexcept;

    [[nodiscard]] core::Status EnsureResources();
    void UpdateVisibility() noexcept;
    void RepositionWindows();

    void DrawLiquidGlassCapsule(
        ID2D1DeviceContext* dc,
        bool has_live_blur,
        float w,
        float h,
        float radius) const noexcept;

    void RenderDock();
    void RenderStatus();
    void RefreshInputMethodFast();
    void ShowHoverPreviewFor(std::size_t entry_idx, bool pinned_by_click = false);
    void ReflowAndPositionPreviewStrip();
    void ClosePreviewCardAt(std::size_t card_idx);
    void HideHoverPreview() noexcept;
    void RenderPreview();

    void OpenFlyout(FlyoutMode mode);
    void SetPowerDropdownOpen(bool open);
    void RenderFlyout();
    void RenderQuickHubFlyout(ID2D1DeviceContext* dc, float w, float h);
    void RenderCalendarFlyout(ID2D1DeviceContext* dc, float w, float h);
    void RenderPowerFlyout(ID2D1DeviceContext* dc, float w, float h);
    void RenderBackgroundAppsFlyout(ID2D1DeviceContext* dc, float w, float h);
    void ApplySliderAt(DragSlider slider, float local_x_dip);

    [[nodiscard]] StatusZone HitTestStatusZone(core::DipPoint pt) const noexcept;
    [[nodiscard]] platform::ComPtr<ID2D1Bitmap1> GetOrLoadIcon(
        const std::string& cache_key,
        HWND hwnd,
        const std::string& launch_path);

    HINSTANCE instance_{nullptr};
    render::GraphicsDevice* gfx_{nullptr};
    BottomDockCallbacks callbacks_{};

    HWND dock_hwnd_{nullptr};
    HWND status_hwnd_{nullptr};
    HWND preview_hwnd_{nullptr};
    HWND sys_flyout_hwnd_{nullptr};

    render::FrostedGlassWindow dock_surface_;
    render::FrostedGlassWindow status_surface_;
    render::FrostedGlassWindow preview_surface_;
    render::FrostedGlassWindow sys_flyout_surface_;

    bool enabled_{true};
    bool suppressed_{false};
    bool auto_dodged_{false};
    bool edge_revealed_{false};
    int edge_dwell_ticks_{0};
    int undodge_clear_ticks_{0};
    int hide_grace_ticks_{0};
    bool visible_{false};
    bool peek_desktop_active_{true};
    bool context_menu_open_{false};
    bool favorites_popup_open_{false};

    std::vector<DockEntry> entries_;
    std::vector<core::DockIconSlot> icon_slots_;
    core::DipRect folder_btn_rect_{};
    core::DipSize dock_card_dip_{340.0f, 62.0f};
    core::DipSize status_card_dip_{327.0f, 50.0f};

    // Interactive zones inside Bottom-Right Status Capsule
    core::DipRect st_mode_rect_{};
    core::DipRect st_tray_rect_{};
    core::DipRect st_ime_mode_rect_{};
    core::DipRect st_ime_lang_rect_{};
    core::DipRect st_clock_rect_{};
    core::DipRect st_quick_rect_{};
    core::DipRect st_power_rect_{};
    StatusZone hov_status_zone_{StatusZone::None};

    bool dock_hovering_{false};
    float dock_pointer_x_dip_{0.0f};
    std::optional<std::size_t> hovered_entry_;
    bool hover_folder_btn_{false};
    bool status_hovering_{false};

    // Live DWM multi-window hover preview strip & Windows 11 Aero Peek state
    struct PreviewCardItem {
        HWND hwnd{nullptr};
        std::string title_utf8;
        bool is_active_foreground{false};
        platform::DwmThumbnail thumb;
        core::PxSize source_size_px{};
        core::DipRect card_rect{};
        core::DipRect close_rect{};
        core::DipRect thumb_box_rect{};
        core::DipRect fitted_thumb_rect{};
    };
    bool preview_visible_{false};
    bool preview_pinned_by_click_{false};
    bool preview_prev_mouse_down_{false};
    std::optional<std::size_t> preview_entry_idx_;
    std::vector<PreviewCardItem> preview_items_;
    core::DipSize preview_strip_dip_{252.0f, 170.0f};
    core::DipRect preview_screen_card_dip_{};
    std::optional<std::size_t> hovered_preview_card_;
    bool preview_close_hover_{false};
    HWND pending_peek_hwnd_{nullptr};
    platform::DwmLivePreviewSession live_peek_;

    // Unified Zone-Aware Liquid Glass Flyout (QuickHub / Calendar / Power)
    FlyoutMode flyout_mode_{FlyoutMode::None};
    core::DipSize flyout_size_dip_{336.0f, 320.0f};
    core::DipRect flyout_screen_card_dip_{};
    bool flyout_prev_mouse_down_{false};
    std::uint64_t flyout_opened_tick_{0};
    core::Spring1D flyout_spring_{0.0f, {380.0f, 36.0f, 1.0f, 0.002f, 0.002f}};

    // Power flyout rects & state (5 system rows + merged expandable power dropdown button + 4 power actions)
    std::array<core::DipRect, 5> power_sys_rects_{};
    core::DipRect power_combo_rect_{};
    std::array<core::DipRect, 4> power_drop_rects_{};
    bool power_dropdown_open_{false};
    bool hov_power_combo_{false};
    std::optional<std::size_t> hov_power_btn_;
    std::optional<std::size_t> hov_power_drop_;
    std::optional<std::size_t> armed_danger_btn_;

    // QuickHub flyout rects & state
    std::array<core::DipRect, 4> qh_tile_rects_{}; // Wi-Fi, Bluetooth, Battery, CPU/RAM
    std::array<core::DipRect, 3> qh_media_rects_{}; // Prev, PlayPause, Next
    core::DipRect qh_vol_icon_rect_{};
    core::DipRect qh_vol_track_rect_{};
    core::DipRect qh_bright_track_rect_{};
    core::DipRect qh_native_qs_rect_{};
    core::DipRect qh_all_settings_rect_{};
    std::optional<std::size_t> hov_qh_tile_;
    std::optional<std::size_t> hov_qh_media_;
    bool hov_qh_vol_icon_{false};
    bool hov_qh_native_qs_{false};
    bool hov_qh_all_settings_{false};
    DragSlider active_slider_{DragSlider::None};

    // Calendar flyout state & rects
    int cal_year_{2026};
    int cal_month_{12};
    core::DipRect cal_prev_rect_{};
    core::DipRect cal_next_rect_{};
    core::DipRect cal_today_rect_{};
    core::DipRect cal_notif_rect_{};
    bool hov_cal_prev_{false};
    bool hov_cal_next_{false};
    bool hov_cal_today_{false};
    bool hov_cal_notif_{false};

    // Background / Tray apps flyout state & rects
    struct BgAppRow {
        platform::BackgroundTrayApp app;
        platform::ComPtr<ID2D1Bitmap1> icon_bmp;
        core::DipRect row_rect{};
        core::DipRect close_rect{};
    };
    std::vector<BgAppRow> bg_apps_;
    std::optional<std::size_t> hov_bg_row_;
    std::optional<std::size_t> hov_bg_close_;
    std::optional<std::size_t> armed_bg_kill_;
    core::DipRect bg_native_tray_rect_{};
    core::DipRect bg_settings_rect_{};
    bool hov_bg_native_tray_{false};
    bool hov_bg_settings_{false};

    platform::SystemTelemetrySnapshot telemetry_{};
    platform::MediaSessionSnapshot media_{};
    platform::InputMethodSnapshot ime_snapshot_{};
    int ime_poll_div_{0};
    std::unordered_map<std::string, platform::ComPtr<ID2D1Bitmap1>> icon_cache_;
    core::Spring1D hover_spring_{0.0f, {300.0f, 30.0f, 1.0f, 0.002f, 0.002f}};

    platform::ComPtr<IDWriteTextFormat> icon_format_;
    platform::ComPtr<IDWriteTextFormat> tooltip_format_;
    platform::ComPtr<IDWriteTextFormat> status_ime_format_;
    platform::ComPtr<IDWriteTextFormat> status_time_format_;
    platform::ComPtr<IDWriteTextFormat> status_date_format_;
    platform::ComPtr<IDWriteTextFormat> status_pct_format_;
    platform::ComPtr<IDWriteTextFormat> status_icon_format_;
    platform::ComPtr<IDWriteTextFormat> preview_title_format_;
    platform::ComPtr<IDWriteTextFormat> sys_label_format_;
    platform::ComPtr<IDWriteTextFormat> sys_icon_format_;
    platform::ComPtr<IDWriteTextFormat> flyout_title_format_;
    platform::ComPtr<IDWriteTextFormat> flyout_sub_format_;
    platform::ComPtr<IDWriteTextFormat> cal_clock_format_;
    platform::ComPtr<IDWriteTextFormat> cal_day_format_;
};

} // namespace peek::ui
