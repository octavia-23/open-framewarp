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
    lastCapture_ = period_ = wake_ = candidate_ = 0;
    stable_ = rejected_ = cadenceChanges_ = 0;
    hasPrev_ = false;
    prevTime_ = 0.0;
    prevLuma_.fill(0.0f);
    events_.clear();
    current_ = {};
    framesSinceSolve_ = 0;
    smoothedSensRatio_ = 1.0;
    hasSensRatio_ = false;
}

bool DelayEstimator::wantsProbe(double t)
{
    if (!std::isfinite(t) || t <= 0 || t == lastCapture_) return false;
    const double dt = t - lastCapture_;
    if (lastCapture_ && (dt < 0 || dt > 0.25)) reset();
    if (lastCapture_) {
        if (!period_) period_ = dt;
        if (std::abs(dt - period_) > 0.35 * period_) {
            if (++cadenceChanges_ >= 4) reset();
        } else {
            cadenceChanges_ = 0;
            period_ += 0.125 * (dt - period_);
        }
    }
    lastCapture_ = t;
    if (current_.locked && t - current_.lastReliableSec > 3.0) reset();
    if (current_.sleeping && t >= wake_) {
        current_.sleeping = false;
        hasPrev_ = false;
        events_.clear();
        current_.motionEvents = 0;
        stable_ = 0;
    }
    return !current_.sleeping;
}

bool DelayEstimator::distinctPeak(const double* scores, int count, int best)
{
    // 2 ms bins. Reject broad plateaus and aliases even at perfect correlation.
    if (scores[best] < 0.65) return false;
    for (int i = 0; i < count; ++i) {
        const int distance = std::abs(i - best);
        const double margin = scores[best] - scores[i];
        if ((distance >= 12 && margin < 0.018) || (distance == 5 && margin < 0.0015))
            return false;
    }
    return true;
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

bool DelayEstimator::estimateGlobalRotation(const float prev[kGridPixels],
                                            const float curr[kGridPixels],
                                            double fovYDeg,
                                            double aspect,
                                            double& outYawRad,
                                            double& outPitchRad)
{
    double u0 = 0.0, v0 = 0.0;
    if (!estimateGlobalShift(prev, curr, u0, v0)) {
        outYawRad = 0.0;
        outPitchRad = 0.0;
        return false;
    }

    const double vfov = std::clamp(fovYDeg, 20.0, 140.0) * kDegToRad;
    const double tanY = std::tan(vfov * 0.5);
    const double tanX = tanY * std::max(0.5, aspect);

    // Compute L1-gradient-weighted mean pinhole Jacobian over the sampled interior so the initial
    // angular seed from the translation SAD shift is already close to unbiased even at wide FOV.
    constexpr int kX0 = 10;
    constexpr int kX1 = static_cast<int>(kGridW) - 10;
    constexpr int kY0 = 6;
    constexpr int kY1 = static_cast<int>(kGridH) - 6;
    double numX = 0.0, denX = 0.0, numY = 0.0, denY = 0.0;
    for (int y = kY0; y < kY1; y += 2) {
        const double ny = (static_cast<double>(y) + 0.5) / static_cast<double>(kGridH) * 2.0 - 1.0;
        const double wy = 1.0 + (ny * tanY) * (ny * tanY);
        for (int x = kX0; x < kX1; x += 2) {
            if (x >= 28 && x < 36 && y >= 14 && y < 22) continue;
            const double nx = (static_cast<double>(x) + 0.5) / static_cast<double>(kGridW) * 2.0 - 1.0;
            const double wx = 1.0 + (nx * tanX) * (nx * tanX);
            const size_t i = static_cast<size_t>(y) * kGridW + static_cast<size_t>(x);
            const double gx = std::fabs(static_cast<double>(prev[i + 1]) - static_cast<double>(prev[i - 1]));
            const double gy = std::fabs(static_cast<double>(prev[i + kGridW]) - static_cast<double>(prev[i - kGridW]));
            numX += gx * wx;
            denX += gx;
            numY += gy * wy;
            denY += gy;
        }
    }
    const double jacX = (denX > 1e-6) ? (numX / denX) : 1.0;
    const double jacY = (denY > 1e-6) ? (numY / denY) : 1.0;
    double bestYaw = -(u0 / static_cast<double>(kGridW)) * 2.0 * tanX / jacX;
    double bestPitch = (v0 / static_cast<double>(kGridH)) * 2.0 * tanY / jacY;

    auto sampleBilinear = [&](double fx, double fy, double& outVal) -> bool {
        if (fx < 0.0 || fy < 0.0 || fx > static_cast<double>(kGridW - 1) || fy > static_cast<double>(kGridH - 1)) {
            return false;
        }
        const int x0 = static_cast<int>(fx);
        const int y0 = static_cast<int>(fy);
        const int x1 = std::min(x0 + 1, static_cast<int>(kGridW - 1));
        const int y1 = std::min(y0 + 1, static_cast<int>(kGridH - 1));
        const double dx = fx - static_cast<double>(x0);
        const double dy = fy - static_cast<double>(y0);
        const double p00 = prev[static_cast<size_t>(y0) * kGridW + static_cast<size_t>(x0)];
        const double p10 = prev[static_cast<size_t>(y0) * kGridW + static_cast<size_t>(x1)];
        const double p01 = prev[static_cast<size_t>(y1) * kGridW + static_cast<size_t>(x0)];
        const double p11 = prev[static_cast<size_t>(y1) * kGridW + static_cast<size_t>(x1)];
        outVal = (p00 * (1.0 - dx) + p10 * dx) * (1.0 - dy) +
                 (p01 * (1.0 - dx) + p11 * dx) * dy;
        return true;
    };

    // Exact 3D pinhole reprojection SAD using the same rotation convention as buildRotationMatrix / rot_warp.hlsl:
    // r_prev = r_curr * R_targetToRendered(dYaw, dPitch).
    auto sadAtRot = [&](double dyaw, double dpitch) -> double {
        const RotMatrix3x3 m = buildRotationMatrix(dyaw, dpitch);
        double sum = 0.0;
        int cnt = 0;
        for (int y = kY0; y < kY1; ++y) {
            const double ry = -((static_cast<double>(y) + 0.5) / static_cast<double>(kGridH) * 2.0 - 1.0) * tanY;
            for (int x = kX0; x < kX1; ++x) {
                if (x >= 28 && x < 36 && y >= 14 && y < 22) continue;
                const double rx = ((static_cast<double>(x) + 0.5) / static_cast<double>(kGridW) * 2.0 - 1.0) * tanX;
                const double px = rx * m.row0[0] + ry * m.row1[0] + m.row2[0];
                const double py = rx * m.row0[1] + ry * m.row1[1] + m.row2[1];
                const double pz = rx * m.row0[2] + ry * m.row1[2] + m.row2[2];
                if (pz <= 1e-4) continue;
                const double nx = (px / pz) / tanX;
                const double ny = -(py / pz) / tanY;
                const double fx = (nx + 1.0) * 0.5 * static_cast<double>(kGridW) - 0.5;
                const double fy = (ny + 1.0) * 0.5 * static_cast<double>(kGridH) - 0.5;
                double val = 0.0;
                if (sampleBilinear(fx, fy, val)) {
                    sum += std::fabs(static_cast<double>(curr[static_cast<size_t>(y) * kGridW + static_cast<size_t>(x)]) - val);
                    ++cnt;
                }
            }
        }
        return (cnt >= 64) ? (sum / static_cast<double>(cnt)) : 1e9;
    };

    double bestSad = sadAtRot(bestYaw, bestPitch);
    constexpr double kSteps[] = {0.04, 0.015, 0.005, 0.0015};
    for (double step : kSteps) {
        const double cy0 = bestYaw;
        const double cp0 = bestPitch;
        for (int ip = -1; ip <= 1; ++ip) {
            for (int iy = -1; iy <= 1; ++iy) {
                if (ip == 0 && iy == 0) continue;
                const double candY = cy0 + static_cast<double>(iy) * step;
                const double candP = cp0 + static_cast<double>(ip) * step;
                const double s = sadAtRot(candY, candP);
                if (s < bestSad) {
                    bestSad = s;
                    bestYaw = candY;
                    bestPitch = candP;
                }
            }
        }
    }

    if (bestSad > 0.25) {
        outYawRad = 0.0;
        outPitchRad = 0.0;
        return false;
    }
    outYawRad = bestYaw;
    outPitchRad = bestPitch;
    return true;
}

DelayEstimate DelayEstimator::update(double captureTimeSec,
                                     const float luma[kGridPixels],
                                     double fovYDeg,
                                     double aspect,
                                     const MouseTracker& mouse)
{
    if (!std::isfinite(captureTimeSec) || captureTimeSec <= prevTime_ || current_.sleeping)
        return current_;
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

    double yawImg = 0.0, pitchImg = 0.0;
    const bool validFlow = estimateGlobalRotation(prevLuma_.data(), luma, fovYDeg, aspect, yawImg, pitchImg);
    std::memcpy(prevLuma_.data(), luma, sizeof(float) * kGridPixels);
    const double tPrev = prevTime_;
    prevTime_ = captureTimeSec;

    if (validFlow) {
        const double magDeg = std::hypot(yawImg, pitchImg) / kDegToRad;
        if (magDeg >= kMinEventDeg) {
            events_.push_back(MotionEvent{tPrev, captureTimeSec, yawImg, pitchImg});
            while (events_.size() > kMaxEvents) {
                events_.pop_front();
            }
        }
    }

    // Re-scoring unchanged motion would renew a stale lock while stationary.
    if (events_.empty() || events_.back().tCurr != captureTimeSec) return current_;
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
    if (!distinctPeak(scores.data(), steps + 1, bestIdx)) {
        current_.sensValid = false;
        stable_ = 0;
        if (++rejected_ >= 6 && current_.locked) reset();
        return current_;
    }
    rejected_ = 0;
    if (!stable_ || std::abs(bestDelayMs - candidate_) > 6.0) {
        candidate_ = bestDelayMs;
        stable_ = 1;
        current_.sensValid = false;
        return current_;
    }
    candidate_ = 0.5 * (bestDelayMs + candidate_);
    ++stable_;
    current_.lastReliableSec = captureTimeSec;
    if (stable_ >= 6 && events_.size() >= 12 && lastCapture_ > 0 &&
        std::abs(candidate_ - current_.delayMs) < 3) {
        current_.sleeping = true;
        wake_ = lastCapture_ + 1.0;
    }
    if (!current_.locked) {
        current_.delayMs = candidate_;
    } else {
        current_.delayMs += std::clamp((candidate_ - current_.delayMs) * 0.25, -5.0, 5.0);
    }
    current_.locked = true;
    current_.sensValid = false;

    // Confidence-gated horizontal yaw sensitivity ratio (avoids FPS +/-90 deg pitch-clamp bias).
    if (current_.locked && conf >= 0.70) {
        const double dSec = current_.delayMs * 0.001;
        double dotYaw = 0.0;
        double mouseYawNorm = 0.0;
        double imgYawNorm = 0.0;
        uint32_t yawEvents = 0;
        for (auto it = firstEvent; it != events_.end(); ++it) {
            const auto& ev = *it;
            if (std::fabs(ev.yawImgRad) < 0.20 * kDegToRad) continue;
            const AngleDelta md = mouseHistory_.queryDeltaBetween(ev.tPrev - dSec, ev.tCurr - dSec);
            dotYaw += md.yawRad * ev.yawImgRad;
            mouseYawNorm += md.yawRad * md.yawRad;
            imgYawNorm += ev.yawImgRad * ev.yawImgRad;
            ++yawEvents;
        }
        if (yawEvents >= 8 && mouseYawNorm > 1e-5 && imgYawNorm > 1e-5) {
            const double yawCorr = dotYaw / std::sqrt(mouseYawNorm * imgYawNorm);
            const double ratio = dotYaw / mouseYawNorm;
            const double cfgSens = mouse.degPerCount();
            if (yawCorr >= 0.80 && std::isfinite(ratio) && ratio >= 0.1 && ratio <= 10.0 &&
                std::isfinite(cfgSens) && cfgSens > 0.0) {
                smoothedSensRatio_ = hasSensRatio_ ? (smoothedSensRatio_ * 0.8 + ratio * 0.2) : ratio;
                hasSensRatio_ = true;
                current_.sensRatio = smoothedSensRatio_;
                current_.suggestedDegPerCount = std::clamp(cfgSens * smoothedSensRatio_, 0.0001, 10.0);
                current_.sensValid = true;
            }
        }
    }
    return current_;
}

} // namespace rot_overlay
