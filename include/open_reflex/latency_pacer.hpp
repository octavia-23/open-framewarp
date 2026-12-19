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
        uint32_t targetFps = 0; // 0 = uncapped (lowest latency)
        uint32_t maxDriftDenominator = 4; // max drift = period / maxDriftDenominator
    };

    struct Stats {
        uint64_t totalFrames = 0;
        uint64_t rebasedFrames = 0;
        uint64_t lateFrames = 0;
        double meanIntervalMs = 0.0;
        double p99JitterMs = 0.0;
        double maxJitterMs = 0.0;
    };

    void configure(const Config& cfg);
    void reset();

    // Returns how many nanoseconds to wait right now before starting/submitting the next frame.
    uint64_t computeWaitNs(uint64_t nowNs) const;

    // Records the actual presentation/release timestamp and advances the schedule.
    void recordFrame(uint64_t timestampNs);

    Stats stats() const;
    uint64_t periodNs() const { return periodNs_; }
    uint64_t nextDeadlineNs() const { return nextDeadlineNs_; }

private:
    void recomputeStats() const;

    Config config_{};
    uint64_t periodNs_ = 0;
    uint64_t nextDeadlineNs_ = 0;
    uint64_t lastFrameNs_ = 0;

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

    // Records that `pictureId` was presented/completed at `endTimeUs` reflecting input reports
    // up through `reportId`. `lookupArrivalUs(id)` returns the input arrival timestamp (or 0).
    template <typename LookupFn>
    void recordPicture(uint64_t reportId, uint64_t endTimeUs, LookupFn&& lookupArrivalUs)
    {
        if (reportId <= consumedReport_) {
            return;
        }
        const uint64_t prev = consumedReport_;
        consumedReport_ = reportId;
        if (reportId - prev > 1024) {
            return;
        }
        const uint64_t beforeReports = reportCount_;
        for (uint64_t id = prev + 1; id <= reportId; ++id) {
            const uint64_t arrivalUs = lookupArrivalUs(id);
            if (arrivalUs > 0 && endTimeUs > arrivalUs && (endTimeUs - arrivalUs) < 500000ull) {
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
