#pragma once

#include "core/composite_group.hpp"
#include "core/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace peek::core {

enum class OverviewViewMode : std::uint8_t {
    Ribbon = 0,
    Grid = 1,
};

enum class CardQuickAction : std::uint8_t {
    None = 0,
    SnapLeft = 1,
    SnapRight = 2,
    ToggleMaximize = 3,
    TogglePin = 4,
    Close = 5,
    MoveUpWorkflow = 6,     // Move card to upper workflow (workflow_index - 1)
    MoveDownWorkflow = 7,   // Move card to lower workflow (workflow_index + 1)
    CycleCompositeSpec = 8, // Toggle 1x2 <-> 2x1 or re-align composite panes
    BreakComposite = 9,     // Dissolve composite page back into standalone windows
};

struct WindowCardEntry {
    std::uint64_t native_id{0};
    std::string title_utf8;
    std::string process_name_utf8;
    bool is_minimized{false};
    bool is_topmost{false};
    bool is_maximized{false};
    bool is_active{false};
    float aspect_ratio{1.6f};
};

struct WorkflowDisplaySlot {
    std::uint32_t composite_id{0};
    CompositeSpecKind composite_spec{CompositeSpecKind::Split1x2};
    std::vector<std::size_t> entry_indices;

    [[nodiscard]] bool IsComposite() const noexcept {
        return composite_id != 0 && entry_indices.size() >= 2U;
    }
};

struct WorkflowGroup {
    std::uint32_t id{1};
    std::string name_utf8;
    std::vector<std::uint64_t> window_ids;
    std::vector<CompositeGroup> composites;
    std::size_t selected_slot{0};
    float scroll_pos{0.0f};
};

class WorkflowManager {
public:
    WorkflowManager();

    // Reconciles windows within this single WorkflowManager.
    // Returns IDs of any CompositeGroups that auto-downgraded (e.g. 4->3 or 3->2) due to closed windows.
    std::vector<std::uint32_t> ReconcileWindows(
        const std::vector<WindowCardEntry>& live_entries,
        bool assign_unowned_windows = true);

    std::size_t AddWorkflow(std::string custom_name_utf8 = {});
    bool RemoveWorkflow(std::size_t workflow_index);
    bool MoveWindowToWorkflow(std::uint64_t native_id, std::size_t target_workflow_index);
    bool MoveCompositeToWorkflow(std::uint32_t composite_id, std::size_t target_workflow_index);
    void DetachWindowCompletely(std::uint64_t native_id, std::vector<std::uint32_t>* out_downgraded = nullptr);

    // Composite Spec Page operations (1x2, 1+2, 2x2)
    std::optional<std::uint32_t> MergeWindowsIntoComposite(
        std::size_t target_workflow_index,
        std::uint64_t anchor_window_id,
        std::uint64_t incoming_window_id);
    bool BreakComposite(std::uint32_t composite_id);
    bool ToggleTwoPaneOrientation(std::uint32_t composite_id);

    // Handles a window violating composite spec (resized/minimized/maximized manually by user):
    // Detaches the violating window (keeping it standalone in the workflow) and auto-downgrades
    // remaining panes (4 -> 3 -> 2 -> dissolve).
    CompositeDemoteOutcome HandleWindowSpecViolation(
        std::uint64_t violating_window_id,
        std::uint32_t* out_affected_composite_id = nullptr);

    [[nodiscard]] const CompositeGroup* FindCompositeForWindow(std::uint64_t native_id) const noexcept;
    [[nodiscard]] CompositeGroup* FindCompositeForWindowMut(std::uint64_t native_id) noexcept;
    [[nodiscard]] const CompositeGroup* FindCompositeById(std::uint32_t composite_id) const noexcept;
    [[nodiscard]] CompositeGroup* FindCompositeByIdMut(std::uint32_t composite_id) noexcept;

    [[nodiscard]] std::vector<std::size_t> FilterWorkflowEntries(
        std::size_t workflow_index,
        const std::vector<WindowCardEntry>& entries,
        std::string_view query_utf8) const;

    // Builds unified display slots where composed windows collapse into a single multi-pane Composite Card!
    [[nodiscard]] std::vector<WorkflowDisplaySlot> BuildDisplaySlots(
        std::size_t workflow_index,
        const std::vector<WindowCardEntry>& entries,
        std::string_view query_utf8) const;

    [[nodiscard]] std::optional<std::size_t> FindWorkflowForWindow(std::uint64_t native_id) const noexcept;
    [[nodiscard]] std::optional<std::size_t> FindWorkflowForComposite(std::uint32_t composite_id) const noexcept;

    [[nodiscard]] std::size_t Count() const noexcept { return workflows_.size(); }
    [[nodiscard]] std::size_t ActiveIndex() const noexcept { return active_index_; }
    void SetActiveIndex(std::size_t idx) noexcept;

    [[nodiscard]] const std::vector<WorkflowGroup>& Workflows() const noexcept { return workflows_; }
    [[nodiscard]] std::vector<WorkflowGroup>& Workflows() noexcept { return workflows_; }

private:
    std::vector<WorkflowGroup> workflows_;
    std::size_t active_index_{0};
    std::uint32_t next_id_{2};
    std::uint32_t next_composite_id_{1};
};

struct RibbonCardGeometry {
    std::size_t workflow_index{0};
    std::size_t entry_index{0};
    std::size_t filtered_slot{0};
    std::uint32_t composite_id{0};
    CompositeSpecKind composite_spec{CompositeSpecKind::Split1x2};
    std::vector<std::size_t> member_entries;
    std::vector<DipRect> sub_preview_rects;
    DipRect card_rect{};
    DipRect header_rect{};
    DipRect preview_rect{};
    // 0..4: SnapL, SnapR, Max, Pin/Spec, Close/Unmerge; 5: MoveUpWorkflow (↑); 6: MoveDownWorkflow (↓)
    std::array<DipRect, 7> action_rects{};
    float focus_weight{0.0f};
    float row_focus_weight{1.0f};
    float opacity{1.0f};
    bool visible{true};

    [[nodiscard]] bool IsComposite() const noexcept {
        return composite_id != 0 && member_entries.size() >= 2U;
    }
};

struct ClippedThumbRects {
    PxRect dest_px{};
    PxRect src_px{};
    bool visible{false};
};

class RibbonLayoutEngine {
public:
    static constexpr float kCardHeaderHeightDip = 42.0f;
    static constexpr float kCardInnerPadDip = 10.0f;
    static constexpr float kRibbonGapDip = 26.0f;
    static constexpr float kActionBtnSizeDip = 26.0f;
    static constexpr float kActionBtnGapDip = 4.0f;

    [[nodiscard]] static std::vector<std::size_t> FilterEntries(
        const std::vector<WindowCardEntry>& entries,
        std::string_view query_utf8);

    [[nodiscard]] static std::vector<RibbonCardGeometry> ComputeRibbonLayout(
        DipSize viewport_dip,
        const std::vector<WindowCardEntry>& entries,
        const std::vector<std::size_t>& filtered_indices,
        float scroll_index,
        bool filter_bar_visible,
        float vertical_row_delta = 0.0f,
        std::size_t workflow_index = 0) noexcept;

    [[nodiscard]] static std::vector<RibbonCardGeometry> ComputeRibbonSlotLayout(
        DipSize viewport_dip,
        const std::vector<WindowCardEntry>& entries,
        const std::vector<WorkflowDisplaySlot>& display_slots,
        float scroll_index,
        bool filter_bar_visible,
        float vertical_row_delta = 0.0f,
        std::size_t workflow_index = 0);

    [[nodiscard]] static std::vector<RibbonCardGeometry> ComputeGridLayout(
        DipSize viewport_dip,
        const std::vector<WindowCardEntry>& entries,
        const std::vector<std::size_t>& filtered_indices,
        bool filter_bar_visible,
        std::size_t workflow_index = 0) noexcept;

    [[nodiscard]] static std::vector<RibbonCardGeometry> ComputeGridSlotLayout(
        DipSize viewport_dip,
        const std::vector<WindowCardEntry>& entries,
        const std::vector<WorkflowDisplaySlot>& display_slots,
        bool filter_bar_visible,
        std::size_t workflow_index = 0);

    [[nodiscard]] static DipRect ComputeEmptyWorkflowCardRect(
        DipSize viewport_dip,
        bool filter_bar_visible,
        float vertical_row_delta) noexcept;

    [[nodiscard]] static ClippedThumbRects ComputeClippedThumbnailRects(
        PxRect preview_px,
        PxSize viewport_px,
        PxSize source_px) noexcept;

    [[nodiscard]] static std::optional<std::size_t> HitTestCard(
        const std::vector<RibbonCardGeometry>& cards,
        DipPoint pt) noexcept;

    [[nodiscard]] static CardQuickAction HitTestQuickAction(
        const RibbonCardGeometry& card,
        DipPoint pt,
        bool include_move_workflow = false) noexcept;

    [[nodiscard]] static float RibbonStepWidthDip(DipSize viewport_dip) noexcept;
    [[nodiscard]] static float RibbonRowStepHeightDip(DipSize viewport_dip, bool filter_bar_visible) noexcept;

private:
    static void PopulateCardSubRects(RibbonCardGeometry& card);
};

} // namespace peek::core
