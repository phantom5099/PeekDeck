#include "core/composite_group.hpp"

#include <algorithm>
#include <cstdlib>

namespace peek::core {

bool CompositeGroup::ContainsWindow(std::uint64_t native_id) const noexcept {
    for (const auto& p : panes) {
        if (p.native_id == native_id) {
            return true;
        }
    }
    return false;
}

CompositeSpecKind CompositeLayoutEngine::DefaultSpecForCount(std::size_t pane_count) noexcept {
    if (pane_count >= 4U) {
        return CompositeSpecKind::Grid2x2;
    }
    if (pane_count == 3U) {
        return CompositeSpecKind::SplitLeft1Right2;
    }
    return CompositeSpecKind::Split1x2;
}

std::size_t CompositeLayoutEngine::ExpectedCountForSpec(CompositeSpecKind spec) noexcept {
    switch (spec) {
        case CompositeSpecKind::Split1x2:
        case CompositeSpecKind::Split2x1:
            return 2U;
        case CompositeSpecKind::SplitLeft1Right2:
            return 3U;
        case CompositeSpecKind::Grid2x2:
            return 4U;
    }
    return 2U;
}

std::string_view CompositeLayoutEngine::SpecBadgeLabel(CompositeSpecKind spec) noexcept {
    switch (spec) {
        case CompositeSpecKind::Split1x2:
            return "1×2 左右合成页";
        case CompositeSpecKind::Split2x1:
            return "2×1 上下合成页";
        case CompositeSpecKind::SplitLeft1Right2:
            return "1+2 三窗合成页";
        case CompositeSpecKind::Grid2x2:
            return "2×2 四宫格合成页";
    }
    return "合成页";
}

std::vector<PxRect> CompositeLayoutEngine::ComputeTargetVisualRects(
    CompositeSpecKind spec,
    PxRect work_area_px,
    std::int32_t gap_px) {
    const std::int32_t g = std::max<std::int32_t>(0, gap_px);
    const std::int32_t x0 = work_area_px.x + g;
    const std::int32_t y0 = work_area_px.y + g;
    const std::int32_t inner_w = std::max<std::int32_t>(80, work_area_px.width - g * 2);
    const std::int32_t inner_h = std::max<std::int32_t>(60, work_area_px.height - g * 2);

    const std::int32_t half_w = std::max<std::int32_t>(40, (inner_w - g) / 2);
    const std::int32_t right_w = std::max<std::int32_t>(40, inner_w - g - half_w);
    const std::int32_t half_h = std::max<std::int32_t>(30, (inner_h - g) / 2);
    const std::int32_t bottom_h = std::max<std::int32_t>(30, inner_h - g - half_h);

    const std::int32_t x_right = x0 + half_w + g;
    const std::int32_t y_bottom = y0 + half_h + g;

    switch (spec) {
        case CompositeSpecKind::Split1x2:
            return {
                PxRect{x0, y0, half_w, inner_h},
                PxRect{x_right, y0, right_w, inner_h},
            };

        case CompositeSpecKind::Split2x1:
            return {
                PxRect{x0, y0, inner_w, half_h},
                PxRect{x0, y_bottom, inner_w, bottom_h},
            };

        case CompositeSpecKind::SplitLeft1Right2:
            return {
                PxRect{x0, y0, half_w, inner_h},
                PxRect{x_right, y0, right_w, half_h},
                PxRect{x_right, y_bottom, right_w, bottom_h},
            };

        case CompositeSpecKind::Grid2x2:
            return {
                PxRect{x0, y0, half_w, half_h},
                PxRect{x_right, y0, right_w, half_h},
                PxRect{x0, y_bottom, half_w, bottom_h},
                PxRect{x_right, y_bottom, right_w, bottom_h},
            };
    }
    return {};
}

std::vector<DipRect> CompositeLayoutEngine::ComputeCardSubPreviewRects(
    CompositeSpecKind spec,
    DipRect box,
    float gap) {
    const float g = std::max(2.0f, gap);
    const float w = std::max(16.0f, box.width);
    const float h = std::max(16.0f, box.height);
    const float half_w = std::max(6.0f, (w - g) * 0.5f);
    const float half_h = std::max(6.0f, (h - g) * 0.5f);
    const float rx = box.x + half_w + g;
    const float by = box.y + half_h + g;

    switch (spec) {
        case CompositeSpecKind::Split1x2:
            return {
                DipRect{box.x, box.y, half_w, h},
                DipRect{rx, box.y, half_w, h},
            };
        case CompositeSpecKind::Split2x1:
            return {
                DipRect{box.x, box.y, w, half_h},
                DipRect{box.x, by, w, half_h},
            };
        case CompositeSpecKind::SplitLeft1Right2:
            return {
                DipRect{box.x, box.y, half_w, h},
                DipRect{rx, box.y, half_w, half_h},
                DipRect{rx, by, half_w, half_h},
            };
        case CompositeSpecKind::Grid2x2:
            return {
                DipRect{box.x, box.y, half_w, half_h},
                DipRect{rx, box.y, half_w, half_h},
                DipRect{box.x, by, half_w, half_h},
                DipRect{rx, by, half_w, half_h},
            };
    }
    return {};
}

bool CompositeLayoutEngine::SatisfiesPaneSpec(
    const CompositePaneSlot& pane,
    PxRect live_visual_px,
    std::int32_t tolerance_px) noexcept {
    const PxRect ref = pane.has_calibrated ? pane.calibrated_visual_px : pane.expected_visual_px;
    if (ref.width <= 0 || ref.height <= 0) {
        return true;
    }
    const std::int32_t tol = std::max<std::int32_t>(4, tolerance_px);
    return std::abs(live_visual_px.x - ref.x) <= tol &&
           std::abs(live_visual_px.y - ref.y) <= tol &&
           std::abs(live_visual_px.width - ref.width) <= tol &&
           std::abs(live_visual_px.height - ref.height) <= tol;
}

CompositeDemoteOutcome CompositeLayoutEngine::RemoveAndAutoDowngrade(
    CompositeGroup& group,
    const std::vector<std::uint64_t>& invalid_window_ids) {
    if (invalid_window_ids.empty()) {
        return CompositeDemoteOutcome::Unchanged;
    }

    const std::size_t before = group.panes.size();
    std::uint64_t prev_focus_id = 0;
    if (group.focused_pane < group.panes.size()) {
        prev_focus_id = group.panes[group.focused_pane].native_id;
    }

    std::erase_if(group.panes, [&](const CompositePaneSlot& slot) {
        return std::find(invalid_window_ids.begin(), invalid_window_ids.end(), slot.native_id) !=
               invalid_window_ids.end();
    });

    if (group.panes.size() == before) {
        return CompositeDemoteOutcome::Unchanged;
    }

    if (group.panes.size() < kMinCompositePanes) {
        group.focused_pane = 0;
        return CompositeDemoteOutcome::DissolvedToStandalone;
    }

    // Automatically step down layout spec (4 -> 3 -> 2) while keeping remaining windows composed!
    group.spec = DefaultSpecForCount(group.panes.size());
    for (auto& p : group.panes) {
        p.has_calibrated = false;
    }

    group.focused_pane = 0;
    for (std::size_t i = 0; i < group.panes.size(); ++i) {
        if (group.panes[i].native_id == prev_focus_id) {
            group.focused_pane = i;
            break;
        }
    }
    return CompositeDemoteOutcome::DowngradedKeepComposite;
}

} // namespace peek::core
