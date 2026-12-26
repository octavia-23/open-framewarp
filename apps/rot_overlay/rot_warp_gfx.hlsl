// Pure-rotation Frame Warp fullscreen-triangle graphics shader (DX12 SM 6.0).
// Writes directly to the swapchain backbuffer RTV — zero intermediate texture, zero CopyResource.
// Uses the exact same RotWarpCB layout and math as rot_warp.hlsl.

Texture2D<float4> t_Frame  : register(t0);
SamplerState      s_Linear : register(s0);

#ifdef CONTROL_LOCK_HUD
Texture2D<float4> t_Scene : register(t1);
Texture2D<float4> t_WithHud : register(t2);
#endif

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
    float2 pad;
};

static const uint FLAG_PASSTHROUGH  = 1u;
static const uint FLAG_CLAMP_BORDER = 2u;
#ifndef CONTROL_LOCK_HUD
#include "static_hud.hlsli"
#endif

struct VsOut {
    float4 pos : SV_Position;
};

VsOut vsMain(uint vid : SV_VertexID)
{
    VsOut o;
    // Standard single fullscreen triangle covering NDC [-1, 1]^2 with zero vertex buffer.
    float2 p = float2((vid == 2u) ? 3.0 : -1.0, (vid == 1u) ? 3.0 : -1.0);
    o.pos = float4(p, 0.0, 1.0);
    return o;
}

float4 psMain(VsOut inp) : SV_Target0
{
    uint2 tid = uint2(inp.pos.xy);
    int2 px = int2(tid);

    if ((flags & FLAG_PASSTHROUGH) != 0u) {
        return t_Frame.Load(int3(px, 0));
    }

    if (hudBottomPx > 0u && tid.y >= size.y - hudBottomPx) {
        return t_Frame.Load(int3(px, 0));
    }

    if (crosshairRadius > 0.0) {
        float2 center = float2(size) * 0.5;
        float2 d = (float2(px) + 0.5) - center;
        if (dot(d, d) <= crosshairRadius * crosshairRadius) {
            return t_Frame.Load(int3(px, 0));
        }
    }

    float2 dstUv = (float2(px) + 0.5) * invSize;
    float2 ndc = float2(dstUv.x * 2.0 - 1.0, (1.0 - dstUv.y) * 2.0 - 1.0);
    float3 rTarget = float3((ndc.x / overscan) * tanHalfFov.x,
                            (ndc.y / overscan) * tanHalfFov.y,
                            1.0);

    float3 rSrc = rTarget.x * rotRow0.xyz + rTarget.y * rotRow1.xyz + rTarget.z * rotRow2.xyz;
    if (rSrc.z <= 1e-5) {
#ifdef CONTROL_LOCK_HUD
        return t_Frame.Load(int3(px, 0));
#else
        return float4(0.0, 0.0, 0.0, 1.0);
#endif
    }

    float2 srcNdc = float2(rSrc.x / (rSrc.z * tanHalfFov.x),
                           rSrc.y / (rSrc.z * tanHalfFov.y));
    float2 srcUv = float2(srcNdc.x * 0.5 + 0.5, 0.5 - srcNdc.y * 0.5);

#ifdef CONTROL_LOCK_HUD
    // Keep the native field of view. Pull the displacement back smoothly at the
    // edges so the shader can fill the screen with one in-bounds scene sample.
    const float2 displacement = srcUv - dstUv;
    const float2 halfTexel = 0.5 * invSize;
    const float2 edge = min(dstUv, 1.0 - dstUv) - halfTexel;
    const float2 fade = smoothstep(0.0, max(0.06, 4.0 * abs(displacement)), edge);
    srcUv = clamp(dstUv + displacement * (fade.x * fade.y), halfTexel, 1.0 - halfTexel);

    const float4 frame = t_Frame.Load(int3(px, 0));
    const float3 scene = t_Scene.Load(int3(px, 0)).rgb;
    const float3 withHud = t_WithHud.Load(int3(px, 0)).rgb;

    // Estimate opacity from the same-frame HUD difference. Keep the HUD at
    // its original position while allowing the new scene through partial
    // coverage instead of pinning the pixels behind translucent glyphs.
    const float3 brighter = max(withHud - scene, 0.0) / max(1.0 - scene, 1.0 / 1023.0);
    const float3 darker = max(scene - withHud, 0.0) / max(scene, 1.0 / 1023.0);
    const float3 channelOpacity = max(brighter, darker);
    const float opacity = saturate(max(channelOpacity.r, max(channelOpacity.g, channelOpacity.b)));
    const float3 warped = t_Scene.SampleLevel(s_Linear, srcUv, 0.0).rgb;
    return float4(frame.rgb + (warped - scene) * (1.0 - opacity), frame.a);
#else
    const bool inside = all(srcUv >= 0.0) && all(srcUv <= 1.0);
    if (!inside && (flags & FLAG_CLAMP_BORDER) == 0u) {
        return float4(0.0, 0.0, 0.0, 1.0);
    }
    return sampleWarped(saturate(srcUv), px);
#endif
}
