#include "open_reflex/latewarp_feature15.h"

#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>

struct OpenReflexFeature15Handle_T {
    uint64_t instanceId = 0;
    std::mutex mutex;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    OpenReflexLatewarpHandle provider = nullptr;
    uint32_t maxWidth = 0;
    uint32_t maxHeight = 0;
    std::string lastError;

    ~OpenReflexFeature15Handle_T()
    {
        if (provider) {
            OpenReflex_Latewarp_Destroy(provider);
            provider = nullptr;
        }
    }
};

namespace {

std::atomic<uint64_t> g_nextInstanceId{1};

thread_local std::string g_tlsCreateError;
thread_local uint64_t g_tlsLastInstanceId = 0;
thread_local std::string g_tlsLastHandleError;
thread_local std::string g_tlsFallbackError;

void setNullError(const char* msg)
{
    g_tlsCreateError = msg ? msg : "";
}

void setNullError(const std::string& msg)
{
    g_tlsCreateError = msg;
}

void setHandleErrorLocked(OpenReflexFeature15Handle_T* handle, const std::string& msg)
{
    handle->lastError = msg;
    g_tlsLastInstanceId = handle->instanceId;
    g_tlsLastHandleError = msg;
}

void clearHandleErrorLocked(OpenReflexFeature15Handle_T* handle)
{
    handle->lastError.clear();
    g_tlsLastInstanceId = handle->instanceId;
    g_tlsLastHandleError.clear();
}

OpenReflexLatewarpSubrect toProviderSubrect(const OpenReflexFeature15Subrect& r)
{
    OpenReflexLatewarpSubrect out{};
    out.baseX = r.baseX;
    out.baseY = r.baseY;
    out.width = r.width;
    out.height = r.height;
    return out;
}

int32_t mapProviderError(int32_t providerRc)
{
    switch (providerRc) {
    case 0:  return ORFX_F15_OK;
    case -1: return ORFX_F15_ERR_INVALID_ARG;
    case -2: return ORFX_F15_ERR_STRUCT_MISMATCH;
    case -3: return ORFX_F15_ERR_MISSING_RESOURCE;
    case -4: return ORFX_F15_ERR_INVALID_MATRIX;
    case -5: return ORFX_F15_ERR_EVAL_FAILED;
    case -6: return ORFX_F15_ERR_RING_FULL;
    case -7: return ORFX_F15_ERR_INVALID_SUBRECT;
    case -8: return ORFX_F15_ERR_UNSUPPORTED_SUBRECT;
    case -9: return ORFX_F15_ERR_UNSUPPORTED_OPTION;
    default: return providerRc < 0 ? providerRc : ORFX_F15_ERR_EVAL_FAILED;
    }
}

uint32_t queryHighestShaderModel(ID3D12Device* device)
{
    static const D3D_SHADER_MODEL kCandidates[] = {
        D3D_SHADER_MODEL_6_6,
        D3D_SHADER_MODEL_6_5,
        D3D_SHADER_MODEL_6_4,
        D3D_SHADER_MODEL_6_3,
        D3D_SHADER_MODEL_6_2,
        D3D_SHADER_MODEL_6_1,
        D3D_SHADER_MODEL_6_0,
    };
    for (D3D_SHADER_MODEL candidate : kCandidates) {
        D3D12_FEATURE_DATA_SHADER_MODEL sm{candidate};
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)))) {
            return static_cast<uint32_t>(sm.HighestShaderModel);
        }
    }
    return 0u;
}

bool supportsTypedUavStore(ID3D12Device* device, DXGI_FORMAT fmt)
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{};
    fs.Format = fmt;
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs)))) {
        return false;
    }
    return (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
}

int32_t createProviderLocked(OpenReflexFeature15Handle_T* handle, std::string& outErr)
{
    if (!handle->device || handle->maxWidth == 0 || handle->maxHeight == 0) {
        outErr = "Invalid handle device or dimensions";
        return ORFX_F15_ERR_INVALID_ARG;
    }
    OpenReflexLatewarpCreateDesc cd{};
    cd.device = handle->device.Get();
    cd.maxWidth = handle->maxWidth;
    cd.maxHeight = handle->maxHeight;

    OpenReflexLatewarpHandle newProvider = nullptr;
    const int32_t rc = OpenReflex_Latewarp_Create(&cd, &newProvider);
    if (rc != 0 || !newProvider) {
        const char* pErr = OpenReflex_Latewarp_GetLastError(nullptr);
        outErr = (pErr && pErr[0] != '\0') ? pErr : "OpenReflex_Latewarp_Create failed";
        return ORFX_F15_ERR_PROVIDER;
    }
    handle->provider = newProvider;
    return ORFX_F15_OK;
}

} // namespace

extern "C" {

ORFX_F15_API uint32_t OpenReflex_Feature15_GetVersion(void)
{
    return OPEN_REFLEX_FEATURE15_ABI_VERSION;
}

ORFX_F15_API int32_t OpenReflex_Feature15_QueryCaps(ID3D12Device* device,
                                                    OpenReflexFeature15Caps* outCaps)
{
    if (!device || !outCaps) {
        setNullError("OpenReflex_Feature15_QueryCaps requires non-null device and outCaps");
        return ORFX_F15_ERR_INVALID_ARG;
    }
    if (outCaps->structSize != sizeof(OpenReflexFeature15Caps) ||
        outCaps->version != OPEN_REFLEX_FEATURE15_ABI_VERSION) {
        setNullError("OpenReflexFeature15Caps structSize or version mismatch");
        return ORFX_F15_ERR_STRUCT_MISMATCH;
    }

    OpenReflexFeature15Caps caps{};
    caps.structSize = sizeof(OpenReflexFeature15Caps);
    caps.version = OPEN_REFLEX_FEATURE15_ABI_VERSION;
    caps.providerAbiVersion = OpenReflex_Latewarp_GetVersion();
    caps.feature15AbiVersion = OPEN_REFLEX_FEATURE15_ABI_VERSION;
    caps.maxWidth = OPEN_REFLEX_FEATURE15_MAX_DIM;
    caps.maxHeight = OPEN_REFLEX_FEATURE15_MAX_DIM;
    caps.ringSize = OPEN_REFLEX_FEATURE15_RING_SIZE;

    caps.highestShaderModel = queryHighestShaderModel(device);

    D3D12_FEATURE_DATA_D3D12_OPTIONS1 opts1{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &opts1, sizeof(opts1)))) {
        caps.waveOps = opts1.WaveOps ? 1u : 0u;
        caps.int64ShaderOps = opts1.Int64ShaderOps ? 1u : 0u;
    }

    caps.supportsScatter64 = (caps.highestShaderModel >= static_cast<uint32_t>(D3D_SHADER_MODEL_6_6) &&
                              caps.int64ShaderOps != 0u)
        ? 1u
        : 0u;
    caps.supportsScatter32Fallback = (caps.highestShaderModel >= static_cast<uint32_t>(D3D_SHADER_MODEL_6_0))
        ? 1u
        : 0u;

    uint32_t fmts = 0u;
    uint32_t srgbFmts = 0u;
    if (supportsTypedUavStore(device, DXGI_FORMAT_R16G16B16A16_FLOAT)) {
        fmts |= ORFX_F15_FMT_RGBA16F;
    }
    if (supportsTypedUavStore(device, DXGI_FORMAT_R11G11B10_FLOAT)) {
        fmts |= ORFX_F15_FMT_R11G11B10F;
    }
    if (supportsTypedUavStore(device, DXGI_FORMAT_R10G10B10A2_UNORM)) {
        fmts |= ORFX_F15_FMT_R10G10B10A2_UNORM;
    }
    if (supportsTypedUavStore(device, DXGI_FORMAT_R8G8B8A8_UNORM)) {
        fmts |= ORFX_F15_FMT_RGBA8_UNORM;
        srgbFmts |= ORFX_F15_FMT_RGBA8_UNORM;
    }
    if (supportsTypedUavStore(device, DXGI_FORMAT_B8G8R8A8_UNORM)) {
        fmts |= ORFX_F15_FMT_BGRA8_UNORM;
        srgbFmts |= ORFX_F15_FMT_BGRA8_UNORM;
    }
    caps.supportedOutputFormats = fmts;
    caps.supportedSrgbOutputFormats = srgbFmts;

    caps.supportsSubrectCrop = 0u;
    caps.supportsJitterOffset = 1u;
    caps.supportsSkipPrefillFlag = 1u;
    caps.supported = (caps.supportsScatter32Fallback != 0u &&
                      caps.supportedOutputFormats != 0u &&
                      caps.providerAbiVersion >= 2u)
        ? 1u
        : 0u;

    *outCaps = caps;
    if (caps.supported == 0u) {
        setNullError("Device lacks SM 6.0+, typed UAV store output format support, or provider ABI v2");
        return ORFX_F15_ERR_UNSUPPORTED_FEATURE;
    }
    setNullError("");
    return ORFX_F15_OK;
}

ORFX_F15_API int32_t OpenReflex_Feature15_Create(const OpenReflexFeature15CreateDesc* desc,
                                                 OpenReflexFeature15Handle* outHandle)
{
    if (!desc || !outHandle) {
        setNullError("OpenReflex_Feature15_Create requires non-null desc and outHandle");
        return ORFX_F15_ERR_INVALID_ARG;
    }
    *outHandle = nullptr;
    if (desc->structSize != sizeof(OpenReflexFeature15CreateDesc) ||
        desc->version != OPEN_REFLEX_FEATURE15_ABI_VERSION) {
        setNullError("OpenReflexFeature15CreateDesc structSize or version mismatch");
        return ORFX_F15_ERR_STRUCT_MISMATCH;
    }
    if (!desc->device || desc->maxWidth == 0 || desc->maxHeight == 0 ||
        desc->maxWidth > OPEN_REFLEX_FEATURE15_MAX_DIM ||
        desc->maxHeight > OPEN_REFLEX_FEATURE15_MAX_DIM) {
        setNullError("Invalid OpenReflexFeature15CreateDesc device or dimensions (1..8192)");
        return ORFX_F15_ERR_INVALID_ARG;
    }

    const uint32_t providerAbi = OpenReflex_Latewarp_GetVersion();
    if (providerAbi < 2u) {
        char buf[128];
        std::snprintf(buf, sizeof(buf),
                      "open_latewarp_provider ABI version %u is too old (requires >= 2)",
                      providerAbi);
        setNullError(buf);
        return ORFX_F15_ERR_PROVIDER;
    }

    auto handle = std::make_unique<OpenReflexFeature15Handle_T>();
    handle->instanceId = g_nextInstanceId.fetch_add(1, std::memory_order_relaxed);
    handle->device = desc->device;
    handle->maxWidth = desc->maxWidth;
    handle->maxHeight = desc->maxHeight;

    std::string err;
    const int32_t rc = createProviderLocked(handle.get(), err);
    if (rc != ORFX_F15_OK) {
        setNullError(err);
        return rc;
    }

    setNullError("");
    *outHandle = handle.release();
    return ORFX_F15_OK;
}

ORFX_F15_API int32_t OpenReflex_Feature15_EvaluateFenced(OpenReflexFeature15Handle handle,
                                                         ID3D12GraphicsCommandList* cmdList,
                                                         const OpenReflexFeature15EvalDesc* desc,
                                                         OpenReflexLatewarpToken* outToken)
{
    if (outToken) {
        *outToken = {};
    }
    if (!handle) {
        setNullError("OpenReflex_Feature15_EvaluateFenced called with null handle");
        return ORFX_F15_ERR_INVALID_ARG;
    }

    std::lock_guard<std::mutex> lock(handle->mutex);
    if (!handle->provider) {
        setHandleErrorLocked(handle, "Feature 15 handle has no active provider (Reset failed or uninitialized)");
        return ORFX_F15_ERR_PROVIDER;
    }
    if (!cmdList || !desc || !outToken) {
        setHandleErrorLocked(handle, "cmdList, desc, and outToken are required");
        return ORFX_F15_ERR_INVALID_ARG;
    }
    if (desc->structSize != sizeof(OpenReflexFeature15EvalDesc) ||
        desc->version != OPEN_REFLEX_FEATURE15_ABI_VERSION) {
        setHandleErrorLocked(handle, "OpenReflexFeature15EvalDesc structSize or version mismatch");
        return ORFX_F15_ERR_STRUCT_MISMATCH;
    }
    if (desc->width == 0 || desc->height == 0 ||
        desc->width > handle->maxWidth || desc->height > handle->maxHeight) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "Eval dimensions (%ux%u) out of bounds for handle max (%ux%u)",
                      desc->width, desc->height, handle->maxWidth, handle->maxHeight);
        setHandleErrorLocked(handle, buf);
        return ORFX_F15_ERR_INVALID_ARG;
    }

    const uint32_t depW = (desc->depthWidth != 0u) ? desc->depthWidth : desc->width;
    const uint32_t depH = (desc->depthHeight != 0u) ? desc->depthHeight : desc->height;

    OpenReflexLatewarpEvalDescEx ex{};
    ex.structSize = sizeof(OpenReflexLatewarpEvalDescEx);
    ex.version = OPEN_REFLEX_PROVIDER_EVAL_EX_VERSION;
    ex.base.structSize = sizeof(OpenReflexLatewarpEvalDesc);
    ex.base.width = desc->width;
    ex.base.height = desc->height;
    ex.base.depthWidth = depW;
    ex.base.depthHeight = depH;
    ex.base.hudless = desc->hudless;
    ex.base.depth = desc->depth;
    ex.base.output = desc->output;
    ex.base.backbuffer = desc->backbuffer;
    ex.base.uiColorAlpha = desc->uiColorAlpha;
    ex.base.noWarpMask = desc->noWarpMask;
    ex.base.targetWorldToView = desc->targetWorldToView;
    ex.base.targetViewToClip = desc->targetViewToClip;
    ex.base.renderedWorldToView = desc->renderedWorldToView;
    ex.base.renderedViewToClip = desc->renderedViewToClip;
    ex.base.matrixBuffer = desc->matrixBuffer;
    ex.base.depthInverted = desc->depthInverted ? 1u : 0u;
    ex.base.premultipliedUiAlpha = desc->premultipliedUiAlpha ? 1u : 0u;
    ex.base.isRenderedFrame = desc->isRenderedFrame ? 1u : 0u;
    ex.base.holeFillMode = desc->holeFillMode;
    ex.base.frameId = desc->frameId;
    ex.base.hdrOutput = desc->hdrOutput ? 1u : 0u;
    ex.base.colorFlags = desc->colorFlags;

    ex.renderedJitterX = desc->jitterX;
    ex.renderedJitterY = desc->jitterY;
    ex.targetJitterX = 0.0f;
    ex.targetJitterY = 0.0f;
    ex.evalFlags = desc->evalFlags;
    ex.hudlessSubrect = toProviderSubrect(desc->hudlessSubrect);
    ex.depthSubrect = toProviderSubrect(desc->depthSubrect);
    ex.outputSubrect = toProviderSubrect(desc->outputSubrect);
    ex.backbufferSubrect = toProviderSubrect(desc->backbufferSubrect);
    ex.uiColorAlphaSubrect = toProviderSubrect(desc->uiColorAlphaSubrect);
    ex.noWarpMaskSubrect = toProviderSubrect(desc->noWarpMaskSubrect);

    const int32_t provRc = OpenReflex_Latewarp_EvaluateFencedEx(handle->provider, cmdList, &ex, outToken);
    if (provRc != 0) {
        const char* pErr = OpenReflex_Latewarp_GetLastError(handle->provider);
        setHandleErrorLocked(handle, (pErr && pErr[0] != '\0') ? pErr : "OpenReflex_Latewarp_EvaluateFencedEx failed");
        return mapProviderError(provRc);
    }

    clearHandleErrorLocked(handle);
    return ORFX_F15_OK;
}

ORFX_F15_API void OpenReflex_Feature15_Retire(OpenReflexFeature15Handle handle,
                                              const OpenReflexLatewarpToken* token)
{
    if (!handle || !token) return;
    std::lock_guard<std::mutex> lock(handle->mutex);
    if (handle->provider) {
        OpenReflex_Latewarp_Retire(handle->provider, token);
    }
}

ORFX_F15_API void OpenReflex_Feature15_Discard(OpenReflexFeature15Handle handle,
                                               const OpenReflexLatewarpToken* token)
{
    if (!handle || !token) return;
    std::lock_guard<std::mutex> lock(handle->mutex);
    if (handle->provider) {
        OpenReflex_Latewarp_Discard(handle->provider, token);
    }
}

ORFX_F15_API int32_t OpenReflex_Feature15_Reset(OpenReflexFeature15Handle handle)
{
    if (!handle) {
        setNullError("OpenReflex_Feature15_Reset called with null handle");
        return ORFX_F15_ERR_INVALID_ARG;
    }
    std::lock_guard<std::mutex> lock(handle->mutex);
    if (handle->provider) {
        OpenReflex_Latewarp_Destroy(handle->provider);
        handle->provider = nullptr;
    }
    std::string err;
    const int32_t rc = createProviderLocked(handle, err);
    if (rc != ORFX_F15_OK) {
        setHandleErrorLocked(handle, err);
        return rc;
    }
    clearHandleErrorLocked(handle);
    return ORFX_F15_OK;
}

ORFX_F15_API void OpenReflex_Feature15_Release(OpenReflexFeature15Handle handle)
{
    delete handle;
}

ORFX_F15_API const char* OpenReflex_Feature15_GetLastError(OpenReflexFeature15Handle handle)
{
    if (!handle) {
        return g_tlsCreateError.empty() ? "null handle" : g_tlsCreateError.c_str();
    }
    if (g_tlsLastInstanceId == handle->instanceId) {
        return g_tlsLastHandleError.c_str();
    }
    std::lock_guard<std::mutex> lock(handle->mutex);
    g_tlsFallbackError = handle->lastError;
    return g_tlsFallbackError.c_str();
}

} // extern "C"
