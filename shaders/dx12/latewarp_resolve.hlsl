// Resolve pass (DX12 SM 6.6): generation-stamped 64-bit scatter read,
// geometric-step radial inpainting, LUT edge dither, and direct integer texel loads.

#include "latewarp_common.hlsli"

RWTexture2D<float4> rw_Output : register(u0);
StructuredBuffer<uint64_t> b_Scatter : register(t5);

static const float2 kDir16[16] = {
    float2( 1.0000,  0.0000), float2( 0.9239,  0.3827), float2( 0.7071,  0.7071), float2( 0.3827,  0.9239),
    float2( 0.0000,  1.0000), float2(-0.3827,  0.9239), float2(-0.7071,  0.7071), float2(-0.9239,  0.3827),
    float2(-1.0000,  0.0000), float2(-0.9239, -0.3827), float2(-0.7071, -0.7071), float2(-0.3827, -0.9239),
    float2( 0.0000, -1.0000), float2( 0.3827, -0.9239), float2( 0.7071, -0.7071), float2( 0.9239, -0.3827)
};

uint hashU32(uint2 p, uint seed)
{
    uint h = p.x * 374761393u + p.y * 668265263u + seed * 2246822519u;
    h = (h ^ (h >> 13u)) * 1274126177u;
    return h ^ (h >> 16u);
}

uint64_t loadScatter(int2 px)
{
    if (px.x < 0 || px.y < 0 || px.x >= int(outputSize.x) || px.y >= int(outputSize.y)) {
        return 0;
    }
    uint64_t val = b_Scatter[uint(px.y) * outputSize.x + uint(px.x)];
    return isCurrentGen(uint(val >> 32u)) ? val : 0;
}

uint2 unpackSrcPx(uint64_t payload, out bool noWarp)
{
    uint high = uint(payload >> 32u);
    uint low = uint(payload & 0xFFFFFFFFull);
    noWarp = (high & 1u) != 0u;
    return unpackScatterCoord(low);
}

float3 compositePx(int2 dstPx, uint2 srcPx, bool warped)
{
    float3 hudlessSrc = warped
        ? t_Hudless.Load(int3(srcPx, 0)).rgb
        : t_Hudless.Load(int3(dstPx, 0)).rgb;
    float4 ui = ((flags & FLAG_HAS_UI) != 0u) ? t_UI.Load(int3(dstPx, 0)) : float4(0.0, 0.0, 0.0, 0.0);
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

float3 inpaintHole(int2 dstPx)
{
    const int outW = int(outputSize.x);
    const int outH = int(outputSize.y);
    const int maxL = dstPx.x;
    const int maxR = (outW - 1) - dstPx.x;
    const int maxU = dstPx.y;
    const int maxD = (outH - 1) - dstPx.y;
    const int baseIdx = dstPx.y * outW + dstPx.x;

    float3 sumColor = float3(0.0, 0.0, 0.0);
    float sumWeight = 0.0;
    static const int cardSteps[3] = { 1, 5, 15 };

    // 4 cardinal bounds-free unrolled rays (L, R contiguous same-row cache lines first; max 12 reads vs 36).
    [unroll] for (int s = 0; s < 3; ++s) {
        int step = cardSteps[s];
        if (step > maxL) break;
        uint64_t p = b_Scatter[uint(baseIdx - step)];
        if (isCurrentGen(uint(p >> 32u))) {
            bool nw = false;
            uint2 srcPx = unpackSrcPx(p, nw);
            if (!nw) {
                float w = 1.0 / float(step);
                sumColor += t_Hudless.Load(int3(srcPx, 0)).rgb * w;
                sumWeight += w;
            }
            break;
        }
    }
    [unroll] for (int s = 0; s < 3; ++s) {
        int step = cardSteps[s];
        if (step > maxR) break;
        uint64_t p = b_Scatter[uint(baseIdx + step)];
        if (isCurrentGen(uint(p >> 32u))) {
            bool nw = false;
            uint2 srcPx = unpackSrcPx(p, nw);
            if (!nw) {
                float w = 1.0 / float(step);
                sumColor += t_Hudless.Load(int3(srcPx, 0)).rgb * w;
                sumWeight += w;
            }
            break;
        }
    }
    [unroll] for (int s = 0; s < 3; ++s) {
        int step = cardSteps[s];
        if (step > maxU) break;
        uint64_t p = b_Scatter[uint(baseIdx - step * outW)];
        if (isCurrentGen(uint(p >> 32u))) {
            bool nw = false;
            uint2 srcPx = unpackSrcPx(p, nw);
            if (!nw) {
                float w = 1.0 / float(step);
                sumColor += t_Hudless.Load(int3(srcPx, 0)).rgb * w;
                sumWeight += w;
            }
            break;
        }
    }
    [unroll] for (int s = 0; s < 3; ++s) {
        int step = cardSteps[s];
        if (step > maxD) break;
        uint64_t p = b_Scatter[uint(baseIdx + step * outW)];
        if (isCurrentGen(uint(p >> 32u))) {
            bool nw = false;
            uint2 srcPx = unpackSrcPx(p, nw);
            if (!nw) {
                float w = 1.0 / float(step);
                sumColor += t_Hudless.Load(int3(srcPx, 0)).rgb * w;
                sumWeight += w;
            }
            break;
        }
    }

    if (sumWeight > 1e-5) {
        float3 base = sumColor / sumWeight;
        float4 ui = ((flags & FLAG_HAS_UI) != 0u) ? t_UI.Load(int3(dstPx, 0)) : float4(0.0, 0.0, 0.0, 0.0);
        if (compositeMode == 1u) {
            float3 bb = t_Backbuffer.Load(int3(dstPx, 0)).rgb;
            float3 hudlessDst = t_Hudless.Load(int3(dstPx, 0)).rgb;
            return clampBackbufferDelta(bb + (base - hudlessDst) * (1.0 - ui.a));
        }
        float3 uiRgb = ((flags & FLAG_PREMUL_UI_ALPHA) != 0u) ? ui.rgb : (ui.rgb * ui.a);
        return base * (1.0 - ui.a) + uiRgb;
    }

    return compositePx(dstPx, uint2(dstPx), false);
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= outputSize.x || tid.y >= outputSize.y) {
        return;
    }

    int2 dstPx = int2(tid.xy);
    if (isNoWarp(dstPx)) {
        rw_Output[dstPx] = float4(compositePx(dstPx, uint2(dstPx), false), 1.0);
        return;
    }
    uint64_t payload = loadScatter(dstPx);

    if (payload == 0) {
        float3 color = (holeFillMode == 2u)
            ? inpaintHole(dstPx)
            : compositePx(dstPx, uint2(dstPx), false);
        rw_Output[dstPx] = float4(color, 1.0);
        return;
    }

    bool noWarp = false;
    uint2 srcPx = unpackSrcPx(payload, noWarp);
    if (noWarp) {
        rw_Output[dstPx] = float4(compositePx(dstPx, uint2(dstPx), false), 1.0);
        return;
    }

    if (holeFillMode == 1u) {
        uint h0 = hashU32(uint2(dstPx), noiseSeed);
        float2 dir = kDir16[h0 & 15u];
        float r = float((h0 >> 4u) & 0xFFFFu) * (1.0 / 65535.0) * ditherRadiusPx;
        int2 off = int2(round(dir * r));
        if (loadScatter(dstPx + off) == 0 || loadScatter(dstPx - off) == 0) {
            rw_Output[dstPx] = float4(compositePx(dstPx, uint2(dstPx), false), 1.0);
            return;
        }
    }

    rw_Output[dstPx] = float4(compositePx(dstPx, srcPx, true), 1.0);
}
