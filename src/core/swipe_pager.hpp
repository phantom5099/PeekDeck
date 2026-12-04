#pragma once

#include "core/spring.hpp"
#include "core/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace peek::core {

enum class EdgeFlipAction : std::uint8_t {
    None = 0,
    FlippedPrevPage,
    FlippedNextPage,
    RequestCreateNextPage,
};

struct PageDotsLayout {
    DipRect pill_rect{};
    std::vector<DipRect> dot_hit_rects;
    std::vector<DipRect> dot_visual_rects;
};

// Tablet-style horizontal multi-page state machine STRICTLY scoped to a single IsolatedDesktop.
// Never crosses isolated desktop boundaries; applies smooth hyperbolic rubber-banding at [0, page_count - 1].
class SwipePager {
public:
    static constexpr std::size_t kMaxPagesPerDesktop = 8;
    static constexpr float kDragThresholdDip = 8.0f;
    static constexpr float kPageCommitFraction = 0.22f;
    static constexpr float kFlickVelocityDipPerSec = 520.0f;
    static constexpr float kMaxOverscrollPages = 0.28f;
    static constexpr float kEdgeZoneWidthDip = 36.0f;
    static constexpr float kEdgeDwellFlipSec = 0.38f;

    SwipePager() noexcept = default;

    void SetPageCount(std::size_t count) noexcept;
    [[nodiscard]] std::size_t PageCount() const noexcept { return page_count_; }

    [[nodiscard]] std::size_t ActivePage() const noexcept { return active_page_; }
    void JumpToPage(std::size_t page_index, bool animate) noexcept;

    // Blank-canvas pointer / mouse / touch horizontal swipe
    void BeginPointer(DipPoint pt_dip, double timestamp_sec) noexcept;
    // Returns true once horizontal swipe gesture exceeds threshold and captures panning.
    bool UpdatePointer(DipPoint pt_dip, float viewport_width_dip, double timestamp_sec) noexcept;
    // Commits flick / displacement target page and engages spring settle. Returns true if active page changed.
    bool EndPointer(float viewport_width_dip) noexcept;
    void CancelPointer() noexcept;

    // Horizontal mouse wheel / Shift+Wheel / touchpad horizontal scroll
    bool OnHorizontalWheel(int wheel_delta, std::uint64_t now_ms) noexcept;

    // Dragging an icon/deck near left/right screen edges dwells to flip page (or create a new trailing page)
    EdgeFlipAction UpdateIconEdgeDwell(
        DipPoint cursor_dip,
        float viewport_width_dip,
        float dt_seconds,
        bool can_create_trailing_page) noexcept;
    void ResetEdgeDwell() noexcept;

    bool StepAnimation(float dt_seconds) noexcept;

    [[nodiscard]] bool IsPointerTracking() const noexcept { return tracking_; }
    [[nodiscard]] bool IsPanning() const noexcept { return panning_; }
    [[nodiscard]] bool IsAnimating() const noexcept;
    [[nodiscard]] float VisualPagePosition() const noexcept { return page_spring_.Value(); }

    [[nodiscard]] PageDotsLayout ComputeDotsLayout(
        DipSize canvas_dip,
        float bottom_reserved_dip) const;
    [[nodiscard]] static std::optional<std::size_t> HitTestDot(
        const PageDotsLayout& layout,
        DipPoint pt_dip) noexcept;

    [[nodiscard]] static float ApplyRubberBand(
        float raw_page_pos,
        std::size_t page_count) noexcept;

private:
    struct VelocitySample {
        float x_dip{0.0f};
        double time_sec{0.0};
    };

    void PushSample(float x_dip, double time_sec) noexcept;
    [[nodiscard]] float EstimateVelocityDipPerSec() const noexcept;

    std::size_t page_count_{1};
    std::size_t active_page_{0};

    // Critically damped spring (zeta = 1.0) so page snaps cleanly without dizzying bounce
    Spring1D page_spring_{0.0f, {340.0f, 37.0f, 1.0f, 0.0012f, 0.0012f}};

    bool tracking_{false};
    bool panning_{false};
    bool locked_vertical_{false};
    DipPoint start_dip_{};
    DipPoint current_dip_{};
    std::size_t drag_origin_page_{0};

    std::array<VelocitySample, 6> samples_{};
    std::size_t sample_count_{0};

    int wheel_accum_{0};
    std::uint64_t last_wheel_ms_{0};
    std::uint64_t last_wheel_flip_ms_{0};

    int dwell_edge_dir_{0}; // -1 = left edge, +1 = right edge, 0 = none
    float dwell_elapsed_sec_{0.0f};
};

} // namespace peek::core
