#pragma once

#include "open_reflex/latewarp_provider.h"

#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace open_reflex::optiscaler {

inline std::wstring toAbsolutePath(const wchar_t* path)
{
    if (!path || !path[0]) return {};
    const DWORD needed = GetFullPathNameW(path, 0, nullptr, nullptr);
    if (needed == 0) return path;
    std::wstring out(needed, L'\0');
    const DWORD written = GetFullPathNameW(path, needed, out.data(), nullptr);
    if (written == 0 || written >= needed) return path;
    out.resize(written);
    return out;
}

inline std::wstring currentModuleDirectory(const void* addressInModule)
{
    HMODULE mod = nullptr;
    if (!addressInModule ||
        !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(addressInModule), &mod) ||
        !mod) {
        return {};
    }
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(mod, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) return {};
        if (len < buf.size() - 1) {
            buf.resize(len);
            break;
        }
        if (buf.size() >= 32768) return {};
        buf.resize(buf.size() * 2);
    }
    const size_t sep = buf.find_last_of(L"\\/");
    return sep == std::wstring::npos ? L"." : buf.substr(0, sep);
}

inline bool fileExists(const std::wstring& path)
{
    if (path.empty()) return false;
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

// Checks explicit env var first, then <moduleDir>\<dllFileName>, then <moduleDir>\open_reflex\<dllFileName>.
// Returns empty string when no candidate exists; `fromEnv` reports whether an env override was present.
inline std::wstring resolveProviderDllPath(const wchar_t* envVarName, const wchar_t* dllFileName,
                                           const void* callerAddress, std::vector<std::wstring>& searchedPaths,
                                           bool* fromEnv = nullptr)
{
    searchedPaths.clear();
    if (fromEnv) *fromEnv = false;

    if (envVarName && envVarName[0]) {
        wchar_t envBuf[32768]{};
        const DWORD envLen = GetEnvironmentVariableW(envVarName, envBuf, ARRAYSIZE(envBuf));
        if (envLen > 0 && envLen < ARRAYSIZE(envBuf)) {
            if (fromEnv) *fromEnv = true;
            const std::wstring absEnv = toAbsolutePath(envBuf);
            searchedPaths.push_back(absEnv);
            return absEnv;
        }
    }

    const std::wstring modDir = currentModuleDirectory(callerAddress);
    if (!modDir.empty() && dllFileName && dllFileName[0]) {
        std::wstring candidates[2] = {
            modDir + L"\\" + dllFileName,
            modDir + L"\\open_reflex\\" + dllFileName,
        };
        for (const auto& candidate : candidates) {
            searchedPaths.push_back(candidate);
            if (fileExists(candidate)) return candidate;
        }
    }
    return {};
}

struct PresentTexture {
    ID3D12Resource* resource = nullptr;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
};

// The host calls this on its direct queue after submitting the rendered frame
// and before Present. The swapchain backbuffer enters and leaves in PRESENT.
// The host owns it and must drain this same queue before resizing or destroying it.
struct PresentFrame {
    ID3D12Resource* backbuffer = nullptr;
    PresentTexture hudless;
    PresentTexture depth;
    PresentTexture ui;
    const float* renderedWorldToView = nullptr;
    const float* targetWorldToView = nullptr;
    const float* viewToClip = nullptr;
    uint32_t frameId = 0;
    bool invertedDepth = true;
    bool premultipliedUi = false;
};

using Matrix = std::array<float, 16>;
using Axis = std::array<float, 3>;

inline float dot(const Axis& a, const Axis& b)
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

inline Axis cross(const Axis& a, const Axis& b)
{
    return {a[1] * b[2] - a[2] * b[1],
            a[2] * b[0] - a[0] * b[2],
            a[0] * b[1] - a[1] * b[0]};
}

inline float basisDeterminant(const std::array<Axis, 3>& basis)
{
    return dot(cross(basis[0], basis[1]), basis[2]);
}

inline bool sameHandedness(const std::array<Axis, 3>& a, const std::array<Axis, 3>& b)
{
    const float da = basisDeterminant(a);
    const float db = basisDeterminant(b);
    return std::isfinite(da) && std::isfinite(db) && std::abs(da) > 0.5f && std::abs(db) > 0.5f &&
           ((da > 0.0f) == (db > 0.0f));
}

inline bool normalizeBasis(std::array<Axis, 3>& basis)
{
    for (auto& axis : basis) {
        const float length = std::sqrt(dot(axis, axis));
        if (!std::isfinite(length) || length < 1e-3f) return false;
        for (auto& component : axis) component /= length;
    }
    return std::abs(dot(basis[0], basis[1])) < 0.01f &&
           std::abs(dot(basis[0], basis[2])) < 0.01f &&
           std::abs(dot(basis[1], basis[2])) < 0.01f;
}

inline Matrix viewMatrix(const std::array<Axis, 3>& basis, const Axis& position)
{
    const auto& [right, up, forward] = basis;
    return {right[0], up[0], forward[0], 0.0f,
            right[1], up[1], forward[1], 0.0f,
            right[2], up[2], forward[2], 0.0f,
            -dot(right, position), -dot(up, position), -dot(forward, position), 1.0f};
}

inline bool projectionMatrix(float tanX, float tanY, float nearZ, float farZ, bool inverted, Matrix& result)
{
    if (!std::isfinite(tanX) || !std::isfinite(tanY) || !std::isfinite(nearZ) || !std::isfinite(farZ) ||
        tanX <= 0.0f || tanY <= 0.0f || nearZ <= 0.0f || (farZ > 0.0f && farZ <= nearZ)) return false;
    const float depthOffset = farZ > 0.0f ? nearZ / (farZ - nearZ) : 0.0f;
    const float a = inverted ? -depthOffset : 1.0f + depthOffset;
    const float b = nearZ * (1.0f + depthOffset) * (inverted ? 1.0f : -1.0f);
    result = {1.0f / tanX, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f / tanY, 0.0f, 0.0f,
              0.0f, 0.0f, a, 1.0f, 0.0f, 0.0f, b, 0.0f};
    return true;
}

class PresentBridge {
public:
    static constexpr size_t kFrameSlots = 4; // matches OptiScaler BUFFER_COUNT, <= provider ringSize (8)

    PresentBridge() = default;
    PresentBridge(const PresentBridge&) = delete;
    PresentBridge& operator=(const PresentBridge&) = delete;

    ~PresentBridge()
    {
        // If the queue can't establish completion and the device is still live,
        // preserve all submitted resources until process exit.
        if (state_ && !state_->drain()) (void)state_.release();
    }

    bool load(const wchar_t* providerPath, ID3D12CommandQueue* queue)
    {
        if (state_ || !providerPath || !providerPath[0] || !queue ||
            queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
        const std::wstring absoluteProviderPath = toAbsolutePath(providerPath);
        if (absoluteProviderPath.empty()) return false;
        auto state = std::make_unique<State>();
        state->loadedPath = absoluteProviderPath;
        state->module = LoadLibraryExW(absoluteProviderPath.c_str(), nullptr,
                                       LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!state->module) return false;
        const auto version = state->get<decltype(&OpenReflex_Latewarp_GetVersion)>("OpenReflex_Latewarp_GetVersion");
        state->create = state->get<decltype(state->create)>("OpenReflex_Latewarp_Create");
        state->evaluate = state->get<decltype(state->evaluate)>("OpenReflex_Latewarp_EvaluateFenced");
        state->retire = state->get<decltype(state->retire)>("OpenReflex_Latewarp_Retire");
        state->discard = state->get<decltype(state->discard)>("OpenReflex_Latewarp_Discard");
        state->destroy = state->get<decltype(state->destroy)>("OpenReflex_Latewarp_Destroy");
        if (!version || version() != OPEN_REFLEX_PROVIDER_ABI_VERSION || !state->create || !state->evaluate ||
            !state->retire || !state->discard || !state->destroy) return false;
        state->queue = queue;
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&state->device))) ||
            FAILED(state->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&state->fence)))) return false;
        state->fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!state->fenceEvent) return false;
        for (auto& slot : state->slots) {
            if (FAILED(state->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                             IID_PPV_ARGS(&slot.allocator))) ||
                FAILED(state->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(),
                                                        nullptr, IID_PPV_ARGS(&slot.commands))) ||
                FAILED(slot.commands->Close())) return false;
        }
        state_ = std::move(state);
        return true;
    }

    const std::wstring& loadedPath() const
    {
        static const std::wstring empty;
        return state_ ? state_->loadedPath : empty;
    }

    const char* lastFormatLabel() const
    {
        return state_ ? state_->formatLabel : "unknown";
    }

    const char* lastFailReason() const
    {
        return state_ ? state_->lastFailReason : "notLoaded";
    }

    bool apply(ID3D12CommandQueue* queue, const PresentFrame& frame)
    {
        if (!state_) return false;
        State& state = *state_;
        if (state.queue.Get() != queue || state.failed || !frame.backbuffer ||
            !frame.hudless.resource || !frame.depth.resource ||
            !frame.renderedWorldToView || !frame.targetWorldToView || !frame.viewToClip) {
            state.lastFailReason = state.failed ? "deviceFailed" : "invalidArgs";
            return false;
        }
        if (frame.hudless.resource == frame.backbuffer ||
            frame.depth.resource == frame.backbuffer ||
            frame.hudless.resource == frame.depth.resource) {
            state.lastFailReason = "aliasing";
            return false;
        }
        if (frame.ui.resource && (frame.ui.resource == frame.backbuffer ||
                                  frame.ui.resource == frame.hudless.resource ||
                                  frame.ui.resource == frame.depth.resource)) {
            state.lastFailReason = "aliasing";
            return false;
        }

        if (!state.retireCompleted()) {
            state.failed = true;
            state.lastFailReason = "deviceFailed";
            return false;
        }

        const auto desc = frame.backbuffer->GetDesc();
        const bool sdr = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                         desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
        const bool hdr = desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
        if ((!sdr && !hdr) || !matches2D(desc, desc.Width, desc.Height)) {
            state.lastFailReason = "formatUnsupported";
            return false;
        }

        const auto hudlessDesc = frame.hudless.resource->GetDesc();
        const auto depthDesc = frame.depth.resource->GetDesc();
        if (!matches2D(hudlessDesc, desc.Width, desc.Height) ||
            !matches2D(depthDesc, depthDesc.Width, depthDesc.Height) ||
            !isSupportedDepthFormat(depthDesc.Format)) {
            state.lastFailReason = "formatUnsupported";
            return false;
        }

        const auto sceneFormat = hudlessDesc.Format;
        const bool sceneTypeless = isTypelessColorFormat(sceneFormat);
        const bool sceneSrgb = isSrgbColorFormat(sceneFormat);
        if (!sceneTypeless && !sceneSrgb && sceneFormat != DXGI_FORMAT_R16G16B16A16_FLOAT) {
            state.lastFailReason = "formatUnsupported";
            return false;
        }
        if (hdr && sceneTypeless) {
            state.lastFailReason = "formatUnsupported";
            return false; // ambiguous encoding on linear HDR backbuffer
        }

        uint32_t colorFlags = 0;
        if (sdr) {
            colorFlags |= OPEN_REFLEX_COLOR_BACKBUFFER_SRGB | OPEN_REFLEX_COLOR_OUTPUT_SRGB;
            if (sceneTypeless || sceneSrgb) colorFlags |= OPEN_REFLEX_COLOR_HUDLESS_SRGB;
        } else if (sceneSrgb) {
            colorFlags |= OPEN_REFLEX_COLOR_HUDLESS_SRGB;
        }

        if (frame.ui.resource) {
            const auto uiDesc = frame.ui.resource->GetDesc();
            if (!matches2D(uiDesc, desc.Width, desc.Height)) {
                state.lastFailReason = "formatUnsupported";
                return false;
            }
            const auto uiFormat = uiDesc.Format;
            const bool uiTypeless = isTypelessColorFormat(uiFormat);
            const bool uiSrgb = isSrgbColorFormat(uiFormat);
            const bool uiLinear = uiFormat == DXGI_FORMAT_R8G8B8A8_UNORM ||
                                  uiFormat == DXGI_FORMAT_B8G8R8A8_UNORM ||
                                  uiFormat == DXGI_FORMAT_R16G16B16A16_FLOAT;
            if (!uiTypeless && !uiSrgb && !uiLinear) {
                state.lastFailReason = "formatUnsupported";
                return false;
            }
            if (hdr && uiTypeless) {
                state.lastFailReason = "formatUnsupported";
                return false;
            }
            if (uiSrgb || (sdr && uiTypeless)) colorFlags |= OPEN_REFLEX_COLOR_UI_SRGB;
        }

        if (!state.ensureBuffers(desc)) {
            state.lastFailReason = "drainOrResize";
            return false;
        }

        const size_t slotIdx = state.acquireSlot();
        if (slotIdx == kFrameSlots) {
            state.lastFailReason = "ringFull";
            return false; // all ring slots still executing on GPU
        }
        FrameSlot& slot = state.slots[slotIdx];

        if (FAILED(slot.allocator->Reset()) || FAILED(slot.commands->Reset(slot.allocator.Get(), nullptr))) {
            state.lastFailReason = "cmdResetFailed";
            return false;
        }

        auto* cmd = slot.commands.Get();
        transition(cmd, frame.backbuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd->CopyResource(slot.backbufferCopy.Get(), frame.backbuffer);
        transition(cmd, slot.backbufferCopy.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        const bool transitionHudless = needsShaderReadBarrier(frame.hudless.state);
        const bool transitionDepth = needsShaderReadBarrier(frame.depth.state);
        const bool transitionUi = frame.ui.resource && needsShaderReadBarrier(frame.ui.state);
        if (transitionHudless) {
            transition(cmd, frame.hudless.resource, frame.hudless.state,
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        if (transitionDepth) {
            transition(cmd, frame.depth.resource, frame.depth.state,
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        if (transitionUi) {
            transition(cmd, frame.ui.resource, frame.ui.state,
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }

        OpenReflexLatewarpEvalDesc eval{};
        eval.structSize = sizeof(eval);
        eval.width = static_cast<uint32_t>(desc.Width);
        eval.height = desc.Height;
        eval.depthWidth = static_cast<uint32_t>(depthDesc.Width);
        eval.depthHeight = depthDesc.Height;
        eval.hudless = frame.hudless.resource;
        eval.depth = frame.depth.resource;
        eval.output = slot.output.Get();
        eval.backbuffer = slot.backbufferCopy.Get();
        eval.uiColorAlpha = frame.ui.resource;
        eval.targetWorldToView = frame.targetWorldToView;
        eval.renderedWorldToView = frame.renderedWorldToView;
        eval.targetViewToClip = eval.renderedViewToClip = frame.viewToClip;
        eval.depthInverted = frame.invertedDepth ? 1u : 0u;
        eval.premultipliedUiAlpha = frame.premultipliedUi ? 1u : 0u;
        eval.hdrOutput = hdr ? 1u : 0u;
        eval.holeFillMode = OPEN_REFLEX_HOLE_FILL_NEIGHBOR_INPAINT;
        eval.frameId = frame.frameId;
        eval.colorFlags = colorFlags;

        slot.token = {};
        if (state.evaluate(state.provider, cmd, &eval, &slot.token) != 0) {
            if (slot.token.valid) state.discard(state.provider, &slot.token);
            slot.token = {};
            state.lastFailReason = "providerError";
            (void)cmd->Close();
            return false;
        }

        if (transitionHudless) {
            transition(cmd, frame.hudless.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                       frame.hudless.state);
        }
        if (transitionDepth) {
            transition(cmd, frame.depth.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                       frame.depth.state);
        }
        if (transitionUi) {
            transition(cmd, frame.ui.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                       frame.ui.state);
        }
        transition(cmd, slot.backbufferCopy.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        transition(cmd, slot.output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(cmd, frame.backbuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        cmd->CopyResource(frame.backbuffer, slot.output.Get());
        transition(cmd, slot.output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transition(cmd, frame.backbuffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);

        if (FAILED(cmd->Close())) {
            if (slot.token.valid) state.discard(state.provider, &slot.token);
            slot.token = {};
            state.lastFailReason = "cmdCloseFailed";
            return false;
        }

        slot.inputs[0] = frame.hudless.resource;
        slot.inputs[1] = frame.depth.resource;
        slot.inputs[2] = frame.ui.resource;
        ID3D12CommandList* lists[] = {cmd};
        queue->ExecuteCommandLists(1, lists);

        const uint64_t fenceVal = state.nextFence++;
        slot.fenceValue = fenceVal;
        state.nextSlot = (slotIdx + 1u) % kFrameSlots;
        state.formatLabel = desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? "HDR-FP16"
                          : desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM     ? "SDR-BGRA8"
                                                                          : "SDR-RGBA8";
        if (FAILED(queue->Signal(state.fence.Get(), fenceVal))) {
            // The warp command list is already executing on the queue and mutating backbuffer,
            // so return true to prevent OptiScaler's fallback from double-warping this frame,
            // and halt future submissions until drain()/destruction.
            state.unsignaledFence = fenceVal;
            state.failed = true;
            state.lastFailReason = "signalFailed";
        } else {
            state.lastFailReason = "ok";
        }
        return true;
    }

private:
    using Texture = Microsoft::WRL::ComPtr<ID3D12Resource>;

    static bool isTypelessColorFormat(DXGI_FORMAT format)
    {
        return format == DXGI_FORMAT_R8G8B8A8_TYPELESS || format == DXGI_FORMAT_B8G8R8A8_TYPELESS;
    }

    static bool isSrgbColorFormat(DXGI_FORMAT format)
    {
        return format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    }

    static DXGI_FORMAT typelessCopyFormat(DXGI_FORMAT format)
    {
        switch (format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
            return DXGI_FORMAT_R8G8B8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
            return DXGI_FORMAT_B8G8R8A8_TYPELESS;
        default:
            return format;
        }
    }

    static bool isSupportedDepthFormat(DXGI_FORMAT format)
    {
        switch (format) {
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
            return true;
        default:
            return false;
        }
    }

    static bool matches2D(const D3D12_RESOURCE_DESC& desc, uint64_t width, uint32_t height)
    {
        return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.Width == width &&
               desc.Height == height && width > 0 && width <= 8192 && height > 0 && height <= 8192 &&
               desc.DepthOrArraySize == 1 && desc.MipLevels == 1 && desc.SampleDesc.Count == 1;
    }

    static bool needsShaderReadBarrier(D3D12_RESOURCE_STATES state)
    {
        // D3D12_RESOURCE_STATE_COMMON is 0, so it always triggers an explicit transition.
        // Combined read-only states that already include NON_PIXEL_SHADER_RESOURCE need no barrier.
        return (state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0;
    }

    static void transition(ID3D12GraphicsCommandList* cmd, ID3D12Resource* resource,
                           D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
        if (!resource || before == after) return;
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        cmd->ResourceBarrier(1, &barrier);
    }

    struct FrameSlot {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> commands;
        Texture backbufferCopy;
        Texture output;
        Texture inputs[3];
        OpenReflexLatewarpToken token{};
        uint64_t fenceValue = 0;

        bool busy() const { return fenceValue != 0 || token.valid != 0; }
    };

    struct State {
        HMODULE module = nullptr;
        std::wstring loadedPath;
        const char* formatLabel = "unknown";
        const char* lastFailReason = "none";
        decltype(&OpenReflex_Latewarp_Create) create = nullptr;
        decltype(&OpenReflex_Latewarp_EvaluateFenced) evaluate = nullptr;
        decltype(&OpenReflex_Latewarp_Retire) retire = nullptr;
        decltype(&OpenReflex_Latewarp_Discard) discard = nullptr;
        decltype(&OpenReflex_Latewarp_Destroy) destroy = nullptr;
        OpenReflexLatewarpHandle provider = nullptr;
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        HANDLE fenceEvent = nullptr;
        FrameSlot slots[kFrameSlots];
        DXGI_FORMAT bufferFormat = DXGI_FORMAT_UNKNOWN;
        uint32_t bufferWidth = 0;
        uint32_t bufferHeight = 0;
        uint64_t nextFence = 1;
        uint64_t unsignaledFence = 0;
        size_t nextSlot = 0;
        bool failed = false;

        ~State()
        {
            if (provider) destroy(provider);
            if (fenceEvent) CloseHandle(fenceEvent);
            if (module) FreeLibrary(module);
        }

        template<typename T>
        T get(const char* name) { return reinterpret_cast<T>(GetProcAddress(module, name)); }

        bool anyBusy() const
        {
            for (const auto& slot : slots) {
                if (slot.busy()) return true;
            }
            return false;
        }

        size_t acquireSlot() const
        {
            for (size_t probe = 0; probe < kFrameSlots; ++probe) {
                const size_t idx = (nextSlot + probe) % kFrameSlots;
                if (!slots[idx].busy()) return idx;
            }
            return kFrameSlots;
        }

        bool retireCompleted()
        {
            const uint64_t completed = fence->GetCompletedValue();
            if (completed == UINT64_MAX) return false;
            for (auto& slot : slots) {
                if (slot.fenceValue != 0 && completed >= slot.fenceValue) {
                    if (slot.token.valid && provider) retire(provider, &slot.token);
                    slot.token = {};
                    slot.fenceValue = 0;
                    for (auto& resource : slot.inputs) resource.Reset();
                }
            }
            return true;
        }

        bool drain(DWORD timeoutMs = 5000)
        {
            if (!anyBusy()) return true;
            if (FAILED(device->GetDeviceRemovedReason())) {
                for (auto& slot : slots) {
                    slot.token = {};
                    slot.fenceValue = 0;
                    for (auto& resource : slot.inputs) resource.Reset();
                }
                return true;
            }
            if (unsignaledFence != 0) {
                if (FAILED(queue->Signal(fence.Get(), unsignaledFence))) {
                    return FAILED(device->GetDeviceRemovedReason());
                }
                unsignaledFence = 0;
            }
            if (!retireCompleted()) {
                return FAILED(device->GetDeviceRemovedReason());
            }
            uint64_t target = 0;
            for (const auto& slot : slots) {
                if (slot.fenceValue > target) target = slot.fenceValue;
            }
            if (target > 0) {
                if (!fenceEvent) return false;
                ResetEvent(fenceEvent);
                if (FAILED(fence->SetEventOnCompletion(target, fenceEvent))) {
                    return FAILED(device->GetDeviceRemovedReason());
                }
                const DWORD waitResult = WaitForSingleObject(fenceEvent, timeoutMs);
                if (waitResult != WAIT_OBJECT_0) {
                    return FAILED(device->GetDeviceRemovedReason());
                }
                if (!retireCompleted()) {
                    return FAILED(device->GetDeviceRemovedReason());
                }
            }
            return !anyBusy();
        }

        bool ensureBuffers(D3D12_RESOURCE_DESC desc)
        {
            if (provider && bufferWidth == static_cast<uint32_t>(desc.Width) &&
                bufferHeight == desc.Height && bufferFormat == desc.Format) {
                return true;
            }
            // Wait for and retire every in-flight slot before destroying provider or swapping buffers.
            if (anyBusy() && !drain()) return false;

            D3D12_FEATURE_DATA_FORMAT_SUPPORT support{desc.Format};
            if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
                (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) == 0) {
                return false;
            }

            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            desc.Alignment = 0;

            std::array<Texture, kFrameSlots> newOutputs;
            std::array<Texture, kFrameSlots> newCopies;
            D3D12_RESOURCE_DESC outDesc = desc;
            outDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            D3D12_RESOURCE_DESC copyDesc = desc;
            copyDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
            copyDesc.Format = typelessCopyFormat(desc.Format);

            for (size_t i = 0; i < kFrameSlots; ++i) {
                if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &outDesc,
                                                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                           IID_PPV_ARGS(&newOutputs[i]))) ||
                    FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &copyDesc,
                                                           D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                           IID_PPV_ARGS(&newCopies[i])))) {
                    return false;
                }
            }

            const OpenReflexLatewarpCreateDesc createDesc{
                device.Get(), static_cast<uint32_t>(desc.Width), desc.Height};
            OpenReflexLatewarpHandle newProvider = nullptr;
            if (create(&createDesc, &newProvider) != 0 || !newProvider) return false;

            if (provider) destroy(provider);
            provider = newProvider;
            for (size_t i = 0; i < kFrameSlots; ++i) {
                slots[i].output = std::move(newOutputs[i]);
                slots[i].backbufferCopy = std::move(newCopies[i]);
            }
            bufferWidth = static_cast<uint32_t>(desc.Width);
            bufferHeight = desc.Height;
            bufferFormat = desc.Format;
            return true;
        }
    };

    std::unique_ptr<State> state_;
};

} // namespace open_reflex::optiscaler
