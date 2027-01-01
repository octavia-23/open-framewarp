#include "open_reflex/latewarp_provider_vk.h"
#include "open_reflex/vulkan_backend.hpp"

#include <cstring>
#include <memory>
#include <mutex>
#include <string>

struct OpenReflexLatewarpVkHandle_T {
    std::mutex mutex;
    open_reflex::VulkanFrameWarp backend;
    uint32_t maxWidth = 0;
    uint32_t maxHeight = 0;
    VkFormat outputFormat = VK_FORMAT_UNDEFINED;
    uint64_t activeTokenIds[OPEN_REFLEX_PROVIDER_VK_RING_SIZE] = {};
    std::string lastError;
};

namespace {

thread_local std::string g_lastVkCreateError;
thread_local std::string g_lastVkHandleError;

static_assert(OPEN_REFLEX_PROVIDER_VK_RING_SIZE == open_reflex::VulkanFrameWarp::ringSize(),
              "Vulkan provider ABI ring size must match VulkanFrameWarp::ringSize()");
static_assert(sizeof(OpenReflexLatewarpVkMatrices) == sizeof(open_reflex::WarpMatrixBuffer),
              "OpenReflexLatewarpVkMatrices must match 128-byte WarpMatrixBuffer");

open_reflex::Mat4 loadMat4(const float* p)
{
    open_reflex::Mat4 m{};
    std::memcpy(m.m.data(), p, sizeof(float) * 16);
    return m;
}

open_reflex::WarpFrameToken toInternalToken(const OpenReflexLatewarpVkToken& t)
{
    open_reflex::WarpFrameToken w{};
    w.tokenId = t.tokenId;
    w.slot = t.slot;
    w.scatterGen = t.scatterGen;
    w.isScatter = (t.flags & OPEN_REFLEX_VK_TOKEN_IS_SCATTER) != 0u;
    w.isPassthrough = (t.flags & OPEN_REFLEX_VK_TOKEN_IS_PASSTHROUGH) != 0u;
    w.usesExternalMatrix = (t.flags & OPEN_REFLEX_VK_TOKEN_USES_EXTERNAL_MATRIX) != 0u;
    w.clearedScatter = (t.flags & OPEN_REFLEX_VK_TOKEN_CLEARED_SCATTER) != 0u;
    w.valid = (t.valid != 0u);
    return w;
}

OpenReflexLatewarpVkToken toAbiToken(const open_reflex::WarpFrameToken& w)
{
    OpenReflexLatewarpVkToken t{};
    t.tokenId = w.tokenId;
    t.slot = w.slot;
    t.scatterGen = w.scatterGen;
    t.flags = (w.isScatter ? OPEN_REFLEX_VK_TOKEN_IS_SCATTER : 0u) |
              (w.isPassthrough ? OPEN_REFLEX_VK_TOKEN_IS_PASSTHROUGH : 0u) |
              (w.usesExternalMatrix ? OPEN_REFLEX_VK_TOKEN_USES_EXTERNAL_MATRIX : 0u) |
              (w.clearedScatter ? OPEN_REFLEX_VK_TOKEN_CLEARED_SCATTER : 0u);
    t.valid = w.valid ? 1u : 0u;
    return t;
}

bool isValidSpirvBlob(const uint32_t* code, size_t sizeBytes, bool required)
{
    if (!code || sizeBytes == 0) {
        return !required;
    }
    return (sizeBytes % sizeof(uint32_t)) == 0;
}

bool isSupportedOutputFormat(VkFormat format)
{
    return format == VK_FORMAT_R16G16B16A16_SFLOAT ||
           format == VK_FORMAT_R8G8B8A8_UNORM ||
           format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
           format == VK_FORMAT_B8G8R8A8_UNORM;
}

bool isValidInputLayout(VkImageLayout layout)
{
    return layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ||
           layout == VK_IMAGE_LAYOUT_GENERAL;
}

bool isTokenOwnedLocked(const OpenReflexLatewarpVkHandle_T& h, const OpenReflexLatewarpVkToken& t)
{
    return t.valid != 0u &&
           t.tokenId != 0u &&
           t.slot < OPEN_REFLEX_PROVIDER_VK_RING_SIZE &&
           h.activeTokenIds[t.slot] == t.tokenId;
}

void setNullError(const char* msg)
{
    g_lastVkCreateError = msg;
}

} // namespace

extern "C" {

ORFX_VK_API uint32_t OpenReflex_LatewarpVk_GetVersion(void)
{
    return OPEN_REFLEX_PROVIDER_VK_ABI_VERSION;
}

ORFX_VK_API const char* OpenReflex_LatewarpVk_GetLastError(OpenReflexLatewarpVkHandle handle)
{
    if (!handle) {
        return g_lastVkCreateError.empty() ? "null handle" : g_lastVkCreateError.c_str();
    }
    std::lock_guard<std::mutex> lock(handle->mutex);
    g_lastVkHandleError = handle->lastError;
    return g_lastVkHandleError.c_str();
}

ORFX_VK_API int32_t OpenReflex_LatewarpVk_Create(const OpenReflexLatewarpVkCreateDesc* desc,
                                                 OpenReflexLatewarpVkHandle* outHandle)
{
    if (outHandle) {
        *outHandle = nullptr;
    }
    if (!desc || !outHandle) {
        setNullError("Invalid OpenReflex_LatewarpVk_Create arguments (null desc or outHandle)");
        return -1;
    }
    if (desc->structSize != sizeof(OpenReflexLatewarpVkCreateDesc)) {
        setNullError("OpenReflexLatewarpVkCreateDesc structSize mismatch");
        return -1;
    }
    if (!desc->physicalDevice || !desc->device || !desc->getDeviceProcAddr || !desc->getMemoryProperties) {
        setNullError("physicalDevice, device, getDeviceProcAddr, and getMemoryProperties are required");
        return -1;
    }
    if (desc->maxWidth == 0 || desc->maxHeight == 0 || desc->maxWidth > 8192u || desc->maxHeight > 8192u) {
        setNullError("maxWidth and maxHeight must be in [1, 8192]");
        return -1;
    }
    if (!isSupportedOutputFormat(desc->outputFormat)) {
        setNullError("Unsupported Vulkan warp outputFormat");
        return -1;
    }
    if (desc->outputFormat == VK_FORMAT_B8G8R8A8_UNORM && desc->allowFormatlessBgra8 == 0u) {
        setNullError("BGRA8 output requires allowFormatlessBgra8 != 0");
        return -1;
    }
    if (!isValidSpirvBlob(desc->gatherSpirv, desc->gatherSpirvSizeBytes, true) ||
        !isValidSpirvBlob(desc->scatterSpirv, desc->scatterSpirvSizeBytes, false) ||
        !isValidSpirvBlob(desc->resolveSpirv, desc->resolveSpirvSizeBytes, false) ||
        !isValidSpirvBlob(desc->scatter32DepthSpirv, desc->scatter32DepthSpirvSizeBytes, false) ||
        !isValidSpirvBlob(desc->scatter32CoordSpirv, desc->scatter32CoordSpirvSizeBytes, false) ||
        !isValidSpirvBlob(desc->resolve32Spirv, desc->resolve32SpirvSizeBytes, false)) {
        setNullError("Invalid SPIR-V blob pointer or non-multiple-of-4 byte size");
        return -1;
    }

    g_lastVkCreateError.clear();

    auto handle = std::make_unique<OpenReflexLatewarpVkHandle_T>();
    open_reflex::VulkanWarpCreateInfo ci{};
    ci.physicalDevice = desc->physicalDevice;
    ci.device = desc->device;
    ci.getDeviceProcAddr = desc->getDeviceProcAddr;
    ci.getMemoryProperties = desc->getMemoryProperties;
    ci.getPhysicalDeviceProperties = desc->getPhysicalDeviceProperties;
    ci.maxStorageBufferRange = desc->maxStorageBufferRange;
    ci.maxWidth = desc->maxWidth;
    ci.maxHeight = desc->maxHeight;
    ci.gatherSpirv = desc->gatherSpirv;
    ci.gatherSpirvSizeBytes = desc->gatherSpirvSizeBytes;
    ci.scatterSpirv = desc->scatterSpirv;
    ci.scatterSpirvSizeBytes = desc->scatterSpirvSizeBytes;
    ci.resolveSpirv = desc->resolveSpirv;
    ci.resolveSpirvSizeBytes = desc->resolveSpirvSizeBytes;
    ci.scatter32DepthSpirv = desc->scatter32DepthSpirv;
    ci.scatter32DepthSpirvSizeBytes = desc->scatter32DepthSpirvSizeBytes;
    ci.scatter32CoordSpirv = desc->scatter32CoordSpirv;
    ci.scatter32CoordSpirvSizeBytes = desc->scatter32CoordSpirvSizeBytes;
    ci.resolve32Spirv = desc->resolve32Spirv;
    ci.resolve32SpirvSizeBytes = desc->resolve32SpirvSizeBytes;
    ci.hasBufferInt64Atomics = (desc->hasBufferInt64Atomics != 0u);
    ci.forceScatter32 = (desc->forceScatter32 != 0u);
    ci.outputFormat = desc->outputFormat;
    ci.allowFormatlessBgra8 = (desc->allowFormatlessBgra8 != 0u);

    if (!handle->backend.init(ci)) {
        g_lastVkCreateError = handle->backend.lastError().empty()
            ? "VulkanFrameWarp initialization failed"
            : handle->backend.lastError();
        return -2;
    }

    handle->maxWidth = desc->maxWidth;
    handle->maxHeight = desc->maxHeight;
    handle->outputFormat = desc->outputFormat;
    *outHandle = handle.release();
    return 0;
}

ORFX_VK_API void OpenReflex_LatewarpVk_Destroy(OpenReflexLatewarpVkHandle handle)
{
    delete handle;
}

ORFX_VK_API int32_t OpenReflex_LatewarpVk_UpdateLateLatch(OpenReflexLatewarpVkHandle handle,
                                                          const OpenReflexLatewarpVkToken* token,
                                                          const OpenReflexLatewarpVkMatrices* matrices)
{
    if (!handle || !token || !matrices) {
        if (handle) {
            std::lock_guard<std::mutex> lock(handle->mutex);
            handle->lastError = "Null token or matrices passed to OpenReflex_LatewarpVk_UpdateLateLatch";
        } else {
            setNullError("Null handle passed to OpenReflex_LatewarpVk_UpdateLateLatch");
        }
        return -1;
    }

    std::lock_guard<std::mutex> lock(handle->mutex);
    if (!isTokenOwnedLocked(*handle, *token)) {
        handle->lastError = "Invalid, stale, or retired token passed to OpenReflex_LatewarpVk_UpdateLateLatch";
        return -7;
    }

    open_reflex::WarpMatrixBuffer mb{};
    std::memcpy(mb.targetToRendered.m.data(), matrices->targetToRendered, sizeof(float) * 16);
    std::memcpy(mb.renderedToTarget.m.data(), matrices->renderedToTarget, sizeof(float) * 16);

    if (!handle->backend.updateLateLatchMatrices(toInternalToken(*token), mb)) {
        handle->lastError = handle->backend.lastError();
        return -7;
    }
    handle->lastError.clear();
    return 0;
}

ORFX_VK_API int32_t OpenReflex_LatewarpVk_EvaluateFenced(OpenReflexLatewarpVkHandle handle,
                                                         VkCommandBuffer cmd,
                                                         const OpenReflexLatewarpVkEvalDesc* desc,
                                                         OpenReflexLatewarpVkToken* outToken)
{
    if (outToken) {
        *outToken = {};
    }
    if (!handle) {
        setNullError("Null handle passed to OpenReflex_LatewarpVk_EvaluateFenced");
        return -1;
    }
    std::lock_guard<std::mutex> lock(handle->mutex);
    if (!cmd || !desc || !outToken) {
        handle->lastError = "cmd, desc, and outToken are required";
        return -1;
    }
    if (desc->structSize != sizeof(OpenReflexLatewarpVkEvalDesc)) {
        handle->lastError = "OpenReflexLatewarpVkEvalDesc structSize mismatch";
        return -2;
    }
    if (!desc->hudless || !desc->depth || !desc->output) {
        handle->lastError = "hudless, depth, and output image views are required";
        return -3;
    }
    if (!isValidInputLayout(desc->inputLayout)) {
        handle->lastError = "inputLayout must be SHADER_READ_ONLY_OPTIMAL or GENERAL";
        return -3;
    }
    if (desc->outputLayout != VK_IMAGE_LAYOUT_GENERAL) {
        handle->lastError = "outputLayout must be VK_IMAGE_LAYOUT_GENERAL";
        return -3;
    }
    if (desc->outputFormat != handle->outputFormat) {
        handle->lastError = "outputFormat does not match the format configured at Create";
        return -3;
    }
    if (desc->width == 0 || desc->height == 0 ||
        desc->width > handle->maxWidth || desc->height > handle->maxHeight) {
        handle->lastError = "width and height must be non-zero and within initialized maxWidth/maxHeight";
        return -4;
    }

    if (desc->colorFlags != 0u) {
        handle->lastError = "sRGB/colorFlags conversions are not supported in the Vulkan backend; colorFlags must be 0";
        return -4;
    }

    const bool havePointers = desc->targetWorldToView && desc->targetViewToClip &&
                              desc->renderedWorldToView && desc->renderedViewToClip;
    const bool anyPointer = desc->targetWorldToView || desc->targetViewToClip ||
                            desc->renderedWorldToView || desc->renderedViewToClip;
    const bool usesExternalMatrix = (desc->isRenderedFrame == 0u && desc->matrixBuffer != VK_NULL_HANDLE);
    if (desc->isRenderedFrame == 0u && !usesExternalMatrix && !havePointers) {
        handle->lastError = anyPointer
            ? "Incomplete camera matrices: supply all four pointers or a GPU matrixBuffer"
            : "Warped evaluation requires either matrixBuffer or all four camera matrix pointers";
        return -4;
    }
    if (usesExternalMatrix && (desc->matrixBufferOffset & 3u) != 0u) {
        handle->lastError = "matrixBufferOffset must be 4-byte aligned";
        return -4;
    }

    const bool anyHistoryCam = desc->historyWorldToView || desc->historyViewToClip;
    const bool haveHistoryCam = desc->historyWorldToView && desc->historyViewToClip;
    if (anyHistoryCam && !haveHistoryCam) {
        handle->lastError = "Incomplete history camera: supply both historyWorldToView and historyViewToClip";
        return -4;
    }
    const bool haveRenderedCam = desc->renderedWorldToView && desc->renderedViewToClip;
    const bool wantsHistory = haveHistoryCam && desc->historyHudless != VK_NULL_HANDLE &&
                              desc->historyDepth != VK_NULL_HANDLE;
    if (usesExternalMatrix && wantsHistory && !haveRenderedCam) {
        handle->lastError = "Temporal history with GPU matrixBuffer requires renderedWorldToView and renderedViewToClip";
        return -4;
    }

    open_reflex::WarpDispatchConfig cfg{};
    cfg.width = desc->width;
    cfg.height = desc->height;
    cfg.depthWidth = desc->depthWidth;
    cfg.depthHeight = desc->depthHeight;
    cfg.noiseSeed = desc->frameId * 257u + 1u;
    cfg.options.depthInverted = (desc->depthInverted != 0u);
    cfg.options.premultipliedUiAlpha = (desc->premultipliedUiAlpha != 0u);
    cfg.options.useAsyncMatrixBuffer = usesExternalMatrix;
    cfg.options.hasUi = (desc->uiColorAlpha != VK_NULL_HANDLE);
    cfg.options.hasNoWarpMask = (desc->noWarpMask != VK_NULL_HANDLE);
    cfg.options.hdrOutput = (desc->hdrOutput != 0u);
    cfg.options.compositeMode = (desc->backbuffer != VK_NULL_HANDLE)
        ? open_reflex::CompositeMode::BackbufferDelta
        : open_reflex::CompositeMode::Plain;

    switch (desc->holeFillMode) {
    case OPEN_REFLEX_VK_HOLE_FILL_UNWARPED:
        cfg.options.holeFillMode = open_reflex::HoleFillMode::UnwarpedFallback;
        break;
    case OPEN_REFLEX_VK_HOLE_FILL_EDGE_DITHER:
        cfg.options.holeFillMode = open_reflex::HoleFillMode::EdgeDither;
        break;
    case OPEN_REFLEX_VK_HOLE_FILL_NEIGHBOR_INPAINT:
    default:
        cfg.options.holeFillMode = open_reflex::HoleFillMode::NeighborInpaint;
        break;
    }

    if (desc->isRenderedFrame == 0u && !usesExternalMatrix && havePointers) {
        cfg.targetCamera = {loadMat4(desc->targetWorldToView), loadMat4(desc->targetViewToClip)};
        cfg.renderedCamera = {loadMat4(desc->renderedWorldToView), loadMat4(desc->renderedViewToClip)};
    } else if (usesExternalMatrix && haveRenderedCam) {
        cfg.targetCamera = {open_reflex::Mat4::identity(), open_reflex::Mat4::identity()};
        cfg.renderedCamera = {loadMat4(desc->renderedWorldToView), loadMat4(desc->renderedViewToClip)};
    } else {
        cfg.targetCamera = {open_reflex::Mat4::identity(), open_reflex::Mat4::identity()};
        cfg.renderedCamera = cfg.targetCamera;
    }

    if (wantsHistory) {
        cfg.historyCamera = open_reflex::CameraState{
            loadMat4(desc->historyWorldToView),
            loadMat4(desc->historyViewToClip)
        };
        cfg.historyConfidenceInAlpha = (desc->historyConfidenceInAlpha != 0u);
    }

    open_reflex::WarpPlan plan = open_reflex::planFrameWarp(cfg);
    if (!plan.valid) {
        handle->lastError = "Invalid warp dispatch dimensions or camera plan";
        return -4;
    }
    if (desc->isRenderedFrame != 0u) {
        plan.path = open_reflex::WarpPath::Passthrough;
    }

    open_reflex::VulkanWarpViews views{};
    views.hudless = desc->hudless;
    views.depth = desc->depth;
    views.output = desc->output;
    views.backbuffer = desc->backbuffer;
    views.ui = desc->uiColorAlpha;
    views.noWarpMask = desc->noWarpMask;
    views.historyHudless = desc->historyHudless;
    views.historyDepth = desc->historyDepth;
    views.inputLayout = desc->inputLayout;
    views.outputLayout = desc->outputLayout;
    views.outputFormat = desc->outputFormat;
    views.matrixBuffer = usesExternalMatrix ? desc->matrixBuffer : VK_NULL_HANDLE;
    views.matrixBufferOffset = usesExternalMatrix ? desc->matrixBufferOffset : 0;

    if (handle->backend.inFlightCount() >= open_reflex::VulkanFrameWarp::ringSize()) {
        handle->lastError = "All 8 frame ring slots are in use; call OpenReflex_LatewarpVk_Retire() or Discard() first";
        return -6;
    }

    open_reflex::WarpFrameToken token{};
    if (!handle->backend.record(cmd, plan, views, &token)) {
        handle->lastError = handle->backend.lastError();
        return -5;
    }
    if (!token.valid || token.tokenId == 0 || token.slot >= OPEN_REFLEX_PROVIDER_VK_RING_SIZE) {
        handle->backend.discardFrame(token);
        handle->lastError = "Backend returned an invalid frame token";
        return -5;
    }

    handle->activeTokenIds[token.slot] = token.tokenId;
    *outToken = toAbiToken(token);
    handle->lastError.clear();
    return 0;
}

ORFX_VK_API void OpenReflex_LatewarpVk_Retire(OpenReflexLatewarpVkHandle handle,
                                              const OpenReflexLatewarpVkToken* token)
{
    if (!handle || !token) {
        return;
    }
    std::lock_guard<std::mutex> lock(handle->mutex);
    if (!isTokenOwnedLocked(*handle, *token)) {
        return;
    }
    handle->activeTokenIds[token->slot] = 0u;
    handle->backend.retireFrame(toInternalToken(*token));
}

ORFX_VK_API void OpenReflex_LatewarpVk_Discard(OpenReflexLatewarpVkHandle handle,
                                               const OpenReflexLatewarpVkToken* token)
{
    if (!handle || !token) {
        return;
    }
    std::lock_guard<std::mutex> lock(handle->mutex);
    if (!isTokenOwnedLocked(*handle, *token)) {
        return;
    }
    handle->activeTokenIds[token->slot] = 0u;
    handle->backend.discardFrame(toInternalToken(*token));
}

} // extern "C"
