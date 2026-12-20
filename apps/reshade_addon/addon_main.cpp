// Open Framewarp — Universal, 100% DLSS-free, NGX-free ReShade DX12 Add-on.
//
// Zero NVIDIA SDK headers, zero nvsdk_ngx_d.lib, zero nvngx_latewarp.dll.
// Hooks ReShade's generic depth buffer + backbuffer + raw WM_INPUT mouse tracking
// and feeds open_latewarp_provider.dll (ABI v2) on NVIDIA, AMD, and Intel GPUs.
//
// Single-player / offline DX12 games only.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <reshade.hpp>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "open_reflex/latewarp_provider.h"
#include "open_reflex/math.hpp"
#include "mouse_input.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

extern "C" __declspec(dllexport) const char* NAME = "Open Framewarp (DLSS-free)";
extern "C" __declspec(dllexport) const char* DESCRIPTION =
    "Vendor-neutral, DLSS-free, zero-NVIDIA-DLL Frame Warp (DX12 SM 6.6 / 6.0) using generic depth and raw mouse input.";

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr uint32_t kFrameSlots = 4;

struct ProviderApi {
    HMODULE dll = nullptr;
    bool tried = false;
    decltype(&OpenReflex_Latewarp_GetVersion) getVersion = nullptr;
    decltype(&OpenReflex_Latewarp_Create) create = nullptr;
    decltype(&OpenReflex_Latewarp_EvaluateFenced) evalFenced = nullptr;
    decltype(&OpenReflex_Latewarp_Retire) retire = nullptr;
    decltype(&OpenReflex_Latewarp_Discard) discard = nullptr;
    decltype(&OpenReflex_Latewarp_Destroy) destroy = nullptr;
    decltype(&OpenReflex_Latewarp_GetLastError) getLastError = nullptr;

    bool loaded() const { return dll != nullptr && evalFenced != nullptr; }
};

struct Settings {
    bool enabled = true;
    bool delayLocked = false;
    bool depthInverted = true;
    double fovYDeg = 70.0;
    double degPerCount = 0.022;
    double delayMs = 33.0;
    double decayMs = 45.0;
    uint32_t holeFillMode = OPEN_REFLEX_HOLE_FILL_NEIGHBOR_INPAINT;
};

struct DepthCandidate {
    ID3D12Resource* resource = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint64_t score = 0;
};

struct FrameSlot {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> cmdList;
    ComPtr<ID3D12Resource> heldDepth;
    uint64_t fenceValue = 0;
    OpenReflexLatewarpToken token{};
};

struct AddonState {
    HMODULE selfModule = nullptr;
    std::wstring addonDir;
    std::wstring iniPath;

    std::mutex mu;
    ProviderApi api;
    Settings cfg;

    // Raw mouse tracker (started lazily on first DX12 present).
    rot_overlay::MouseTracker mouse;
    bool mouseStarted = false;

    // Key edge tracking + F9 360-degree sensitivity calibration.
    bool prevKey[256] = {};
    bool calibrating = false;
    double calStartTime = 0.0;

    // Device & swapchain state (DX12 only).
    ID3D12Device* device = nullptr;
    OpenReflexLatewarpHandle handle = nullptr;
    uint32_t maxW = 0, maxH = 0;
    DXGI_FORMAT activeFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT depthCopyFmt = DXGI_FORMAT_UNKNOWN;
    uint32_t depthCopyW = 0, depthCopyH = 0;

    ComPtr<ID3D12Resource> hudlessCopy;
    ComPtr<ID3D12Resource> warpOutput;
    ComPtr<ID3D12Resource> depthCopy;
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvent = nullptr;
    uint64_t fenceNext = 0;
    uint32_t slotIdx = 0;
    uint32_t frameId = 0;
    std::array<FrameSlot, kFrameSlots> slots;

    // Generic depth tracking for the current frame.
    std::unordered_map<ID3D12Resource*, D3D12_RESOURCE_STATES> resourceStates;
    std::vector<DepthCandidate> frameDepthCandidates;
    uint32_t backbufferW = 0, backbufferH = 0;
    bool loggedNoDepth = false;
    bool loggedActive = false;
    uint64_t warpedFrames = 0;
};

AddonState g_state;

void logMsg(reshade::log::level lvl, const char* fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    reshade::log::message(lvl, buf);
}

std::wstring moduleDir(HMODULE mod)
{
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleFileNameW(mod, path, MAX_PATH)) return {};
    if (wchar_t* slash = std::wcsrchr(path, L'\\')) {
        *(slash + 1) = L'\0';
    }
    return path;
}

void loadSettingsLocked()
{
    if (g_state.iniPath.empty()) return;
    wchar_t buf[64] = {};
    auto readDouble = [&](const wchar_t* key, double fallback) {
        GetPrivateProfileStringW(L"OpenFramewarp", key, L"", buf, 64, g_state.iniPath.c_str());
        return buf[0] ? std::wcstod(buf, nullptr) : fallback;
    };
    auto readInt = [&](const wchar_t* key, int fallback) {
        return GetPrivateProfileIntW(L"OpenFramewarp", key, fallback, g_state.iniPath.c_str());
    };
    Settings& c = g_state.cfg;
    c.enabled = readInt(L"Enabled", 1) != 0;
    c.delayLocked = readInt(L"DelayLocked", 0) != 0;
    c.depthInverted = readInt(L"DepthInverted", 1) != 0;
    c.fovYDeg = std::clamp(readDouble(L"FovY", 70.0), 20.0, 140.0);
    c.degPerCount = std::clamp(readDouble(L"DegPerCount", 0.022), 0.0001, 2.0);
    c.delayMs = std::clamp(readDouble(L"DelayMs", 33.0), 0.0, 250.0);
    c.decayMs = std::clamp(readDouble(L"DecayMs", 45.0), 5.0, 500.0);
    c.holeFillMode = static_cast<uint32_t>(std::clamp(static_cast<int>(readInt(L"HoleFillMode", OPEN_REFLEX_HOLE_FILL_NEIGHBOR_INPAINT)), 0, 2));
}

void saveSettingsLocked()
{
    if (g_state.iniPath.empty()) return;
    const Settings& c = g_state.cfg;
    auto writeStr = [&](const wchar_t* key, const std::wstring& val) {
        WritePrivateProfileStringW(L"OpenFramewarp", key, val.c_str(), g_state.iniPath.c_str());
    };
    wchar_t num[64];
    writeStr(L"Enabled", c.enabled ? L"1" : L"0");
    writeStr(L"DelayLocked", c.delayLocked ? L"1" : L"0");
    writeStr(L"DepthInverted", c.depthInverted ? L"1" : L"0");
    std::swprintf(num, 64, L"%.2f", c.fovYDeg);
    writeStr(L"FovY", num);
    std::swprintf(num, 64, L"%.6f", c.degPerCount);
    writeStr(L"DegPerCount", num);
    std::swprintf(num, 64, L"%.1f", c.delayMs);
    writeStr(L"DelayMs", num);
    std::swprintf(num, 64, L"%.1f", c.decayMs);
    writeStr(L"DecayMs", num);
    std::swprintf(num, 64, L"%u", c.holeFillMode);
    writeStr(L"HoleFillMode", num);
}

void syncMouseSettingsLocked()
{
    g_state.mouse.setDegPerCount(g_state.cfg.degPerCount);
    g_state.mouse.setDelayLocked(g_state.cfg.delayLocked);
    g_state.mouse.setDelayMs(g_state.cfg.delayMs);
    g_state.mouse.setDecayMs(g_state.cfg.decayMs);
}

bool ensureProviderLoadedLocked()
{
    ProviderApi& a = g_state.api;
    if (a.tried) return a.loaded();
    a.tried = true;

    const std::wstring dllPath = g_state.addonDir + L"open_latewarp_provider.dll";
    HMODULE dll = LoadLibraryExW(dllPath.c_str(), nullptr,
                                 LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) {
        logMsg(reshade::log::level::error,
               "Open Framewarp: failed to load open_latewarp_provider.dll (err=%lu). Place it next to open_framewarp.addon64.",
               GetLastError());
        return false;
    }

    auto fnVer = reinterpret_cast<decltype(a.getVersion)>(GetProcAddress(dll, "OpenReflex_Latewarp_GetVersion"));
    auto fnCreate = reinterpret_cast<decltype(a.create)>(GetProcAddress(dll, "OpenReflex_Latewarp_Create"));
    auto fnEval = reinterpret_cast<decltype(a.evalFenced)>(GetProcAddress(dll, "OpenReflex_Latewarp_EvaluateFenced"));
    auto fnRetire = reinterpret_cast<decltype(a.retire)>(GetProcAddress(dll, "OpenReflex_Latewarp_Retire"));
    auto fnDiscard = reinterpret_cast<decltype(a.discard)>(GetProcAddress(dll, "OpenReflex_Latewarp_Discard"));
    auto fnDestroy = reinterpret_cast<decltype(a.destroy)>(GetProcAddress(dll, "OpenReflex_Latewarp_Destroy"));
    auto fnErr = reinterpret_cast<decltype(a.getLastError)>(GetProcAddress(dll, "OpenReflex_Latewarp_GetLastError"));

    if (!fnVer || !fnCreate || !fnEval || !fnRetire || !fnDiscard || !fnDestroy ||
        fnVer() != OPEN_REFLEX_PROVIDER_ABI_VERSION) {
        logMsg(reshade::log::level::error,
               "Open Framewarp: open_latewarp_provider.dll ABI mismatch (need v%u).",
               OPEN_REFLEX_PROVIDER_ABI_VERSION);
        FreeLibrary(dll);
        return false;
    }

    a.dll = dll;
    a.getVersion = fnVer;
    a.create = fnCreate;
    a.evalFenced = fnEval;
    a.retire = fnRetire;
    a.discard = fnDiscard;
    a.destroy = fnDestroy;
    a.getLastError = fnErr;
    logMsg(reshade::log::level::info,
           "Open Framewarp: loaded open_latewarp_provider.dll (ABI v%u, zero NVIDIA DLLs, DLSS-free).",
           OPEN_REFLEX_PROVIDER_ABI_VERSION);
    return true;
}

D3D12_RESOURCE_STATES toD3D12State(reshade::api::resource_usage u)
{
    if (u == reshade::api::resource_usage::present) return D3D12_RESOURCE_STATE_PRESENT;
    D3D12_RESOURCE_STATES s = D3D12_RESOURCE_STATE_COMMON;
    const uint32_t bits = static_cast<uint32_t>(u);
    if (bits & static_cast<uint32_t>(reshade::api::resource_usage::depth_stencil_write))
        s |= D3D12_RESOURCE_STATE_DEPTH_WRITE;
    else if (bits & static_cast<uint32_t>(reshade::api::resource_usage::depth_stencil_read))
        s |= D3D12_RESOURCE_STATE_DEPTH_READ;
    if (bits & static_cast<uint32_t>(reshade::api::resource_usage::render_target))
        s |= D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (bits & static_cast<uint32_t>(reshade::api::resource_usage::unordered_access))
        s |= D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (bits & static_cast<uint32_t>(reshade::api::resource_usage::shader_resource_non_pixel))
        s |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (bits & static_cast<uint32_t>(reshade::api::resource_usage::shader_resource_pixel))
        s |= D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (bits & static_cast<uint32_t>(reshade::api::resource_usage::copy_source))
        s |= D3D12_RESOURCE_STATE_COPY_SOURCE;
    if (bits & static_cast<uint32_t>(reshade::api::resource_usage::copy_dest))
        s |= D3D12_RESOURCE_STATE_COPY_DEST;
    return s;
}

bool isSupportedBackbufferFormat(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return true;
    default:
        return false;
    }
}

bool isSupportedDepthFormat(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        return true;
    default:
        return false;
    }
}

D3D12_RESOURCE_BARRIER makeBarrier(ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

bool waitFenceLocked(uint64_t target)
{
    if (!g_state.fence || target == 0) return true;
    const uint64_t done = g_state.fence->GetCompletedValue();
    if (done == UINT64_MAX) return false;
    if (done >= target) return true;
    if (g_state.fenceEvent && SUCCEEDED(g_state.fence->SetEventOnCompletion(target, g_state.fenceEvent))) {
        return WaitForSingleObject(g_state.fenceEvent, 2000) == WAIT_OBJECT_0;
    }
    return false;
}

void releasePipelineResourcesLocked()
{
    waitFenceLocked(g_state.fenceNext);
    for (auto& s : g_state.slots) {
        if (s.token.valid && g_state.handle && g_state.api.retire) {
            g_state.api.retire(g_state.handle, &s.token);
        }
        s.token = {};
        s.fenceValue = 0;
        s.heldDepth.Reset();
        s.cmdList.Reset();
        s.allocator.Reset();
    }
    if (g_state.handle && g_state.api.destroy) {
        g_state.api.destroy(g_state.handle);
        g_state.handle = nullptr;
    }
    g_state.hudlessCopy.Reset();
    g_state.warpOutput.Reset();
    g_state.depthCopy.Reset();
    g_state.maxW = g_state.maxH = 0;
    g_state.activeFmt = DXGI_FORMAT_UNKNOWN;
    g_state.depthCopyFmt = DXGI_FORMAT_UNKNOWN;
    g_state.depthCopyW = g_state.depthCopyH = 0;
}

bool ensureResourcesLocked(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt)
{
    if (g_state.handle && g_state.maxW == w && g_state.maxH == h && g_state.activeFmt == fmt &&
        g_state.fence && g_state.hudlessCopy && g_state.warpOutput) {
        return true;
    }
    releasePipelineResourcesLocked();
    g_state.device = dev;

    if (!g_state.fence) {
        if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_state.fence)))) {
            return false;
        }
        g_state.fenceNext = 0;
    }
    if (!g_state.fenceEvent) {
        g_state.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    for (auto& s : g_state.slots) {
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator))) ||
            FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocator.Get(), nullptr, IID_PPV_ARGS(&s.cmdList)))) {
            return false;
        }
        s.cmdList->Close();
    }

    auto makeTex = [&](DXGI_FORMAT texFmt, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = texFmt;
        rd.SampleDesc = {1, 0};
        rd.Flags = flags;
        ComPtr<ID3D12Resource> res;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&res)))) {
            return ComPtr<ID3D12Resource>{};
        }
        return res;
    };

    g_state.hudlessCopy = makeTex(fmt, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g_state.warpOutput = makeTex(fmt, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!g_state.hudlessCopy || !g_state.warpOutput) return false;

    OpenReflexLatewarpCreateDesc cd{dev, w, h};
    OpenReflexLatewarpHandle hnd = nullptr;
    const int32_t rc = g_state.api.create(&cd, &hnd);
    if (rc != 0 || !hnd) {
        const char* err = g_state.api.getLastError ? g_state.api.getLastError(hnd) : "create failed";
        logMsg(reshade::log::level::error, "Open Framewarp: provider Create(%ux%u) failed (%d): %s", w, h, int(rc), err);
        return false;
    }
    g_state.handle = hnd;
    g_state.maxW = w;
    g_state.maxH = h;
    g_state.activeFmt = fmt;
    logMsg(reshade::log::level::info, "Open Framewarp: initialized %ux%u (fmt=%u) — hotkeys: F7 Z-flip | F8 on/off | F9 360-cal | F10 mode | [ ] FOV | - = delay/decay",
           w, h, unsigned(fmt));
    return true;
}

bool ensureDepthCopyLocked(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt)
{
    if (g_state.depthCopy && g_state.depthCopyW == w && g_state.depthCopyH == h && g_state.depthCopyFmt == fmt) {
        return true;
    }
    waitFenceLocked(g_state.fenceNext);
    g_state.depthCopy.Reset();
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = fmt;
    rd.SampleDesc = {1, 0};
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                            nullptr, IID_PPV_ARGS(&g_state.depthCopy)))) {
        return false;
    }
    g_state.depthCopyW = w;
    g_state.depthCopyH = h;
    g_state.depthCopyFmt = fmt;
    return true;
}

bool isCursorVisible()
{
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    return GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) != 0;
}

bool keyJustPressed(int vk)
{
    const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    const bool fire = down && !g_state.prevKey[vk & 0xFF];
    g_state.prevKey[vk & 0xFF] = down;
    return fire;
}

void pollHotkeysLocked()
{
    bool changed = false;
    if (keyJustPressed(VK_F8)) {
        g_state.cfg.enabled = !g_state.cfg.enabled;
        changed = true;
        logMsg(reshade::log::level::info, "Open Framewarp: warp %s", g_state.cfg.enabled ? "ON" : "OFF");
    }
    if (keyJustPressed(VK_F7)) {
        g_state.cfg.depthInverted = !g_state.cfg.depthInverted;
        changed = true;
        logMsg(reshade::log::level::info, "Open Framewarp: depthInverted=%s", g_state.cfg.depthInverted ? "RevZ" : "StdZ");
    }
    if (keyJustPressed(VK_F10)) {
        g_state.cfg.delayLocked = !g_state.cfg.delayLocked;
        changed = true;
        logMsg(reshade::log::level::info, "Open Framewarp: mode=%s", g_state.cfg.delayLocked ? "delay-locked" : "leaky");
    }
    if (keyJustPressed(VK_F9)) {
        const double now = rot_overlay::MouseTracker::nowSeconds();
        if (!g_state.calibrating) {
            g_state.calibrating = true;
            g_state.calStartTime = now;
            logMsg(reshade::log::level::info, "Open Framewarp: 360-deg calibration started — turn exactly 360 deg and press F9 again");
        } else {
            g_state.calibrating = false;
            const auto d = g_state.mouse.queryDeltaBetween(g_state.calStartTime, now);
            const double turnedDeg = std::fabs(d.yawRad) * (180.0 / kPi);
            const double counts = turnedDeg / std::max(1e-6, g_state.cfg.degPerCount);
            if (counts >= 200.0) {
                g_state.cfg.degPerCount = std::clamp(360.0 / counts, 0.0001, 2.0);
                changed = true;
                logMsg(reshade::log::level::info, "Open Framewarp: calibrated degPerCount=%.6f (counts=%.0f)",
                       g_state.cfg.degPerCount, counts);
            } else {
                logMsg(reshade::log::level::warning, "Open Framewarp: calibration aborted (too few mouse counts: %.0f)", counts);
            }
        }
    }
    if (keyJustPressed(VK_OEM_4)) {
        g_state.cfg.fovYDeg = std::max(20.0, g_state.cfg.fovYDeg - 5.0);
        changed = true;
        logMsg(reshade::log::level::info, "Open Framewarp: FOV=%.1f", g_state.cfg.fovYDeg);
    }
    if (keyJustPressed(VK_OEM_6)) {
        g_state.cfg.fovYDeg = std::min(140.0, g_state.cfg.fovYDeg + 5.0);
        changed = true;
        logMsg(reshade::log::level::info, "Open Framewarp: FOV=%.1f", g_state.cfg.fovYDeg);
    }
    if (keyJustPressed(VK_OEM_MINUS)) {
        if (g_state.cfg.delayLocked) {
            g_state.cfg.delayMs = std::max(0.0, g_state.cfg.delayMs - 5.0);
            logMsg(reshade::log::level::info, "Open Framewarp: delayMs=%.1f", g_state.cfg.delayMs);
        } else {
            g_state.cfg.decayMs = std::max(5.0, g_state.cfg.decayMs - 5.0);
            logMsg(reshade::log::level::info, "Open Framewarp: decayMs=%.1f", g_state.cfg.decayMs);
        }
        changed = true;
    }
    if (keyJustPressed(VK_OEM_PLUS)) {
        if (g_state.cfg.delayLocked) {
            g_state.cfg.delayMs = std::min(250.0, g_state.cfg.delayMs + 5.0);
            logMsg(reshade::log::level::info, "Open Framewarp: delayMs=%.1f", g_state.cfg.delayMs);
        } else {
            g_state.cfg.decayMs = std::min(500.0, g_state.cfg.decayMs + 5.0);
            logMsg(reshade::log::level::info, "Open Framewarp: decayMs=%.1f", g_state.cfg.decayMs);
        }
        changed = true;
    }
    if (changed) {
        syncMouseSettingsLocked();
        saveSettingsLocked();
    }
}

open_reflex::Mat4 buildPerspectiveLH(double fovYDeg, double aspect, double zNear, double zFar, bool reversedZ)
{
    const double f = 1.0 / std::tan(fovYDeg * (kPi / 180.0) * 0.5);
    open_reflex::Mat4 m{};
    m.m.fill(0.0f);
    m.at(0, 0) = static_cast<float>(f / aspect);
    m.at(1, 1) = static_cast<float>(f);
    m.at(2, 3) = 1.0f;
    if (reversedZ) {
        // Infinite reversed-Z: zNear -> 1, inf -> 0.
        m.at(3, 2) = static_cast<float>(zNear);
    } else {
        m.at(2, 2) = static_cast<float>(zFar / (zFar - zNear));
        m.at(3, 2) = static_cast<float>((-zNear * zFar) / (zFar - zNear));
    }
    return m;
}

void onBarrier(reshade::api::command_list* cmdList, uint32_t count,
               const reshade::api::resource* resources,
               const reshade::api::resource_usage*,
               const reshade::api::resource_usage* newStates)
{
    if (!cmdList || cmdList->get_device()->get_api() != reshade::api::device_api::d3d12) return;
    std::lock_guard<std::mutex> lk(g_state.mu);
    for (uint32_t i = 0; i < count; ++i) {
        auto* res = reinterpret_cast<ID3D12Resource*>(resources[i].handle);
        if (!res) continue;
        g_state.resourceStates[res] = toD3D12State(newStates[i]);
    }
}

void onDestroyResource(reshade::api::device* dev, reshade::api::resource res)
{
    if (!dev || dev->get_api() != reshade::api::device_api::d3d12) return;
    auto* native = reinterpret_cast<ID3D12Resource*>(res.handle);
    if (!native) return;
    std::lock_guard<std::mutex> lk(g_state.mu);
    g_state.resourceStates.erase(native);
    g_state.frameDepthCandidates.erase(
        std::remove_if(g_state.frameDepthCandidates.begin(), g_state.frameDepthCandidates.end(),
                       [&](const DepthCandidate& c) { return c.resource == native; }),
        g_state.frameDepthCandidates.end());
}

void onBindRenderTargets(reshade::api::command_list* cmdList, uint32_t,
                         const reshade::api::resource_view*, reshade::api::resource_view dsv)
{
    if (!cmdList || dsv.handle == 0) return;
    reshade::api::device* dev = cmdList->get_device();
    if (!dev || dev->get_api() != reshade::api::device_api::d3d12) return;
    const reshade::api::resource res = dev->get_resource_from_view(dsv);
    if (res.handle == 0) return;
    auto* native = reinterpret_cast<ID3D12Resource*>(res.handle);
    const D3D12_RESOURCE_DESC rd = native->GetDesc();
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count > 1 || rd.DepthOrArraySize != 1) return;
    if (rd.Width < 256 || rd.Height < 256 || !isSupportedDepthFormat(rd.Format)) return;

    std::lock_guard<std::mutex> lk(g_state.mu);
    const uint32_t bw = g_state.backbufferW;
    const uint32_t bh = g_state.backbufferH;
    if (bw == 0 || bh == 0) return;
    const double targetAspect = static_cast<double>(bw) / static_cast<double>(bh);
    const double aspect = static_cast<double>(rd.Width) / static_cast<double>(rd.Height);
    if (std::fabs(aspect - targetAspect) > 0.12) return; // Ignore square shadow maps / cubemap faces.

    uint64_t score = rd.Width * rd.Height;
    if (rd.Width == bw && rd.Height == bh) score += 100000000ull; // Strongly prefer exact full-res match.

    for (auto& c : g_state.frameDepthCandidates) {
        if (c.resource == native) {
            c.score = std::max(c.score, score);
            return;
        }
    }
    if (g_state.frameDepthCandidates.size() < 16) {
        g_state.frameDepthCandidates.push_back(DepthCandidate{native, static_cast<uint32_t>(rd.Width), rd.Height, rd.Format, score});
    }
}

void onPresent(reshade::api::command_queue* queue, reshade::api::swapchain* swapchain,
               const reshade::api::rect*, const reshade::api::rect*, uint32_t, const reshade::api::rect*)
{
    if (!queue || !swapchain) return;
    reshade::api::device* devApi = swapchain->get_device();
    if (!devApi || devApi->get_api() != reshade::api::device_api::d3d12) return;

    auto* nativeDev = reinterpret_cast<ID3D12Device*>(devApi->get_native());
    auto* nativeQueue = reinterpret_cast<ID3D12CommandQueue*>(queue->get_native());
    auto* backbuffer = reinterpret_cast<ID3D12Resource*>(swapchain->get_current_back_buffer().handle);
    if (!nativeDev || !nativeQueue || !backbuffer) return;

    const D3D12_RESOURCE_DESC bbDesc = backbuffer->GetDesc();
    const uint32_t w = static_cast<uint32_t>(bbDesc.Width);
    const uint32_t h = bbDesc.Height;
    if (w < 64 || h < 64 || !isSupportedBackbufferFormat(bbDesc.Format)) return;

    std::lock_guard<std::mutex> lk(g_state.mu);
    g_state.backbufferW = w;
    g_state.backbufferH = h;

    // Pick best depth buffer seen this frame and clear candidate list for next frame.
    DepthCandidate bestDepth{};
    for (const auto& c : g_state.frameDepthCandidates) {
        if (c.score > bestDepth.score) bestDepth = c;
    }
    g_state.frameDepthCandidates.clear();

    pollHotkeysLocked();
    if (!g_state.cfg.enabled || isCursorVisible()) return;
    if (!ensureProviderLoadedLocked()) return;
    if (!g_state.mouseStarted) {
        syncMouseSettingsLocked();
        g_state.mouseStarted = g_state.mouse.start();
    }
    if (!bestDepth.resource) {
        if (!g_state.loggedNoDepth) {
            g_state.loggedNoDepth = true;
            logMsg(reshade::log::level::warning, "Open Framewarp: no matching aspect-ratio DSV captured yet; waiting for game depth pass.");
        }
        return;
    }
    g_state.loggedNoDepth = false;

    const rot_overlay::AngleDelta delta = g_state.mouse.sampleWarpDelta();
    if (std::fabs(delta.yawRad) < 1e-6 && std::fabs(delta.pitchRad) < 1e-6) return;

    if (!ensureResourcesLocked(nativeDev, w, h, bbDesc.Format)) return;
    if (!ensureDepthCopyLocked(nativeDev, bestDepth.width, bestDepth.height, bestDepth.format)) return;

    // Acquire ring slot and retire any completed GPU token before recording.
    FrameSlot& slot = g_state.slots[g_state.slotIdx];
    if (!waitFenceLocked(slot.fenceValue)) return;
    if (slot.token.valid) {
        g_state.api.retire(g_state.handle, &slot.token);
        slot.token = {};
    }
    slot.heldDepth = bestDepth.resource; // Keep ref alive until GPU completes this slot.
    g_state.slotIdx = (g_state.slotIdx + 1u) % kFrameSlots;

    if (FAILED(slot.allocator->Reset()) || FAILED(slot.cmdList->Reset(slot.allocator.Get(), nullptr))) {
        return;
    }
    ID3D12GraphicsCommandList* cmd = slot.cmdList.Get();

    // 1. Copy backbuffer -> hudlessCopy & game depth -> depthCopy.
    D3D12_RESOURCE_STATES depthState = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    if (auto it = g_state.resourceStates.find(bestDepth.resource); it != g_state.resourceStates.end()) {
        depthState = it->second;
    }

    std::vector<D3D12_RESOURCE_BARRIER> pre;
    pre.push_back(makeBarrier(backbuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE));
    pre.push_back(makeBarrier(g_state.hudlessCopy.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST));
    if (depthState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        pre.push_back(makeBarrier(bestDepth.resource, depthState, D3D12_RESOURCE_STATE_COPY_SOURCE));
    }
    pre.push_back(makeBarrier(g_state.depthCopy.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST));
    cmd->ResourceBarrier(static_cast<UINT>(pre.size()), pre.data());

    cmd->CopyResource(g_state.hudlessCopy.Get(), backbuffer);
    cmd->CopyResource(g_state.depthCopy.Get(), bestDepth.resource);

    std::vector<D3D12_RESOURCE_BARRIER> mid;
    mid.push_back(makeBarrier(g_state.hudlessCopy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
    mid.push_back(makeBarrier(g_state.depthCopy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
    if (depthState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        mid.push_back(makeBarrier(bestDepth.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, depthState));
    }
    cmd->ResourceBarrier(static_cast<UINT>(mid.size()), mid.data());

    // 2. Build pure-rotation target/rendered cameras using MouseTracker's verified sign convention.
    const double aspect = static_cast<double>(w) / static_cast<double>(h);
    const open_reflex::Mat4 proj = buildPerspectiveLH(g_state.cfg.fovYDeg, aspect, 0.1, 200.0, g_state.cfg.depthInverted);
    const rot_overlay::RotMatrix3x3 r = rot_overlay::buildRotationMatrix(delta.yawRad, delta.pitchRad);
    open_reflex::Mat4 targetW2V = open_reflex::Mat4::identity();
    open_reflex::Mat4 renderedW2V = open_reflex::Mat4::identity();
    renderedW2V.at(0, 0) = r.row0[0]; renderedW2V.at(0, 1) = r.row0[1]; renderedW2V.at(0, 2) = r.row0[2];
    renderedW2V.at(1, 0) = r.row1[0]; renderedW2V.at(1, 1) = r.row1[1]; renderedW2V.at(1, 2) = r.row1[2];
    renderedW2V.at(2, 0) = r.row2[0]; renderedW2V.at(2, 1) = r.row2[1]; renderedW2V.at(2, 2) = r.row2[2];

    OpenReflexLatewarpEvalDesc ed{};
    ed.structSize = sizeof(ed);
    ed.width = w;
    ed.height = h;
    ed.depthWidth = bestDepth.width;
    ed.depthHeight = bestDepth.height;
    ed.hudless = g_state.hudlessCopy.Get();
    ed.depth = g_state.depthCopy.Get();
    ed.output = g_state.warpOutput.Get();
    ed.targetWorldToView = targetW2V.m.data();
    ed.targetViewToClip = proj.m.data();
    ed.renderedWorldToView = renderedW2V.m.data();
    ed.renderedViewToClip = proj.m.data();
    ed.depthInverted = g_state.cfg.depthInverted ? 1u : 0u;
    ed.holeFillMode = g_state.cfg.holeFillMode;
    ed.frameId = ++g_state.frameId;
    ed.hdrOutput = (bbDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 1u : 0u;

    const int32_t rc = g_state.api.evalFenced(g_state.handle, cmd, &ed, &slot.token);
    if (rc != 0 || !slot.token.valid) {
        const char* err = g_state.api.getLastError ? g_state.api.getLastError(g_state.handle) : "eval failed";
        logMsg(reshade::log::level::warning, "Open Framewarp: eval failed (%d): %s", int(rc), err);
        slot.token = {};
        D3D12_RESOURCE_BARRIER restoreBb = makeBarrier(backbuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
        cmd->ResourceBarrier(1, &restoreBb);
        if (SUCCEEDED(cmd->Close())) {
            ID3D12CommandList* l[] = {cmd};
            queue->flush_immediate_command_list();
            nativeQueue->ExecuteCommandLists(1, l);
            slot.fenceValue = ++g_state.fenceNext;
            nativeQueue->Signal(g_state.fence.Get(), slot.fenceValue);
        }
        return;
    }

    // 3. Copy warpOutput -> backbuffer and restore states.
    D3D12_RESOURCE_BARRIER postIn[2] = {
        makeBarrier(g_state.warpOutput.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
        makeBarrier(backbuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST)
    };
    cmd->ResourceBarrier(2, postIn);
    cmd->CopyResource(backbuffer, g_state.warpOutput.Get());
    D3D12_RESOURCE_BARRIER postOut[2] = {
        makeBarrier(g_state.warpOutput.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        makeBarrier(backbuffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT)
    };
    cmd->ResourceBarrier(2, postOut);

    if (FAILED(cmd->Close())) {
        g_state.api.discard(g_state.handle, &slot.token);
        slot.token = {};
        slot.heldDepth.Reset();
        return;
    }

    queue->flush_immediate_command_list();
    ID3D12CommandList* lists[] = {cmd};
    nativeQueue->ExecuteCommandLists(1, lists);
    slot.fenceValue = ++g_state.fenceNext;
    nativeQueue->Signal(g_state.fence.Get(), slot.fenceValue);
    ++g_state.warpedFrames;
    if (!g_state.loggedActive) {
        g_state.loggedActive = true;
        logMsg(reshade::log::level::info, "Open Framewarp: ACTIVE — warping %ux%u with %ux%u depth (fmt=%u, DLSS-free).",
               w, h, bestDepth.width, bestDepth.height, unsigned(bestDepth.format));
    }
}

void onDestroySwapchain(reshade::api::swapchain* swapchain, bool)
{
    if (!swapchain) return;
    std::lock_guard<std::mutex> lk(g_state.mu);
    releasePipelineResourcesLocked();
    g_state.backbufferW = g_state.backbufferH = 0;
}

void onDestroyDevice(reshade::api::device* dev)
{
    if (!dev || dev->get_api() != reshade::api::device_api::d3d12) return;
    std::lock_guard<std::mutex> lk(g_state.mu);
    if (g_state.device == reinterpret_cast<ID3D12Device*>(dev->get_native())) {
        releasePipelineResourcesLocked();
        g_state.fence.Reset();
        if (g_state.fenceEvent) {
            CloseHandle(g_state.fenceEvent);
            g_state.fenceEvent = nullptr;
        }
        g_state.device = nullptr;
        g_state.resourceStates.clear();
        g_state.frameDepthCandidates.clear();
    }
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID)
{
    switch (reason) {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls(hModule);
        if (!reshade::register_addon(hModule)) return FALSE;
        g_state.selfModule = hModule;
        g_state.addonDir = moduleDir(hModule);
        g_state.iniPath = g_state.addonDir + L"open_framewarp.ini";
        loadSettingsLocked();
        reshade::register_event<reshade::addon_event::barrier>(onBarrier);
        reshade::register_event<reshade::addon_event::destroy_resource>(onDestroyResource);
        reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(onBindRenderTargets);
        reshade::register_event<reshade::addon_event::present>(onPresent);
        reshade::register_event<reshade::addon_event::destroy_swapchain>(onDestroySwapchain);
        reshade::register_event<reshade::addon_event::destroy_device>(onDestroyDevice);
        break;
    case DLL_PROCESS_DETACH:
        reshade::unregister_addon(hModule);
        g_state.mouse.stop();
        if (g_state.handle && g_state.api.destroy) {
            g_state.api.destroy(g_state.handle);
            g_state.handle = nullptr;
        }
        if (g_state.fenceEvent) {
            CloseHandle(g_state.fenceEvent);
            g_state.fenceEvent = nullptr;
        }
        if (g_state.api.dll) {
            FreeLibrary(g_state.api.dll);
            g_state.api.dll = nullptr;
        }
        break;
    }
    return TRUE;
}
