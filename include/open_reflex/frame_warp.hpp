#pragma once

#include "open_reflex/math.hpp"
#include <cstdint>
#include <optional>

namespace open_reflex {

enum class WarpPath : uint32_t {
    Passthrough = 0,     // Identical camera or disabled warp: composite only
    Gather = 1,          // Small rotation and projected displacement: 1 pass, zero atomics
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
    float gatherMaxCenterShiftNdc = 0.35f; // Applied to all displacement probes.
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

struct ProjectionJitterNdc {
    float x = 0.0f;
    float y = 0.0f;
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
    // Set when the camera projections contain jitter and the actual color/depth
    // resources and target output are on a stable, unjittered pixel grid.
    // These signed NDC offsets are removed from the CPU projections.
    ProjectionJitterNdc renderedProjectionJitter{};
    ProjectionJitterNdc targetProjectionJitter{};
    // Optional previous rendered frame for NeighborInpaint. Clear this on cuts,
    // depth-convention changes, or when matching previous-frame resources are absent.
    // Built-in temporal rejection always checks reprojected view-volume/bounds,
    // 4-tap historyDepth consistency, and anchor color consistency against the
    // neighboring background pixel in the current frame (rejecting color-shifted
    // surfaces over static depth while preserving hidden disoccluded detail).
    std::optional<CameraState> historyCamera{};
    ProjectionJitterNdc historyProjectionJitter{};
    // Opt-in caller-supplied per-pixel confidence (in addition to built-in depth
    // and anchor color rejection). When true, previous HUD-less color alpha holds
    // static-surface confidence in [0,1] (0 = moving/invalid, 1 = reliable),
    // sampled conservatively via 4-tap min. Required to reject dynamic objects
    // that move purely inside an occluded region while visible neighbors match.
    bool historyConfidenceInAlpha = false;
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
    Mat4 renderedToHistory;
};
static_assert(sizeof(WarpConstants) == 256, "WarpConstants must match std140/HLSL 256-byte layout");
inline constexpr uint32_t kWarpHasHistory = 32u;
inline constexpr uint32_t kWarpHistoryConfidence = 64u;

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
