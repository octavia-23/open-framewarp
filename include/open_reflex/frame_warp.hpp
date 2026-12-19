#pragma once

#include "open_reflex/math.hpp"
#include <cstdint>

namespace open_reflex {

enum class WarpPath : uint32_t {
    Passthrough = 0,     // Identical camera or disabled warp: composite only
    Gather = 1,          // Small rotation (< threshold) and center on screen: 1 pass, zero atomics
    ScatterResolve = 2   // Large rotation / translation or async matrix buffer: 2 passes
};

enum class HoleFillMode : uint32_t {
    UnwarpedFallback = 0, // Fill holes with unwarped hudless color at the destination pixel
    EdgeDither = 1,       // Stochastic probe dither near disocclusion edges
    NeighborInpaint = 2   // Distance-weighted pull from nearby valid warped pixels
};

enum class CompositeMode : uint32_t {
    Plain = 0,           // out = hudless(src) * (1 - ui.a) + ui.rgb
    BackbufferDelta = 1  // out = saturate(backbuffer(dst) + (hudless(src) - hudless(dst)) * (1 - ui.a))
};

struct WarpOptions {
    float gatherMaxRotationDeg = 2.0f;
    float gatherMaxCenterShiftNdc = 0.35f;
    float ditherRadiusScale = 32.0f / 2160.0f; // Relative to output width
    float noWarpThreshold = 0.0f;
    bool depthInverted = true;
    bool premultipliedUiAlpha = false;
    bool useAsyncMatrixBuffer = false;
    HoleFillMode holeFillMode = HoleFillMode::NeighborInpaint;
    CompositeMode compositeMode = CompositeMode::Plain;
    bool hasUi = false;
    bool hasNoWarpMask = false;
    bool hdrOutput = false; // When true, BackbufferDelta preserves extended range (> 1.0)
};

struct WarpDispatchConfig {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depthWidth = 0;
    uint32_t depthHeight = 0;
    uint32_t noiseSeed = 0;
    CameraState renderedCamera;
    CameraState targetCamera;
    WarpOptions options;
};

// Matches the GPU constant buffer layout shared between Vulkan (std140) and DX12 (cbuffer).
struct alignas(16) WarpConstants {
    Mat4 targetToRendered;
    Mat4 renderedToTarget;
    uint32_t outputSize[2] = {0, 0};
    uint32_t depthSize[2] = {0, 0};
    float invOutputSize[2] = {0.0f, 0.0f};
    float ditherRadiusPx = 0.0f;
    uint32_t noiseSeed = 0;
    uint32_t depthInverted = 1;
    uint32_t holeFillMode = 2;
    uint32_t compositeMode = 0;
    uint32_t flags = 0; // bit 0: hasUi, bit 1: premultipliedUiAlpha, bit 2: hasNoWarpMask
    float noWarpThreshold = 0.0f;
    uint32_t scatterGen = 1u; // 1..63 monotonic generation stamp (top 6 bits of scatter keys)
    float padding[2] = {0.0f, 0.0f};
};
static_assert(sizeof(WarpConstants) == 192, "WarpConstants must match std140/HLSL 192-byte layout");

struct WarpPlan {
    bool valid = false;
    WarpPath path = WarpPath::Passthrough;
    float rotationDeg = 0.0f;
    WarpConstants constants;
};

// Explicit ownership token returned by backend record().
// Callers must pass this token to updateLateLatchMatrices(), discardFrame() (if never submitted),
// or retireFrame() (only after the GPU finishes executing the command list/buffer).
struct WarpFrameToken {
    uint64_t tokenId = 0;        // Monotonic epoch unique per record() call (prevents stale/duplicate token collisions)
    uint32_t slot = 0;
    uint32_t scatterGen = 0;
    bool isScatter = false;
    bool isPassthrough = false;
    bool usesExternalMatrix = false;
    bool clearedScatter = false;
    bool valid = false;
};

// Validates dispatch parameters, builds camera-relative warp matrices, and selects the
// optimal GPU execution path (Passthrough / Gather / ScatterResolve).
WarpPlan planFrameWarp(const WarpDispatchConfig& config);

// Chooses the execution path from precomputed matrices and options.
WarpPath selectWarpPath(const CameraState& target,
                        const CameraState& rendered,
                        const WarpOptions& options,
                        float* outRotationDeg = nullptr);

// Pure CPU reference for scatter key packing (matches GLSL/HLSL packing bit-for-bit).
// High 32 bits: [31..26] gen (1..63) | [25..1] depth25 | [0] noWarpBit.
// Low 32 bits:  [31..26] gen (1..63) | [25..13] srcY (0..8191) | [12..0] srcX (0..8191).
uint64_t packScatterPayload(float rawDepth, bool depthInverted, bool noWarp, uint32_t srcX, uint32_t srcY, uint32_t gen = 1u);
void unpackScatterPayload(uint64_t payload, bool& outNoWarp, uint32_t& outSrcX, uint32_t& outSrcY);

} // namespace open_reflex
