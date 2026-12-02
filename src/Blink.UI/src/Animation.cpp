#include "Blink/UI/Animation.h"

#include <algorithm>
#include <cmath>

namespace blink::ui {

bool SpringFloat::Step(float dt_seconds, core::AnimationPreset preset) noexcept {
    if (preset == core::AnimationPreset::None) {
        const bool moved = std::fabs(target - value) > 0.0005f;
        value = target;
        velocity = 0.0f;
        return moved;
    }

    const float dt = std::clamp(dt_seconds, 0.001f, 0.05f);
    // Natural frequency omega (rad/s): higher = snappier critically-damped spring
    const float omega = (preset == core::AnimationPreset::Fast) ? 28.0f : 18.0f;
    const float diff = value - target;
    const float exp_term = std::exp(-omega * dt);
    const float next_diff = (diff + (velocity + omega * diff) * dt) * exp_term;
    const float next_vel = (velocity - (velocity + omega * diff) * omega * dt) * exp_term;

    value = target + next_diff;
    velocity = next_vel;

    if (std::fabs(value - target) < 0.001f && std::fabs(velocity) < 0.01f) {
        value = target;
        velocity = 0.0f;
        return false;
    }
    return true;
}

} // namespace blink::ui
