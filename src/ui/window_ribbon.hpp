#pragma once

#include "core/error.hpp"
#include "core/ribbon_layout.hpp"
#include "core/spring.hpp"
#include "core/types.hpp"
#include "platform/dwm_thumbnail.hpp"
#include "platform/window_tracker.hpp"
#include "render/frosted_surface.hpp"
#include "render/graphics_device.hpp"

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace peek::ui {

class WindowRibbonOverview {
public:
    WindowRibbonOverview() = default;
    ~WindowRibbonOverview();

    WindowRibbonOverview(const WindowRibbonOverview&) = delete;
    WindowRibbonOverview& operator=(const WindowRibbonOverview&) = delete;

    [[nodiscard]] core::Status Create(HINSTANCE instance, render::GraphicsDevice& gfx);

    void Open();
    void Toggle();
    void Close() noexcept;

    bool TickAnimation(float dt_seconds);
    [[nodiscard]] core::Status Render();

    [[nodiscard]] bool IsVisible() const noexcept { return visible_; }
    [[nodiscard]] bool IsAnimating() const noexcept;
    [[nodiscard]] HWND Hwnd() const noexcept { return hwnd_; }
    [[nodiscard]] double LastRenderMs() const noexcept { return last_render_ms_; }

    [[nodiscard]] std::vector<std::string> WorkflowNames() const;
    [[nodiscard]] std::size_t ActiveWorkflowIndex() const noexcept { return workflows_.ActiveIndex(); }
    [[nodiscard]] std::string ActiveWorkflowName() const;
    void SwitchWorkflowExternal(std::size_t wf_idx);
    void AddWorkflowExternal();

private:
    struct LiveWindowSlot {
        platform::TrackedWindow info{};
        platform::DwmThumbnail thumb{};
        core::PxSize source_px{};
        platform::ComPtr<ID2D1Bitmap1> icon_bmp;
    };

    struct WorkflowTabLayout {
        std::size_t workflow_index{0};
        core::DipRect tab_rect{};
        core::DipRect close_rect{};
        bool show_close{false};
    };

    enum class DragAxis : std::uint8_t {
        None = 0,
        HorizontalWindows,
        VerticalWorkflows,
        MoveCardToWorkflow,
    };

    enum class CardDropTargetKind : std::uint8_t {
        None = 0,
        WorkflowIndex,
        CreateNewWorkflow,
    };

    static LRESULT CALLBACK WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept;
    LRESULT HandleMessage(UINT msg, WPARAM wp, LPARAM lp) noexcept;

    [[nodiscard]] core::Status EnsureResources();
    void RefreshWindowList();
    void RebuildFilterAndLayout(bool snap_horizontal_scroll, bool snap_vertical_scroll = false);
    void RecomputeCardGeometries() noexcept;
    void SyncThumbnails() noexcept;
    void HideAllThumbnails() noexcept;

    void SelectWorkflow(std::size_t wf_idx, bool animate_vertical) noexcept;
    void StepWorkflow(int delta) noexcept;
    void AddNewWorkflow();
    void DeleteWorkflow(std::size_t wf_idx);
    void MoveWindowCardToWorkflow(std::size_t entry_idx, std::size_t target_wf_idx);
    void UpdateCardDropTarget(core::DipPoint pt) noexcept;
    [[nodiscard]] core::DipRect DragGhostCardRect() const noexcept;
    [[nodiscard]] core::DipRect DragGhostPreviewRect() const noexcept;
    void CloseAndSyncWorkflowIfChanged() noexcept;

    void SelectSlot(std::size_t slot, bool animate_scroll) noexcept;
    void StepSelection(int delta) noexcept;
    void HandleWheelInput(int delta, bool horizontal) noexcept;
    void ActivateSelectedWindow() noexcept;
    void ActivateEmptyWorkflow(std::size_t wf_idx) noexcept;
    void ExecuteQuickAction(std::size_t card_idx, core::CardQuickAction action);

    void PopBackUtf8Char(std::string& s) noexcept;

    void ComputeTopBarLayout(
        core::DipRect& out_bar,
        std::vector<WorkflowTabLayout>& out_tabs,
        core::DipRect& out_add_btn,
        core::DipRect& out_search_btn,
        core::DipRect& out_mode_btn) const noexcept;
    [[nodiscard]] core::DipRect FilterPillRect() const noexcept;
    [[nodiscard]] core::DipRect FilterClearBtnRect() const noexcept;
    [[nodiscard]] std::optional<std::size_t> HitTestHorizontalDot(core::DipPoint pt) const noexcept;
    [[nodiscard]] std::optional<std::size_t> HitTestVerticalWorkflowDot(core::DipPoint pt) const noexcept;

    HINSTANCE instance_{nullptr};
    render::GraphicsDevice* gfx_{nullptr};
    HWND hwnd_{nullptr};
    render::FrostedGlassWindow surface_;

    // Persistent across Open/Close so user's workflows stay intact!
    core::WorkflowManager workflows_;

    std::vector<LiveWindowSlot> slots_;
    std::vector<core::WindowCardEntry> card_entries_;
    std::vector<std::vector<std::size_t>> wf_filtered_indices_;
    std::vector<core::RibbonCardGeometry> card_geoms_;

    core::OverviewViewMode view_mode_{core::OverviewViewMode::Ribbon};
    std::optional<std::size_t> hovered_card_;
    core::CardQuickAction hovered_action_{core::CardQuickAction::None};
    std::optional<std::size_t> hovered_wf_tab_;
    std::optional<std::size_t> hovered_wf_close_;
    bool hover_add_wf_btn_{false};
    bool hover_search_btn_{false};
    bool hover_mode_btn_{false};
    bool hover_clear_btn_{false};

    bool filter_bar_visible_{false};
    std::string filter_query_utf8_;

    core::Spring1D scroll_spring_{0.0f, {260.0f, 34.0f, 1.0f, 0.002f, 0.002f}};
    core::Spring1D workflow_scroll_spring_{0.0f, {260.0f, 34.0f, 1.0f, 0.002f, 0.002f}};
    core::Spring1D open_spring_{0.0f, {420.0f, 34.0f, 1.0f, 0.002f, 0.002f}};

    int wheel_accum_{0};
    bool wheel_last_axis_vertical_{false};
    std::uint64_t last_wheel_tick_ms_{0};
    std::uint64_t last_step_tick_ms_{0};

    bool pointer_down_{false};
    DragAxis drag_axis_{DragAxis::None};
    core::DipPoint drag_start_dip_{};
    core::DipPoint drag_curr_dip_{};
    float drag_start_scroll_h_{0.0f};
    float drag_start_scroll_v_{0.0f};
    std::optional<std::size_t> drag_card_entry_idx_;
    std::size_t drag_origin_wf_{0};
    CardDropTargetKind drag_drop_kind_{CardDropTargetKind::None};
    std::optional<std::size_t> drag_drop_wf_target_;

    bool visible_{false};
    bool closing_{false};
    bool dirty_{false};
    bool workflow_state_changed_{false};
    bool suppress_deactivate_close_{false};
    double last_render_ms_{0.0};

    platform::ComPtr<IDWriteTextFormat> pill_text_format_;
    platform::ComPtr<IDWriteTextFormat> tab_text_format_;
    platform::ComPtr<IDWriteTextFormat> card_title_format_;
    platform::ComPtr<IDWriteTextFormat> icon_format_;
    platform::ComPtr<IDWriteTextFormat> empty_icon_format_;
    platform::ComPtr<IDWriteTextFormat> empty_format_;

    platform::ComPtr<ID2D1SolidColorBrush> backdrop_tint_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> pill_bg_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> tab_active_bg_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> card_bg_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> preview_bg_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> border_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> focus_border_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> focus_glow_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> hover_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> danger_hover_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> danger_text_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> text_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> muted_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> shadow_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> dot_inactive_brush_;
    platform::ComPtr<ID2D1StrokeStyle> dashed_stroke_;
};

} // namespace peek::ui
