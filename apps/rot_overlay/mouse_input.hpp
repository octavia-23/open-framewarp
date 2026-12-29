#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

namespace rot_overlay {

struct AngleDelta {
    double yawRad = 0.0;   // +right
    double pitchRad = 0.0; // +up
};

struct RotMatrix3x3 {
    // Row-vector convention: r_rendered = r_target * R.
    std::array<float, 4> row0{1, 0, 0, 0};
    std::array<float, 4> row1{0, 1, 0, 0};
    std::array<float, 4> row2{0, 0, 1, 0};
};

// Pure-rotation matrix R_targetToRendered for mouse-look yaw (+right) and pitch (+up).
RotMatrix3x3 buildRotationMatrix(double yawRad, double pitchRad);

// High-frequency raw mouse input recorder with timestamped ring buffer.
// Supports two delta estimation modes:
//   - Leaky high-pass: integrates mouse deltas and decays smoothly back to 0 (zero calibration).
//   - Delay-locked ring: returns angle(now) - angle(now - delayMs) from raw QPC-timestamped history.
class MouseTracker {
    struct Sample {
        double tSec = 0.0;
        double cumYawRad = 0.0;
        double cumPitchRad = 0.0;
    };

public:
    class History {
    public:
        AngleDelta queryDeltaBetween(double t0Sec, double t1Sec) const;
        bool coversStart(double tSec) const;

    private:
        friend class MouseTracker;
        std::vector<Sample> samples_;
        bool overwritten_ = false;
    };

    MouseTracker() = default;
    ~MouseTracker();

    MouseTracker(const MouseTracker&) = delete;
    MouseTracker& operator=(const MouseTracker&) = delete;

    bool start();
    void stop();

    void setDegPerCount(double d) { degPerCount_.store(d, std::memory_order_relaxed); }
    void setDelayMs(double ms) { delayMs_.store(ms, std::memory_order_relaxed); }
    void setDecayMs(double ms) { decayMs_.store(ms, std::memory_order_relaxed); }
    void setDelayLocked(bool enabled) { delayLocked_.store(enabled, std::memory_order_relaxed); }
    void setMaxWarpDeg(double deg) { maxWarpDeg_.store(deg, std::memory_order_relaxed); }
    void setInvertY(bool inv) { invertY_.store(inv, std::memory_order_relaxed); }

    double degPerCount() const { return degPerCount_.load(std::memory_order_relaxed); }
    double delayMs() const { return delayMs_.load(std::memory_order_relaxed); }
    double decayMs() const { return decayMs_.load(std::memory_order_relaxed); }
    bool delayLocked() const { return delayLocked_.load(std::memory_order_relaxed); }
    double maxWarpDeg() const { return maxWarpDeg_.load(std::memory_order_relaxed); }
    bool invertY() const { return invertY_.load(std::memory_order_relaxed); }
    uint64_t sampleCount() const { return sampleCount_.load(std::memory_order_relaxed); }
    int64_t rawTotalDx() const { return rawTotalDx_.load(std::memory_order_relaxed); }

    // Injects a synthetic raw-mouse sample at timestamp `qpcSec` (used by unit selftests).
    void injectSample(double qpcSec, int32_t dx, int32_t dy);

    // Computes current clamped warp angle at `nowSec` (or QPC now when `nowSec < 0`).
    AngleDelta sampleWarpDelta(double nowSec = -1.0, double* latestReportTimeSec = nullptr,
                               double captureTimeSec = 0.0);

    // Consumer thread only. Keep calibration history while discarding paused motion.
    void resetWarpDelta();

    // Returns cumulative raw mouse angle delta between two timestamps [t0Sec, t1Sec] from the ring.
    AngleDelta queryDeltaBetween(double t0Sec, double t1Sec) const;
    void snapshotHistory(History& history) const;

    // Auto-reset event signaled on every non-zero raw mouse report (nullptr when stopped).
    void* inputEvent() const { return inputEvent_; }

    static double nowSeconds();

private:
    void threadMain(std::promise<bool> ready);
    void recordDelta(double tSec, int32_t dx, int32_t dy);

    static constexpr uint32_t kRingSize = 4096;
    mutable std::mutex historyMutex_;
    std::array<Sample, kRingSize> ring_{};
    uint64_t writeIdx_ = 0;
    std::atomic<uint64_t> sampleCount_{0};
    std::atomic<int64_t> rawTotalDx_{0};

    // Cumulative yaw/pitch updated only on the input thread (or injectSample).
    double cumYaw_ = 0.0;
    double cumPitch_ = 0.0;

    // Leaky high-pass state updated on consumer thread.
    double leakyYaw_ = 0.0;
    double leakyPitch_ = 0.0;
    double lastConsumedYaw_ = 0.0;
    double lastConsumedPitch_ = 0.0;
    double anchorCapture_ = 0, anchorStart_ = 0;
    double lastSampleTime_ = 0.0;
    uint64_t resumeIndex_ = 0;
    Sample resumeBaseline_{};

    std::atomic<double> degPerCount_{0.022};   // ~Source/Apex 1.0 @ standard sens baseline
    std::atomic<double> delayMs_{33.0};
    std::atomic<double> decayMs_{45.0};
    std::atomic<bool> delayLocked_{false};
    std::atomic<double> maxWarpDeg_{12.0};
    std::atomic<bool> invertY_{false};

    std::mutex lifecycleMutex_;
    void* stopEvent_ = nullptr;
    void* inputEvent_ = nullptr;
    std::thread thread_;
};

} // namespace rot_overlay
