#include "open_reflex/frame_warp.hpp"
#include "open_reflex/latency_pacer.hpp"
#include "open_reflex/math.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>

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

    // Uncapped mode never waits.
    pacer.configure({0, 4});
    pacer.recordFrame(t);
    CHECK(pacer.computeWaitNs(t) == 0);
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
    testMatrixPrecisionAndRoundTrip();
    testInvalidAndSingularMatrices();
    testPathSelectionAndPlan();
    testPosePredictionClamping();
    testScatterPayload();
    testLatencyPacer();
    testInputLatencyTracker();

    std::cout << "open-reflex tests: " << g_passed << " passed, " << g_failed << " failed." << std::endl;
    return g_failed == 0 ? 0 : 1;
}
