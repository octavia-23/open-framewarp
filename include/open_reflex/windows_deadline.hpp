#pragma once

#include <windows.h>
#include <chrono>
#include <cstdint>
#include <limits>
#include <thread>

namespace open_reflex {

// Per-thread timer. The clock callback must read monotonically increasing
// nanoseconds and return 0 on failure. No change to system timer resolution is required.
class WindowsDeadline {
public:
    WindowsDeadline()
    {
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                       TIMER_MODIFY_STATE | SYNCHRONIZE);
        if (!timer_) timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }
    WindowsDeadline(const WindowsDeadline&) = delete;
    WindowsDeadline& operator=(const WindowsDeadline&) = delete;
    ~WindowsDeadline() { if (timer_) CloseHandle(timer_); }

    // Converts a coarse delay in nanoseconds into a strictly negative relative
    // WaitableTimer due time in 100 ns units, clamped safely against signed overflow.
    static constexpr LONGLONG computeRelativeDueTime100ns(uint64_t coarseNs)
    {
        constexpr uint64_t kMaxUnits = static_cast<uint64_t>((std::numeric_limits<LONGLONG>::max)());
        const uint64_t rawUnits = coarseNs / 100ull;
        const uint64_t clampedUnits = rawUnits < kMaxUnits ? (rawUnits + 1ull) : kMaxUnits;
        return -static_cast<LONGLONG>(clampedUnits);
    }

    template<class Clock>
    void waitUntil(uint64_t deadlineNs, Clock nowNs, uint64_t spinNs = 0) const
    {
        const uint64_t now = nowNs();
        if (now == 0 || now >= deadlineNs) return;
        const uint64_t delay = deadlineNs - now;
        if (delay > spinNs) {
            const uint64_t coarse = delay - spinNs;
            LARGE_INTEGER due{};
            due.QuadPart = computeRelativeDueTime100ns(coarse);
            constexpr uint64_t kMaxSignedNs = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
            const uint64_t safeCoarse = coarse < kMaxSignedNs ? coarse : kMaxSignedNs;
            if (!timer_ || !SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE) ||
                WaitForSingleObject(timer_, INFINITE) != WAIT_OBJECT_0) {
                std::this_thread::sleep_for(std::chrono::nanoseconds(safeCoarse));
            }
        }
        if (spinNs) {
            uint64_t prev = nowNs();
            if (prev == 0 || prev >= deadlineNs) return;
            // Wall-clock backstop prevents an infinite spin if the caller's clock freezes
            // at a constant non-zero value.
            constexpr uint64_t kSpinGraceNs = 5000000ull;
            constexpr uint64_t kMaxSpinWallNs = 50000000ull;
            const uint64_t maxWallNs = spinNs < (kMaxSpinWallNs - kSpinGraceNs)
                                           ? (spinNs + kSpinGraceNs)
                                           : kMaxSpinWallNs;
            const auto spinStart = std::chrono::steady_clock::now();
            uint32_t iter = 0;
            while (prev < deadlineNs) {
                YieldProcessor();
                const uint64_t cur = nowNs();
                if (cur == 0 || cur < prev) return;
                prev = cur;
                if ((++iter & 1023u) == 0u) {
                    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - spinStart);
                    if (elapsed.count() >= static_cast<int64_t>(maxWallNs)) return;
                }
            }
        }
    }

private:
    HANDLE timer_{};
};

} // namespace open_reflex
