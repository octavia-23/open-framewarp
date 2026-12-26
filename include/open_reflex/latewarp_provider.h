#pragma once

#include <d3d12.h>
#include <stdint.h>

#if defined(_WIN32)
#   if defined(OPEN_REFLEX_PROVIDER_EXPORTS)
#       define ORFX_API __declspec(dllexport)
#   else
#       define ORFX_API __declspec(dllimport)
#   endif
#else
#   define ORFX_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Clean, vendor-neutral C ABI for Open Reflex Latewarp on DirectX 12.
// Works on NVIDIA (GTX/RTX), AMD (RDNA 1-4), and Intel (Arc/Xe) with zero NVIDIA DLLs.
// Mirrors the exact runtime contract documented for Latewarp injectors
// (reflex2warp, reflex2-framewarp-reshade, OptiScaler, reflex2-warp-lab).

#define OPEN_REFLEX_PROVIDER_ABI_VERSION 2u
#define OPEN_REFLEX_PROVIDER_EVAL_EX_VERSION 1u

typedef struct OpenReflexLatewarpHandle_T* OpenReflexLatewarpHandle;

typedef enum OpenReflexHoleFillMode {
    OPEN_REFLEX_HOLE_FILL_UNWARPED = 0,
    OPEN_REFLEX_HOLE_FILL_EDGE_DITHER = 1,
    OPEN_REFLEX_HOLE_FILL_NEIGHBOR_INPAINT = 2
} OpenReflexHoleFillMode;

typedef enum OpenReflexLatewarpColorFlags {
    OPEN_REFLEX_COLOR_HUDLESS_SRGB = 1u << 0,
    OPEN_REFLEX_COLOR_BACKBUFFER_SRGB = 1u << 1,
    OPEN_REFLEX_COLOR_UI_SRGB = 1u << 2,
    OPEN_REFLEX_COLOR_OUTPUT_SRGB = 1u << 3
} OpenReflexLatewarpColorFlags;

// Additive eval flags for OpenReflex_Latewarp_EvaluateFencedEx.
typedef enum OpenReflexLatewarpEvalFlags {
    OPEN_REFLEX_EVAL_FLAG_NONE = 0u,
    // Documented Latewarp.EvalFlags bit 0 (skip pre-fill).
    // Deterministically selects OPEN_REFLEX_HOLE_FILL_UNWARPED.
    OPEN_REFLEX_EVAL_FLAG_SKIP_PREFILL = 1u << 0,
    OPEN_REFLEX_EVAL_FLAG_KNOWN_MASK = OPEN_REFLEX_EVAL_FLAG_SKIP_PREFILL
} OpenReflexLatewarpEvalFlags;

typedef struct OpenReflexLatewarpCreateDesc {
    ID3D12Device* device;
    uint32_t maxWidth;
    uint32_t maxHeight;
} OpenReflexLatewarpCreateDesc;

typedef struct OpenReflexLatewarpEvalDesc {
    uint32_t structSize;                 // sizeof(OpenReflexLatewarpEvalDesc)
    uint32_t width;
    uint32_t height;
    uint32_t depthWidth;                 // 0 = same as width
    uint32_t depthHeight;                // 0 = same as height

    // Inputs in NON_PIXEL_SHADER_RESOURCE, output in UNORDERED_ACCESS.
    ID3D12Resource* hudless;             // REQUIRED
    ID3D12Resource* depth;               // REQUIRED
    ID3D12Resource* output;              // REQUIRED
    ID3D12Resource* backbuffer;          // optional (enables BackbufferDelta blend)
    ID3D12Resource* uiColorAlpha;        // optional
    ID3D12Resource* noWarpMask;          // optional

    // Route 1 (CPU latch): 4 row-major 4x4 float matrices (clip = world * V * P).
    const float* targetWorldToView;
    const float* targetViewToClip;
    const float* renderedWorldToView;
    const float* renderedViewToClip;

    // Route 2 (GPU late-latch): 128-byte buffer [M, inv(M)]. Overrides pointers when non-null.
    // Must be in D3D12_RESOURCE_STATE_COPY_SOURCE (or D3D12_RESOURCE_STATE_GENERIC_READ on upload heaps).
    // Ignored when isRenderedFrame != 0.
    ID3D12Resource* matrixBuffer;

    uint32_t depthInverted;              // 1 = reversed-Z (default), 0 = standard-Z
    uint32_t premultipliedUiAlpha;       // 0 = straight alpha, 1 = premultiplied
    uint32_t isRenderedFrame;            // 1 = passthrough composite (no warp)
    uint32_t holeFillMode;               // OpenReflexHoleFillMode
    uint32_t frameId;                    // used as noise seed for EdgeDither
    uint32_t hdrOutput;                  // 0 = SDR clamp [0,1], 1 = preserve >1.0 in BackbufferDelta (reuses tail padding)
    uint32_t colorFlags;                 // Optional ABI v2 extension. See OpenReflexLatewarpColorFlags.
} OpenReflexLatewarpEvalDesc;

typedef struct OpenReflexLatewarpSubrect {
    int32_t baseX;
    int32_t baseY;
    uint32_t width;
    uint32_t height;
} OpenReflexLatewarpSubrect;

// Additive extension descriptor for OpenReflex_Latewarp_EvaluateFencedEx.
// Keeps OPEN_REFLEX_PROVIDER_ABI_VERSION == 2u and OpenReflexLatewarpEvalDesc
// 100% binary compatible for existing v2 callers.
typedef struct OpenReflexLatewarpEvalDescEx {
    uint32_t structSize;                 // sizeof(OpenReflexLatewarpEvalDescEx)
    uint32_t version;                    // OPEN_REFLEX_PROVIDER_EVAL_EX_VERSION
    OpenReflexLatewarpEvalDesc base;     // Standard ABI v2 eval descriptor

    // Signed NDC projection jitter offsets removed on the CPU timeline before
    // building warp matrices (matches WarpDispatchConfig::*ProjectionJitter).
    // Non-zero jitter requires CPU 4-matrix pointers (rejected with -9 when
    // paired with a GPU matrixBuffer on a warped frame).
    float renderedJitterX;
    float renderedJitterY;
    float targetJitterX;
    float targetJitterY;

    // Bitmask of OpenReflexLatewarpEvalFlags. Unknown bits return -9.
    uint32_t evalFlags;

    // Per-resource subrects ({0,0,0,0} = full expected extent).
    // Negative origins, half-zero dims, non-zero subrect on null resource,
    // or out-of-bounds rects return -7.
    // Valid cropped or non-zero-origin subrects return -8 until Dx12FrameWarp
    // shaders carry native subrect bounds.
    OpenReflexLatewarpSubrect hudlessSubrect;
    OpenReflexLatewarpSubrect depthSubrect;
    OpenReflexLatewarpSubrect outputSubrect;
    OpenReflexLatewarpSubrect backbufferSubrect;
    OpenReflexLatewarpSubrect uiColorAlphaSubrect;
    OpenReflexLatewarpSubrect noWarpMaskSubrect;
} OpenReflexLatewarpEvalDescEx;

typedef struct OpenReflexLatewarpToken {
    uint64_t tokenId;
    uint32_t slot;
    uint32_t scatterGen;
    uint32_t flags; // bit 0: isScatter, bit 1: isPassthrough, bit 2: usesExternalMatrix, bit 3: clearedScatter
    uint32_t valid;
} OpenReflexLatewarpToken;

// Returns ABI version (OPEN_REFLEX_PROVIDER_ABI_VERSION).
ORFX_API uint32_t OpenReflex_Latewarp_GetVersion(void);

// Returns 0 on success, non-zero HRESULT/error code on failure.
ORFX_API int32_t OpenReflex_Latewarp_Create(const OpenReflexLatewarpCreateDesc* desc,
                                            OpenReflexLatewarpHandle* outHandle);

// Fenced evaluation (mandatory in ABI v2; the tokenless legacy Evaluate() export was removed
// because callers could never retire or discard its ring slot).
// `outToken` MUST be non-null (returns -1 without consuming a slot if NULL).
// Pass the returned token to Retire() after GPU completion, or Discard() if dropped unsubmitted.
// Returns -6 if all ring slots are still in use.
ORFX_API int32_t OpenReflex_Latewarp_EvaluateFenced(OpenReflexLatewarpHandle handle,
                                                    ID3D12GraphicsCommandList* cmdList,
                                                    const OpenReflexLatewarpEvalDesc* desc,
                                                    OpenReflexLatewarpToken* outToken);

// Additive extended fenced evaluation supporting projection jitter unjittering,
// evalFlags, and strict per-resource subrect validation while preserving full
// ABI v2 binary compatibility.
// Additional error codes:
//   -7: invalid subrect (negative origin, half-zero dims, OOB, or non-zero on null resource)
//   -8: valid cropped/offset subrect unsupported by current Dx12FrameWarp shaders
//   -9: unsupported evalFlags bits or non-zero jitter combined with GPU matrixBuffer
ORFX_API int32_t OpenReflex_Latewarp_EvaluateFencedEx(OpenReflexLatewarpHandle handle,
                                                      ID3D12GraphicsCommandList* cmdList,
                                                      const OpenReflexLatewarpEvalDescEx* desc,
                                                      OpenReflexLatewarpToken* outToken);

ORFX_API void OpenReflex_Latewarp_Retire(OpenReflexLatewarpHandle handle,
                                         const OpenReflexLatewarpToken* token);

ORFX_API void OpenReflex_Latewarp_Discard(OpenReflexLatewarpHandle handle,
                                          const OpenReflexLatewarpToken* token);

ORFX_API void OpenReflex_Latewarp_Destroy(OpenReflexLatewarpHandle handle);

// Returns the last error for `handle`, or the calling thread's last Create() error when `handle` is NULL.
ORFX_API const char* OpenReflex_Latewarp_GetLastError(OpenReflexLatewarpHandle handle);

#ifdef __cplusplus
}
#endif
