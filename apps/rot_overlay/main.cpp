#include "calibration.hpp"
#include "capture.hpp"
#include "delay_estimator.hpp"
#include "mouse_input.hpp"
#include "overlay_dx12.hpp"
#include "profile.hpp"
#include "rotation_guard.hpp"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "open_reflex/latency_pacer.hpp"
#include "open_reflex/windows_deadline.hpp"
#include <dwmapi.h>
#include <io.h>
#include <shellapi.h>
#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

using namespace rot_overlay;

namespace {

std::atomic<bool> g_stopRequested{false};

BOOL WINAPI consoleCtrlHandler(DWORD ctrlType)
{
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT) {
        g_stopRequested.store(true, std::memory_order_relaxed);
        return TRUE;
    }
    return FALSE;
}

class HighResTimerHandle {
public:
    HighResTimerHandle()
    {
        handle_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                         TIMER_MODIFY_STATE | SYNCHRONIZE);
        if (!handle_) handle_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }
    ~HighResTimerHandle() { if (handle_) CloseHandle(handle_); }
    HighResTimerHandle(const HighResTimerHandle&) = delete;
    HighResTimerHandle& operator=(const HighResTimerHandle&) = delete;

    HANDLE get() const { return handle_; }

    bool setRelativeNs(uint64_t waitNs) const
    {
        if (!handle_) return false;
        LARGE_INTEGER due{};
        due.QuadPart = open_reflex::WindowsDeadline::computeRelativeDueTime100ns(waitNs);
        return SetWaitableTimer(handle_, &due, 0, nullptr, nullptr, FALSE) != FALSE;
    }

private:
    HANDLE handle_ = nullptr;
};

double detectMonitorRefreshHz(HWND window)
{
    const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
    if (monitor) {
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(monitor, &mi)) {
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
                dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 1000) {
                return static_cast<double>(dm.dmDisplayFrequency);
            }
        }
    }
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) &&
        dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 1000) {
        return static_cast<double>(dm.dmDisplayFrequency);
    }
    return 144.0;
}

bool hdrDesktop(HWND window, bool fallback)
{
    using Microsoft::WRL::ComPtr;
    const auto monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return fallback;
    for (UINT i = 0; ; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(i, &adapter))) break;
        for (UINT j = 0; ; ++j) {
            ComPtr<IDXGIOutput> output;
            if (FAILED(adapter->EnumOutputs(j, &output))) break;
            ComPtr<IDXGIOutput6> advanced;
            DXGI_OUTPUT_DESC1 desc{};
            if (SUCCEEDED(output.As(&advanced)) && SUCCEEDED(advanced->GetDesc1(&desc)) &&
                desc.Monitor == monitor)
                return desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        }
    }
    return fallback;
}

bool isLikelyExclusiveFullscreen(HWND targetHwnd)
{
    if (!targetHwnd || GetForegroundWindow() != targetHwnd) return false;
    using QueryFn = HRESULT (WINAPI*)(QUERY_USER_NOTIFICATION_STATE*);
    static QueryFn queryState = []() -> QueryFn {
        HMODULE shell32 = GetModuleHandleW(L"shell32.dll");
        if (!shell32) shell32 = LoadLibraryW(L"shell32.dll");
        return shell32 ? reinterpret_cast<QueryFn>(GetProcAddress(shell32, "SHQueryUserNotificationState")) : nullptr;
    }();
    if (!queryState) return false;
    QUERY_USER_NOTIFICATION_STATE state = QUNS_NOT_PRESENT;
    return SUCCEEDED(queryState(&state)) && state == QUNS_RUNNING_D3D_FULL_SCREEN;
}

constexpr double kPi = 3.14159265358979323846;

void printAgePercentiles(const char* label, std::vector<double>& samples)
{
    if (samples.empty()) return;
    std::sort(samples.begin(), samples.end());
    const auto percentile = [&](double fraction) {
        return samples[static_cast<size_t>(std::ceil(fraction * samples.size())) - 1];
    };
    std::cout << " " << label << "Ms(p50/p95/p99)="
              << percentile(0.50) << "/" << percentile(0.95) << "/" << percentile(0.99);
    samples.clear();
}

std::wstring toLowerAsciiWide(std::wstring s)
{
    for (wchar_t& c : s) {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + 32);
    }
    return s;
}

std::wstring exeStemLower(const std::wstring& exeLower)
{
    if (exeLower.size() > 4 && exeLower.compare(exeLower.size() - 4, 4, L".exe") == 0) {
        return exeLower.substr(0, exeLower.size() - 4);
    }
    return exeLower;
}

bool isDeprioritizedShellWindow(const std::wstring& exeLower, const std::wstring& classLower)
{
    if (classLower == L"cabinetwclass" || classLower == L"consolewindowclass") return true;
    static constexpr const wchar_t* kShellExes[] = {
        L"explorer.exe", L"windowsterminal.exe", L"cmd.exe", L"powershell.exe", L"pwsh.exe",
        L"code.exe", L"chrome.exe", L"msedge.exe", L"firefox.exe", L"brave.exe", L"discord.exe",
    };
    for (const wchar_t* name : kShellExes) {
        if (exeLower == name) return true;
    }
    return false;
}

struct WindowMatchCandidate {
    std::wstring title;
    std::wstring exeBasename;
    std::wstring className;
    int width = 0;
    int height = 0;
    bool minimized = false;
};

struct WindowMatchScore {
    bool matched = false;
    int tier = -1; // 3=exact exe/stem, 2=exact title, 1=title substr, 0=exe substr
    bool notMinimized = false;
    bool notShell = false;
    int64_t area = 0;

    bool betterThan(const WindowMatchScore& o) const
    {
        if (matched != o.matched) return matched;
        if (!matched) return false;
        return std::tuple{tier, notMinimized, notShell, area} >
               std::tuple{o.tier, o.notMinimized, o.notShell, o.area};
    }
};

WindowMatchScore scoreWindowMatch(const WindowMatchCandidate& cand, const std::wstring& needle)
{
    WindowMatchScore s{};
    const std::wstring needleLower = toLowerAsciiWide(needle);
    if (needleLower.empty()) return s;

    const std::wstring titleLower = toLowerAsciiWide(cand.title);
    const std::wstring exeLower = toLowerAsciiWide(cand.exeBasename);
    const std::wstring stemLower = exeStemLower(exeLower);
    const std::wstring classLower = toLowerAsciiWide(cand.className);

    if (!exeLower.empty() && (exeLower == needleLower || stemLower == needleLower)) {
        s.matched = true;
        s.tier = 3;
    } else if (titleLower == needleLower) {
        s.matched = true;
        s.tier = 2;
    } else if (titleLower.find(needleLower) != std::wstring::npos) {
        s.matched = true;
        s.tier = 1;
    } else if (!exeLower.empty() && exeLower.find(needleLower) != std::wstring::npos) {
        s.matched = true;
        s.tier = 0;
    } else {
        return s;
    }

    s.notMinimized = !cand.minimized;
    s.notShell = !isDeprioritizedShellWindow(exeLower, classLower);
    s.area = static_cast<int64_t>(std::max(0, cand.width)) * static_cast<int64_t>(std::max(0, cand.height));
    return s;
}

int selectBestWindowIndex(const std::vector<WindowMatchCandidate>& candidates, const std::wstring& needle)
{
    int bestIdx = -1;
    WindowMatchScore bestScore{};
    for (size_t i = 0; i < candidates.size(); ++i) {
        const WindowMatchScore score = scoreWindowMatch(candidates[i], needle);
        if (score.betterThan(bestScore)) {
            bestScore = score;
            bestIdx = static_cast<int>(i);
        }
    }
    return bestIdx;
}

std::wstring getWindowClassNameStr(HWND hwnd)
{
    if (!hwnd) return {};
    wchar_t buf[256]{};
    const int n = GetClassNameW(hwnd, buf, static_cast<int>(sizeof(buf) / sizeof(buf[0])));
    return (n > 0) ? std::wstring(buf, static_cast<size_t>(n)) : std::wstring{};
}

std::wstring utf8ToWide(const char* s)
{
    if (!s || !*s) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring out(static_cast<size_t>(n - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, out.data(), n);
    return out;
}

std::string wideToUtf8(const std::wstring& s)
{
    if (s.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

bool getVisibleWindowRect(HWND hwnd, RECT& out)
{
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &out, sizeof(out)))) {
        return true;
    }
    return GetWindowRect(hwnd, &out) != FALSE;
}

bool isCursorVisible()
{
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci)) {
        return false;
    }
    return (ci.flags & CURSOR_SHOWING) != 0;
}

struct LsfgSearchCtx {
    HWND targetHwnd = nullptr;
    HWND selfOverlay = nullptr;
    HMONITOR targetMon = nullptr;
    HWND found = nullptr;
    bool foundExcluded = false;
};

BOOL CALLBACK enumLsfgProc(HWND hwnd, LPARAM lp)
{
    auto* ctx = reinterpret_cast<LsfgSearchCtx*>(lp);
    if (hwnd == ctx->selfOverlay || hwnd == ctx->targetHwnd || !IsWindowVisible(hwnd)) return TRUE;
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, 64) <= 0 || std::wcscmp(cls, L"LosslessScaling") != 0) return TRUE;
    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex & WS_EX_NOACTIVATE) == 0) return TRUE;
    RECT r{};
    if (!GetWindowRect(hwnd, &r) || (r.right - r.left) < 320 || (r.bottom - r.top) < 200) return TRUE;
    if (ctx->targetMon && MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) != ctx->targetMon) return TRUE;
    DWORD aff = 0;
    if (GetWindowDisplayAffinity(hwnd, &aff) && aff != 0) {
        ctx->foundExcluded = true;
        return TRUE;
    }
    ctx->found = hwnd;
    return FALSE;
}

HWND findLosslessScalingOutput(HWND targetHwnd, HWND selfOverlay, bool& excludedFromCapture)
{
    excludedFromCapture = false;
    LsfgSearchCtx ctx{};
    ctx.targetHwnd = targetHwnd;
    ctx.selfOverlay = selfOverlay;
    ctx.targetMon = targetHwnd ? MonitorFromWindow(targetHwnd, MONITOR_DEFAULTTONEAREST) : nullptr;
    EnumWindows(enumLsfgProc, reinterpret_cast<LPARAM>(&ctx));
    excludedFromCapture = ctx.foundExcluded && !ctx.found;
    return ctx.found;
}

bool keyJustPressed(int vk, bool& prev)
{
    const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    const bool edge = down && !prev;
    prev = down;
    return edge;
}

bool isInteractiveStdin()
{
    return _isatty(_fileno(stdin)) != 0;
}

int pickWindowInteractive(const std::vector<WindowEntry>& allWindows, std::vector<WindowEntry>& outFiltered)
{
    const DWORD selfPid = GetCurrentProcessId();
    outFiltered.clear();
    for (const auto& w : allWindows) {
        DWORD pid = 0;
        GetWindowThreadProcessId(w.hwnd, &pid);
        if (pid != selfPid) outFiltered.push_back(w);
    }
    if (outFiltered.empty()) {
        std::cout << "No capturable game windows found. Launch your game (Borderless Windowed) and try again.\n";
        return -1;
    }
    std::cout << "open-framewarp-overlay — Select a target window:\n";
    for (size_t i = 0; i < outFiltered.size(); ++i) {
        const auto& w = outFiltered[i];
        const std::wstring exe = resolveWindowExeBasename(w.hwnd);
        std::cout << "  [" << (i + 1) << "] " << w.width << "x" << w.height << "  ";
        if (!exe.empty()) std::cout << wideToUtf8(exe) << "  —  ";
        std::cout << wideToUtf8(w.title) << "\n";
    }
    std::cout << "\nEnter number [1-" << outFiltered.size() << "] (0 or Enter to cancel): " << std::flush;
    std::string line;
    if (!std::getline(std::cin, line)) return -1;
    line = profile_detail::trim(line);
    if (line.empty()) return -1;
    int choice = -1;
    const auto res = std::from_chars(line.data(), line.data() + line.size(), choice);
    if (res.ec != std::errc{} || res.ptr != line.data() + line.size() || choice == 0) return -1;
    if (choice < 1 || static_cast<size_t>(choice) > outFiltered.size()) {
        std::cerr << "Invalid selection: " << line << "\n";
        return -1;
    }
    return choice - 1;
}

std::string formatFpsNumber(double v)
{
    if (v <= 0.0) return "uncapped";
    return profile_detail::formatDouble(v, 1);
}

std::wstring makeTempIniPath(const char* tag)
{
    wchar_t dir[MAX_PATH]{};
    DWORD n = GetTempPathW(MAX_PATH, dir);
    std::wstring base = (n > 0 && n < MAX_PATH) ? std::wstring(dir, n) : std::wstring(L".\\");
    base += L"ofw_selftest_" + utf8ToWide(tag) + L"_" + std::to_wstring(GetCurrentProcessId()) +
            L"_" + std::to_wstring(GetTickCount64()) + L".ini";
    return base;
}

bool anyTempSiblingsExist(const std::wstring& path)
{
    WIN32_FIND_DATAW fd{};
    const std::wstring pattern = path + L".tmp.*";
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    FindClose(h);
    return true;
}

void renderSyntheticGrid(double yawRad, double pitchRad, double fovYDeg, double aspect,
                         std::array<float, DelayEstimator::kGridPixels>& outGrid)
{
    const double pTanY = std::tan(fovYDeg * 0.5 * kPi / 180.0);
    const double pTanX = pTanY * aspect;
    for (uint32_t y = 0; y < DelayEstimator::kGridH; ++y) {
        for (uint32_t x = 0; x < DelayEstimator::kGridW; ++x) {
            const double nx = (static_cast<double>(x) + 0.5) / DelayEstimator::kGridW * 2.0 - 1.0;
            const double ny = (static_cast<double>(y) + 0.5) / DelayEstimator::kGridH * 2.0 - 1.0;
            const double az = std::atan(nx * pTanX) + yawRad;
            const double el = std::atan(-ny * pTanY) + pitchRad;
            const double v = 0.5
                + 0.22 * std::sin(az * 7.0) * std::cos(el * 6.0)
                + 0.18 * std::cos(az * 13.0 + el * 9.0)
                + 0.10 * std::sin(az * 21.0 - el * 15.0);
            outGrid[static_cast<size_t>(y) * DelayEstimator::kGridW + x] = static_cast<float>(v);
        }
    }
}

int runSelftest(bool lowPower)
{
    int passed = 0;
    int failed = 0;
    auto check = [&](bool ok, const char* name) {
        if (ok) {
            ++passed;
        } else {
            ++failed;
            std::cerr << "FAIL: " << name << "\n";
        }
    };

    // 1. CPU mouse ring tests (leaky decay + delay-locked delta).
    {
        auto mtPtr = std::make_unique<MouseTracker>();
        auto& mt = *mtPtr;
        mt.setDegPerCount(0.1);
        mt.setDecayMs(40.0);
        mt.setDelayLocked(false);
        mt.injectSample(1.000, 30, -20); // +3 deg yaw, +2 deg pitch
        const AngleDelta d0 = mt.sampleWarpDelta(1.000);
        check(std::fabs(d0.yawRad * 180.0 / kPi - 3.0) < 1e-4, "leaky yaw initial = +3 deg");
        check(std::fabs(d0.pitchRad * 180.0 / kPi - 2.0) < 1e-4, "leaky pitch initial = +2 deg");
        const AngleDelta d1 = mt.sampleWarpDelta(1.200); // 5 time constants later -> near 0
        check(std::fabs(d1.yawRad) < std::fabs(d0.yawRad) * 0.02, "leaky yaw decays smoothly toward 0");

        mt.setDelayLocked(true);
        mt.setDelayMs(30.0);
        mt.injectSample(2.000, 0, 0);
        mt.injectSample(2.020, 40, 0); // +4 deg at t=2.020 (within 30 ms of 2.040)
        mt.injectSample(2.040, 10, 0); // +1 deg at t=2.040
        const AngleDelta dl = mt.sampleWarpDelta(2.040); // now-30ms = 2.010 -> past sample is t=2.000
        check(std::fabs(dl.yawRad * 180.0 / kPi - 5.0) < 1e-4, "delay-locked ring = +5 deg");
        const auto held = mt.sampleWarpDelta(2.064, nullptr, 2.040);
        mt.setDelayMs(5);
        check(held.yawRad == dl.yawRad && mt.sampleWarpDelta(2.066, nullptr, 2.040).yawRad == held.yawRad,
              "repeated capture retains the entire flick across delay changes");
        check(mt.sampleWarpDelta(2.070, nullptr, 2.070).yawRad == 0, "new capture retires the flick");
        check(mt.sampleWarpDelta(2.071, nullptr, 2.100).yawRad == 0, "reject future capture");
        double peaks[111]{};
        std::fill_n(peaks, 111, 1.0);
        check(!DelayEstimator::distinctPeak(peaks, 111, 0), "reject constant pan plateau");
        std::fill_n(peaks, 111, 0.0);
        peaks[0] = peaks[60] = 1;
        check(!DelayEstimator::distinctPeak(peaks, 111, 0), "reject periodic aliases");
        peaks[60] = 0;
        check(DelayEstimator::distinctPeak(peaks, 111, 0), "accept distinct boundary peak");
        const uint64_t fences[] = {23, 22};
        const bool pending[] = {true, true};
        check(RotOverlayDx12::oldestProbe(fences, pending) == 1, "poll wrapped slots by fence order");
        check(mt.rawTotalDx() == 80, "rawTotalDx tracks cumulative horizontal counts");
    }

    for (bool locked : {false, true}) {
        auto mousePtr = std::make_unique<MouseTracker>();
        auto& mouse = *mousePtr;
        mouse.setDelayLocked(locked);
        mouse.injectSample(1.0, 1, 0);
        mouse.sampleWarpDelta(1.0);
        mouse.injectSample(2.990, 400, -200);
        mouse.resetWarpDelta();
        const auto resumed = mouse.sampleWarpDelta(3.0);
        check(resumed.yawRad == 0 && resumed.pitchRad == 0, "discard paused motion on resume");
        mouse.injectSample(3.005, 10, 0);
        const auto fresh = mouse.sampleWarpDelta(3.010);
        check(std::fabs(fresh.yawRad * 180.0 / kPi - 0.22) < 1e-6 && fresh.pitchRad == 0,
              "only fresh movement contributes after resume");
    }

    {
        auto mousePtr = std::make_unique<MouseTracker>();
        auto& mouse = *mousePtr;
        for (int i = 0; i < 16; ++i) {
            const bool started = mouse.start();
            mouse.stop();
            check(started, "raw input tracker starts and stops immediately");
        }
    }

    {
        auto mousePtr = std::make_unique<MouseTracker>();
        auto& mouse = *mousePtr;
        for (int i = 0; i < 5000; ++i) {
            mouse.injectSample(1.0 + i / 8000.0, 1, 0);
        }
        MouseTracker::History history;
        mouse.snapshotHistory(history);
        check(!history.coversStart(1.0) && history.coversStart(1.2), "mouse snapshot detects history overwritten at 8 kHz");
        for (int i = 5000; i < 10000; ++i) {
            mouse.injectSample(1.0 + i / 8000.0, 1, 0);
        }
        const auto delta = history.queryDeltaBetween(1.2, 1.25);
        check(std::fabs(delta.yawRad * 180.0 / kPi - 8.8) < 1e-6,
              "mouse snapshot preserves motion across live ring wraparound");
    }

    const float controlTanY = static_cast<float>(std::tan(kPi / 6.0));
    const auto controlIdle = limitControlRotation({}, controlTanY);
    check(controlIdle.yawRad == 0.0 && controlIdle.pitchRad == 0.0, "Control leaves idle view untouched");
    const AngleDelta slowPan{0.002, -0.001};
    const auto controlPan = limitControlRotation(slowPan, controlTanY);
    check(controlPan.yawRad == slowPan.yawRad && controlPan.pitchRad == slowPan.pitchRad,
          "Control keeps small corrections");
    const auto controlFlick = limitControlRotation({0.24, -0.12}, controlTanY);
    const double centerPixels = std::tan(std::hypot(controlFlick.yawRad, controlFlick.pitchRad)) *
                                540.0 / controlTanY;
    check(centerPixels > 7.0 && centerPixels < 7.6 && controlFlick.pitchRad == -0.5 * controlFlick.yawRad,
          "Control limits the combined correction to a small screen displacement");

    // 2. GPU homography tests at 1920x1080.
    RotOverlayDx12 dx;
    if (!dx.init(nullptr, 0, 0, lowPower)) {
        std::cerr << "FAIL: DX12 init: " << dx.lastError() << "\n";
        return 1;
    }
    std::cout << "=== Open Framewarp Pure-Rotation Overlay Selftest (1920x1080) ===\n";
    std::cout << "GPU: " << wideToUtf8(dx.adapterName()) << "\n";

    const uint32_t W = 1920, H = 1080;
    const size_t pxCount = static_cast<size_t>(W) * H;
    std::vector<uint8_t> src(pxCount * 4, 0), out(pxCount * 4, 0);
    const double fovYDeg = 70.0;
    const double tanY = std::tan(fovYDeg * 0.5 * kPi / 180.0);
    const double tanX = tanY * (static_cast<double>(W) / static_cast<double>(H));
    const int barX = static_cast<int>(std::lround(((std::tan(3.0 * kPi / 180.0) / tanX) * 0.5 + 0.5) * W - 0.5));
    const int barY = static_cast<int>(std::lround((0.5 - (std::tan(-2.0 * kPi / 180.0) / tanY) * 0.5) * H - 0.5));

    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            const size_t i = (static_cast<size_t>(y) * W + x) * 4;
            src[i + 3] = 255;
            if (std::abs(static_cast<int>(x) - barX) <= 2) {
                src[i + 0] = 255; src[i + 1] = 255; src[i + 2] = 255;
            }
            if (std::abs(static_cast<int>(y) - barY) <= 2) {
                src[i + 0] = 0; src[i + 1] = 0; src[i + 2] = 255;
            }
            if (std::abs(static_cast<int>(x) - static_cast<int>(W / 2)) <= 4 &&
                std::abs(static_cast<int>(y) - static_cast<int>(H / 2)) <= 4) {
                src[i + 0] = 0; src[i + 1] = 255; src[i + 2] = 0;
            }
            if (y >= H - 32) {
                src[i + 0] = 255; src[i + 1] = 80; src[i + 2] = 0;
            }
        }
    }

    OverlaySettings cfg{};
    cfg.fovYDeg = fovYDeg;
    cfg.overscan = 1.0;
    cfg.crosshairRadiusPx = 0.0;
    cfg.hudBottomPx = 0;
    cfg.clampBorder = false;

    // 2.1 Passthrough exactness.
    check(dx.runOffscreenTest(W, H, src.data(), {}, cfg, true, out.data()), "passthrough run");
    double passErr = 0.0;
    for (size_t i = 0; i < src.size(); ++i) passErr += std::abs(static_cast<int>(src[i]) - static_cast<int>(out[i]));
    passErr /= static_cast<double>(src.size());
    std::cout << "[Test 1] Passthrough MAE: " << passErr << "\n";
    check(passErr == 0.0, "passthrough MAE == 0");

    // 2.2 Pure yaw (+3 deg) must pull the white bar straight to center.
    double yawMs = 0.0;
    const AngleDelta dYaw{3.0 * kPi / 180.0, 0.0};
    check(dx.runOffscreenTest(W, H, src.data(), dYaw, cfg, false, out.data(), &yawMs), "yaw warp run");
    double sumX = 0.0, sumWX = 0.0;
    for (uint32_t x = W / 2 - 40; x <= W / 2 + 40; ++x) {
        const size_t i = (static_cast<size_t>(200) * W + x) * 4;
        const double v = static_cast<double>(out[i + 0] + out[i + 1] + out[i + 2]);
        if (v > 32.0) { sumX += (static_cast<double>(x) + 0.5) * v; sumWX += v; }
    }
    const double centX = (sumWX > 0.0) ? (sumX / sumWX) : -1.0;
    std::cout << "[Test 2] +3 deg yaw bar centroid x=" << centX << " (expected " << (W * 0.5)
              << ") | 1080p GPU: " << yawMs << " ms\n";
    check(std::fabs(centX - W * 0.5) <= 1.0, "yaw +3 deg lands at screen center");

    // 2.3 Pure pitch (-2 deg) must pull the red bar straight to center.
    const AngleDelta dPitch{0.0, -2.0 * kPi / 180.0};
    check(dx.runOffscreenTest(W, H, src.data(), dPitch, cfg, false, out.data()), "pitch warp run");
    double sumY = 0.0, sumWY = 0.0;
    for (uint32_t y = H / 2 - 40; y <= H / 2 + 40; ++y) {
        const size_t i = (static_cast<size_t>(y) * W + 200) * 4;
        const double v = static_cast<double>(out[i + 2]);
        if (v > 16.0) { sumY += (static_cast<double>(y) + 0.5) * v; sumWY += v; }
    }
    const double centY = (sumWY > 0.0) ? (sumY / sumWY) : -1.0;
    std::cout << "[Test 3] -2 deg pitch bar centroid y=" << centY << " (expected " << (H * 0.5) << ")\n";
    check(std::fabs(centY - H * 0.5) <= 1.0, "pitch -2 deg lands at screen center");

    // 2.4 Static crosshair + bottom HUD lock under large +5 deg yaw.
    cfg.crosshairRadiusPx = 12.0;
    cfg.hudBottomPx = 32;
    const AngleDelta dBig{5.0 * kPi / 180.0, 0.0};
    check(dx.runOffscreenTest(W, H, src.data(), dBig, cfg, false, out.data()), "mask warp run");
    const size_t ci = (static_cast<size_t>(H / 2) * W + (W / 2)) * 4;
    const size_t hi = (static_cast<size_t>(H - 8) * W + 400) * 4;
    const bool crossLocked = (out[ci + 0] == 0 && out[ci + 1] == 255 && out[ci + 2] == 0);
    const bool hudLocked = (out[hi + 0] == 255 && out[hi + 1] == 80 && out[hi + 2] == 0);
    std::cout << "[Test 4] Static crosshair lock=" << (crossLocked ? "OK" : "FAIL")
              << " | bottom HUD lock=" << (hudLocked ? "OK" : "FAIL") << "\n";
    check(crossLocked, "crosshair stays locked under +5 deg yaw");
    check(hudLocked, "bottom HUD strip stays locked under +5 deg yaw");

    // 2.5 Border fill check.
    const size_t ei = (static_cast<size_t>(200) * W + (W - 2)) * 4;
    check(out[ei + 0] == 0 && out[ei + 1] == 0 && out[ei + 2] == 0, "exposed border is black when clampBorder=false");

    for (bool graphics : {false, true}) {
        OverlaySettings mask{};
        mask.crosshairRadiusPx = 0;
        mask.overscan = 1;
        const auto marker = (size_t(H / 2) * W + W / 3) * 4;
        for (int frame = 0; frame < 4; ++frame) {
            const auto bg = uint8_t(20 + frame * 35);
            std::fill(src.begin(), src.end(), bg);
            src[marker + 1] = 255;
            src[marker] = src[marker + 2] = 0;
            mask.staticHud = frame != 0;
            check(dx.runOffscreenTest(W, H, src.data(), dBig, mask, false, out.data(), nullptr, graphics,
                                      1.0 + frame * 0.01),
                  "temporal HUD fixture");
            check(out[marker + 1] == (frame == 3 ? 255 : bg), "stable HUD after two previous frames");
        }
        check(dx.runOffscreenTest(W, H, src.data(), dBig, mask, false, out.data(), nullptr, graphics, 1.03),
              "input-only repeat fixture");
        check(out[marker + 1] == 255, "repeat preserves distinct history");
        src[marker + 1] = 0;
        check(dx.runOffscreenTest(W, H, src.data(), dBig, mask, false, out.data(), nullptr, graphics),
              "temporal HUD rejection fixture");
        check(out[marker + 1] == 125, "changed marker returns to warped scene");
    }

    // Odd dimensions exercise the last texel of every pyramid level.
    for (bool graphics : {false,true}) {
        constexpr unsigned w = 321, h = 181;
        const auto marker = (size_t(h/2)*w+w/3)*4;
        const auto border = (size_t(h/2)*w+w-2)*4;
        std::vector<uint8_t> image(w*h*4), result(image.size());
        OverlaySettings q{};
        q.preset = OverlayPreset::Quality;
        q.cubic = true;
        q.crosshairRadiusPx = 0;
        q.overscan = 1;
        auto draw = [&](double t) {
            return dx.runOffscreenTest(w,h,image.data(),dBig,q,false,result.data(),nullptr,graphics,t);
        };
        dx.invalidateHistory();
        for (int frame=0; frame<3; ++frame) {
            std::fill(image.begin(),image.end(),uint8_t(50+frame*20));
            image[marker+1] = 255;
            image[marker] = image[marker+2] = 0;
            q.frameMotion = {0.025,0};
            check(draw(4+frame*0.02),"quality mask and reconstruction dispatch");
            if (!frame) check(std::abs(int(result[border])-50)<=1,"pull-push fills unsupported border");
        }
        check(result[marker+1]==255,"temporal confidence protects moving-background HUD");
        q.view = DebugView::Hud;
        check(draw(4.04) && result[marker+2]>160 && result[marker+2]<225,
              "mask heatmap retains confidence on repeated capture");
        q.view = DebugView::Edges;
        check(draw(4.04) && result[border+2]==255 && result[border]==0,"edge visualization");
        q.view = DebugView::Split;
        const size_t spot = (size_t(h/4)*w+w/4)*4;
        // A feature newly introduced on the left cannot have HUD confidence.
        image[spot] = 240;
        check(draw(4.04) && result[spot]==240,"split leaves left half intact");
        image[spot] = 90;
        q.view = DebugView::Fill;
        check(draw(4.04) && result[border]>0,"filled pyramid debug view");
        q.view = DebugView::Normal;
        std::fill(image.begin(),image.end(),uint8_t(235));
        check(draw(4.06) && result[border]>230 && result[marker+1]>230,"scene cut rejects stale history");
        // A leftward camera turn exposes the prior frame to the right.
        q.frameMotion = {-0.13,0};
        std::fill(image.begin(),image.end(),uint8_t(210));
        check(draw(4.08) && result[border]>227,"history supplies real pixels beyond right edge");
        q.preset = OverlayPreset::Balanced;
        q.view = DebugView::Hud;
        check(draw(5.0) && result[marker+2]==0,"history expires after discontinuity");
        q.view = DebugView::Normal;
        q.preset = OverlayPreset::Performance;
        for (unsigned y=0;y<h;++y) for (unsigned x=0;x<w;++x)
            image[(y*w+x)*4] = x%4<2 ? 180 : 60;
        q.cubic = false;
        check(draw(5.1),"linear reference");
        const auto linear = result;
        q.cubic = true;
        check(draw(5.1) && result != linear,"five-tap filter changes fractional samples");
        check(dx.runOffscreenTest(w,h,image.data(),{},q,false,result.data(),nullptr,graphics,5.2)
              && result==image,"five-tap filter preserves pixel centers");
    }
    const auto gentle = limitExposure(slowPan,tanX,tanY,1.02,0.06);
    check(gentle.yawRad == slowPan.yawRad && gentle.pitchRad == slowPan.pitchRad,"edge knee preserves small turns");
    const auto bounded = limitExposure({0.2,-0.1},tanX,tanY,1.02,0.06);
    check(bounded.yawRad>0 && bounded.yawRad<0.2 && bounded.pitchRad == -0.5*bounded.yawRad,
          "edge limit preserves diagonal direction");
    for (double aspect : {1.0,16.0/9.0,21.0/9.0}) {
        const double tx = tanY*aspect;
        for (double zoom : {1.0,1.02,1.1}) {
            bool valid = true;
            double last = 0;
            for (int step=0;step<=120;++step) {
                const double yaw = 0.002*step;
                const auto d = limitExposure({yaw,-0.5*yaw},tx,tanY,zoom,0.06);
                const auto r = buildRotationMatrix(d.yawRad,d.pitchRad);
                valid &= d.yawRad >= last-1e-5 && d.yawRad <= yaw+1e-6;
                last = d.yawRad;
                for (double x : {-tx/zoom,tx/zoom}) for (double y : {-tanY/zoom,tanY/zoom}) {
                    auto ray = [&](int i){return r.row0[i]*x+r.row1[i]*y+r.row2[i];};
                    valid &= std::abs(ray(0)) <= tx*ray(2)*1.12001 && std::abs(ray(1)) <= tanY*ray(2)*1.12001;
                }
            }
            check(valid,"smooth edge knee stays within combined corner budget");
        }
    }
    const uint32_t lineX = W / 8;
    std::fill(src.begin(), src.end(), uint8_t{32});
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = lineX - 2; x <= lineX + 2; ++x) {
            const size_t i = (static_cast<size_t>(y) * W + x) * 4;
            std::fill_n(src.data() + i, 4, uint8_t{255});
        }
    }
    cfg.crosshairRadiusPx = 0.0;
    cfg.hudBottomPx = 0;
    cfg.overscan = kWarpGuardZoom;
    const auto lineCentroid = [&](uint32_t y) {
        double weight = 0.0;
        double moment = 0.0;
        for (uint32_t x = 0; x < W; ++x) {
            const size_t i = (static_cast<size_t>(y) * W + x) * 4;
            const int value = std::max(0, static_cast<int>(out[i]) - 32);
            weight += value;
            moment += x * value;
        }
        return weight > 0.0 ? moment / weight : -1.0;
    };
    check(dx.runOffscreenTest(W, H, src.data(), {}, cfg, false, out.data(), nullptr, true),
          "guarded graphics warp at rest");
    const double lineAtRest = lineCentroid(H / 2);
    const double expectedAtRest = (lineX + 0.5 - W * 0.5) * kWarpGuardZoom + W * 0.5 - 0.5;
    check(std::fabs(lineAtRest - expectedAtRest) < 0.25, "idle gameplay keeps the same guard-band zoom");

    for (const double sign : {-1.0, 1.0}) {
        for (const double degrees : {0.25, 12.0}) {
            const AngleDelta request{sign * degrees * kPi / 180.0, 0.8 * degrees * kPi / 180.0};
            const auto fit = fitRotationToFrame(request, static_cast<float>(tanX), static_cast<float>(tanY), W, H);
            check(degrees > 1.0 || (fit.yawRad == request.yawRad && fit.pitchRad == request.pitchRad),
                  "slow pan keeps the requested correction");
            check(dx.runOffscreenTest(W, H, src.data(), fit, cfg, false, out.data(), nullptr, true),
                  "guarded graphics warp with yaw and pitch");
            bool covered = true;
            for (size_t i = 0; i < out.size(); i += 4) covered &= out[i] >= 32;
            check(covered, "guard band keeps every pixel in bounds");
            const double top = lineCentroid(H / 8);
            const double center = lineCentroid(H / 2);
            const double bottom = lineCentroid(7 * H / 8);
            check(top > 0.0 && bottom > 0.0 && std::fabs(center - (top + bottom) * 0.5) < 0.25,
                  "line stays straight near the edge");
            check((lineAtRest - center) * sign > 1.0, "yaw shifts the scene in the correct direction");
        }
    }

    // 144 Hz presentation with 1-3 captured poses per base frame.
    // The ground truth here assumes each generated pose has a known timestamp.
    for (int fps : {35,60,120}) for (int mult : {1,2,3}) {
        auto tracker = std::make_unique<MouseTracker>();
        tracker->setDelayLocked(true);
        tracker->setDelayMs(36);
        tracker->setDegPerCount(0.025);
        int cursor = 0;
        std::array<double,2100> angle{};
        double error = 0, rolling = 0;
        for (int i=16; i<=288; ++i) {
            const double now = i/144.0;
            const int frame = int(now*fps*mult);
            const int held = frame - ((frame%19 == 0) ? 1 : 0);
            const double stamp = double(held)/(fps*mult);
            while (cursor < int(now*1000)) {
                ++cursor;
                const int dxCount = cursor%160<65 ? 2 : cursor%160<110 ? 0 : -2;
                tracker->injectSample(cursor*0.001,dxCount,0);
                angle[cursor] = angle[cursor-1]+dxCount*0.025;
            }
            const double truth = angle[cursor]-angle[size_t((stamp-0.036)*1000)];
            const auto actual = tracker->sampleWarpDelta(now,nullptr,stamp);
            error += std::abs(actual.yawRad*180/kPi-truth);
            rolling += std::abs(angle[cursor]-angle[size_t((now-0.036)*1000)]-truth);
        }
        std::cout << "  Replay " << fps << "x" << mult << " mean residual (deg) rolling="
                  << rolling/273 << " anchored=" << error/273 << "\n";
        check(error/273 < 0.012 && error<rolling,"capture anchor tracks held frames at 144 Hz");
    }

    // 3. Quantitative 20 FPS / 30 FPS / 2x-4x MFG tracking-error simulation.
    {
        auto simMode = [&](double baseFps, int mfgMult, double renderPipeMs, bool useDelayLock, double paramMs) {
            auto simPtr = std::make_unique<MouseTracker>();
            auto& sim = *simPtr;
            sim.setDegPerCount(0.05);
            sim.setDelayLocked(useDelayLock);
            if (useDelayLock) sim.setDelayMs(paramMs);
            else sim.setDecayMs(paramMs);

            const double dt = 0.001;
            const double framePeriod = 1.0 / baseFps;
            const double totalDelay = (renderPipeMs * 0.001) + static_cast<double>(mfgMult - 1) * framePeriod;
            std::vector<double> trueAngle(2001, 0.0);
            double cumDeg = 0.0;
            double absErrSum = 0.0;
            double maxOvershoot = 0.0;
            int nEval = 0;

            for (int ms = 0; ms <= 2000; ++ms) {
                const double t = ms * dt;
                int dxCount = 0;
                if (ms >= 500 && ms < 550) dxCount = 2;
                else if (ms >= 1000 && ms < 1500) dxCount = 1;
                cumDeg += dxCount * 0.05;
                trueAngle[static_cast<size_t>(ms)] = cumDeg;
                if (dxCount != 0) sim.injectSample(t, dxCount, 0);

                if (ms >= 400 && (ms % 4 == 0)) {
                    const double gameSampleT = t - totalDelay;
                    const int gIdx = std::clamp(static_cast<int>(std::lround(gameSampleT * 1000.0)), 0, ms);
                    const double displayedGameDeg = trueAngle[static_cast<size_t>(gIdx)];
                    double warpDeg = 0.0;
                    if (paramMs >= 0.0) {
                        warpDeg = sim.sampleWarpDelta(t).yawRad * (180.0 / kPi);
                    }
                    const double shownDeg = displayedGameDeg + warpDeg;
                    const double err = shownDeg - cumDeg;
                    absErrSum += std::fabs(err);
                    if (err > maxOvershoot) maxOvershoot = err;
                    ++nEval;
                }
            }
            return std::pair<double, double>{absErrSum / nEval, maxOvershoot};
        };

        std::cout << "\n[Test 5] Simulated 20/30 FPS + MFG tracking error (lower mean err = snappier):\n";
        for (auto [fps, mfg, pipe] : std::vector<std::tuple<double,int,double>>{
                 {20.0, 1, 50.0}, {30.0, 1, 33.3}, {30.0, 2, 33.3}, {30.0, 4, 33.3}}) {
            const double totalMs = pipe + static_cast<double>(mfg - 1) * (1000.0 / fps);
            const auto base = simMode(fps, mfg, pipe, false, -1.0);
            const auto leaky = simMode(fps, mfg, pipe, false, 45.0);
            const auto dlock = simMode(fps, mfg, pipe, true, totalMs);
            std::cout << "  " << int(fps) << "fps " << mfg << "xFG (" << totalMs << "ms delay): "
                      << "raw err=" << base.first << " deg | "
                      << "leaky(45ms) err=" << leaky.first << " deg (overshoot " << leaky.second << ") | "
                      << "delayLock err=" << dlock.first << " deg (overshoot " << dlock.second << ")\n";
            check(dlock.first < base.first * 0.15, "delay-locked cuts tracking error >85%");
            check(leaky.first < base.first * 0.70, "leaky cuts tracking error >30%");
        }
    }

    // 4. Optical-flow auto-delay estimator proof (Test 6).
    const double aspect = static_cast<double>(W) / static_cast<double>(H);
    {
        std::cout << "\n[Test 6] Auto optical-flow delay estimator (64x36 luma cross-correlation):\n";
        for (double trueDelayMs : {33.0, 67.0, 133.0}) {
            auto mtPtr = std::make_unique<MouseTracker>();
            auto& mt = *mtPtr;
            mt.setDegPerCount(0.05);
            for (int ms = 0; ms <= 1600; ++ms) {
                const double t = ms * 0.001;
                const double vx = std::sin(t * 11.3) * 1.6 + std::cos(t * 23.7) * 0.9;
                const double vy = std::cos(t * 9.1) * 1.2 + std::sin(t * 19.4) * 0.7;
                const int mdx = static_cast<int>(std::lround(vx * 3.0));
                const int mdy = static_cast<int>(std::lround(vy * 3.0));
                if (mdx != 0 || mdy != 0) mt.injectSample(t, mdx, mdy);
            }

            auto estPtr = std::make_unique<DelayEstimator>();
            auto& est = *estPtr;
            auto gridPtr = std::make_unique<std::array<float, DelayEstimator::kGridPixels>>();
            auto& grid = *gridPtr;
            DelayEstimate last{};
            for (int ms = 200; ms <= 1550; ms += 33) {
                const double tCap = ms * 0.001;
                const double tRender = tCap - trueDelayMs * 0.001;
                const AngleDelta pose = mt.queryDeltaBetween(0.0, tRender);
                renderSyntheticGrid(pose.yawRad, pose.pitchRad, fovYDeg, aspect, grid);
                last = est.update(tCap, grid.data(), fovYDeg, aspect, mt);
            }
            const double errMs = std::fabs(last.delayMs - trueDelayMs);
            std::cout << "  true=" << trueDelayMs << " ms -> est=" << last.delayMs
                      << " ms (err=" << errMs << " ms, conf=" << last.confidence
                      << ", events=" << last.motionEvents << ")\n";
            check(last.locked && last.confidence >= 0.65, "auto-delay locks with high confidence");
            check(errMs <= 8.0, "auto-delay within +/- 8 ms of ground truth");
        }
    }

    // 5. Profile INI persistence, escaping, CLI precedence, and atomic write (Test 7).
    {
        std::cout << "\n[Test 7] Per-game INI profile persistence & atomic write:\n";
        const std::wstring iniPath = makeTempIniPath("profile");
        DeleteFileW(iniPath.c_str());

        check(sanitizeSectionName(L"ULTRAKILL [Demo] v2.exe") == "ultrakill_demo_v2.exe",
              "profile sanitizes brackets/spaces/case");
        check(sanitizeSectionName(L"  [bad]\r\nname!!  ") == "bad_name",
              "profile strips newlines/special chars");
        check(sanitizeSectionName(L"___") == "default",
              "profile empty fallback is 'default'");

        GameProfile p1{};
        p1.fov = 90.5;
        p1.sens = 0.022345;
        p1.delayMs = 41.25;
        p1.delayLocked = true;
        p1.vrrHz = 144.0;
        p1.overscan = 1.03;
        p1.staticHud = true;
        p1.preset = "quality";
        p1.cubic = false;
        p1.edgeBudget = 6.5;
        p1.invertY = false;
        p1.maxWarpDeg = 10.5;
        check(saveGameProfile(iniPath, "ultrakill.exe", p1), "profile save game 1");
        check(!anyTempSiblingsExist(iniPath), "profile atomic write leaves no temp files");

        GameProfile p2{};
        p2.fov = 105.0;
        p2.sens = 0.044;
        p2.invertY = true;
        check(saveGameProfile(iniPath, "DOOM Eternal [Win64]", p2), "profile save game 2");
        check(!anyTempSiblingsExist(iniPath), "profile atomic write game 2 leaves no temp files");

        GameProfile loaded1{}, loaded2{};
        bool found1 = false, found2 = false, foundMissing = false;
        check(loadGameProfile(iniPath, "ULTRAKILL.EXE", loaded1, &found1) && found1,
              "profile reload game 1 case-insensitive");
        check(loadGameProfile(iniPath, "DOOM Eternal [Win64]", loaded2, &found2) && found2,
              "profile reload game 2 sanitized round-trip");
        GameProfile missing{};
        check(!loadGameProfile(iniPath, "nonexistent.exe", missing, &foundMissing) && !foundMissing,
              "profile missing section reports not found");

        check(loaded1.fov && std::fabs(*loaded1.fov - 90.5) < 1e-6, "profile fov round-trip");
        check(loaded1.sens && std::fabs(*loaded1.sens - 0.022345) < 1e-7, "profile sens round-trip");
        check(loaded1.delayMs && std::fabs(*loaded1.delayMs - 41.25) < 1e-6, "profile delayMs round-trip");
        check(loaded1.delayLocked && *loaded1.delayLocked, "profile delayLocked round-trip");
        check(loaded1.vrrHz && std::fabs(*loaded1.vrrHz - 144.0) < 1e-6, "profile vrrHz round-trip");
        check(loaded1.overscan && std::fabs(*loaded1.overscan - 1.03) < 1e-6, "profile overscan round-trip");
        check(loaded1.preset == p1.preset && loaded1.cubic == p1.cubic && loaded1.edgeBudget == p1.edgeBudget,
              "profile preserves custom preset and sampling options");
        check(loaded1.staticHud && *loaded1.staticHud, "profile staticHud round-trip");
        check(loaded1.invertY && !*loaded1.invertY, "profile invertY round-trip");
        check(loaded1.maxWarpDeg && std::fabs(*loaded1.maxWarpDeg - 10.5) < 1e-6, "profile maxWarpDeg round-trip");
        check(loaded2.fov && std::fabs(*loaded2.fov - 105.0) < 1e-6, "profile game 2 preserved");
        check(loaded2.invertY && *loaded2.invertY, "profile game 2 invertY preserved");

        // Update game 1 and verify game 2 + custom comment stay intact.
        const std::string withComment = "; user comment line\r\n";
        std::string cur;
        check(profile_detail::readAllBytes(iniPath, cur), "read temp ini");
        check(profile_detail::writeAllBytesAtomic(iniPath, withComment + cur), "prepend comment");
        GameProfile p1Updated = p1;
        p1Updated.fov = 95.0;
        p1Updated.sens = 0.03125;
        check(saveGameProfile(iniPath, "ultrakill.exe", p1Updated), "update game 1 section");
        std::string afterUpdate;
        check(profile_detail::readAllBytes(iniPath, afterUpdate), "read updated ini");
        check(afterUpdate.find("; user comment line") != std::string::npos, "profile update preserves comments");
        check(loadGameProfile(iniPath, "ultrakill.exe", loaded1) && std::fabs(*loaded1.fov - 95.0) < 1e-6 &&
              std::fabs(*loaded1.sens - 0.03125) < 1e-7, "profile update persists new values");
        check(loadGameProfile(iniPath, "DOOM Eternal [Win64]", loaded2) && std::fabs(*loaded2.fov - 105.0) < 1e-6,
              "profile update preserves sibling section");

        // Corrupt / NaN / out-of-range values are rejected or clamped safely.
        const std::string corrupt =
            "[corrupt.exe]\r\n"
            "fov=999\r\n"
            "sens=nan\r\n"
            "delayMs=inf\r\n"
            "overscan=0.5\r\n"
            "maxWarpDeg=120\r\n";
        check(profile_detail::writeAllBytesAtomic(iniPath, corrupt), "write corrupt ini");
        GameProfile cp{};
        check(loadGameProfile(iniPath, "corrupt.exe", cp), "load corrupt section");
        check(cp.fov && *cp.fov == 140.0, "corrupt fov clamped to 140");
        check(!cp.sens.has_value(), "corrupt NaN sens rejected");
        check(!cp.delayMs.has_value(), "corrupt Inf delayMs rejected");
        check(cp.overscan && *cp.overscan == 1.0, "corrupt overscan clamped to 1.0");
        check(cp.maxWarpDeg && *cp.maxWarpDeg == 45.0, "corrupt maxWarpDeg clamped to 45");

        // CLI precedence over INI over default.
        check(resolveSetting(true, 110.0, loaded1.fov, 70.0) == 110.0, "CLI overrides INI");
        check(resolveSetting(false, 70.0, loaded1.fov, 70.0) == 95.0, "INI overrides default");
        check(resolveSetting(false, 70.0, std::optional<double>{}, 70.0) == 70.0, "default used when unset");

        DeleteFileW(iniPath.c_str());
    }

    // 6. F12 360-degree sensitivity calibration math & guards (Test 8).
    {
        std::cout << "\n[Test 8] F12 360-degree calibration math & guards:\n";
        Turn360Calibrator cal;
        check(!cal.finish(1000).ok, "calib finish rejected when inactive");
        cal.start(1000);
        check(cal.active(), "calib becomes active");
        const auto pos = cal.finish(1000 + 16364);
        check(pos.ok && pos.counts == 16364 && std::fabs(pos.degPerCount - (360.0 / 16364.0)) < 1e-9,
              "calib positive 360 turn computes exact deg/count");
        check(!cal.active(), "calib resets after finish");

        cal.start(500);
        const auto neg = cal.finish(500 - 8000);
        check(neg.ok && neg.counts == 8000 && std::fabs(neg.degPerCount - 0.045) < 1e-9,
              "calib negative 360 turn computes exact deg/count");

        cal.start(100);
        const auto zero = cal.finish(100);
        check(!zero.ok && zero.counts == 0, "calib rejects zero counts");

        cal.start(100);
        const auto tiny = cal.finish(150);
        check(!tiny.ok && tiny.counts == 50, "calib rejects <100 counts");

        cal.start(0);
        const auto hugeDeg = cal.finish(150); // 360/150 = 2.4 > 2.0 max
        check(!hugeDeg.ok, "calib rejects insane high deg/count (>2.0)");

        cal.start(0);
        const auto extreme = cal.finish(std::numeric_limits<int64_t>::max());
        check(!extreme.ok, "calib rejects insane low deg/count (<0.0005)");

        cal.start(1000);
        cal.cancel();
        check(!cal.active() && !cal.finish(20000).ok, "calib Escape cancel clears state");
    }

    // 7. Auto-sensitivity estimation accuracy on synthetic shifted frames (Test 9).
    {
        std::cout << "\n[Test 9] Auto-sensitivity estimator (yaw OLS, confidence-gated):\n";
        const double trueDelayMs = 67.0;
        const double trueSens = 0.05;
        for (double cfgSens : {0.025, 0.075}) {
            auto trueMousePtr = std::make_unique<MouseTracker>();
            auto cfgMousePtr = std::make_unique<MouseTracker>();
            auto& trueMouse = *trueMousePtr;
            auto& cfgMouse = *cfgMousePtr;
            trueMouse.setDegPerCount(trueSens);
            cfgMouse.setDegPerCount(cfgSens);
            for (int ms = 0; ms <= 1800; ++ms) {
                const double t = ms * 0.001;
                const double vx = std::sin(t * 11.3) * 1.6 + std::cos(t * 23.7) * 0.9;
                const double vy = std::cos(t * 9.1) * 1.1 + std::sin(t * 19.4) * 0.6;
                const int mdx = static_cast<int>(std::lround(vx * 3.0));
                const int mdy = static_cast<int>(std::lround(vy * 3.0));
                if (mdx != 0 || mdy != 0) {
                    trueMouse.injectSample(t, mdx, mdy);
                    cfgMouse.injectSample(t, mdx, mdy);
                }
            }
            auto estPtr = std::make_unique<DelayEstimator>();
            auto& est = *estPtr;
            auto gridPtr = std::make_unique<std::array<float, DelayEstimator::kGridPixels>>();
            auto& grid = *gridPtr;
            DelayEstimate last{};
            for (int ms = 200; ms <= 1750; ms += 33) {
                const double tCap = ms * 0.001;
                const double tRender = tCap - trueDelayMs * 0.001;
                const AngleDelta pose = trueMouse.queryDeltaBetween(0.0, tRender);
                renderSyntheticGrid(pose.yawRad, pose.pitchRad, fovYDeg, aspect, grid);
                last = est.update(tCap, grid.data(), fovYDeg, aspect, cfgMouse);
            }
            const double relErr = std::fabs(last.suggestedDegPerCount - trueSens) / trueSens;
            std::cout << "  cfg=" << cfgSens << " true=" << trueSens
                      << " -> suggested=" << last.suggestedDegPerCount
                      << " (ratio=" << last.sensRatio << ", relErr=" << (relErr * 100.0)
                      << "%, conf=" << last.confidence << ")\n";
            check(last.locked && last.sensValid, "auto-sens locks & validates on synthetic shifted frames");
            check(relErr <= 0.15, "auto-sens estimate within 15% of ground truth");
        }

        // Flat frames must never trigger sensValid.
        auto flatEstPtr = std::make_unique<DelayEstimator>();
        auto flatMousePtr = std::make_unique<MouseTracker>();
        auto flatPtr = std::make_unique<std::array<float, DelayEstimator::kGridPixels>>();
        auto& flatEst = *flatEstPtr;
        auto& flatMouse = *flatMousePtr;
        auto& flat = *flatPtr;
        flat.fill(0.5f);
        DelayEstimate flatOut{};
        for (int i = 0; i < 20; ++i) {
            flatOut = flatEst.update(i * 0.033, flat.data(), fovYDeg, aspect, flatMouse);
        }
        check(!flatOut.locked && !flatOut.sensValid, "flat/menu frames never produce delay lock or auto-sens");
    }

    // 8. Menu-pause estimator isolation (Test 10).
    {
        std::cout << "\n[Test 10] Menu-pause estimator isolation:\n";
        const double trueDelayMs = 67.0;
        auto mtPtr = std::make_unique<MouseTracker>();
        auto& mt = *mtPtr;
        mt.setDegPerCount(0.05);
        for (int ms = 0; ms <= 3000; ++ms) {
            const double t = ms * 0.001;
            if (ms >= 800 && ms < 1300) {
                // Simulated menu pause: wild unrelated cursor movement.
                mt.injectSample(t, (ms % 4 == 0) ? 15 : -10, 8);
                continue;
            }
            const double vx = std::sin(t * 11.3) * 1.6 + std::cos(t * 23.7) * 0.9;
            const double vy = std::cos(t * 9.1) * 1.2 + std::sin(t * 19.4) * 0.7;
            const int mdx = static_cast<int>(std::lround(vx * 3.0));
            const int mdy = static_cast<int>(std::lround(vy * 3.0));
            if (mdx != 0 || mdy != 0) mt.injectSample(t, mdx, mdy);
        }
        auto estPtr = std::make_unique<DelayEstimator>();
        auto& est = *estPtr;
        auto gridPtr = std::make_unique<std::array<float, DelayEstimator::kGridPixels>>();
        auto& grid = *gridPtr;
        DelayEstimate last{};
        for (int ms = 200; ms < 800; ms += 33) {
            const double tCap = ms * 0.001;
            const AngleDelta pose = mt.queryDeltaBetween(0.0, tCap - trueDelayMs * 0.001);
            renderSyntheticGrid(pose.yawRad, pose.pitchRad, fovYDeg, aspect, grid);
            last = est.update(tCap, grid.data(), fovYDeg, aspect, mt);
        }
        // Enter pause menu: reset estimator so no pre-menu/menu frames survive.
        est.reset();
        const auto afterReset = est.current();
        check(!afterReset.locked && !afterReset.sensValid && afterReset.motionEvents == 0,
              "menu pause resets DelayEstimator completely");
        // Resume after menu closes.
        for (int ms = 1500; ms <= 2950; ms += 33) {
            const double tCap = ms * 0.001;
            const AngleDelta pose = mt.queryDeltaBetween(0.0, tCap - trueDelayMs * 0.001);
            renderSyntheticGrid(pose.yawRad, pose.pitchRad, fovYDeg, aspect, grid);
            last = est.update(tCap, grid.data(), fovYDeg, aspect, mt);
        }
        const double errMs = std::fabs(last.delayMs - trueDelayMs);
        std::cout << "  post-menu resume: true=" << trueDelayMs << " ms -> est=" << last.delayMs
                  << " ms (err=" << errMs << " ms, conf=" << last.confidence << ")\n";
        check(last.locked && errMs <= 8.0, "post-menu resume cleanly re-locks without poisoning");
    }

    // Exercise the actual sampling gate, including a latency step while asleep.
    {
        auto tracker = std::make_unique<MouseTracker>();
        tracker->setDegPerCount(0.05);
        DelayEstimator est;
        std::array<float,DelayEstimator::kGridPixels> grid{};
        unsigned skipped = 0;
        bool woke = false;
        for (int ms=1; ms<=5200; ++ms) {
            const double t = ms*0.001;
            tracker->injectSample(t,int(std::lround(4*std::sin(t*13)+3*std::cos(t*21))),
                                    int(std::lround(3*std::cos(t*9)+2*std::sin(t*18))));
            if (ms<250 || ms%33) continue;
            if (!est.wantsProbe(t)) { ++skipped; continue; }
            if (skipped) woke = true;
            const auto pose = tracker->queryDeltaBetween(0,t-(ms<1100 ? 0.067 : 0.112));
            renderSyntheticGrid(pose.yawRad,pose.pitchRad,fovYDeg,aspect,grid);
            est.update(t,grid.data(),fovYDeg,aspect,*tracker);
        }
        const auto result = est.current();
        std::cout << "  monitor skipped=" << skipped << " delay after step=" << result.delayMs << " ms\n";
        check(skipped>=25 && woke,"calibration sleeps and wakes for adjacent captures");
        check(result.locked && std::abs(result.delayMs-112)<9,"monitor tracks delay step after waking");
        for (int i=1;i<=5;++i) est.wantsProbe(5.181+i*0.012);
        check(!est.current().locked,"sustained cadence change forces reacquisition");
    }

    // 9. Monitor Hz VRR cap sanity checks (Test 11).
    {
        const double c60 = open_reflex::LatencyPacer::vrrCap(60.0);
        const double c144 = open_reflex::LatencyPacer::vrrCap(144.0);
        const double c240 = open_reflex::LatencyPacer::vrrCap(240.0);
        check(c60 > 55.0 && c60 < 60.0, "vrrCap(60) gives sane headroom");
        check(c144 > 135.0 && c144 < 144.0, "vrrCap(144) gives sane headroom");
        check(c240 > 220.0 && c240 < 240.0, "vrrCap(240) gives sane headroom");
        check(open_reflex::LatencyPacer::vrrCap(0.0) == 0.0 &&
              open_reflex::LatencyPacer::vrrCap(-60.0) == 0.0 &&
              open_reflex::LatencyPacer::vrrCap(std::numeric_limits<double>::quiet_NaN()) == 0.0,
              "vrrCap rejects invalid rates");
    }

    // 10. Scored window matching (Test 12): never let Explorer/browsers beat the real game exe.
    {
        const std::vector<WindowMatchCandidate> list = {
            {L"ULTRAKILL - File Explorer", L"explorer.exe", L"CabinetWClass", 1920, 1080, false},
            {L"ULTRAKILL", L"ULTRAKILL.exe", L"UnityWndClass", 1920, 1080, false},
        };
        check(selectBestWindowIndex(list, L"ULTRAKILL") == 1,
              "window matcher prefers ULTRAKILL.exe over ULTRAKILL - File Explorer");

        const std::vector<WindowMatchCandidate> substrList = {
            {L"ULTRAKILL - File Explorer", L"explorer.exe", L"CabinetWClass", 2560, 1440, false},
            {L"ULTRAKILL: Prelude", L"mygame.exe", L"UnityWndClass", 1280, 720, false},
        };
        check(selectBestWindowIndex(substrList, L"ULTRAKILL") == 1,
              "window matcher deprioritizes explorer.exe even when larger");

        const std::vector<WindowMatchCandidate> minList = {
            {L"ULTRAKILL: Splash", L"launcher.exe", L"Splash", 1920, 1080, true},
            {L"ULTRAKILL: Game", L"launcher.exe", L"Game", 1280, 720, false},
        };
        check(selectBestWindowIndex(minList, L"ULTRAKILL") == 1,
              "window matcher prefers non-minimized window over minimized match");

        const std::vector<WindowMatchCandidate> areaList = {
            {L"MyGame Helper", L"mygame_helper.exe", L"Helper", 400, 300, false},
            {L"MyGame", L"mygame_bin.exe", L"Main", 1920, 1080, false},
        };
        check(selectBestWindowIndex(areaList, L"MyGame") == 1,
              "window matcher prefers exact title + larger window over helper");

        check(selectBestWindowIndex(list, L"NonExistentGame") == -1,
              "window matcher returns -1 when no window matches");
    }

    // Exercise the live swapchain command path without capturing the desktop.
    for (bool graphics : {false,true}) {
        constexpr unsigned w = 320, h = 180;
        HWND window = CreateWindowExW(WS_EX_NOACTIVATE,L"STATIC",L"Overlay fixture",
            WS_POPUP,0,0,w,h,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
        RotOverlayDx12 live;
        bool ok = window && live.init(window,w,h,lowPower,graphics) && live.directRtv()==graphics;
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = w; desc.Height = h; desc.MipLevels = desc.DepthOrArraySize = 1;
        desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        Microsoft::WRL::ComPtr<ID3D12Resource> frame;
        ok = ok && SUCCEEDED(live.device()->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,
                         D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&frame)));
        OverlaySettings quality;
        quality.preset = OverlayPreset::Quality;
        quality.profileGpu = quality.cubic = true;
        std::array<float,DelayEstimator::kGridPixels> luma{};
        double stamp = 0;
        for (int i=0; ok && i<4; ++i) {
            const double t = 1+i*0.02;
            ok = live.waitForFrame() && live.renderAndPresent(frame.Get(),D3D12_RESOURCE_STATE_COMMON,
                 w,h,dBig,quality,false,true,t) && !live.submissionFailed() && live.waitGpu(2000);
            RotOverlayDx12::GpuTimes gpu{};
            ok = ok && live.pollGpuTimes(gpu) && gpu.warp>0 && gpu.fill>0 && gpu.mask>0 && gpu.probe>0;
            // Leave slots 1 and 0 pending together, then drain by fence.
            if (ok && i!=1) {
                if (i==2) ok = live.pollLumaProbe(luma.data(),stamp) && stamp==1.02;
                ok = ok && live.pollLumaProbe(luma.data(),stamp) && stamp==t;
            }
        }
        if (!ok) std::cerr << "swapchain fixture: " << live.lastError() << "\n";
        check(ok && !live.droppedProbes(),graphics ? "RTV GPU timestamps and wrapped probe readback" :
                                                   "compute GPU timestamps and wrapped probe readback");
        live.shutdown();
        if (window) DestroyWindow(window);
    }
    std::cout << "\nrot_overlay selftest: " << passed << " passed, " << failed << " failed.\n";
    return failed == 0 ? 0 : 1;
}

LRESULT CALLBACK overlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_NCHITTEST) {
        return HTTRANSPARENT;
    }
    if (msg == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void printHelp()
{
    std::cout << "open-framewarp-overlay — Zero-injection pure-rotation Frame Warp overlay\n\n"
              << "Usage:\n"
              << "  open-framewarp-overlay                       (interactive window picker)\n"
              << "  open-framewarp-overlay --pick                (explicit interactive picker)\n"
              << "  open-framewarp-overlay --list-windows\n"
              << "  open-framewarp-overlay --window <title-substr> [options]\n"
              << "  open-framewarp-overlay --selftest [--igpu]\n"
              << "  open-framewarp-overlay --smoke [seconds] [--window <title-substr>]\n\n"
              << "Options:\n"
              << "  --fov <deg>          Vertical FOV (default 70)\n"
              << "  --sens <deg/count>   Degrees per raw mouse count (default 0.022)\n"
              << "  --auto-sens          Auto-apply yaw sensitivity estimate when auto-delay is locked\n"
              << "  --max-warp-deg <deg> Maximum rotation warp angle clamp (default 12)\n"
              << "  --overscan <factor>  Zoom overscan >= 1.0 to hide edges (default 1.02)\n"
              << "  --crosshair <px>     Center crosshair lock radius (default 12, 0=off)\n"
              << "  --hud-bottom <px>    Lock bottom N pixels (default 0)\n"
              << "  --delay-ms <ms>      Delay-locked ring window in ms (default 33)\n"
              << "  --decay-ms <ms>      Leaky high-pass decay tau in ms (default 45)\n"
              << "  --delay-locked       Start in delay-locked ring mode (default leaky)\n"
              << "  --auto-delay         Enable optical-flow auto delay estimation (implies delay-locked)\n"
              << "  --max-fps <N>        Overlay FPS cap (default: auto VRR cap from target monitor Hz; 0 = uncapped)\n"
              << "  --vrr-hz <Hz>        Override target VRR ceiling Hz\n"
              << "  --precise-pacing     Spin for the last 0.5 ms of each timer wait\n"
              << "  --config <path>      Override INI profile path (default: next to exe)\n"
              << "  --no-config          Disable loading and saving INI profiles\n"
              << "  --save               Save active settings to the game's INI profile on start\n"
              << "  --scrgb / --sdr      Override automatic HDR desktop detection\n"
              << "  --preset <name>      performance (default), balanced, quality\n"
              << "  --sampling <mode>    linear or cubic (5 taps)\n"
              << "  --edge-budget <pct>  Projected overhang 0-12% (default 6, 0 disables)\n"
              << "  --view <mode>        normal, split, hud, edges, fill (F7 cycles)\n"
              << "  --static-hud         Detect stable HUD pixels across three captures\n"
              << "  --compute-copy       Use compute + CopyResource instead of direct RTV shader\n"
              << "  --debug-probe        Print per-probe luma/events/frame-time diagnostics\n"
              << "  --black-borders      Leave exposed edges black instead of edge-clamp\n"
              << "  --invert-y           Invert vertical pitch\n"
              << "  --follow-lsfg        Capture Lossless Scaling output window (requires LSFG Capture API = WGC)\n"
              << "  --allow-capture      Allow external screen recorders / benchmarks to capture the overlay\n"
              << "  --igpu               Prefer low-power/integrated GPU\n\n"
              << "Hotkeys:\n"
              << "  F8 toggle warp | F9 toggle crosshair lock | F10 leaky <-> delay-locked | F11 auto-delay\n"
              << "  F12 start/finish 360-deg sensitivity calibration (Esc cancels)\n"
              << "  [ / ] FOV -/+ 5 deg | - / = decay or delay -/+ 5 ms | Ctrl+C or Ctrl+Shift+Q quit\n";
}

} // namespace

int main(int argc, char** argv)
{
    if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        SetProcessDPIAware();
    }
    SetConsoleCtrlHandler(consoleCtrlHandler, TRUE);
    winrt::init_apartment(winrt::apartment_type::multi_threaded);

    bool listWindows = false;
    bool selftest = false;
    bool smoke = false;
    bool forcePick = false;
    double smokeSec = 3.0;
    bool lowPower = false;
    std::wstring targetSubstr;

    bool cliSetFov = false, cliSetSens = false, cliSetOverscan = false;
    bool cliSetDelayMs = false, cliSetDelayLocked = false, cliSetVrrHz = false;
    bool cliSetMaxFps = false, cliSetStaticHud = false, cliSetInvertY = false;
    bool cliSetMaxWarpDeg = false;

    double cliFov = 70.0;
    double cliSens = 0.022;
    double cliOverscan = 1.02;
    double cliDelayMs = 33.0;
    double decayMs = 45.0;
    bool cliDelayLocked = false;
    bool autoDelay = false;
    bool autoSens = false;
    bool debugProbe = false;
    bool preferDirectRtv = true;
    double cliMaxFps = -1.0;
    double cliVrrHz = 0.0;
    bool precisePacing = false;
    bool followLsfg = false;
    bool allowCapture = false;
    int colorOverride = -1;
    bool cliInvertY = false;
    bool cliStaticHud = false;
    bool explicitSampling = false, explicitPreset = false, explicitBudget = false;
    double cliMaxWarpDeg = 12.0;
    bool noConfig = false;
    bool saveOnStart = false;
    std::wstring customConfigPath;

    OverlaySettings cfg{};
    cfg.edgeBudget = 0.06;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--help" || a == "-h") { printHelp(); return 0; }
        else if (a == "--list-windows") listWindows = true;
        else if (a == "--selftest") selftest = true;
        else if (a == "--pick") forcePick = true;
        else if (a == "--smoke") {
            smoke = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') smokeSec = std::max(0.5, std::atof(argv[++i]));
        }
        else if (a == "--window" && i + 1 < argc) targetSubstr = utf8ToWide(argv[++i]);
        else if (a == "--fov" && i + 1 < argc) { cliFov = std::clamp(std::atof(argv[++i]), 20.0, 140.0); cliSetFov = true; }
        else if (a == "--sens" && i + 1 < argc) { cliSens = std::clamp(std::atof(argv[++i]), 0.0001, 10.0); cliSetSens = true; }
        else if (a == "--auto-sens") autoSens = true;
        else if (a == "--max-warp-deg" && i + 1 < argc) { cliMaxWarpDeg = std::clamp(std::atof(argv[++i]), 0.5, 45.0); cliSetMaxWarpDeg = true; }
        else if (a == "--overscan" && i + 1 < argc) { cliOverscan = std::clamp(std::atof(argv[++i]), 1.0, 1.25); cliSetOverscan = true; }
        else if (a == "--crosshair" && i + 1 < argc) cfg.crosshairRadiusPx = std::max(0.0, std::atof(argv[++i]));
        else if (a == "--hud-bottom" && i + 1 < argc) cfg.hudBottomPx = static_cast<uint32_t>(std::max(0, std::atoi(argv[++i])));
        else if (a == "--delay-ms" && i + 1 < argc) { cliDelayMs = std::clamp(std::atof(argv[++i]), 0.0, 250.0); cliSetDelayMs = true; }
        else if (a == "--decay-ms" && i + 1 < argc) decayMs = std::clamp(std::atof(argv[++i]), 5.0, 500.0);
        else if (a == "--delay-locked") { cliDelayLocked = true; cliSetDelayLocked = true; }
        else if (a == "--auto-delay") { autoDelay = true; cliDelayLocked = true; cliSetDelayLocked = true; }
        else if (a == "--max-fps" && i + 1 < argc) {
            cliMaxFps = std::max(0.0, std::atof(argv[++i]));
            if (cliMaxFps > 0.0) cliMaxFps = std::clamp(cliMaxFps, 1.0, 10000.0);
            cliSetMaxFps = true;
        }
        else if (a == "--vrr-hz" && i + 1 < argc) {
            const double hz = std::atof(argv[++i]);
            if (hz < 1.0 || hz > 10000.0 || !std::isfinite(hz)) {
                std::cerr << "Invalid --vrr-hz value (expected 1..10000)\n";
                return 1;
            }
            cliVrrHz = hz;
            cliSetVrrHz = true;
        }
        else if (a == "--config" && i + 1 < argc) customConfigPath = utf8ToWide(argv[++i]);
        else if (a == "--no-config") noConfig = true;
        else if (a == "--save") saveOnStart = true;
        else if (a == "--precise-pacing") precisePacing = true;
        else if (a == "--follow-lsfg") followLsfg = true;
        else if (a == "--allow-capture") allowCapture = true;
        else if (a == "--scrgb") colorOverride = 1;
        else if (a == "--preset" && i+1 < argc) {
            const std::string name = argv[++i];
            explicitPreset = true;
            if (name == "performance") cfg.preset = OverlayPreset::Performance;
            else if (name == "balanced") cfg.preset = OverlayPreset::Balanced;
            else if (name == "quality") cfg.preset = OverlayPreset::Quality;
            else { std::cerr << "Invalid preset\n"; return 2; }
        }
        else if (a == "--view" && i+1 < argc) {
            const std::string name = argv[++i];
            if (name == "normal") cfg.view = DebugView::Normal;
            else if (name == "split") cfg.view = DebugView::Split;
            else if (name == "hud") cfg.view = DebugView::Hud;
            else if (name == "edges") cfg.view = DebugView::Edges;
            else if (name == "fill") cfg.view = DebugView::Fill;
            else { std::cerr << "Invalid debug view\n"; return 2; }
        }
        else if (a == "--sampling" && i+1 < argc) {
            const std::string name = argv[++i];
            if (name != "linear" && name != "cubic") { std::cerr << "Invalid sampling mode\n"; return 2; }
            explicitSampling = true;
            cfg.cubic = name == "cubic";
        }
        else if (a == "--edge-budget" && i+1 < argc) {
            char* end = nullptr;
            const double value = std::strtod(argv[++i], &end);
            if (end == argv[i] || *end || !std::isfinite(value) || value < 0 || value > 12) {
                std::cerr << "Edge budget must be 0 to 12 percent\n"; return 2;
            }
            explicitBudget = true;
            cfg.edgeBudget = value/100;
        }
        else if (a == "--static-hud") { cliStaticHud = true; cliSetStaticHud = true; }
        else if (a == "--sdr") colorOverride = 0;
        else if (a == "--compute-copy") preferDirectRtv = false;
        else if (a == "--debug-probe") debugProbe = true;
        else if (a == "--black-borders") cfg.clampBorder = false;
        else if (a == "--invert-y") { cliInvertY = true; cliSetInvertY = true; }
        else if (a == "--igpu") lowPower = true;
        else if (a == "--view" || a == "--preset" || a == "--edge-budget" || a == "--sampling") {
            std::cerr << "Missing value for " << a << "\n";
            return 2;
        }
    }


    cfg.profileGpu = debugProbe;
    if (selftest) {
        return runSelftest(lowPower);
    }

    const auto windows = listCapturableWindows();
    if (listWindows) {
        std::cout << "Capturable windows (" << windows.size() << "):\n";
        for (const auto& w : windows) {
            const std::wstring exe = resolveWindowExeBasename(w.hwnd);
            std::cout << "  [" << w.width << "x" << w.height << "] ";
            if (!exe.empty()) std::cout << wideToUtf8(exe) << " — ";
            std::cout << wideToUtf8(w.title) << "\n";
        }
        return 0;
    }

    HWND targetHwnd = nullptr;
    std::wstring targetTitle;
    if (!targetSubstr.empty() && !forcePick) {
        const DWORD selfPid = GetCurrentProcessId();
        std::vector<size_t> origIndices;
        std::vector<WindowMatchCandidate> candidates;
        origIndices.reserve(windows.size());
        candidates.reserve(windows.size());
        for (size_t i = 0; i < windows.size(); ++i) {
            const auto& w = windows[i];
            DWORD pid = 0;
            GetWindowThreadProcessId(w.hwnd, &pid);
            if (pid == selfPid) continue;
            origIndices.push_back(i);
            candidates.push_back(WindowMatchCandidate{
                w.title,
                resolveWindowExeBasename(w.hwnd),
                getWindowClassNameStr(w.hwnd),
                w.width,
                w.height,
                IsIconic(w.hwnd) != FALSE,
            });
        }
        const int picked = selectBestWindowIndex(candidates, targetSubstr);
        if (picked < 0) {
            std::cerr << "No capturable window matched '" << wideToUtf8(targetSubstr)
                      << "'. Ensure the game is running, not minimized, and use --list-windows to inspect titles.\n";
            return 1;
        }
        const auto& chosen = windows[origIndices[static_cast<size_t>(picked)]];
        targetHwnd = chosen.hwnd;
        targetTitle = chosen.title;
    } else if (smoke && !forcePick && !windows.empty()) {
        targetHwnd = windows.front().hwnd;
        targetTitle = windows.front().title;
    } else if (isInteractiveStdin()) {
        std::vector<WindowEntry> filtered;
        const int idx = pickWindowInteractive(windows, filtered);
        if (idx < 0) return 0;
        targetHwnd = filtered[static_cast<size_t>(idx)].hwnd;
        targetTitle = filtered[static_cast<size_t>(idx)].title;
    } else {
        printHelp();
        return 1;
    }

    // Load per-game INI profile and merge with precedence: CLI > INI > built-in defaults.
    const std::wstring configPath = customConfigPath.empty() ? defaultConfigPath() : customConfigPath;
    const std::string profileSection = resolveProfileSection(targetHwnd, targetTitle);
    GameProfile iniProfile{};
    bool iniFound = false;
    if (!noConfig) {
        loadGameProfile(configPath, profileSection, iniProfile, &iniFound);
        if (iniFound) {
            std::cout << "[profile] Loaded [" << profileSection << "] from "
                      << wideToUtf8(configPath) << "\n";
        }
    }

    cfg.fovYDeg   = resolveSetting(cliSetFov, cliFov, iniProfile.fov, 70.0);
    double sensDeg = resolveSetting(cliSetSens, cliSens, iniProfile.sens, 0.022);
    double delayMs = resolveSetting(cliSetDelayMs, cliDelayMs, iniProfile.delayMs, 33.0);
    bool delayLocked = resolveSetting(cliSetDelayLocked, cliDelayLocked, iniProfile.delayLocked, false);
    if (autoDelay) delayLocked = true;
    cfg.overscan  = resolveSetting(cliSetOverscan, cliOverscan, iniProfile.overscan, 1.02);
    if (!explicitPreset && iniProfile.preset) {
        if (*iniProfile.preset == "balanced") cfg.preset = OverlayPreset::Balanced;
        if (*iniProfile.preset == "quality") cfg.preset = OverlayPreset::Quality;
    }
    if (!explicitSampling)
        cfg.cubic = !explicitPreset && iniProfile.cubic ? *iniProfile.cubic : cfg.preset != OverlayPreset::Performance;
    if (!explicitBudget && iniProfile.edgeBudget) cfg.edgeBudget = *iniProfile.edgeBudget/100;
    const char* presetName = cfg.preset == OverlayPreset::Quality ? "quality" :
                             cfg.preset == OverlayPreset::Balanced ? "balanced" : "performance";
    cfg.staticHud = resolveSetting(cliSetStaticHud, cliStaticHud, iniProfile.staticHud, false);
    bool invertY  = resolveSetting(cliSetInvertY, cliInvertY, iniProfile.invertY, false);
    double maxWarpDeg = resolveSetting(cliSetMaxWarpDeg, cliMaxWarpDeg, iniProfile.maxWarpDeg, 12.0);

    const double detectedMonitorHz = detectMonitorRefreshHz(targetHwnd);
    double vrrHz = 0.0;
    double maxFps = 0.0;
    if (cliSetMaxFps) {
        maxFps = cliMaxFps;
        if (cliSetVrrHz || iniProfile.vrrHz.has_value()) {
            vrrHz = cliSetVrrHz ? cliVrrHz : *iniProfile.vrrHz;
            const double cap = open_reflex::LatencyPacer::vrrCap(vrrHz);
            if (cap > 0.0 && maxFps > 0.0) maxFps = std::min(maxFps, cap);
        }
    } else if (cliSetVrrHz) {
        vrrHz = cliVrrHz;
        maxFps = open_reflex::LatencyPacer::vrrCap(vrrHz);
    } else if (iniProfile.vrrHz.has_value()) {
        vrrHz = *iniProfile.vrrHz;
        maxFps = open_reflex::LatencyPacer::vrrCap(vrrHz);
    } else {
        vrrHz = detectedMonitorHz;
        maxFps = open_reflex::LatencyPacer::vrrCap(detectedMonitorHz);
    }

    if (IsIconic(targetHwnd)) {
        std::cout << "[overlay] Target window is minimized — waiting for restore...\n";
    }

    RECT wr{};
    getVisibleWindowRect(targetHwnd, wr);
    const int initW = std::max<int>(64, wr.right - wr.left);
    const int initH = std::max<int>(64, wr.bottom - wr.top);

    WNDCLASSW wc{};
    wc.lpfnWndProc = overlayWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"OpenFramewarpOverlayWindow";
    RegisterClassW(&wc);

    const DWORD exStyle = WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    HWND overlayHwnd = CreateWindowExW(exStyle, wc.lpszClassName, L"Open Framewarp Overlay",
                                       WS_POPUP | WS_VISIBLE, wr.left, wr.top, initW, initH,
                                       nullptr, nullptr, wc.hInstance, nullptr);
    if (!overlayHwnd) {
        std::cerr << "CreateWindowExW failed (" << GetLastError() << ")\n";
        return 1;
    }
    SetLayeredWindowAttributes(overlayHwnd, 0, 255, LWA_ALPHA);
    if (!allowCapture && !SetWindowDisplayAffinity(overlayHwnd, WDA_EXCLUDEFROMCAPTURE)) {
        std::cerr << "Warning: SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE) failed (" << GetLastError() << ")\n";
    }

    RotOverlayDx12 dx;
    WgcCapture capture;
    HWND captureHwnd = targetHwnd;
    bool warnedLsfgExcluded = false;
    double lastLsfgCheck = -10.0;
    if (followLsfg) {
        bool lsfgExcluded = false;
        if (HWND lsfg = findLosslessScalingOutput(targetHwnd, overlayHwnd, lsfgExcluded)) {
            captureHwnd = lsfg;
            std::cout << "[lsfg] Attached to Lossless Scaling output window (aff=0)\n";
        } else if (lsfgExcluded) {
            std::cout << "[hint] Lossless Scaling output has WDA_EXCLUDEFROMCAPTURE (Capture API = DXGI). "
                         "Switch LSFG Capture API to WGC to warp on top of LSFG.\n";
            warnedLsfgExcluded = true;
        }
    }
    bool desktopHdr = colorOverride < 0 ? hdrDesktop(targetHwnd, false) : colorOverride == 1;
    bool scRgb = false;
    auto startPipeline = [&](uint32_t width, uint32_t height) {
        auto start = [&](bool hdr) {
            scRgb = hdr;
            if (!dx.init(overlayHwnd, width, height, lowPower, preferDirectRtv, hdr)) {
                std::cerr << "DX12 init failed: " << dx.lastError() << "\n";
                return false;
            }
            if (capture.start(captureHwnd, dx.device(), dx.adapterLuid(), hdr)) return true;
            std::cerr << "WGC capture failed: " << capture.lastError()
                      << " (check that the window is not minimized or protected by DRM)\n";
            return false;
        };
        if (start(desktopHdr)) return true;
        if (!desktopHdr || colorOverride >= 0) return false;
        std::cerr << "Retrying with SDR capture and output\n";
        return start(false);
    };
    if (!startPipeline(static_cast<uint32_t>(initW), static_cast<uint32_t>(initH))) {
        DestroyWindow(overlayHwnd);
        return 1;
    }

    auto mousePtr = std::make_unique<MouseTracker>();
    auto& mouse = *mousePtr;
    mouse.setDegPerCount(sensDeg);
    mouse.setDelayMs(delayMs);
    mouse.setDecayMs(decayMs);
    mouse.setDelayLocked(delayLocked);
    mouse.setMaxWarpDeg(maxWarpDeg);
    mouse.setInvertY(invertY);
    if (!mouse.start()) {
        std::cerr << "Failed to register raw mouse input\n";
        capture.stop();
        dx.shutdown();
        DestroyWindow(overlayHwnd);
        return 1;
    }

    auto buildCurrentProfile = [&]() -> GameProfile {
        GameProfile p{};
        p.fov = cfg.fovYDeg;
        p.sens = mouse.degPerCount();
        p.delayMs = mouse.delayMs();
        p.delayLocked = mouse.delayLocked();
        if (vrrHz >= 1.0) p.vrrHz = vrrHz;
        p.overscan = cfg.overscan;
        p.staticHud = cfg.staticHud;
        p.preset = presetName;
        p.cubic = cfg.cubic;
        p.edgeBudget = cfg.edgeBudget*100;
        p.invertY = mouse.invertY();
        p.maxWarpDeg = mouse.maxWarpDeg();
        return p;
    };

    auto persistProfile = [&](const char* reason) {
        if (noConfig) return;
        if (saveGameProfile(configPath, profileSection, buildCurrentProfile())) {
            std::cout << "[profile] Saved [" << profileSection << "] (" << reason << ") -> "
                      << wideToUtf8(configPath) << "\n";
        } else {
            std::cerr << "[profile] Warning: failed to save " << wideToUtf8(configPath) << "\n";
        }
    };

    if (saveOnStart && !noConfig) {
        persistProfile("--save");
    }

    // Warm up DX12 PSOs, descriptor heap, work/history textures, and luma probe before paced loop
    // to eliminate cold trial-0 latency spikes.
    dx.warmup(cfg.staticHud || cfg.temporal(), static_cast<uint32_t>(initW), static_cast<uint32_t>(initH));

    uint64_t presented = 0;
    uint64_t lastPresentedCap = UINT64_MAX;
    uint32_t lastCapW = 0, lastCapH = 0;
    if (!IsIconic(targetHwnd)) {
        const double warmDeadline = MouseTracker::nowSeconds() + 1.5;
        while (!g_stopRequested.load(std::memory_order_relaxed) && IsWindow(targetHwnd) &&
               MouseTracker::nowSeconds() < warmDeadline) {
            ID3D12Resource* wsrc = nullptr;
            uint32_t wsw = 0, wsh = 0;
            uint64_t wcap = 0;
            double wts = 0.0;
            if (dx.waitForFrame() && capture.acquireLatestFrame(dx.queue(), &wsrc, &wsw, &wsh, &wcap, &wts)) {
                const bool wsub = dx.renderAndPresent(wsrc, D3D12_RESOURCE_STATE_COMMON, wsw, wsh,
                                                      AngleDelta{}, cfg, true, false, wts);
                capture.releaseFrame(dx.queue(), wsub);
                if (wsub) {
                    dx.waitGpu(1000);
                    lastPresentedCap = wcap;
                    lastCapW = wsw;
                    lastCapH = wsh;
                    ++presented;
                }
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    open_reflex::LatencyPacer pacer;
    pacer.configure({maxFps, 4});
    open_reflex::WindowsDeadline timer;
    // Wait on the auto-reset WM_INPUT event with coarse millisecond timeout.
    // On composited DWM desktops, a high-res waitable timer saturates the flip queue (~100-112 fps)
    // and regressed live p50 latency from 12.96 ms -> 21.88 ms on 144 Hz ULTRAKILL; coarse idle waits
    // keep DWM's queue empty while WM_INPUT still wakes immediately (<50 us) to re-warp.
    const auto nowNs = [] { return static_cast<uint64_t>(MouseTracker::nowSeconds() * 1e9); };

    std::cout << "Overlay active on: " << wideToUtf8(targetTitle)
              << " [" << profileSection << "] (" << initW << "x" << initH << ")\n";
    std::cout << "GPU: " << wideToUtf8(dx.adapterName())
              << " | preset=" << presetName << " sampling=" << (cfg.cubic ? "cubic" : "linear")
              << " edge=" << cfg.edgeBudget*100 << "%"
              << " | directRTV=" << (dx.directRtv() ? "Y" : "N")
              << " | zeroInterval=" << (capture.zeroInterval() ? "Y" : "N")
              << " | color=" << (scRgb ? "scRGB" : "SDR")
              << " | monitorHz=" << profile_detail::formatDouble(detectedMonitorHz, 1)
              << " | maxFps=" << formatFpsNumber(maxFps)
              << " | Mode: " << (delayLocked ? "delay-locked" : "leaky")
              << " | FOV: " << cfg.fovYDeg
              << " | sens: " << profile_detail::formatDouble(sensDeg, 5)
              << " | Ctrl+C or Ctrl+Shift+Q to quit\n";

    bool pF7 = false, pF8 = false, pF9 = false, pF10 = false, pF11 = false, pF12 = false, pEsc = false;
    bool pLb = false, pRb = false, pMinus = false, pPlus = false;
    const double tStart = MouseTracker::nowSeconds();
    double lastStatus = tStart;
    double lastZCheck = tStart;
    double lastColorCheck = tStart;
    double lastAutoSensApply = tStart;
    bool warnedFullscreen = false;
    bool warnedNoFrames = false;
    RECT lastWinRect = wr;
    uint64_t skipped = 0;
    uint64_t lastProbedCap = 0;
    uint64_t probeDispatched = 0;
    uint64_t probePolled = 0;
    uint64_t menuOpenFrames = 0;
    AngleDelta lastDelta{};
    bool lastPassthrough = false;
    bool wasPaused = false;
    bool cfgDirty = true;
    double sumRenderUs = 0.0;
    uint64_t renderSamples = 0;
    MouseTracker::History motionHistory;
    std::vector<double> gpuMask, gpuFill, gpuWarp, gpuProbe;
    std::vector<double> captureAgeMs;
    std::vector<double> inputAgeMs;
    struct PresentTimes {
        uint32_t id = 0;
        bool valid = false;
        double captureSec = 0.0;
        double reportSec = 0.0;
    };
    std::array<PresentTimes, 256> displayPending{};
    std::vector<double> captureDisplayAgeMs;
    std::vector<double> inputDisplayAgeMs;
    auto delayEstPtr = std::make_unique<DelayEstimator>();
    auto& delayEst = *delayEstPtr;
    Turn360Calibrator calib;
    auto probeLumaPtr = std::make_unique<float[]>(DelayEstimator::kGridPixels);
    float* probeLuma = probeLumaPtr.get();
    const double savedCross = (cfg.crosshairRadiusPx > 0.0) ? cfg.crosshairRadiusPx : 12.0;

    bool overlayShown = true;
    const auto setOverlayVisible = [&](bool visible) {
        if (visible == overlayShown) return;
        ShowWindow(overlayHwnd, visible ? SW_SHOWNA : SW_HIDE);
        if (visible) {
            SetWindowPos(overlayHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        overlayShown = visible;
    };
    if (IsIconic(targetHwnd)) {
        setOverlayVisible(false);
    }

    uint64_t lastStatusPresented = presented;
    mouse.resetWarpDelta();
    pacer.reset();

    MSG msg{};
    bool running = true;
    int exitCode = 0;
    while (running && !g_stopRequested.load(std::memory_order_relaxed)) {
        pacer.recordFrame(nowNs());
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) running = false;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!IsWindow(targetHwnd)) {
            std::cout << "[overlay] Target window closed — exiting cleanly.\n";
            break;
        }

        if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000) &&
            (GetAsyncKeyState('Q') & 0x8000)) {
            break;
        }
        if (keyJustPressed(VK_F8, pF8)) {
            cfg.enabled = !cfg.enabled;
            cfgDirty = true;
            std::cout << "[overlay] warp " << (cfg.enabled ? "ON" : "OFF") << "\n";
        }
        if (keyJustPressed(VK_F7, pF7)) {
            cfg.view = static_cast<DebugView>((static_cast<int>(cfg.view)+1)%5);
            dx.invalidateHistory();
            cfgDirty = true;
            constexpr const char* names[]{"normal","split","hud","edges","fill"};
            std::cout << "[overlay] view " << names[static_cast<unsigned>(cfg.view)] << "\n";
        }
        if (keyJustPressed(VK_F9, pF9)) {
            cfg.crosshairRadiusPx = (cfg.crosshairRadiusPx > 0.0) ? 0.0 : savedCross;
            cfgDirty = true;
            std::cout << "[overlay] crosshair lock " << cfg.crosshairRadiusPx << " px\n";
        }
        if (keyJustPressed(VK_F10, pF10)) {
            const bool next = !mouse.delayLocked();
            mouse.setDelayLocked(next);
            mouse.resetWarpDelta();
            cfgDirty = true;
            std::cout << "[overlay] mode -> " << (next ? "delay-locked" : "leaky") << "\n";
        }
        if (keyJustPressed(VK_F11, pF11)) {
            autoDelay = !autoDelay;
            if (autoDelay) {
                delayEst.reset();
                dx.discardPendingProbes();
                mouse.setDelayLocked(true);
            }
            cfgDirty = true;
            std::cout << "[overlay] auto-delay " << (autoDelay ? "ON (delay-locked)" : "OFF") << "\n";
        }
        if (keyJustPressed(VK_F12, pF12)) {
            if (!calib.active()) {
                calib.start(mouse.rawTotalDx());
                std::cout << "[calib] Started 360-deg calibration: turn EXACTLY 360 deg in-game, then press F12 (Esc cancels).\n";
            } else {
                const auto res = calib.finish(mouse.rawTotalDx());
                if (res.ok) {
                    sensDeg = res.degPerCount;
                    mouse.setDegPerCount(sensDeg);
                    mouse.resetWarpDelta();
                    delayEst.reset();
                    dx.discardPendingProbes();
                    cfgDirty = true;
                    std::cout << "[calib] Done: " << res.counts << " counts/360 -> sens="
                              << profile_detail::formatDouble(sensDeg, 6) << " deg/count\n";
                    persistProfile("F12 calib");
                } else {
                    std::cout << "[calib] Invalid: " << (res.error ? res.error : "unknown error") << "\n";
                }
            }
        }
        if (keyJustPressed(VK_ESCAPE, pEsc) && calib.active()) {
            calib.cancel();
            std::cout << "[calib] Cancelled.\n";
        }
        const double oldFov = cfg.fovYDeg;
        if (keyJustPressed(VK_OEM_4, pLb)) { cfg.fovYDeg = std::max(20.0, cfg.fovYDeg - 5.0); cfgDirty = true; std::cout << "[overlay] FOV=" << cfg.fovYDeg << "\n"; }
        if (keyJustPressed(VK_OEM_6, pRb)) { cfg.fovYDeg = std::min(140.0, cfg.fovYDeg + 5.0); cfgDirty = true; std::cout << "[overlay] FOV=" << cfg.fovYDeg << "\n"; }
        if (cfg.fovYDeg != oldFov) {
            delayEst.reset();
            dx.discardPendingProbes();
            dx.invalidateHistory();
        }
        if (keyJustPressed(VK_OEM_MINUS, pMinus)) {
            if (mouse.delayLocked()) { mouse.setDelayMs(std::max(0.0, mouse.delayMs() - 5.0)); std::cout << "[overlay] delay=" << mouse.delayMs() << " ms\n"; }
            else { mouse.setDecayMs(std::max(5.0, mouse.decayMs() - 5.0)); std::cout << "[overlay] decay=" << mouse.decayMs() << " ms\n"; }
            cfgDirty = true;
        }
        if (keyJustPressed(VK_OEM_PLUS, pPlus)) {
            if (mouse.delayLocked()) { mouse.setDelayMs(std::min(250.0, mouse.delayMs() + 5.0)); std::cout << "[overlay] delay=" << mouse.delayMs() << " ms\n"; }
            else { mouse.setDecayMs(std::min(500.0, mouse.decayMs() + 5.0)); std::cout << "[overlay] decay=" << mouse.decayMs() << " ms\n"; }
            cfgDirty = true;
        }

        const double loopNow = MouseTracker::nowSeconds();
        const bool targetMinimized = (IsIconic(targetHwnd) != FALSE);
        const HWND fg = GetForegroundWindow();
        const bool targetFocused = (fg == targetHwnd) || (fg == overlayHwnd);

        if (followLsfg && loopNow - lastLsfgCheck >= 0.5) {
            lastLsfgCheck = loopNow;
            bool lsfgExcluded = false;
            HWND lsfg = findLosslessScalingOutput(targetHwnd, overlayHwnd, lsfgExcluded);
            if (lsfgExcluded && !warnedLsfgExcluded) {
                std::cout << "[hint] Lossless Scaling output has WDA_EXCLUDEFROMCAPTURE (Capture API = DXGI). "
                             "Switch LSFG Capture API to WGC to warp on top of LSFG.\n";
                warnedLsfgExcluded = true;
            }
            HWND desiredCapture = lsfg ? lsfg : targetHwnd;
            if (desiredCapture != captureHwnd) {
                dx.waitGpu(1000);
                capture.stop();
                if (capture.start(desiredCapture, dx.device(), dx.adapterLuid(), scRgb)) {
                    captureHwnd = desiredCapture;
                    std::cout << "[lsfg] Capture source -> "
                              << (lsfg ? "Lossless Scaling output (aff=0)" : "game window") << "\n";
                    if (lsfg) {
                        SetWindowPos(overlayHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                    }
                } else {
                    std::cerr << "[lsfg] Failed to switch capture source; reverting to game window.\n";
                    captureHwnd = targetHwnd;
                    capture.start(targetHwnd, dx.device(), dx.adapterLuid(), scRgb);
                }
                displayPending = {};
                lastPresentedCap = UINT64_MAX;
                lastProbedCap = 0;
                lastCapW = lastCapH = 0;
                dx.invalidateHistory();
                delayEst.reset();
                dx.discardPendingProbes();
                mouse.resetWarpDelta();
                pacer.reset();
                cfgDirty = true;
            }
        }

        // Track window geometry & HDR<->SDR transitions only while target is not minimized.
        RECT tr{};
        if (!targetMinimized && getVisibleWindowRect(targetHwnd, tr)) {
            const int tw = tr.right - tr.left;
            const int th = tr.bottom - tr.top;
            if (colorOverride < 0 && loopNow - lastColorCheck >= 1.0) {
                lastColorCheck = loopNow;
                const bool hdr = hdrDesktop(targetHwnd, desktopHdr);
                if (hdr != desktopHdr) {
                    desktopHdr = hdr;
                    std::cout << "[overlay] Display color transition detected -> reinitializing for "
                              << (hdr ? "scRGB" : "SDR") << "\n";
                    if (!dx.waitGpu(2000)) {
                        std::cerr << "[overlay] GPU drain timed out during HDR/SDR transition\n";
                        exitCode = 1;
                        break;
                    }
                    capture.stop();
                    const uint32_t rw = static_cast<uint32_t>(std::max<int>(64, tw));
                    const uint32_t rh = static_cast<uint32_t>(std::max<int>(64, th));
                    if (!startPipeline(rw, rh)) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(250));
                        if (!startPipeline(rw, rh)) {
                            exitCode = 1;
                            break;
                        }
                    }
                    dx.warmup(cfg.staticHud || cfg.temporal(), rw, rh);
                    std::cout << "[overlay] color=" << (scRgb ? "scRGB" : "SDR") << "\n";
                    displayPending = {};
                    lastPresentedCap = UINT64_MAX;
                    lastProbedCap = 0;
                    lastCapW = lastCapH = 0;
                    delayEst.reset();
                    dx.discardPendingProbes();
                    mouse.resetWarpDelta();
                    pacer.reset();
                    cfgDirty = true;
                }
            }
            if (tw >= 64 && th >= 64) {
                const bool rectChanged = (tr.left != lastWinRect.left || tr.top != lastWinRect.top ||
                                          tr.right != lastWinRect.right || tr.bottom != lastWinRect.bottom);
                if (rectChanged) {
                    SetWindowPos(overlayHwnd, HWND_TOPMOST, tr.left, tr.top, tw, th,
                                 SWP_NOACTIVATE | (overlayShown ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
                    if (dx.resizeSwapchain(static_cast<uint32_t>(tw), static_cast<uint32_t>(th))) {
                        lastWinRect = tr;
                        displayPending = {};
                        delayEst.reset();
                        dx.discardPendingProbes();
                        mouse.resetWarpDelta();
                    }
                    lastZCheck = loopNow;
                    cfgDirty = true;
                } else if (overlayShown && loopNow - lastZCheck >= 0.5) {
                    SetWindowPos(overlayHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                    lastZCheck = loopNow;
                }
            }
        }

        const bool menuOpen = isCursorVisible();
        const bool statePaused = targetMinimized || (!smoke && (!targetFocused || menuOpen));
        const bool passthrough = (!cfg.enabled || statePaused);

        // Keep menus 100% click-through & SW_HIDE whenever cursor is visible, unfocused, minimized, or warp is off.
        // Also cleanly reset DelayEstimator & discard stale in-flight probes so menu frames never poison the lock.
        if (passthrough && !smoke) {
            if (!wasPaused) {
                dx.invalidateHistory();
                delayEst.reset();
                dx.discardPendingProbes();
                mouse.resetWarpDelta();
                wasPaused = true;
            }
            if (calib.active() && (targetMinimized || menuOpen)) {
                calib.cancel();
                std::cout << "[calib] Cancelled (menu opened or window minimized).\n";
            }
            if (menuOpen) ++menuOpenFrames;
            setOverlayVisible(false);
            lastPassthrough = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(targetMinimized ? 50 : 8));
            continue;
        }
        if (wasPaused) {
            delayEst.reset();
            dx.discardPendingProbes();
            mouse.resetWarpDelta();
            pacer.reset();
            wasPaused = false;
            cfgDirty = true;
        }
        setOverlayVisible(true);

        if (!warnedFullscreen && !targetMinimized && isLikelyExclusiveFullscreen(targetHwnd)) {
            std::cout << "[hint] Game appears to be in exclusive fullscreen — switch to Borderless Windowed for best reliability.\n";
            warnedFullscreen = true;
        }
        if (!warnedNoFrames && !targetMinimized && capture.capturedFrames() == 0 && (loopNow - tStart >= 2.5)) {
            std::cout << "[hint] No frames captured yet — verify the game is not minimized or using exclusive fullscreen.\n";
            warnedNoFrames = true;
        }

        ID3D12Resource* src = nullptr;
        uint32_t sw = 0, sh = 0;
        uint64_t capNum = 0;
        double captureTimeSec = 0.0;
        bool waitedOnInput = false;
        if (dx.waitForFrame() && capture.acquireLatestFrame(dx.queue(), &src, &sw, &sh, &capNum, &captureTimeSec)) {
            if (debugProbe) {
                RotOverlayDx12::GpuTimes times{};
                while (dx.pollGpuTimes(times)) {
                    gpuMask.push_back(times.mask);
                    gpuFill.push_back(times.fill);
                    gpuWarp.push_back(times.warp);
                    gpuProbe.push_back(times.probe);
                }
            }
            if (lastCapW != 0 && (sw != lastCapW || sh != lastCapH)) {
                dx.invalidateHistory();
                delayEst.reset();
                dx.discardPendingProbes();
            }
            lastCapW = sw;
            lastCapH = sh;

            if (autoDelay && !statePaused) {
                double pTime = 0.0;
                while (dx.pollLumaProbe(probeLuma, pTime)) {
                    ++probePolled;
                    const double aspect = (sh > 0) ? (static_cast<double>(sw) / static_cast<double>(sh)) : (16.0 / 9.0);
                    const DelayEstimate est = delayEst.update(pTime, probeLuma, cfg.fovYDeg, aspect, mouse);
                    if (est.locked) {
                        mouse.setDelayMs(est.delayMs);
                    }
                    if (autoSens && est.lastReliableSec == pTime && est.sensValid && std::fabs(est.sensRatio - 1.0) >= 0.05 &&
                        (loopNow - lastAutoSensApply >= 2.0)) {
                        sensDeg = est.suggestedDegPerCount;
                        mouse.setDegPerCount(sensDeg);
                        mouse.resetWarpDelta();
                        delayEst.reset();
                        dx.discardPendingProbes();
                        lastAutoSensApply = loopNow;
                        cfgDirty = true;
                        std::cout << "[auto-sens] Applied sens=" << profile_detail::formatDouble(sensDeg, 6)
                                  << " deg/count (ratio=" << profile_detail::formatDouble(est.sensRatio, 3) << ")\n";
                        persistProfile("auto-sens");
                    }
                    if (debugProbe && (probePolled <= 10 || (probePolled % 20 == 0))) {
                        double lmin = probeLuma[0], lmax = probeLuma[0], lsum = 0.0;
                        for (uint32_t i = 0; i < DelayEstimator::kGridPixels; ++i) {
                            lmin = std::min(lmin, static_cast<double>(probeLuma[i]));
                            lmax = std::max(lmax, static_cast<double>(probeLuma[i]));
                            lsum += probeLuma[i];
                        }
                        std::cout << "[probe #" << probePolled << "] luma=[" << lmin << "," << lmax
                                  << ",avg=" << (lsum / DelayEstimator::kGridPixels)
                                  << "] ev=" << est.motionEvents
                                  << " delay=" << est.delayMs << "ms conf=" << est.confidence
                                  << " lock=" << (est.locked ? "Y" : "N");
                        if (est.sensValid) {
                            std::cout << " suggestSens=" << profile_detail::formatDouble(est.suggestedDegPerCount, 5);
                        }
                        std::cout << "\n";
                    }
                }
            }
            if (menuOpen) ++menuOpenFrames;
            double reportTimeSec = 0.0;
            const bool needProbe = autoDelay && !statePaused && capNum != lastProbedCap &&
                                   delayEst.wantsProbe(captureTimeSec);
            if (cfg.temporal() && captureTimeSec != dx.historyTime()) {
                const double dt = mouse.delayMs()*0.001;
                mouse.snapshotHistory(motionHistory);
                cfg.frameMotion = dx.historyTime() > 0 && motionHistory.coversStart(dx.historyTime()-dt) ?
                    motionHistory.queryDeltaBetween(dx.historyTime()-dt,captureTimeSec-dt) : AngleDelta{};
            }
            const double anchor = autoDelay && delayEst.current().locked ? captureTimeSec : 0.0;
            const AngleDelta delta = passthrough ? AngleDelta{} :
                mouse.sampleWarpDelta(-1.0, debugProbe ? &reportTimeSec : nullptr, anchor);
            const bool unchanged = !cfgDirty && !needProbe && (capNum == lastPresentedCap) &&
                                   (passthrough == lastPassthrough) &&
                                   (std::fabs(delta.yawRad - lastDelta.yawRad) < 1e-6) &&
                                   (std::fabs(delta.pitchRad - lastDelta.pitchRad) < 1e-6);
            if (unchanged) {
                capture.releaseFrame(dx.queue(), false);
                ++skipped;
                if (HANDLE ev = static_cast<HANDLE>(mouse.inputEvent())) {
                    waitedOnInput = (WaitForSingleObject(ev, 1) == WAIT_OBJECT_0);
                } else if (!pacer.periodNs()) {
                    std::this_thread::sleep_for(std::chrono::microseconds(250));
                }
            } else {
                const double t0 = debugProbe ? MouseTracker::nowSeconds() : 0.0;
                const bool submitted = dx.renderAndPresent(src, D3D12_RESOURCE_STATE_COMMON, sw, sh, delta, cfg,
                                                           passthrough, needProbe, captureTimeSec);
                const double presentReturnedSec = debugProbe ? MouseTracker::nowSeconds() : 0.0;
                if (!capture.releaseFrame(dx.queue(), submitted)) {
                    std::cerr << "[overlay] Failed to signal capture retirement fence\n";
                    exitCode = 1;
                    break;
                }
                if (submitted) {
                    if (debugProbe) {
                        uint32_t presentId = 0;
                        if (dx.latestPresentId(presentId)) {
                            displayPending[presentId % displayPending.size()] =
                                {presentId, true, captureTimeSec, reportTimeSec};
                        }
                        sumRenderUs += (presentReturnedSec - t0) * 1e6;
                        ++renderSamples;
                        if (captureTimeSec > 0.0 && presentReturnedSec >= captureTimeSec) {
                            captureAgeMs.push_back((presentReturnedSec - captureTimeSec) * 1000.0);
                        }
                        if (reportTimeSec > 0.0 && presentReturnedSec >= reportTimeSec) {
                            inputAgeMs.push_back((presentReturnedSec - reportTimeSec) * 1000.0);
                        }
                    }
                    ++presented;
                    lastPresentedCap = capNum;
                    lastDelta = delta;
                    lastPassthrough = passthrough;
                    cfgDirty = false;
                    if (needProbe) {
                        lastProbedCap = capNum;
                        ++probeDispatched;
                    }
                }
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (dx.submissionFailed()) {
            std::cerr << "[overlay] GPU submission error: " << dx.lastError() << "\n";
            exitCode = 1;
            break;
        }

        if (debugProbe) {
            uint32_t presentId = 0;
            double displayTimeSec = 0.0;
            if (dx.readDisplayTiming(presentId, displayTimeSec)) {
                auto& times = displayPending[presentId % displayPending.size()];
                if (times.valid && times.id == presentId) {
                    if (times.captureSec > 0.0 && displayTimeSec >= times.captureSec) {
                        captureDisplayAgeMs.push_back((displayTimeSec - times.captureSec) * 1000.0);
                    }
                    if (times.reportSec > 0.0 && displayTimeSec >= times.reportSec) {
                        inputDisplayAgeMs.push_back((displayTimeSec - times.reportSec) * 1000.0);
                    }
                    times.valid = false;
                }
            }
        }

        const double now = MouseTracker::nowSeconds();
        if (now - lastStatus >= 1.0) {
            const double elapsed = now - lastStatus;
            const double fps = (elapsed > 0.0) ? (static_cast<double>(presented - lastStatusPresented) / elapsed) : 0.0;
            lastStatusPresented = presented;
            std::cout << "[overlay] fps=" << profile_detail::formatDouble(fps, 1)
                      << " presented=" << presented
                      << " cap=" << capture.capturedFrames()
                      << " mode=" << (mouse.delayLocked() ? "lock" : "leaky")
                      << " delay=" << profile_detail::formatDouble(mouse.delayMs(), 1) << "ms"
                      << " sens=" << profile_detail::formatDouble(mouse.degPerCount(), 5)
                      << " warp=" << (cfg.enabled ? "ON" : "OFF");
            if (calib.active()) {
                std::cout << " CALIB=" << calib.absCounts(mouse.rawTotalDx()) << "cnt";
            }
            if (autoDelay) {
                const auto est = delayEst.current();
                std::cout << " auto=" << (est.sleeping ? "monitor" : est.locked ? "LOCK" : "search")
                          << "(" << profile_detail::formatDouble(est.confidence, 2) << ")";
                if (est.locked) std::cout << " ageMs=" << profile_detail::formatDouble((now-est.lastReliableSec)*1000,1);
                if (est.sensValid && std::fabs(est.sensRatio - 1.0) >= 0.08) {
                    std::cout << " suggestSens=" << profile_detail::formatDouble(est.suggestedDegPerCount, 5);
                }
            }
            if (debugProbe) {
                const double avgUs = (renderSamples > 0) ? (sumRenderUs / renderSamples) : 0.0;
                std::cout << " [dbg: static=" << capture.staticFrames()
                          << " superseded=" << capture.supersededFrames()
                          << " mouse=" << mouse.sampleCount()
                          << " skipped=" << skipped
                          << " menuFrames=" << menuOpenFrames
                          << " probeSent=" << probeDispatched
                          << " dropped=" << dx.droppedProbes()
                          << " probeGot=" << probePolled
                          << " ev=" << delayEst.current().motionEvents
                          << " avgFrameMs=" << (avgUs / 1000.0);
                printAgePercentiles("gpuMask",gpuMask);
                printAgePercentiles("gpuFill",gpuFill);
                printAgePercentiles("gpuWarp",gpuWarp);
                printAgePercentiles("gpuProbe",gpuProbe);
                printAgePercentiles("captureToPresentReturn", captureAgeMs);
                printAgePercentiles("latestInputToPresentReturn", inputAgeMs);
                printAgePercentiles("captureToDxgiDisplay", captureDisplayAgeMs);
                printAgePercentiles("latestInputToDxgiDisplay", inputDisplayAgeMs);
                std::cout << "]";
            }
            std::cout << "\n";
            lastStatus = now;
        }
        if (smoke && (now - tStart >= smokeSec)) {
            std::cout << "SMOKE RESULT: presented=" << presented
                      << " captured=" << capture.capturedFrames()
                      << " mouseSamples=" << mouse.sampleCount()
                      << " skipped=" << skipped
                      << " elapsed=" << (now - tStart) << "s\n";
            break;
        }

        // Phase-preserving high-res pacing with instant WM_INPUT auto-reset wakeup across all paced modes.
        if (pacer.periodNs() && !waitedOnInput) {
            const uint64_t nowTick = nowNs();
            const uint64_t deadline = pacer.nextDeadlineNs();
            if (deadline > nowTick) {
                const uint64_t waitNs = deadline - nowTick;
                HANDLE ev = (!passthrough) ? static_cast<HANDLE>(mouse.inputEvent()) : nullptr;
                // Coarse idle WaitForSingleObject keeps DWM's flip queue empty while WM_INPUT wakes in <50 us.
                if (ev) {
                    const DWORD waitMs = static_cast<DWORD>(std::min<uint64_t>(100ull, (waitNs + 999999ull) / 1000000ull));
                    if (waitMs > 0) WaitForSingleObject(ev, waitMs);
                } else {
                    timer.waitUntil(deadline, nowNs, precisePacing ? 500000 : 0);
                }
            }
        }
    }

    mouse.stop();
    dx.waitGpu(2000);
    capture.stop();
    dx.shutdown();
    DestroyWindow(overlayHwnd);
    if (exitCode == 0) std::cout << "clean exit\n";
    return exitCode;
}
