#pragma once

#include "mouse_input.hpp"

#include <algorithm>
#include <cmath>

namespace rot_overlay {

// Keep the same field of view while moving and at rest. Sample within the
// captured image by limiting rotation to the pixels available in the crop.
inline constexpr float kWarpGuardZoom = 1.04f;

// Keep the Control correction small enough that its uncropped edge transition
// and the difference between the scene and the native reticle stay subtle.
inline AngleDelta limitControlRotation(AngleDelta delta, float tanHalfVerticalFov)
{
    constexpr double maxRadians = 0.75 * 3.14159265358979323846 / 180.0;
    const double magnitude = std::hypot(delta.yawRad, delta.pitchRad);
    if (!std::isfinite(magnitude) || magnitude < 1e-5) return {};
    const double limit = std::min(maxRadians, std::atan(0.014 * tanHalfVerticalFov));
    const double scale = std::min(1.0, limit / magnitude);
    return {delta.yawRad * scale, delta.pitchRad * scale};
}

// Limit the projected footprint, including diagonal turns. Budget is the
// permitted UV overhang at each edge. Keep full gain below the soft knee.
inline AngleDelta limitExposure(AngleDelta d, double tx, double ty, double zoom, double budget)
{
    if (budget <= 0 || std::hypot(d.yawRad,d.pitchRad) < 1e-7) return d;
    auto fits = [&](double gain) {
        const auto m = buildRotationMatrix(d.yawRad*gain,d.pitchRad*gain);
        for (double x : {-tx/zoom,tx/zoom}) for (double y : {-ty/zoom,ty/zoom}) {
            auto row = [&](int i) { return x*m.row0[i]+y*m.row1[i]+m.row2[i]; };
            const double z = row(2)*(1+2*budget);
            if (z <= 0 || std::abs(row(0)) > tx*z || std::abs(row(1)) > ty*z) return false;
        }
        return true;
    };
    if (fits(1.25)) return d;
    double lo = 0, hi = 1.25;
    for (int i=0; i<16; ++i) {
        const double mid = (lo+hi)*0.5;
        if (fits(mid)) lo=mid;
        else hi=mid;
    }
    if (!lo) return {};
    const double gain = lo*(0.8+0.2*std::tanh((1.0/lo-0.8)*5));
    return {d.yawRad*gain,d.pitchRad*gain};
}

inline AngleDelta fitRotationToFrame(AngleDelta delta, float tanX, float tanY,
                                      uint32_t width, uint32_t height)
{
    constexpr double maxRadians = 0.05235987755982989; // 3 degrees
    const double magnitude = std::hypot(delta.yawRad, delta.pitchRad);
    if (!std::isfinite(magnitude) || magnitude < 1e-5) return {};

    const float limitX = tanX * (1.0f - 1.0f / width);
    const float limitY = tanY * (1.0f - 1.0f / height);
    const float cornerX = tanX / kWarpGuardZoom;
    const float cornerY = tanY / kWarpGuardZoom;

    const auto fits = [&](double scale) {
        const auto r = buildRotationMatrix(delta.yawRad * scale, delta.pitchRad * scale);
        for (const float x : {-cornerX, cornerX}) {
            for (const float y : {-cornerY, cornerY}) {
                const float z = x * r.row0[2] + y * r.row1[2] + r.row2[2];
                const float sx = x * r.row0[0] + y * r.row1[0] + r.row2[0];
                const float sy = x * r.row0[1] + y * r.row1[1] + r.row2[1];
                if (z <= 1e-5f || std::fabs(sx) > z * limitX || std::fabs(sy) > z * limitY) return false;
            }
        }
        return true;
    };

    double high = std::min(1.0, maxRadians / magnitude);
    if (fits(high)) return {delta.yawRad * high, delta.pitchRad * high};

    // All rays are inside when each corner passes these linear clip-plane tests.
    // Keep the last known-good fit as we approach the boundary.
    double low = 0.0;
    for (int i = 0; i < 12; ++i) {
        const double mid = (low + high) * 0.5;
        if (fits(mid)) low = mid;
        else high = mid;
    }
    return {delta.yawRad * low, delta.pitchRad * low};
}

} // namespace rot_overlay
