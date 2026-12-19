// Open Reflex - Shared HLSL SM 6.6 definitions for cross-GPU Frame Warp (DX12 / ReShade).
// Matches open_reflex::WarpConstants (192 bytes) and row-vector convention:
//   clip = worldPos * worldToView * viewToClip

#ifndef OPEN_REFLEX_LATEWARP_COMMON_HLSLI
#define OPEN_REFLEX_LATEWARP_COMMON_HLSLI

Texture2D<float4> t_Hudless    : register(t0);
Texture2D<float>  t_Depth      : register(t1);
Texture2D<float4> t_Backbuffer : register(t2);
Texture2D<float4> t_UI         : register(t3);
Texture2D<float>  t_NoWarpMask : register(t4);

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
};

static const uint FLAG_HAS_UI          = 1u;
static const uint FLAG_PREMUL_UI_ALPHA = 2u;
static const uint FLAG_HAS_NOWARP_MASK = 4u;
static const uint FLAG_HDR_OUTPUT      = 8u;

float4 mulRowVec(float4 v, float4 rows[4])
{
    return v.x * rows[0] + v.y * rows[1] + v.z * rows[2] + v.w * rows[3];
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

float hash12(uint2 p, uint seed)
{
    uint h = p.x * 374761393u + p.y * 668265263u + seed * 2246822519u;
    h = (h ^ (h >> 13u)) * 1274126177u;
    return float(h ^ (h >> 16u)) * (1.0 / 4294967296.0);
}

bool isNoWarp(int2 px)
{
    if ((flags & FLAG_HAS_NOWARP_MASK) == 0u) {
        return false;
    }
    float2 uv = (float2(px) + 0.5) * invOutputSize;
    return t_NoWarpMask.SampleLevel(s_PointClamp, uv, 0.0) > noWarpThreshold;
}

float3 compositeOutput(int2 dstPx, float2 srcUv, bool warped)
{
    float3 hudlessSrc = warped
        ? t_Hudless.SampleLevel(s_PointClamp, srcUv, 0.0).rgb
        : t_Hudless.Load(int3(dstPx, 0)).rgb;

    float4 ui = ((flags & FLAG_HAS_UI) != 0u)
        ? t_UI.Load(int3(dstPx, 0))
        : float4(0.0, 0.0, 0.0, 0.0);

    if (compositeMode == 1u) {
        float3 bb = t_Backbuffer.Load(int3(dstPx, 0)).rgb;
        if (!warped) {
            return bb;
        }
        float3 hudlessDst = t_Hudless.Load(int3(dstPx, 0)).rgb;
        return clampBackbufferDelta(bb + (hudlessSrc - hudlessDst) * (1.0 - ui.a));
    }

    float3 uiRgb = ((flags & FLAG_PREMUL_UI_ALPHA) != 0u) ? ui.rgb : (ui.rgb * ui.a);
    return hudlessSrc * (1.0 - ui.a) + uiRgb;
}

#endif // OPEN_REFLEX_LATEWARP_COMMON_HLSLI
