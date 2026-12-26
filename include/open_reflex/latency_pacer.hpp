#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace open_reflex {

// Phase-preserving low-latency frame pacer (cross-platform, zero OS headers).
// Keeps the deadline grid across small early wakeups and small late overshoots,
// rebasing only after a large hitch or clock jump to prevent catch-up bursts.
class LatencyPacer {
public:
    struct Config {
        double targetFps = 0.0; // 0 = uncapped
        uint32_t maxDriftDenominator = 4; // max drift = period / maxDriftDenominator
        uint64_t clockSkewToleranceNs = 2000000ull; // max tolerated submitNs > gpuStartNs skew
        uint64_t maxDeadlineWaitNs = 0; // 0 = auto (2 * periodNs when capped, else 100 ms)
    };

    struct Stats {
        uint64_t totalFrames = 0;
        uint64_t rebasedFrames = 0;
        uint64_t lateFrames = 0;
        double meanIntervalMs = 0.0;
        double p99JitterMs = 0.0;
        double maxJitterMs = 0.0;
    };

    struct CompletedFrameTiming {
        uint64_t inputSampleNs = 0;
        uint64_t submitNs = 0; // CPU timestamp immediately before queue submission
        uint64_t gpuStartNs = 0;
        uint64_t gpuEndNs = 0;
    };

    struct QueueState {
        uint32_t pendingFrames = 0; // Count fence-incomplete frames on the render queue.
        uint64_t lastSubmitNs = 0;   // CPU timestamp immediately before the latest submission.
    };

    void configure(const Config& cfg);
    // Optional headroom below a known VRR ceiling. Zero disables the cap.
    static double vrrCap(double refreshHz);
    void reset();

    // Returns how many nanoseconds to wait right now before starting/submitting the next frame.
    uint64_t computeWaitNs(uint64_t nowNs) const;

    // Report completed render frames in submission order, with GPU timestamps calibrated
    // to the same monotonic clock as the CPU timestamps. Returns false on invalid samples.
    bool recordCompletedFrameTiming(const CompletedFrameTiming& timing);

    // Call before input sampling. Refresh the queue state on each wake. One outstanding
    // frame allows CPU/GPU overlap. A second outstanding frame defers simulation until
    // the caller observes a retirement.
    uint64_t computeSimulationWaitNs(uint64_t nowNs, const QueueState& queue) const;

    // Supply the next fixed-refresh deadline in the calibrated CPU clock.
    // A missing or expired deadline preserves ordinary queue pacing.
    uint64_t computeSimulationWaitNs(uint64_t nowNs, const QueueState& queue,
                                     uint64_t displayDeadlineNs) const;

    // Records the actual presentation/release timestamp and advances the schedule.
    void recordFrame(uint64_t timestampNs);

    Stats stats() const;
    const Config& config() const { return config_; }
    uint64_t periodNs() const { return periodNs_; }
    uint64_t nextDeadlineNs() const { return nextDeadlineNs_; }
    uint64_t gpuEpochResets() const { return gpuEpochResets_; }

private:
    void recomputeStats() const;

    Config config_{};
    uint64_t periodNs_ = 0;
    double periodFractionNs_ = 0.0;
    double deadlineFractionNs_ = 0.0;
    uint64_t nextDeadlineNs_ = 0;
    uint64_t lastFrameNs_ = 0;
    uint64_t lastGpuEndNs_ = 0;
    uint64_t gpuCandidateEndNs_ = 0;
    uint32_t consecutiveGpuRegressions_ = 0;
    uint64_t gpuEpochResets_ = 0;
    uint64_t estimatedCpuWorkNsQ16_ = 0;
    uint64_t estimatedGpuWorkNsQ16_ = 0;
    uint64_t estimatedCpuWorkNs_ = 0;
    uint64_t estimatedGpuWorkNs_ = 0;

    static constexpr size_t kWindow = 256;
    std::array<uint64_t, kWindow> intervalsNs_{};
    size_t cursor_ = 0;
    size_t count_ = 0;
    mutable bool dirty_ = false;
    mutable Stats stats_{};
};

// Tracks end-to-end input-report-to-display latency without double-charging reports,
// even when late warp reuses or reorders which input report drives each presented picture.
class InputLatencyTracker {
public:
    void reset(uint64_t newestReportId);

    static constexpr uint64_t kMaxReportGap = 1024;
    static constexpr uint64_t kMaxLatencyWindowUs = 500000ull;

    // Records that a picture was presented/completed at `endTimeUs` reflecting input reports
    // up through `reportId`. `lookupArrivalUs(id)` returns the input arrival timestamp (or 0).
    // If `reportId - consumedReport_ > kMaxReportGap` (1024), the gap is treated as a
    // discontinuity: `consumedReport_` advances to `reportId` without iterating across the
    // unbounded gap, and any partial pre-gap accumulation window is discarded so stale samples
    // are never averaged across the discontinuity.
    template <typename LookupFn>
    void recordPicture(uint64_t reportId, uint64_t endTimeUs, LookupFn&& lookupArrivalUs)
    {
        if (reportId <= consumedReport_) {
            return;
        }
        const uint64_t prev = consumedReport_;
        consumedReport_ = reportId;
        if (reportId - prev > kMaxReportGap) {
            sumLatencyUs_ = 0;
            lastEndTimeUs_ = 0;
            reportCount_ = 0;
            pictureCount_ = 0;
            return;
        }
        const uint64_t beforeReports = reportCount_;
        for (uint64_t id = prev + 1; id <= reportId; ++id) {
            const uint64_t arrivalUs = lookupArrivalUs(id);
            if (arrivalUs > 0 && endTimeUs > arrivalUs &&
                (endTimeUs - arrivalUs) < kMaxLatencyWindowUs) {
                sumLatencyUs_ += (endTimeUs - arrivalUs);
                ++reportCount_;
            }
        }
        if (reportCount_ > beforeReports) {
            lastEndTimeUs_ = endTimeUs;
            ++pictureCount_;
        }
    }

    // Returns average latency in microseconds across accumulated pictures and resets the window.
    // Requires at least 2 pictures within 500 ms; returns 0 otherwise.
    uint32_t takeAverageUs(uint64_t nowUs);

private:
    uint64_t consumedReport_ = 0;
    uint64_t sumLatencyUs_ = 0;
    uint64_t lastEndTimeUs_ = 0;
    uint64_t reportCount_ = 0;
    uint64_t pictureCount_ = 0;
};

} // namespace open_reflex
