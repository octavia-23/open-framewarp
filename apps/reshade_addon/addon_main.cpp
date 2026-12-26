// Open Framewarp ReShade add-on for single-player DX12 games.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <reshade.hpp>
#include "generic_depth_state.hpp"
#include "input_observer.hpp"
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "rot_warp_vs_dxil.h"
#include "rot_warp_ps_dxil.h"
#include "rotation_guard.hpp"
#include "control_warp_ps_dxil.h"
#ifdef OPEN_REFLEX_HAS_GENERIC_DEPTH_WARP
#include "generic_depth_warp_ps_dxil.h"
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <mutex>
#include <string>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

using Microsoft::WRL::ComPtr;

extern "C" __declspec(dllexport) const char* NAME = "Open Framewarp (DLSS-free)";
extern "C" __declspec(dllexport) const char* DESCRIPTION =
    "Vendor-neutral, DLSS-free, zero-NVIDIA-DLL DX12 rotation reprojection using raw mouse input.";

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr uint32_t kFrameSlots = 4;

struct Settings {
    bool enabled = true;
    bool delayLocked = false;
    bool genericDepthCapture = false;
    double fovYDeg = 70.0;
    double degPerCount = 0.022;
    double delayMs = 33.0;
    double decayMs = 45.0;
};

constexpr uint32_t kFlagDepthRevZ = 8u;
constexpr uint32_t kFlagDepthStdZ = 16u;

// Matches RotWarpCB in rot_warp_gfx.hlsl and generic_depth_warp.hlsl.
struct WarpConstants {
    rot_overlay::RotMatrix3x3 rotation;
    uint32_t width, height;
    float invWidth, invHeight;
    float tanHalfFovX, tanHalfFovY;
    float overscan = rot_overlay::kWarpGuardZoom;
    float crosshairRadius = 0.0f;
    uint32_t flags = 0;
    uint32_t hudBottomPx = 0;
    float pad[2]{};
};
static_assert(sizeof(WarpConstants) == 96);

struct __declspec(uuid("5187615f-1072-4b1d-b274-c7db65f66638")) ControlCommands {
    reshade::api::resource target{};
    reshade::api::resource scene{};
    reshade::api::resource presented{};
    reshade::api::resource_usage sceneUsage = reshade::api::resource_usage::undefined;
    bool scenePipeline = false;
    bool hudPipeline = false;
    bool outputPipeline = false;
    bool capturedScene = false;
    bool nativeRenderPass = false;
};

struct __declspec(uuid("b9d64a17-2f85-4c31-9e12-71a43f8e0c21")) DepthCommands {
    struct CachedStats {
        uint32_t width = 0;
        uint32_t height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        uint32_t draws = 0;
        uint64_t vertices = 0;
    };
    reshade::api::resource dsv{};
    uint32_t dsvWidth = 0;
    uint32_t dsvHeight = 0;
    DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
    bool dsvUsable = false;
    bool nativeRenderPass = false;
    std::unordered_map<uint64_t, CachedStats> stats;
};

struct GenericDepthState {
    std::unordered_map<uint64_t, framewarp::depth::Candidate> candidates;
    reshade::api::resource selected{};
    uint32_t selectedWidth = 0;
    uint32_t selectedHeight = 0;
    DXGI_FORMAT selectedFormat = DXGI_FORMAT_UNKNOWN;
    framewarp::depth::Polarity selectedPolarity = framewarp::depth::Polarity::Unknown;
    bool copiedThisFrame = false;
    bool loggedSelection = false;
    bool loggedFallback = false;
    uint64_t copiedFrames = 0;
};

// This fingerprint identifies the final scene-only draw in the tested Control DX12 renderer.
constexpr uint64_t kControlSceneShader = 0x9011483f687e9bcaull;
std::shared_mutex controlPipelineMutex;
constexpr uint64_t kControlOutputShader = 0x289654cdaa0817dfull;
constexpr uint64_t kControlCoherentShader = 0xcba7b945db474c1full;
constexpr uint64_t kControlCrosshairShader = 0x4fe6b6acbc5a9a4dull;
std::unordered_set<uint64_t> controlScenePipelines;
std::unordered_set<uint64_t> controlOutputPipelines;
std::unordered_set<uint64_t> controlHudPipelines;


struct FrameSlot {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> commands;
    uint64_t fenceValue = 0;
};

struct Pipeline {
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Resource> source;
    ComPtr<ID3D12Resource> controlScene;
    ComPtr<ID3D12Resource> controlHud;
    ComPtr<ID3D12Resource> depthCopy;
    ComPtr<ID3D12DescriptorHeap> depthSrv;
    DXGI_FORMAT depthFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t depthWidth = 0;
    uint32_t depthHeight = 0;

    ComPtr<ID3D12DescriptorHeap> srv;
    ComPtr<ID3D12DescriptorHeap> rtvs;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12PipelineState> depthPso;
    ComPtr<ID3D12DescriptorHeap> depthWarpSrv;
    ComPtr<ID3D12Fence> fence;
    std::array<FrameSlot, kFrameSlots> slots;
    uint64_t lastSubmitted = 0;
    bool signalFailed = false;
    bool depthFrameCopied = false;
};

// Lock hierarchy (strictly acquire top-to-bottom):
//   1. presentMutex
//   2. mu
//   3. inputMutex
//   4. controlPipelineMutex (leaf lock)
struct AddonState {
    std::wstring iniPath;

    // Serialize Present and teardown while allowing command-list callbacks to record.
    std::mutex presentMutex;
    std::mutex mu;
    Settings cfg;

    // The observer queues input without retaining pointers into this module.
    // NEVER call RegisterRawInputDevices() inside an in-process DLL — it is per-process
    // and would override the game's own mouse registration!
    std::mutex inputMutex;
    rot_overlay::MouseTracker mouse;
    bool resetMouseOnResume = false;
    HWND hookedHwnd = nullptr;
    bool loggedFirstRawInput = false;
    uint64_t presentFramesNoMouse = 0;
    bool loggedNoMouseWarn = false;

    // Key edge tracking + F9 360-degree sensitivity calibration.
    bool prevKey[256] = {};
    bool toggleWarp = false;
    bool rawF8Down = false;
    double lastF8Press = -1.0;
    bool calibrating = false;
    double calStartTime = 0.0;

    reshade::api::swapchain* activeSwapchain = nullptr;
    reshade::api::device* activeDevice = nullptr;
    reshade::api::command_queue* activeQueue = nullptr;
    Pipeline pipeline;
    bool control = false;
    bool controlReady = false;
    reshade::api::command_queue* controlQueue = nullptr;
    reshade::api::resource controlCapturedBackbuffer{};
    uint32_t missedControlFrames = 0;
    uint32_t appliedControlFrames = 0;
    bool loggedActive = false;

    // Opt-in generic depth detection/capture plumbing (non-Control DX12 only).
    bool genericDepthEnabled = false;
    bool depthReady = false;
    reshade::api::command_queue* depthQueue = nullptr;
    GenericDepthState genericDepth;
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
    const DWORD len = GetModuleFileNameW(mod, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return {};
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
        wchar_t* end = nullptr;
        const double value = std::wcstod(buf, &end);
        return end != buf && std::isfinite(value) ? value : fallback;
    };
    auto readInt = [&](const wchar_t* key, int fallback) {
        return GetPrivateProfileIntW(L"OpenFramewarp", key, fallback, g_state.iniPath.c_str());
    };
    Settings& c = g_state.cfg;
    c.enabled = readInt(L"Enabled", 1) != 0;
    c.delayLocked = readInt(L"DelayLocked", 0) != 0;
    c.genericDepthCapture = readInt(L"GenericDepthCapture", 0) != 0;
    c.fovYDeg = std::clamp(readDouble(L"FovY", 70.0), 20.0, 140.0);
    c.degPerCount = std::clamp(readDouble(L"DegPerCount", 0.022), 0.0001, 2.0);
    c.delayMs = std::clamp(readDouble(L"DelayMs", 33.0), 0.0, 250.0);
    c.decayMs = std::clamp(readDouble(L"DecayMs", 45.0), 5.0, 500.0);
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
    if (c.genericDepthCapture) {
        writeStr(L"GenericDepthCapture", L"1");
    }
    std::swprintf(num, 64, L"%.2f", c.fovYDeg);
    writeStr(L"FovY", num);
    std::swprintf(num, 64, L"%.6f", c.degPerCount);
    writeStr(L"DegPerCount", num);
    std::swprintf(num, 64, L"%.1f", c.delayMs);
    writeStr(L"DelayMs", num);
    std::swprintf(num, 64, L"%.1f", c.decayMs);
    writeStr(L"DecayMs", num);
}

void queueF8Locked()
{
    // The same press can appear in raw input, window messages, and key polling.
    const double now = rot_overlay::MouseTracker::nowSeconds();
    if (now - g_state.lastF8Press < 0.075) return;
    g_state.lastF8Press = now;
    g_state.toggleWarp = !g_state.toggleWarp;
}

void drainInput()
{
    using framewarp::InputReport;
    InputReport reports[128];
    for (unsigned batch = 0; batch < 32; ++batch) {
        const auto count = framewarp::drain(reports, 128);
        for (unsigned i = 0; i < count; ++i) {
            const auto& report = reports[i];
            switch (report.kind) {
            case InputReport::motion:
                g_state.mouse.injectSample(report.seconds, report.dx, report.dy);
                break;
            case InputReport::f8Down:
                if (!g_state.rawF8Down) queueF8Locked();
                g_state.rawF8Down = true;
                break;
            case InputReport::f8Up:
                g_state.rawF8Down = false;
                break;
            case InputReport::destroyed:
                g_state.hookedHwnd = nullptr;
                [[fallthrough]];
            case InputReport::focusLost:
                g_state.toggleWarp = false;
                g_state.rawF8Down = false;
                g_state.calibrating = false;
                g_state.resetMouseOnResume = true;
                break;
            }
        }
        if (count < 128) break;
    }
}

void detachInputLocked()
{
    framewarp::stopObserving();
    g_state.hookedHwnd = nullptr;
    g_state.rawF8Down = false;
    g_state.toggleWarp = false;
    g_state.calibrating = false;
    g_state.resetMouseOnResume = true;
}

void attachInputLocked(HWND hwnd)
{
    drainInput();
    if (g_state.hookedHwnd == hwnd && framewarp::observing(hwnd)) return;
    detachInputLocked();
    if (!framewarp::observe(hwnd)) {
        logMsg(reshade::log::level::warning, "Open Framewarp: could not observe input (error %lu).",
               GetLastError());
        return;
    }
    g_state.hookedHwnd = hwnd;
    logMsg(reshade::log::level::info, "Open Framewarp: attached passive raw mouse input.");
}

void syncMouseSettingsLocked()
{
    g_state.mouse.setDegPerCount(g_state.cfg.degPerCount);
    g_state.mouse.setDelayLocked(g_state.cfg.delayLocked);
    g_state.mouse.setDelayMs(g_state.cfg.delayMs);
    g_state.mouse.setDecayMs(g_state.cfg.decayMs);
}

bool isSupportedBackbufferFormat(DXGI_FORMAT format)
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return true;
    default:
        return false;
    }
}

DXGI_FORMAT depthTypelessFormat(DXGI_FORMAT fmt)
{
    return framewarp::depth::typelessFormat(fmt);
}

DXGI_FORMAT depthSrvFormat(DXGI_FORMAT fmt)
{
    return framewarp::depth::srvFormat(fmt);
}

bool toD3D12ReadState(reshade::api::resource_usage usage, D3D12_RESOURCE_STATES& out)
{
    using reshade::api::resource_usage;
    constexpr auto kAllowed =
        resource_usage::depth_stencil_read |
        resource_usage::shader_resource_pixel |
        resource_usage::shader_resource_non_pixel |
        resource_usage::copy_source;
    if (usage == resource_usage::undefined || (usage & ~kAllowed) != resource_usage::undefined)
        return false;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    if ((usage & resource_usage::depth_stencil_read) != resource_usage::undefined)
        state |= D3D12_RESOURCE_STATE_DEPTH_READ;
    if ((usage & resource_usage::shader_resource_pixel) != resource_usage::undefined)
        state |= D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if ((usage & resource_usage::shader_resource_non_pixel) != resource_usage::undefined)
        state |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if ((usage & resource_usage::copy_source) != resource_usage::undefined)
        state |= D3D12_RESOURCE_STATE_COPY_SOURCE;
    out = state;
    return state != D3D12_RESOURCE_STATE_COMMON;
}

D3D12_RESOURCE_BARRIER makeBarrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                   D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return barrier;
}

void releasePipelineLocked(std::unique_lock<std::mutex>& captureLock, bool skipQueueWait = false)
{
    auto* controlQueue = std::exchange(g_state.controlQueue, nullptr);
    auto* depthQueue = std::exchange(g_state.depthQueue, nullptr);
    g_state.controlReady = false;
    g_state.depthReady = false;
    g_state.controlCapturedBackbuffer = {};
    g_state.genericDepth.copiedThisFrame = false;
    Pipeline pipeline = std::exchange(g_state.pipeline, {});
    captureLock.unlock();
    if (!skipQueueWait) {
        if (controlQueue) {
            // A game list can contain layer copies even when no warp was presented.
            controlQueue->wait_idle();
        }
        if (depthQueue && depthQueue != controlQueue) {
            depthQueue->wait_idle();
        }
        if (pipeline.fence) {
            const uint64_t completed = pipeline.fence->GetCompletedValue();
            if (completed != UINT64_MAX && completed < pipeline.lastSubmitted) {
                pipeline.fence->SetEventOnCompletion(pipeline.lastSubmitted, nullptr);
            }
        }
    }
    pipeline = {};
    captureLock.lock();
}

bool createPipelineLocked(ID3D12Device* dev, ID3D12CommandQueue* queue, D3D12_RESOURCE_DESC backbuffer)
{
    Pipeline pipeline;
    pipeline.queue = queue;

    const UINT srvCount = 3u;
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, srvCount, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, sizeof(WarpConstants) / sizeof(uint32_t)};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &range};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> signature;
    if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, nullptr)) ||
        FAILED(dev->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(),
                                        IID_PPV_ARGS(&pipeline.root)))) return false;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = pipeline.root.Get();
    pso.VS = {g_rot_warp_vs_dxil, sizeof(g_rot_warp_vs_dxil)};
    pso.PS = g_state.control
        ? D3D12_SHADER_BYTECODE{g_control_warp_ps_dxil, sizeof(g_control_warp_ps_dxil)}
        : D3D12_SHADER_BYTECODE{g_rot_warp_ps_dxil, sizeof(g_rot_warp_ps_dxil)};
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = backbuffer.Format;
    pso.SampleDesc = {1, 0};
    if (FAILED(dev->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&pipeline.pso))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&pipeline.fence)))) return false;

#ifdef OPEN_REFLEX_HAS_GENERIC_DEPTH_WARP
    if (g_state.genericDepthEnabled && !g_state.control) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC depthPsoDesc = pso;
        depthPsoDesc.PS = {g_generic_depth_warp_ps_dxil, sizeof(g_generic_depth_warp_ps_dxil)};
        if (FAILED(dev->CreateGraphicsPipelineState(&depthPsoDesc, IID_PPV_ARGS(&pipeline.depthPso)))) {
            logMsg(reshade::log::level::warning,
                   "Open Framewarp: could not create generic depth warp PSO; falling back to rotation-only.");
            pipeline.depthPso.Reset();
        }
    }
#endif

    D3D12_DESCRIPTOR_HEAP_DESC srvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, srvCount,
                                       D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kFrameSlots,
                                       D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(dev->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&pipeline.srv))) ||
        FAILED(dev->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&pipeline.rtvs)))) return false;

    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    backbuffer.Alignment = 0;
    backbuffer.MipLevels = 1;
    backbuffer.DepthOrArraySize = 1;
    backbuffer.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (FAILED(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &backbuffer,
                                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                            IID_PPV_ARGS(&pipeline.source)))) return false;
    auto descriptor = pipeline.srv->GetCPUDescriptorHandleForHeapStart();
    dev->CreateShaderResourceView(pipeline.source.Get(), nullptr, descriptor);
    if (g_state.control) {
        backbuffer.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        if (FAILED(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &backbuffer,
                                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                IID_PPV_ARGS(&pipeline.controlScene))) ||
            FAILED(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &backbuffer,
                                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                IID_PPV_ARGS(&pipeline.controlHud)))) return false;
        const auto stride = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        descriptor.ptr += stride;
        dev->CreateShaderResourceView(pipeline.controlScene.Get(), nullptr, descriptor);
        descriptor.ptr += stride;
        dev->CreateShaderResourceView(pipeline.controlHud.Get(), nullptr, descriptor);
    } else {
        // Generic shader shares the overlay root layout but has no temporal history.
        for (UINT i = 1; i < srvCount; ++i) {
            descriptor.ptr += dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            dev->CreateShaderResourceView(pipeline.source.Get(), nullptr, descriptor);
        }
    }

    for (FrameSlot& slot : pipeline.slots) {
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator))) ||
            FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(),
                                          pipeline.pso.Get(), IID_PPV_ARGS(&slot.commands))) ||
            FAILED(slot.commands->Close())) return false;
    }

    g_state.pipeline = std::move(pipeline);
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
    // Only synthesize an F8 edge from polling if the observer did not already report it
    // (prevents canceling a press held across a >75 ms frame hitch).
    const bool polledF8 = keyJustPressed(VK_F8);
    if (polledF8 && !g_state.rawF8Down) queueF8Locked();
    if (g_state.toggleWarp) {
        g_state.toggleWarp = false;
        g_state.resetMouseOnResume = true;
        g_state.cfg.enabled = !g_state.cfg.enabled;
        changed = true;
        logMsg(reshade::log::level::info, "Open Framewarp: warp %s", g_state.cfg.enabled ? "ON" : "OFF");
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
            if (counts >= 1000.0) {
                const double cal = 360.0 / counts;
                if (cal >= 0.001 && cal <= 0.25) {
                    g_state.cfg.degPerCount = cal;
                    changed = true;
                    logMsg(reshade::log::level::info, "Open Framewarp: calibrated degPerCount=%.6f (counts=%.0f)",
                           g_state.cfg.degPerCount, counts);
                } else {
                    logMsg(reshade::log::level::warning, "Open Framewarp: calibration out of range (degPerCount=%.4f, counts=%.0f) — ignored", cal, counts);
                }
            } else {
                logMsg(reshade::log::level::warning, "Open Framewarp: calibration aborted (too few mouse counts: %.0f; need >=1000 for 360 deg)", counts);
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

bool isControlProcess()
{
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return false;
    const wchar_t* name = std::wcsrchr(path, L'\\');
    return name && _wcsicmp(name + 1, L"Control_DX12.exe") == 0;
}

void onControlInitPipeline(reshade::api::device* device, reshade::api::pipeline_layout, uint32_t count,
                           const reshade::api::pipeline_subobject* subobjects, reshade::api::pipeline pipeline)
{
    using namespace reshade::api;
    if (device->get_api() != device_api::d3d12) return;
    for (uint32_t i = 0; i < count; ++i) {
        if (subobjects[i].type != pipeline_subobject_type::pixel_shader || !subobjects[i].count) continue;
        const auto& shader = *static_cast<const shader_desc*>(subobjects[i].data);
        if (!shader.code) continue;
        const auto* bytes = static_cast<const uint8_t*>(shader.code);
        uint64_t fingerprint = 14695981039346656037ull;
        for (size_t j = 0; j < shader.code_size; ++j) {
            fingerprint = (fingerprint ^ bytes[j]) * 1099511628211ull;
        }
        const bool hud = fingerprint == kControlCoherentShader || fingerprint == kControlCrosshairShader;
        if (fingerprint == kControlSceneShader || fingerprint == kControlOutputShader || hud) {
            std::unique_lock lock(controlPipelineMutex);
            auto& pipelines = hud ? controlHudPipelines :
                (fingerprint == kControlSceneShader ? controlScenePipelines : controlOutputPipelines);
            pipelines.insert(pipeline.handle);
        }
    }
}

void onControlDestroyPipeline(reshade::api::device*, reshade::api::pipeline pipeline)
{
    std::unique_lock lock(controlPipelineMutex);
    controlScenePipelines.erase(pipeline.handle);
    controlOutputPipelines.erase(pipeline.handle);
    controlHudPipelines.erase(pipeline.handle);
}

void onControlInitCommands(reshade::api::command_list* list)
{
    if (list->get_device()->get_api() == reshade::api::device_api::d3d12) {
        list->create_private_data<ControlCommands>();
    }
}

void onControlDestroyCommands(reshade::api::command_list* list)
{
    if (list->get_device()->get_api() == reshade::api::device_api::d3d12) {
        list->destroy_private_data<ControlCommands>();
    }
}

void onControlResetCommands(reshade::api::command_list* list)
{
    if (auto* state = list->get_private_data<ControlCommands>()) *state = {};
}

void onControlBindTargets(reshade::api::command_list* list, uint32_t count,
                          const reshade::api::resource_view* targets, reshade::api::resource_view)
{
    if (auto* state = list->get_private_data<ControlCommands>()) {
        state->target = (count == 1 && targets && targets[0].handle)
            ? list->get_device()->get_resource_from_view(targets[0]) : reshade::api::resource{};
    }
}

void onControlBindPipeline(reshade::api::command_list* list, reshade::api::pipeline_stage stages,
                           reshade::api::pipeline pipeline)
{
    using reshade::api::pipeline_stage;
    if ((stages & pipeline_stage::pixel_shader) == pipeline_stage{}) return;
    if (auto* state = list->get_private_data<ControlCommands>()) {
        std::shared_lock lock(controlPipelineMutex);
        state->scenePipeline = controlScenePipelines.contains(pipeline.handle);
        state->outputPipeline = controlOutputPipelines.contains(pipeline.handle);
        state->hudPipeline = controlHudPipelines.contains(pipeline.handle);
    }
}

bool onControlBeginPass(reshade::api::command_list* list, uint32_t,
                        const reshade::api::render_pass_render_target_desc*,
                        const reshade::api::render_pass_depth_stencil_desc*, reshade::api::render_pass_flags)
{
    if (auto* state = list->get_private_data<ControlCommands>()) state->nativeRenderPass = true;
    return false;
}

bool onControlEndPass(reshade::api::command_list* list)
{
    if (auto* state = list->get_private_data<ControlCommands>()) {
        state->nativeRenderPass = false;
        state->target = {};
    }
    return false;
}

void onControlBarrier(reshade::api::command_list* list, uint32_t count, const reshade::api::resource* resources,
                      const reshade::api::resource_usage*, const reshade::api::resource_usage* next)
{
    if (auto* state = list->get_private_data<ControlCommands>(); state && state->scene.handle) {
        for (uint32_t i = 0; i < count; ++i) {
            if (resources[i] == state->scene) state->sceneUsage = next[i];
        }
    }
}

bool copyControlLayer(reshade::api::command_list* list, reshade::api::resource src,
                      ID3D12Resource* dest, D3D12_RESOURCE_STATES sourceState)
{
    auto* source = reinterpret_cast<ID3D12Resource*>(src.handle);
    auto* cmd = reinterpret_cast<ID3D12GraphicsCommandList*>(list->get_native());
    if (!source || !dest || !cmd) return false;
    const auto a = source->GetDesc();
    const auto b = dest->GetDesc();
    if (a.Dimension != b.Dimension || a.Width != b.Width || a.Height != b.Height ||
        a.Format != b.Format || a.SampleDesc.Count != 1 || a.DepthOrArraySize != 1 || a.MipLevels != 1) return false;
    if (cmd->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    if (sourceState == D3D12_RESOURCE_STATE_COPY_SOURCE) {
        const auto toDest = makeBarrier(dest, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        cmd->ResourceBarrier(1, &toDest);
        cmd->CopyResource(dest, source);
        const auto toRead = makeBarrier(dest, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cmd->ResourceBarrier(1, &toRead);
        return true;
    }
    const D3D12_RESOURCE_BARRIER before[] = {
        makeBarrier(source, sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE),
        makeBarrier(dest, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)
    };
    cmd->ResourceBarrier(2, before);
    cmd->CopyResource(dest, source);
    const D3D12_RESOURCE_BARRIER after[] = {
        makeBarrier(source, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceState),
        makeBarrier(dest, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
    };
    cmd->ResourceBarrier(2, after);
    return true;
}

void captureControlLayers(reshade::api::command_list* list, uint32_t count, uint32_t instances)
{
    using reshade::api::resource_usage;
    auto* state = list->get_private_data<ControlCommands>();
    if (!state || state->nativeRenderPass || !state->target.handle) return;
    if (state->scenePipeline && count == 4 && instances == 1) {
        state->scene = state->target;
        state->sceneUsage = resource_usage::render_target;
        state->capturedScene = false;
        return;
    }
    // Control can omit the scene marker when it reuses the display texture.
    // The first recognized HUD draw to that format is also a pre-HUD boundary.
    if (!state->scene.handle && state->hudPipeline) {
        auto* target = reinterpret_cast<ID3D12Resource*>(state->target.handle);
        if (target->GetDesc().Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
            state->scene = state->target;
            state->sceneUsage = resource_usage::render_target;
        }
    }
    if (!state->scene.handle) return;

    if (state->outputPipeline && count == 4 && instances == 1) {
        std::lock_guard lock(g_state.mu);
        if (!g_state.controlReady || !state->capturedScene) return;
        if ((state->sceneUsage & resource_usage::shader_resource) != state->sceneUsage) return;
        D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_COMMON;
        if ((state->sceneUsage & resource_usage::shader_resource_pixel) != resource_usage::undefined)
            read |= D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if ((state->sceneUsage & resource_usage::shader_resource_non_pixel) != resource_usage::undefined)
            read |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        if (read != D3D12_RESOURCE_STATE_COMMON &&
            copyControlLayer(list, state->scene, g_state.pipeline.controlHud.Get(), read)) {
            state->presented = state->target;
        }
    } else if (!state->capturedScene && state->target == state->scene &&
               state->sceneUsage == resource_usage::render_target) {
        std::lock_guard lock(g_state.mu);
        if (g_state.controlReady) {
            state->capturedScene = copyControlLayer(list, state->scene, g_state.pipeline.controlScene.Get(),
                                                     D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
    }
}

bool onControlDraw(reshade::api::command_list* list, uint32_t count, uint32_t instances, uint32_t, uint32_t)
{
    captureControlLayers(list, count, instances);
    return false;
}

bool onControlDrawIndexed(reshade::api::command_list* list, uint32_t count, uint32_t instances,
                          uint32_t, int32_t, uint32_t)
{
    captureControlLayers(list, count, instances);
    return false;
}

void onControlExecute(reshade::api::command_queue* queue, reshade::api::command_list* list)
{
    if (!queue || !list) return;
    if (const auto* state = list->get_private_data<ControlCommands>(); state && state->presented.handle) {
        std::lock_guard lock(g_state.mu);
        if (g_state.controlQueue == queue) g_state.controlCapturedBackbuffer = state->presented;
    }
}

bool isUsableGenericDepthDesc(const D3D12_RESOURCE_DESC& desc)
{
    return framewarp::depth::isUsableDepthParams(
        static_cast<uint32_t>(desc.Dimension),
        desc.Width, desc.Height,
        desc.DepthOrArraySize, desc.MipLevels,
        desc.SampleDesc.Count,
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0,
        desc.Format);
}

bool ensureDepthCopyLocked(ID3D12Device* dev, const GenericDepthState& depthState)
{
    if (!depthState.selected.handle || depthState.selectedWidth < 64 || depthState.selectedHeight < 64)
        return false;
    const DXGI_FORMAT typeless = depthTypelessFormat(depthState.selectedFormat);
    const DXGI_FORMAT srvFmt = depthSrvFormat(depthState.selectedFormat);
    if (typeless == DXGI_FORMAT_UNKNOWN || srvFmt == DXGI_FORMAT_UNKNOWN) return false;

    Pipeline& pipeline = g_state.pipeline;
    if (pipeline.depthCopy &&
        pipeline.depthWidth == depthState.selectedWidth &&
        pipeline.depthHeight == depthState.selectedHeight &&
        pipeline.depthFormat == typeless) {
        return true;
    }

    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = depthState.selectedWidth;
    desc.Height = depthState.selectedHeight;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = typeless;
    desc.SampleDesc = {1, 0};
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    ComPtr<ID3D12Resource> copy;
    if (FAILED(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                            IID_PPV_ARGS(&copy)))) {
        return false;
    }

    ComPtr<ID3D12DescriptorHeap> srvHeap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
                                  D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap)))) return false;

    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = srvFmt;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    sv.Texture2D.PlaneSlice = 0;
    dev->CreateShaderResourceView(copy.Get(), &sv, srvHeap->GetCPUDescriptorHandleForHeapStart());

    ComPtr<ID3D12DescriptorHeap> warpHeap;
    if (pipeline.source) {
        D3D12_DESCRIPTOR_HEAP_DESC wd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3,
                                      D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        if (SUCCEEDED(dev->CreateDescriptorHeap(&wd, IID_PPV_ARGS(&warpHeap)))) {
            const UINT stride = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            auto dstHandle = warpHeap->GetCPUDescriptorHandleForHeapStart();
            dev->CreateShaderResourceView(pipeline.source.Get(), nullptr, dstHandle);
            dstHandle.ptr += stride;
            dev->CreateShaderResourceView(copy.Get(), &sv, dstHandle);
            dstHandle.ptr += stride;
            dev->CreateShaderResourceView(pipeline.source.Get(), nullptr, dstHandle);
        }
    }

    pipeline.depthCopy = std::move(copy);
    pipeline.depthSrv = std::move(srvHeap);
    pipeline.depthWarpSrv = std::move(warpHeap);
    pipeline.depthFormat = typeless;
    pipeline.depthWidth = depthState.selectedWidth;
    pipeline.depthHeight = depthState.selectedHeight;
    pipeline.depthFrameCopied = false;
    return true;
}

void onGenericDepthInitCommands(reshade::api::command_list* list)
{
    if (list && list->get_device() && list->get_device()->get_api() == reshade::api::device_api::d3d12) {
        list->create_private_data<DepthCommands>();
    }
}

void onGenericDepthDestroyCommands(reshade::api::command_list* list)
{
    if (list && list->get_device() && list->get_device()->get_api() == reshade::api::device_api::d3d12) {
        list->destroy_private_data<DepthCommands>();
    }
}

void cacheActiveDsv(DepthCommands& state, reshade::api::device* device, reshade::api::resource_view dsv)
{
    state.dsv = {};
    state.dsvWidth = 0;
    state.dsvHeight = 0;
    state.dsvFormat = DXGI_FORMAT_UNKNOWN;
    state.dsvUsable = false;
    if (!device || !dsv.handle) return;
    const auto res = device->get_resource_from_view(dsv);
    if (!res.handle) return;
    auto* native = reinterpret_cast<ID3D12Resource*>(res.handle);
    const auto desc = native->GetDesc();
    if (!isUsableGenericDepthDesc(desc)) return;
    state.dsv = res;
    state.dsvWidth = static_cast<uint32_t>(desc.Width);
    state.dsvHeight = desc.Height;
    state.dsvFormat = desc.Format;
    state.dsvUsable = true;
}

void onGenericDepthResetCommands(reshade::api::command_list* list)
{
    if (auto* state = list ? list->get_private_data<DepthCommands>() : nullptr) {
        state->dsv = {};
        state->dsvWidth = 0;
        state->dsvHeight = 0;
        state->dsvFormat = DXGI_FORMAT_UNKNOWN;
        state->dsvUsable = false;
        state->nativeRenderPass = false;
        state->stats.clear();
    }
}

bool onGenericDepthBeginPass(reshade::api::command_list* list, uint32_t,
                             const reshade::api::render_pass_render_target_desc*,
                             const reshade::api::render_pass_depth_stencil_desc* ds,
                             reshade::api::render_pass_flags)
{
    if (auto* state = list ? list->get_private_data<DepthCommands>() : nullptr) {
        state->nativeRenderPass = true;
        cacheActiveDsv(*state, list->get_device(), ds ? ds->view : reshade::api::resource_view{});
    }
    return false;
}

bool onGenericDepthEndPass(reshade::api::command_list* list)
{
    if (auto* state = list ? list->get_private_data<DepthCommands>() : nullptr) {
        state->nativeRenderPass = false;
        state->dsv = {};
        state->dsvUsable = false;
    }
    return false;
}

void onGenericDepthBindTargets(reshade::api::command_list* list, uint32_t,
                               const reshade::api::resource_view*, reshade::api::resource_view dsv)
{
    if (auto* state = list ? list->get_private_data<DepthCommands>() : nullptr) {
        cacheActiveDsv(*state, list->get_device(), dsv);
    }
}

bool onGenericDepthClear(reshade::api::command_list* list, reshade::api::resource_view dsv,
                         const float* depth, const uint8_t*, uint32_t, const reshade::api::rect*)
{
    if (!list || !dsv.handle || !list->get_device() ||
        list->get_device()->get_api() != reshade::api::device_api::d3d12) return false;
    const auto res = list->get_device()->get_resource_from_view(dsv);
    if (!res.handle) return false;
    auto* native = reinterpret_cast<ID3D12Resource*>(res.handle);
    const auto desc = native->GetDesc();
    if (!isUsableGenericDepthDesc(desc)) return false;

    std::lock_guard lock(g_state.mu);
    auto& cand = g_state.genericDepth.candidates[res.handle];
    cand.handle = res.handle;
    cand.width = static_cast<uint32_t>(desc.Width);
    cand.height = desc.Height;
    cand.format = desc.Format;
    framewarp::depth::recordClear(cand, depth ? *depth : 0.0f, depth != nullptr);
    return false;
}

void recordGenericDepthDraw(reshade::api::command_list* list, uint32_t count, uint32_t instances)
{
    auto* state = list ? list->get_private_data<DepthCommands>() : nullptr;
    if (!state || !state->dsvUsable || !state->dsv.handle || count == 0 || instances == 0) return;
    auto& entry = state->stats[state->dsv.handle];
    entry.width = state->dsvWidth;
    entry.height = state->dsvHeight;
    entry.format = state->dsvFormat;
    entry.draws += 1;
    entry.vertices += static_cast<uint64_t>(count) * instances;
}

bool onGenericDepthDraw(reshade::api::command_list* list, uint32_t count, uint32_t instances, uint32_t, uint32_t)
{
    recordGenericDepthDraw(list, count, instances);
    return false;
}

bool onGenericDepthDrawIndexed(reshade::api::command_list* list, uint32_t count, uint32_t instances,
                               uint32_t, int32_t, uint32_t)
{
    recordGenericDepthDraw(list, count, instances);
    return false;
}

void onGenericDepthExecute(reshade::api::command_queue* queue, reshade::api::command_list* list)
{
    if (!queue || !list || !list->get_device() ||
        list->get_device()->get_api() != reshade::api::device_api::d3d12) return;
    auto* state = list->get_private_data<DepthCommands>();
    if (!state || state->stats.empty()) return;

    std::lock_guard lock(g_state.mu);
    for (const auto& [handle, dv] : state->stats) {
        auto& cand = g_state.genericDepth.candidates[handle];
        cand.handle = handle;
        cand.width = dv.width;
        cand.height = dv.height;
        cand.format = dv.format;
        cand.draws += dv.draws;
        cand.vertices += dv.vertices;
    }
    state->stats.clear();
}

void onGenericDepthBarrier(reshade::api::command_list* list, uint32_t count, const reshade::api::resource* resources,
                           const reshade::api::resource_usage* oldStates, const reshade::api::resource_usage* newStates)
{
    using reshade::api::resource_usage;
    if (!list || !resources || !oldStates || !newStates || !list->get_device() ||
        list->get_device()->get_api() != reshade::api::device_api::d3d12) return;
    auto* cmdState = list->get_private_data<DepthCommands>();
    if (cmdState && cmdState->nativeRenderPass) return;

    std::lock_guard lock(g_state.mu);
    if (!g_state.depthReady || !g_state.genericDepth.selected.handle || !g_state.pipeline.depthCopy) return;
    if (g_state.genericDepth.copiedThisFrame) return;

    const uint64_t target = g_state.genericDepth.selected.handle;
    for (uint32_t i = 0; i < count; ++i) {
        if (resources[i].handle != target) continue;
        // Copy only on an explicit exit from depth write into a clean read state.
        if ((oldStates[i] & resource_usage::depth_stencil_write) == resource_usage::undefined) continue;
        D3D12_RESOURCE_STATES readState = D3D12_RESOURCE_STATE_COMMON;
        if (!toD3D12ReadState(newStates[i], readState)) continue;

        auto* src = reinterpret_cast<ID3D12Resource*>(target);
        auto* dst = g_state.pipeline.depthCopy.Get();
        auto* cmd = reinterpret_cast<ID3D12GraphicsCommandList*>(list->get_native());
        if (!src || !dst || !cmd || cmd->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) break;
        const auto sd = src->GetDesc();
        const auto dd = dst->GetDesc();
        if (sd.Width != dd.Width || sd.Height != dd.Height ||
            depthTypelessFormat(sd.Format) != dd.Format ||
            sd.SampleDesc.Count != 1 || sd.DepthOrArraySize != 1 || sd.MipLevels != 1) break;

        if (readState == D3D12_RESOURCE_STATE_COPY_SOURCE) {
            D3D12_RESOURCE_BARRIER toDest{};
            toDest.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toDest.Transition = {dst, framewarp::depth::hasStencilPlane(sd.Format) ? 0u : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                 D3D12_RESOURCE_STATE_COPY_DEST};
            cmd->ResourceBarrier(1, &toDest);
            if (framewarp::depth::hasStencilPlane(sd.Format)) {
                const D3D12_TEXTURE_COPY_LOCATION srcLoc{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
                const D3D12_TEXTURE_COPY_LOCATION dstLoc{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
                cmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
            } else {
                cmd->CopyResource(dst, src);
            }
            D3D12_RESOURCE_BARRIER toRead{};
            toRead.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toRead.Transition = {dst, framewarp::depth::hasStencilPlane(sd.Format) ? 0u : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_COPY_DEST,
                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            cmd->ResourceBarrier(1, &toRead);
        } else if (framewarp::depth::hasStencilPlane(sd.Format)) {
            // Dual-plane D24S8/D32S8 barriers can leave depth and stencil in distinct
            // per-plane states; CopyTextureRegion on plane 0 reads only the depth plane.
            D3D12_RESOURCE_BARRIER before[2]{};
            before[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            before[0].Transition = {src, 0, readState, D3D12_RESOURCE_STATE_COPY_SOURCE};
            before[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            before[1].Transition = {dst, 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
            cmd->ResourceBarrier(2, before);
            const D3D12_TEXTURE_COPY_LOCATION srcLoc{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
            const D3D12_TEXTURE_COPY_LOCATION dstLoc{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
            cmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
            D3D12_RESOURCE_BARRIER after[2]{};
            after[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            after[0].Transition = {src, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, readState};
            after[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            after[1].Transition = {dst, 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            cmd->ResourceBarrier(2, after);
        } else {
            const D3D12_RESOURCE_BARRIER before[] = {
                makeBarrier(src, readState, D3D12_RESOURCE_STATE_COPY_SOURCE),
                makeBarrier(dst, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)
            };
            cmd->ResourceBarrier(2, before);
            cmd->CopyResource(dst, src);
            const D3D12_RESOURCE_BARRIER after[] = {
                makeBarrier(src, D3D12_RESOURCE_STATE_COPY_SOURCE, readState),
                makeBarrier(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
            };
            cmd->ResourceBarrier(2, after);
        }
        g_state.genericDepth.copiedThisFrame = true;
        g_state.pipeline.depthFrameCopied = true;
        ++g_state.genericDepth.copiedFrames;
        break;
    }
}

void onGenericDepthDestroyResource(reshade::api::device* device, reshade::api::resource res)
{
    if (!device || device->get_api() != reshade::api::device_api::d3d12 || !res.handle) return;
    std::lock_guard lock(g_state.mu);
    g_state.genericDepth.candidates.erase(res.handle);
    if (g_state.genericDepth.selected.handle == res.handle) {
        g_state.genericDepth.selected = {};
        g_state.genericDepth.selectedWidth = 0;
        g_state.genericDepth.selectedHeight = 0;
        g_state.genericDepth.selectedFormat = DXGI_FORMAT_UNKNOWN;
        g_state.genericDepth.copiedThisFrame = false;
        g_state.depthReady = false;
    }
}

void selectGenericDepthLocked(uint32_t bbWidth, uint32_t bbHeight)
{
    auto& ds = g_state.genericDepth;
    const auto* best = framewarp::depth::selectBestCandidate(ds.candidates, bbWidth, bbHeight);

    if (best) {
        const bool changed = ds.selected.handle != best->handle ||
                             ds.selectedWidth != best->width ||
                             ds.selectedHeight != best->height ||
                             ds.selectedFormat != best->format ||
                             ds.selectedPolarity != best->polarity;
        ds.selected = {best->handle};
        ds.selectedWidth = best->width;
        ds.selectedHeight = best->height;
        ds.selectedFormat = best->format;
        ds.selectedPolarity = best->polarity;
        ds.loggedFallback = false;
        if (!ds.loggedSelection || changed) {
            ds.loggedSelection = true;
            logMsg(reshade::log::level::info,
                   "Open Framewarp: generic depth candidate %ux%u fmt=%u srv=%u %s%s (draws=%u, verts=%llu).",
                   best->width, best->height, unsigned(best->format), unsigned(depthSrvFormat(best->format)),
                   framewarp::depth::polarityName(best->polarity),
                   framewarp::depth::hasStencilPlane(best->format) ? " depth+stencil" : "",
                   best->draws, static_cast<unsigned long long>(best->vertices));
        }
    } else if (!ds.loggedFallback) {
        ds.loggedFallback = true;
        logMsg(reshade::log::level::info,
               "Open Framewarp: no generic depth candidate this frame; using rotation-only fallback.");
    }

    framewarp::depth::resetPerFrameCounters(ds.candidates, ds.selected.handle);
}

void onPresent(reshade::api::command_queue* queue, reshade::api::swapchain* swapchain,
               const reshade::api::rect*, const reshade::api::rect*, uint32_t, const reshade::api::rect*)
{
    if (!queue || !swapchain || !swapchain->get_device() ||
        swapchain->get_device()->get_api() != reshade::api::device_api::d3d12) return;
    auto* device = reinterpret_cast<ID3D12Device*>(swapchain->get_device()->get_native());
    auto* nativeQueue = reinterpret_cast<ID3D12CommandQueue*>(queue->get_native());
    auto* backbuffer = reinterpret_cast<ID3D12Resource*>(swapchain->get_current_back_buffer().handle);
    if (!device || !nativeQueue || !backbuffer || nativeQueue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
    const auto desc = backbuffer->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 ||
        desc.MipLevels != 1 || desc.Width < 64 || desc.Height < 64 || desc.SampleDesc.Count != 1 ||
        !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) || !isSupportedBackbufferFormat(desc.Format)) return;
    if (g_state.control && desc.Format != DXGI_FORMAT_R10G10B10A2_UNORM) return;

    std::lock_guard presentLock(g_state.presentMutex);
    std::unique_lock captureLock(g_state.mu);
    const auto hwnd = reinterpret_cast<HWND>(swapchain->get_hwnd());
    if (!hwnd || !IsWindow(hwnd) || (g_state.activeSwapchain && g_state.activeSwapchain != swapchain)) return;
    const auto captured = g_state.controlCapturedBackbuffer;
    g_state.controlCapturedBackbuffer = {};
    g_state.controlReady = false;
    g_state.depthReady = false;
    g_state.genericDepth.copiedThisFrame = false;
    if (hwnd != GetForegroundWindow()) {
        std::lock_guard inputLock(g_state.inputMutex);
        g_state.resetMouseOnResume = true;
        return;
    }
    g_state.activeSwapchain = swapchain;
    g_state.activeDevice = swapchain->get_device();
    g_state.activeQueue = queue;
    {
        std::lock_guard inputLock(g_state.inputMutex);
        attachInputLocked(hwnd);
        if (g_state.hookedHwnd != hwnd) return;
        pollHotkeysLocked();
        if (!g_state.cfg.enabled || g_state.calibrating || isCursorVisible()) {
            g_state.resetMouseOnResume = true;
            return;
        }
        if (g_state.resetMouseOnResume) {
            g_state.mouse.resetWarpDelta();
            g_state.resetMouseOnResume = false;
        }
        if (g_state.mouse.sampleCount() > 0 && !g_state.loggedFirstRawInput) {
            g_state.loggedFirstRawInput = true;
            logMsg(reshade::log::level::info, "Open Framewarp: received relative mouse movement.");
        } else if (!g_state.loggedFirstRawInput && !g_state.loggedNoMouseWarn &&
                   ++g_state.presentFramesNoMouse == 240) {
            g_state.loggedNoMouseWarn = true;
            logMsg(reshade::log::level::warning, "Open Framewarp: waiting for relative WM_INPUT mouse movement.");
        }
    }

    if (!g_state.loggedFirstRawInput) return;
    const uint32_t w = static_cast<uint32_t>(desc.Width);
    const uint32_t h = desc.Height;
    const float tanY = static_cast<float>(std::tan(g_state.cfg.fovYDeg * kPi / 360.0));
    const float tanX = tanY * w / h;
    Pipeline& pipeline = g_state.pipeline;
    bool recreated = false;
    if (pipeline.source) {
        const auto sourceDesc = pipeline.source->GetDesc();
        if (pipeline.queue.Get() != nativeQueue || sourceDesc.Width != w || sourceDesc.Height != h ||
            sourceDesc.Format != desc.Format) releasePipelineLocked(captureLock);
    }
    if (!pipeline.source) {
        if (!createPipelineLocked(device, nativeQueue, desc)) {
            logMsg(reshade::log::level::error, "Open Framewarp: could not initialize the rotation pipeline (format %u).",
                   unsigned(desc.Format));
            return;
        }
        recreated = true;
    }
    const bool useDepthThisFrame =
        g_state.genericDepthEnabled && !g_state.control &&
        pipeline.depthPso != nullptr && pipeline.depthWarpSrv != nullptr &&
        pipeline.depthFrameCopied &&
        (g_state.genericDepth.selectedPolarity == framewarp::depth::Polarity::ReverseZ ||
         g_state.genericDepth.selectedPolarity == framewarp::depth::Polarity::StandardZ);
    const auto activeDepthPolarity = g_state.genericDepth.selectedPolarity;
    // Snapshot the depth resources/PSO under mu so concurrent teardown cannot race Present.
    ComPtr<ID3D12PipelineState> activeDepthPso = useDepthThisFrame ? pipeline.depthPso : nullptr;
    ComPtr<ID3D12DescriptorHeap> activeDepthSrv = useDepthThisFrame ? pipeline.depthWarpSrv : nullptr;
    ComPtr<ID3D12Resource> activeDepthCopy = useDepthThisFrame ? pipeline.depthCopy : nullptr;
    if (g_state.genericDepthEnabled && !g_state.control) {
        selectGenericDepthLocked(w, h);
        const auto& ds = g_state.genericDepth;
        const bool depthChanged = pipeline.depthCopy &&
            (pipeline.depthWidth != ds.selectedWidth ||
             pipeline.depthHeight != ds.selectedHeight ||
             pipeline.depthFormat != depthTypelessFormat(ds.selectedFormat));
        if (depthChanged) {
            // Drain queues before releasing the previous depth copy.
            auto* oldQueue = std::exchange(g_state.depthQueue, nullptr);
            ComPtr<ID3D12Resource> oldCopy = std::move(pipeline.depthCopy);
            ComPtr<ID3D12DescriptorHeap> oldHeap = std::move(pipeline.depthSrv);
            ComPtr<ID3D12DescriptorHeap> oldWarpHeap = std::move(pipeline.depthWarpSrv);
            pipeline.depthWidth = 0;
            pipeline.depthHeight = 0;
            pipeline.depthFormat = DXGI_FORMAT_UNKNOWN;
            pipeline.depthFrameCopied = false;
            // Snapshot must drop before releasing so wait_idle frees the old copy immediately.
            activeDepthPso.Reset();
            activeDepthSrv.Reset();
            activeDepthCopy.Reset();
            captureLock.unlock();
            if (oldQueue) oldQueue->wait_idle();
            oldCopy.Reset();
            oldHeap.Reset();
            oldWarpHeap.Reset();
            captureLock.lock();
        }
        if (ds.selected.handle && ensureDepthCopyLocked(device, ds)) {
            g_state.depthQueue = queue;
            g_state.depthReady = true;
        }
        if (depthChanged) {
            activeDepthPso.Reset();
            activeDepthSrv.Reset();
            activeDepthCopy.Reset();
        }
    }
    const bool useDepthWarp = activeDepthPso != nullptr && activeDepthSrv != nullptr &&
                              activeDepthCopy != nullptr;
    if (g_state.control) {
        g_state.controlQueue = queue;
        g_state.controlReady = true;
        if (recreated || captured.handle != reinterpret_cast<uint64_t>(backbuffer)) {
            if (++g_state.missedControlFrames == 120) {
                logMsg(reshade::log::level::warning,
                       "Open Framewarp: native frame while waiting for Control layers (%u warped frames this session).",
                       g_state.appliedControlFrames);
            }
            return;
        }
        if (g_state.missedControlFrames >= 120) {
            logMsg(reshade::log::level::info, "Open Framewarp: Control HUD capture resumed after %u native frames.",
                   g_state.missedControlFrames);
        }
        g_state.missedControlFrames = 0;
    }
    captureLock.unlock();
    const uint64_t completed = pipeline.fence->GetCompletedValue();
    if (pipeline.signalFailed || completed == UINT64_MAX) return;
    const auto slotIndex = static_cast<uint32_t>(pipeline.lastSubmitted % kFrameSlots);
    FrameSlot& slot = pipeline.slots[slotIndex];
    // A native frame between cropped frames would flash a wider field of view.
    if (completed < slot.fenceValue &&
        (FAILED(pipeline.fence->SetEventOnCompletion(slot.fenceValue, nullptr)) ||
         pipeline.fence->GetCompletedValue() == UINT64_MAX)) return;

    rot_overlay::AngleDelta delta;
    {
        std::lock_guard inputLock(g_state.inputMutex);
        drainInput();
        if (g_state.hookedHwnd != hwnd || g_state.resetMouseOnResume) return;
        delta = g_state.mouse.sampleWarpDelta();
    }
    delta = g_state.control ? rot_overlay::limitControlRotation(delta, tanY)
                            : rot_overlay::fitRotationToFrame(delta, tanX, tanY, w, h);
    if (g_state.control && delta.yawRad == 0.0 && delta.pitchRad == 0.0) return;
    WarpConstants constants{
        rot_overlay::buildRotationMatrix(delta.yawRad, delta.pitchRad),
        w, h, 1.0f / w, 1.0f / h, tanX, tanY,
        g_state.control ? 1.0f : rot_overlay::kWarpGuardZoom
    };
    if (useDepthWarp) {
        const bool revZ = activeDepthPolarity == framewarp::depth::Polarity::ReverseZ;
        constants.flags |= revZ ? kFlagDepthRevZ : kFlagDepthStdZ;
        constants.pad[0] = revZ ? 0.85f : 0.15f;
        constants.pad[1] = 0.10f;
    }

    ID3D12PipelineState* activePso = useDepthWarp ? activeDepthPso.Get() : pipeline.pso.Get();
    ID3D12DescriptorHeap* activeSrv = useDepthWarp ? activeDepthSrv.Get() : pipeline.srv.Get();
    if (FAILED(slot.allocator->Reset()) ||
        FAILED(slot.commands->Reset(slot.allocator.Get(), activePso))) return;

    auto* cmd = slot.commands.Get();
    auto rtv = pipeline.rtvs->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += SIZE_T(slotIndex) * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    device->CreateRenderTargetView(backbuffer, nullptr, rtv);
    const D3D12_RESOURCE_BARRIER toCopy[] = {
        makeBarrier(backbuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE),
        makeBarrier(pipeline.source.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)
    };
    cmd->ResourceBarrier(2, toCopy);
    cmd->CopyResource(pipeline.source.Get(), backbuffer);
    const D3D12_RESOURCE_BARRIER toDraw[] = {
        makeBarrier(backbuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
        makeBarrier(pipeline.source.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
    };
    cmd->ResourceBarrier(2, toDraw);
    ID3D12DescriptorHeap* heaps[] = {activeSrv};
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetGraphicsRootSignature(pipeline.root.Get());
    cmd->SetGraphicsRoot32BitConstants(0, sizeof(constants) / sizeof(uint32_t), &constants, 0);
    cmd->SetGraphicsRootDescriptorTable(1, activeSrv->GetGPUDescriptorHandleForHeapStart());
    cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_VIEWPORT viewport{0.0f, 0.0f, float(w), float(h), 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, LONG(w), LONG(h)};
    cmd->RSSetViewports(1, &viewport);
    cmd->RSSetScissorRects(1, &scissor);
    cmd->DrawInstanced(3, 1, 0, 0);
    const auto toPresent = makeBarrier(backbuffer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    cmd->ResourceBarrier(1, &toPresent);
    if (FAILED(cmd->Close())) return;

    queue->flush_immediate_command_list();
    ID3D12CommandList* lists[] = {cmd};
    nativeQueue->ExecuteCommandLists(1, lists);
    slot.fenceValue = ++pipeline.lastSubmitted;
    if (FAILED(nativeQueue->Signal(pipeline.fence.Get(), slot.fenceValue))) {
        --pipeline.lastSubmitted;
        pipeline.signalFailed = true;
        logMsg(reshade::log::level::error, "Open Framewarp: queue fence signal failed. Warp stopped.");
        return;
    }
    if (g_state.control) ++g_state.appliedControlFrames;
    if (!g_state.loggedActive && (delta.yawRad != 0.0 || delta.pitchRad != 0.0)) {
        g_state.loggedActive = true;
        logMsg(reshade::log::level::info, g_state.control
               ? "Open Framewarp: active at %ux%u (Control HUD and crosshair locked, format %u)."
               : "Open Framewarp: active at %ux%u (rotation, fixed 4%% zoom, format %u).",
               w, h, unsigned(desc.Format));
    }
}

void onDestroySwapchain(reshade::api::swapchain* swapchain, bool resize)
{
    std::lock_guard presentLock(g_state.presentMutex);
    std::unique_lock captureLock(g_state.mu);
    if (g_state.activeSwapchain != swapchain) return;
    if (g_state.control) {
        g_state.controlCapturedBackbuffer = {};
        g_state.missedControlFrames = 0;
        g_state.loggedActive = false;
    }
    if (g_state.genericDepthEnabled) {
        g_state.genericDepth.candidates.clear();
        g_state.genericDepth.selected = {};
        g_state.genericDepth.selectedWidth = 0;
        g_state.genericDepth.selectedHeight = 0;
        g_state.genericDepth.selectedFormat = DXGI_FORMAT_UNKNOWN;
        g_state.genericDepth.copiedThisFrame = false;
        g_state.genericDepth.loggedSelection = false;
        g_state.genericDepth.loggedFallback = false;
    }
    releasePipelineLocked(captureLock);
    if (!resize) {
        g_state.activeSwapchain = nullptr;
        g_state.activeQueue = nullptr;
        g_state.activeDevice = nullptr;
        std::lock_guard inputLock(g_state.inputMutex);
        detachInputLocked();
    }
}

void onDestroyCommandQueue(reshade::api::command_queue* queue)
{
    if (!queue) return;
    std::lock_guard presentLock(g_state.presentMutex);
    std::unique_lock captureLock(g_state.mu);
    auto* native = reinterpret_cast<ID3D12CommandQueue*>(queue->get_native());
    if (g_state.activeQueue != queue && g_state.controlQueue != queue &&
        g_state.depthQueue != queue && (!native || g_state.pipeline.queue.Get() != native)) {
        return;
    }
    g_state.activeQueue = nullptr;
    releasePipelineLocked(captureLock, false);
}

void onDestroyDevice(reshade::api::device* device)
{
    if (!device || device->get_api() != reshade::api::device_api::d3d12) return;
    std::lock_guard presentLock(g_state.presentMutex);
    std::unique_lock captureLock(g_state.mu);
    if (g_state.activeDevice && g_state.activeDevice != device) return;
    g_state.genericDepth.candidates.clear();
    g_state.genericDepth.selected = {};
    g_state.genericDepth.selectedWidth = 0;
    g_state.genericDepth.selectedHeight = 0;
    g_state.genericDepth.selectedFormat = DXGI_FORMAT_UNKNOWN;
    g_state.genericDepth.copiedThisFrame = false;
    releasePipelineLocked(captureLock, true);
    g_state.activeSwapchain = nullptr;
    g_state.activeQueue = nullptr;
    g_state.activeDevice = nullptr;
    {
        std::lock_guard inputLock(g_state.inputMutex);
        detachInputLocked();
    }
    if (g_state.control) {
        std::unique_lock pipeLock(controlPipelineMutex);
        controlScenePipelines.clear();
        controlOutputPipelines.clear();
        controlHudPipelines.clear();
    }
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID reserved)
{
    switch (reason) {
    case DLL_PROCESS_ATTACH: {
        DisableThreadLibraryCalls(hModule);
        if (!reshade::register_addon(hModule)) return FALSE;
        const std::wstring dir = moduleDir(hModule);
        g_state.iniPath = dir.empty() ? std::wstring{} : (dir + L"open_framewarp.ini");
        loadSettingsLocked();
        syncMouseSettingsLocked();
        g_state.control = isControlProcess();
        g_state.genericDepthEnabled = !g_state.control && g_state.cfg.genericDepthCapture;
        if (g_state.control) {
            using reshade::addon_event;
            reshade::register_event<addon_event::init_pipeline>(onControlInitPipeline);
            reshade::register_event<addon_event::destroy_pipeline>(onControlDestroyPipeline);
            reshade::register_event<addon_event::init_command_list>(onControlInitCommands);
            reshade::register_event<addon_event::destroy_command_list>(onControlDestroyCommands);
            reshade::register_event<addon_event::reset_command_list>(onControlResetCommands);
            reshade::register_event<addon_event::bind_render_targets_and_depth_stencil>(onControlBindTargets);
            reshade::register_event<addon_event::bind_pipeline>(onControlBindPipeline);
            reshade::register_event<addon_event::begin_render_pass>(onControlBeginPass);
            reshade::register_event<addon_event::end_render_pass>(onControlEndPass);
            reshade::register_event<addon_event::barrier>(onControlBarrier);
            reshade::register_event<addon_event::execute_command_list>(onControlExecute);
            reshade::register_event<addon_event::draw>(onControlDraw);
            reshade::register_event<addon_event::draw_indexed>(onControlDrawIndexed);
        } else if (g_state.genericDepthEnabled) {
            using reshade::addon_event;
            reshade::register_event<addon_event::init_command_list>(onGenericDepthInitCommands);
            reshade::register_event<addon_event::destroy_command_list>(onGenericDepthDestroyCommands);
            reshade::register_event<addon_event::reset_command_list>(onGenericDepthResetCommands);
            reshade::register_event<addon_event::begin_render_pass>(onGenericDepthBeginPass);
            reshade::register_event<addon_event::end_render_pass>(onGenericDepthEndPass);
            reshade::register_event<addon_event::bind_render_targets_and_depth_stencil>(onGenericDepthBindTargets);
            reshade::register_event<addon_event::clear_depth_stencil_view>(onGenericDepthClear);
            reshade::register_event<addon_event::draw>(onGenericDepthDraw);
            reshade::register_event<addon_event::draw_indexed>(onGenericDepthDrawIndexed);
            reshade::register_event<addon_event::execute_command_list>(onGenericDepthExecute);
            reshade::register_event<addon_event::barrier>(onGenericDepthBarrier);
            reshade::register_event<addon_event::destroy_resource>(onGenericDepthDestroyResource);
            logMsg(reshade::log::level::info,
                   "Open Framewarp: opt-in generic DX12 depth capture enabled (rotation-only fallback active).");
        }
        reshade::register_event<reshade::addon_event::present>(onPresent);
        reshade::register_event<reshade::addon_event::destroy_swapchain>(onDestroySwapchain);
        reshade::register_event<reshade::addon_event::destroy_command_queue>(onDestroyCommandQueue);
        reshade::register_event<reshade::addon_event::destroy_device>(onDestroyDevice);
        break;
    }
    case DLL_PROCESS_DETACH:
        if (!reserved) {
            reshade::unregister_addon(hModule);
            framewarp::deactivateOnUnload();
        }
        break;
    }
    return TRUE;
}
