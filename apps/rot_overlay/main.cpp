#include "capture.hpp"
#include "delay_estimator.hpp"
#include "mouse_input.hpp"
#include "overlay_dx12.hpp"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dwmapi.h>
#include <winrt/base.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

using namespace rot_overlay;

namespace {

constexpr double kPi = 3.14159265358979323846;

bool containsCaseInsensitive(const std::wstring& hay, const std::wstring& needle)
{
    if (needle.empty()) return false;
    auto lower = [](wchar_t c) { return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + 32) : c; };
    std::wstring h = hay, n = needle;
    std::transform(h.begin(), h.end(), h.begin(), lower);
    std::transform(n.begin(), n.end(), n.begin(), lower);
    return h.find(n) != std::wstring::npos;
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

bool keyJustPressed(int vk, bool& prev)
{
    const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    const bool edge = down && !prev;
    prev = down;
    return edge;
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
        MouseTracker mt;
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
    }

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
    // Paint dark background + sharp white vertical bar at exact +3 deg yaw + red horizontal bar at -2 deg pitch
    // + green center crosshair + blue bottom HUD strip.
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
                src[i + 0] = 255; src[i + 1] = 255; src[i + 2] = 255; // white vertical bar
            }
            if (std::abs(static_cast<int>(y) - barY) <= 2) {
                src[i + 0] = 0; src[i + 1] = 0; src[i + 2] = 255; // red horizontal bar (BGRA)
            }
            if (std::abs(static_cast<int>(x) - static_cast<int>(W / 2)) <= 4 &&
                std::abs(static_cast<int>(y) - static_cast<int>(H / 2)) <= 4) {
                src[i + 0] = 0; src[i + 1] = 255; src[i + 2] = 0; // green crosshair
            }
            if (y >= H - 32) {
                src[i + 0] = 255; src[i + 1] = 80; src[i + 2] = 0; // blue bottom HUD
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

    // 2.2 Pure yaw (+3 deg) must pull the white bar straight to center (x = W/2 - 0.5 pixel center).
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

    // 2.3 Pure pitch (-2 deg) must pull the red bar straight to center (y = H/2).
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

    // 2.5 Border fill check: clampBorder=false must produce black on exposed left/right edge under +5 deg yaw.
    const size_t ei = (static_cast<size_t>(200) * W + (W - 2)) * 4;
    check(out[ei + 0] == 0 && out[ei + 1] == 0 && out[ei + 2] == 0, "exposed border is black when clampBorder=false");

    // 3. Quantitative 20 FPS / 30 FPS / 2x-4x MFG tracking-error simulation (step flick + continuous pan).
    // Measures mean residual angle error (deg) between true mouse angle and displayed frame angle.
    {
        auto simMode = [&](double baseFps, int mfgMult, double renderPipeMs, bool useDelayLock, double paramMs) {
            MouseTracker sim;
            sim.setDegPerCount(0.05);
            sim.setDelayLocked(useDelayLock);
            if (useDelayLock) sim.setDelayMs(paramMs);
            else sim.setDecayMs(paramMs);

            const double dt = 0.001; // 1 kHz mouse + 240 Hz present sampling
            const double framePeriod = 1.0 / baseFps;
            // Effective delay = base render pipeline + (mfgMult - 1) interpolation frames.
            const double totalDelay = (renderPipeMs * 0.001) + static_cast<double>(mfgMult - 1) * framePeriod;
            std::vector<double> trueAngle(2001, 0.0);
            double cumDeg = 0.0;
            double absErrSum = 0.0;
            double maxOvershoot = 0.0;
            int nEval = 0;

            for (int ms = 0; ms <= 2000; ++ms) {
                const double t = ms * dt;
                // Realistic sharp flick at t=0.5s (100 counts = 5 deg over 50 ms) then hold + steady pan 1.0..1.5s.
                int dx = 0;
                if (ms >= 500 && ms < 550) dx = 2;       // 100 counts/s * 0.05 = 5 deg flick
                else if (ms >= 1000 && ms < 1500) dx = 1; // smooth pan
                cumDeg += dx * 0.05;
                trueAngle[static_cast<size_t>(ms)] = cumDeg;
                if (dx != 0) sim.injectSample(t, dx, 0);

                if (ms >= 400 && (ms % 4 == 0)) { // ~250 Hz overlay present
                    const double gameSampleT = t - totalDelay;
                    const int gIdx = std::clamp(static_cast<int>(std::lround(gameSampleT * 1000.0)), 0, ms);
                    const double displayedGameDeg = trueAngle[static_cast<size_t>(gIdx)];
                    double warpDeg = 0.0;
                    if (paramMs >= 0.0) {
                        warpDeg = sim.sampleWarpDelta(t).yawRad * (180.0 / kPi);
                    }
                    const double shownDeg = displayedGameDeg + warpDeg;
                    const double err = shownDeg - cumDeg; // >0 = overshoot/rubber-band, <0 = lag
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

    // 4. Optical-flow auto-delay estimator proof (Test 6): recover 33 ms, 67 ms, and 133 ms (4x MFG).
    {
        std::cout << "\n[Test 6] Auto optical-flow delay estimator (64x36 luma cross-correlation):\n";
        const double aspect = static_cast<double>(W) / static_cast<double>(H);
        const double pvfovRad = fovYDeg * kPi / 180.0;
        const double pTanY = std::tan(pvfovRad * 0.5);
        const double pTanX = pTanY * aspect;

        auto renderGrid = [&](double yawRad, double pitchRad, std::array<float, DelayEstimator::kGridPixels>& outGrid) {
            // Smooth multi-frequency texture so block matching is well-conditioned.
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
        };

        for (double trueDelayMs : {33.0, 67.0, 133.0}) {
            MouseTracker mt;
            mt.setDegPerCount(0.05);
            // Generate rich non-periodic yaw+pitch motion profile at 1 kHz over 1.6 seconds.
            for (int ms = 0; ms <= 1600; ++ms) {
                const double t = ms * 0.001;
                const double vx = std::sin(t * 11.3) * 1.6 + std::cos(t * 23.7) * 0.9;
                const double vy = std::cos(t * 9.1) * 1.2 + std::sin(t * 19.4) * 0.7;
                const int mdx = static_cast<int>(std::lround(vx * 3.0));
                const int mdy = static_cast<int>(std::lround(vy * 3.0));
                if (mdx != 0 || mdy != 0) mt.injectSample(t, mdx, mdy);
            }

            DelayEstimator est;
            std::array<float, DelayEstimator::kGridPixels> grid{};
            DelayEstimate last{};
            // Simulate 30 FPS captured frames arriving `trueDelayMs` late.
            for (int ms = 200; ms <= 1550; ms += 33) {
                const double tCap = ms * 0.001;
                const double tRender = tCap - trueDelayMs * 0.001;
                const AngleDelta pose = mt.queryDeltaBetween(0.0, tRender);
                renderGrid(pose.yawRad, pose.pitchRad, grid);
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

    std::cout << "\nrot_overlay selftest: " << passed << " passed, " << failed << " failed.\n";
    return failed == 0 ? 0 : 1;
}

LRESULT CALLBACK overlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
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
              << "  open-framewarp-overlay --list-windows\n"
              << "  open-framewarp-overlay --window <title-substr> [options]\n"
              << "  open-framewarp-overlay --selftest [--igpu]\n"
              << "  open-framewarp-overlay --smoke [seconds] [--window <title-substr>]\n\n"
              << "Options:\n"
              << "  --fov <deg>          Vertical FOV (default 70)\n"
              << "  --sens <deg/count>   Degrees per raw mouse count (default 0.022)\n"
              << "  --overscan <factor>  Zoom overscan >= 1.0 to hide edges (default 1.02)\n"
              << "  --crosshair <px>     Center crosshair lock radius (default 12, 0=off)\n"
              << "  --hud-bottom <px>    Lock bottom N pixels (default 0)\n"
              << "  --delay-ms <ms>      Delay-locked ring window in ms (default 33)\n"
              << "  --decay-ms <ms>      Leaky high-pass decay tau in ms (default 45)\n"
              << "  --delay-locked       Start in delay-locked ring mode (default leaky)\n"
              << "  --auto-delay         Enable optical-flow auto delay estimation (implies delay-locked)\n"
              << "  --max-fps <N>        Overlay FPS cap (default: display Hz; 0 = uncapped)\n"
              << "  --compute-copy       Use compute + CopyResource instead of direct RTV shader\n"
              << "  --debug-probe        Print per-probe luma/events/frame-time diagnostics\n"
              << "  --black-borders      Leave exposed edges black instead of edge-clamp\n"
              << "  --invert-y           Invert vertical pitch\n"
              << "  --igpu               Prefer low-power/integrated GPU\n\n"
              << "Hotkeys:\n"
              << "  F8 toggle warp | F9 toggle crosshair lock | F10 leaky <-> delay-locked | F11 auto-delay\n"
              << "  [ / ] FOV -/+ 5 deg | - / = decay or delay -/+ 5 ms | Ctrl+Shift+Q quit\n";
}

} // namespace

int main(int argc, char** argv)
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);

    bool listWindows = false;
    bool selftest = false;
    bool smoke = false;
    double smokeSec = 3.0;
    bool lowPower = false;
    std::wstring targetSubstr;
    OverlaySettings cfg{};
    double sensDeg = 0.022;
    double delayMs = 33.0;
    double decayMs = 45.0;
    bool delayLocked = false;
    bool autoDelay = false;
    bool debugProbe = false;
    bool preferDirectRtv = true;
    int maxFps = -1; // -1 = auto display refresh rate, 0 = uncapped
    bool invertY = false;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--help" || a == "-h") { printHelp(); return 0; }
        else if (a == "--list-windows") listWindows = true;
        else if (a == "--selftest") selftest = true;
        else if (a == "--smoke") {
            smoke = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') smokeSec = std::max(0.5, std::atof(argv[++i]));
        }
        else if (a == "--window" && i + 1 < argc) targetSubstr = utf8ToWide(argv[++i]);
        else if (a == "--fov" && i + 1 < argc) cfg.fovYDeg = std::clamp(std::atof(argv[++i]), 20.0, 140.0);
        else if (a == "--sens" && i + 1 < argc) sensDeg = std::max(0.0001, std::atof(argv[++i]));
        else if (a == "--overscan" && i + 1 < argc) cfg.overscan = std::clamp(std::atof(argv[++i]), 1.0, 1.25);
        else if (a == "--crosshair" && i + 1 < argc) cfg.crosshairRadiusPx = std::max(0.0, std::atof(argv[++i]));
        else if (a == "--hud-bottom" && i + 1 < argc) cfg.hudBottomPx = static_cast<uint32_t>(std::max(0, std::atoi(argv[++i])));
        else if (a == "--delay-ms" && i + 1 < argc) delayMs = std::clamp(std::atof(argv[++i]), 0.0, 250.0);
        else if (a == "--decay-ms" && i + 1 < argc) decayMs = std::clamp(std::atof(argv[++i]), 5.0, 500.0);
        else if (a == "--delay-locked") delayLocked = true;
        else if (a == "--auto-delay") { autoDelay = true; delayLocked = true; }
        else if (a == "--max-fps" && i + 1 < argc) maxFps = std::max(0, std::atoi(argv[++i]));
        else if (a == "--compute-copy") preferDirectRtv = false;
        else if (a == "--debug-probe") debugProbe = true;
        else if (a == "--black-borders") cfg.clampBorder = false;
        else if (a == "--invert-y") invertY = true;
        else if (a == "--igpu") lowPower = true;
    }

    if (selftest) {
        return runSelftest(lowPower);
    }

    const auto windows = listCapturableWindows();
    if (listWindows) {
        std::cout << "Capturable windows (" << windows.size() << "):\n";
        for (const auto& w : windows) {
            std::cout << "  [" << w.width << "x" << w.height << "] " << wideToUtf8(w.title) << "\n";
        }
        return 0;
    }

    HWND targetHwnd = nullptr;
    std::wstring targetTitle;
    if (!targetSubstr.empty()) {
        for (const auto& w : windows) {
            if (containsCaseInsensitive(w.title, targetSubstr)) {
                targetHwnd = w.hwnd;
                targetTitle = w.title;
                break;
            }
        }
        if (!targetHwnd) {
            std::wcerr << L"No capturable window matched: " << targetSubstr << L"\n";
            return 1;
        }
    } else if (smoke && !windows.empty()) {
        targetHwnd = windows.front().hwnd;
        targetTitle = windows.front().title;
    } else {
        printHelp();
        return 1;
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
        std::cerr << "CreateWindowExW failed\n";
        return 1;
    }
    SetLayeredWindowAttributes(overlayHwnd, 0, 255, LWA_ALPHA);
    // Exclude our own overlay from WGC capture so there is zero self-capture feedback loop.
    if (!SetWindowDisplayAffinity(overlayHwnd, WDA_EXCLUDEFROMCAPTURE)) {
        std::cerr << "Warning: SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE) failed (" << GetLastError() << ")\n";
    }

    RotOverlayDx12 dx;
    if (!dx.init(overlayHwnd, static_cast<uint32_t>(initW), static_cast<uint32_t>(initH), lowPower, preferDirectRtv)) {
        std::cerr << "DX12 init failed: " << dx.lastError() << "\n";
        DestroyWindow(overlayHwnd);
        return 1;
    }

    WgcCapture capture;
    if (!capture.start(targetHwnd, dx.device(), dx.adapterLuid())) {
        std::cerr << "WGC capture failed: " << capture.lastError() << "\n";
        DestroyWindow(overlayHwnd);
        return 1;
    }

    MouseTracker mouse;
    mouse.setDegPerCount(sensDeg);
    mouse.setDelayMs(delayMs);
    mouse.setDecayMs(decayMs);
    mouse.setDelayLocked(delayLocked);
    mouse.setInvertY(invertY);
    mouse.start();

    if (maxFps < 0) {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency >= 30) {
            maxFps = static_cast<int>(dm.dmDisplayFrequency);
        } else {
            maxFps = 144;
        }
    }
    const double framePeriodSec = (maxFps > 0) ? (1.0 / static_cast<double>(maxFps)) : 0.0;
    HANDLE paceTimer = nullptr;
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    if (maxFps > 0) {
        paceTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!paceTimer) {
            paceTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        }
    }

    std::cout << "Overlay active on: " << wideToUtf8(targetTitle) << " (" << initW << "x" << initH << ")\n";
    std::cout << "GPU: " << wideToUtf8(dx.adapterName())
              << " | directRTV=" << (dx.directRtv() ? "Y" : "N")
              << " | maxFps=" << (maxFps > 0 ? std::to_string(maxFps) : std::string("uncapped"))
              << " | Mode: " << (delayLocked ? "delay-locked" : "leaky")
              << " | FOV: " << cfg.fovYDeg << " | Ctrl+Shift+Q to quit\n";

    bool pF8 = false, pF9 = false, pF10 = false, pF11 = false, pLb = false, pRb = false, pMinus = false, pPlus = false;
    const double tStart = MouseTracker::nowSeconds();
    double lastStatus = tStart;
    double nextFrameTime = tStart;
    double lastZCheck = tStart;
    RECT lastWinRect = wr;
    uint64_t presented = 0;
    uint64_t skipped = 0;
    uint64_t lastPresentedCap = UINT64_MAX;
    uint64_t lastProbedCap = 0;
    uint64_t probeDispatched = 0;
    uint64_t probePolled = 0;
    uint64_t menuOpenFrames = 0;
    AngleDelta lastDelta{};
    bool lastPassthrough = false;
    bool cfgDirty = true;
    double sumRenderUs = 0.0;
    uint64_t renderSamples = 0;
    DelayEstimator delayEst;
    float probeLuma[DelayEstimator::kGridPixels] = {};
    const double savedCross = (cfg.crosshairRadiusPx > 0.0) ? cfg.crosshairRadiusPx : 12.0;

    MSG msg{};
    bool running = true;
    while (running) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) running = false;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!IsWindow(targetHwnd)) break;

        if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000) &&
            (GetAsyncKeyState('Q') & 0x8000)) {
            break;
        }
        if (keyJustPressed(VK_F8, pF8)) {
            cfg.enabled = !cfg.enabled;
            cfgDirty = true;
            std::cout << "[overlay] warp " << (cfg.enabled ? "ON" : "OFF") << "\n";
        }
        if (keyJustPressed(VK_F9, pF9)) {
            cfg.crosshairRadiusPx = (cfg.crosshairRadiusPx > 0.0) ? 0.0 : savedCross;
            cfgDirty = true;
            std::cout << "[overlay] crosshair lock " << cfg.crosshairRadiusPx << " px\n";
        }
        if (keyJustPressed(VK_F10, pF10)) {
            const bool next = !mouse.delayLocked();
            mouse.setDelayLocked(next);
            cfgDirty = true;
            std::cout << "[overlay] mode -> " << (next ? "delay-locked" : "leaky") << "\n";
        }
        if (keyJustPressed(VK_F11, pF11)) {
            autoDelay = !autoDelay;
            if (autoDelay) {
                delayEst.reset();
                mouse.setDelayLocked(true);
            }
            cfgDirty = true;
            std::cout << "[overlay] auto-delay " << (autoDelay ? "ON (delay-locked)" : "OFF") << "\n";
        }
        if (keyJustPressed(VK_OEM_4, pLb)) { cfg.fovYDeg = std::max(20.0, cfg.fovYDeg - 5.0); cfgDirty = true; std::cout << "[overlay] FOV=" << cfg.fovYDeg << "\n"; }
        if (keyJustPressed(VK_OEM_6, pRb)) { cfg.fovYDeg = std::min(140.0, cfg.fovYDeg + 5.0); cfgDirty = true; std::cout << "[overlay] FOV=" << cfg.fovYDeg << "\n"; }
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

        // Only call SetWindowPos / ResizeBuffers when the target window actually moves or resizes,
        // plus a lightweight z-order refresh every 0.5 s so DWM isn't hammered every frame.
        const double loopNow = MouseTracker::nowSeconds();
        RECT tr{};
        if (getVisibleWindowRect(targetHwnd, tr)) {
            const bool rectChanged = (tr.left != lastWinRect.left || tr.top != lastWinRect.top ||
                                      tr.right != lastWinRect.right || tr.bottom != lastWinRect.bottom);
            if (rectChanged) {
                const int tw = std::max<int>(64, tr.right - tr.left);
                const int th = std::max<int>(64, tr.bottom - tr.top);
                SetWindowPos(overlayHwnd, HWND_TOPMOST, tr.left, tr.top, tw, th, SWP_NOACTIVATE | SWP_SHOWWINDOW);
                dx.resizeSwapchain(static_cast<uint32_t>(tw), static_cast<uint32_t>(th));
                lastWinRect = tr;
                lastZCheck = loopNow;
                cfgDirty = true;
            } else if (loopNow - lastZCheck >= 0.5) {
                SetWindowPos(overlayHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                lastZCheck = loopNow;
            }
        }

        ID3D12Resource* src = nullptr;
        uint32_t sw = 0, sh = 0;
        uint64_t capNum = 0;
        if (capture.acquireLatestFrame(dx.queue(), &src, &sw, &sh, &capNum)) {
            const bool menuOpen = isCursorVisible();
            if (menuOpen) ++menuOpenFrames;
            const bool passthrough = (!cfg.enabled || menuOpen);
            const AngleDelta delta = passthrough ? AngleDelta{} : mouse.sampleWarpDelta();
            const bool needProbe = autoDelay && !menuOpen && (capNum != lastProbedCap);
            const bool unchanged = !cfgDirty && !needProbe && (capNum == lastPresentedCap) &&
                                   (passthrough == lastPassthrough) &&
                                   (std::fabs(delta.yawRad - lastDelta.yawRad) < 1e-6) &&
                                   (std::fabs(delta.pitchRad - lastDelta.pitchRad) < 1e-6);
            if (unchanged) {
                ++skipped;
                if (framePeriodSec == 0.0) {
                    std::this_thread::sleep_for(std::chrono::microseconds(250));
                }
            } else {
                const double t0 = debugProbe ? MouseTracker::nowSeconds() : 0.0;
                if (dx.renderAndPresent(src, D3D12_RESOURCE_STATE_COMMON, sw, sh, delta, cfg, passthrough,
                                        needProbe, capture.lastFrameTimeSec())) {
                    if (debugProbe) {
                        sumRenderUs += (MouseTracker::nowSeconds() - t0) * 1e6;
                        ++renderSamples;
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
            if (autoDelay) {
                double pTime = 0.0;
                if (dx.pollLumaProbe(probeLuma, pTime)) {
                    ++probePolled;
                    const double aspect = (sh > 0) ? (static_cast<double>(sw) / static_cast<double>(sh)) : (16.0 / 9.0);
                    const DelayEstimate est = delayEst.update(pTime, probeLuma, cfg.fovYDeg, aspect, mouse);
                    if (est.locked) {
                        mouse.setDelayMs(est.delayMs);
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
                                  << " lock=" << (est.locked ? "Y" : "N") << "\n";
                    }
                }
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        const double now = MouseTracker::nowSeconds();
        if (now - lastStatus >= 1.0) {
            std::cout << "[overlay] presented=" << presented
                      << " captured=" << capture.capturedFrames()
                      << " mouseSamples=" << mouse.sampleCount();
            if (autoDelay) {
                const auto est = delayEst.current();
                std::cout << " autoDelay=" << est.delayMs << "ms(conf=" << est.confidence
                          << ",lock=" << (est.locked ? "Y" : "N") << ")";
            }
            if (debugProbe) {
                const double avgUs = (renderSamples > 0) ? (sumRenderUs / renderSamples) : 0.0;
                std::cout << " [dbg: skipped=" << skipped
                          << " menuFrames=" << menuOpenFrames
                          << " probeSent=" << probeDispatched
                          << " probeGot=" << probePolled
                          << " ev=" << delayEst.current().motionEvents
                          << " avgFrameMs=" << (avgUs / 1000.0) << "]";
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

        // Low-CPU high-resolution pacing to display Hz (or --max-fps).
        if (framePeriodSec > 0.0) {
            nextFrameTime += framePeriodSec;
            const double after = MouseTracker::nowSeconds();
            if (nextFrameTime < after - framePeriodSec) {
                nextFrameTime = after + framePeriodSec;
            }
            const double waitSec = nextFrameTime - after;
            if (waitSec > 0.0002) {
                if (paceTimer) {
                    LARGE_INTEGER due{};
                    due.QuadPart = -static_cast<LONGLONG>(waitSec * 1e7);
                    SetWaitableTimer(paceTimer, &due, 0, nullptr, nullptr, FALSE);
                    WaitForSingleObject(paceTimer, 50);
                } else {
                    std::this_thread::sleep_for(std::chrono::microseconds(static_cast<int64_t>(waitSec * 1e6)));
                }
            }
        }
    }

    if (paceTimer) CloseHandle(paceTimer);

    mouse.stop();
    capture.stop();
    dx.shutdown();
    DestroyWindow(overlayHwnd);
    std::cout << "clean exit\n";
    return 0;
}
