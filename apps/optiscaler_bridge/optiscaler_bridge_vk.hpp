#pragma once

#include "open_reflex/latewarp_provider_vk.h"

#include <windows.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace open_reflex::optiscaler::vk {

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

inline std::wstring parentDirectory(const std::wstring& path)
{
    const size_t sep = path.find_last_of(L"\\/");
    return sep == std::wstring::npos ? std::wstring{} : path.substr(0, sep);
}

inline bool fileExists(const std::wstring& path)
{
    if (path.empty()) return false;
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

inline bool dirHasGatherSpirv(const std::wstring& dir)
{
    if (dir.empty()) return false;
    const DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) return false;
    std::wstring gather = dir;
    if (gather.back() != L'\\' && gather.back() != L'/') gather.push_back(L'\\');
    gather += L"latewarp_gather.comp.spv";
    return fileExists(gather);
}

// Checks explicit env var first, then <moduleDir>\<dllFileName>, then <moduleDir>\open_reflex\<dllFileName>.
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

// Checks explicit env var first, then <dllDir>\shaders, <moduleDir>\shaders, and <moduleDir>\open_reflex\shaders.
inline std::wstring resolveSpirvDirPath(const wchar_t* envVarName, const std::wstring& resolvedDllPath,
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

    std::vector<std::wstring> candidates;
    const std::wstring dllDir = parentDirectory(resolvedDllPath);
    if (!dllDir.empty()) candidates.push_back(dllDir + L"\\shaders");
    const std::wstring modDir = currentModuleDirectory(callerAddress);
    if (!modDir.empty()) {
        const std::wstring c1 = modDir + L"\\shaders";
        const std::wstring c2 = modDir + L"\\open_reflex\\shaders";
        if (candidates.empty() || candidates.front() != c1) candidates.push_back(c1);
        if (candidates.empty() || candidates.front() != c2) candidates.push_back(c2);
    }

    for (const auto& candidate : candidates) {
        searchedPaths.push_back(candidate);
        if (dirHasGatherSpirv(candidate)) return candidate;
    }
    return {};
}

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

struct PresentFrameVk {
    VkImageView backbuffer = VK_NULL_HANDLE;
    VkImageView hudless = VK_NULL_HANDLE;
    VkImageView depth = VK_NULL_HANDLE;
    VkImageView ui = VK_NULL_HANDLE;
    VkImageLayout inputLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depthWidth = 0;
    uint32_t depthHeight = 0;
    const float* renderedWorldToView = nullptr;
    const float* targetWorldToView = nullptr;
    const float* viewToClip = nullptr;
    uint32_t frameId = 0;
    bool invertedDepth = true;
    bool hdrOutput = false;
    bool premultipliedUi = false;
};

// Opt-in bridge between OptiScaler's Reprojection_Vk and open_latewarp_provider_vk (ABI v2).
// Records directly onto the caller's VkCommandBuffer and ties each token to the caller's
// command-buffer slot fence (`0..kMaxSlots-1`). Callers MUST:
//   - call retireSlot(slot) only after that slot's VkFence has signaled,
//   - call discardSlot(slot) if a recorded command buffer is dropped unsubmitted or fails submit,
//   - call resetProvider() or destroy the bridge only after vkDeviceWaitIdle / all slot fences signal.
class PresentBridgeVk {
public:
    static constexpr size_t kMaxSlots = 4; // matches OptiScaler BUFFER_COUNT, <= OPEN_REFLEX_PROVIDER_VK_RING_SIZE
    static constexpr VkFormat kOutputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;

    PresentBridgeVk() = default;
    PresentBridgeVk(const PresentBridgeVk&) = delete;
    PresentBridgeVk& operator=(const PresentBridgeVk&) = delete;

    ~PresentBridgeVk() { shutdown(); }

    bool load(const wchar_t* providerPath,
              const wchar_t* spirvDirPath,
              VkPhysicalDevice physicalDevice,
              VkDevice device,
              PFN_vkGetDeviceProcAddr getDeviceProcAddr,
              PFN_vkGetPhysicalDeviceMemoryProperties getMemoryProperties,
              PFN_vkGetPhysicalDeviceProperties getPhysicalDeviceProperties,
              bool hasBufferInt64Atomics)
    {
        if (state_ || !providerPath || !providerPath[0] || !spirvDirPath || !spirvDirPath[0] ||
            physicalDevice == VK_NULL_HANDLE || device == VK_NULL_HANDLE ||
            !getDeviceProcAddr || !getMemoryProperties) {
            return false;
        }

        const std::wstring absProvider = toAbsolutePath(providerPath);
        const std::wstring absSpirvDir = toAbsolutePath(spirvDirPath);
        if (absProvider.empty() || absSpirvDir.empty()) return false;

        auto state = std::make_unique<State>();
        state->loadedPath = absProvider;
        state->loadedSpirvDir = absSpirvDir;
        state->module = LoadLibraryExW(absProvider.c_str(), nullptr,
                                       LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!state->module) return false;

        const auto version = state->get<decltype(&OpenReflex_LatewarpVk_GetVersion)>("OpenReflex_LatewarpVk_GetVersion");
        state->create = state->get<decltype(state->create)>("OpenReflex_LatewarpVk_Create");
        state->destroy = state->get<decltype(state->destroy)>("OpenReflex_LatewarpVk_Destroy");
        state->evaluate = state->get<decltype(state->evaluate)>("OpenReflex_LatewarpVk_EvaluateFenced");
        state->retire = state->get<decltype(state->retire)>("OpenReflex_LatewarpVk_Retire");
        state->discard = state->get<decltype(state->discard)>("OpenReflex_LatewarpVk_Discard");
        if (!version || version() != OPEN_REFLEX_PROVIDER_VK_ABI_VERSION ||
            !state->create || !state->destroy || !state->evaluate || !state->retire || !state->discard) {
            return false;
        }

        // Load precompiled SPIR-V matching kOutputFormat (default RGBA16F variant names from Open Reflex CMake).
        std::wstring dir = absSpirvDir;
        if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir.push_back(L'\\');
        if (!readSpirvFile(dir + L"latewarp_gather.comp.spv", state->gatherSpv)) return false;

        const bool have64 = hasBufferInt64Atomics &&
                            readSpirvFile(dir + L"latewarp_scatter.comp.spv", state->scatterSpv) &&
                            readSpirvFile(dir + L"latewarp_resolve.comp.spv", state->resolveSpv);
        if (!have64) {
            state->scatterSpv.clear();
            state->resolveSpv.clear();
        }

        const bool have32 = readSpirvFile(dir + L"latewarp_scatter32_depth.comp.spv", state->scatter32DepthSpv) &&
                            readSpirvFile(dir + L"latewarp_scatter32_coord.comp.spv", state->scatter32CoordSpv) &&
                            readSpirvFile(dir + L"latewarp_resolve32.comp.spv", state->resolve32Spv);
        if (!have32) {
            state->scatter32DepthSpv.clear();
            state->scatter32CoordSpv.clear();
            state->resolve32Spv.clear();
        }

        if (!have64 && !have32) return false;

        VkFormatProperties fmtProps{};
        vkGetPhysicalDeviceFormatProperties(physicalDevice, kOutputFormat, &fmtProps);
        constexpr VkFormatFeatureFlags required =
            VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
        if ((fmtProps.optimalTilingFeatures & required) != required) return false;

        state->physicalDevice = physicalDevice;
        state->device = device;
        state->getDeviceProcAddr = getDeviceProcAddr;
        state->getMemoryProperties = getMemoryProperties;
        state->getPhysicalDeviceProperties = getPhysicalDeviceProperties;
        state->hasBufferInt64Atomics = have64;
        state_ = std::move(state);
        return true;
    }

    bool loaded() const { return state_ != nullptr; }
    bool usingScatter64() const { return state_ && state_->hasBufferInt64Atomics; }
    const std::wstring& loadedPath() const
    {
        static const std::wstring empty;
        return state_ ? state_->loadedPath : empty;
    }
    const std::wstring& loadedSpirvDir() const
    {
        static const std::wstring empty;
        return state_ ? state_->loadedSpirvDir : empty;
    }
    const char* lastFailReason() const
    {
        return state_ ? state_->lastFailReason : "notLoaded";
    }

    void shutdown()
    {
        if (!state_) return;
        state_->retireAll();
        state_->destroyProviderAndImages();
        state_.reset();
    }

    // Call only after the device is idle (e.g., ReleaseSwapchainResources).
    void resetProvider()
    {
        if (!state_) return;
        state_->retireAll();
        state_->destroyProviderAndImages();
    }

    // Call only after the VkFence associated with `slotIndex` has signaled.
    void retireSlot(size_t slotIndex)
    {
        if (!state_ || slotIndex >= kMaxSlots) return;
        Slot& slot = state_->slots[slotIndex];
        if (slot.token.valid && state_->provider) {
            state_->retire(state_->provider, &slot.token);
        }
        slot.token = {};
    }

    // Call if the command buffer recorded for `slotIndex` was dropped unsubmitted or vkQueueSubmit failed.
    void discardSlot(size_t slotIndex)
    {
        if (!state_ || slotIndex >= kMaxSlots) return;
        Slot& slot = state_->slots[slotIndex];
        if (slot.token.valid && state_->provider) {
            state_->discard(state_->provider, &slot.token);
        }
        slot.token = {};
    }

    // Output image for `slotIndex` in VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL after a successful record().
    VkImage outputImage(size_t slotIndex) const
    {
        if (!state_ || slotIndex >= kMaxSlots) return VK_NULL_HANDLE;
        return state_->slots[slotIndex].outputImage;
    }

    // Records the Open Reflex Vulkan warp into `cmd` using `slotIndex`'s output image.
    // Input views must already be in `frame.inputLayout` (SHADER_READ_ONLY_OPTIMAL or GENERAL).
    // Leaves outputImage(slotIndex) in VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL.
    bool record(VkCommandBuffer cmd, size_t slotIndex, const PresentFrameVk& frame)
    {
        if (!state_) return false;
        State& state = *state_;
        if (cmd == VK_NULL_HANDLE || slotIndex >= kMaxSlots ||
            frame.hudless == VK_NULL_HANDLE || frame.depth == VK_NULL_HANDLE ||
            frame.backbuffer == VK_NULL_HANDLE ||
            !frame.renderedWorldToView || !frame.targetWorldToView || !frame.viewToClip ||
            frame.width == 0 || frame.height == 0 || frame.width > 8192u || frame.height > 8192u ||
            (frame.inputLayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
             frame.inputLayout != VK_IMAGE_LAYOUT_GENERAL)) {
            state.lastFailReason = "invalidArgs";
            return false;
        }
        if (frame.hudless == frame.depth || frame.depth == frame.backbuffer ||
            (frame.ui != VK_NULL_HANDLE &&
             (frame.ui == frame.hudless || frame.ui == frame.depth || frame.ui == frame.backbuffer))) {
            state.lastFailReason = "aliasing";
            return false;
        }
        // Reject non-finite matrix entries early so bad camera data falls back cleanly.
        for (size_t i = 0; i < 16; ++i) {
            if (!std::isfinite(frame.renderedWorldToView[i]) ||
                !std::isfinite(frame.targetWorldToView[i]) ||
                !std::isfinite(frame.viewToClip[i])) {
                state.lastFailReason = "nonFiniteMatrix";
                return false;
            }
        }

        if (state.slots[slotIndex].token.valid) {
            state.lastFailReason = "slotBusy";
            return false;
        }
        if (!state.ensureResources(frame.width, frame.height)) {
            state.lastFailReason = state.anyBusy() ? "resizeBlocked" : "providerError";
            return false;
        }

        Slot& slot = state.slots[slotIndex];
        const VkImageLayout prevLayout = slot.outputLayout;
        if (prevLayout != VK_IMAGE_LAYOUT_GENERAL) {
            barrierImage(cmd, slot.outputImage, prevLayout, VK_IMAGE_LAYOUT_GENERAL,
                         prevLayout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                                                                 : VK_PIPELINE_STAGE_TRANSFER_BIT,
                         prevLayout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_TRANSFER_READ_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
            slot.outputLayout = VK_IMAGE_LAYOUT_GENERAL;
        }

        OpenReflexLatewarpVkEvalDesc eval{};
        eval.structSize = sizeof(eval);
        eval.width = frame.width;
        eval.height = frame.height;
        eval.depthWidth = frame.depthWidth ? frame.depthWidth : frame.width;
        eval.depthHeight = frame.depthHeight ? frame.depthHeight : frame.height;
        eval.hudless = frame.hudless;
        eval.depth = frame.depth;
        eval.output = slot.outputView;
        eval.backbuffer = frame.backbuffer;
        eval.uiColorAlpha = frame.ui;
        eval.inputLayout = frame.inputLayout;
        eval.outputLayout = VK_IMAGE_LAYOUT_GENERAL;
        eval.outputFormat = kOutputFormat;
        eval.targetWorldToView = frame.targetWorldToView;
        eval.renderedWorldToView = frame.renderedWorldToView;
        eval.targetViewToClip = eval.renderedViewToClip = frame.viewToClip;
        eval.depthInverted = frame.invertedDepth ? 1u : 0u;
        eval.premultipliedUiAlpha = frame.premultipliedUi ? 1u : 0u;
        eval.isRenderedFrame = 0u;
        eval.holeFillMode = OPEN_REFLEX_VK_HOLE_FILL_NEIGHBOR_INPAINT;
        eval.frameId = frame.frameId;
        eval.hdrOutput = frame.hdrOutput ? 1u : 0u;
        eval.colorFlags = 0u;

        slot.token = {};
        if (state.evaluate(state.provider, cmd, &eval, &slot.token) != 0) {
            if (slot.token.valid) state.discard(state.provider, &slot.token);
            slot.token = {};
            state.lastFailReason = "providerError";
            return false;
        }

        barrierImage(cmd, slot.outputImage, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        slot.outputLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        state.lastFailReason = "ok";
        return true;
    }

private:
    static bool readSpirvFile(const std::wstring& path, std::vector<uint32_t>& out)
    {
        out.clear();
        FILE* file = nullptr;
        if (_wfopen_s(&file, path.c_str(), L"rb") != 0 || !file) return false;
        if (std::fseek(file, 0, SEEK_END) != 0) {
            std::fclose(file);
            return false;
        }
        const long byteSize = std::ftell(file);
        if (byteSize <= 0 || byteSize > (16L * 1024L * 1024L) || (byteSize % 4L) != 0 ||
            std::fseek(file, 0, SEEK_SET) != 0) {
            std::fclose(file);
            return false;
        }
        out.resize(static_cast<size_t>(byteSize) / sizeof(uint32_t));
        const size_t readBytes = std::fread(out.data(), 1, static_cast<size_t>(byteSize), file);
        std::fclose(file);
        if (readBytes != static_cast<size_t>(byteSize) || out.empty() || out[0] != 0x07230203u) {
            out.clear();
            return false;
        }
        return true;
    }

    static void barrierImage(VkCommandBuffer cmd, VkImage image,
                             VkImageLayout oldLayout, VkImageLayout newLayout,
                             VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                             VkPipelineStageFlags dstStage, VkAccessFlags dstAccess)
    {
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcAccessMask = srcAccess;
        barrier.dstAccessMask = dstAccess;
        barrier.oldLayout = oldLayout;
        barrier.newLayout = newLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    struct Slot {
        VkImage outputImage = VK_NULL_HANDLE;
        VkDeviceMemory outputMemory = VK_NULL_HANDLE;
        VkImageView outputView = VK_NULL_HANDLE;
        VkImageLayout outputLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        OpenReflexLatewarpVkToken token{};
    };

    struct State {
        HMODULE module = nullptr;
        std::wstring loadedPath;
        std::wstring loadedSpirvDir;
        const char* lastFailReason = "none";
        decltype(&OpenReflex_LatewarpVk_Create) create = nullptr;
        decltype(&OpenReflex_LatewarpVk_Destroy) destroy = nullptr;
        decltype(&OpenReflex_LatewarpVk_EvaluateFenced) evaluate = nullptr;
        decltype(&OpenReflex_LatewarpVk_Retire) retire = nullptr;
        decltype(&OpenReflex_LatewarpVk_Discard) discard = nullptr;

        VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
        VkDevice device = VK_NULL_HANDLE;
        PFN_vkGetDeviceProcAddr getDeviceProcAddr = nullptr;
        PFN_vkGetPhysicalDeviceMemoryProperties getMemoryProperties = nullptr;
        PFN_vkGetPhysicalDeviceProperties getPhysicalDeviceProperties = nullptr;
        bool hasBufferInt64Atomics = false;

        std::vector<uint32_t> gatherSpv;
        std::vector<uint32_t> scatterSpv;
        std::vector<uint32_t> resolveSpv;
        std::vector<uint32_t> scatter32DepthSpv;
        std::vector<uint32_t> scatter32CoordSpv;
        std::vector<uint32_t> resolve32Spv;

        OpenReflexLatewarpVkHandle provider = nullptr;
        uint32_t width = 0;
        uint32_t height = 0;
        Slot slots[kMaxSlots]{};

        ~State()
        {
            destroyProviderAndImages();
            if (module) FreeLibrary(module);
        }

        template<typename T>
        T get(const char* name) { return reinterpret_cast<T>(GetProcAddress(module, name)); }

        bool anyBusy() const
        {
            for (const auto& slot : slots) {
                if (slot.token.valid) return true;
            }
            return false;
        }

        void retireAll()
        {
            if (!provider) {
                for (auto& slot : slots) slot.token = {};
                return;
            }
            for (auto& slot : slots) {
                if (slot.token.valid) {
                    retire(provider, &slot.token);
                    slot.token = {};
                }
            }
        }

        void destroySlotImage(Slot& slot)
        {
            if (slot.outputView != VK_NULL_HANDLE) vkDestroyImageView(device, slot.outputView, nullptr);
            if (slot.outputImage != VK_NULL_HANDLE) vkDestroyImage(device, slot.outputImage, nullptr);
            if (slot.outputMemory != VK_NULL_HANDLE) vkFreeMemory(device, slot.outputMemory, nullptr);
            slot.outputView = VK_NULL_HANDLE;
            slot.outputImage = VK_NULL_HANDLE;
            slot.outputMemory = VK_NULL_HANDLE;
            slot.outputLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        }

        void destroyProviderAndImages()
        {
            if (provider) {
                destroy(provider);
                provider = nullptr;
            }
            for (auto& slot : slots) destroySlotImage(slot);
            width = 0;
            height = 0;
        }

        bool createSlotImage(Slot& dst, uint32_t w, uint32_t h)
        {
            VkImageCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            info.imageType = VK_IMAGE_TYPE_2D;
            info.format = kOutputFormat;
            info.extent = {w, h, 1};
            info.mipLevels = 1;
            info.arrayLayers = 1;
            info.samples = VK_SAMPLE_COUNT_1_BIT;
            info.tiling = VK_IMAGE_TILING_OPTIMAL;
            info.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (vkCreateImage(device, &info, nullptr, &dst.outputImage) != VK_SUCCESS) return false;

            VkMemoryRequirements req{};
            vkGetImageMemoryRequirements(device, dst.outputImage, &req);
            VkPhysicalDeviceMemoryProperties memProps{};
            getMemoryProperties(physicalDevice, &memProps);
            uint32_t typeIndex = UINT32_MAX;
            for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
                if ((req.memoryTypeBits & (1u << i)) != 0u &&
                    (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0u) {
                    typeIndex = i;
                    break;
                }
            }
            if (typeIndex == UINT32_MAX) {
                destroySlotImage(dst);
                return false;
            }

            VkMemoryAllocateInfo alloc{};
            alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            alloc.allocationSize = req.size;
            alloc.memoryTypeIndex = typeIndex;
            if (vkAllocateMemory(device, &alloc, nullptr, &dst.outputMemory) != VK_SUCCESS ||
                vkBindImageMemory(device, dst.outputImage, dst.outputMemory, 0) != VK_SUCCESS) {
                destroySlotImage(dst);
                return false;
            }

            VkImageViewCreateInfo viewInfo{};
            viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            viewInfo.image = dst.outputImage;
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.format = kOutputFormat;
            viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            if (vkCreateImageView(device, &viewInfo, nullptr, &dst.outputView) != VK_SUCCESS) {
                destroySlotImage(dst);
                return false;
            }
            dst.outputLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            return true;
        }

        bool ensureResources(uint32_t w, uint32_t h)
        {
            if (provider && width == w && height == h) return true;
            // Refuse to destroy live provider/output images while any slot has an unretired token.
            if (anyBusy()) return false;

            Slot newSlots[kMaxSlots]{};
            for (size_t i = 0; i < kMaxSlots; ++i) {
                if (!createSlotImage(newSlots[i], w, h)) {
                    for (auto& s : newSlots) destroySlotImage(s);
                    return false;
                }
            }

            OpenReflexLatewarpVkCreateDesc ci{};
            ci.structSize = sizeof(ci);
            ci.maxWidth = w;
            ci.maxHeight = h;
            ci.physicalDevice = physicalDevice;
            ci.device = device;
            ci.getDeviceProcAddr = getDeviceProcAddr;
            ci.getMemoryProperties = getMemoryProperties;
            ci.getPhysicalDeviceProperties = getPhysicalDeviceProperties;
            ci.gatherSpirv = gatherSpv.data();
            ci.gatherSpirvSizeBytes = gatherSpv.size() * sizeof(uint32_t);
            if (hasBufferInt64Atomics && !scatterSpv.empty() && !resolveSpv.empty()) {
                ci.scatterSpirv = scatterSpv.data();
                ci.scatterSpirvSizeBytes = scatterSpv.size() * sizeof(uint32_t);
                ci.resolveSpirv = resolveSpv.data();
                ci.resolveSpirvSizeBytes = resolveSpv.size() * sizeof(uint32_t);
                ci.hasBufferInt64Atomics = 1u;
            }
            if (!scatter32DepthSpv.empty() && !scatter32CoordSpv.empty() && !resolve32Spv.empty()) {
                ci.scatter32DepthSpirv = scatter32DepthSpv.data();
                ci.scatter32DepthSpirvSizeBytes = scatter32DepthSpv.size() * sizeof(uint32_t);
                ci.scatter32CoordSpirv = scatter32CoordSpv.data();
                ci.scatter32CoordSpirvSizeBytes = scatter32CoordSpv.size() * sizeof(uint32_t);
                ci.resolve32Spirv = resolve32Spv.data();
                ci.resolve32SpirvSizeBytes = resolve32Spv.size() * sizeof(uint32_t);
            }
            ci.forceScatter32 = ci.hasBufferInt64Atomics ? 0u : 1u;
            ci.outputFormat = kOutputFormat;
            ci.allowFormatlessBgra8 = 0u;

            OpenReflexLatewarpVkHandle newProvider = nullptr;
            if (create(&ci, &newProvider) != 0 || !newProvider) {
                for (auto& s : newSlots) destroySlotImage(s);
                return false;
            }

            destroyProviderAndImages();
            provider = newProvider;
            for (size_t i = 0; i < kMaxSlots; ++i) slots[i] = newSlots[i];
            width = w;
            height = h;
            return true;
        }
    };

    std::unique_ptr<State> state_;
};

} // namespace open_reflex::optiscaler::vk
