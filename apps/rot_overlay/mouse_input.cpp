#include "mouse_input.hpp"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <cmath>

namespace rot_overlay {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kDegToRad = kPi / 180.0;

double qpcFreqInv()
{
    static const double inv = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return (f.QuadPart > 0) ? (1.0 / static_cast<double>(f.QuadPart)) : 0.0;
    }();
    return inv;
}

MouseTracker* g_activeTracker = nullptr;

LRESULT CALLBACK rawInputWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_INPUT && g_activeTracker) {
        RAWINPUT ri{};
        UINT size = sizeof(ri);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1)) {
            if (ri.header.dwType == RIM_TYPEMOUSE && (ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
                const int32_t dx = static_cast<int32_t>(ri.data.mouse.lLastX);
                const int32_t dy = static_cast<int32_t>(ri.data.mouse.lLastY);
                if (dx != 0 || dy != 0) {
                    g_activeTracker->injectSample(MouseTracker::nowSeconds(), dx, dy);
                }
            }
        }
        return 0;
    }
    if (msg == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

double MouseTracker::nowSeconds()
{
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * qpcFreqInv();
}

RotMatrix3x3 buildRotationMatrix(double yawRad, double pitchRad)
{
    // Row-vector transform r_rendered = r_target * R_targetToRendered.
    //   1) Pitch up (+pitchRad) samples higher (+y) when looking straight ahead (0, 0, 1).
    //   2) Yaw right (+yawRad) samples right (+x) when looking straight ahead (0, 0, 1).
    const double cp = std::cos(pitchRad);
    const double sp = std::sin(pitchRad);
    const double cy = std::cos(yawRad);
    const double sy = std::sin(yawRad);

    // Rx_row (maps target -> pitched):
    //   [ 1,   0,  0 ]
    //   [ 0,  cp, -sp]
    //   [ 0,  sp,  cp]
    // Ry_row (maps pitched -> yawed right):
    //   [ cy,  0, -sy]
    //   [  0,  1,   0]
    //   [ sy,  0,  cy]
    // Combined M = Rx_row * Ry_row (check: (0,0,1) * M = (sp*0 + cp*sy, sp, cp*cy)):
    RotMatrix3x3 r{};
    r.row0 = {static_cast<float>(cy), 0.0f, static_cast<float>(-sy), 0.0f};
    r.row1 = {static_cast<float>(-sp * sy), static_cast<float>(cp), static_cast<float>(-sp * cy), 0.0f};
    r.row2 = {static_cast<float>(cp * sy), static_cast<float>(sp), static_cast<float>(cp * cy), 0.0f};
    return r;
}

MouseTracker::~MouseTracker()
{
    stop();
}

bool MouseTracker::start()
{
    if (running_.load(std::memory_order_relaxed)) {
        return true;
    }
    running_.store(true, std::memory_order_release);
    thread_ = std::thread(&MouseTracker::threadMain, this);
    return true;
}

void MouseTracker::stop()
{
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    const DWORD tid = static_cast<DWORD>(threadId_.load(std::memory_order_acquire));
    if (tid != 0) {
        PostThreadMessageW(tid, WM_QUIT, 0, 0);
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    threadId_.store(0, std::memory_order_release);
}

void MouseTracker::injectSample(double tSec, int32_t dx, int32_t dy)
{
    recordDelta(tSec, dx, dy);
}

void MouseTracker::recordDelta(double tSec, int32_t dx, int32_t dy)
{
    const double dRad = degPerCount_.load(std::memory_order_relaxed) * kDegToRad;
    const double signY = invertY_.load(std::memory_order_relaxed) ? 1.0 : -1.0; // Raw +dy is down; pitch + is up.
    cumYaw_ += static_cast<double>(dx) * dRad;
    cumPitch_ += static_cast<double>(dy) * dRad * signY;

    const uint64_t idx = writeIdx_.load(std::memory_order_relaxed);
    ring_[idx % kRingSize] = Sample{tSec, cumYaw_, cumPitch_};
    writeIdx_.store(idx + 1, std::memory_order_release);
    sampleCount_.fetch_add(1, std::memory_order_relaxed);
}

AngleDelta MouseTracker::sampleWarpDelta(double nowSec)
{
    if (nowSec < 0.0) {
        nowSec = nowSeconds();
    }
    const uint64_t w = writeIdx_.load(std::memory_order_acquire);
    if (w == 0) {
        lastSampleTime_ = nowSec;
        return {};
    }

    const Sample latest = ring_[(w - 1) % kRingSize];
    const double dt = (lastSampleTime_ > 0.0) ? std::clamp(nowSec - lastSampleTime_, 0.0, 0.25) : 0.0;
    lastSampleTime_ = nowSec;

    double yaw = 0.0;
    double pitch = 0.0;
    if (delayLocked_.load(std::memory_order_relaxed)) {
        const double targetT = nowSec - (delayMs_.load(std::memory_order_relaxed) * 0.001);
        const uint64_t avail = std::min<uint64_t>(w, kRingSize);
        // Walk backward to find the latest sample <= targetT (or oldest available).
        Sample past = ring_[(w - avail) % kRingSize];
        for (uint64_t back = 1; back <= avail; ++back) {
            const Sample s = ring_[(w - back) % kRingSize];
            if (s.tSec <= targetT) {
                past = s;
                break;
            }
        }
        yaw = latest.cumYawRad - past.cumYawRad;
        pitch = latest.cumPitchRad - past.cumPitchRad;
        // Keep leaky tracker synced so toggling modes never jumps.
        lastConsumedYaw_ = latest.cumYawRad;
        lastConsumedPitch_ = latest.cumPitchRad;
        leakyYaw_ = 0.0;
        leakyPitch_ = 0.0;
    } else {
        const double dYaw = latest.cumYawRad - lastConsumedYaw_;
        const double dPitch = latest.cumPitchRad - lastConsumedPitch_;
        lastConsumedYaw_ = latest.cumYawRad;
        lastConsumedPitch_ = latest.cumPitchRad;

        const double tauSec = std::max(0.005, decayMs_.load(std::memory_order_relaxed) * 0.001);
        const double decay = std::exp(-dt / tauSec);
        leakyYaw_ = leakyYaw_ * decay + dYaw;
        leakyPitch_ = leakyPitch_ * decay + dPitch;
        yaw = leakyYaw_;
        pitch = leakyPitch_;
    }

    const double maxRad = maxWarpDeg_.load(std::memory_order_relaxed) * kDegToRad;
    return AngleDelta{
        std::clamp(yaw, -maxRad, maxRad),
        std::clamp(pitch, -maxRad, maxRad),
    };
}

AngleDelta MouseTracker::queryDeltaBetween(double t0Sec, double t1Sec) const
{
    const uint64_t w = writeIdx_.load(std::memory_order_acquire);
    if (w == 0) {
        return {};
    }
    const uint64_t avail = std::min<uint64_t>(w, kRingSize);
    auto sampleAt = [&](double t) -> AngleDelta {
        const Sample oldest = ring_[(w - avail) % kRingSize];
        const Sample newest = ring_[(w - 1) % kRingSize];
        if (t <= oldest.tSec) return {oldest.cumYawRad, oldest.cumPitchRad};
        if (t >= newest.tSec) return {newest.cumYawRad, newest.cumPitchRad};
        // Walk backward to bracket [s0, s1] with s0.tSec <= t <= s1.tSec.
        Sample s1 = newest;
        for (uint64_t back = 2; back <= avail; ++back) {
            const Sample s0 = ring_[(w - back) % kRingSize];
            if (s0.tSec <= t) {
                const double span = s1.tSec - s0.tSec;
                const double a = (span > 1e-6) ? std::clamp((t - s0.tSec) / span, 0.0, 1.0) : 0.0;
                return {
                    s0.cumYawRad + (s1.cumYawRad - s0.cumYawRad) * a,
                    s0.cumPitchRad + (s1.cumPitchRad - s0.cumPitchRad) * a,
                };
            }
            s1 = s0;
        }
        return {oldest.cumYawRad, oldest.cumPitchRad};
    };
    const AngleDelta a0 = sampleAt(t0Sec);
    const AngleDelta a1 = sampleAt(t1Sec);
    return {a1.yawRad - a0.yawRad, a1.pitchRad - a0.pitchRad};
}

void MouseTracker::threadMain()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    threadId_.store(GetCurrentThreadId(), std::memory_order_release);

    WNDCLASSW wc{};
    wc.lpfnWndProc = rawInputWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"OpenFramewarpRawInputWindow";
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        return;
    }

    g_activeTracker = this;
    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01; // Generic Desktop Controls
    rid.usUsage = 0x02;     // Mouse
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = hwnd;
    RegisterRawInputDevices(&rid, 1, sizeof(rid));

    MSG msg{};
    while (running_.load(std::memory_order_relaxed) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    rid.dwFlags = RIDEV_REMOVE;
    rid.hwndTarget = nullptr;
    RegisterRawInputDevices(&rid, 1, sizeof(rid));
    g_activeTracker = nullptr;
    DestroyWindow(hwnd);
}

} // namespace rot_overlay
