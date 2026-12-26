#include "delay_estimator.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace rot_overlay {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kDegToRad = kPi / 180.0;
constexpr double kMinEventDeg = 0.12;
constexpr double kMaxDelayMs = 220.0;
constexpr double kStepMs = 2.0;
constexpr size_t kMaxEvents = 48;

} // namespace

void DelayEstimator::reset()
{
    hasPrev_ = false;
    prevTime_ = 0.0;
    prevLuma_.fill(0.0f);
    events_.clear();
    current_ = {};
    framesSinceSolve_ = 0;
}

bool DelayEstimator::estimateGlobalShift(const float prev[kGridPixels],
                                         const float curr[kGridPixels],
                                         double& outU,
                                         double& outV)
{
    // Robust integer block-matching (SAD) over the interior excluding borders and center crosshair,
    // followed by parabolic sub-pixel refinement. Handles large fast-flick shifts (+/-10 x +/-6 grid px)
    // without the phase-aliasing breakdown of single-step Lucas-Kanade.
    constexpr int kMaxU = 10;
    constexpr int kMaxV = 6;
    constexpr int kX0 = 10;
    constexpr int kX1 = static_cast<int>(kGridW) - 10;
    constexpr int kY0 = 6;
    constexpr int kY1 = static_cast<int>(kGridH) - 6;

    // Require enough spatial contrast so flat/loading screens never generate bogus events.
    double gradSum = 0.0;
    int validPx = 0;
    for (int y = kY0; y < kY1; ++y) {
        for (int x = kX0; x < kX1; ++x) {
            if (x >= 28 && x < 36 && y >= 14 && y < 22) continue;
            const size_t i = static_cast<size_t>(y) * kGridW + static_cast<size_t>(x);
            gradSum += std::fabs(static_cast<double>(prev[i + 1]) - static_cast<double>(prev[i - 1]))
                     + std::fabs(static_cast<double>(prev[i + kGridW]) - static_cast<double>(prev[i - kGridW]));
            ++validPx;
        }
    }
    if (validPx == 0 || (gradSum / validPx) < 0.015) {
        outU = 0.0;
        outV = 0.0;
        return false;
    }

    auto sadAt = [&](int du, int dv) -> double {
        double sum = 0.0;
        int cnt = 0;
        for (int y = kY0; y < kY1; ++y) {
            const int sy = y - dv;
            if (sy < 0 || sy >= static_cast<int>(kGridH)) continue;
            for (int x = kX0; x < kX1; ++x) {
                if (x >= 28 && x < 36 && y >= 14 && y < 22) continue;
                const int sx = x - du;
                if (sx < 0 || sx >= static_cast<int>(kGridW)) continue;
                const float a = prev[static_cast<size_t>(sy) * kGridW + static_cast<size_t>(sx)];
                const float b = curr[static_cast<size_t>(y) * kGridW + static_cast<size_t>(x)];
                sum += std::fabs(static_cast<double>(b) - static_cast<double>(a));
                ++cnt;
            }
        }
        return (cnt > 0) ? (sum / cnt) : 1e9;
    };

    // Pass 1: coarse stride-2 search for speed, then Pass 2: 3x3 fine integer refinement.
    int bestU = 0, bestV = 0;
    double bestSad = sadAt(0, 0);
    for (int dv = -kMaxV; dv <= kMaxV; dv += 2) {
        for (int du = -kMaxU; du <= kMaxU; du += 2) {
            if (du == 0 && dv == 0) continue;
            const double s = sadAt(du, dv);
            if (s < bestSad) {
                bestSad = s;
                bestU = du;
                bestV = dv;
            }
        }
    }
    const int cU = bestU, cV = bestV;
    for (int dv = std::max(-kMaxV, cV - 1); dv <= std::min(kMaxV, cV + 1); ++dv) {
        for (int du = std::max(-kMaxU, cU - 1); du <= std::min(kMaxU, cU + 1); ++du) {
            if (du == cU && dv == cV) continue;
            const double s = sadAt(du, dv);
            if (s < bestSad) {
                bestSad = s;
                bestU = du;
                bestV = dv;
            }
        }
    }

    // Parabolic sub-pixel refinement along U and V independently.
    double u = static_cast<double>(bestU);
    double v = static_cast<double>(bestV);
    if (bestU > -kMaxU && bestU < kMaxU) {
        const double sL = sadAt(bestU - 1, bestV);
        const double sR = sadAt(bestU + 1, bestV);
        const double denom = (sL - 2.0 * bestSad + sR);
        if (denom > 1e-6) {
            u += std::clamp(0.5 * (sL - sR) / denom, -0.5, 0.5);
        }
    }
    if (bestV > -kMaxV && bestV < kMaxV) {
        const double sU = sadAt(bestU, bestV - 1);
        const double sD = sadAt(bestU, bestV + 1);
        const double denom = (sU - 2.0 * bestSad + sD);
        if (denom > 1e-6) {
            v += std::clamp(0.5 * (sU - sD) / denom, -0.5, 0.5);
        }
    }

    // Reject ambiguous/occluded matches where best shift still looks very different.
    if (bestSad > 0.25) {
        outU = 0.0;
        outV = 0.0;
        return false;
    }
    outU = u;
    outV = v;
    return true;
}

DelayEstimate DelayEstimator::update(double captureTimeSec,
                                     const float luma[kGridPixels],
                                     double fovYDeg,
                                     double aspect,
                                     const MouseTracker& mouse)
{
    if (!hasPrev_) {
        std::memcpy(prevLuma_.data(), luma, sizeof(float) * kGridPixels);
        prevTime_ = captureTimeSec;
        hasPrev_ = true;
        return current_;
    }

    const double dt = captureTimeSec - prevTime_;
    if (dt <= 0.001 || dt > 0.25) {
        std::memcpy(prevLuma_.data(), luma, sizeof(float) * kGridPixels);
        prevTime_ = captureTimeSec;
        return current_;
    }

    double u = 0.0, v = 0.0;
    const bool validFlow = estimateGlobalShift(prevLuma_.data(), luma, u, v);
    std::memcpy(prevLuma_.data(), luma, sizeof(float) * kGridPixels);
    const double tPrev = prevTime_;
    prevTime_ = captureTimeSec;

    if (validFlow) {
        const double vfov = std::clamp(fovYDeg, 20.0, 140.0) * kDegToRad;
        const double tanY = std::tan(vfov * 0.5);
        const double tanX = tanY * std::max(0.5, aspect);
        // Rightward camera yaw shifts image features LEFT (u < 0); upward pitch shifts features DOWN (v > 0).
        const double yawImg = -std::atan((u / static_cast<double>(kGridW)) * 2.0 * tanX);
        const double pitchImg = std::atan((v / static_cast<double>(kGridH)) * 2.0 * tanY);
        const double magDeg = std::hypot(yawImg, pitchImg) / kDegToRad;
        if (magDeg >= kMinEventDeg) {
            events_.push_back(MotionEvent{tPrev, captureTimeSec, yawImg, pitchImg});
            while (events_.size() > kMaxEvents) {
                events_.pop_front();
            }
        }
    }

    current_.motionEvents = static_cast<uint32_t>(events_.size());
    if (events_.size() < 6 || (++framesSinceSolve_ < 2 && current_.locked)) {
        return current_;
    }
    framesSinceSolve_ = 0;

    // Cross-correlate observed camera shifts against timestamped raw mouse history over [0, 220] ms.
    mouse.snapshotHistory(mouseHistory_);
    const auto firstEvent = std::find_if(events_.begin(), events_.end(), [&](const MotionEvent& event) {
        return mouseHistory_.coversStart(event.tPrev - kMaxDelayMs * 0.001);
    });
    if (events_.end() - firstEvent < 6) {
        return current_;
    }
    const int steps = static_cast<int>(kMaxDelayMs / kStepMs);
    double bestScore = -1.0;
    double bestDelayMs = current_.delayMs;
    double prevScore = -1.0;
    double nextScore = -1.0;

    auto scoreDelay = [&](double dMs) -> double {
        const double dSec = dMs * 0.001;
        double dot = 0.0;
        double imgNorm = 0.0;
        double mouseNorm = 0.0;
        double errSum = 0.0;
        for (auto it = firstEvent; it != events_.end(); ++it) {
            const auto& ev = *it;
            const AngleDelta md = mouseHistory_.queryDeltaBetween(ev.tPrev - dSec, ev.tCurr - dSec);
            dot += md.yawRad * ev.yawImgRad + md.pitchRad * ev.pitchImgRad;
            imgNorm += ev.yawImgRad * ev.yawImgRad + ev.pitchImgRad * ev.pitchImgRad;
            mouseNorm += md.yawRad * md.yawRad + md.pitchRad * md.pitchRad;
            const double ey = md.yawRad - ev.yawImgRad;
            const double ep = md.pitchRad - ev.pitchImgRad;
            errSum += ey * ey + ep * ep;
        }
        if (imgNorm < 1e-8 || mouseNorm < 1e-8) {
            return -1.0;
        }
        // Combined normalized correlation minus scaled L2 penalty (handles slight sens mismatch gracefully).
        const double ncc = dot / std::sqrt(imgNorm * mouseNorm);
        const double nErr = errSum / (imgNorm + mouseNorm);
        return ncc - 0.15 * nErr;
    };

    std::vector<double> scores(static_cast<size_t>(steps + 1), -1.0);
    int bestIdx = 0;
    for (int i = 0; i <= steps; ++i) {
        const double dMs = static_cast<double>(i) * kStepMs;
        scores[static_cast<size_t>(i)] = scoreDelay(dMs);
        if (scores[static_cast<size_t>(i)] > bestScore) {
            bestScore = scores[static_cast<size_t>(i)];
            bestDelayMs = dMs;
            bestIdx = i;
        }
    }

    // Parabolic sub-step refinement when peak is strictly interior.
    if (bestIdx > 0 && bestIdx < steps) {
        prevScore = scores[static_cast<size_t>(bestIdx - 1)];
        nextScore = scores[static_cast<size_t>(bestIdx + 1)];
        const double denom = (prevScore - 2.0 * bestScore + nextScore);
        if (std::fabs(denom) > 1e-6) {
            const double frac = std::clamp(0.5 * (prevScore - nextScore) / denom, -0.5, 0.5);
            bestDelayMs = std::clamp((static_cast<double>(bestIdx) + frac) * kStepMs, 0.0, kMaxDelayMs);
        }
    }

    const double conf = std::clamp(bestScore, 0.0, 1.0);
    current_.confidence = conf;
    if (conf >= 0.65) {
        if (!current_.locked) {
            current_.delayMs = bestDelayMs;
        } else {
            current_.delayMs = current_.delayMs * 0.75 + bestDelayMs * 0.25;
        }
        current_.locked = true;
    }
    return current_;
}

} // namespace rot_overlay
