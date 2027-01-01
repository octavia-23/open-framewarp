// Open Reflex - Shared HLSL SM 6.6 definitions for cross-GPU Frame Warp (DX12 / ReShade).
// Matches open_reflex::WarpConstants (256 bytes) and row-vector convention:
//   clip = worldPos * worldToView * viewToClip

#ifndef OPEN_REFLEX_LATEWARP_COMMON_HLSLI
#define OPEN_REFLEX_LATEWARP_COMMON_HLSLI

Texture2D<float4> t_Hudless    : register(t0);
Texture2D<float>  t_Depth      : register(t1);
Texture2D<float4> t_Backbuffer : register(t2);
Texture2D<float4> t_UI         : register(t3);
Texture2D<float>  t_NoWarpMask : register(t4);
Texture2D<float4> t_HistoryColor : register(t6);
Texture2D<float>  t_HistoryDepth : register(t7);

SamplerState s_PointClamp  : register(s0);
SamplerState s_LinearClamp : register(s1);

cbuffer WarpConstantsCB : register(b0) {
    float4 targetToRenderedRow[4]; // Row-major 4x4: target clip -> rendered clip
    float4 renderedToTargetRow[4]; // Row-major 4x4: rendered clip -> target clip
    uint2  outputSize;
    uint2  depthSize;
    float2 invOutputSize;
    float  ditherRadiusPx;
    uint   noiseSeed;
    uint   depthInverted;
    uint   holeFillMode;  // 0 = UnwarpedFallback, 1 = EdgeDither, 2 = NeighborInpaint
    uint   compositeMode; // 0 = Plain, 1 = BackbufferDelta
    uint   flags;         // bit 0: hasUi, bit 1: premultipliedUiAlpha, bit 2: hasNoWarpMask
    float  noWarpThreshold;
    uint   scatterGen;    // 1..63 generation stamp in top 6 bits of scatter keys
    float2 pad;
    float4 renderedToHistoryRow[4];
    float4 matrixJitter; // rendered.xy, target.xy, in NDC
    uint4 hudlessRect, depthRect, outputRect, backbufferRect, uiRect, maskRect;
};

static const uint FLAG_HAS_UI          = 1u;
static const uint FLAG_PREMUL_UI_ALPHA = 2u;
static const uint FLAG_HAS_NOWARP_MASK = 4u;
static const uint FLAG_HDR_OUTPUT      = 8u;
static const uint FLAG_SRGB_OUTPUT     = 16u;
static const uint FLAG_HAS_HISTORY     = 32u;
static const uint FLAG_HISTORY_CONFIDENCE = 64u;
static const uint FLAG_MATRIX_JITTER = 128u;
static const uint FLAG_ATLAS = 256u;

uint2 atlasPixel(uint2 px, uint4 rect)
{
    if ((flags & FLAG_ATLAS) == 0u) return px;
    return rect.xy + ((2u * px + 1u) * rect.zw) / (2u * outputSize);
}

uint2 pointPixel(float2 uv, uint4 rect)
{
    return rect.xy + min(uint2(saturate(uv) * rect.zw), rect.zw - 1u);
}

float readDepth(float2 uv)
{
    if ((flags & FLAG_ATLAS) == 0u) return t_Depth.SampleLevel(s_PointClamp, uv, 0.0);
    return t_Depth.Load(int3(pointPixel(uv, depthRect), 0));
}

float readMask(float2 uv)
{
    if ((flags & FLAG_ATLAS) == 0u) return t_NoWarpMask.SampleLevel(s_PointClamp, uv, 0.0);
    return t_NoWarpMask.Load(int3(pointPixel(uv, maskRect), 0));
}

float4 sampleHudless(float2 uv, bool filtered)
{
    if ((flags & FLAG_ATLAS) != 0u) {
        if (!filtered) return t_Hudless.Load(int3(pointPixel(uv, hudlessRect), 0));
        uint w, h;
        t_Hudless.GetDimensions(w, h);
        // Clamp to texel centers so the bilinear footprint cannot cross an atlas seam.
        float2 p = clamp(uv * hudlessRect.zw, 0.5, float2(hudlessRect.zw) - 0.5);
        uv = (hudlessRect.xy + p) / float2(w, h);
    }
    return filtered ? t_Hudless.SampleLevel(s_LinearClamp, uv, 0.0)
                    : t_Hudless.SampleLevel(s_PointClamp, uv, 0.0);
}

float4 storeColor(float3 rgb)
{
    if ((flags & FLAG_SRGB_OUTPUT) != 0u) {
        rgb = saturate(rgb);
        const float3 low = 12.92 * rgb;
        const float3 high = 1.055 * pow(rgb, 1.0 / 2.4) - 0.055;
        rgb = lerp(low, high, step(0.0031308, rgb));
    }
    return float4(rgb, 1.0);
}

float4 mulRowVec(float4 v, float4 rows[4])
{
    return v.x * rows[0] + v.y * rows[1] + v.z * rows[2] + v.w * rows[3];
}

// Move stable clip coordinates into the source projection's jittered space,
// then remove the destination projection's jitter using the resulting W.
float4 projectRendered(float4 v)
{
    if ((flags & FLAG_MATRIX_JITTER) != 0u) v.xy += matrixJitter.xy * v.w;
    float4 p = mulRowVec(v, renderedToTargetRow);
    if ((flags & FLAG_MATRIX_JITTER) != 0u) p.xy -= matrixJitter.zw * p.w;
    return p;
}

float4 projectTarget(float4 v)
{
    if ((flags & FLAG_MATRIX_JITTER) != 0u) v.xy += matrixJitter.zw * v.w;
    float4 p = mulRowVec(v, targetToRenderedRow);
    if ((flags & FLAG_MATRIX_JITTER) != 0u) p.xy -= matrixJitter.xy * p.w;
    return p;
}

float2 uvToNdc(float2 uv)
{
    return float2(uv.x * 2.0 - 1.0, (1.0 - uv.y) * 2.0 - 1.0);
}

float2 ndcToUv(float2 ndc)
{
    return float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
}

bool inBounds01(float2 uv)
{
    return uv.x >= 0.0 && uv.x <= 1.0 && uv.y >= 0.0 && uv.y <= 1.0;
}

bool clipInViewVolume(float4 clip)
{
    if (clip.w <= 1e-6) {
        return false;
    }
    float eps = 1e-5 * clip.w;
    return clip.z >= -eps && clip.z <= clip.w + eps;
}

float3 clampBackbufferDelta(float3 color)
{
    return ((flags & FLAG_HDR_OUTPUT) != 0u) ? max(color, 0.0) : saturate(color);
}

uint packDepthKey(float rawDepth, bool noWarp)
{
    // NaN-safe clamp to [0, 1] and canonicalize -0.0 -> +0.0.
    float clamped = (rawDepth > 0.0) ? min(rawDepth, 1.0) : 0.0;
    float ordered = (depthInverted != 0u) ? clamped : (1.0 - clamped);
    uint bits = (ordered == 0.0) ? 0u : asuint(ordered);
    // bits is in [0x00000000, 0x3F800000]; >> 5 keeps 18-bit mantissa + 7-bit exponent in 25 bits.
    // Top 6 bits store scatterGen (1..63) so stale frames are skipped without clearing every frame.
    uint depth25 = bits >> 5u;
    return (scatterGen << 26u) | (depth25 << 1u) | (noWarp ? 1u : 0u);
}

uint packScatterCoord(uint2 srcPx)
{
    return (scatterGen << 26u) | ((srcPx.y & 0x1FFFu) << 13u) | (srcPx.x & 0x1FFFu);
}

uint2 unpackScatterCoord(uint packed)
{
    return uint2(packed & 0x1FFFu, (packed >> 13u) & 0x1FFFu);
}

bool isCurrentGen(uint word)
{
    return (word >> 26u) == scatterGen;
}

bool isNoWarp(int2 px)
{
    if ((flags & FLAG_HAS_NOWARP_MASK) == 0u) {
        return false;
    }
    float2 uv = (float2(px) + 0.5) * invOutputSize;
    return readMask(uv) > noWarpThreshold;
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
    float eOrd = asfloat(expected25 << 5u);
    float aOrd = asfloat(actual25 << 5u);
    return abs(eOrd - aOrd) <= 1e-5;
}

float3 resolveTemporalHole(int2 dstPx, uint2 backgroundSrc, uint backgroundKey, float3 fallback)
{
    if ((flags & FLAG_HAS_HISTORY) == 0u) return fallback;

    const float orderedDepth = asfloat(backgroundKey << 5);
    const float rawDepth = depthInverted != 0u ? orderedDepth : 1.0 - orderedDepth;
    const float2 backgroundUv = (float2(backgroundSrc) + 0.5) * invOutputSize;
    const float4 renderedBg = float4(uvToNdc(backgroundUv), rawDepth, 1.0);
    const float4 targetBg = projectRendered(renderedBg);
    if (!clipInViewVolume(targetBg)) return fallback;

    const float2 dstUv = (float2(dstPx) + 0.5) * invOutputSize;
    const float4 targetHole = float4(uvToNdc(dstUv), targetBg.z / targetBg.w, 1.0);
    const float4 rendered = projectTarget(targetHole);
    const float4 history = mulRowVec(rendered, renderedToHistoryRow);
    if (!clipInViewVolume(history)) return fallback;
    const float2 uv = ndcToUv(history.xy / history.w);
    if (!inBounds01(uv)) return fallback;

    const uint expected = (packDepthKey(history.z / history.w, false) >> 1) & 0x1FFFFFFu;
    const float4 depthSamples = t_HistoryDepth.GatherRed(s_PointClamp, uv);
    [unroll] for (int i = 0; i < 4; ++i) {
        const uint actual = (packDepthKey(depthSamples[i], false) >> 1) & 0x1FFFFFFu;
        if (!isfinite(depthSamples[i]) || !depthKeysMatch(expected, actual)) return fallback;
    }
    float reliability = 1.0;
    if ((flags & FLAG_HISTORY_CONFIDENCE) != 0u) {
        const float4 a = t_HistoryColor.GatherAlpha(s_PointClamp, uv);
        if (!all(isfinite(a)) || any(a <= 0.0) || any(a > 1.0)) return fallback;
        reliability = min(min(a.x, a.y), min(a.z, a.w));
        if (reliability <= 0.0) return fallback;
    }

    // Built-in anchor color-consistency check at backgroundSrc projected into history.
    const float4 histBg = mulRowVec(renderedBg, renderedToHistoryRow);
    if (clipInViewVolume(histBg)) {
        const float2 histBgUv = ndcToUv(histBg.xy / histBg.w);
        if (inBounds01(histBgUv)) {
            const uint expectedBg = (packDepthKey(histBg.z / histBg.w, false) >> 1) & 0x1FFFFFFu;
            const float4 bgDepths = t_HistoryDepth.GatherRed(s_PointClamp, histBgUv);
            bool anchorDepthOk = true;
            [unroll] for (int i = 0; i < 4; ++i) {
                const uint actualBg = (packDepthKey(bgDepths[i], false) >> 1) & 0x1FFFFFFu;
                if (!isfinite(bgDepths[i]) || !depthKeysMatch(expectedBg, actualBg)) {
                    anchorDepthOk = false;
                }
            }
            const float3 curBg = t_Hudless.Load(int3(atlasPixel(backgroundSrc, hudlessRect), 0)).rgb;
            if (anchorDepthOk && all(isfinite(curBg))) {
                const float4 r4 = t_HistoryColor.GatherRed(s_PointClamp, histBgUv);
                const float4 g4 = t_HistoryColor.GatherGreen(s_PointClamp, histBgUv);
                const float4 b4 = t_HistoryColor.GatherBlue(s_PointClamp, histBgUv);
                float minErr = 1e9;
                bool anyFinite = false;
                [unroll] for (int i = 0; i < 4; ++i) {
                    const float3 tapRgb = float3(r4[i], g4[i], b4[i]);
                    if (all(isfinite(tapRgb))) {
                        anyFinite = true;
                        const float3 diff = abs(tapRgb - curBg);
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

    const float3 previous = t_HistoryColor.SampleLevel(s_LinearClamp, uv, 0.0).rgb;
    if (!all(isfinite(previous))) return fallback;
    return reliability == 1.0 ? previous : lerp(fallback, previous, reliability);
}

float3 compositeOutput(int2 dstPx, float2 srcUv, bool warped)
{
    float3 hudlessSrc = t_Hudless.Load(int3(atlasPixel(dstPx, hudlessRect), 0)).rgb;
    if (warped) {
        // Keep point sampling with a mask so filtering cannot pull in a protected pixel.
        hudlessSrc = (flags & FLAG_HAS_NOWARP_MASK) != 0u
            ? sampleHudless(srcUv, false).rgb
            : sampleHudless(srcUv, true).rgb;
    }

    float4 ui = ((flags & FLAG_HAS_UI) != 0u)
        ? t_UI.Load(int3(atlasPixel(dstPx, uiRect), 0))
        : float4(0.0, 0.0, 0.0, 0.0);

    if (compositeMode == 1u) {
        float3 bb = t_Backbuffer.Load(int3(atlasPixel(dstPx, backbufferRect), 0)).rgb;
        if (!warped) {
            return bb;
        }
        float3 hudlessDst = t_Hudless.Load(int3(atlasPixel(dstPx, hudlessRect), 0)).rgb;
        return clampBackbufferDelta(bb + (hudlessSrc - hudlessDst) * (1.0 - ui.a));
    }

    float3 uiRgb = ((flags & FLAG_PREMUL_UI_ALPHA) != 0u) ? ui.rgb : (ui.rgb * ui.a);
    return hudlessSrc * (1.0 - ui.a) + uiRgb;
}

#endif // OPEN_REFLEX_LATEWARP_COMMON_HLSLI
