#pragma once

#include "open_reflex/math.hpp"
#include <span>

namespace open_reflex {

// Grid samples at cell centers, row-major from top left. Motion points from
// rendered pixels to corresponding target pixels in full-resolution units.
// Use de-jittered motion and positive view-space Z. Zero confidence masks HUD.
struct MotionSample {
    float dx{}, dy{}, viewZ{}, confidence{1};
};

struct MotionGrid {
    uint32_t width{}, height{};
    uint32_t columns{64}, rows{36};
    float tanHalfFovY{};
    float tolerancePixels{1.5f};
    bool rotationOnly{};
};

struct MotionPose {
    Mat4 renderedToTargetView{};
    uint32_t valid{}, inliers{};
    double rmsPixels{};
};

// Centered LH perspective, square pixels. Returns identity on insufficient
// spatial support, inconsistent motion or a degenerate fit. In rotation-only
// mode depth is ignored. This estimates relative motion, not a future pose.
bool estimateMotionPose(const MotionGrid& grid, std::span<const MotionSample> samples,
                        MotionPose& result);

} // namespace open_reflex
