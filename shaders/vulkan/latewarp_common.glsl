// Open Reflex - Shared GLSL 450 definitions for cross-GPU Frame Warp (Vulkan PC & Android).
// Matches open_reflex::WarpConstants (256 bytes) and row-vector convention:
//   clip = worldPos * worldToView * viewToClip

#ifndef OPEN_REFLEX_LATEWARP_COMMON_GLSL
#define OPEN_REFLEX_LATEWARP_COMMON_GLSL

#ifndef OPEN_REFLEX_OUTPUT_FORMAT
#define OPEN_REFLEX_OUTPUT_FORMAT rgba16f
#endif
#ifdef OPEN_REFLEX_FORMATLESS_OUTPUT
#define OPEN_REFLEX_OUTPUT_LAYOUT layout(set = 0, binding = 8)
#else
#define OPEN_REFLEX_OUTPUT_LAYOUT layout(set = 0, binding = 8, OPEN_REFLEX_OUTPUT_FORMAT)
#endif

layout(set = 0, binding = 0) uniform texture2D t_Hudless;
layout(set = 0, binding = 1) uniform texture2D t_Depth;
layout(set = 0, binding = 2) uniform texture2D t_Backbuffer;
layout(set = 0, binding = 3) uniform texture2D t_UI;
layout(set = 0, binding = 4) uniform texture2D t_NoWarpMask;
layout(set = 0, binding = 5) uniform sampler   s_PointClamp;
layout(set = 0, binding = 6) uniform sampler   s_LinearClamp;
layout(set = 0, binding = 10) uniform texture2D t_HistoryColor;
layout(set = 0, binding = 11) uniform texture2D t_HistoryDepth;

layout(set = 0, binding = 7, std140) uniform WarpConstantsUBO {
    vec4  targetToRenderedRow[4]; // Row-major 4x4: target clip -> rendered clip
    vec4  renderedToTargetRow[4]; // Row-major 4x4: rendered clip -> target clip
    uvec2 outputSize;
    uvec2 depthSize;
    vec2  invOutputSize;
    float ditherRadiusPx;
    uint  noiseSeed;
    uint  depthInverted;
    uint  holeFillMode;  // 0 = UnwarpedFallback, 1 = EdgeDither, 2 = NeighborInpaint
    uint  compositeMode; // 0 = Plain, 1 = BackbufferDelta
    uint  flags;         // bit 0: hasUi, bit 1: premultipliedUiAlpha, bit 2: hasNoWarpMask
    float noWarpThreshold;
    uint  scatterGen;    // 1..63 generation stamp in top 6 bits of scatter keys
    float pad1;
    float pad2;
    vec4 renderedToHistoryRow[4];
} cb;

const uint FLAG_HAS_UI          = 1u;
const uint FLAG_PREMUL_UI_ALPHA = 2u;
const uint FLAG_HAS_NOWARP_MASK = 4u;
const uint FLAG_HDR_OUTPUT      = 8u;
const uint FLAG_HAS_HISTORY     = 32u;
const uint FLAG_HISTORY_CONFIDENCE = 64u;

vec4 mulRowVec(vec4 v, vec4 rows[4])
{
    return v.x * rows[0] + v.y * rows[1] + v.z * rows[2] + v.w * rows[3];
}

vec2 uvToNdc(vec2 uv)
{
    return vec2(uv.x * 2.0 - 1.0, (1.0 - uv.y) * 2.0 - 1.0);
}

vec2 ndcToUv(vec2 ndc)
{
    return vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
}

bool inBounds01(vec2 uv)
{
    return uv.x >= 0.0 && uv.x <= 1.0 && uv.y >= 0.0 && uv.y <= 1.0;
}

bool clipInViewVolume(vec4 clip)
{
    if (clip.w <= 1e-6) {
        return false;
    }
    float eps = 1e-5 * clip.w;
    return clip.z >= -eps && clip.z <= clip.w + eps;
}

vec3 clampBackbufferDelta(vec3 color)
{
    return ((cb.flags & FLAG_HDR_OUTPUT) != 0u) ? max(color, vec3(0.0)) : clamp(color, 0.0, 1.0);
}

uint packDepthKey(float rawDepth, bool noWarp)
{
    // NaN-safe clamp to [0, 1] and canonicalize -0.0 -> +0.0.
    float clamped = (rawDepth > 0.0) ? min(rawDepth, 1.0) : 0.0;
    float ordered = (cb.depthInverted != 0u) ? clamped : (1.0 - clamped);
    uint bits = (ordered == 0.0) ? 0u : floatBitsToUint(ordered);
    // bits is in [0x00000000, 0x3F800000]; >> 5 keeps 18-bit mantissa + 7-bit exponent in 25 bits.
    // Top 6 bits store scatterGen (1..63) so stale frames are skipped without clearing every frame.
    uint depth25 = bits >> 5u;
    return (cb.scatterGen << 26u) | (depth25 << 1u) | (noWarp ? 1u : 0u);
}

uint packScatterCoord(uvec2 srcPx)
{
    return (cb.scatterGen << 26u) | ((srcPx.y & 0x1FFFu) << 13u) | (srcPx.x & 0x1FFFu);
}

uvec2 unpackScatterCoord(uint packed)
{
    return uvec2(packed & 0x1FFFu, (packed >> 13u) & 0x1FFFu);
}

bool isCurrentGen(uint word)
{
    return (word >> 26u) == cb.scatterGen;
}

bool isNoWarp(ivec2 px)
{
    if ((cb.flags & FLAG_HAS_NOWARP_MASK) == 0u) {
        return false;
    }
    vec2 uv = (vec2(px) + 0.5) * cb.invOutputSize;
    return textureLod(sampler2D(t_NoWarpMask, s_PointClamp), uv, 0.0).r > cb.noWarpThreshold;
}

// Temporal disocclusion fill with layered rejection:
//   1. Built-in projection, view-volume, and bounds checks.
//   2. Built-in 4-tap depth consistency against t_HistoryDepth (tolerance 0x2000).
//   3. Optional caller-supplied per-pixel confidence (FLAG_HISTORY_CONFIDENCE):
//      t_HistoryColor.a in [0,1] (0 = dynamic/unreliable, 1 = static/reliable),
//      conservatively reduced via 4-tap min so moving-object edges never bleed.
//   4. Built-in anchor color-consistency check: projects neighboring backgroundSrc
//      into history; when all 4 anchor depth taps match, compares current vs prior
//      2x2 RGB footprint to reject color-shifted/flashed/moving surfaces over static
//      depth while preserving legitimate hidden background detail (e.g. behind poles).
bool depthKeysMatch(uint expected25, uint actual25)
{
    if (abs(int(expected25) - int(actual25)) <= 0x2000) {
        return true;
    }
    // Float32 exponent bits jump discontinuously between exact 0.0 and tiny positive
    // depths (e.g. 1e-7 maps to ~0x019EB5FC in depth25). Accept small absolute drift
    // near the far plane (ordered == 0.0) without loosening near-plane (ordered == 1.0) precision.
    float eOrd = uintBitsToFloat(expected25 << 5u);
    float aOrd = uintBitsToFloat(actual25 << 5u);
    return abs(eOrd - aOrd) <= 1e-5;
}

vec3 resolveTemporalHole(ivec2 dstPx, uvec2 backgroundSrc, uint backgroundKey, vec3 fallback)
{
    if ((cb.flags & FLAG_HAS_HISTORY) == 0u) return fallback;

    const float orderedDepth = uintBitsToFloat(backgroundKey << 5);
    const float rawDepth = cb.depthInverted != 0u ? orderedDepth : 1.0 - orderedDepth;
    const vec2 backgroundUv = (vec2(backgroundSrc) + 0.5) * cb.invOutputSize;
    const vec4 renderedBg = vec4(uvToNdc(backgroundUv), rawDepth, 1.0);
    const vec4 targetBg = mulRowVec(renderedBg, cb.renderedToTargetRow);
    if (!clipInViewVolume(targetBg)) return fallback;

    const vec2 dstUv = (vec2(dstPx) + 0.5) * cb.invOutputSize;
    const vec4 targetHole = vec4(uvToNdc(dstUv), targetBg.z / targetBg.w, 1.0);
    const vec4 rendered = mulRowVec(targetHole, cb.targetToRenderedRow);
    const vec4 history = mulRowVec(rendered, cb.renderedToHistoryRow);
    if (!clipInViewVolume(history)) return fallback;
    const vec2 uv = ndcToUv(history.xy / history.w);
    if (!inBounds01(uv)) return fallback;

    const uint expected = (packDepthKey(history.z / history.w, false) >> 1) & 0x1FFFFFFu;
    const vec4 depthSamples = textureGather(sampler2D(t_HistoryDepth, s_PointClamp), uv, 0);
    for (int i = 0; i < 4; ++i) {
        const uint actual = (packDepthKey(depthSamples[i], false) >> 1) & 0x1FFFFFFu;
        if (isnan(depthSamples[i]) || isinf(depthSamples[i]) ||
            !depthKeysMatch(expected, actual)) return fallback;
    }
    float reliability = 1.0;
    if ((cb.flags & FLAG_HISTORY_CONFIDENCE) != 0u) {
        const vec4 a = textureGather(sampler2D(t_HistoryColor, s_PointClamp), uv, 3);
        if (any(isnan(a)) || any(lessThanEqual(a, vec4(0.0))) || any(greaterThan(a, vec4(1.0)))) return fallback;
        reliability = min(min(a.x, a.y), min(a.z, a.w));
        if (reliability <= 0.0) return fallback;
    }

    // Built-in anchor color-consistency check at backgroundSrc projected into history.
    const vec4 histBg = mulRowVec(renderedBg, cb.renderedToHistoryRow);
    if (clipInViewVolume(histBg)) {
        const vec2 histBgUv = ndcToUv(histBg.xy / histBg.w);
        if (inBounds01(histBgUv)) {
            const uint expectedBg = (packDepthKey(histBg.z / histBg.w, false) >> 1) & 0x1FFFFFFu;
            const vec4 bgDepths = textureGather(sampler2D(t_HistoryDepth, s_PointClamp), histBgUv, 0);
            bool anchorDepthOk = true;
            for (int i = 0; i < 4; ++i) {
                const uint actualBg = (packDepthKey(bgDepths[i], false) >> 1) & 0x1FFFFFFu;
                if (isnan(bgDepths[i]) || isinf(bgDepths[i]) ||
                    !depthKeysMatch(expectedBg, actualBg)) {
                    anchorDepthOk = false;
                }
            }
            const vec3 curBg = texelFetch(t_Hudless, ivec2(backgroundSrc), 0).rgb;
            if (anchorDepthOk && !any(isnan(curBg)) && !any(isinf(curBg))) {
                const vec4 r4 = textureGather(sampler2D(t_HistoryColor, s_PointClamp), histBgUv, 0);
                const vec4 g4 = textureGather(sampler2D(t_HistoryColor, s_PointClamp), histBgUv, 1);
                const vec4 b4 = textureGather(sampler2D(t_HistoryColor, s_PointClamp), histBgUv, 2);
                float minErr = 1e9;
                bool anyFinite = false;
                for (int i = 0; i < 4; ++i) {
                    const vec3 tapRgb = vec3(r4[i], g4[i], b4[i]);
                    if (!any(isnan(tapRgb)) && !any(isinf(tapRgb))) {
                        anyFinite = true;
                        const vec3 diff = abs(tapRgb - curBg);
                        const float maxCur = max(curBg.r, max(curBg.g, curBg.b));
                        const float maxTap = max(tapRgb.r, max(tapRgb.g, tapRgb.b));
                        const float scale = max(1.0, max(maxCur, maxTap));
                        const float relErr = max(diff.r, max(diff.g, diff.b)) / scale;
                        minErr = min(minErr, relErr);
                    }
                }
                if (!anyFinite) return fallback;
                const float anchorReliability = 1.0 - smoothstep(0.15, 0.35, minErr);
                reliability = min(reliability, anchorReliability);
                if (reliability <= 0.0) return fallback;
            }
        }
    }

    const vec3 previous = textureLod(sampler2D(t_HistoryColor, s_LinearClamp), uv, 0.0).rgb;
    if (any(isnan(previous)) || any(isinf(previous))) return fallback;
    return reliability == 1.0 ? previous : mix(fallback, previous, reliability);
}

vec3 compositeOutput(ivec2 dstPx, vec2 srcUv, bool warped)
{
    vec3 hudlessSrc = texelFetch(t_Hudless, dstPx, 0).rgb;
    if (warped) {
        // Keep point sampling with a mask so filtering cannot pull in a protected pixel.
        hudlessSrc = (cb.flags & FLAG_HAS_NOWARP_MASK) != 0u
            ? textureLod(sampler2D(t_Hudless, s_PointClamp), srcUv, 0.0).rgb
            : textureLod(sampler2D(t_Hudless, s_LinearClamp), srcUv, 0.0).rgb;
    }

    vec4 ui = ((cb.flags & FLAG_HAS_UI) != 0u)
        ? texelFetch(t_UI, dstPx, 0)
        : vec4(0.0);

    if (cb.compositeMode == 1u) {
        vec3 bb = texelFetch(t_Backbuffer, dstPx, 0).rgb;
        if (!warped) {
            return bb;
        }
        vec3 hudlessDst = texelFetch(t_Hudless, dstPx, 0).rgb;
        return clampBackbufferDelta(bb + (hudlessSrc - hudlessDst) * (1.0 - ui.a));
    }

    vec3 uiRgb = ((cb.flags & FLAG_PREMUL_UI_ALPHA) != 0u) ? ui.rgb : (ui.rgb * ui.a);
    return hudlessSrc * (1.0 - ui.a) + uiRgb;
}

#endif // OPEN_REFLEX_LATEWARP_COMMON_GLSL
