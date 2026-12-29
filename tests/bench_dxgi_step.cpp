// Apples-to-apples pixel-step latency benchmark using DXGI Desktop Duplication.
// Measures QPC elapsed time from SendInput(relative mouse step) until the
// composited desktop framebuffer inside the target window shifts horizontally
// by >= min-shift pixels. Works identically with Frame Warp OFF or ON.
//
// Exit codes:
//   0  - completed with >= 1 valid trial
//   1  - runtime error (D3D11/I/O failure)
//   2  - invalid CLI usage or 0 valid trials measured
//   77 - honest skip (no --window, window not found / minimized,
//        or DXGI Desktop Duplication unavailable)

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <iomanip>
#include <limits>
#include <numeric>
#include <string>
#include <string_view>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr int kExitOk = 0;
constexpr int kExitError = 1;
constexpr int kExitInvalid = 2;
constexpr int kExitSkip = 77;

struct Config {
    std::string windowQuery;
    std::string label;
    std::string csvPath;
    std::string jsonPath;
    int trials = 20;
    int warmup = 2;
    int stepDx = 40;
    int holdMs = 180;
    int settleMs = 120;
    double minShiftPx = 4.0;
    int timeoutMs = 400;
    bool focus = true;
};

struct TrialResult {
    int index = 0;
    int dir = 1;
    bool valid = false;
    bool accessLost = false;
    double firstPresentMs = -1.0;
    double firstAcquireMs = -1.0;
    double firstShiftPx = 0.0;
    double peakShiftPx = 0.0;
    double peakPresentMs = -1.0;
    double settlePresentMs = -1.0;
    double baseContrast = 0.0;
    int frames = 0;
    const char* note = "";
};

struct SummaryStats {
    int validCount = 0;
    int totalCount = 0;
    double meanMs = 0.0;
    double p50Ms = 0.0;
    double p95Ms = 0.0;
    double p99Ms = 0.0;
    double minMs = 0.0;
    double maxMs = 0.0;
    double acquireMeanMs = 0.0;
    double acquireP50Ms = 0.0;
    double acquireP95Ms = 0.0;
    double acquireP99Ms = 0.0;
    double firstShiftMeanPx = 0.0;
    double peakShiftMeanPx = 0.0;
    double settleMeanMs = 0.0;
    double settleP50Ms = 0.0;
    double settleP95Ms = 0.0;
    bool hasColdTrial0 = false;
    double coldTrial0Ms = -1.0;
    int warmCount = 0;
    double warmMeanMs = 0.0;
    double warmP50Ms = 0.0;
    double warmP95Ms = 0.0;
    double warmMaxMs = 0.0;
};

struct RoiRow {
    int width = 0;
    std::vector<float> luma;
};

struct FrameGuard {
    IDXGIOutputDuplication* dup = nullptr;
    bool active = false;
    ~FrameGuard() {
        if (active && dup) {
            dup->ReleaseFrame();
        }
    }
    FrameGuard(const FrameGuard&) = delete;
    FrameGuard& operator=(const FrameGuard&) = delete;
    explicit FrameGuard(IDXGIOutputDuplication* d) : dup(d) {}
};

struct DuplicationContext {
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput1> output1;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGIOutputDuplication> dup;
    ComPtr<ID3D11Texture2D> staging;
    DXGI_FORMAT stagingFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_OUTPUT_DESC outDesc{};
    DXGI_OUTDUPL_DESC dupDesc{};
    int outW = 0;
    int outH = 0;
    int boxLeft = 0;
    int boxTop = 0;
    int boxRight = 0;
    int boxBottom = 0;
    int roiW = 0;
    int roiH = 0;
};

double qpcFreq() {
    static const double freq = []() {
        LARGE_INTEGER li{};
        QueryPerformanceFrequency(&li);
        return static_cast<double>(li.QuadPart);
    }();
    return freq;
}

int64_t qpcNow() {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

double ticksToMs(int64_t ticks) {
    return (static_cast<double>(ticks) * 1000.0) / qpcFreq();
}

void enablePerMonitorV2Dpi() {
    using SetCtxFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
    if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
        auto fn = reinterpret_cast<SetCtxFn>(
            GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
        if (fn && fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
            return;
        }
    }
    SetProcessDPIAware();
}

std::wstring utf8ToWide(std::string_view s) {
    if (s.empty()) return {};
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

std::string wideToUtf8(std::wstring_view ws) {
    if (ws.empty()) return {};
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring toLowerWide(std::wstring s) {
    for (wchar_t& ch : s) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return s;
}

std::string escapeJson(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

std::string escapeCsv(std::string_view s) {
    const bool quote = s.find_first_of(",\"\r\n") != std::string_view::npos;
    if (!quote) return std::string(s);
    std::string out = "\"";
    for (char c : s) {
        if (c == '"') out += "\"\"";
        else out.push_back(c);
    }
    out.push_back('"');
    return out;
}

bool sendRelMouse(int dx) {
    INPUT inp{};
    inp.type = INPUT_MOUSE;
    inp.mi.dx = static_cast<LONG>(dx);
    inp.mi.dy = 0;
    inp.mi.dwFlags = MOUSEEVENTF_MOVE;
    return SendInput(1, &inp, sizeof(inp)) == 1;
}

std::wstring getWindowExeBasenameLower(DWORD pid) {
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return {};
    std::wstring path(1024, L'\0');
    DWORD size = static_cast<DWORD>(path.size());
    std::wstring base;
    if (QueryFullProcessImageNameW(proc, 0, path.data(), &size) && size > 0) {
        path.resize(static_cast<size_t>(size));
        const size_t slash = path.find_last_of(L"\\/");
        base = (slash == std::wstring::npos) ? path : path.substr(slash + 1);
    }
    CloseHandle(proc);
    return toLowerWide(base);
}

std::wstring stripExeExt(const std::wstring& exeLower) {
    constexpr std::wstring_view kExt = L".exe";
    if (exeLower.size() > kExt.size() &&
        exeLower.compare(exeLower.size() - kExt.size(), kExt.size(), kExt) == 0) {
        return exeLower.substr(0, exeLower.size() - kExt.size());
    }
    return exeLower;
}

bool isShellOrUtilityWindow(const std::wstring& exeLower, const std::wstring& classLower) {
    static constexpr std::wstring_view kClasses[] = {
        L"cabinetwclass",
        L"consolewindowclass",
    };
    for (std::wstring_view c : kClasses) {
        if (classLower == c) return true;
    }
    static constexpr std::wstring_view kExes[] = {
        L"explorer.exe",
        L"windowsterminal.exe",
        L"cmd.exe",
        L"powershell.exe",
        L"pwsh.exe",
        L"code.exe",
        L"chrome.exe",
        L"msedge.exe",
        L"firefox.exe",
        L"brave.exe",
        L"discord.exe",
    };
    for (std::wstring_view e : kExes) {
        if (exeLower == e) return true;
    }
    return false;
}

struct WindowSearch {
    std::wstring needleLower;
    DWORD selfPid = 0;
    bool hasBest = false;
    int bestScore = 0;
    int64_t bestArea = -1;
    HWND bestHwnd = nullptr;
    std::wstring matchedTitle;
    std::wstring matchedExe;
};

BOOL CALLBACK enumWindowsProc(HWND hwnd, LPARAM lp) {
    auto* ctx = reinterpret_cast<WindowSearch*>(lp);
    if (!IsWindowVisible(hwnd)) return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == ctx->selfPid) return TRUE;

    const int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) return TRUE;
    std::wstring title(static_cast<size_t>(len) + 1, L'\0');
    const int copied = GetWindowTextW(hwnd, title.data(), len + 1);
    if (copied <= 0) return TRUE;
    title.resize(static_cast<size_t>(copied));

    wchar_t classBuf[256]{};
    const int classLen = GetClassNameW(hwnd, classBuf, 256);
    const std::wstring classLower = (classLen > 0)
        ? toLowerWide(std::wstring(classBuf, static_cast<size_t>(classLen)))
        : std::wstring{};

    const std::wstring exeLower = getWindowExeBasenameLower(pid);
    const std::wstring exeStemLower = stripExeExt(exeLower);
    const std::wstring titleLower = toLowerWide(title);

    const bool exactExe = !exeLower.empty() &&
        (exeLower == ctx->needleLower || exeStemLower == ctx->needleLower);
    const bool exactTitle = (titleLower == ctx->needleLower);
    const bool titleSubstr = (titleLower.find(ctx->needleLower) != std::wstring::npos);

    if (!exactExe && !exactTitle && !titleSubstr) return TRUE;

    // Tier 1: exact exe stem/name (300) > Tier 2: exact title (200) > Tier 3: title substring (100).
    int score = exactExe ? 300 : (exactTitle ? 200 : 100);
    if (isShellOrUtilityWindow(exeLower, classLower)) score -= 40;
    if (IsIconic(hwnd)) score -= 80;

    RECT wr{};
    int64_t area = 0;
    if (GetWindowRect(hwnd, &wr)) {
        const int64_t w = std::max<int64_t>(0, static_cast<int64_t>(wr.right) - wr.left);
        const int64_t h = std::max<int64_t>(0, static_cast<int64_t>(wr.bottom) - wr.top);
        area = w * h;
    }

    if (!ctx->hasBest || score > ctx->bestScore ||
        (score == ctx->bestScore && area > ctx->bestArea)) {
        ctx->hasBest = true;
        ctx->bestScore = score;
        ctx->bestArea = area;
        ctx->bestHwnd = hwnd;
        ctx->matchedTitle = title;
        ctx->matchedExe = exeLower;
    }
    return TRUE;
}

HWND findTargetWindow(const std::string& query, std::string& outTitle) {
    WindowSearch ws{};
    ws.needleLower = toLowerWide(utf8ToWide(query));
    ws.selfPid = GetCurrentProcessId();
    if (ws.needleLower.empty()) return nullptr;
    EnumWindows(enumWindowsProc, reinterpret_cast<LPARAM>(&ws));
    if (ws.bestHwnd) outTitle = wideToUtf8(ws.matchedTitle);
    return ws.bestHwnd;
}

bool waitForForeground(HWND hwnd, int timeoutMs) {
    if (GetForegroundWindow() == hwnd) return true;
    SetForegroundWindow(hwnd);
    const int64_t deadline = qpcNow() + static_cast<int64_t>(qpcFreq() * (timeoutMs * 0.001));
    while (qpcNow() < deadline) {
        if (GetForegroundWindow() == hwnd) return true;
        Sleep(10);
    }
    return GetForegroundWindow() == hwnd;
}

float halfToFloat(uint16_t h) {
    const uint32_t sign = (static_cast<uint32_t>(h & 0x8000u)) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t f = 0;
    if (exp == 0) {
        if (mant == 0) {
            f = sign;
        } else {
            exp = 1;
            while ((mant & 0x0400u) == 0) {
                mant <<= 1;
                --exp;
            }
            mant &= 0x03FFu;
            f = sign | ((exp + 127u - 15u) << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        f = sign | 0x7F800000u | (mant << 13);
    } else {
        f = sign | ((exp + 127u - 15u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &f, sizeof(out));
    return out;
}

bool isSupportedFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return true;
        default:
            return false;
    }
}

float sampleLuma255(const uint8_t* row, int x, DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: {
            const size_t idx = static_cast<size_t>(x) * 4;
            const uint8_t b = row[idx + 0];
            const uint8_t g = row[idx + 1];
            const uint8_t r = row[idx + 2];
            return 0.2126f * static_cast<float>(r) +
                   0.7152f * static_cast<float>(g) +
                   0.0722f * static_cast<float>(b);
        }
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: {
            const size_t idx = static_cast<size_t>(x) * 4;
            const uint8_t r = row[idx + 0];
            const uint8_t g = row[idx + 1];
            const uint8_t b = row[idx + 2];
            return 0.2126f * static_cast<float>(r) +
                   0.7152f * static_cast<float>(g) +
                   0.0722f * static_cast<float>(b);
        }
        case DXGI_FORMAT_R10G10B10A2_UNORM: {
            uint32_t packed = 0;
            std::memcpy(&packed, row + static_cast<size_t>(x) * 4, sizeof(packed));
            const float r = static_cast<float>(packed & 0x3FFu) * (255.0f / 1023.0f);
            const float g = static_cast<float>((packed >> 10) & 0x3FFu) * (255.0f / 1023.0f);
            const float b = static_cast<float>((packed >> 20) & 0x3FFu) * (255.0f / 1023.0f);
            return 0.2126f * r + 0.7152f * g + 0.0722f * b;
        }
        case DXGI_FORMAT_R16G16B16A16_FLOAT: {
            uint16_t rgba[4]{};
            std::memcpy(rgba, row + static_cast<size_t>(x) * 8, sizeof(rgba));
            auto toSrgbUnit = [](float v) {
                if (!std::isfinite(v) || v <= 0.0f) return 0.0f;
                if (v >= 1.0f) return 1.0f;
                return (v <= 0.0031308f) ? (v * 12.92f)
                                         : (1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f);
            };
            const float r = toSrgbUnit(halfToFloat(rgba[0]));
            const float g = toSrgbUnit(halfToFloat(rgba[1]));
            const float b = toSrgbUnit(halfToFloat(rgba[2]));
            return (0.2126f * r + 0.7152f * g + 0.0722f * b) * 255.0f;
        }
        default:
            return 0.0f;
    }
}

double computeContrast(const RoiRow& row) {
    if (row.luma.size() < 2) return 0.0;
    const double mean = std::accumulate(row.luma.begin(), row.luma.end(), 0.0) /
                        static_cast<double>(row.luma.size());
    double var = 0.0;
    for (float v : row.luma) {
        const double d = static_cast<double>(v) - mean;
        var += d * d;
    }
    return std::sqrt(var / static_cast<double>(row.luma.size()));
}

// Estimate horizontal shift (pixels) of row b relative to row a.
double estimateShiftX(const RoiRow& a, const RoiRow& b, int maxShift = 160) {
    const int n = std::min(a.width, b.width);
    const int clampedMax = std::min(maxShift, (n - 32) / 2);
    if (clampedMax <= 0) return 0.0;
    const int margin = clampedMax;
    const int count = n - 2 * margin;
    if (count <= 16) return 0.0;

    auto errAt = [&](int dx) {
        double sum = 0.0;
        for (int x = margin; x < n - margin; ++x) {
            sum += std::fabs(static_cast<double>(b.luma[static_cast<size_t>(x)]) -
                             static_cast<double>(a.luma[static_cast<size_t>(x - dx)]));
        }
        return sum / static_cast<double>(count);
    };

    int bestDx = 0;
    double bestErr = errAt(0);
    for (int dx = -clampedMax; dx <= clampedMax; dx += 2) {
        if (dx == 0) continue;
        const double e = errAt(dx);
        if (e < bestErr - 1e-4) {
            bestErr = e;
            bestDx = dx;
        }
    }

    int fineBest = bestDx;
    for (int dx = std::max(-clampedMax, bestDx - 2);
         dx <= std::min(clampedMax, bestDx + 2); ++dx) {
        const double e = errAt(dx);
        if (e < bestErr - 1e-4) {
            bestErr = e;
            fineBest = dx;
        }
    }
    return static_cast<double>(fineBest);
}

bool computeWindowRoi(HWND hwnd, DuplicationContext& dc) {
    RECT wr{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &wr, sizeof(wr)))) {
        if (!GetWindowRect(hwnd, &wr)) return false;
    }

    const RECT& desktop = dc.outDesc.DesktopCoordinates;
    const int left = std::max(static_cast<int>(wr.left), static_cast<int>(desktop.left)) -
                     static_cast<int>(desktop.left);
    const int top = std::max(static_cast<int>(wr.top), static_cast<int>(desktop.top)) -
                    static_cast<int>(desktop.top);
    const int right = std::min(static_cast<int>(wr.right), static_cast<int>(desktop.right)) -
                      static_cast<int>(desktop.left);
    const int bottom = std::min(static_cast<int>(wr.bottom), static_cast<int>(desktop.bottom)) -
                       static_cast<int>(desktop.top);

    const int clampedLeft = std::max(0, std::min(dc.outW, left));
    const int clampedRight = std::max(0, std::min(dc.outW, right));
    const int clampedTop = std::max(0, std::min(dc.outH, top));
    const int clampedBottom = std::max(0, std::min(dc.outH, bottom));

    const int winW = clampedRight - clampedLeft;
    const int winH = clampedBottom - clampedTop;
    if (winW < 96 || winH < 64) {
        // Fallback to full output dimensions if window bounds did not intersect cleanly.
        dc.boxLeft = 0;
        dc.boxRight = dc.outW;
        dc.boxTop = static_cast<int>(dc.outH * 0.22);
        dc.boxBottom = static_cast<int>(dc.outH * 0.42);
    } else {
        // Middle textured strip avoiding crosshair center and bottom HUD.
        dc.boxLeft = clampedLeft;
        dc.boxRight = clampedRight;
        dc.boxTop = clampedTop + static_cast<int>(winH * 0.22);
        dc.boxBottom = clampedTop + static_cast<int>(winH * 0.42);
    }

    if (dc.boxBottom <= dc.boxTop) {
        dc.boxBottom = std::min(dc.outH, dc.boxTop + 16);
    }
    dc.roiW = dc.boxRight - dc.boxLeft;
    dc.roiH = dc.boxBottom - dc.boxTop;
    return dc.roiW >= 64 && dc.roiH >= 8;
}

bool createStagingTexture(DuplicationContext& dc, DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN) {
    const DXGI_FORMAT targetFmt = (fmt != DXGI_FORMAT_UNKNOWN) ? fmt : dc.dupDesc.ModeDesc.Format;
    if (!isSupportedFormat(targetFmt)) return false;
    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = static_cast<UINT>(dc.roiW);
    sd.Height = static_cast<UINT>(dc.roiH);
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Format = targetFmt;
    sd.SampleDesc = {1, 0};
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dc.staging.Reset();
    dc.stagingFormat = DXGI_FORMAT_UNKNOWN;
    if (FAILED(dc.dev->CreateTexture2D(&sd, nullptr, &dc.staging))) return false;
    dc.stagingFormat = targetFmt;
    return true;
}

int initDuplication(HWND hwnd, DuplicationContext& dc, std::string& errOut) {
    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        errOut = "CreateDXGIFactory1 failed";
        return kExitSkip;
    }

    HMONITOR targetMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);

    ComPtr<IDXGIAdapter1> fallbackAdapter;
    ComPtr<IDXGIOutput1> fallbackOutput;
    DXGI_OUTPUT_DESC fallbackDesc{};

    for (UINT ai = 0;; ++ai) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        for (UINT oi = 0;; ++oi) {
            ComPtr<IDXGIOutput> out;
            if (adapter->EnumOutputs(oi, &out) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC desc{};
            if (FAILED(out->GetDesc(&desc)) || !desc.AttachedToDesktop) continue;
            ComPtr<IDXGIOutput1> out1;
            if (FAILED(out.As(&out1))) continue;

            if (!fallbackOutput) {
                fallbackAdapter = adapter;
                fallbackOutput = out1;
                fallbackDesc = desc;
            }
            if (desc.Monitor == targetMon) {
                dc.adapter = adapter;
                dc.output1 = out1;
                dc.outDesc = desc;
                break;
            }
        }
        if (dc.output1) break;
    }

    if (!dc.output1) {
        if (!fallbackOutput) {
            errOut = "No attached DXGI desktop output available (headless/RDP/session lock)";
            return kExitSkip;
        }
        dc.adapter = fallbackAdapter;
        dc.output1 = fallbackOutput;
        dc.outDesc = fallbackDesc;
    }

    D3D_FEATURE_LEVEL fl{};
    hr = D3D11CreateDevice(
        dc.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &dc.dev, &fl, &dc.ctx);
    if (FAILED(hr)) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "D3D11CreateDevice failed (hr=0x%08lX)",
                      static_cast<unsigned long>(hr));
        errOut = buf;
        return kExitSkip;
    }

    hr = dc.output1->DuplicateOutput(dc.dev.Get(), &dc.dup);
    if (FAILED(hr)) {
        char buf[128];
        std::snprintf(buf, sizeof(buf),
                      "IDXGIOutput1::DuplicateOutput failed (hr=0x%08lX; RDP/headless/session lock?)",
                      static_cast<unsigned long>(hr));
        errOut = buf;
        return kExitSkip;
    }

    dc.dup->GetDesc(&dc.dupDesc);
    dc.outW = static_cast<int>(dc.dupDesc.ModeDesc.Width);
    dc.outH = static_cast<int>(dc.dupDesc.ModeDesc.Height);
    if (!isSupportedFormat(dc.dupDesc.ModeDesc.Format)) {
        char buf[128];
        std::snprintf(buf, sizeof(buf),
                      "Unsupported desktop duplication format (%u)",
                      static_cast<unsigned>(dc.dupDesc.ModeDesc.Format));
        errOut = buf;
        return kExitSkip;
    }

    if (!computeWindowRoi(hwnd, dc)) {
        errOut = "Target window ROI is too small to measure";
        return kExitSkip;
    }
    if (!createStagingTexture(dc)) {
        errOut = "CreateTexture2D staging texture failed";
        return kExitError;
    }
    return kExitOk;
}

bool reopenDuplication(HWND hwnd, DuplicationContext& dc, std::string& errOut) {
    dc.dup.Reset();
    dc.staging.Reset();
    for (int attempt = 0; attempt < 3; ++attempt) {
        Sleep(100);
        const HRESULT hr = dc.output1->DuplicateOutput(dc.dev.Get(), &dc.dup);
        if (SUCCEEDED(hr)) {
            dc.dup->GetDesc(&dc.dupDesc);
            dc.outW = static_cast<int>(dc.dupDesc.ModeDesc.Width);
            dc.outH = static_cast<int>(dc.dupDesc.ModeDesc.Height);
            if (!isSupportedFormat(dc.dupDesc.ModeDesc.Format)) {
                errOut = "Unsupported duplication format after mode change";
                return false;
            }
            if (!computeWindowRoi(hwnd, dc) || !createStagingTexture(dc)) {
                errOut = "Failed to rebuild staging ROI after access lost";
                return false;
            }
            return true;
        }
    }
    errOut = "Failed to reacquire IDXGIOutputDuplication after DXGI_ERROR_ACCESS_LOST";
    return false;
}

enum class CaptureStatus {
    Ok,
    Timeout,
    AccessLost,
    Error
};

CaptureStatus captureBand(DuplicationContext& dc, uint32_t timeoutMs,
                          RoiRow& out, int64_t& lastPresentQpc,
                          int64_t& acquireQpc, HRESULT& outHr) {
    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> res;
    outHr = dc.dup->AcquireNextFrame(timeoutMs, &info, &res);
    if (outHr == DXGI_ERROR_WAIT_TIMEOUT) return CaptureStatus::Timeout;
    if (outHr == DXGI_ERROR_ACCESS_LOST) return CaptureStatus::AccessLost;
    if (FAILED(outHr)) return CaptureStatus::Error;

    FrameGuard guard(dc.dup.Get());
    guard.active = true;

    acquireQpc = qpcNow();
    lastPresentQpc = info.LastPresentTime.QuadPart;

    ComPtr<ID3D11Texture2D> tex;
    outHr = res.As(&tex);
    if (FAILED(outHr)) return CaptureStatus::Error;

    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    if (!isSupportedFormat(td.Format)) {
        outHr = DXGI_ERROR_UNSUPPORTED;
        return CaptureStatus::Error;
    }
    if (!dc.staging || dc.stagingFormat != td.Format) {
        if (!createStagingTexture(dc, td.Format)) {
            outHr = E_FAIL;
            return CaptureStatus::Error;
        }
    }

    D3D11_BOX box{
        static_cast<UINT>(dc.boxLeft),
        static_cast<UINT>(dc.boxTop),
        0,
        static_cast<UINT>(dc.boxRight),
        static_cast<UINT>(dc.boxBottom),
        1
    };
    dc.ctx->CopySubresourceRegion(dc.staging.Get(), 0, 0, 0, 0, tex.Get(), 0, &box);

    D3D11_MAPPED_SUBRESOURCE map{};
    outHr = dc.ctx->Map(dc.staging.Get(), 0, D3D11_MAP_READ, 0, &map);
    if (FAILED(outHr)) return CaptureStatus::Error;

    out.width = dc.roiW;
    out.luma.assign(static_cast<size_t>(dc.roiW), 0.0f);
    const auto* base = static_cast<const uint8_t*>(map.pData);
    const DXGI_FORMAT fmt = dc.stagingFormat;
    int rowsSampled = 0;
    for (int y = 0; y < dc.roiH; y += 2) {
        const uint8_t* row = base + static_cast<size_t>(y) * map.RowPitch;
        for (int x = 0; x < dc.roiW; ++x) {
            out.luma[static_cast<size_t>(x)] += sampleLuma255(row, x, fmt);
        }
        ++rowsSampled;
    }
    if (rowsSampled > 0) {
        const float inv = 1.0f / static_cast<float>(rowsSampled);
        for (float& v : out.luma) v *= inv;
    }
    dc.ctx->Unmap(dc.staging.Get(), 0);
    return CaptureStatus::Ok;
}

double calcMean(const std::vector<double>& v) {
    if (v.empty()) return 0.0;
    return std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
}

// Nearest-rank percentile: ceil(p * N) - 1, clamped to [0, N-1].
double calcPct(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const double raw = std::ceil(p * static_cast<double>(v.size()));
    const size_t idx = (raw <= 1.0)
        ? 0u
        : std::min(v.size() - 1, static_cast<size_t>(raw) - 1);
    return v[idx];
}

SummaryStats summarize(const std::vector<TrialResult>& results) {
    SummaryStats s{};
    s.totalCount = static_cast<int>(results.size());
    std::vector<double> firstP, firstA, firstSh, peakSh, settleP, warmP;

    for (const auto& r : results) {
        if (!r.valid) continue;
        ++s.validCount;
        firstP.push_back(r.firstPresentMs);
        firstA.push_back(r.firstAcquireMs);
        firstSh.push_back(std::fabs(r.firstShiftPx));
        peakSh.push_back(r.peakShiftPx);
        if (r.settlePresentMs >= r.firstPresentMs) {
            settleP.push_back(r.settlePresentMs);
        }
        if (r.index == 0) {
            s.hasColdTrial0 = true;
            s.coldTrial0Ms = r.firstPresentMs;
        } else {
            warmP.push_back(r.firstPresentMs);
        }
    }

    if (!firstP.empty()) {
        s.meanMs = calcMean(firstP);
        s.p50Ms = calcPct(firstP, 0.50);
        s.p95Ms = calcPct(firstP, 0.95);
        s.p99Ms = calcPct(firstP, 0.99);
        s.minMs = *std::min_element(firstP.begin(), firstP.end());
        s.maxMs = *std::max_element(firstP.begin(), firstP.end());

        s.acquireMeanMs = calcMean(firstA);
        s.acquireP50Ms = calcPct(firstA, 0.50);
        s.acquireP95Ms = calcPct(firstA, 0.95);
        s.acquireP99Ms = calcPct(firstA, 0.99);

        s.firstShiftMeanPx = calcMean(firstSh);
        s.peakShiftMeanPx = calcMean(peakSh);
    }
    if (!settleP.empty()) {
        s.settleMeanMs = calcMean(settleP);
        s.settleP50Ms = calcPct(settleP, 0.50);
        s.settleP95Ms = calcPct(settleP, 0.95);
    }
    if (!warmP.empty()) {
        s.warmCount = static_cast<int>(warmP.size());
        s.warmMeanMs = calcMean(warmP);
        s.warmP50Ms = calcPct(warmP, 0.50);
        s.warmP95Ms = calcPct(warmP, 0.95);
        s.warmMaxMs = *std::max_element(warmP.begin(), warmP.end());
    }
    return s;
}

bool writeCsv(const std::string& path, const Config& cfg,
              const std::string& windowTitle, const std::vector<TrialResult>& results) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f << "label,window,trial,dir,valid,first_present_ms,first_acquire_ms,"
         "first_shift_px,peak_shift_px,peak_present_ms,settle_present_ms,"
         "base_contrast,frames,note\n";
    f << std::fixed << std::setprecision(4);
    for (const auto& r : results) {
        f << escapeCsv(cfg.label) << ','
          << escapeCsv(windowTitle) << ','
          << r.index << ','
          << r.dir << ','
          << (r.valid ? 1 : 0) << ','
          << r.firstPresentMs << ','
          << r.firstAcquireMs << ','
          << r.firstShiftPx << ','
          << r.peakShiftPx << ','
          << r.peakPresentMs << ','
          << r.settlePresentMs << ','
          << r.baseContrast << ','
          << r.frames << ','
          << escapeCsv(r.note ? r.note : "") << '\n';
    }
    return f.good();
}

bool writeJson(const std::string& path, const Config& cfg,
               const std::string& windowTitle, const DuplicationContext& dc,
               const std::vector<TrialResult>& results, const SummaryStats& s) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f << std::fixed << std::setprecision(4);
    f << "{\n";
    f << "  \"label\": \"" << escapeJson(cfg.label) << "\",\n";
    f << "  \"window_query\": \"" << escapeJson(cfg.windowQuery) << "\",\n";
    f << "  \"window_title\": \"" << escapeJson(windowTitle) << "\",\n";
    f << "  \"desktop\": { \"width\": " << dc.outW << ", \"height\": " << dc.outH
      << ", \"dxgi_format\": " << static_cast<unsigned>(dc.dupDesc.ModeDesc.Format) << " },\n";
    f << "  \"roi\": { \"left\": " << dc.boxLeft << ", \"top\": " << dc.boxTop
      << ", \"right\": " << dc.boxRight << ", \"bottom\": " << dc.boxBottom << " },\n";
    f << "  \"config\": {\n"
      << "    \"trials\": " << cfg.trials << ",\n"
      << "    \"warmup\": " << cfg.warmup << ",\n"
      << "    \"step_dx\": " << cfg.stepDx << ",\n"
      << "    \"hold_ms\": " << cfg.holdMs << ",\n"
      << "    \"settle_ms\": " << cfg.settleMs << ",\n"
      << "    \"min_shift_px\": " << cfg.minShiftPx << ",\n"
      << "    \"timeout_ms\": " << cfg.timeoutMs << ",\n"
      << "    \"focus\": " << (cfg.focus ? "true" : "false") << "\n"
      << "  },\n";
    f << "  \"summary\": {\n"
      << "    \"valid\": " << s.validCount << ",\n"
      << "    \"total\": " << s.totalCount << ",\n"
      << "    \"mean_ms\": " << s.meanMs << ",\n"
      << "    \"p50_ms\": " << s.p50Ms << ",\n"
      << "    \"p95_ms\": " << s.p95Ms << ",\n"
      << "    \"p99_ms\": " << s.p99Ms << ",\n"
      << "    \"min_ms\": " << s.minMs << ",\n"
      << "    \"max_ms\": " << s.maxMs << ",\n"
      << "    \"acquire_mean_ms\": " << s.acquireMeanMs << ",\n"
      << "    \"acquire_p50_ms\": " << s.acquireP50Ms << ",\n"
      << "    \"acquire_p95_ms\": " << s.acquireP95Ms << ",\n"
      << "    \"acquire_p99_ms\": " << s.acquireP99Ms << ",\n"
      << "    \"first_shift_mean_px\": " << s.firstShiftMeanPx << ",\n"
      << "    \"peak_shift_mean_px\": " << s.peakShiftMeanPx << ",\n"
      << "    \"settle_mean_ms\": " << s.settleMeanMs << ",\n"
      << "    \"settle_p50_ms\": " << s.settleP50Ms << ",\n"
      << "    \"settle_p95_ms\": " << s.settleP95Ms << ",\n"
      << "    \"cold_trial0_ms\": ";
    if (s.hasColdTrial0) f << s.coldTrial0Ms;
    else f << "null";
    f << ",\n"
      << "    \"warm_count\": " << s.warmCount << ",\n"
      << "    \"warm_mean_ms\": " << s.warmMeanMs << ",\n"
      << "    \"warm_p50_ms\": " << s.warmP50Ms << ",\n"
      << "    \"warm_p95_ms\": " << s.warmP95Ms << ",\n"
      << "    \"warm_max_ms\": " << s.warmMaxMs << "\n"
      << "  },\n";
    f << "  \"trials\": [\n";
    for (size_t i = 0; i < results.size(); ++i) {
        const auto& r = results[i];
        f << "    { \"index\": " << r.index
          << ", \"dir\": " << r.dir
          << ", \"valid\": " << (r.valid ? "true" : "false")
          << ", \"first_present_ms\": " << r.firstPresentMs
          << ", \"first_acquire_ms\": " << r.firstAcquireMs
          << ", \"first_shift_px\": " << r.firstShiftPx
          << ", \"peak_shift_px\": " << r.peakShiftPx
          << ", \"peak_present_ms\": " << r.peakPresentMs
          << ", \"settle_present_ms\": " << r.settlePresentMs
          << ", \"base_contrast\": " << r.baseContrast
          << ", \"frames\": " << r.frames
          << ", \"note\": \"" << escapeJson(r.note ? r.note : "") << "\" }"
          << (i + 1 < results.size() ? "," : "") << "\n";
    }
    f << "  ]\n";
    f << "}\n";
    return f.good();
}

void printUsage(const char* argv0) {
    std::printf(
        "Usage: %s --window <substring> [options]\n"
        "Options:\n"
        "  --window <substring>   Case-insensitive target window title match\n"
        "  --label <name>         Label for output/CSV/JSON (default: window query)\n"
        "  --trials <N>           Measured trials (default: 20)\n"
        "  --warmup <N>           Unrecorded warmup steps (default: 2)\n"
        "  --step-dx <px>         Relative horizontal mouse step in counts/px (default: 40)\n"
        "  --hold-ms <ms>         Pre-step hold & baseline window (default: 180)\n"
        "  --settle-ms <ms>       Post-first-move settle watch window (default: 120)\n"
        "  --min-shift <px>       Minimum horizontal shift threshold (default: 4)\n"
        "  --timeout-ms <ms>      Max wait for first shift per trial (default: 400)\n"
        "  --csv <path>           Write per-trial results to CSV\n"
        "  --json <path>          Write summary + trials to JSON\n"
        "  --no-focus             Do not call SetForegroundWindow on target\n"
        "  --help, -h             Show this help message\n"
        "Exit codes: 0 ok, 1 error, 2 invalid args/0 valid trials, 77 skipped.\n",
        argv0);
}

bool parseIntArg(const char* s, int& out) {
    if (!s || !*s) return false;
    char* end = nullptr;
    const long v = std::strtol(s, &end, 10);
    if (end == s || *end != '\0') return false;
    if (v < std::numeric_limits<int>::min() || v > std::numeric_limits<int>::max()) return false;
    out = static_cast<int>(v);
    return true;
}

bool parseDoubleArg(const char* s, double& out) {
    if (!s || !*s) return false;
    char* end = nullptr;
    const double v = std::strtod(s, &end);
    if (end == s || *end != '\0' || !std::isfinite(v)) return false;
    out = v;
    return true;
}

int parseArgs(int argc, char** argv, Config& cfg, bool& wantHelp) {
    wantHelp = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        auto needValue = [&](const char*& val) -> bool {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for %s\n", argv[i]);
                return false;
            }
            val = argv[++i];
            return true;
        };

        const char* val = nullptr;
        if (arg == "--help" || arg == "-h") {
            wantHelp = true;
            return kExitOk;
        } else if (arg == "--window") {
            if (!needValue(val)) return kExitInvalid;
            cfg.windowQuery = val;
        } else if (arg == "--label") {
            if (!needValue(val)) return kExitInvalid;
            cfg.label = val;
        } else if (arg == "--trials") {
            if (!needValue(val) || !parseIntArg(val, cfg.trials) || cfg.trials < 1) {
                std::fprintf(stderr, "Invalid --trials value (must be >= 1)\n");
                return kExitInvalid;
            }
        } else if (arg == "--warmup") {
            if (!needValue(val) || !parseIntArg(val, cfg.warmup) || cfg.warmup < 0) {
                std::fprintf(stderr, "Invalid --warmup value (must be >= 0)\n");
                return kExitInvalid;
            }
        } else if (arg == "--step-dx") {
            if (!needValue(val) || !parseIntArg(val, cfg.stepDx) || cfg.stepDx < 1) {
                std::fprintf(stderr, "Invalid --step-dx value (must be >= 1)\n");
                return kExitInvalid;
            }
        } else if (arg == "--hold-ms") {
            if (!needValue(val) || !parseIntArg(val, cfg.holdMs) || cfg.holdMs < 0) {
                std::fprintf(stderr, "Invalid --hold-ms value (must be >= 0)\n");
                return kExitInvalid;
            }
        } else if (arg == "--settle-ms") {
            if (!needValue(val) || !parseIntArg(val, cfg.settleMs) || cfg.settleMs < 0) {
                std::fprintf(stderr, "Invalid --settle-ms value (must be >= 0)\n");
                return kExitInvalid;
            }
        } else if (arg == "--min-shift") {
            if (!needValue(val) || !parseDoubleArg(val, cfg.minShiftPx) || cfg.minShiftPx < 1.0) {
                std::fprintf(stderr, "Invalid --min-shift value (must be >= 1)\n");
                return kExitInvalid;
            }
        } else if (arg == "--timeout-ms") {
            if (!needValue(val) || !parseIntArg(val, cfg.timeoutMs) || cfg.timeoutMs < 10) {
                std::fprintf(stderr, "Invalid --timeout-ms value (must be >= 10)\n");
                return kExitInvalid;
            }
        } else if (arg == "--csv") {
            if (!needValue(val)) return kExitInvalid;
            cfg.csvPath = val;
        } else if (arg == "--json") {
            if (!needValue(val)) return kExitInvalid;
            cfg.jsonPath = val;
        } else if (arg == "--no-focus") {
            cfg.focus = false;
        } else {
            std::fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return kExitInvalid;
        }
    }
    if (cfg.label.empty()) {
        cfg.label = cfg.windowQuery.empty() ? "bench" : cfg.windowQuery;
    }
    return kExitOk;
}

TrialResult runSingleStep(HWND hwnd, DuplicationContext& dc, const Config& cfg,
                          int index, int dir, int& netMouseDelta) {
    TrialResult r{};
    r.index = index;
    r.dir = dir;

    if (!IsWindow(hwnd) || IsIconic(hwnd)) {
        r.note = "window_unavailable";
        return r;
    }
    if (cfg.focus) {
        waitForForeground(hwnd, 150);
    }

    int64_t lp = 0;
    int64_t aq = 0;
    HRESULT hr = S_OK;
    RoiRow base{};
    const int64_t holdEnd = qpcNow() + static_cast<int64_t>(qpcFreq() * (cfg.holdMs * 0.001));
    while (qpcNow() < holdEnd) {
        const CaptureStatus st = captureBand(dc, 10, base, lp, aq, hr);
        if (st == CaptureStatus::AccessLost) {
            std::string reopenErr;
            if (!reopenDuplication(hwnd, dc, reopenErr)) {
                r.accessLost = true;
                r.note = "access_lost";
                return r;
            }
        } else if (st == CaptureStatus::Error) {
            r.note = "capture_error_hold";
            return r;
        }
    }

    for (int k = 0; k < 4 && base.luma.empty(); ++k) {
        const CaptureStatus st = captureBand(dc, 30, base, lp, aq, hr);
        if (st == CaptureStatus::AccessLost) {
            std::string reopenErr;
            if (!reopenDuplication(hwnd, dc, reopenErr)) {
                r.accessLost = true;
                r.note = "access_lost";
                return r;
            }
        } else if (st == CaptureStatus::Error) {
            r.note = "capture_error_baseline";
            return r;
        }
    }
    if (base.luma.empty()) {
        r.note = "no_baseline";
        return r;
    }

    r.baseContrast = computeContrast(base);
    if (r.baseContrast < 1.0) {
        r.note = "low_contrast_roi";
    }

    const int64_t t0 = qpcNow();
    if (!sendRelMouse(dir * cfg.stepDx)) {
        r.note = "sendinput_failed";
        return r;
    }
    netMouseDelta += dir * cfg.stepDx;

    double lastShift = 0.0;
    int64_t lastChangeStamp = -1;
    int64_t watchEnd = t0 + static_cast<int64_t>(qpcFreq() * (cfg.timeoutMs * 0.001));
    RoiRow cur{};

    while (qpcNow() < watchEnd) {
        const CaptureStatus st = captureBand(dc, 2, cur, lp, aq, hr);
        if (st == CaptureStatus::Timeout) continue;
        if (st == CaptureStatus::AccessLost) {
            std::string reopenErr;
            if (!reopenDuplication(hwnd, dc, reopenErr)) {
                r.accessLost = true;
                r.note = "access_lost";
                return r;
            }
            continue;
        }
        if (st == CaptureStatus::Error) {
            r.note = "capture_error_watch";
            return r;
        }
        if (cur.luma.empty()) continue;

        const int64_t stamp = (lp > 0) ? lp : aq;
        if (stamp <= t0) continue;

        ++r.frames;
        const double rawShift = estimateShiftX(base, cur, 160);
        const double mag = std::fabs(rawShift);
        const double stampMs = ticksToMs(stamp - t0);

        if (r.firstPresentMs < 0.0 && mag >= cfg.minShiftPx) {
            r.firstPresentMs = stampMs;
            r.firstAcquireMs = ticksToMs(aq - t0);
            r.firstShiftPx = rawShift;
            if (cfg.settleMs >= 0) {
                const int64_t settleEnd =
                    stamp + static_cast<int64_t>(qpcFreq() * (cfg.settleMs * 0.001));
                const int64_t hardCap =
                    t0 + static_cast<int64_t>(qpcFreq() * ((cfg.timeoutMs + cfg.settleMs) * 0.001));
                watchEnd = std::min(hardCap, settleEnd);
            }
        }
        if (mag > r.peakShiftPx) {
            r.peakShiftPx = mag;
            r.peakPresentMs = stampMs;
        }
        if (std::fabs(rawShift - lastShift) >= 2.0) {
            lastShift = rawShift;
            lastChangeStamp = stamp;
        }
    }

    if (lastChangeStamp > t0) {
        r.settlePresentMs = ticksToMs(lastChangeStamp - t0);
    }
    if (r.baseContrast < 0.25) {
        r.valid = false;
        r.note = "zero_contrast_roi";
    } else if (r.firstPresentMs >= 0.0 && r.peakShiftPx >= cfg.minShiftPx) {
        r.valid = true;
        if (r.note[0] == '\0') r.note = "ok";
    } else if (r.note[0] == '\0') {
        r.note = (r.frames == 0) ? "no_new_frames" : "below_threshold";
    }
    return r;
}

} // namespace

int main(int argc, char** argv) {
    enablePerMonitorV2Dpi();

    Config cfg{};
    bool wantHelp = false;
    const int parseRc = parseArgs(argc, argv, cfg, wantHelp);
    if (parseRc != kExitOk) return parseRc;
    if (wantHelp) {
        printUsage(argc > 0 ? argv[0] : "bench_dxgi_step");
        return kExitOk;
    }
    if (cfg.windowQuery.empty()) {
        std::printf("SKIP: no --window <substring> specified; run with --help for options.\n");
        return kExitSkip;
    }

    std::string windowTitle;
    HWND hwnd = findTargetWindow(cfg.windowQuery, windowTitle);
    if (!hwnd) {
        std::printf("SKIP: target window matching \"%s\" not found.\n", cfg.windowQuery.c_str());
        return kExitSkip;
    }
    if (IsIconic(hwnd)) {
        std::printf("SKIP: target window \"%s\" is minimized.\n", windowTitle.c_str());
        return kExitSkip;
    }

    if (cfg.focus && !waitForForeground(hwnd, 500)) {
        std::printf("NOTE: target window \"%s\" did not confirm foreground focus; continuing.\n",
                    windowTitle.c_str());
    }

    DuplicationContext dc{};
    std::string err;
    const int dupRc = initDuplication(hwnd, dc, err);
    if (dupRc != kExitOk) {
        std::printf("%s: %s\n", (dupRc == kExitSkip) ? "SKIP" : "ERROR", err.c_str());
        return dupRc;
    }

    // Drain a few initial Desktop Duplication frames so AcquireNextFrame is primed.
    {
        RoiRow tmp{};
        int64_t lp = 0, aq = 0;
        HRESULT hr = S_OK;
        for (int i = 0; i < 6; ++i) {
            const CaptureStatus st = captureBand(dc, 50, tmp, lp, aq, hr);
            if (st == CaptureStatus::AccessLost) {
                if (!reopenDuplication(hwnd, dc, err)) {
                    std::printf("SKIP: %s\n", err.c_str());
                    return kExitSkip;
                }
            }
        }
    }

    std::printf("[%s] window=\"%s\" desktop=%dx%d fmt=%u roi=[%d,%d)-[%d,%d) "
                "trials=%d warmup=%d stepDx=%d holdMs=%d settleMs=%d minShift=%.1fpx timeoutMs=%d focus=%s\n",
                cfg.label.c_str(), windowTitle.c_str(), dc.outW, dc.outH,
                static_cast<unsigned>(dc.stagingFormat != DXGI_FORMAT_UNKNOWN ? dc.stagingFormat : dc.dupDesc.ModeDesc.Format),
                dc.boxLeft, dc.boxTop, dc.boxRight, dc.boxBottom,
                cfg.trials, cfg.warmup, cfg.stepDx, cfg.holdMs, cfg.settleMs,
                cfg.minShiftPx, cfg.timeoutMs, cfg.focus ? "on" : "off");

    int netMouseDelta = 0;
    bool abortedAccessLost = false;

    for (int w = 0; w < cfg.warmup; ++w) {
        const int dir = (w % 2 == 0) ? 1 : -1;
        const TrialResult wr = runSingleStep(hwnd, dc, cfg, -(cfg.warmup - w), dir, netMouseDelta);
        if (wr.accessLost) {
            abortedAccessLost = true;
            std::printf("  warmup %d: access lost; aborting\n", w);
            break;
        }
    }

    std::vector<TrialResult> results;
    results.reserve(static_cast<size_t>(cfg.trials));
    for (int t = 0; !abortedAccessLost && t < cfg.trials; ++t) {
        const int dir = (t % 2 == 0) ? 1 : -1;
        TrialResult r = runSingleStep(hwnd, dc, cfg, t, dir, netMouseDelta);
        if (r.valid) {
            std::printf("  trial %2d dir=%+d: first=%.2fms (acq=%.2fms, %.0fpx)  "
                        "peak=%.0fpx@%.2fms  settle=%.2fms  frames=%d%s\n",
                        t, dir, r.firstPresentMs, r.firstAcquireMs, r.firstShiftPx,
                        r.peakShiftPx, r.peakPresentMs, r.settlePresentMs, r.frames,
                        (r.baseContrast < 1.0) ? " [low-contrast]" : "");
        } else {
            std::printf("  trial %2d dir=%+d: INVALID (%s, first=%.2fms peak=%.0fpx frames=%d)\n",
                        t, dir, r.note ? r.note : "invalid",
                        r.firstPresentMs, r.peakShiftPx, r.frames);
        }
        results.push_back(r);
        if (r.accessLost) {
            abortedAccessLost = true;
            break;
        }
    }

    // Restore net relative mouse displacement so cursor/camera returns near origin.
    if (netMouseDelta != 0 && IsWindow(hwnd)) {
        sendRelMouse(-netMouseDelta);
    }

    const SummaryStats s = summarize(results);
    if (!cfg.csvPath.empty()) {
        if (!writeCsv(cfg.csvPath, cfg, windowTitle, results)) {
            std::fprintf(stderr, "ERROR: failed to write CSV to %s\n", cfg.csvPath.c_str());
            return kExitError;
        }
    }
    if (!cfg.jsonPath.empty()) {
        if (!writeJson(cfg.jsonPath, cfg, windowTitle, dc, results, s)) {
            std::fprintf(stderr, "ERROR: failed to write JSON to %s\n", cfg.jsonPath.c_str());
            return kExitError;
        }
    }

    if (s.validCount == 0) {
        std::printf("[%s] SUMMARY (0/%d valid)%s\n", cfg.label.c_str(), s.totalCount,
                    abortedAccessLost ? " [access_lost]" : "");
        return abortedAccessLost ? kExitSkip : kExitInvalid;
    }

    std::printf("[%s] SUMMARY (%d/%d valid):\n", cfg.label.c_str(), s.validCount, s.totalCount);
    std::printf("  first_pixel_move (DXGI LastPresentTime): mean=%.2fms  p50=%.2fms  p95=%.2fms  p99=%.2fms  min=%.2fms  max=%.2fms\n",
                s.meanMs, s.p50Ms, s.p95Ms, s.p99Ms, s.minMs, s.maxMs);
    std::printf("  first_pixel_move (AcquireNextFrame QPC): mean=%.2fms  p50=%.2fms  p95=%.2fms  p99=%.2fms\n",
                s.acquireMeanMs, s.acquireP50Ms, s.acquireP95Ms, s.acquireP99Ms);
    std::printf("  first_shift_px: mean=%.1fpx | peak_shift_px: mean=%.1fpx\n",
                s.firstShiftMeanPx, s.peakShiftMeanPx);
    if (s.hasColdTrial0) {
        std::printf("  cold_trial0_ms=%.2fms\n", s.coldTrial0Ms);
    } else {
        std::printf("  cold_trial0_ms=N/A (trial 0 invalid)\n");
    }
    if (s.warmCount > 0) {
        std::printf("  warm (%d trials, excl. trial 0): mean=%.2fms  p50=%.2fms  p95=%.2fms  max=%.2fms\n",
                    s.warmCount, s.warmMeanMs, s.warmP50Ms, s.warmP95Ms, s.warmMaxMs);
    }
    if (s.settleMeanMs > 0.0 || s.settleP50Ms > 0.0) {
        std::printf("  settle (last >=2px move):                mean=%.2fms  p50=%.2fms  p95=%.2fms\n",
                    s.settleMeanMs, s.settleP50Ms, s.settleP95Ms);
    }
    return kExitOk;
}
