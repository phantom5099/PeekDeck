#pragma once

#include "core/types.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace peek::core {

enum class CompositeSpecKind : std::uint8_t {
    Split1x2 = 0,         // 2 windows: Left 50% | Right 50%
    Split2x1 = 1,         // 2 windows: Top 50%  / Bottom 50%
    SplitLeft1Right2 = 2, // 3 windows: Left 50% | Top-Right 25% + Bottom-Right 25%
    Grid2x2 = 3,          // 4 windows: 2x2 Quadrant Grid (25% each)
};

enum class CompositeDemoteOutcome : std::uint8_t {
    Unchanged = 0,
    DowngradedKeepComposite, // e.g., 4 -> 3 or 3 -> 2; surviving panes re-snap to smaller spec
    DissolvedToStandalone,   // <= 1 pane left; composite cancelled, survivor stays standalone
};

struct CompositePaneSlot {
    std::uint64_t native_id{0};
    PxRect expected_visual_px{};
    PxRect calibrated_visual_px{};
    bool has_calibrated{false};
};

struct CompositeGroup {
    std::uint32_t id{1};
    CompositeSpecKind spec{CompositeSpecKind::Split1x2};
    std::vector<CompositePaneSlot> panes;
    std::size_t focused_pane{0};
    PxRect work_area_snapshot_px{};

    [[nodiscard]] bool ContainsWindow(std::uint64_t native_id) const noexcept;
};

class CompositeLayoutEngine {
public:
    static constexpr std::size_t kMinCompositePanes = 2;
    static constexpr std::size_t kMaxCompositePanes = 4;
    static constexpr std::int32_t kDefaultSpecTolerancePx = 18;

    [[nodiscard]] static CompositeSpecKind DefaultSpecForCount(std::size_t pane_count) noexcept;
    [[nodiscard]] static std::size_t ExpectedCountForSpec(CompositeSpecKind spec) noexcept;
    [[nodiscard]] static std::string_view SpecBadgeLabel(CompositeSpecKind spec) noexcept;

    // Computes target visual bounds on the monitor work area with razor-sharp uniform aesthetic gaps.
    [[nodiscard]] static std::vector<PxRect> ComputeTargetVisualRects(
        CompositeSpecKind spec,
        PxRect work_area_px,
        std::int32_t gap_px = 10);

    // Computes miniature sub-thumbnail rects inside a WindowRibbon composite hero card.
    [[nodiscard]] static std::vector<DipRect> ComputeCardSubPreviewRects(
        CompositeSpecKind spec,
        DipRect card_preview_dip,
        float inner_gap_dip = 5.0f);

    // Checks whether a pane's live visual bounds still satisfy the composite layout spec.
    [[nodiscard]] static bool SatisfiesPaneSpec(
        const CompositePaneSlot& pane,
        PxRect live_visual_px,
        std::int32_t tolerance_px = kDefaultSpecTolerancePx) noexcept;

    // Removes closed or spec-violating windows from `group` and automatically downgrades
    // 4 -> 3 -> 2 (keeping remaining windows as a valid smaller composite) or dissolves when <= 1 remains.
    [[nodiscard]] static CompositeDemoteOutcome RemoveAndAutoDowngrade(
        CompositeGroup& group,
        const std::vector<std::uint64_t>& invalid_window_ids);
};

} // namespace peek::core
