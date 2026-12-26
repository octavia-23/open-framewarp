#pragma once

#include <windows.h>
#include <cstdint>
#include <d3d12.h>
#include <limits>

#include "open_reflex/latency_pacer.hpp"

namespace open_reflex {

// One calibration per direct queue. Refresh between batches, after draining
// outstanding samples, or when needsRecalibration() becomes true. Discard
// the calibration on device loss or clock reset.
class Dx12QueueClock {
public:
    static constexpr uint64_t kDefaultSkewToleranceNs = 2000000ull; // 2 ms
    static constexpr uint32_t kRecalibrateSkewThreshold = 4;

    bool calibrate(ID3D12CommandQueue* queue)
    {
        valid_ = false;
        needsRecalibration_ = false;
        skewEvents_ = 0;
        LARGE_INTEGER frequency{};
        if (!queue || !QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0 ||
            FAILED(queue->GetTimestampFrequency(&gpuFrequency_)) || !gpuFrequency_ ||
            FAILED(queue->GetClockCalibration(&gpuOrigin_, &cpuOrigin_))) {
            return false;
        }
        cpuFrequency_ = static_cast<uint64_t>(frequency.QuadPart);
        valid_ = true;
        return true;
    }

    // Allows deterministic calibration in offline tests without a D3D12 queue.
    bool calibrateManual(uint64_t cpuFrequency, uint64_t gpuFrequency,
                         uint64_t cpuOrigin, uint64_t gpuOrigin)
    {
        valid_ = false;
        needsRecalibration_ = false;
        skewEvents_ = 0;
        if (!cpuFrequency || !gpuFrequency) {
            return false;
        }
        cpuFrequency_ = cpuFrequency;
        gpuFrequency_ = gpuFrequency;
        cpuOrigin_ = cpuOrigin;
        gpuOrigin_ = gpuOrigin;
        valid_ = true;
        return true;
    }

    void setSkewToleranceNs(uint64_t toleranceNs) { skewToleranceNs_ = toleranceNs; }
    uint64_t skewToleranceNs() const { return skewToleranceNs_; }
    bool needsRecalibration() const { return needsRecalibration_; }
    bool valid() const { return valid_; }

    uint64_t nowNs() const
    {
        LARGE_INTEGER ticks{};
        if (!valid_ || !cpuFrequency_ || !QueryPerformanceCounter(&ticks) || ticks.QuadPart < 0) {
            return 0;
        }
        return toNs(static_cast<uint64_t>(ticks.QuadPart), cpuFrequency_);
    }

    // Query values must be resolved and fence-complete before this call.
    bool record(LatencyPacer& pacer, uint64_t inputNs, uint64_t submitNs,
                uint64_t beginTicks, uint64_t endTicks) const
    {
        const uint64_t current = nowNs();
        return recordAt(pacer, inputNs, submitNs, beginTicks, endTicks, current);
    }

    // Deterministic variant taking an explicit CPU `currentNowNs` timestamp.
    bool recordAt(LatencyPacer& pacer, uint64_t inputNs, uint64_t submitNs,
                  uint64_t beginTicks, uint64_t endTicks, uint64_t currentNowNs) const
    {
        constexpr uint64_t kMaxU64 = (std::numeric_limits<uint64_t>::max)();
        if (!valid_ || !cpuFrequency_ || !gpuFrequency_ || !currentNowNs ||
            !inputNs || !submitNs || submitNs < inputNs || submitNs > currentNowNs ||
            endTicks <= beginTicks) {
            return false;
        }

        const uint64_t originNs = toNs(cpuOrigin_, cpuFrequency_);
        if (originNs == kMaxU64) {
            needsRecalibration_ = true;
            return false;
        }

        uint64_t beginNs = 0;
        bool skewed = false;
        if (beginTicks >= gpuOrigin_) {
            const uint64_t offsetNs = toNs(beginTicks - gpuOrigin_, gpuFrequency_);
            if (offsetNs == kMaxU64 || originNs > kMaxU64 - offsetNs) {
                needsRecalibration_ = true;
                return false;
            }
            beginNs = originNs + offsetNs;
        } else {
            const uint64_t backNs = toNs(gpuOrigin_ - beginTicks, gpuFrequency_);
            if (backNs > skewToleranceNs_ || backNs > originNs) {
                needsRecalibration_ = true;
                return false;
            }
            beginNs = originNs - backNs;
            skewed = true;
        }

        const uint64_t durationNs = toNs(endTicks - beginTicks, gpuFrequency_);
        if (!durationNs || durationNs == kMaxU64 || beginNs > kMaxU64 - durationNs) {
            needsRecalibration_ = true;
            return false;
        }
        uint64_t endNs = beginNs + durationNs;
        if (endNs <= beginNs) {
            needsRecalibration_ = true;
            return false;
        }

        if (endNs > currentNowNs) {
            const uint64_t aheadNs = endNs - currentNowNs;
            if (aheadNs > skewToleranceNs_ || beginNs < aheadNs) {
                needsRecalibration_ = true;
                return false;
            }
            // Shift both endpoints equally to preserve exact GPU duration under minor clock skew.
            beginNs -= aheadNs;
            endNs -= aheadNs;
            skewed = true;
        }

        if (skewed) {
            if (++skewEvents_ >= kRecalibrateSkewThreshold) {
                needsRecalibration_ = true;
            }
        } else {
            skewEvents_ = 0;
        }

        return pacer.recordCompletedFrameTiming({inputNs, submitNs, beginNs, endNs});
    }

    // Exact overflow-safe integer conversion from ticks to rounded nanoseconds.
    // Avoids double-precision remainder drift for arbitrary tick counts and frequencies.
    static uint64_t toNs(uint64_t ticks, uint64_t frequency)
    {
        constexpr uint64_t kNsPerSec = 1000000000ull;
        constexpr uint64_t kMaxU64 = (std::numeric_limits<uint64_t>::max)();
        if (frequency == 0) {
            return 0;
        }
        const uint64_t whole = ticks / frequency;
        const uint64_t rem = ticks % frequency;
        // Exact 128-bit (rem * kNsPerSec) / frequency via 30-step shift-add reduction.
        // Invariant: q * frequency + r == (partial kNsPerSec) * rem, and 0 <= r < frequency.
        uint64_t q = 0;
        uint64_t r = 0;
        for (int bit = 29; bit >= 0; --bit) {
            q <<= 1;
            if (r >= frequency - r) {
                r -= (frequency - r);
                ++q;
            } else {
                r += r;
            }
            if ((kNsPerSec >> bit) & 1ull) {
                if (r >= frequency - rem) {
                    r -= (frequency - rem);
                    ++q;
                } else {
                    r += rem;
                }
            }
        }
        if (r >= frequency - r) {
            ++q;
        }
        if (whole > (kMaxU64 - q) / kNsPerSec) {
            return kMaxU64;
        }
        return whole * kNsPerSec + q;
    }

private:
    uint64_t cpuFrequency_{}, gpuFrequency_{}, cpuOrigin_{}, gpuOrigin_{};
    uint64_t skewToleranceNs_ = kDefaultSkewToleranceNs;
    mutable uint32_t skewEvents_ = 0;
    mutable bool needsRecalibration_ = false;
    bool valid_{};
};

} // namespace open_reflex
