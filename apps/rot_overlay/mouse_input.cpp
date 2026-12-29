#include "mouse_input.hpp"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <system_error>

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

void processMouseReport(MouseTracker& tracker, const RAWINPUT& input)
{
    if (input.header.dwType != RIM_TYPEMOUSE || (input.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) return;
    const auto& mouse = input.data.mouse;
    if (mouse.lLastX || mouse.lLastY)
        tracker.injectSample(MouseTracker::nowSeconds(), mouse.lLastX, mouse.lLastY);
}

LRESULT CALLBACK rawInputWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto* tracker = reinterpret_cast<MouseTracker*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_INPUT && tracker) {
        RAWINPUT ri{};
        UINT size = sizeof(ri);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1)) {
            processMouseReport(*tracker, ri);
        }
#ifdef _WIN64
        using QWORD = ULONGLONG; // WinUser.h uses this alias in NEXTRAWINPUTBLOCK.
        // PeekMessage removed this event. Drain later reports on this dedicated
        // thread only. Bound the batch count so continuous input cannot starve stop.
        alignas(8) BYTE buffer[8192];
        for (unsigned batch = 0; batch < 4; ++batch) {
            UINT bytes = sizeof(buffer);
            const UINT count = GetRawInputBuffer(reinterpret_cast<RAWINPUT*>(buffer), &bytes,
                                                 sizeof(RAWINPUTHEADER));
            if (!count || count == static_cast<UINT>(-1)) break;
            auto* next = reinterpret_cast<RAWINPUT*>(buffer);
            for (UINT i = 0; i < count; ++i) {
                processMouseReport(*tracker, *next);
                next = NEXTRAWINPUTBLOCK(next);
            }
        }
#endif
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
    std::lock_guard lock(lifecycleMutex_);
    if (thread_.joinable()) {
        return true;
    }
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stopEvent_) {
        return false;
    }
    inputEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!inputEvent_) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
        return false;
    }
    std::promise<bool> ready;
    auto result = ready.get_future();
    try {
        thread_ = std::thread(&MouseTracker::threadMain, this, std::move(ready));
    } catch (const std::system_error&) {
        CloseHandle(inputEvent_);
        inputEvent_ = nullptr;
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
        return false;
    }
    if (result.get()) {
        return true;
    }
    thread_.join();
    CloseHandle(inputEvent_);
    inputEvent_ = nullptr;
    CloseHandle(stopEvent_);
    stopEvent_ = nullptr;
    return false;
}

void MouseTracker::stop()
{
    std::lock_guard lock(lifecycleMutex_);
    if (thread_.joinable()) {
        SetEvent(stopEvent_);
        thread_.join();
        CloseHandle(inputEvent_);
        inputEvent_ = nullptr;
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
}

void MouseTracker::injectSample(double tSec, int32_t dx, int32_t dy)
{
    recordDelta(tSec, dx, dy);
}

void MouseTracker::recordDelta(double tSec, int32_t dx, int32_t dy)
{
    {
        std::lock_guard lock(historyMutex_);
        const double dRad = degPerCount_.load(std::memory_order_relaxed) * kDegToRad;
        const double signY = invertY_.load(std::memory_order_relaxed) ? 1.0 : -1.0; // Raw +dy is down; pitch + is up.
        cumYaw_ += static_cast<double>(dx) * dRad;
        cumPitch_ += static_cast<double>(dy) * dRad * signY;

        if (writeIdx_ != 0) {
            tSec = std::max(tSec, ring_[(writeIdx_ - 1) % kRingSize].tSec);
        }
        ring_[writeIdx_ % kRingSize] = Sample{tSec, cumYaw_, cumPitch_};
        ++writeIdx_;
        sampleCount_.fetch_add(1, std::memory_order_relaxed);
        if (dx != 0) rawTotalDx_.fetch_add(static_cast<int64_t>(dx), std::memory_order_relaxed);
    }
    if (inputEvent_ && (dx != 0 || dy != 0)) {
        SetEvent(static_cast<HANDLE>(inputEvent_));
    }
}

void MouseTracker::resetWarpDelta()
{
    std::lock_guard lock(historyMutex_);
    resumeIndex_ = writeIdx_;
    resumeBaseline_ = resumeIndex_ ? ring_[(resumeIndex_ - 1) % kRingSize] : Sample{};
    lastConsumedYaw_ = resumeBaseline_.cumYawRad;
    lastConsumedPitch_ = resumeBaseline_.cumPitchRad;
    leakyYaw_ = leakyPitch_ = 0.0;
    anchorCapture_ = anchorStart_ = 0.0;
    lastSampleTime_ = 0.0;
}

AngleDelta MouseTracker::sampleWarpDelta(double nowSec, double* latestReportTimeSec, double captureTimeSec)
{
    std::lock_guard lock(historyMutex_);
    if (nowSec < 0.0) {
        nowSec = nowSeconds();
    }
    const uint64_t w = writeIdx_;
    if (latestReportTimeSec) {
        *latestReportTimeSec = w ? ring_[(w - 1) % kRingSize].tSec : 0.0;
    }
    if (w == 0) {
        lastSampleTime_ = nowSec;
        return {};
    }

    const Sample latest = ring_[(w - 1) % kRingSize];
    const double dt = (lastSampleTime_ > 0.0) ? std::clamp(nowSec - lastSampleTime_, 0.0, 0.25) : 0.0;
    lastSampleTime_ = nowSec;

    double yaw = 0.0;
    double pitch = 0.0;
    // Anchor only calibrated captures. A repeated capture keeps its input
    // baseline even if a newer calibration result arrives between presents.
    if (!(captureTimeSec > 0 && captureTimeSec <= nowSec && nowSec - captureTimeSec <= 0.25))
        anchorCapture_ = anchorStart_ = captureTimeSec = 0;
    if (delayLocked_.load(std::memory_order_relaxed)) {
        const double delay = delayMs_.load(std::memory_order_relaxed) * 0.001;
        if (captureTimeSec && captureTimeSec != anchorCapture_) {
            const bool continuous = captureTimeSec > anchorCapture_ && captureTimeSec - anchorCapture_ <= 0.25;
            anchorStart_ = continuous ? std::max(anchorStart_, captureTimeSec - delay) : captureTimeSec - delay;
            anchorCapture_ = captureTimeSec;
        }
        const double targetT = captureTimeSec ? anchorStart_ : nowSec - delay;
        const uint64_t avail = std::min<uint64_t>(w - resumeIndex_, kRingSize);
        // Never look back into a pause, even if it was shorter than the delay.
        Sample past = w - resumeIndex_ <= kRingSize
            ? resumeBaseline_ : ring_[(w - avail) % kRingSize];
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

void MouseTracker::snapshotHistory(History& history) const
{
    history.samples_.reserve(kRingSize);
    history.samples_.clear();
    std::lock_guard lock(historyMutex_);
    const uint64_t count = std::min<uint64_t>(writeIdx_, kRingSize);
    history.overwritten_ = writeIdx_ > kRingSize;
    const auto first = ring_.begin() + ((writeIdx_ - count) % kRingSize);
    const auto firstCount = std::min<uint64_t>(count, ring_.end() - first);
    history.samples_.insert(history.samples_.end(), first, first + firstCount);
    history.samples_.insert(history.samples_.end(), ring_.begin(), ring_.begin() + (count - firstCount));
}

bool MouseTracker::History::coversStart(double tSec) const
{
    return !samples_.empty() && (!overwritten_ || tSec >= samples_.front().tSec);
}

AngleDelta MouseTracker::History::queryDeltaBetween(double t0Sec, double t1Sec) const
{
    if (samples_.empty()) return {};
    const auto sampleAt = [&](double t) -> AngleDelta {
        const auto& oldest = samples_.front();
        const auto& newest = samples_.back();
        if (t <= oldest.tSec) return {oldest.cumYawRad, oldest.cumPitchRad};
        if (t >= newest.tSec) return {newest.cumYawRad, newest.cumPitchRad};
        const auto after = std::upper_bound(samples_.begin(), samples_.end(), t,
                                            [](double time, const Sample& sample) { return time < sample.tSec; });
        if (after == samples_.end()) return {newest.cumYawRad, newest.cumPitchRad};
        const auto& before = *(after - 1);
        const double span = after->tSec - before.tSec;
        const double weight = span > 1e-6 ? std::clamp((t - before.tSec) / span, 0.0, 1.0) : 0.0;
        return {
            std::lerp(before.cumYawRad, after->cumYawRad, weight),
            std::lerp(before.cumPitchRad, after->cumPitchRad, weight)
        };
    };
    const AngleDelta a0 = sampleAt(t0Sec);
    const AngleDelta a1 = sampleAt(t1Sec);
    return {a1.yawRad - a0.yawRad, a1.pitchRad - a0.pitchRad};
}

AngleDelta MouseTracker::queryDeltaBetween(double t0Sec, double t1Sec) const
{
    History history;
    snapshotHistory(history);
    return history.queryDeltaBetween(t0Sec, t1Sec);
}

void MouseTracker::threadMain(std::promise<bool> ready)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    WNDCLASSW wc{};
    wc.lpfnWndProc = rawInputWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"OpenFramewarpRawInputWindow";
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, this);
    if (!hwnd) {
        ready.set_value(false);
        return;
    }

    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01; // Generic Desktop Controls
    rid.usUsage = 0x02;     // Mouse
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = hwnd;
    if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
        DestroyWindow(hwnd);
        ready.set_value(false);
        return;
    }

    MSG msg{};
    ready.set_value(true);
    const HANDLE stopEvent = stopEvent_;
    while (MsgWaitForMultipleObjectsEx(1, &stopEvent, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE)
           == WAIT_OBJECT_0 + 1) {
        if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) break;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    rid.dwFlags = RIDEV_REMOVE;
    rid.hwndTarget = nullptr;
    RegisterRawInputDevices(&rid, 1, sizeof(rid));
    DestroyWindow(hwnd);
}

} // namespace rot_overlay
