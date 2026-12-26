#pragma once

#include <vulkan/vulkan.h>
#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#   if defined(OPEN_REFLEX_PROVIDER_VK_EXPORTS)
#       define ORFX_VK_API __declspec(dllexport)
#   else
#       define ORFX_VK_API __declspec(dllimport)
#   endif
#elif defined(__GNUC__) || defined(__clang__)
#   define ORFX_VK_API __attribute__((visibility("default")))
#else
#   define ORFX_VK_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Clean-room, vendor-neutral C ABI for Open Reflex Latewarp on Vulkan.
// Mirrors the DX12 provider ABI v2 ownership and error contract with zero
// proprietary dependencies. Works on desktop Vulkan drivers and Android
// bionic arm64-v8a (Adreno/Mali/etc.) with dynamic vkGetDeviceProcAddr loading.

#define OPEN_REFLEX_PROVIDER_VK_ABI_VERSION 2u
#define OPEN_REFLEX_PROVIDER_VK_RING_SIZE 8u

typedef struct OpenReflexLatewarpVkHandle_T* OpenReflexLatewarpVkHandle;

typedef enum OpenReflexLatewarpVkHoleFillMode {
    OPEN_REFLEX_VK_HOLE_FILL_UNWARPED = 0,
    OPEN_REFLEX_VK_HOLE_FILL_EDGE_DITHER = 1,
    OPEN_REFLEX_VK_HOLE_FILL_NEIGHBOR_INPAINT = 2
} OpenReflexLatewarpVkHoleFillMode;

typedef enum OpenReflexLatewarpVkColorFlags {
    OPEN_REFLEX_VK_COLOR_HUDLESS_SRGB = 1u << 0,
    OPEN_REFLEX_VK_COLOR_BACKBUFFER_SRGB = 1u << 1,
    OPEN_REFLEX_VK_COLOR_UI_SRGB = 1u << 2,
    OPEN_REFLEX_VK_COLOR_OUTPUT_SRGB = 1u << 3
} OpenReflexLatewarpVkColorFlags;

typedef enum OpenReflexLatewarpVkTokenFlags {
    OPEN_REFLEX_VK_TOKEN_IS_SCATTER = 1u << 0,
    OPEN_REFLEX_VK_TOKEN_IS_PASSTHROUGH = 1u << 1,
    OPEN_REFLEX_VK_TOKEN_USES_EXTERNAL_MATRIX = 1u << 2,
    OPEN_REFLEX_VK_TOKEN_CLEARED_SCATTER = 1u << 3
} OpenReflexLatewarpVkTokenFlags;

typedef struct OpenReflexLatewarpVkCreateDesc {
    uint32_t structSize; // sizeof(OpenReflexLatewarpVkCreateDesc)
    uint32_t maxWidth;
    uint32_t maxHeight;

    VkPhysicalDevice physicalDevice;
    VkDevice device;
    PFN_vkGetDeviceProcAddr getDeviceProcAddr;
    PFN_vkGetPhysicalDeviceMemoryProperties getMemoryProperties;
    PFN_vkGetPhysicalDeviceProperties getPhysicalDeviceProperties;
    VkDeviceSize maxStorageBufferRange; // 0 = auto-query via getPhysicalDeviceProperties

    // Precompiled SPIR-V bytecode (caller-owned memory; only read during Create).
    // scatter/resolve require shaderBufferInt64Atomics; scatter32*/resolve32 are
    // the universal Vulkan 1.1+ fallback.
    const uint32_t* gatherSpirv;
    size_t gatherSpirvSizeBytes;
    const uint32_t* scatterSpirv;
    size_t scatterSpirvSizeBytes;
    const uint32_t* resolveSpirv;
    size_t resolveSpirvSizeBytes;
    const uint32_t* scatter32DepthSpirv;
    size_t scatter32DepthSpirvSizeBytes;
    const uint32_t* scatter32CoordSpirv;
    size_t scatter32CoordSpirvSizeBytes;
    const uint32_t* resolve32Spirv;
    size_t resolve32SpirvSizeBytes;

    uint32_t hasBufferInt64Atomics;
    uint32_t forceScatter32;
    VkFormat outputFormat;          // RGBA16F, RGBA8, RGB10_A2, or gated BGRA8
    uint32_t allowFormatlessBgra8;  // Set only when device enables storageWriteWithoutFormat for BGRA8
} OpenReflexLatewarpVkCreateDesc;

typedef struct OpenReflexLatewarpVkEvalDesc {
    uint32_t structSize; // sizeof(OpenReflexLatewarpVkEvalDesc)
    uint32_t width;
    uint32_t height;
    uint32_t depthWidth;  // 0 = same as width
    uint32_t depthHeight; // 0 = same as height

    // Required views.
    VkImageView hudless;
    VkImageView depth;
    VkImageView output;

    // Optional views.
    VkImageView backbuffer;     // enables BackbufferDelta blend when non-null
    VkImageView uiColorAlpha;   // optional UI overlay
    VkImageView noWarpMask;     // optional per-pixel static mask
    VkImageView historyHudless; // optional previous-frame color (requires historyDepth + history camera)
    VkImageView historyDepth;   // optional previous-frame depth

    // Explicit image layouts & format (outputLayout must be GENERAL; outputFormat must match Create).
    VkImageLayout inputLayout;  // SHADER_READ_ONLY_OPTIMAL or GENERAL
    VkImageLayout outputLayout; // MUST be VK_IMAGE_LAYOUT_GENERAL
    VkFormat outputFormat;

    // Route 1 (CPU latch): 4 row-major 4x4 float matrices (clip = world * V * P).
    const float* targetWorldToView;
    const float* targetViewToClip;
    const float* renderedWorldToView;
    const float* renderedViewToClip;

    // Route 2 (GPU late-latch): 128-byte buffer [targetToRendered, renderedToTarget].
    // Overrides CPU matrix pointers when non-null and isRenderedFrame == 0.
    // Offset must be 4-byte aligned. Buffer must have TRANSFER_SRC usage.
    VkBuffer matrixBuffer;
    VkDeviceSize matrixBufferOffset;

    // Optional previous rendered camera for temporal NeighborInpaint (both pointers or neither).
    const float* historyWorldToView;
    const float* historyViewToClip;
    uint32_t historyConfidenceInAlpha;

    uint32_t depthInverted;        // 1 = reversed-Z, 0 = standard-Z
    uint32_t premultipliedUiAlpha; // 0 = straight alpha, 1 = premultiplied
    uint32_t isRenderedFrame;      // 1 = passthrough composite (no warp)
    uint32_t holeFillMode;         // OpenReflexLatewarpVkHoleFillMode
    uint32_t frameId;              // noise seed for EdgeDither
    uint32_t hdrOutput;            // 0 = SDR clamp [0,1], 1 = preserve >1.0 in BackbufferDelta
    uint32_t colorFlags;           // OpenReflexLatewarpVkColorFlags bitmask (reserved for sRGB-aware backends; must be 0 or valid bits)
} OpenReflexLatewarpVkEvalDesc;

// 128-byte CPU late-latch matrix pair matching WarpMatrixBuffer layout.
typedef struct OpenReflexLatewarpVkMatrices {
    float targetToRendered[16];
    float renderedToTarget[16];
} OpenReflexLatewarpVkMatrices;

typedef struct OpenReflexLatewarpVkToken {
    uint64_t tokenId;
    uint32_t slot;
    uint32_t scatterGen;
    uint32_t flags; // OpenReflexLatewarpVkTokenFlags bitmask
    uint32_t valid;
} OpenReflexLatewarpVkToken;

// Returns ABI version (OPEN_REFLEX_PROVIDER_VK_ABI_VERSION).
ORFX_VK_API uint32_t OpenReflex_LatewarpVk_GetVersion(void);

// Returns the last error for `handle`, or the calling thread's last Create() error when `handle` is NULL.
// Thread-safe via per-handle mutex and thread_local error storage.
ORFX_VK_API const char* OpenReflex_LatewarpVk_GetLastError(OpenReflexLatewarpVkHandle handle);

// Returns 0 on success, negative error code on failure:
//   -1 invalid arguments (null pointers, structSize mismatch, zero or >8192 dims, bad SPIR-V alignment)
//   -2 backend initialization failure (format/device/pipeline/memory error)
ORFX_VK_API int32_t OpenReflex_LatewarpVk_Create(const OpenReflexLatewarpVkCreateDesc* desc,
                                                 OpenReflexLatewarpVkHandle* outHandle);

// Destroys a handle created by OpenReflex_LatewarpVk_Create. Safe to call with NULL.
ORFX_VK_API void OpenReflex_LatewarpVk_Destroy(OpenReflexLatewarpVkHandle handle);

// Overwrites the 128-byte matrix block of the live slot owned by `token` prior to vkQueueSubmit.
// Returns 0 on success, -1 on null arguments, -7 on invalid/stale/retired/passthrough/external-matrix token.
ORFX_VK_API int32_t OpenReflex_LatewarpVk_UpdateLateLatch(OpenReflexLatewarpVkHandle handle,
                                                          const OpenReflexLatewarpVkToken* token,
                                                          const OpenReflexLatewarpVkMatrices* matrices);

// Fenced evaluation with strict 8-slot ring ownership.
// `outToken` MUST be non-null. Returns:
//    0 success
//   -1 null handle / cmd / desc / outToken
//   -2 structSize mismatch
//   -3 missing required views or invalid image layout/format
//   -4 invalid dimensions, missing/partial camera matrices, or unaligned matrixBufferOffset
//   -5 backend record() failure
//   -6 all 8 ring slots are in use; call Retire() or Discard() first
ORFX_VK_API int32_t OpenReflex_LatewarpVk_EvaluateFenced(OpenReflexLatewarpVkHandle handle,
                                                         VkCommandBuffer cmd,
                                                         const OpenReflexLatewarpVkEvalDesc* desc,
                                                         OpenReflexLatewarpVkToken* outToken);

// Marks `token`'s slot free once GPU execution for its command buffer has completed.
// Safely ignores NULL, invalid, or stale tokens.
ORFX_VK_API void OpenReflex_LatewarpVk_Retire(OpenReflexLatewarpVkHandle handle,
                                              const OpenReflexLatewarpVkToken* token);

// Releases an unsubmitted recording. If it carried a scatter buffer clear, the next
// ScatterResolve is forced to re-clear so stale pixels cannot leak.
// Safely ignores NULL, invalid, or stale tokens.
ORFX_VK_API void OpenReflex_LatewarpVk_Discard(OpenReflexLatewarpVkHandle handle,
                                               const OpenReflexLatewarpVkToken* token);

#ifdef __cplusplus
}
#endif
