#pragma once

#include "Blink/Core/Theme.h"

namespace blink::ui {

// Critically-damped spring for buttery 60/120/144Hz UI transitions.
struct SpringFloat {
    float value = 0.0f;
    float velocity = 0.0f;
    float target = 0.0f;

    void Snap(float v) noexcept {
        value = v;
        target = v;
        velocity = 0.0f;
    }

    // Returns true while still animating.
    bool Step(float dt_seconds, core::AnimationPreset preset) noexcept;
};

struct RectF {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;

    float Width() const noexcept { return right - left; }
    float Height() const noexcept { return bottom - top; }
    bool Contains(float x, float y) const noexcept {
        return x >= left && x < right && y >= top && y < bottom;
    }
};

// Intersects a scrollable item rect against its active Direct2D clip viewport so partially
// scrolled items never leak hit-testing into the Title/Tab Bar, Toolbar, or Status Bar.
inline bool ClipRectToViewport(const RectF& r, const RectF& clip, RectF& out) noexcept {
    out.left   = (r.left > clip.left) ? r.left : clip.left;
    out.top    = (r.top > clip.top) ? r.top : clip.top;
    out.right  = (r.right < clip.right) ? r.right : clip.right;
    out.bottom = (r.bottom < clip.bottom) ? r.bottom : clip.bottom;
    return (out.right - out.left) > 0.5f && (out.bottom - out.top) > 0.5f;
}

} // namespace blink::ui
