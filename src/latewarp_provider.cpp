#include "open_reflex/latewarp_provider.h"
#include "open_reflex/dx12_backend.hpp"

#include "latewarp_gather_dxil.h"
#include "latewarp_resolve_dxil.h"
#include "latewarp_scatter_dxil.h"
#include "latewarp_scatter32_depth_dxil.h"
#include "latewarp_scatter32_coord_dxil.h"
#include "latewarp_resolve32_dxil.h"

#include <cmath>
#include <cstddef>
#include <cstdio>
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
static_assert(offsetof(OpenReflexLatewarpEvalDesc, colorFlags) == 136,
              "The original provider descriptor must retain its layout");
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

bool isSubrectZero(const OpenReflexLatewarpSubrect& r)
{
    return r.baseX == 0 && r.baseY == 0 && r.width == 0 && r.height == 0;
}

int32_t validateSubrect(const char* name,
                        ID3D12Resource* resource,
                        const OpenReflexLatewarpSubrect& sub,
                        uint32_t expectedW,
                        uint32_t expectedH,
                        bool requireUav,
                        std::string& outErr)
{
    if (!resource) {
        if (!isSubrectZero(sub)) {
            char buf[160];
            std::snprintf(buf, sizeof(buf),
                          "%s subrect provided for a null resource", name);
            outErr = buf;
            return -7;
        }
        return 0;
    }

    const D3D12_RESOURCE_DESC rd = resource->GetDesc();
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "%s resource must be a 2D texture", name);
        outErr = buf;
        return -1;
    }
    if (requireUav && (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "%s resource must have D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS", name);
        outErr = buf;
        return -1;
    }

    const uint64_t resW = rd.Width;
    const uint64_t resH = rd.Height;

    if (isSubrectZero(sub)) {
        if (expectedW == 0 || expectedH == 0 || expectedW > resW || expectedH > resH) {
            char buf[192];
            std::snprintf(buf, sizeof(buf),
                          "%s expected extent (%ux%u) exceeds resource dimensions (%llux%llu)",
                          name, expectedW, expectedH,
                          static_cast<unsigned long long>(resW),
                          static_cast<unsigned long long>(resH));
            outErr = buf;
            return -7;
        }
        return 0;
    }

    if (sub.baseX < 0 || sub.baseY < 0) {
        char buf[192];
        std::snprintf(buf, sizeof(buf),
                      "%s subrect origin (%d,%d) must be non-negative",
                      name, sub.baseX, sub.baseY);
        outErr = buf;
        return -7;
    }
    if (sub.width == 0 || sub.height == 0) {
        char buf[192];
        std::snprintf(buf, sizeof(buf),
                      "%s subrect dimensions (%ux%u) must be non-zero when explicitly specified",
                      name, sub.width, sub.height);
        outErr = buf;
        return -7;
    }

    const uint64_t endX = static_cast<uint64_t>(sub.baseX) + static_cast<uint64_t>(sub.width);
    const uint64_t endY = static_cast<uint64_t>(sub.baseY) + static_cast<uint64_t>(sub.height);
    if (endX > resW || endY > resH) {
        char buf[224];
        std::snprintf(buf, sizeof(buf),
                      "%s subrect [%d,%d +%ux%u] exceeds resource bounds (%llux%llu)",
                      name, sub.baseX, sub.baseY, sub.width, sub.height,
                      static_cast<unsigned long long>(resW),
                      static_cast<unsigned long long>(resH));
        outErr = buf;
        return -7;
    }

    return 0;
}

int32_t evaluateLocked(OpenReflexLatewarpHandle_T* handle,
                       ID3D12GraphicsCommandList* cmdList,
                       const OpenReflexLatewarpEvalDesc* desc,
                       const OpenReflexLatewarpEvalDescEx* ex,
                       OpenReflexLatewarpToken* outToken)
{
    if (!outToken) {
        handle->lastError = "outToken is required; call Retire() or Discard() on the returned token";
        return -1;
    }
    constexpr auto baseEvalSize = offsetof(OpenReflexLatewarpEvalDesc, colorFlags);
    if (desc->structSize != baseEvalSize && desc->structSize != sizeof(OpenReflexLatewarpEvalDesc)) {
        handle->lastError = "OpenReflexLatewarpEvalDesc structSize mismatch";
        return -2;
    }
    if (!desc->hudless || !desc->depth || !desc->output) {
        handle->lastError = "hudless, depth, and output are required";
        return -3;
    }

    if (ex && (!desc->width || !desc->height)) {
        handle->lastError = "Base width and height must be non-zero";
        return -1;
    }
    const uint32_t depW = (desc->depthWidth != 0u) ? desc->depthWidth : desc->width;
    const uint32_t depH = (desc->depthHeight != 0u) ? desc->depthHeight : desc->height;
    uint32_t evalFlags = OPEN_REFLEX_EVAL_FLAG_NONE;
    open_reflex::ProjectionJitterNdc renderedJitter{};
    open_reflex::ProjectionJitterNdc targetJitter{};

    if (ex) {
        if ((ex->evalFlags & ~static_cast<uint32_t>(OPEN_REFLEX_EVAL_FLAG_KNOWN_MASK)) != 0u) {
            char buf[160];
            std::snprintf(buf, sizeof(buf),
                          "Unsupported evalFlags bits 0x%08X (known mask 0x%08X)",
                          ex->evalFlags, static_cast<uint32_t>(OPEN_REFLEX_EVAL_FLAG_KNOWN_MASK));
            handle->lastError = buf;
            return -9;
        }
        evalFlags = ex->evalFlags;

        if (!std::isfinite(ex->renderedJitterX) || !std::isfinite(ex->renderedJitterY) ||
            !std::isfinite(ex->targetJitterX) || !std::isfinite(ex->targetJitterY)) {
            handle->lastError = "Projection jitter offsets must be finite";
            return -1;
        }
        renderedJitter = {ex->renderedJitterX, ex->renderedJitterY};
        targetJitter = {ex->targetJitterX, ex->targetJitterY};

        std::string err;
        int32_t rc = validateSubrect("hudless", desc->hudless, ex->hudlessSubrect, desc->width, desc->height, false, err);
        if (rc != 0) { handle->lastError = err; return rc; }
        rc = validateSubrect("depth", desc->depth, ex->depthSubrect, depW, depH, false, err);
        if (rc != 0) { handle->lastError = err; return rc; }
        rc = validateSubrect("output", desc->output, ex->outputSubrect, desc->width, desc->height, true, err);
        if (rc != 0) { handle->lastError = err; return rc; }
        rc = validateSubrect("backbuffer", desc->backbuffer, ex->backbufferSubrect, desc->width, desc->height, false, err);
        if (rc != 0) { handle->lastError = err; return rc; }
        rc = validateSubrect("uiColorAlpha", desc->uiColorAlpha, ex->uiColorAlphaSubrect, desc->width, desc->height, false, err);
        if (rc != 0) { handle->lastError = err; return rc; }
        rc = validateSubrect("noWarpMask", desc->noWarpMask, ex->noWarpMaskSubrect, desc->width, desc->height, false, err);
        if (rc != 0) { handle->lastError = err; return rc; }
    }

    const bool havePointers = desc->targetWorldToView && desc->targetViewToClip &&
                              desc->renderedWorldToView && desc->renderedViewToClip;
    const bool anyPointer = desc->targetWorldToView || desc->targetViewToClip ||
                            desc->renderedWorldToView || desc->renderedViewToClip;
    if (desc->isRenderedFrame == 0u) {
        if (desc->matrixBuffer) {
            if (ex) {
                const D3D12_RESOURCE_DESC mbDesc = desc->matrixBuffer->GetDesc();
                if (mbDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || mbDesc.Width < 128u) {
                    handle->lastError = "matrixBuffer must be a buffer of at least 128 bytes";
                    return -4;
                }
            }
        } else if (!havePointers) {
            handle->lastError = anyPointer
                ? "Incomplete camera matrices: provide all four matrix pointers or a GPU matrixBuffer"
                : "Warped evaluation requires either matrixBuffer or all four camera matrix pointers";
            return -4;
        }
    }

    open_reflex::WarpDispatchConfig cfg{};
    cfg.width = ex && ex->outputSubrect.width ? ex->outputSubrect.width : desc->width;
    cfg.height = ex && ex->outputSubrect.height ? ex->outputSubrect.height : desc->height;
    cfg.depthWidth = ex && ex->depthSubrect.width ? ex->depthSubrect.width : depW;
    cfg.depthHeight = ex && ex->depthSubrect.height ? ex->depthSubrect.height : depH;
    cfg.noiseSeed = desc->frameId * 257u + 1u;
    cfg.renderedProjectionJitter = renderedJitter;
    cfg.targetProjectionJitter = targetJitter;
    cfg.options.depthInverted = (desc->depthInverted != 0u);
    cfg.options.premultipliedUiAlpha = (desc->premultipliedUiAlpha != 0u);
    cfg.options.useAsyncMatrixBuffer = (desc->matrixBuffer != nullptr && desc->isRenderedFrame == 0u);
    cfg.options.hasUi = (desc->uiColorAlpha != nullptr);
    cfg.options.hasNoWarpMask = (desc->noWarpMask != nullptr);
    cfg.options.hdrOutput = (desc->hdrOutput != 0u);
    cfg.options.compositeMode = desc->backbuffer
        ? open_reflex::CompositeMode::BackbufferDelta
        : open_reflex::CompositeMode::Plain;

    if ((evalFlags & OPEN_REFLEX_EVAL_FLAG_SKIP_PREFILL) != 0u) {
        cfg.options.holeFillMode = open_reflex::HoleFillMode::UnwarpedFallback;
    } else {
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
    res.matrixRenderedJitter = renderedJitter;
    res.matrixTargetJitter = targetJitter;
    if (ex) {
        const auto region = [&](const OpenReflexLatewarpSubrect& r) -> open_reflex::Dx12Rect {
            if (isSubrectZero(r)) return {0, 0, desc->width, desc->height};
            return {static_cast<uint32_t>(r.baseX), static_cast<uint32_t>(r.baseY), r.width, r.height};
        };
        res.hudlessRect = region(ex->hudlessSubrect);
        res.outputRect = region(ex->outputSubrect);
        res.depthRect = {static_cast<uint32_t>(ex->depthSubrect.baseX),
                         static_cast<uint32_t>(ex->depthSubrect.baseY), cfg.depthWidth, cfg.depthHeight};
        if (res.backbuffer) res.backbufferRect = region(ex->backbufferSubrect);
        if (res.ui) res.uiRect = region(ex->uiColorAlphaSubrect);
        if (res.noWarpMask) res.maskRect = region(ex->noWarpMaskSubrect);
    }
    if (desc->structSize == sizeof(OpenReflexLatewarpEvalDesc)) {
        res.colorFlags = desc->colorFlags;
    }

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
    return evaluateLocked(handle, cmdList, desc, nullptr, outToken);
}

ORFX_API int32_t OpenReflex_Latewarp_EvaluateFencedEx(OpenReflexLatewarpHandle handle,
                                                      ID3D12GraphicsCommandList* cmdList,
                                                      const OpenReflexLatewarpEvalDescEx* desc,
                                                      OpenReflexLatewarpToken* outToken)
{
    if (outToken) *outToken = {};
    if (!handle || !cmdList || !desc) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(handle->mutex);
    if (desc->structSize != sizeof(OpenReflexLatewarpEvalDescEx) ||
        desc->version != OPEN_REFLEX_PROVIDER_EVAL_EX_VERSION) {
        handle->lastError = "OpenReflexLatewarpEvalDescEx structSize or version mismatch";
        return -2;
    }
    return evaluateLocked(handle, cmdList, &desc->base, desc, outToken);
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
