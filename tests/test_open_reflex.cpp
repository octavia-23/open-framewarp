#include "open_reflex/frame_warp.hpp"
#include "open_reflex/latency_pacer.hpp"
#include "open_reflex/math.hpp"
#include "open_reflex/motion_pose.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <limits>
#include <vector>

using namespace open_reflex;

namespace {

int g_passed = 0;
int g_failed = 0;

void check(bool cond, const char* expr, int line)
{
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::cerr << "FAIL [line " << line << "]: " << expr << std::endl;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

constexpr float kPi = 3.14159265358979323846f;

Mat4 makePerspectiveLHReversedZ(float fovYRad, float aspect, float nearZ, float farZ)
{
    const float f = 1.0f / std::tan(fovYRad * 0.5f);
    Mat4 p{};
    p.m = {
        f / aspect, 0, 0, 0,
        0, f, 0, 0,
        0, 0, nearZ / (nearZ - farZ), 1,
        0, 0, (-nearZ * farZ) / (nearZ - farZ), 0
    };
    return p;
}

// World-to-view matrix (row-vector convention: view = world * V) for yaw around Y and world position pos.
Mat4 makeViewYaw(float yawDeg, Vec3 pos)
{
    const float rad = yawDeg * (kPi / 180.0f);
    const float c = std::cos(rad);
    const float s = std::sin(rad);
    Mat4 v{};
    v.m = {
        c,  0, s, 0,
        0,  1, 0, 0,
        -s, 0, c, 0,
        -(pos.x * c - pos.z * s), -pos.y, -(pos.x * s + pos.z * c), 1
    };
    return v;
}

void testMotionPose()
{
    MotionGrid grid{1920, 1080, 64, 36, 0.6f};
    std::array<MotionSample, 64 * 36> samples{};
    const float focal = grid.height / (2 * grid.tanHalfFovY);
    for (bool rotationOnly : {false, true}) {
        grid.rotationOnly = rotationOnly;
        const auto truth = makeViewYaw(4, rotationOnly ? Vec3{} : Vec3{0.08f, -0.03f, 0.04f});
        for (unsigned i = 0; i < samples.size(); ++i) {
            const float x = float(i % 64) * 30 + 15 - 960;
            const float y = 540 - (float(i / 64) * 30 + 15);
            const float z = 1.0f + (i % 23);
            const auto p = transform({x * z / focal, y * z / focal, z, 1}, truth);
            auto& m = samples[i];
            const float noise = 0.05f * (static_cast<int>(i % 5) - 2);
            m = {focal * p.x / p.z - x + noise, y - focal * p.y / p.z - noise,
                 rotationOnly ? 0.f : z, 1};
            if (i % 3 == 0) { m.dx += 120; m.dy -= 90; }
            if (i % 17 == 0) m.confidence = 0;
        }
        MotionPose pose{};
        CHECK(estimateMotionPose(grid, samples, pose));
        CHECK(pose.inliers > 1400 && pose.inliers < 1500);
        CHECK(pose.rmsPixels < 0.12);
        CHECK(nearlyEqual(pose.renderedToTargetView, truth, 0.0005f));
        std::cout << (rotationOnly ? "Rotation" : "Rigid") << " motion estimate: "
                  << pose.inliers << "/" << pose.valid << " inliers, RMS " << pose.rmsPixels << " px\n";
        for (unsigned i = 0; i < samples.size(); ++i) {
            samples[i].dx = static_cast<float>((i * 157) % 600) - 300;
            samples[i].dy = static_cast<float>((i * 293) % 400) - 200;
        }
        CHECK(!estimateMotionPose(grid, samples, pose));
        CHECK(nearlyEqual(pose.renderedToTargetView, Mat4::identity()));
    }
    MotionPose pose{};
    CHECK(!estimateMotionPose(grid, {}, pose));
    samples.fill({});
    grid.rotationOnly = false;
    CHECK(!estimateMotionPose(grid, samples, pose));
    grid.rotationOnly = true;
    CHECK(estimateMotionPose(grid, samples, pose));
    CHECK(nearlyEqual(pose.renderedToTargetView, Mat4::identity()));
}

void testMotionPoseEdgeCases()
{
    MotionGrid grid{1920, 1080, 64, 36, 0.6f};
    const float focal = grid.height / (2.0f * grid.tanHalfFovY);
    std::vector<MotionSample> samples(64 * 36);

    auto fillScene = [&](const Mat4& truth, bool rotationOnly, float zScale, float outlierMod,
                         float coherentDx, float coherentDy, bool coherentSlab) {
        for (unsigned i = 0; i < samples.size(); ++i) {
            const float col = static_cast<float>(i % 64);
            const float row = static_cast<float>(i / 64);
            const float x = col * 30.0f + 15.0f - 960.0f;
            const float y = 540.0f - (row * 30.0f + 15.0f);
            const float z = (1.0f + (i % 23)) * zScale;
            const auto p = transform({x * z / focal, y * z / focal, z, 1.0f}, truth);
            const float noise = 0.04f * (static_cast<int>(i % 5) - 2);
            samples[i] = {focal * p.x / p.z - x + noise, y - focal * p.y / p.z - noise,
                          rotationOnly ? 0.0f : z, 1.0f};
            if (coherentSlab) {
                // Coherent dynamic foreground object covering ~35% of screen (top-left/center-left).
                if (col < 28 && row < 28) {
                    samples[i].dx += coherentDx;
                    samples[i].dy += coherentDy;
                    samples[i].viewZ = rotationOnly ? 0.0f : 0.6f * zScale;
                }
            } else if (outlierMod > 0.0f && (i % 20) < static_cast<unsigned>(outlierMod * 20.0f)) {
                // High outlier ratio distributed across all quadrants.
                samples[i].dx += 140.0f * ((i % 2) ? 1.0f : -1.0f);
                samples[i].dy -= 95.0f * ((i % 3) ? 1.0f : -1.0f);
            }
        }
    };

    // 1. High outlier ratio (45%) in both 6-DoF and 3-DoF + deterministic reproducibility.
    for (bool rotationOnly : {false, true}) {
        grid.rotationOnly = rotationOnly;
        const auto truth = makeViewYaw(3.5f, rotationOnly ? Vec3{} : Vec3{0.06f, -0.02f, 0.03f});
        fillScene(truth, rotationOnly, 1.0f, 0.45f, 0.0f, 0.0f, false);
        MotionPose p1{}, p2{};
        CHECK(estimateMotionPose(grid, samples, p1));
        CHECK(estimateMotionPose(grid, samples, p2));
        CHECK(p1.inliers > 1200 && p1.rmsPixels < 0.15);
        CHECK(nearlyEqual(p1.renderedToTargetView, truth, 0.001f));
        // Bit-identical deterministic output.
        CHECK(p1.valid == p2.valid && p1.inliers == p2.inliers && p1.rmsPixels == p2.rmsPixels);
        CHECK(p1.renderedToTargetView.m == p2.renderedToTargetView.m);
        std::cout << (rotationOnly ? "Rotation" : "Rigid") << " 45% outlier estimate: "
                  << p1.inliers << "/" << p1.valid << " inliers, RMS " << p1.rmsPixels << " px\n";
    }

    // 2. Coherent dynamic foreground slab (~34% area) must NOT hijack the background fit.
    grid.rotationOnly = false;
    const auto slabTruth = makeViewYaw(2.5f, {0.05f, 0.0f, -0.02f});
    fillScene(slabTruth, false, 1.0f, 0.0f, 60.0f, -35.0f, true);
    MotionPose slabPose{};
    CHECK(estimateMotionPose(grid, samples, slabPose));
    CHECK(nearlyEqual(slabPose.renderedToTargetView, slabTruth, 0.001f));

    // 3. Depth scale invariance (cm scale & km scale).
    for (float zScale : {0.01f, 1000.0f}) {
        const auto truth = makeViewYaw(2.0f, {0.05f * zScale, -0.02f * zScale, 0.03f * zScale});
        fillScene(truth, false, zScale, 0.25f, 0.0f, 0.0f, false);
        MotionPose pose{};
        CHECK(estimateMotionPose(grid, samples, pose));
        CHECK(relativeRotationDegrees(pose.renderedToTargetView, truth) < 0.05f);
        const float txErr = std::fabs(pose.renderedToTargetView.m[12] - truth.m[12]) / zScale;
        const float tyErr = std::fabs(pose.renderedToTargetView.m[13] - truth.m[13]) / zScale;
        const float tzErr = std::fabs(pose.renderedToTargetView.m[14] - truth.m[14]) / zScale;
        CHECK(txErr < 0.005f && tyErr < 0.005f && tzErr < 0.005f);
    }

    // 4. Strong parallax rejected in rotation-only mode.
    grid.rotationOnly = true;
    fillScene(makeViewYaw(0.0f, {0.5f, 0.0f, 0.0f}), false, 1.0f, 0.0f, 0.0f, 0.0f, false);
    MotionPose parallaxPose{};
    CHECK(!estimateMotionPose(grid, samples, parallaxPose));
    CHECK(nearlyEqual(parallaxPose.renderedToTargetView, Mat4::identity()));

    // 5. Degenerate / insufficient / missing-quadrant / collinear / NaN/Inf/FLT_MAX inputs.
    grid.rotationOnly = false;
    samples.assign(samples.size(), {});
    // Only 12 valid samples -> rejected.
    for (unsigned i = 0; i < 12; ++i) {
        samples[i] = {0.0f, 0.0f, 5.0f, 1.0f};
    }
    MotionPose badPose{};
    CHECK(!estimateMotionPose(grid, samples, badPose));
    CHECK(nearlyEqual(badPose.renderedToTargetView, Mat4::identity()));

    // 100 valid samples all in 3 quadrants (missing bottom-right) -> rejected.
    samples.assign(samples.size(), {});
    for (unsigned r = 0; r < 36; ++r) {
        for (unsigned c = 0; c < 64; ++c) {
            if (r >= 18 && c >= 32) continue;
            samples[r * 64 + c] = {0.0f, 0.0f, 5.0f, 1.0f};
        }
    }
    CHECK(!estimateMotionPose(grid, samples, badPose));

    // Collinear single row -> rejected.
    MotionGrid lineGrid{1920, 1080, 64, 1, 0.6f};
    std::vector<MotionSample> lineSamples(64, {0.0f, 0.0f, 5.0f, 1.0f});
    CHECK(!estimateMotionPose(lineGrid, lineSamples, badPose));

    // Invalid grid parameters (zero, mismatched, NaN/Inf fov or tolerance).
    MotionGrid badGrid = grid;
    badGrid.tanHalfFovY = std::numeric_limits<float>::quiet_NaN();
    CHECK(!estimateMotionPose(badGrid, samples, badPose));
    badGrid = grid;
    badGrid.tolerancePixels = -1.0f;
    CHECK(!estimateMotionPose(badGrid, samples, badPose));
    badGrid = grid;
    badGrid.rows = 10;
    CHECK(!estimateMotionPose(badGrid, samples, badPose));

    // NaN/Inf/FLT_MAX/out-of-range confidence samples are skipped safely without NaN pose.
    fillScene(makeViewYaw(2.0f, {0.04f, 0.0f, 0.0f}), false, 1.0f, 0.0f, 0.0f, 0.0f, false);
    const float qNaN = std::numeric_limits<float>::quiet_NaN();
    const float pInf = std::numeric_limits<float>::infinity();
    const float fltMax = std::numeric_limits<float>::max();
    samples[0].dx = qNaN;
    samples[1].dy = pInf;
    samples[2].viewZ = -3.0f;
    samples[3].viewZ = fltMax;
    samples[4].confidence = 1.5f;
    samples[5].confidence = qNaN;
    MotionPose cleanPose{};
    CHECK(estimateMotionPose(grid, samples, cleanPose));
    CHECK(isFinite(cleanPose.renderedToTargetView));

    // 6. CPU timing benchmark (clean, 33% outlier, 45% outlier).
    for (float ratio : {0.0f, 0.35f, 0.45f}) {
        fillScene(makeViewYaw(3.0f, {0.05f, -0.02f, 0.02f}), false, 1.0f, ratio, 0.0f, 0.0f, false);
        constexpr int kIters = 100;
        const auto t0 = std::chrono::steady_clock::now();
        int ok = 0;
        for (int i = 0; i < kIters; ++i) {
            MotionPose p{};
            ok += estimateMotionPose(grid, samples, p) ? 1 : 0;
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double us = std::chrono::duration<double, std::micro>(t1 - t0).count() / kIters;
        CHECK(ok == kIters);
        std::cout << "MotionPose 6-DoF (" << static_cast<int>(ratio * 100)
                  << "% outliers): " << std::fixed << std::setprecision(1) << us << " us/call\n";
    }
    std::cout << std::defaultfloat;
}

void testPoseFilterProfilesAndBenchmark()
{
    const Mat4 proj = makePerspectiveLHReversedZ(60.0f * (kPi / 180.0f), 16.0f / 9.0f, 0.1f, 200.0f);

    struct ProfileStats {
        double maeDeg = 0.0;
        double peakErrDeg = 0.0;
        int settleFrames = -1;
        double usPerCall = 0.0;
    };

    auto evalProfile = [&](const char* name,
                           const std::vector<double>& dts,
                           auto yawFn,
                           double fixedLead,
                           bool checkJitterBeat,
                           bool checkNoOvershoot,
                           double maxAllowedPeakErrDeg) {
        std::vector<double> times(dts.size() + 1, 0.0);
        for (size_t i = 0; i < dts.size(); ++i) times[i + 1] = times[i] + dts[i];

        auto runOne = [&](bool filtered) -> ProfileStats {
            CameraPredictor filter;
            CameraState prior{makeViewYaw(static_cast<float>(yawFn(times[0], 0)), {}), proj};
            double sumErr = 0.0, peakErr = 0.0;
            std::vector<double> errs(dts.size(), 0.0);
            const auto t0 = std::chrono::steady_clock::now();
            for (size_t i = 0; i < dts.size(); ++i) {
                const double t = times[i + 1];
                const double dt = dts[i];
                const double lead = fixedLead > 0.0 ? fixedLead : dt;
                const CameraState curr{makeViewYaw(static_cast<float>(yawFn(t, i + 1)), {}), proj};
                const CameraState truth{makeViewYaw(static_cast<float>(yawFn(t + lead, i + 1)), {}), proj};
                const CameraState pred = filtered
                    ? filter.update(curr, t, lead)
                    : predictCamera(prior, curr, static_cast<float>(lead / dt));
                CHECK(isFinite(pred.worldToView));
                const double err = relativeRotationDegrees(pred.worldToView, truth.worldToView);
                errs[i] = err;
                sumErr += err;
                peakErr = std::max(peakErr, err);
                prior = curr;
            }
            const auto t1 = std::chrono::steady_clock::now();
            // Settling frame: first frame after which remaining error stays <= 0.15 deg.
            int settle = static_cast<int>(errs.size());
            for (size_t i = 0; i < errs.size(); ++i) {
                bool ok = true;
                for (size_t j = i; j < errs.size(); ++j) {
                    if (errs[j] > 0.15) { ok = false; break; }
                }
                if (ok) { settle = static_cast<int>(i); break; }
            }
            return {sumErr / dts.size(), peakErr, settle,
                    std::chrono::duration<double, std::micro>(t1 - t0).count() / dts.size()};
        };

        const auto lin = runOne(false);
        const auto flt = runOne(true);
        std::cout << std::left << std::setw(24) << name << std::right << std::fixed
                  << std::setprecision(4)
                  << " | lin MAE=" << lin.maeDeg << " peak=" << lin.peakErrDeg
                  << " set=" << std::setw(3) << lin.settleFrames << "f (" << std::setprecision(2) << lin.usPerCall << "us)"
                  << std::setprecision(4)
                  << " | flt MAE=" << flt.maeDeg << " peak=" << flt.peakErrDeg
                  << " set=" << std::setw(3) << flt.settleFrames << "f (" << std::setprecision(2) << flt.usPerCall << "us)\n";
        std::cout << std::defaultfloat;
        if (checkJitterBeat) CHECK(flt.maeDeg < lin.maeDeg * 0.5);
        if (checkNoOvershoot) CHECK(flt.peakErrDeg <= maxAllowedPeakErrDeg);
    };

    // 1. Stationary jitter (±0.1 deg alternating at 120 Hz)
    {
        std::vector<double> dts(120, 1.0 / 120.0);
        evalProfile("stationary_jitter_120hz", dts,
                    [](double, size_t idx) { return (idx % 2) ? 0.1 : -0.1; },
                    0.0, true, true, 0.35);
    }
    // 2. Slow pan (30 deg/s at 120 Hz)
    {
        std::vector<double> dts(90, 1.0 / 120.0);
        evalProfile("slow_pan_30dps_120hz", dts,
                    [](double t, size_t) { return 30.0 * t; },
                    0.0, false, true, 0.30);
    }
    // 3. Rapid flick with noise (0 -> 360 deg/s -> stop at 120 Hz)
    {
        std::vector<double> dts(90, 1.0 / 120.0);
        evalProfile("rapid_flick_360dps", dts,
                    [](double t, size_t idx) {
                        double base = (t < 0.1) ? 0.0 : (t < 0.35 ? 360.0 * (t - 0.1) : 360.0 * 0.25);
                        return base + 0.05 * ((idx % 2) ? 1.0 : -1.0);
                    },
                    0.0, false, true, 3.25);
    }
    // 4. Rapid direction reversal (+180 -> -180 -> +180 deg/s at 120 Hz)
    {
        std::vector<double> dts(90, 1.0 / 120.0);
        evalProfile("reversal_180dps_120hz", dts,
                    [](double t, size_t) {
                        if (t < 0.25) return 180.0 * t;
                        if (t < 0.50) return 45.0 - 180.0 * (t - 0.25);
                        return 180.0 * (t - 0.50);
                    },
                    0.0, false, true, 3.25);
    }
    // 5. Abrupt stop (180 deg/s -> 0 at 120 Hz)
    {
        std::vector<double> dts(60, 1.0 / 120.0);
        evalProfile("abrupt_stop_180dps", dts,
                    [](double t, size_t) { return (t < 0.25) ? 180.0 * t : 45.0; },
                    0.0, false, true, 1.75);
    }
    // 6. Variable dt oscillation (4 ms / 16 ms / 33 ms) noisy flick + stop
    {
        std::vector<double> dts;
        for (int i = 0; i < 30; ++i) {
            dts.push_back(0.004);
            dts.push_back(0.016);
            dts.push_back(0.033);
        }
        evalProfile("var_dt_4_16_33_flick", dts,
                    [](double t, size_t idx) {
                        double base = (t < 0.15) ? 0.0 : (t < 0.55 ? 240.0 * (t - 0.15) : 96.0);
                        return base + 0.04 * ((idx % 2) ? 1.0 : -1.0);
                    },
                    0.016, false, true, 4.25);
    }

    // Frame-rate invariance & zero-overshoot step invariant across 60 / 120 / 240 Hz.
    for (int hz : {60, 120, 240}) {
        CameraPredictor filter;
        const double dt = 1.0 / hz;
        double maxPredDeltaDeg = 0.0;
        const double stepDeg = 360.0 * dt;
        int settleIdx = -1;
        for (int i = 0; i <= hz / 2; ++i) {
            const float yaw = static_cast<float>(360.0 * (i * dt));
            const CameraState curr{makeViewYaw(yaw, {}), proj};
            const CameraState pred = filter.update(curr, i * dt, dt);
            if (i == 0) continue;
            const double delta = relativeRotationDegrees(pred.worldToView, curr.worldToView);
            maxPredDeltaDeg = std::max(maxPredDeltaDeg, delta);
            if (settleIdx < 0 && std::fabs(delta - stepDeg) <= 0.05 * stepDeg) {
                settleIdx = i;
            }
        }
        // Strictly overshoot-free on a noiseless velocity step.
        CHECK(maxPredDeltaDeg <= stepDeg + 0.02);
        // Settles to within 5% in <= 45 ms across all refresh rates (60/120/240 Hz).
        CHECK(settleIdx >= 0 && settleIdx * dt <= 0.045);
    }

    // Small-angle precision (atan2 vs acos).
    {
        const Mat4 a = makeViewYaw(0.0f, {});
        const Mat4 b = makeViewYaw(0.005f, {});
        const float deg = relativeRotationDegrees(a, b);
        CHECK(std::fabs(deg - 0.005f) < 0.0005f);
    }

    // Edge cases: NaN/Inf timestamps, leadSeconds, bounds, non-monotonic/stall dt, cuts.
    {
        CameraPredictor filter;
        const CameraState c0{makeViewYaw(0.0f, {}), proj};
        const CameraState c1{makeViewYaw(1.0f, {}), proj};
        const CameraState c2{makeViewYaw(2.0f, {}), proj};
        const float qNaN = std::numeric_limits<float>::quiet_NaN();
        const float pInf = std::numeric_limits<float>::infinity();
        const double dNaN = std::numeric_limits<double>::quiet_NaN();
        const double dInf = std::numeric_limits<double>::infinity();

        // Warm up.
        filter.update(c0, 0.0, 1.0 / 120.0);
        // Non-finite leadSeconds returns camera unchanged without corrupting state.
        CHECK(nearlyEqual(filter.update(c1, 1.0 / 120.0, dNaN).worldToView, c1.worldToView));
        CHECK(nearlyEqual(filter.update(c2, 2.0 / 120.0, dInf).worldToView, c2.worldToView));
        // Negative/zero leadSeconds keeps filter warm and returns camera unchanged.
        CHECK(nearlyEqual(filter.update(c2, 3.0 / 120.0, -0.01).worldToView, c2.worldToView));
        CHECK(nearlyEqual(filter.update(c2, 4.0 / 120.0, 0.0).worldToView, c2.worldToView));

        // NaN maxAngleDeg / maxTranslation clamp cleanly to zero extrapolation.
        const CameraState nanClamp = predictCamera(c0, c1, 1.0f, qNaN, qNaN);
        CHECK(isFinite(nanClamp.worldToView));
        CHECK(nearlyEqual(nanClamp.worldToView, c1.worldToView));

        // +Inf maxAngleDeg on huge alpha stays finite.
        const CameraState infAngle = predictCamera(c0, c1, 5.0f, pInf, pInf);
        CHECK(isFinite(infAngle.worldToView));

        // NaN timeSeconds resets cleanly.
        CHECK(nearlyEqual(filter.update(c0, dNaN, 1.0 / 120.0).worldToView, c0.worldToView));
        // Sub-threshold dt (50 us) restarts cleanly.
        filter.update(c0, 1.0, 1.0 / 120.0);
        CHECK(nearlyEqual(filter.update(c1, 1.00005, 1.0 / 120.0).worldToView, c1.worldToView));
        // Non-monotonic backward dt (-5 ms) restarts cleanly.
        CHECK(nearlyEqual(filter.update(c2, 0.995, 1.0 / 120.0).worldToView, c2.worldToView));
        // Stall dt (250 ms > 0.1 s) restarts cleanly.
        CHECK(nearlyEqual(filter.update(c1, 1.245, 1.0 / 120.0).worldToView, c1.worldToView));
        // Large camera cut (> 45 deg) resets cleanly.
        const CameraState cut{makeViewYaw(60.0f, {}), proj};
        CHECK(nearlyEqual(filter.update(cut, 1.253, 1.0 / 120.0).worldToView, cut.worldToView));
        // NaN viewToClip resets cleanly.
        CameraState badProj = c0;
        badProj.viewToClip.m[0] = qNaN;
        CHECK(!isFinite(filter.update(badProj, 1.261, 1.0 / 120.0).viewToClip));
        // Recovery after NaN projection.
        CHECK(nearlyEqual(filter.update(c0, 1.270, 1.0 / 120.0).worldToView, c0.worldToView));
    }
}

void testMatrixPrecisionAndRoundTrip()
{
    const Mat4 proj = makePerspectiveLHReversedZ(60.0f * (kPi / 180.0f), 16.0f / 9.0f, 0.1f, 500.0f);
    // Large world coordinates (1,000,000 m) test camera-relative cancellation.
    const Vec3 basePos{1000000.0f, 250.0f, -500000.0f};
    const CameraState rendered{makeViewYaw(0.0f, basePos), proj};
    const CameraState target{makeViewYaw(4.0f, {basePos.x + 0.12f, basePos.y, basePos.z}), proj};

    WarpMatrixBuffer buf{};
    CHECK(buildWarpMatrices(target, rendered, buf));

    const Mat4 prod = multiply(buf.targetToRendered, buf.renderedToTarget);
    CHECK(nearlyEqual(prod, Mat4::identity(), 1e-4f));

    // Verify a world point 20 m ahead projects consistently through M.
    const Vec4 worldPt{basePos.x + 1.5f, basePos.y - 0.5f, basePos.z + 20.0f, 1.0f};
    const Vec4 rClip = transform(transform(worldPt, rendered.worldToView), rendered.viewToClip);
    const Vec4 tClip = transform(transform(worldPt, target.worldToView), target.viewToClip);
    const Vec4 backToR = transform(tClip, buf.targetToRendered);
    CHECK(std::fabs(backToR.x / backToR.w - rClip.x / rClip.w) < 1e-3f);
    CHECK(std::fabs(backToR.y / backToR.w - rClip.y / rClip.w) < 1e-3f);

    const float angle = relativeRotationDegrees(target.worldToView, rendered.worldToView);
    CHECK(std::fabs(angle - 4.0f) < 0.05f);
}

void testInvalidAndSingularMatrices()
{
    CameraState bad{};
    bad.worldToView.m.fill(0.0f); // Singular
    CameraState ok{makeViewYaw(0.0f, {}), makePerspectiveLHReversedZ(1.0f, 1.77f, 0.1f, 100.0f)};

    WarpMatrixBuffer buf{};
    CHECK(!buildWarpMatrices(bad, ok, buf));
    CHECK(nearlyEqual(buf.targetToRendered, Mat4::identity(), 1e-6f));
    CHECK(nearlyEqual(buf.renderedToTarget, Mat4::identity(), 1e-6f));

    CameraState nanCam = ok;
    nanCam.viewToClip.m[0] = std::numeric_limits<float>::quiet_NaN();
    CHECK(!buildWarpMatrices(nanCam, ok, buf));

    // Relative pivot conditioning in invert(): tiny well-conditioned matrix succeeds,
    // while large-scale nearly rank-deficient matrix is rejected as singular.
    Mat4 tiny{};
    tiny.m.fill(0.0f);
    tiny.at(0, 0) = tiny.at(1, 1) = tiny.at(2, 2) = tiny.at(3, 3) = 1e-13f;
    Mat4 tinyInv{};
    CHECK(invert(tiny, tinyInv));
    CHECK(std::fabs(tinyInv.at(0, 0) - 1e13f) < 1e8f);

    // Row 1 is row 0 perturbed by 1e-14 relative to row scale (1e8) -> singular.
    Mat4 illScaled = Mat4::identity();
    illScaled.at(0, 0) = 1e8f;
    illScaled.at(0, 1) = 1e8f;
    illScaled.at(1, 0) = 1e8f;
    illScaled.at(1, 1) = 1e8f;
    Mat4 illInv{};
    CHECK(!invert(illScaled, illInv));
}

void testDepthAtInfinity()
{
    Mat4 projection = makePerspectiveLHReversedZ(1.0f, 1.77f, 0.1f, 100.0f);
    projection.at(2, 2) = 0.0f;
    projection.at(3, 2) = 0.1f;
    const CameraState rendered{makeViewYaw(0.0f, {}), projection};
    const CameraState rotated{makeViewYaw(2.0f, {}), projection};
    const CameraState moved{makeViewYaw(2.0f, {0.02f, 0.01f, -0.03f}), projection};
    WarpMatrixBuffer rotationOnly{};
    WarpMatrixBuffer rotationAndTranslation{};
    CHECK(buildWarpMatrices(rotated, rendered, rotationOnly));
    CHECK(buildWarpMatrices(moved, rendered, rotationAndTranslation));
    for (float x : {-0.9f, 0.0f, 0.9f}) {
        const Vec4 sky{x, 0.2f, 0.0f, 1.0f};
        const Vec4 reference = transform(sky, rotationOnly.renderedToTarget);
        const Vec4 projected = transform(sky, rotationAndTranslation.renderedToTarget);
        CHECK(projected.w > 0.0f);
        CHECK(std::fabs(projected.z) < 1e-5f * projected.w);
        CHECK(std::fabs(reference.x / reference.w - projected.x / projected.w) < 1e-6f);
        CHECK(std::fabs(reference.y / reference.w - projected.y / projected.w) < 1e-6f);
    }
}

void testProjectionJitter()
{
    const Mat4 projection = makePerspectiveLHReversedZ(1.0f, 1.77f, 0.1f, 100.0f);
    WarpDispatchConfig config{1920, 1080};
    config.renderedCamera = {makeViewYaw(0.0f, {}), projection};
    config.targetCamera = {makeViewYaw(1.0f, {}), projection};
    const auto expected = planFrameWarp(config);
    config.renderedProjectionJitter = {0.0005f, -0.0003f};
    config.targetProjectionJitter = {-0.0001f, 0.0006f};
    config.renderedCamera.viewToClip.at(2, 0) += config.renderedProjectionJitter.x;
    config.renderedCamera.viewToClip.at(2, 1) += config.renderedProjectionJitter.y;
    config.targetCamera.viewToClip.at(2, 0) += config.targetProjectionJitter.x;
    config.targetCamera.viewToClip.at(2, 1) += config.targetProjectionJitter.y;
    const auto corrected = planFrameWarp(config);
    CHECK(corrected.valid && corrected.path == expected.path);
    CHECK(nearlyEqual(corrected.constants.targetToRendered, expected.constants.targetToRendered));
    CHECK(nearlyEqual(corrected.constants.renderedToTarget, expected.constants.renderedToTarget));

    config.targetCamera.worldToView = config.renderedCamera.worldToView;
    CHECK(planFrameWarp(config).path == WarpPath::Passthrough);
    config.targetCamera.worldToView = makeViewYaw(0.0f, {0.1f, 0, 0});
    config.historyConfidenceInAlpha = true;
    CHECK(!(planFrameWarp(config).constants.flags & kWarpHistoryConfidence));
    config.historyCamera = config.renderedCamera;
    config.historyProjectionJitter = config.renderedProjectionJitter;
    const auto history = planFrameWarp(config);
    CHECK(history.constants.flags & kWarpHistoryConfidence);
    CHECK(nearlyEqual(history.constants.renderedToHistory, Mat4::identity()));
}

void testPathSelectionAndPlan()
{
    const Mat4 proj = makePerspectiveLHReversedZ(60.0f * (kPi / 180.0f), 16.0f / 9.0f, 0.1f, 200.0f);
    WarpDispatchConfig cfg{};
    cfg.width = 1920;
    cfg.height = 1080;
    cfg.renderedCamera = {makeViewYaw(0.0f, {}), proj};
    cfg.targetCamera = cfg.renderedCamera;

    // Invalid size
    WarpDispatchConfig badCfg = cfg;
    badCfg.width = 0;
    CHECK(!planFrameWarp(badCfg).valid);

    // Identical camera -> Passthrough
    WarpPlan p0 = planFrameWarp(cfg);
    CHECK(p0.valid && p0.path == WarpPath::Passthrough);
    CHECK(p0.constants.depthSize[0] == 1920 && p0.constants.depthSize[1] == 1080);

    // Small rotation (1 deg) -> Gather
    cfg.targetCamera = {makeViewYaw(1.0f, {}), proj};
    WarpPlan p1 = planFrameWarp(cfg);
    CHECK(p1.valid && p1.path == WarpPath::Gather);
    CHECK(p1.rotationDeg > 0.9f && p1.rotationDeg < 1.1f);

    cfg.targetCamera = {makeViewYaw(0.0f, {0.05f, 0.0f, 0.0f}), proj};
    CHECK(planFrameWarp(cfg).path == WarpPath::ScatterResolve);
    cfg.targetCamera = {makeViewYaw(0.0f, {0.0f, 0.0f, -0.05f}), proj};
    CHECK(planFrameWarp(cfg).path == WarpPath::ScatterResolve);

    // Large rotation (4 deg) -> ScatterResolve
    cfg.targetCamera = {makeViewYaw(4.0f, {}), proj};
    WarpPlan p2 = planFrameWarp(cfg);
    CHECK(p2.valid && p2.path == WarpPath::ScatterResolve);

    // Async matrix buffer -> always ScatterResolve even on identical cameras
    cfg.targetCamera = cfg.renderedCamera;
    cfg.options.useAsyncMatrixBuffer = true;
    CHECK(planFrameWarp(cfg).path == WarpPath::ScatterResolve);

    // Layout contract offsets matching GLSL std140 & HLSL cbuffer
    CHECK(offsetof(WarpConstants, targetToRendered) == 0);
    CHECK(offsetof(WarpConstants, renderedToTarget) == 64);
    CHECK(offsetof(WarpConstants, outputSize) == 128);
    CHECK(offsetof(WarpConstants, flags) == 172);
}

void testPosePredictionClamping()
{
    const Mat4 proj = makePerspectiveLHReversedZ(60.0f * (kPi / 180.0f), 16.0f / 9.0f, 0.1f, 200.0f);
    const CameraState prev{makeViewYaw(0.0f, {0, 0, 0}), proj};
    const CameraState curr{makeViewYaw(2.0f, {0.1f, 0, 0}), proj};

    const CameraState pred = predictCamera(prev, curr, 1.0f, 12.0f, 2.0f);
    const float predAngle = relativeRotationDegrees(pred.worldToView, curr.worldToView);
    CHECK(std::fabs(predAngle - 2.0f) < 0.05f);

    CameraPredictor filter;
    constexpr double dt = 1.0 / 120.0;
    double rawError = 0, filteredError = 0;
    CameraState prior = prev;
    for (int i = 0; i < 120; ++i) {
        const CameraState noisy{makeViewYaw(i % 2 ? 0.1f : -0.1f, {}), proj};
        const auto raw = predictCamera(prior, noisy, 1.0f);
        const auto filtered = filter.update(noisy, i * dt, dt);
        rawError += relativeRotationDegrees(prev.worldToView, raw.worldToView);
        filteredError += relativeRotationDegrees(prev.worldToView, filtered.worldToView);
        prior = noisy;
    }
    std::cout << "120 Hz stationary jitter mean degrees, linear " << rawError / 120
              << ", filtered " << filteredError / 120 << '\n';
    CHECK(filteredError < rawError * 0.5);
    filter.reset();
    for (int i = 0; i <= 60; ++i) {
        const CameraState turn{makeViewYaw(static_cast<float>(i), {}), proj};
        const auto result = filter.update(turn, i * dt, dt);
        if (i == 0) CHECK(nearlyEqual(result.worldToView, turn.worldToView));
        if (i == 60) {
            CHECK(relativeRotationDegrees(result.worldToView, makeViewYaw(61, {})) < 0.05f);
            CHECK(nearlyEqual(filter.update(turn, 61 * dt, dt).worldToView, turn.worldToView));
        }
    }
    CHECK(nearlyEqual(filter.update(prev, 62 * dt, dt).worldToView, prev.worldToView));
    CHECK(nearlyEqual(filter.update(curr, 62 * dt, dt).worldToView, curr.worldToView));

    // Spike clamping: huge 30 deg / 10 m jump clamped to 5 deg / 0.5 m IN WORLD SPACE.
    const CameraState spike{makeViewYaw(30.0f, {10.0f, 0, 0}), proj};
    const CameraState clamped = predictCamera(prev, spike, 1.0f, 5.0f, 0.5f);
    const float clampedAngle = relativeRotationDegrees(clamped.worldToView, spike.worldToView);
    CHECK(clampedAngle <= 5.05f);
    Mat4 invSpike{}, invClamped{};
    CHECK(invert(spike.worldToView, invSpike) && invert(clamped.worldToView, invClamped));
    const float wdx = invClamped.m[12] - invSpike.m[12];
    const float wdy = invClamped.m[13] - invSpike.m[13];
    const float wdz = invClamped.m[14] - invSpike.m[14];
    CHECK(std::sqrt(wdx * wdx + wdy * wdy + wdz * wdz) <= 0.501f);

    // High finding 6 regression: pure 20 deg rotation at 10,000 m must NOT teleport world camera position.
    const Vec3 farPos{10000.0f, 50.0f, -2000.0f};
    const CameraState farPrev{makeViewYaw(0.0f, farPos), proj};
    const CameraState farCurr{makeViewYaw(20.0f, farPos), proj};
    const CameraState farPred = predictCamera(farPrev, farCurr, 1.0f, 12.0f, 2.0f);
    Mat4 invFarPred{};
    CHECK(invert(farPred.worldToView, invFarPred));
    const float ex = invFarPred.m[12] - farPos.x;
    const float ey = invFarPred.m[13] - farPos.y;
    const float ez = invFarPred.m[14] - farPos.z;
    CHECK(std::sqrt(ex * ex + ey * ey + ez * ez) < 0.05f);
    CHECK(std::fabs(relativeRotationDegrees(farPred.worldToView, farCurr.worldToView) - 12.0f) < 0.05f);
}

void testScatterPayload()
{
    // Reversed-Z: 0.9 (near) must beat 0.2 (far) in uint64 max.
    const uint64_t nearRev = packScatterPayload(0.9f, true, false, 123, 456);
    const uint64_t maxRev = packScatterPayload(1.0f, true, false, 1, 2);
    const uint64_t farRev = packScatterPayload(0.2f, true, false, 10, 20);
    const uint64_t zeroRev = packScatterPayload(0.0f, true, false, 0, 0);
    const uint64_t gen2Far = packScatterPayload(0.0f, true, false, 0, 0, 2u);
    CHECK(zeroRev != 0); // Reserved strictly for empty slots
    CHECK(maxRev > nearRev);
    CHECK(nearRev > farRev);
    CHECK(gen2Far > maxRev); // Newer generation strictly beats stale max-depth pixels

    // Standard-Z: 0.1 (near) must beat 0.8 (far) in uint64 max.
    const uint64_t nearStd = packScatterPayload(0.1f, false, true, 1919, 1079);
    const uint64_t farStd = packScatterPayload(0.8f, false, false, 5, 5);
    CHECK(nearStd > farStd);

    bool noWarp = false;
    uint32_t sx = 0, sy = 0;
    unpackScatterPayload(nearStd, noWarp, sx, sy);
    CHECK(noWarp && sx == 1919 && sy == 1079);

    unpackScatterPayload(nearRev, noWarp, sx, sy);
    CHECK(!noWarp && sx == 123 && sy == 456);
}

void testLatencyPacer()
{
    LatencyPacer pacer;
    pacer.configure({120, 4}); // 8,333,333 ns period
    const uint64_t period = pacer.periodNs();
    CHECK(period == 8333333ull);

    uint64_t t = 1000000000ull;
    pacer.recordFrame(t);
    CHECK(pacer.computeWaitNs(t) == period);

    // Small early wakeup (0.5 ms < period/4) must preserve grid.
    t += period - 500000ull;
    pacer.recordFrame(t);
    CHECK(pacer.computeWaitNs(t) == period + 500000ull);

    // Large early jump (> period/4) must rebase to one period.
    t += 2000000ull;
    pacer.recordFrame(t);
    CHECK(pacer.computeWaitNs(t) == period);

    // Small late overshoot (0.4 ms <= period/4) preserves grid.
    t += period + 400000ull;
    pacer.recordFrame(t);
    CHECK(pacer.computeWaitNs(t) == period - 400000ull);

    // Large late hitch (> period/4) rebases so there is no catch-up burst.
    t += period * 2;
    pacer.recordFrame(t);
    CHECK(pacer.computeWaitNs(t) == period);

    // 270-frame wraparound stats check.
    pacer.reset();
    for (int i = 0; i < 270; ++i) {
        pacer.recordFrame(t);
        t += period;
    }
    const auto st = pacer.stats();
    CHECK(st.totalFrames == 270);
    CHECK(std::fabs(st.meanIntervalMs - 8.333333) < 0.01);
    CHECK(st.maxJitterMs < 0.01);

    pacer.configure({60000.0 / 1001.0, 4});
    constexpr uint64_t phase = 1000000000ull;
    t = phase;
    for (int i = 0; i < 60000; ++i) {
        pacer.recordFrame(t);
        t = pacer.nextDeadlineNs();
    }
    CHECK(t >= phase + 1001000000000ull - 1 && t <= phase + 1001000000000ull + 1);
    CHECK(pacer.stats().rebasedFrames == 1);

    // Uncapped mode never waits.
    pacer.configure({0, 4});
    pacer.recordFrame(t);
    CHECK(pacer.computeWaitNs(t) == 0);
}

void testGpuFeedbackPacing()
{
    CHECK(std::abs(LatencyPacer::vrrCap(144) - 138.46153846) < 1e-6);
    CHECK(LatencyPacer::vrrCap(240) == 225);
    CHECK(LatencyPacer::vrrCap(-1) == 0);
    CHECK(LatencyPacer::vrrCap(std::numeric_limits<double>::infinity()) == 0);
    LatencyPacer pacer;
    constexpr uint64_t ms = 1000000;
    CHECK(pacer.computeSimulationWaitNs(10 * ms, {1, 9 * ms}) == 0);
    CHECK(pacer.computeSimulationWaitNs(10 * ms, {2, 9 * ms}) > 0);
    CHECK(pacer.recordCompletedFrameTiming({1 * ms, 3 * ms, 4 * ms, 12 * ms}));
    CHECK(pacer.computeSimulationWaitNs(13 * ms, {0, 12 * ms}) == 0);
    CHECK(pacer.computeSimulationWaitNs(13 * ms, {}, 30 * ms) == 6750000);
    CHECK(pacer.computeSimulationWaitNs(13 * ms, {}, 12 * ms) == 0);
    CHECK(pacer.computeSimulationWaitNs(13 * ms, {2, 13 * ms}, 30 * ms) == 250000);
    CHECK(pacer.computeSimulationWaitNs(13 * ms, {1, 13 * ms}, 14 * ms) == 5750000);
    CHECK(pacer.computeSimulationWaitNs(13 * ms, {1, 13 * ms}) == 5750000);
    CHECK(pacer.computeSimulationWaitNs(19 * ms, {1, 13 * ms}) == 0);
    CHECK(!pacer.recordCompletedFrameTiming({6 * ms, 8 * ms, 9 * ms, 14 * ms}));
    CHECK(pacer.recordCompletedFrameTiming({13 * ms, 16 * ms, 17 * ms, 29 * ms}));
    CHECK(pacer.computeSimulationWaitNs(29 * ms, {1, 28 * ms}) == 6500000);

    pacer.configure({120, 4});
    pacer.recordFrame(30 * ms);
    CHECK(pacer.computeSimulationWaitNs(31 * ms, {1, 30 * ms}) == pacer.computeWaitNs(31 * ms));
}

void testInputLatencyTracker()
{
    InputLatencyTracker tracker;
    tracker.reset(0);

    // Report 1 arrived at 1000 us, Report 2 at 2000 us, Report 3 at 4000 us.
    auto arrival = [](uint64_t id) -> uint64_t {
        if (id == 1) return 1000;
        if (id == 2) return 2000;
        if (id == 3) return 4000;
        return 0;
    };

    tracker.recordPicture(2, 11000, arrival); // R1: 10000 us, R2: 9000 us
    // Late warp referencing an older report (1) must NOT double-charge.
    tracker.recordPicture(1, 12000, arrival);
    tracker.recordPicture(3, 14000, arrival); // R3: 10000 us

    // Average over R1(10000), R2(9000), R3(10000) = 29000 / 3 = 9666 us.
    const uint32_t avg = tracker.takeAverageUs(15000);
    CHECK(avg == 9666);

    // Single picture (< 2) returns 0.
    tracker.recordPicture(4, 20000, [](uint64_t) -> uint64_t { return 15000; });
    CHECK(tracker.takeAverageUs(21000) == 0);
}

} // namespace

int main()
{
    testMotionPose();
    testMotionPoseEdgeCases();
    testMatrixPrecisionAndRoundTrip();
    testInvalidAndSingularMatrices();
    testDepthAtInfinity();
    testProjectionJitter();
    testPathSelectionAndPlan();
    testPosePredictionClamping();
    testPoseFilterProfilesAndBenchmark();
    testScatterPayload();
    testLatencyPacer();
    testGpuFeedbackPacing();
    testInputLatencyTracker();

    std::cout << "open-reflex tests: " << g_passed << " passed, " << g_failed << " failed." << std::endl;
    return g_failed == 0 ? 0 : 1;
}
