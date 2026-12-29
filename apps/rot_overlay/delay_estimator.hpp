#pragma once

#include "mouse_input.hpp"

#include <array>
#include <cstdint>
#include <deque>

namespace rot_overlay {

struct DelayEstimate {
    double delayMs = 0.0;
    double confidence = 0.0;
    double lastReliableSec = 0.0;
    bool sleeping = false;
    bool locked = false;
    uint32_t motionEvents = 0;
    double sensRatio = 1.0;            // estimated actualDegPerCount / configuredDegPerCount
    double suggestedDegPerCount = 0.0; // valid when sensValid == true
    bool sensValid = false;            // confidence-gated horizontal yaw sensitivity fit
};

// Estimates a captured game's effective render-to-capture delay (including Frame Gen / MFG delay)
// by correlating global 64x36 luma optical flow against the timestamped WM_INPUT mouse ring.
class DelayEstimator {
public:
    static constexpr uint32_t kGridW = 64;
    static constexpr uint32_t kGridH = 36;
    static constexpr uint32_t kGridPixels = kGridW * kGridH;

    void reset();
    bool wantsProbe(double captureTimeSec);
    static bool distinctPeak(const double* scores, int count, int best);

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

    // Computes unbiased global camera rotation (yawRad, pitchRad) via 3D pinhole reprojection SAD.
    // Accounts for wide-FOV edge stretching so sensitivity estimation is unbiased across FOVs/aspects.
    static bool estimateGlobalRotation(const float prev[kGridPixels],
                                       const float curr[kGridPixels],
                                       double fovYDeg,
                                       double aspect,
                                       double& outYawRad,
                                       double& outPitchRad);

private:
    struct MotionEvent {
        double tPrev = 0.0;
        double tCurr = 0.0;
        double yawImgRad = 0.0;
        double pitchImgRad = 0.0;
    };

    double lastCapture_ = 0, period_ = 0, wake_ = 0;
    double candidate_ = 0;
    unsigned stable_ = 0, rejected_ = 0, cadenceChanges_ = 0;
    bool hasPrev_ = false;
    double prevTime_ = 0.0;
    std::array<float, kGridPixels> prevLuma_{};
    std::deque<MotionEvent> events_;
    MouseTracker::History mouseHistory_;
    DelayEstimate current_{};
    uint32_t framesSinceSolve_ = 0;
    double smoothedSensRatio_ = 1.0;
    bool hasSensRatio_ = false;
};

} // namespace rot_overlay
