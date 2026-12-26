#pragma once

#include "mouse_input.hpp"

#include <array>
#include <cstdint>
#include <deque>

namespace rot_overlay {

struct DelayEstimate {
    double delayMs = 0.0;
    double confidence = 0.0; // [0..1]; > 0.65 indicates a solid lock
    bool locked = false;
    uint32_t motionEvents = 0;
};

// Estimates a captured game's effective render-to-capture delay (including Frame Gen / MFG delay)
// by correlating global 64x36 luma optical flow against the timestamped WM_INPUT mouse ring.
class DelayEstimator {
public:
    static constexpr uint32_t kGridW = 64;
    static constexpr uint32_t kGridH = 36;
    static constexpr uint32_t kGridPixels = kGridW * kGridH;

    void reset();

    // Feeds one captured 64x36 luma frame sampled at `captureTimeSec`.
    // Queries `mouse` for candidate delays in [0, 220] ms to lock the game's delay automatically.
    DelayEstimate update(double captureTimeSec,
                         const float luma[kGridPixels],
                         double fovYDeg,
                         double aspect,
                         const MouseTracker& mouse);

    DelayEstimate current() const { return current_; }

    // Exposed helper for unit tests: computes global (u, v) shift in grid pixels between two frames.
    static bool estimateGlobalShift(const float prev[kGridPixels],
                                    const float curr[kGridPixels],
                                    double& outU,
                                    double& outV);

private:
    struct MotionEvent {
        double tPrev = 0.0;
        double tCurr = 0.0;
        double yawImgRad = 0.0;
        double pitchImgRad = 0.0;
    };

    bool hasPrev_ = false;
    double prevTime_ = 0.0;
    std::array<float, kGridPixels> prevLuma_{};
    std::deque<MotionEvent> events_;
    MouseTracker::History mouseHistory_;
    DelayEstimate current_{};
    uint32_t framesSinceSolve_ = 0;
};

} // namespace rot_overlay
