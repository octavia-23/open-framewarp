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

#define OPEN_REFLEX_PROVIDER_ABI_VERSION 1u

typedef struct OpenReflexLatewarpHandle_T* OpenReflexLatewarpHandle;

typedef enum OpenReflexHoleFillMode {
    OPEN_REFLEX_HOLE_FILL_UNWARPED = 0,
    OPEN_REFLEX_HOLE_FILL_EDGE_DITHER = 1,
    OPEN_REFLEX_HOLE_FILL_NEIGHBOR_INPAINT = 2
} OpenReflexHoleFillMode;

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
} OpenReflexLatewarpEvalDesc;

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

// Records one evaluation. Returns -6 if all ring slots are still in use (never overwrites live GPU state).
ORFX_API int32_t OpenReflex_Latewarp_Evaluate(OpenReflexLatewarpHandle handle,
                                              ID3D12GraphicsCommandList* cmdList,
                                              const OpenReflexLatewarpEvalDesc* desc);

// Fenced evaluation: returns an explicit ownership token to pass to Retire() (after GPU completion)
// or Discard() (if the command list is dropped before submission). Returns -6 if all ring slots are in use.
ORFX_API int32_t OpenReflex_Latewarp_EvaluateFenced(OpenReflexLatewarpHandle handle,
                                                    ID3D12GraphicsCommandList* cmdList,
                                                    const OpenReflexLatewarpEvalDesc* desc,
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
