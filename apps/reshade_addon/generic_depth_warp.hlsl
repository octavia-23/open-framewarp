// Opt-in depth-aware rotation Frame Warp shader (DX12 SM 6.0).
// Consumes the captured color frame (t0) and depth-plane SRV (t1).
// Root signature matches addon_main.cpp (96-byte b0 + 3 SRVs t0..t2 + linear clamp s0).
//
// Design invariants:
//   1. Exact NaN/Inf depth guard: falls back to unwarped destination pixel on invalid depth.
//   2. Reverse-Z and Standard-Z near-field protection: foreground/weapon pixels closer
//      than the configurable near-depth threshold stay locked to avoid parallax warping.
//   3. Disocclusion edge guard: rejects warped samples from sharp foreground depths that
//      would bleed across depth cliffs onto background pixels (falls back to destination).
//   4. Clean fallback on out-of-bounds, behind-camera rays, or FLAG_PASSTHROUGH.

Texture2D<float4> t_Frame  : register(t0);
Texture2D<float>  t_Depth  : register(t1);
SamplerState      s_Linear : register(s0);

cbuffer RotWarpCB : register(b0) {
    float4 rotRow0;
    float4 rotRow1;
    float4 rotRow2;
    uint2  size;
    float2 invSize;
    float2 tanHalfFov;
    float  overscan;
    float  crosshairRadius;
    uint   flags;
    uint   hudBottomPx;
    float2 depthParams; // x: nearProtectDepth (default 0.85 RevZ / 0.15 StdZ), y: edgeDelta (default 0.10)
};

static const uint FLAG_PASSTHROUGH  = 1u;
static const uint FLAG_CLAMP_BORDER = 2u;
static const uint FLAG_DEPTH_REVZ   = 8u;
static const uint FLAG_DEPTH_STDZ   = 16u;

struct VsOut {
    float4 pos : SV_Position;
};

VsOut vsMain(uint vid : SV_VertexID)
{
    VsOut o;
    float2 p = float2((vid == 2u) ? 3.0 : -1.0, (vid == 1u) ? 3.0 : -1.0);
    o.pos = float4(p, 0.0, 1.0);
    return o;
}

float loadDepthClamped(int2 px, int2 depthMax)
{
    return t_Depth.Load(int3(clamp(px, int2(0, 0), depthMax), 0));
}

bool isValidDepth(float d)
{
    return isfinite(d) && d >= 0.0 && d <= 1.0;
}

// Positive value means `a` is strictly closer to the camera than `b`.
float closerDelta(float a, float b, bool revZ)
{
    return revZ ? (a - b) : (b - a);
}

bool isNearForeground(float d, float threshold, bool revZ)
{
    return revZ ? (d >= threshold) : (d <= threshold);
}

float4 psMain(VsOut inp) : SV_Target0
{
    const int2 maxPx = max(int2(size) - 1, int2(0, 0));
    const int2 px = clamp(int2(inp.pos.xy), int2(0, 0), maxPx);
    const float4 dstColor = t_Frame.Load(int3(px, 0));

    if ((flags & FLAG_PASSTHROUGH) != 0u) {
        return dstColor;
    }
    if (hudBottomPx > 0u && uint(px.y) >= size.y - hudBottomPx) {
        return dstColor;
    }
    if (crosshairRadius > 0.0) {
        const float2 center = float2(size) * 0.5;
        const float2 d = (float2(px) + 0.5) - center;
        if (dot(d, d) <= crosshairRadius * crosshairRadius) {
            return dstColor;
        }
    }

    const float2 dstUv = (float2(px) + 0.5) * invSize;
    const float2 ndc = float2(dstUv.x * 2.0 - 1.0, (1.0 - dstUv.y) * 2.0 - 1.0);
    const float3 rTarget = float3((ndc.x / overscan) * tanHalfFov.x,
                                  (ndc.y / overscan) * tanHalfFov.y,
                                  1.0);

    const float3 rSrc = rTarget.x * rotRow0.xyz + rTarget.y * rotRow1.xyz + rTarget.z * rotRow2.xyz;
    if (rSrc.z <= 1e-5) {
        return dstColor;
    }

    const float2 srcNdc = float2(rSrc.x / (rSrc.z * tanHalfFov.x),
                                 rSrc.y / (rSrc.z * tanHalfFov.y));
    const float2 srcUv = float2(srcNdc.x * 0.5 + 0.5, 0.5 - srcNdc.y * 0.5);

    const bool inside = all(srcUv >= 0.0) && all(srcUv <= 1.0);
    if (!inside && (flags & FLAG_CLAMP_BORDER) == 0u) {
        return dstColor;
    }

    const bool revZ = (flags & FLAG_DEPTH_REVZ) != 0u;
    const bool stdZ = (flags & FLAG_DEPTH_STDZ) != 0u;
    const float2 clampedUv = saturate(srcUv);

    if (revZ == stdZ) {
        // Unknown or conflicting polarity flags: fall back cleanly to pure rotation.
        return t_Frame.SampleLevel(s_Linear, clampedUv, 0.0);
    }

    uint depthW = 0, depthH = 0;
    t_Depth.GetDimensions(depthW, depthH);
    if (depthW == 0u || depthH == 0u) {
        return t_Frame.SampleLevel(s_Linear, clampedUv, 0.0);
    }
    const int2 depthMax = int2(depthW - 1u, depthH - 1u);
    const float2 depthScale = float2(depthW, depthH) * invSize;
    const int2 dstDepthPx = int2((float2(px) + 0.5) * depthScale);
    const int2 srcDepthPx = int2(clampedUv * float2(depthW, depthH));

    const float dstDepth = loadDepthClamped(dstDepthPx, depthMax);
    const float srcDepth = loadDepthClamped(srcDepthPx, depthMax);
    if (!isValidDepth(dstDepth) || !isValidDepth(srcDepth)) {
        return dstColor;
    }

    const float nearThresh = (depthParams.x > 0.0) ? depthParams.x : (revZ ? 0.85 : 0.15);
    const float edgeDelta  = (depthParams.y > 0.0) ? depthParams.y : 0.10;

    // 1. Protect near-field weapon/HUD geometry from rotation warp parallax.
    if (isNearForeground(dstDepth, nearThresh, revZ)) {
        return dstColor;
    }

    // 2. Disocclusion / foreground-bleed guard:
    //    If the warped source sample lies on a much closer foreground object than the
    //    destination pixel (or hits the near-field weapon zone), keep the unwarped pixel.
    if (isNearForeground(srcDepth, nearThresh, revZ) ||
        closerDelta(srcDepth, dstDepth, revZ) > edgeDelta) {
        return dstColor;
    }

    // 3. Also inspect the 2x2 bilinear neighborhood around srcDepthPx so linear color
    //    filtering cannot pull bright foreground texels across a sharp depth cliff.
    const int2 srcMinPx = int2(floor(clampedUv * float2(depthW, depthH) - 0.5));
    const float d00 = loadDepthClamped(srcMinPx + int2(0, 0), depthMax);
    const float d10 = loadDepthClamped(srcMinPx + int2(1, 0), depthMax);
    const float d01 = loadDepthClamped(srcMinPx + int2(0, 1), depthMax);
    const float d11 = loadDepthClamped(srcMinPx + int2(1, 1), depthMax);
    if (!isValidDepth(d00) || !isValidDepth(d10) || !isValidDepth(d01) || !isValidDepth(d11)) {
        return t_Frame.Load(int3(clamp(int2(clampedUv * float2(size)), int2(0, 0), maxPx), 0));
    }
    const bool neighBleed =
        closerDelta(d00, dstDepth, revZ) > edgeDelta ||
        closerDelta(d10, dstDepth, revZ) > edgeDelta ||
        closerDelta(d01, dstDepth, revZ) > edgeDelta ||
        closerDelta(d11, dstDepth, revZ) > edgeDelta;
    if (neighBleed) {
        return dstColor;
    }

    return t_Frame.SampleLevel(s_Linear, clampedUv, 0.0);
}
