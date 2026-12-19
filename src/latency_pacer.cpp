#include "open_reflex/latency_pacer.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace open_reflex {

void LatencyPacer::configure(const Config& cfg)
{
    config_ = cfg;
    if (config_.maxDriftDenominator == 0) {
        config_.maxDriftDenominator = 4;
    }
    periodNs_ = (config_.targetFps > 0) ? (1000000000ull / config_.targetFps) : 0ull;
    reset();
}

void LatencyPacer::reset()
{
    nextDeadlineNs_ = 0;
    lastFrameNs_ = 0;
    cursor_ = 0;
    count_ = 0;
    dirty_ = false;
    stats_ = {};
}

uint64_t LatencyPacer::computeWaitNs(uint64_t nowNs) const
{
    if (periodNs_ == 0 || nextDeadlineNs_ == 0 || nowNs >= nextDeadlineNs_) {
        return 0;
    }
    return nextDeadlineNs_ - nowNs;
}

void LatencyPacer::recordFrame(uint64_t timestampNs)
{
    stats_.totalFrames++;
    if (lastFrameNs_ > 0 && timestampNs >= lastFrameNs_) {
        intervalsNs_[cursor_] = timestampNs - lastFrameNs_;
        cursor_ = (cursor_ + 1) % kWindow;
        if (count_ < kWindow) {
            ++count_;
        }
        dirty_ = true;
    }
    lastFrameNs_ = timestampNs;

    if (periodNs_ == 0) {
        nextDeadlineNs_ = 0;
        return;
    }

    const uint64_t maxDrift = periodNs_ / config_.maxDriftDenominator;
    if (nextDeadlineNs_ == 0) {
        nextDeadlineNs_ = timestampNs;
        stats_.rebasedFrames++;
    } else if (timestampNs < nextDeadlineNs_) {
        if (nextDeadlineNs_ - timestampNs > maxDrift) {
            nextDeadlineNs_ = timestampNs;
            stats_.rebasedFrames++;
        }
    } else if (timestampNs - nextDeadlineNs_ > maxDrift) {
        nextDeadlineNs_ = timestampNs;
        stats_.rebasedFrames++;
        stats_.lateFrames++;
    } else if (timestampNs > nextDeadlineNs_) {
        stats_.lateFrames++;
    }
    nextDeadlineNs_ += periodNs_;
}

LatencyPacer::Stats LatencyPacer::stats() const
{
    if (dirty_) {
        recomputeStats();
    }
    return stats_;
}

void LatencyPacer::recomputeStats() const
{
    dirty_ = false;
    if (count_ == 0) {
        return;
    }

    const double targetMs = static_cast<double>(periodNs_) * 1e-6;
    std::array<double, kWindow> jittersMs{};
    double sumMs = 0.0;
    for (size_t i = 0; i < count_; ++i) {
        const double ms = static_cast<double>(intervalsNs_[i]) * 1e-6;
        sumMs += ms;
        jittersMs[i] = (periodNs_ > 0) ? std::fabs(ms - targetMs) : 0.0;
    }

    stats_.meanIntervalMs = sumMs / static_cast<double>(count_);
    std::sort(jittersMs.begin(), jittersMs.begin() + static_cast<ptrdiff_t>(count_));
    const size_t idx99 = std::min(count_ - 1, static_cast<size_t>(std::ceil(0.99 * static_cast<double>(count_))) - 1);
    stats_.p99JitterMs = jittersMs[idx99];
    stats_.maxJitterMs = jittersMs[count_ - 1];
}

void InputLatencyTracker::reset(uint64_t newestReportId)
{
    consumedReport_ = newestReportId;
    sumLatencyUs_ = 0;
    lastEndTimeUs_ = 0;
    reportCount_ = 0;
    pictureCount_ = 0;
}

uint32_t InputLatencyTracker::takeAverageUs(uint64_t nowUs)
{
    const bool valid = (pictureCount_ >= 2 && reportCount_ > 0 && nowUs >= lastEndTimeUs_ &&
                        (nowUs - lastEndTimeUs_) < 500000ull);
    const uint32_t avg = valid ? static_cast<uint32_t>(sumLatencyUs_ / reportCount_) : 0u;
    sumLatencyUs_ = 0;
    reportCount_ = 0;
    pictureCount_ = 0;
    return avg;
}

} // namespace open_reflex
