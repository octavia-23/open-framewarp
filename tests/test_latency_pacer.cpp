// Standalone regression and invariant tests for R1 timing/pacing components.
// Intentionally includes dx12_timing.hpp first (without NOMINMAX or pre-included windows.h)
// to verify header self-containment and macro safety.
#ifdef _WIN32
#include "open_reflex/dx12_timing.hpp"
#include "open_reflex/windows_deadline.hpp"
#endif

#include "open_reflex/latency_pacer.hpp"

#include <chrono>
#include <cmath>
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

constexpr uint64_t kMs = 1000000ull;

#ifdef _WIN32
void testWindowsDeadline()
{
    constexpr LONGLONG kMaxLL = (std::numeric_limits<LONGLONG>::max)();
    constexpr uint64_t kMaxU64 = (std::numeric_limits<uint64_t>::max)();

    // Relative due time math and signed overflow clamping.
    CHECK(WindowsDeadline::computeRelativeDueTime100ns(0) == -1);
    CHECK(WindowsDeadline::computeRelativeDueTime100ns(99) == -1);
    CHECK(WindowsDeadline::computeRelativeDueTime100ns(100) == -2);
    CHECK(WindowsDeadline::computeRelativeDueTime100ns(10000) == -101);
    const LONGLONG maxSignedDue =
        WindowsDeadline::computeRelativeDueTime100ns(static_cast<uint64_t>(kMaxLL));
    CHECK(maxSignedDue < 0 && maxSignedDue >= -kMaxLL);
    const LONGLONG hugeDue = WindowsDeadline::computeRelativeDueTime100ns(kMaxU64);
    CHECK(hugeDue < 0 && hugeDue >= -kMaxLL);
    CHECK(hugeDue == -static_cast<LONGLONG>(kMaxU64 / 100ull + 1ull));

    WindowsDeadline deadline;

    // 0 delay and past deadline return immediately.
    {
        auto t0 = std::chrono::steady_clock::now();
        deadline.waitUntil(1000, []() -> uint64_t { return 1000; }, 500000);
        deadline.waitUntil(500, []() -> uint64_t { return 1000; }, 500000);
        deadline.waitUntil(0, []() -> uint64_t { return 1000; }, 500000);
        auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
        CHECK(elapsedMs < 50);
    }

    // Failing clock returning 0 on entry must return immediately even with huge deadline.
    {
        auto t0 = std::chrono::steady_clock::now();
        int calls = 0;
        deadline.waitUntil(kMaxU64, [&calls]() -> uint64_t {
            ++calls;
            return 0;
        }, 5000000);
        auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
        CHECK(calls == 1);
        CHECK(elapsedMs < 50);
    }

    // Clock failing to 0 during spin must exit immediately.
    {
        auto t0 = std::chrono::steady_clock::now();
        int calls = 0;
        deadline.waitUntil(10 * kMs, [&calls]() -> uint64_t {
            ++calls;
            return calls <= 2 ? 1000ull : 0ull;
        }, 10 * kMs);
        auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
        CHECK(calls == 3);
        CHECK(elapsedMs < 50);
    }

    // Clock regressing during spin must exit immediately.
    {
        auto t0 = std::chrono::steady_clock::now();
        int calls = 0;
        deadline.waitUntil(10 * kMs, [&calls]() -> uint64_t {
            ++calls;
            if (calls <= 2) return 5000ull;
            return 4000ull; // regression
        }, 10 * kMs);
        auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
        CHECK(calls == 3);
        CHECK(elapsedMs < 50);
    }

    // Frozen non-zero clock during spin must exit via wall-clock backstop (no infinite spin).
    {
        auto t0 = std::chrono::steady_clock::now();
        deadline.waitUntil(10 * kMs, []() -> uint64_t { return 1000ull; }, 2 * kMs);
        auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
        CHECK(elapsedMs < 200);
    }
}

void testDx12QueueClock()
{
    constexpr uint64_t kMaxU64 = (std::numeric_limits<uint64_t>::max)();

    // Exact integer toNs() conversion and rounding checks.
    CHECK(Dx12QueueClock::toNs(100, 0) == 0);
    CHECK(Dx12QueueClock::toNs(0, 10000000ull) == 0);
    CHECK(Dx12QueueClock::toNs(1, 10000000ull) == 100ull);
    CHECK(Dx12QueueClock::toNs(10000000ull, 10000000ull) == 1000000000ull);
    CHECK(Dx12QueueClock::toNs(1, 3) == 333333333ull);
    CHECK(Dx12QueueClock::toNs(2, 3) == 666666667ull);
    CHECK(Dx12QueueClock::toNs(1, 2) == 500000000ull);
    CHECK(Dx12QueueClock::toNs(kMaxU64, 1) == kMaxU64);
    CHECK(Dx12QueueClock::toNs(kMaxU64, kMaxU64) == 1000000000ull);
    CHECK(Dx12QueueClock::toNs(kMaxU64 - 1, kMaxU64) == 1000000000ull);

    // Check ACPI PMT frequency (3,579,545 Hz) exactness over large tick counts.
    constexpr uint64_t kPmFreq = 3579545ull;
    const uint64_t pmOneDayTicks = kPmFreq * 86400ull;
    CHECK(Dx12QueueClock::toNs(pmOneDayTicks, kPmFreq) == 86400ull * 1000000000ull);
    // 10 ticks at 3,579,545 Hz = 2793.6511... ns -> rounds to 2794 ns.
    CHECK(Dx12QueueClock::toNs(10, kPmFreq) == 2794ull);
    // 1 tick at 1,000,000,007 Hz -> 1 ns rounded (0.999999993 ns).
    CHECK(Dx12QueueClock::toNs(1, 1000000007ull) == 1ull);

    Dx12QueueClock clock;
    CHECK(!clock.calibrate(nullptr));
    CHECK(!clock.calibrateManual(0, 1000000000ull, 0, 0));
    CHECK(!clock.calibrateManual(10000000ull, 0, 0, 0));

    // 10 MHz CPU clock, 1 GHz GPU clock, origin at 1,000 ms (1e9 ns).
    CHECK(clock.calibrateManual(10000000ull, 1000000000ull, 10000000ull, 5000000000ull));
    CHECK(clock.valid());
    CHECK(!clock.needsRecalibration());

    LatencyPacer pacer;
    const uint64_t originNs = 1000 * kMs;
    const uint64_t gpuOrigin = 5000000000ull;

    // Invalid inputNs / submitNs / ordering checks.
    CHECK(!clock.recordAt(pacer, 0, originNs + 2 * kMs, gpuOrigin + 3 * kMs, gpuOrigin + 8 * kMs,
                          originNs + 10 * kMs));
    CHECK(!clock.recordAt(pacer, originNs + 1 * kMs, 0, gpuOrigin + 3 * kMs, gpuOrigin + 8 * kMs,
                          originNs + 10 * kMs));
    CHECK(!clock.recordAt(pacer, originNs + 5 * kMs, originNs + 2 * kMs, gpuOrigin + 6 * kMs,
                          gpuOrigin + 8 * kMs, originNs + 10 * kMs));
    CHECK(!clock.recordAt(pacer, originNs + 1 * kMs, originNs + 15 * kMs, gpuOrigin + 16 * kMs,
                          gpuOrigin + 20 * kMs, originNs + 10 * kMs));
    // Failing nowNs == 0.
    CHECK(!clock.recordAt(pacer, originNs + 1 * kMs, originNs + 2 * kMs, gpuOrigin + 3 * kMs,
                          gpuOrigin + 8 * kMs, 0));

    // endTicks <= beginTicks (including wraparound).
    CHECK(!clock.recordAt(pacer, originNs + 1 * kMs, originNs + 2 * kMs, gpuOrigin + 8 * kMs,
                          gpuOrigin + 8 * kMs, originNs + 10 * kMs));
    CHECK(!clock.recordAt(pacer, originNs + 1 * kMs, originNs + 2 * kMs, gpuOrigin + 8 * kMs,
                          42ull, originNs + 10 * kMs));

    // Normal valid sample.
    CHECK(clock.recordAt(pacer, originNs + 1 * kMs, originNs + 2 * kMs, gpuOrigin + 3 * kMs,
                         gpuOrigin + 8 * kMs, originNs + 10 * kMs));
    CHECK(!clock.needsRecalibration());

    // Overflowing endTicks past UINT64_MAX must be rejected and signal recalibration.
    CHECK(!clock.recordAt(pacer, originNs + 10 * kMs, originNs + 11 * kMs, kMaxU64 - 100ull,
                          kMaxU64, originNs + 20 * kMs));
    CHECK(clock.needsRecalibration());

    // Recalibrate clears flag.
    CHECK(clock.calibrateManual(10000000ull, 1000000000ull, 10000000ull, gpuOrigin));
    CHECK(!clock.needsRecalibration());

    // Minor beginTicks < gpuOrigin within 2 ms skew tolerance is accepted.
    pacer.reset();
    clock.setSkewToleranceNs(2 * kMs);
    CHECK(clock.recordAt(pacer, originNs - 1 * kMs, originNs - 500000ull, gpuOrigin - 500000ull,
                         gpuOrigin + 3 * kMs, originNs + 5 * kMs));

    // Large beginTicks < gpuOrigin beyond skew tolerance is rejected and flags recalibration.
    CHECK(!clock.recordAt(pacer, originNs - 10 * kMs, originNs - 9 * kMs, gpuOrigin - 8 * kMs,
                          gpuOrigin + 3 * kMs, originNs + 5 * kMs));
    CHECK(clock.needsRecalibration());

    // Minor endNs > currentNowNs within tolerance shifts both endpoints and preserves duration.
    CHECK(clock.calibrateManual(10000000ull, 1000000000ull, 10000000ull, gpuOrigin));
    pacer.reset();
    // gpuWork = 4 ms, cpuWork = 1 ms, endNs = origin + 10.5 ms > now = origin + 10.0 ms.
    CHECK(clock.recordAt(pacer, originNs + 5 * kMs, originNs + 6 * kMs, gpuOrigin + 6500000ull,
                         gpuOrigin + 10500000ull, originNs + 10 * kMs));
    // Verify preserved 4 ms GPU work / 1 ms CPU work: at now = origin+10ms, pending=1, lastSubmit=origin+10ms
    // elapsedNs = 0, readyLead = 1ms + 0.25ms = 1.25ms -> wait = 4ms - 1.25ms = 2.75ms.
    CHECK(pacer.computeSimulationWaitNs(originNs + 10 * kMs, {1, originNs + 10 * kMs}) == 2750000ull);

    // Consecutive skewed frames trigger needsRecalibration().
    for (uint32_t i = 1; i < Dx12QueueClock::kRecalibrateSkewThreshold; ++i) {
        const uint64_t base = originNs + (20ull + i * 20ull) * kMs;
        const uint64_t gBase = gpuOrigin + (20ull + i * 20ull) * kMs;
        CHECK(clock.recordAt(pacer, base + 1 * kMs, base + 2 * kMs, gBase + 3 * kMs,
                             gBase + 7 * kMs, base + 6500000ull));
    }
    CHECK(clock.needsRecalibration());

    // Huge endNs > currentNowNs beyond tolerance is rejected.
    CHECK(clock.calibrateManual(10000000ull, 1000000000ull, 10000000ull, gpuOrigin));
    CHECK(!clock.recordAt(pacer, originNs + 1 * kMs, originNs + 2 * kMs, gpuOrigin + 3 * kMs,
                          gpuOrigin + 50 * kMs, originNs + 10 * kMs));
    CHECK(clock.needsRecalibration());
}
#endif // _WIN32

void testConfigureSanitization()
{
    LatencyPacer pacer;

    const double badFps[] = {
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(),
        -60.0,
        -0.001,
        1e-12,
        1e12,
    };
    for (double fps : badFps) {
        pacer.configure({fps, 4});
        CHECK(pacer.periodNs() == 0);
        CHECK(std::isfinite(pacer.config().targetFps) && pacer.config().targetFps == 0.0);
        pacer.recordFrame(1000 * kMs);
        CHECK(pacer.computeWaitNs(1000 * kMs) == 0);
    }

    // maxDriftDenominator == 0 must safely default to 4 (no divide-by-zero).
    pacer.configure({120.0, 0});
    CHECK(pacer.config().maxDriftDenominator == 4);
    CHECK(pacer.periodNs() == 8333333ull);
    pacer.recordFrame(1000 * kMs);
    pacer.recordFrame(1000 * kMs + 8333333ull);
    CHECK(pacer.stats().totalFrames == 2);
}

void testNonMonotonicRecordFrame()
{
    LatencyPacer pacer;
    pacer.configure({120.0, 4});
    const uint64_t period = pacer.periodNs();
    const uint64_t t0 = 1000 * kMs;

    pacer.recordFrame(t0);
    const uint64_t expectedDeadline1 = pacer.nextDeadlineNs();
    CHECK(pacer.stats().totalFrames == 1);

    pacer.recordFrame(t0 + period);
    const uint64_t expectedDeadline2 = pacer.nextDeadlineNs();
    CHECK(pacer.stats().totalFrames == 2);

    // Backwards timestamps must be ignored completely without corrupting state.
    pacer.recordFrame(t0 + period - 500000ull);
    pacer.recordFrame(t0);
    pacer.recordFrame(0);
    CHECK(pacer.stats().totalFrames == 2);
    CHECK(pacer.nextDeadlineNs() == expectedDeadline2);
    CHECK(expectedDeadline2 > expectedDeadline1);

    // Next valid frame computes exact 1-period interval against pre-backwards timestamp.
    pacer.recordFrame(t0 + 2 * period);
    const auto st = pacer.stats();
    CHECK(st.totalFrames == 3);
    CHECK(std::fabs(st.meanIntervalMs - 8.333333) < 0.001);
    CHECK(st.maxJitterMs < 0.001);
    CHECK(st.rebasedFrames == 1);
    CHECK(st.lateFrames == 0);
}

void testTimingSkewAndGlitchRecovery()
{
    LatencyPacer pacer;

    // Seed with a valid baseline frame: cpu=2 ms, gpu=8 ms, gpuEnd=12 ms.
    CHECK(pacer.recordCompletedFrameTiming({1 * kMs, 3 * kMs, 4 * kMs, 12 * kMs}));
    CHECK(pacer.gpuEpochResets() == 0);

    // Strict same-clock rejections.
    CHECK(!pacer.recordCompletedFrameTiming({15 * kMs, 14 * kMs, 16 * kMs, 20 * kMs}));
    CHECK(!pacer.recordCompletedFrameTiming({13 * kMs, 14 * kMs, 20 * kMs, 20 * kMs}));
    CHECK(!pacer.recordCompletedFrameTiming({13 * kMs, 14 * kMs, 21 * kMs, 20 * kMs}));

    // Minor CPU/GPU skew (submitNs 0.5 ms ahead of gpuStartNs, within 2 ms tolerance) accepted.
    CHECK(pacer.recordCompletedFrameTiming({11 * kMs, 13 * kMs, 12500000ull, 20500000ull}));

    // Excessive CPU/GPU skew (submitNs 5 ms ahead of gpuStartNs, > 2 ms tolerance) rejected.
    CHECK(!pacer.recordCompletedFrameTiming({21 * kMs, 26 * kMs, 21 * kMs, 29 * kMs}));

    // Single out-of-order frame rejected without triggering epoch reset.
    CHECK(!pacer.recordCompletedFrameTiming({14 * kMs, 16 * kMs, 17 * kMs, 22 * kMs}));
    CHECK(pacer.gpuEpochResets() == 0);

    // Random non-monotonic backwards spam must NOT trigger epoch reset.
    CHECK(!pacer.recordCompletedFrameTiming({10 * kMs, 11 * kMs, 12 * kMs, 16 * kMs}));
    CHECK(!pacer.recordCompletedFrameTiming({5 * kMs, 6 * kMs, 7 * kMs, 11 * kMs}));
    CHECK(!pacer.recordCompletedFrameTiming({1 * kMs, 2 * kMs, 3 * kMs, 7 * kMs}));
    CHECK(pacer.gpuEpochResets() == 0);

    // Forward glitch spike to 10 seconds followed by normal frames around 30 ms.
    CHECK(pacer.recordCompletedFrameTiming({10000 * kMs, 10002 * kMs, 10003 * kMs, 10011 * kMs}));
    // First 2 monotonic post-spike frames are held back as confirmation candidates.
    CHECK(!pacer.recordCompletedFrameTiming({25 * kMs, 27 * kMs, 28 * kMs, 36 * kMs}));
    CHECK(pacer.gpuEpochResets() == 0);
    CHECK(!pacer.recordCompletedFrameTiming({40 * kMs, 42 * kMs, 43 * kMs, 51 * kMs}));
    CHECK(pacer.gpuEpochResets() == 0);
    // 3rd consecutive monotonic frame confirms the new epoch and recovers!
    CHECK(pacer.recordCompletedFrameTiming({55 * kMs, 57 * kMs, 58 * kMs, 66 * kMs}));
    CHECK(pacer.gpuEpochResets() == 1);
    // Subsequent valid frames are accepted immediately.
    CHECK(pacer.recordCompletedFrameTiming({70 * kMs, 72 * kMs, 73 * kMs, 81 * kMs}));
    CHECK(pacer.gpuEpochResets() == 1);
}

void testDisplayDeadlineClamp()
{
    // Capped at 120 Hz: default clamp is 2 * periodNs_.
    LatencyPacer pacer;
    pacer.configure({120.0, 4});
    const uint64_t period = pacer.periodNs();
    CHECK(pacer.recordCompletedFrameTiming({1 * kMs, 3 * kMs, 4 * kMs, 12 * kMs}));
    const uint64_t farDeadline = 60000 * kMs;
    CHECK(pacer.computeSimulationWaitNs(13 * kMs, {1, 12 * kMs}, farDeadline) == 2 * period);
    CHECK(pacer.computeSimulationWaitNs(13 * kMs, {0, 12 * kMs}, farDeadline) == 2 * period);
    CHECK(pacer.computeSimulationWaitNs(13 * kMs, {2, 12 * kMs}, farDeadline) == 250000ull);

    // Uncapped mode: default clamp is 100 ms.
    pacer.configure({0.0, 4});
    CHECK(pacer.recordCompletedFrameTiming({1 * kMs, 3 * kMs, 4 * kMs, 12 * kMs}));
    CHECK(pacer.computeSimulationWaitNs(13 * kMs, {1, 12 * kMs}, farDeadline) == 100 * kMs);

    // Explicit maxDeadlineWaitNs override.
    LatencyPacer::Config cfg{};
    cfg.targetFps = 0.0;
    cfg.maxDeadlineWaitNs = 20 * kMs;
    pacer.configure(cfg);
    CHECK(pacer.recordCompletedFrameTiming({1 * kMs, 3 * kMs, 4 * kMs, 12 * kMs}));
    CHECK(pacer.computeSimulationWaitNs(13 * kMs, {1, 12 * kMs}, farDeadline) == 20 * kMs);

    // Future lastGpuEndNs / lastSubmitNs fall back cleanly without underflow.
    CHECK(pacer.computeSimulationWaitNs(5 * kMs, {1, 4 * kMs}) == 0);
    CHECK(pacer.computeSimulationWaitNs(13 * kMs, {1, 20 * kMs}) == 0);
}

void testEmaRoundingNoBias()
{
    // Verify exact Q16 round-to-nearest convergence for +1 ns and -1 ns steps.
    // With integer truncation, stepping gpuWork from 5,000,000 to 5,000,003 gets stuck forever.
    LatencyPacer pacer;
    uint64_t t = 1 * kMs;
    const uint64_t cpuWork = 1000000ull;
    const uint64_t baseGpu = 5000000ull;
    CHECK(pacer.recordCompletedFrameTiming({t, t + cpuWork, t + cpuWork, t + cpuWork + baseGpu}));
    t += 20 * kMs;

    // Wait with elapsedNs == 0: feedbackWait = gpuWork - (cpuWork + 250000).
    // Feed baseGpu + 3 repeatedly; must converge to exact baseGpu + 3.
    const uint64_t targetUp = baseGpu + 3;
    for (int i = 0; i < 16; ++i) {
        CHECK(pacer.recordCompletedFrameTiming({t, t + cpuWork, t + cpuWork, t + cpuWork + targetUp}));
        t += 20 * kMs;
    }
    const uint64_t lastEndUp = t - 20 * kMs + cpuWork + targetUp;
    const uint64_t waitUp = pacer.computeSimulationWaitNs(lastEndUp, {1, lastEndUp});
    CHECK(waitUp == targetUp - (cpuWork + 250000ull));

    // Step downward by 1 ns repeatedly; must converge to exact targetDown.
    const uint64_t targetDown = baseGpu + 2;
    for (int i = 0; i < 16; ++i) {
        CHECK(pacer.recordCompletedFrameTiming({t, t + cpuWork, t + cpuWork, t + cpuWork + targetDown}));
        t += 20 * kMs;
    }
    const uint64_t lastEndDown = t - 20 * kMs + cpuWork + targetDown;
    const uint64_t waitDown = pacer.computeSimulationWaitNs(lastEndDown, {1, lastEndDown});
    CHECK(waitDown == targetDown - (cpuWork + 250000ull));

    // Exact compatibility check with 2 ms -> 3 ms CPU / 8 ms -> 12 ms GPU step.
    pacer.reset();
    CHECK(pacer.recordCompletedFrameTiming({1 * kMs, 3 * kMs, 4 * kMs, 12 * kMs}));
    CHECK(pacer.recordCompletedFrameTiming({13 * kMs, 16 * kMs, 17 * kMs, 29 * kMs}));
    CHECK(pacer.computeSimulationWaitNs(29 * kMs, {1, 28 * kMs}) == 6500000ull);
}

void testNtsc5994PhaseGrid()
{
    LatencyPacer pacer;
    pacer.configure({60000.0 / 1001.0, 4});
    constexpr uint64_t kPhase = 1000000000ull;
    uint64_t t = kPhase;
    for (int i = 0; i < 60000; ++i) {
        pacer.recordFrame(t);
        t = pacer.nextDeadlineNs();
    }
    CHECK(t >= kPhase + 1001000000000ull - 1 && t <= kPhase + 1001000000000ull + 1);
    const auto st = pacer.stats();
    CHECK(st.totalFrames == 60000);
    CHECK(st.rebasedFrames == 1);
    CHECK(st.lateFrames == 0);
}

void testInputLatencyTrackerEdgeCases()
{
    InputLatencyTracker tracker;
    tracker.reset(0);

    // 500 ms per-report expiry: arrival older than 500 ms is excluded.
    tracker.recordPicture(1, 600000ull, [](uint64_t) -> uint64_t { return 100000ull; }); // 500000 us == expired
    tracker.recordPicture(2, 600000ull, [](uint64_t) -> uint64_t { return 590000ull; }); // 10000 us valid
    tracker.recordPicture(3, 610000ull, [](uint64_t) -> uint64_t { return 590000ull; }); // 20000 us valid
    CHECK(tracker.takeAverageUs(620000ull) == 15000u);

    // Window expiry: >= 500 ms after lastEndTimeUs returns 0.
    tracker.recordPicture(4, 100000ull, [](uint64_t) -> uint64_t { return 90000ull; });
    tracker.recordPicture(5, 120000ull, [](uint64_t) -> uint64_t { return 100000ull; });
    CHECK(tracker.takeAverageUs(620000ull) == 0u); // 620000 - 120000 == 500000 us == expired

    // Clock regression on nowUs returns 0.
    tracker.recordPicture(6, 200000ull, [](uint64_t) -> uint64_t { return 190000ull; });
    tracker.recordPicture(7, 210000ull, [](uint64_t) -> uint64_t { return 200000ull; });
    CHECK(tracker.takeAverageUs(150000ull) == 0u);

    // Exact boundary gap == 1024 is processed.
    tracker.reset(100);
    int lookups = 0;
    tracker.recordPicture(100 + InputLatencyTracker::kMaxReportGap, 100000ull,
                          [&lookups](uint64_t id) -> uint64_t {
                              ++lookups;
                              return id == 100 + InputLatencyTracker::kMaxReportGap ? 90000ull : 0ull;
                          });
    CHECK(lookups == static_cast<int>(InputLatencyTracker::kMaxReportGap));

    // >1024 gap discards stale pre-gap partial picture and does not iterate across the gap.
    tracker.reset(0);
    tracker.recordPicture(1, 100000ull, [](uint64_t) -> uint64_t { return 50000ull; }); // 50000 us pre-gap
    lookups = 0;
    tracker.recordPicture(1 + InputLatencyTracker::kMaxReportGap + 1, 200000ull,
                          [&lookups](uint64_t) -> uint64_t {
                              ++lookups;
                              return 190000ull;
                          });
    CHECK(lookups == 0);
    // Single post-gap picture must NOT pair with discarded pre-gap picture.
    const uint64_t afterGap = 1 + InputLatencyTracker::kMaxReportGap + 2;
    tracker.recordPicture(afterGap, 210000ull, [](uint64_t) -> uint64_t { return 200000ull; });
    CHECK(tracker.takeAverageUs(220000ull) == 0u);

    // Two post-gap pictures average cleanly with zero pre-gap contamination.
    tracker.recordPicture(afterGap + 1, 220000ull, [](uint64_t) -> uint64_t { return 210000ull; }); // 10000 us
    tracker.recordPicture(afterGap + 2, 240000ull, [](uint64_t) -> uint64_t { return 220000ull; }); // 20000 us
    CHECK(tracker.takeAverageUs(250000ull) == 15000u);
}

} // namespace

int main()
{
#ifdef _WIN32
    testWindowsDeadline();
    testDx12QueueClock();
#endif
    testConfigureSanitization();
    testNonMonotonicRecordFrame();
    testTimingSkewAndGlitchRecovery();
    testDisplayDeadlineClamp();
    testEmaRoundingNoBias();
    testNtsc5994PhaseGrid();
    testInputLatencyTrackerEdgeCases();

    std::cout << "test_latency_pacer: " << g_passed << " passed, " << g_failed << " failed." << std::endl;
    return g_failed == 0 ? 0 : 1;
}
