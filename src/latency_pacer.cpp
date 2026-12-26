#include "open_reflex/latency_pacer.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>

namespace open_reflex {

double LatencyPacer::vrrCap(double refreshHz)
{
    if (!std::isfinite(refreshHz) || refreshHz <= 0) return 0;
    return refreshHz / (1.0 + refreshHz / 3600.0);
}

void LatencyPacer::configure(const Config& cfg)
{
    config_ = cfg;
    if (config_.maxDriftDenominator == 0) {
        config_.maxDriftDenominator = 4;
    }
    periodNs_ = 0;
    periodFractionNs_ = 0.0;
    if (std::isfinite(config_.targetFps) && config_.targetFps > 0.0) {
        const double period = 1e9 / config_.targetFps;
        if (std::isfinite(period) && period >= 1.0 &&
            period < static_cast<double>(std::numeric_limits<uint64_t>::max())) {
            periodNs_ = static_cast<uint64_t>(period);
            periodFractionNs_ = period - static_cast<double>(periodNs_);
        } else {
            config_.targetFps = 0.0;
        }
    } else {
        config_.targetFps = 0.0;
    }
    reset();
}

void LatencyPacer::reset()
{
    nextDeadlineNs_ = 0;
    deadlineFractionNs_ = 0.0;
    lastFrameNs_ = 0;
    lastGpuEndNs_ = 0;
    gpuCandidateEndNs_ = 0;
    consecutiveGpuRegressions_ = 0;
    gpuEpochResets_ = 0;
    estimatedCpuWorkNsQ16_ = 0;
    estimatedGpuWorkNsQ16_ = 0;
    estimatedCpuWorkNs_ = 0;
    estimatedGpuWorkNs_ = 0;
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

bool LatencyPacer::recordCompletedFrameTiming(const CompletedFrameTiming& timing)
{
    if (timing.inputSampleNs > timing.submitNs || timing.gpuStartNs >= timing.gpuEndNs) {
        return false;
    }
    if (timing.submitNs > timing.gpuStartNs &&
        (timing.submitNs - timing.gpuStartNs) > config_.clockSkewToleranceNs) {
        return false;
    }

    constexpr uint64_t maxFrameWorkNs = 250000000ull;
    constexpr uint64_t kFixedShift = 16;
    constexpr uint64_t kFixedHalf = 1ull << (kFixedShift - 1);
    constexpr uint32_t kGpuRegressionResetThreshold = 3;

    if (timing.gpuStartNs < lastGpuEndNs_) {
        if (consecutiveGpuRegressions_ > 0 && timing.gpuStartNs >= gpuCandidateEndNs_) {
            ++consecutiveGpuRegressions_;
        } else {
            consecutiveGpuRegressions_ = 1;
        }
        gpuCandidateEndNs_ = timing.gpuEndNs;
        if (consecutiveGpuRegressions_ < kGpuRegressionResetThreshold) {
            return false;
        }
        // Three consecutive monotonically advancing completed frames confirm a new
        // monotonic GPU clock epoch (recovering from a single forward clock glitch).
        lastGpuEndNs_ = 0;
        gpuCandidateEndNs_ = 0;
        consecutiveGpuRegressions_ = 0;
        ++gpuEpochResets_;
    } else {
        consecutiveGpuRegressions_ = 0;
        gpuCandidateEndNs_ = 0;
    }

    const uint64_t cpuWork = std::min(timing.submitNs - timing.inputSampleNs, maxFrameWorkNs);
    const uint64_t gpuWork = std::min(timing.gpuEndNs - timing.gpuStartNs, maxFrameWorkNs);
    const uint64_t cpuWorkQ16 = cpuWork << kFixedShift;
    const uint64_t gpuWorkQ16 = gpuWork << kFixedShift;
    if (lastGpuEndNs_ == 0) {
        estimatedCpuWorkNsQ16_ = cpuWorkQ16;
        estimatedGpuWorkNsQ16_ = gpuWorkQ16;
    } else {
        // Q16 fixed-point EMA with round-to-nearest eliminates downward integer truncation bias
        // and guarantees exact convergence for 1 ns deltas in both directions.
        estimatedCpuWorkNsQ16_ = (3 * estimatedCpuWorkNsQ16_ + cpuWorkQ16 + 2) / 4;
        estimatedGpuWorkNsQ16_ = (3 * estimatedGpuWorkNsQ16_ + gpuWorkQ16 + 2) / 4;
    }
    estimatedCpuWorkNs_ = (estimatedCpuWorkNsQ16_ + kFixedHalf) >> kFixedShift;
    estimatedGpuWorkNs_ = (estimatedGpuWorkNsQ16_ + kFixedHalf) >> kFixedShift;
    lastGpuEndNs_ = timing.gpuEndNs;
    return true;
}

uint64_t LatencyPacer::computeSimulationWaitNs(uint64_t nowNs, const QueueState& queue) const
{
    const uint64_t fixedWait = computeWaitNs(nowNs);
    if (queue.pendingFrames == 0) {
        return fixedWait;
    }
    constexpr uint64_t fencePollNs = 250000;
    if (queue.pendingFrames >= 2) {
        return std::max(fixedWait, fencePollNs);
    }
    if (lastGpuEndNs_ == 0 || lastGpuEndNs_ > nowNs || queue.lastSubmitNs > nowNs) {
        return fixedWait;
    }

    // Submit near the predicted end of the current frame. A small lead covers
    // normal timestamp and wakeup variation without building a render queue.
    constexpr uint64_t submitLeadNs = 250000;
    const uint64_t elapsedNs = nowNs - std::max(lastGpuEndNs_, queue.lastSubmitNs);
    const uint64_t readyLeadNs = elapsedNs + std::min(estimatedCpuWorkNs_ + submitLeadNs,
                                                      UINT64_MAX - elapsedNs);
    const uint64_t feedbackWait = estimatedGpuWorkNs_ > readyLeadNs ? estimatedGpuWorkNs_ - readyLeadNs : 0;
    return std::max(fixedWait, feedbackWait);
}

uint64_t LatencyPacer::computeSimulationWaitNs(uint64_t nowNs, const QueueState& queue,
                                              uint64_t displayDeadlineNs) const
{
    const auto wait = computeSimulationWaitNs(nowNs, queue);
    if (!lastGpuEndNs_ || lastGpuEndNs_ > nowNs || displayDeadlineNs <= nowNs ||
        queue.pendingFrames >= 2) return wait;
    constexpr uint64_t wakeMarginNs = 250000ull;
    constexpr uint64_t defaultUncappedMaxWaitNs = 100000000ull;
    uint64_t maxDeadlineWait = defaultUncappedMaxWaitNs;
    if (config_.maxDeadlineWaitNs > 0) {
        maxDeadlineWait = config_.maxDeadlineWaitNs;
    } else if (periodNs_ > 0) {
        constexpr uint64_t maxU64 = std::numeric_limits<uint64_t>::max();
        maxDeadlineWait = periodNs_ <= maxU64 / 2 ? periodNs_ * 2 : maxU64;
    }
    const uint64_t budget = estimatedCpuWorkNs_ + estimatedGpuWorkNs_ + wakeMarginNs;
    const uint64_t remaining = displayDeadlineNs - nowNs;
    if (remaining <= budget) {
        return wait;
    }
    const uint64_t deadlineWait = std::min(remaining - budget, maxDeadlineWait);
    return std::max(wait, deadlineWait);
}

void LatencyPacer::recordFrame(uint64_t timestampNs)
{
    // Ignore non-monotonic backwards timestamps so they cannot corrupt
    // interval stats, frame counts, or the deadline phase grid.
    if (lastFrameNs_ > 0 && timestampNs < lastFrameNs_) {
        return;
    }
    stats_.totalFrames++;
    if (lastFrameNs_ > 0) {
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
        deadlineFractionNs_ = 0.0;
        stats_.rebasedFrames++;
    } else if (timestampNs < nextDeadlineNs_) {
        if (nextDeadlineNs_ - timestampNs > maxDrift) {
            nextDeadlineNs_ = timestampNs;
            deadlineFractionNs_ = 0.0;
            stats_.rebasedFrames++;
        }
    } else if (timestampNs - nextDeadlineNs_ > maxDrift) {
        nextDeadlineNs_ = timestampNs;
        deadlineFractionNs_ = 0.0;
        stats_.rebasedFrames++;
        stats_.lateFrames++;
    } else if (timestampNs > nextDeadlineNs_) {
        stats_.lateFrames++;
    }
    deadlineFractionNs_ += periodFractionNs_;
    const auto carry = static_cast<uint64_t>(deadlineFractionNs_);
    deadlineFractionNs_ -= static_cast<double>(carry);
    constexpr uint64_t maxU64 = std::numeric_limits<uint64_t>::max();
    const uint64_t step = carry <= maxU64 - periodNs_ ? periodNs_ + carry : maxU64;
    const uint64_t remainingNs = maxU64 - nextDeadlineNs_;
    nextDeadlineNs_ += std::min(remainingNs, step);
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
                        (nowUs - lastEndTimeUs_) < kMaxLatencyWindowUs);
    const uint32_t avg = valid ? static_cast<uint32_t>(sumLatencyUs_ / reportCount_) : 0u;
    sumLatencyUs_ = 0;
    reportCount_ = 0;
    pictureCount_ = 0;
    return avg;
}

} // namespace open_reflex
