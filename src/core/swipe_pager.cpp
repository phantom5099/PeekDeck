#include "core/swipe_pager.hpp"

#include <algorithm>
#include <cmath>

namespace peek::core {

void SwipePager::SetPageCount(std::size_t count) noexcept {
    page_count_ = std::clamp<std::size_t>(count, 1U, kMaxPagesPerDesktop);
    if (active_page_ >= page_count_) {
        active_page_ = page_count_ - 1U;
    }
    if (!panning_) {
        const float clamped_target = std::clamp(
            page_spring_.Target(),
            0.0f,
            static_cast<float>(page_count_ - 1U));
        if (std::fabs(clamped_target - static_cast<float>(active_page_)) > 0.01f) {
            page_spring_.SetTarget(static_cast<float>(active_page_));
        }
    }
}

void SwipePager::JumpToPage(std::size_t page_index, bool animate) noexcept {
    const std::size_t target = std::min(page_index, page_count_ - 1U);
    active_page_ = target;
    tracking_ = false;
    panning_ = false;
    locked_vertical_ = false;
    if (animate) {
        page_spring_.SetTarget(static_cast<float>(target));
    } else {
        page_spring_.SnapTo(static_cast<float>(target));
    }
}

float SwipePager::ApplyRubberBand(float raw_page_pos, std::size_t page_count) noexcept {
    const float max_page = static_cast<float>(page_count > 0 ? page_count - 1U : 0U);
    if (raw_page_pos < 0.0f) {
        const float excess = -raw_page_pos;
        const float damped = (kMaxOverscrollPages * excess) / (excess + 0.55f);
        return -damped;
    }
    if (raw_page_pos > max_page) {
        const float excess = raw_page_pos - max_page;
        const float damped = (kMaxOverscrollPages * excess) / (excess + 0.55f);
        return max_page + damped;
    }
    return raw_page_pos;
}

void SwipePager::PushSample(float x_dip, double time_sec) noexcept {
    if (sample_count_ < samples_.size()) {
        samples_[sample_count_++] = {x_dip, time_sec};
    } else {
        for (std::size_t i = 1; i < samples_.size(); ++i) {
            samples_[i - 1] = samples_[i];
        }
        samples_.back() = {x_dip, time_sec};
    }
}

float SwipePager::EstimateVelocityDipPerSec() const noexcept {
    if (sample_count_ < 2) {
        return 0.0f;
    }
    const VelocitySample& newest = samples_[sample_count_ - 1];
    std::size_t anchor_idx = 0;
    for (std::size_t i = sample_count_ - 1; i > 0; --i) {
        const double dt = newest.time_sec - samples_[i - 1].time_sec;
        anchor_idx = i - 1;
        if (dt >= 0.035 && dt <= 0.12) {
            break;
        }
    }
    const double dt = newest.time_sec - samples_[anchor_idx].time_sec;
    if (dt < 1e-4 || dt > 0.25) {
        return 0.0f;
    }
    return static_cast<float>(static_cast<double>(newest.x_dip - samples_[anchor_idx].x_dip) / dt);
}

void SwipePager::BeginPointer(DipPoint pt_dip, double timestamp_sec) noexcept {
    tracking_ = true;
    panning_ = false;
    locked_vertical_ = false;
    start_dip_ = pt_dip;
    current_dip_ = pt_dip;
    drag_origin_page_ = active_page_;
    sample_count_ = 0;
    PushSample(pt_dip.x, timestamp_sec);
}

bool SwipePager::UpdatePointer(DipPoint pt_dip, float viewport_width_dip, double timestamp_sec) noexcept {
    if (!tracking_ || locked_vertical_) {
        return false;
    }

    current_dip_ = pt_dip;
    PushSample(pt_dip.x, timestamp_sec);

    const float dx = pt_dip.x - start_dip_.x;
    const float dy = pt_dip.y - start_dip_.y;

    if (!panning_) {
        if (std::fabs(dy) > kDragThresholdDip * 1.35f && std::fabs(dy) > std::fabs(dx) * 1.2f) {
            locked_vertical_ = true;
            return false;
        }
        if (std::fabs(dx) < kDragThresholdDip) {
            return false;
        }
        panning_ = true;
        start_dip_.x += (dx > 0.0f ? kDragThresholdDip : -kDragThresholdDip);
    }

    const float safe_w = std::max(240.0f, viewport_width_dip);
    const float eff_dx = pt_dip.x - start_dip_.x;
    const float raw_pos = static_cast<float>(drag_origin_page_) - (eff_dx / safe_w);
    const float banded = ApplyRubberBand(raw_pos, page_count_);
    page_spring_.SnapTo(banded);
    return true;
}

bool SwipePager::EndPointer(float viewport_width_dip) noexcept {
    if (!tracking_) {
        return false;
    }
    const bool was_panning = panning_;
    tracking_ = false;
    panning_ = false;
    locked_vertical_ = false;

    if (!was_panning) {
        page_spring_.SetTarget(static_cast<float>(active_page_));
        return false;
    }

    const float safe_w = std::max(240.0f, viewport_width_dip);
    const float dx = current_dip_.x - start_dip_.x;
    const float delta_pages = -dx / safe_w;
    const float vx = EstimateVelocityDipPerSec();

    int target = static_cast<int>(drag_origin_page_);
    if (std::fabs(vx) >= kFlickVelocityDipPerSec && std::fabs(dx) >= 24.0f) {
        target += (vx < 0.0f) ? 1 : -1;
    } else if (delta_pages >= kPageCommitFraction) {
        target += 1;
    } else if (delta_pages <= -kPageCommitFraction) {
        target -= 1;
    }

    const int max_idx = static_cast<int>(page_count_ - 1U);
    const auto clamped = static_cast<std::size_t>(std::clamp(target, 0, max_idx));
    const bool changed = (clamped != active_page_);
    active_page_ = clamped;

    const float page_vel = std::clamp(-vx / safe_w, -6.0f, 6.0f);
    page_spring_.AddVelocity(page_vel * 0.35f);
    page_spring_.SetTarget(static_cast<float>(active_page_));
    return changed;
}

void SwipePager::CancelPointer() noexcept {
    tracking_ = false;
    panning_ = false;
    locked_vertical_ = false;
    page_spring_.SetTarget(static_cast<float>(active_page_));
}

bool SwipePager::OnHorizontalWheel(int wheel_delta, std::uint64_t now_ms) noexcept {
    if (wheel_delta == 0 || panning_) {
        return false;
    }

    if ((now_ms - last_wheel_ms_) > 260ULL ||
        (wheel_accum_ > 0 && wheel_delta < 0) ||
        (wheel_accum_ < 0 && wheel_delta > 0)) {
        wheel_accum_ = 0;
    }
    last_wheel_ms_ = now_ms;
    wheel_accum_ += wheel_delta;

    const int threshold = (std::abs(wheel_delta) < 120) ? 160 : 120;
    if (std::abs(wheel_accum_) < threshold) {
        return false;
    }
    if ((now_ms - last_wheel_flip_ms_) < 165ULL) {
        wheel_accum_ = std::clamp(wheel_accum_, -threshold, threshold);
        return false;
    }

    const int step = (wheel_accum_ > 0) ? 1 : -1;
    wheel_accum_ = 0;
    last_wheel_flip_ms_ = now_ms;

    const int next = static_cast<int>(active_page_) + step;
    if (next < 0) {
        // Gentle edge nudge feedback without leaving the isolated desktop
        page_spring_.AddVelocity(-1.4f);
        page_spring_.SetTarget(0.0f);
        return true;
    }
    if (next >= static_cast<int>(page_count_)) {
        page_spring_.AddVelocity(1.4f);
        page_spring_.SetTarget(static_cast<float>(page_count_ - 1U));
        return true;
    }

    active_page_ = static_cast<std::size_t>(next);
    page_spring_.SetTarget(static_cast<float>(active_page_));
    return true;
}

EdgeFlipAction SwipePager::UpdateIconEdgeDwell(
    DipPoint cursor_dip,
    float viewport_width_dip,
    float dt_seconds,
    bool can_create_trailing_page) noexcept {
    int dir = 0;
    if (cursor_dip.x <= kEdgeZoneWidthDip) {
        dir = -1;
    } else if (cursor_dip.x >= std::max(kEdgeZoneWidthDip * 2.0f, viewport_width_dip - kEdgeZoneWidthDip)) {
        dir = +1;
    }

    if (dir == 0) {
        dwell_edge_dir_ = 0;
        dwell_elapsed_sec_ = 0.0f;
        return EdgeFlipAction::None;
    }
    if (dir != dwell_edge_dir_) {
        dwell_edge_dir_ = dir;
        dwell_elapsed_sec_ = 0.0f;
    }

    dwell_elapsed_sec_ += std::clamp(dt_seconds, 0.0f, 0.12f);
    if (dwell_elapsed_sec_ < kEdgeDwellFlipSec) {
        return EdgeFlipAction::None;
    }

    // Reset dwell timer so consecutive flips require another clean dwell interval
    dwell_elapsed_sec_ = -0.22f;

    if (dir < 0) {
        if (active_page_ > 0) {
            JumpToPage(active_page_ - 1U, true);
            return EdgeFlipAction::FlippedPrevPage;
        }
        return EdgeFlipAction::None;
    }

    if (active_page_ + 1U < page_count_) {
        JumpToPage(active_page_ + 1U, true);
        return EdgeFlipAction::FlippedNextPage;
    }
    if (can_create_trailing_page && page_count_ < kMaxPagesPerDesktop) {
        return EdgeFlipAction::RequestCreateNextPage;
    }
    return EdgeFlipAction::None;
}

void SwipePager::ResetEdgeDwell() noexcept {
    dwell_edge_dir_ = 0;
    dwell_elapsed_sec_ = 0.0f;
}

bool SwipePager::StepAnimation(float dt_seconds) noexcept {
    if (panning_) {
        return true;
    }
    return page_spring_.Step(dt_seconds);
}

bool SwipePager::IsAnimating() const noexcept {
    return panning_ || !page_spring_.IsSettled();
}

PageDotsLayout SwipePager::ComputeDotsLayout(
    DipSize canvas_dip,
    float bottom_reserved_dip) const {
    PageDotsLayout out{};
    if (page_count_ == 0 || canvas_dip.width <= 1.0f || canvas_dip.height <= 1.0f) {
        return out;
    }

    constexpr float kDotSize = 7.0f;
    constexpr float kActiveWidth = 22.0f;
    constexpr float kDotGap = 8.0f;
    constexpr float kPillPadX = 12.0f;
    constexpr float kPillHeight = 24.0f;

    const float dots_w =
        static_cast<float>(page_count_ - 1U) * (kDotSize + kDotGap) + kActiveWidth;
    const float pill_w = dots_w + kPillPadX * 2.0f;
    const float pill_x = (canvas_dip.width - pill_w) * 0.5f;
    const float pill_y = std::max(16.0f, canvas_dip.height - bottom_reserved_dip - kPillHeight - 10.0f);
    out.pill_rect = {pill_x, pill_y, pill_w, kPillHeight};

    float x = pill_x + kPillPadX;
    const float cy = out.pill_rect.Center().y;
    out.dot_visual_rects.reserve(page_count_);
    out.dot_hit_rects.reserve(page_count_);

    for (std::size_t i = 0; i < page_count_; ++i) {
        const float w = (i == active_page_) ? kActiveWidth : kDotSize;
        out.dot_visual_rects.push_back({x, cy - kDotSize * 0.5f, w, kDotSize});
        out.dot_hit_rects.push_back({x - 4.0f, pill_y, w + 8.0f, kPillHeight});
        x += w + kDotGap;
    }
    return out;
}

std::optional<std::size_t> SwipePager::HitTestDot(
    const PageDotsLayout& layout,
    DipPoint pt_dip) noexcept {
    for (std::size_t i = 0; i < layout.dot_hit_rects.size(); ++i) {
        if (layout.dot_hit_rects[i].Contains(pt_dip)) {
            return i;
        }
    }
    return std::nullopt;
}

} // namespace peek::core
