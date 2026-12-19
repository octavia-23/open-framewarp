// Open Reflex - Shared GLSL 450 definitions for cross-GPU Frame Warp (Vulkan PC & Android).
// Matches open_reflex::WarpConstants (192 bytes) and row-vector convention:
//   clip = worldPos * worldToView * viewToClip

#ifndef OPEN_REFLEX_LATEWARP_COMMON_GLSL
#define OPEN_REFLEX_LATEWARP_COMMON_GLSL

layout(set = 0, binding = 0) uniform texture2D t_Hudless;
layout(set = 0, binding = 1) uniform texture2D t_Depth;
layout(set = 0, binding = 2) uniform texture2D t_Backbuffer;
layout(set = 0, binding = 3) uniform texture2D t_UI;
layout(set = 0, binding = 4) uniform texture2D t_NoWarpMask;
layout(set = 0, binding = 5) uniform sampler   s_PointClamp;
layout(set = 0, binding = 6) uniform sampler   s_LinearClamp;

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
} cb;

const uint FLAG_HAS_UI          = 1u;
const uint FLAG_PREMUL_UI_ALPHA = 2u;
const uint FLAG_HAS_NOWARP_MASK = 4u;
const uint FLAG_HDR_OUTPUT      = 8u;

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

float hash12(uvec2 p, uint seed)
{
    uint h = p.x * 374761393u + p.y * 668265263u + seed * 2246822519u;
    h = (h ^ (h >> 13u)) * 1274126177u;
    return float(h ^ (h >> 16u)) * (1.0 / 4294967296.0);
}

bool isNoWarp(ivec2 px)
{
    if ((cb.flags & FLAG_HAS_NOWARP_MASK) == 0u) {
        return false;
    }
    vec2 uv = (vec2(px) + 0.5) * cb.invOutputSize;
    return textureLod(sampler2D(t_NoWarpMask, s_PointClamp), uv, 0.0).r > cb.noWarpThreshold;
}

vec3 compositeOutput(ivec2 dstPx, vec2 srcUv, bool warped)
{
    vec2 dstUv = (vec2(dstPx) + 0.5) * cb.invOutputSize;
    vec3 hudlessSrc = warped
        ? textureLod(sampler2D(t_Hudless, s_PointClamp), srcUv, 0.0).rgb
        : texelFetch(t_Hudless, dstPx, 0).rgb;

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
