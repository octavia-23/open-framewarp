// Pure-rotation Frame Warp homography shader (DX12 SM 6.0).
// Mathematically depth-independent: zero depth buffer, zero scatter atomics.
// Works on NVIDIA, AMD, and Intel GPUs across any captured window.

Texture2D<float4>   t_Frame  : register(t0);
RWTexture2D<float4> rw_Out   : register(u0);
SamplerState        s_Linear : register(s0);

cbuffer RotWarpCB : register(b0) {
    float4 rotRow0;          // 3x3 target->rendered rotation (row-major, stored in .xyz)
    float4 rotRow1;
    float4 rotRow2;
    uint2  size;
    float2 invSize;
    float2 tanHalfFov;       // (tan(hfov/2), tan(vfov/2))
    float  overscan;         // >= 1.0 (e.g. 1.02 hides ~2% border strips)
    float  crosshairRadius;  // 0 = disabled; pixels around center stay unwarped
    uint   flags;            // bit 0: passthrough, bit 1: clampBorder (else black out-of-bounds)
    uint   hudBottomPx;      // optional bottom HUD lock strip in pixels (0 = disabled)
    float2 pad;
};

static const uint FLAG_PASSTHROUGH  = 1u;
static const uint FLAG_CLAMP_BORDER = 2u;
#include "static_hud.hlsli"

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= size.x || tid.y >= size.y) {
        return;
    }

    int2 px = int2(tid.xy);
    if ((flags & FLAG_PASSTHROUGH) != 0u) {
        rw_Out[px] = t_Frame.Load(int3(px, 0));
        return;
    }

    // Optional bottom HUD lock strip.
    if (hudBottomPx > 0u && tid.y >= size.y - hudBottomPx) {
        rw_Out[px] = t_Frame.Load(int3(px, 0));
        return;
    }

    // Optional center crosshair static lock.
    if (crosshairRadius > 0.0) {
        float2 center = float2(size) * 0.5;
        float2 d = (float2(px) + 0.5) - center;
        if (dot(d, d) <= crosshairRadius * crosshairRadius) {
            rw_Out[px] = t_Frame.Load(int3(px, 0));
            return;
        }
    }

    float2 dstUv = (float2(px) + 0.5) * invSize;
    float2 ndc = float2(dstUv.x * 2.0 - 1.0, (1.0 - dstUv.y) * 2.0 - 1.0);
    float3 rTarget = float3((ndc.x / overscan) * tanHalfFov.x,
                            (ndc.y / overscan) * tanHalfFov.y,
                            1.0);

    // Row-vector multiply by 3x3 target->rendered rotation matrix.
    float3 rSrc = rTarget.x * rotRow0.xyz + rTarget.y * rotRow1.xyz + rTarget.z * rotRow2.xyz;
    if (rSrc.z <= 1e-5) {
        rw_Out[px] = float4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    float2 srcNdc = float2(rSrc.x / (rSrc.z * tanHalfFov.x),
                           rSrc.y / (rSrc.z * tanHalfFov.y));
    float2 srcUv = float2(srcNdc.x * 0.5 + 0.5, 0.5 - srcNdc.y * 0.5);

    const bool inside = (srcUv.x >= 0.0 && srcUv.x <= 1.0 && srcUv.y >= 0.0 && srcUv.y <= 1.0);
    if (!inside && (flags & FLAG_CLAMP_BORDER) == 0u) {
        rw_Out[px] = float4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    rw_Out[px] = sampleWarped(saturate(srcUv), px);
}
