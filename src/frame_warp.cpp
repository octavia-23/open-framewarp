#include "open_reflex/frame_warp.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace open_reflex {

WarpPath selectWarpPath(const CameraState& target,
                        const CameraState& rendered,
                        const WarpOptions& options,
                        float* outRotationDeg)
{
    if (options.useAsyncMatrixBuffer) {
        if (outRotationDeg) {
            *outRotationDeg = relativeRotationDegrees(target.worldToView, rendered.worldToView);
        }
        return WarpPath::ScatterResolve;
    }

    if (nearlyEqual(target.worldToView, rendered.worldToView, 1e-6f) &&
        nearlyEqual(target.viewToClip, rendered.viewToClip, 1e-6f)) {
        if (outRotationDeg) {
            *outRotationDeg = 0.0f;
        }
        return WarpPath::Passthrough;
    }

    const float rotDeg = relativeRotationDegrees(target.worldToView, rendered.worldToView);
    if (outRotationDeg) {
        *outRotationDeg = rotDeg;
    }

    if (rotDeg > options.gatherMaxRotationDeg) {
        return WarpPath::ScatterResolve;
    }

    WarpMatrixBuffer buf{};
    if (!buildWarpMatrices(target, rendered, buf)) {
        return WarpPath::Passthrough;
    }

    // Check that the screen center at mid-depth remains well inside NDC bounds.
    constexpr float testDepth = 0.5f;
    const Vec4 reproj = transform({0.0f, 0.0f, testDepth, 1.0f}, buf.targetToRendered);
    if (std::fabs(reproj.w) < 1e-6f) {
        return WarpPath::ScatterResolve;
    }
    const float ndcX = reproj.x / reproj.w;
    const float ndcY = reproj.y / reproj.w;
    if (!std::isfinite(ndcX) || !std::isfinite(ndcY) ||
        std::fabs(ndcX) > options.gatherMaxCenterShiftNdc ||
        std::fabs(ndcY) > options.gatherMaxCenterShiftNdc) {
        return WarpPath::ScatterResolve;
    }

    return WarpPath::Gather;
}

WarpPlan planFrameWarp(const WarpDispatchConfig& config)
{
    WarpPlan plan{};
    if (config.width == 0 || config.height == 0 || config.width > 8192 || config.height > 8192) {
        return plan;
    }

    const uint32_t depthW = config.depthWidth ? config.depthWidth : config.width;
    const uint32_t depthH = config.depthHeight ? config.depthHeight : config.height;
    if (depthW > 8192 || depthH > 8192) {
        return plan;
    }

    WarpMatrixBuffer matrices{};
    const bool matricesOk = buildWarpMatrices(config.targetCamera, config.renderedCamera, matrices);
    if (!matricesOk && !config.options.useAsyncMatrixBuffer) {
        plan.valid = true;
        plan.path = WarpPath::Passthrough;
    } else {
        plan.valid = true;
        plan.path = selectWarpPath(config.targetCamera, config.renderedCamera, config.options, &plan.rotationDeg);
    }

    WarpConstants& c = plan.constants;
    c.targetToRendered = matrices.targetToRendered;
    c.renderedToTarget = matrices.renderedToTarget;
    c.outputSize[0] = config.width;
    c.outputSize[1] = config.height;
    c.depthSize[0] = depthW;
    c.depthSize[1] = depthH;
    c.invOutputSize[0] = 1.0f / static_cast<float>(config.width);
    c.invOutputSize[1] = 1.0f / static_cast<float>(config.height);
    c.ditherRadiusPx = std::max(1.0f, static_cast<float>(config.width) * config.options.ditherRadiusScale);
    c.noiseSeed = config.noiseSeed;
    c.depthInverted = config.options.depthInverted ? 1u : 0u;
    c.holeFillMode = static_cast<uint32_t>(config.options.holeFillMode);
    c.compositeMode = static_cast<uint32_t>(config.options.compositeMode);
    c.flags = (config.options.hasUi ? 1u : 0u) |
              (config.options.premultipliedUiAlpha ? 2u : 0u) |
              (config.options.hasNoWarpMask ? 4u : 0u) |
              (config.options.hdrOutput ? 8u : 0u);
    c.noWarpThreshold = config.options.noWarpThreshold;
    return plan;
}

uint64_t packScatterPayload(float rawDepth, bool depthInverted, bool noWarp, uint32_t srcX, uint32_t srcY, uint32_t gen)
{
    const float clamped = (rawDepth > 0.0f) ? std::min(rawDepth, 1.0f) : 0.0f;
    const float ordered = depthInverted ? clamped : (1.0f - clamped);
    uint32_t bits = 0u;
    if (ordered != 0.0f) {
        std::memcpy(&bits, &ordered, sizeof(bits));
    }
    const uint32_t g = std::clamp(gen, 1u, 63u);
    const uint32_t depth25 = bits >> 5u;
    const uint32_t high = (g << 26u) | (depth25 << 1u) | (noWarp ? 1u : 0u);
    const uint32_t low = (g << 26u) | ((srcY & 0x1FFFu) << 13u) | (srcX & 0x1FFFu);
    return (static_cast<uint64_t>(high) << 32u) | static_cast<uint64_t>(low);
}

void unpackScatterPayload(uint64_t payload, bool& outNoWarp, uint32_t& outSrcX, uint32_t& outSrcY)
{
    const uint32_t high = static_cast<uint32_t>(payload >> 32u);
    const uint32_t low = static_cast<uint32_t>(payload & 0xFFFFFFFFu);
    outNoWarp = (high & 1u) != 0u;
    outSrcX = low & 0x1FFFu;
    outSrcY = (low >> 13u) & 0x1FFFu;
}

} // namespace open_reflex
