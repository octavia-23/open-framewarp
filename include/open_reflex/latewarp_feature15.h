#pragma once

#include "open_reflex/latewarp_provider.h"

#include <d3d12.h>
#include <stdint.h>

#if defined(_WIN32)
#   if defined(OPEN_REFLEX_FEATURE15_STATIC)
#       define ORFX_F15_API
#   elif defined(OPEN_REFLEX_FEATURE15_EXPORTS)
#       define ORFX_F15_API __declspec(dllexport)
#   else
#       define ORFX_F15_API __declspec(dllimport)
#   endif
#else
#   define ORFX_F15_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Clean-room Feature 15 adapter C ABI for Open Reflex on DirectX 12.
//
// Maps the publicly documented Feature 15 ("Latewarp") parameter contract onto
// open_latewarp_provider.dll ABI v2 with strict structSize/version guards,
// D3D12 capability reporting, per-resource subrect bounds validation, explicit
// error codes (never silently dropping unsupported options), mutex-guarded
// handle state, and thread-local GetLastError() isolation.
//
// Clean-room guarantee: zero NVIDIA DLL dependencies, zero NGX signature or
// GUID spoofing, zero hooks into nvngx.dll / nvngx_latewarp.dll.

#define OPEN_REFLEX_FEATURE15_ABI_VERSION 1u
#define OPEN_REFLEX_FEATURE15_MAX_DIM 8192u
#define OPEN_REFLEX_FEATURE15_RING_SIZE 8u

typedef struct OpenReflexFeature15Handle_T* OpenReflexFeature15Handle;

typedef enum OpenReflexFeature15Result {
    ORFX_F15_OK = 0,
    ORFX_F15_ERR_INVALID_ARG = -1,
    ORFX_F15_ERR_PROVIDER = -2,
    ORFX_F15_ERR_MISSING_RESOURCE = -3,
    ORFX_F15_ERR_INVALID_MATRIX = -4,
    ORFX_F15_ERR_EVAL_FAILED = -5,
    ORFX_F15_ERR_RING_FULL = -6,
    ORFX_F15_ERR_INVALID_SUBRECT = -7,
    ORFX_F15_ERR_UNSUPPORTED_SUBRECT = -8,
    ORFX_F15_ERR_UNSUPPORTED_OPTION = -9,
    ORFX_F15_ERR_STRUCT_MISMATCH = -10,
    ORFX_F15_ERR_UNSUPPORTED_FEATURE = -11
} OpenReflexFeature15Result;

typedef enum OpenReflexFeature15EvalFlags {
    ORFX_F15_EVAL_FLAG_NONE = 0u,
    // Documented Latewarp.EvalFlags bit 0 (skip pre-fill).
    // On provider ABI v2, deterministically selects OPEN_REFLEX_HOLE_FILL_UNWARPED.
    ORFX_F15_EVAL_FLAG_SKIP_PREFILL = 1u << 0,
    ORFX_F15_EVAL_FLAG_KNOWN_MASK = ORFX_F15_EVAL_FLAG_SKIP_PREFILL
} OpenReflexFeature15EvalFlags;

typedef enum OpenReflexFeature15FormatFlags {
    ORFX_F15_FMT_RGBA16F = 1u << 0,        // DXGI_FORMAT_R16G16B16A16_FLOAT
    ORFX_F15_FMT_R11G11B10F = 1u << 1,     // DXGI_FORMAT_R11G11B10_FLOAT
    ORFX_F15_FMT_R10G10B10A2_UNORM = 1u << 2, // DXGI_FORMAT_R10G10B10A2_UNORM
    ORFX_F15_FMT_RGBA8_UNORM = 1u << 3,    // DXGI_FORMAT_R8G8B8A8_UNORM
    ORFX_F15_FMT_BGRA8_UNORM = 1u << 4     // DXGI_FORMAT_B8G8R8A8_UNORM
} OpenReflexFeature15FormatFlags;

typedef struct OpenReflexFeature15Subrect {
    int32_t baseX;
    int32_t baseY;
    uint32_t width;
    uint32_t height;
} OpenReflexFeature15Subrect;

// Caller must initialize `structSize = sizeof(OpenReflexFeature15Caps)` and
// `version = OPEN_REFLEX_FEATURE15_ABI_VERSION` before calling QueryCaps().
typedef struct OpenReflexFeature15Caps {
    uint32_t structSize;
    uint32_t version;
    uint32_t supported;                  // 1 if device supports SM 6.0+ & >=1 typed UAV output format
    uint32_t providerAbiVersion;         // OpenReflex_Latewarp_GetVersion()
    uint32_t feature15AbiVersion;        // OPEN_REFLEX_FEATURE15_ABI_VERSION
    uint32_t maxWidth;                   // OPEN_REFLEX_FEATURE15_MAX_DIM
    uint32_t maxHeight;                  // OPEN_REFLEX_FEATURE15_MAX_DIM
    uint32_t ringSize;                   // OPEN_REFLEX_FEATURE15_RING_SIZE
    uint32_t highestShaderModel;         // D3D_SHADER_MODEL value (e.g. 0x66 for SM 6.6)
    uint32_t waveOps;                    // D3D12_FEATURE_DATA_D3D12_OPTIONS1::WaveOps
    uint32_t int64ShaderOps;             // D3D12_FEATURE_DATA_D3D12_OPTIONS1::Int64ShaderOps
    uint32_t supportsScatter64;          // 1 if SM 6.6 + Int64ShaderOps fast path is supported
    uint32_t supportsScatter32Fallback;  // 1 if SM 6.0 universal 32-bit fallback is supported
    uint32_t supportedOutputFormats;     // Bitmask of OpenReflexFeature15FormatFlags with UAV_TYPED_STORE
    uint32_t supportedSrgbOutputFormats; // Subset of RGBA8/BGRA8 UNORM supporting typed UAV store
    uint32_t supportsSubrectCrop;        // 0 until Dx12FrameWarp shaders carry native subrect bounds
    uint32_t supportsJitterOffset;       // 1 (CPU unjittering via OpenReflex_Latewarp_EvaluateFencedEx)
    uint32_t supportsSkipPrefillFlag;    // 1 (maps to OPEN_REFLEX_HOLE_FILL_UNWARPED)
} OpenReflexFeature15Caps;

typedef struct OpenReflexFeature15CreateDesc {
    uint32_t structSize;                 // sizeof(OpenReflexFeature15CreateDesc)
    uint32_t version;                    // OPEN_REFLEX_FEATURE15_ABI_VERSION
    ID3D12Device* device;                // REQUIRED
    uint32_t maxWidth;                   // REQUIRED (1..OPEN_REFLEX_FEATURE15_MAX_DIM)
    uint32_t maxHeight;                  // REQUIRED (1..OPEN_REFLEX_FEATURE15_MAX_DIM)
} OpenReflexFeature15CreateDesc;

typedef struct OpenReflexFeature15EvalDesc {
    uint32_t structSize;                 // sizeof(OpenReflexFeature15EvalDesc)
    uint32_t version;                    // OPEN_REFLEX_FEATURE15_ABI_VERSION
    uint32_t width;                      // Output/render width
    uint32_t height;                     // Output/render height
    uint32_t depthWidth;                 // 0 = same as width
    uint32_t depthHeight;                // 0 = same as height

    // Inputs in NON_PIXEL_SHADER_RESOURCE, output in UNORDERED_ACCESS.
    ID3D12Resource* hudless;             // REQUIRED (Latewarp.HudlessColor)
    ID3D12Resource* depth;               // REQUIRED (Depth)
    ID3D12Resource* output;              // REQUIRED (Output)
    ID3D12Resource* backbuffer;          // optional (Latewarp.Backbuffer)
    ID3D12Resource* uiColorAlpha;        // optional (Latewarp.UIColorAlpha)
    ID3D12Resource* noWarpMask;          // optional (Latewarp.NoWarpMask)

    // Per-resource subrects ({0,0,0,0} = full expected extent).
    // Validated strictly against ID3D12Resource::GetDesc().
    // Negative origins, zero non-empty dims, non-null subrect on null resource,
    // or out-of-bounds rects return ORFX_F15_ERR_INVALID_SUBRECT (-7).
    // Valid cropped/offset subrects unsupported by ABI v2 return ORFX_F15_ERR_UNSUPPORTED_SUBRECT (-8).
    OpenReflexFeature15Subrect hudlessSubrect;
    OpenReflexFeature15Subrect depthSubrect;
    OpenReflexFeature15Subrect outputSubrect;
    OpenReflexFeature15Subrect backbufferSubrect;
    OpenReflexFeature15Subrect uiColorAlphaSubrect;
    OpenReflexFeature15Subrect noWarpMaskSubrect;

    // Route 1 (CPU latch): 4 row-major 4x4 float matrices (clip = world * V * P).
    const float* targetWorldToView;
    const float* targetViewToClip;
    const float* renderedWorldToView;
    const float* renderedViewToClip;

    // Route 2 (GPU late-latch): >=128-byte buffer [M, inv(M)]. Overrides pointers when non-null.
    // Must be in COPY_SOURCE (or GENERIC_READ on upload heaps). Ignored when isRenderedFrame != 0.
    ID3D12Resource* matrixBuffer;

    // Signed NDC projection jitter offset (Jitter.Offset.{X,Y}) removed from
    // renderedViewToClip on the CPU timeline via OpenReflex_Latewarp_EvaluateFencedEx.
    // Non-finite values return ORFX_F15_ERR_INVALID_ARG (-1).
    // Non-zero jitter paired with GPU matrixBuffer returns ORFX_F15_ERR_UNSUPPORTED_OPTION (-9).
    // Callers needing independent targetJitterX/Y can call OpenReflex_Latewarp_EvaluateFencedEx directly.
    float jitterX;
    float jitterY;

    uint32_t evalFlags;                  // OpenReflexFeature15EvalFlags (Latewarp.EvalFlags)
    uint32_t depthInverted;              // 1 = reversed-Z, 0 = standard-Z
    uint32_t premultipliedUiAlpha;       // 0 = straight alpha, 1 = premultiplied
    uint32_t isRenderedFrame;            // 1 = passthrough composite (no warp), 0 = warp
    uint32_t holeFillMode;               // OpenReflexHoleFillMode
    uint32_t frameId;                    // Noise seed for EdgeDither (Latewarp.FrameID)
    uint32_t hdrOutput;                  // 0 = SDR clamp [0,1], 1 = preserve >1.0 in BackbufferDelta
    uint32_t colorFlags;                 // OpenReflexLatewarpColorFlags
} OpenReflexFeature15EvalDesc;

// Returns OPEN_REFLEX_FEATURE15_ABI_VERSION.
ORFX_F15_API uint32_t OpenReflex_Feature15_GetVersion(void);

// Queries real D3D12 shader model, wave/int64 ops, and typed UAV store format support.
// Returns ORFX_F15_OK (0) on success, or negative OpenReflexFeature15Result on failure.
ORFX_F15_API int32_t OpenReflex_Feature15_QueryCaps(ID3D12Device* device,
                                                    OpenReflexFeature15Caps* outCaps);

// Creates a clean-room Feature 15 handle backed by open_latewarp_provider.dll ABI v2.
ORFX_F15_API int32_t OpenReflex_Feature15_Create(const OpenReflexFeature15CreateDesc* desc,
                                                 OpenReflexFeature15Handle* outHandle);

// Records one fenced evaluation. `outToken` MUST be non-null; pass it to Retire() after GPU
// completion or Discard() if dropped unsubmitted. Returns ORFX_F15_ERR_RING_FULL (-6) when
// all 8 ring slots are still live.
ORFX_F15_API int32_t OpenReflex_Feature15_EvaluateFenced(OpenReflexFeature15Handle handle,
                                                         ID3D12GraphicsCommandList* cmdList,
                                                         const OpenReflexFeature15EvalDesc* desc,
                                                         OpenReflexLatewarpToken* outToken);

// Retires a GPU-completed evaluation token, freeing its ring slot.
ORFX_F15_API void OpenReflex_Feature15_Retire(OpenReflexFeature15Handle handle,
                                              const OpenReflexLatewarpToken* token);

// Releases an unsubmitted evaluation token, forcing scatter buffer re-clear if needed.
ORFX_F15_API void OpenReflex_Feature15_Discard(OpenReflexFeature15Handle handle,
                                               const OpenReflexLatewarpToken* token);

// Recreates the underlying provider instance at the handle's configured maxWidth/maxHeight,
// resetting ring slot tracking and scatter history. Caller MUST ensure GPU work is idle.
ORFX_F15_API int32_t OpenReflex_Feature15_Reset(OpenReflexFeature15Handle handle);

// Destroys the handle and releases its provider and device references.
// Caller MUST ensure GPU work referencing this handle is idle.
ORFX_F15_API void OpenReflex_Feature15_Release(OpenReflexFeature15Handle handle);

// Returns the calling thread's last error for `handle` (isolated per-thread even under
// concurrent access to the same handle), or the calling thread's last QueryCaps/Create
// error when `handle` is NULL.
ORFX_F15_API const char* OpenReflex_Feature15_GetLastError(OpenReflexFeature15Handle handle);

#ifdef __cplusplus
}
#endif
