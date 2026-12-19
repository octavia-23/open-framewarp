// Universal 32-bit resolve pass (DX12 SM 6.0): generation-stamped read,
// geometric-step radial inpainting, LUT edge dither, and direct integer texel loads.

#include "latewarp_common.hlsli"

RWTexture2D<float4> rw_Output : register(u0);
StructuredBuffer<uint> b_Scatter32 : register(t5);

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

uint loadDepthKey(int2 px)
{
    if (px.x < 0 || px.y < 0 || px.x >= int(outputSize.x) || px.y >= int(outputSize.y)) {
        return 0u;
    }
    uint key = b_Scatter32[uint(px.y) * outputSize.x + uint(px.x)];
    return isCurrentGen(key) ? key : 0u;
}

uint2 loadSrcPx(int2 px, uint planeOffset)
{
    return unpackScatterCoord(b_Scatter32[planeOffset + uint(px.y) * outputSize.x + uint(px.x)]);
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

float3 inpaintHole(int2 dstPx, uint planeOffset)
{
    static const int2 cardDirs[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
    static const int2 diagDirs[4] = { int2(-1, -1), int2(1, -1), int2(-1, 1), int2(1, 1) };

    float3 sumColor = float3(0.0, 0.0, 0.0);
    float sumWeight = 0.0;
    uint cardHits = 0u;

    for (int d = 0; d < 4; ++d) {
        static const int cardSteps[5] = { 1, 2, 4, 8, 16 };
        for (int s = 0; s < 5; ++s) {
            int step = cardSteps[s];
            int2 q = dstPx + cardDirs[d] * step;
            uint key = loadDepthKey(q);
            if (key != 0u) {
                if ((key & 1u) == 0u) {
                    uint2 srcPx = loadSrcPx(q, planeOffset);
                    float w = 1.0 / float(step);
                    sumColor += t_Hudless.Load(int3(srcPx, 0)).rgb * w;
                    sumWeight += w;
                    cardHits++;
                }
                break;
            }
        }
    }

    if (cardHits == 1u) {
        static const int diagSteps[4] = { 1, 3, 7, 14 };
        for (int d = 0; d < 4; ++d) {
            for (int s = 0; s < 4; ++s) {
                int step = diagSteps[s];
                int2 q = dstPx + diagDirs[d] * step;
                uint key = loadDepthKey(q);
                if (key != 0u) {
                    if ((key & 1u) == 0u) {
                        uint2 srcPx = loadSrcPx(q, planeOffset);
                        float w = 0.70710678 / float(step);
                        sumColor += t_Hudless.Load(int3(srcPx, 0)).rgb * w;
                        sumWeight += w;
                    }
                    break;
                }
            }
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

    uint planeOffset = outputSize.x * outputSize.y;
    uint key = loadDepthKey(dstPx);
    if (key == 0u) {
        float3 color = (holeFillMode == 2u)
            ? inpaintHole(dstPx, planeOffset)
            : compositePx(dstPx, uint2(dstPx), false);
        rw_Output[dstPx] = float4(color, 1.0);
        return;
    }

    if ((key & 1u) != 0u) {
        rw_Output[dstPx] = float4(compositePx(dstPx, uint2(dstPx), false), 1.0);
        return;
    }

    if (holeFillMode == 1u) {
        uint h0 = hashU32(uint2(dstPx), noiseSeed);
        float2 dir = kDir16[h0 & 15u];
        float r = float((h0 >> 4u) & 0xFFFFu) * (1.0 / 65535.0) * ditherRadiusPx;
        int2 off = int2(round(dir * r));
        if (loadDepthKey(dstPx + off) == 0u || loadDepthKey(dstPx - off) == 0u) {
            rw_Output[dstPx] = float4(compositePx(dstPx, uint2(dstPx), false), 1.0);
            return;
        }
    }

    uint2 srcPx = loadSrcPx(dstPx, planeOffset);
    rw_Output[dstPx] = float4(compositePx(dstPx, srcPx, true), 1.0);
}
