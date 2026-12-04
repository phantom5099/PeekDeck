#pragma once

#include <algorithm>
#include <cmath>

namespace peek::core {

struct SpringParams {
    float stiffness{340.0f};
    float damping{28.0f};
    float mass{1.0f};
    float position_epsilon{0.001f};
    float velocity_epsilon{0.001f};
};

class Spring1D {
public:
    constexpr explicit Spring1D(float initial = 0.0f, SpringParams params = {}) noexcept
        : value_(initial), target_(initial), params_(params) {}

    void SetTarget(float target) noexcept {
        target_ = target;
        if (std::abs(target_ - value_) > params_.position_epsilon ||
            std::abs(velocity_) > params_.velocity_epsilon) {
            settled_ = false;
        }
    }

    void SnapTo(float value) noexcept {
        value_ = value;
        target_ = value;
        velocity_ = 0.0f;
        settled_ = true;
    }

    void AddVelocity(float delta_velocity) noexcept {
        velocity_ += delta_velocity;
        if (std::abs(velocity_) > params_.velocity_epsilon) {
            settled_ = false;
        }
    }

    void SetParams(SpringParams params) noexcept { params_ = params; }

    // Semi-implicit Euler with sub-stepping for unconditional stability at any refresh rate.
    bool Step(float dt_seconds) noexcept {
        if (settled_) {
            return false;
        }

        const float clamped_dt = std::clamp(dt_seconds, 0.0f, 0.05f);
        constexpr int kSubSteps = 4;
        const float h = clamped_dt / static_cast<float>(kSubSteps);

        for (int i = 0; i < kSubSteps; ++i) {
            const float displacement = value_ - target_;
            const float force = -params_.stiffness * displacement - params_.damping * velocity_;
            const float accel = force / params_.mass;
            velocity_ += accel * h;
            value_ += velocity_ * h;
        }

        if (std::abs(value_ - target_) <= params_.position_epsilon &&
            std::abs(velocity_) <= params_.velocity_epsilon) {
            value_ = target_;
            velocity_ = 0.0f;
            settled_ = true;
        }

        return !settled_;
    }

    [[nodiscard]] constexpr float Value() const noexcept { return value_; }
    [[nodiscard]] constexpr float Target() const noexcept { return target_; }
    [[nodiscard]] constexpr float Velocity() const noexcept { return velocity_; }
    [[nodiscard]] constexpr bool IsSettled() const noexcept { return settled_; }

private:
    float value_{0.0f};
    float target_{0.0f};
    float velocity_{0.0f};
    SpringParams params_{};
    bool settled_{true};
};

} // namespace peek::core
