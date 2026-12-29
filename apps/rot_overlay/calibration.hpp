#pragma once

#include <cmath>
#include <cstdint>
#include <limits>

namespace rot_overlay {

// Stateful helper for the F12 360-degree horizontal sensitivity calibration flow.
// Press F12 -> call start(rawTotalDx), turn 360 deg in-game, press F12 -> call finish(rawTotalDx).
class Turn360Calibrator {
public:
    struct Result {
        bool ok = false;
        double degPerCount = 0.0;
        uint64_t counts = 0;
        const char* error = nullptr;
    };

    static constexpr uint64_t kMinCounts = 100;
    static constexpr double kMinDegPerCount = 0.0005;
    static constexpr double kMaxDegPerCount = 2.0;

    void start(int64_t startRawDx)
    {
        active_ = true;
        startRawDx_ = startRawDx;
    }

    void cancel()
    {
        active_ = false;
        startRawDx_ = 0;
    }

    bool active() const { return active_; }

    uint64_t absCounts(int64_t nowRawDx) const
    {
        if (!active_) return 0;
        // Unsigned subtraction avoids signed overflow on extreme deltas.
        const uint64_t diff = static_cast<uint64_t>(nowRawDx) - static_cast<uint64_t>(startRawDx_);
        return (nowRawDx >= startRawDx_) ? diff : (0ull - diff);
    }

    Result finish(int64_t endRawDx)
    {
        if (!active_) {
            return {false, 0.0, 0, "calibration is not active"};
        }
        const uint64_t counts = absCounts(endRawDx);
        active_ = false;
        startRawDx_ = 0;

        if (counts < kMinCounts) {
            return {false, 0.0, counts, "too few mouse counts (<100) — turn a full 360 degrees before pressing F12"};
        }
        const double degPerCount = 360.0 / static_cast<double>(counts);
        if (!std::isfinite(degPerCount) || degPerCount < kMinDegPerCount || degPerCount > kMaxDegPerCount) {
            return {false, 0.0, counts, "computed sensitivity is out of sane range [0.0005, 2.0] deg/count"};
        }
        return {true, degPerCount, counts, nullptr};
    }

private:
    bool active_ = false;
    int64_t startRawDx_ = 0;
};

} // namespace rot_overlay
