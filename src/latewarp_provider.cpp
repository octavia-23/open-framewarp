#include "open_reflex/latewarp_provider.h"
#include "open_reflex/dx12_backend.hpp"

#include "latewarp_gather_dxil.h"
#include "latewarp_resolve_dxil.h"
#include "latewarp_scatter_dxil.h"
#include "latewarp_scatter32_depth_dxil.h"
#include "latewarp_scatter32_coord_dxil.h"
#include "latewarp_resolve32_dxil.h"

#include <cstring>
#include <memory>
#include <mutex>
#include <string>

struct OpenReflexLatewarpHandle_T {
    std::mutex mutex;
    open_reflex::Dx12FrameWarp backend;
    std::string lastError;
};

namespace {

thread_local std::string g_lastCreateError;
thread_local std::string g_lastHandleError;

#if defined(_WIN64) || defined(__x86_64__) || defined(__aarch64__)
static_assert(sizeof(OpenReflexLatewarpEvalDesc) == 136,
              "OpenReflexLatewarpEvalDesc size must remain 136 bytes (ABI v1)");
#endif

open_reflex::Mat4 loadMat4(const float* p)
{
    open_reflex::Mat4 m{};
    std::memcpy(m.m.data(), p, sizeof(float) * 16);
    return m;
}

open_reflex::WarpFrameToken toInternalToken(const OpenReflexLatewarpToken& t)
{
    open_reflex::WarpFrameToken w{};
    w.tokenId = t.tokenId;
    w.slot = t.slot;
    w.scatterGen = t.scatterGen;
    w.isScatter = (t.flags & 1u) != 0u;
    w.isPassthrough = (t.flags & 2u) != 0u;
    w.usesExternalMatrix = (t.flags & 4u) != 0u;
    w.clearedScatter = (t.flags & 8u) != 0u;
    w.valid = (t.valid != 0u);
    return w;
}

OpenReflexLatewarpToken toAbiToken(const open_reflex::WarpFrameToken& w)
{
    OpenReflexLatewarpToken t{};
    t.tokenId = w.tokenId;
    t.slot = w.slot;
    t.scatterGen = w.scatterGen;
    t.flags = (w.isScatter ? 1u : 0u) |
              (w.isPassthrough ? 2u : 0u) |
              (w.usesExternalMatrix ? 4u : 0u) |
              (w.clearedScatter ? 8u : 0u);
    t.valid = w.valid ? 1u : 0u;
    return t;
}

} // namespace

extern "C" {

ORFX_API uint32_t OpenReflex_Latewarp_GetVersion(void)
{
    return OPEN_REFLEX_PROVIDER_ABI_VERSION;
}

ORFX_API int32_t OpenReflex_Latewarp_Create(const OpenReflexLatewarpCreateDesc* desc,
                                            OpenReflexLatewarpHandle* outHandle)
{
    if (!desc || !outHandle || !desc->device || desc->maxWidth == 0 || desc->maxHeight == 0) {
        g_lastCreateError = "Invalid OpenReflex_Latewarp_Create arguments (null device or zero dimensions)";
        return -1;
    }
    *outHandle = nullptr;
    g_lastCreateError.clear();

    auto handle = std::make_unique<OpenReflexLatewarpHandle_T>();
    open_reflex::Dx12WarpCreateInfo ci{};
    ci.device = desc->device;
    ci.maxWidth = desc->maxWidth;
    ci.maxHeight = desc->maxHeight;
    ci.gatherDxil = g_latewarp_gather_dxil;
    ci.gatherDxilSize = sizeof(g_latewarp_gather_dxil);
    ci.scatterDxil = g_latewarp_scatter_dxil;
    ci.scatterDxilSize = sizeof(g_latewarp_scatter_dxil);
    ci.resolveDxil = g_latewarp_resolve_dxil;
    ci.resolveDxilSize = sizeof(g_latewarp_resolve_dxil);
    ci.scatter32DepthDxil = g_latewarp_scatter32_depth_dxil;
    ci.scatter32DepthDxilSize = sizeof(g_latewarp_scatter32_depth_dxil);
    ci.scatter32CoordDxil = g_latewarp_scatter32_coord_dxil;
    ci.scatter32CoordDxilSize = sizeof(g_latewarp_scatter32_coord_dxil);
    ci.resolve32Dxil = g_latewarp_resolve32_dxil;
    ci.resolve32DxilSize = sizeof(g_latewarp_resolve32_dxil);

    if (!handle->backend.init(ci)) {
        g_lastCreateError = handle->backend.lastError().empty()
            ? "Dx12FrameWarp initialization failed"
            : handle->backend.lastError();
        return -2;
    }

    *outHandle = handle.release();
    return 0;
}

ORFX_API int32_t OpenReflex_Latewarp_EvaluateFenced(OpenReflexLatewarpHandle handle,
                                                    ID3D12GraphicsCommandList* cmdList,
                                                    const OpenReflexLatewarpEvalDesc* desc,
                                                    OpenReflexLatewarpToken* outToken)
{
    if (outToken) *outToken = {};
    if (!handle || !cmdList || !desc) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(handle->mutex);
    if (!outToken) {
        handle->lastError = "outToken is required; call Retire() or Discard() on the returned token";
        return -1;
    }
    if (desc->structSize != sizeof(OpenReflexLatewarpEvalDesc)) {
        handle->lastError = "OpenReflexLatewarpEvalDesc structSize mismatch";
        return -2;
    }
    if (!desc->hudless || !desc->depth || !desc->output) {
        handle->lastError = "hudless, depth, and output are required";
        return -3;
    }

    const bool havePointers = desc->targetWorldToView && desc->targetViewToClip &&
                              desc->renderedWorldToView && desc->renderedViewToClip;
    const bool anyPointer = desc->targetWorldToView || desc->targetViewToClip ||
                            desc->renderedWorldToView || desc->renderedViewToClip;
    if (desc->isRenderedFrame == 0u && !desc->matrixBuffer && !havePointers) {
        handle->lastError = anyPointer
            ? "Incomplete camera matrices: provide all four matrix pointers or a GPU matrixBuffer"
            : "Warped evaluation requires either matrixBuffer or all four camera matrix pointers";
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
    cfg.options.useAsyncMatrixBuffer = (desc->matrixBuffer != nullptr && desc->isRenderedFrame == 0u);
    cfg.options.hasUi = (desc->uiColorAlpha != nullptr);
    cfg.options.hasNoWarpMask = (desc->noWarpMask != nullptr);
    cfg.options.hdrOutput = (desc->hdrOutput != 0u);
    cfg.options.compositeMode = desc->backbuffer
        ? open_reflex::CompositeMode::BackbufferDelta
        : open_reflex::CompositeMode::Plain;

    switch (desc->holeFillMode) {
    case OPEN_REFLEX_HOLE_FILL_UNWARPED:
        cfg.options.holeFillMode = open_reflex::HoleFillMode::UnwarpedFallback;
        break;
    case OPEN_REFLEX_HOLE_FILL_EDGE_DITHER:
        cfg.options.holeFillMode = open_reflex::HoleFillMode::EdgeDither;
        break;
    case OPEN_REFLEX_HOLE_FILL_NEIGHBOR_INPAINT:
    default:
        cfg.options.holeFillMode = open_reflex::HoleFillMode::NeighborInpaint;
        break;
    }

    if (desc->isRenderedFrame == 0u && !desc->matrixBuffer && havePointers) {
        cfg.targetCamera = {loadMat4(desc->targetWorldToView), loadMat4(desc->targetViewToClip)};
        cfg.renderedCamera = {loadMat4(desc->renderedWorldToView), loadMat4(desc->renderedViewToClip)};
    } else {
        cfg.targetCamera = {open_reflex::Mat4::identity(), open_reflex::Mat4::identity()};
        cfg.renderedCamera = cfg.targetCamera;
    }

    open_reflex::WarpPlan plan = open_reflex::planFrameWarp(cfg);
    if (!plan.valid) {
        handle->lastError = "Invalid warp dispatch dimensions";
        return -4;
    }
    if (desc->isRenderedFrame != 0u) {
        plan.path = open_reflex::WarpPath::Passthrough;
    }

    open_reflex::Dx12WarpResources res{};
    res.hudless = desc->hudless;
    res.depth = desc->depth;
    res.output = desc->output;
    res.backbuffer = desc->backbuffer;
    res.ui = desc->uiColorAlpha;
    res.noWarpMask = desc->noWarpMask;
    res.matrixBuffer = (desc->isRenderedFrame == 0u) ? desc->matrixBuffer : nullptr;

    // Never forcibly retire live slots without GPU completion evidence.
    if (handle->backend.inFlightCount() >= open_reflex::Dx12FrameWarp::ringSize()) {
        handle->lastError = "All 8 frame ring slots are in use; call OpenReflex_Latewarp_Retire() after GPU completion";
        return -6;
    }
    open_reflex::WarpFrameToken token{};
    if (!handle->backend.record(cmdList, plan, res, nullptr, &token)) {
        handle->lastError = handle->backend.lastError();
        return -5;
    }
    *outToken = toAbiToken(token);
    handle->lastError.clear();
    return 0;
}

ORFX_API void OpenReflex_Latewarp_Retire(OpenReflexLatewarpHandle handle,
                                         const OpenReflexLatewarpToken* token)
{
    if (!handle || !token) return;
    std::lock_guard<std::mutex> lock(handle->mutex);
    handle->backend.retireFrame(toInternalToken(*token));
}

ORFX_API void OpenReflex_Latewarp_Discard(OpenReflexLatewarpHandle handle,
                                          const OpenReflexLatewarpToken* token)
{
    if (!handle || !token) return;
    std::lock_guard<std::mutex> lock(handle->mutex);
    handle->backend.discardFrame(toInternalToken(*token));
}

ORFX_API void OpenReflex_Latewarp_Destroy(OpenReflexLatewarpHandle handle)
{
    delete handle;
}

ORFX_API const char* OpenReflex_Latewarp_GetLastError(OpenReflexLatewarpHandle handle)
{
    if (!handle) {
        return g_lastCreateError.empty() ? "null handle" : g_lastCreateError.c_str();
    }
    std::lock_guard<std::mutex> lock(handle->mutex);
    g_lastHandleError = handle->lastError;
    return g_lastHandleError.c_str();
}

} // extern "C"
