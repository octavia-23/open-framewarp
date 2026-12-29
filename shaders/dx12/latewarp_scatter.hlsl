// Scatter pass (DX12 SM 6.6): barrier-free adaptive 1/2/4-texel splat with 64-bit
// InterlockedMax and 6-bit generation stamp (clears skipped 62/63 frames).

#include "latewarp_common.hlsli"

RWStructuredBuffer<uint64_t> b_Scatter : register(u1);

uint64_t packPayload(float rawDepth, bool noWarp, uint2 srcPx)
{
    uint high = packDepthKey(rawDepth, noWarp);
    uint low = packScatterCoord(srcPx);
    return (uint64_t(high) << 32u) | uint64_t(low);
}

void writeSplat(int2 px, uint64_t payload)
{
    if (px.x < 0 || px.y < 0 || px.x >= int(outputSize.x) || px.y >= int(outputSize.y)) {
        return;
    }
    uint idx = uint(px.y) * outputSize.x + uint(px.x);
    InterlockedMax(b_Scatter[idx], payload);
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= depthSize.x || tid.y >= depthSize.y) {
        return;
    }

    int2 depthPx = int2(tid.xy);
    float2 invDepthSize = 1.0 / float2(depthSize);
    float2 srcUv = (float2(depthPx) + 0.5) * invDepthSize;
    uint2 srcOutPx = uint2(clamp(srcUv * float2(outputSize), float2(0.0, 0.0), float2(outputSize) - 1.0));
    float rawDepth = t_Depth.Load(int3(int2(depthRect.xy) + depthPx, 0));

    if (isNoWarp(int2(srcOutPx))) {
        writeSplat(int2(srcOutPx), packPayload(rawDepth, true, srcOutPx));
        return;
    }

    float4 renderedClip = float4(uvToNdc(srcUv), rawDepth, 1.0);
    float4 targetClip = projectRendered(renderedClip);
    if (!clipInViewVolume(targetClip)) {
        return;
    }
    float2 dstUv = ndcToUv(targetClip.xy / targetClip.w);
    if (!inBounds01(dstUv)) {
        return;
    }

    float2 dstF = dstUv * float2(outputSize);
    int2 dstPx = int2(dstF);
    uint curKey = packDepthKey(rawDepth, false);
    uint curD = (curKey >> 1u) & 0x1FFFFFFu;
    uint64_t payload = (uint64_t(curKey) << 32u) | uint64_t(packScatterCoord(srcOutPx));
    writeSplat(dstPx, payload);

    int sx = 0;
    int sy = 0;
    if (depthPx.x + 1 < int(depthSize.x)) {
        float dR = t_Depth.Load(int3(int2(depthRect.xy) + depthPx + int2(1, 0), 0));
        uint rD = (packDepthKey(dR, false) >> 1u) & 0x1FFFFFFu;
        if (abs(int(rD) - int(curD)) <= 0x6000) {
            float2 uvR = (float2(depthPx + int2(1, 0)) + 0.5) * invDepthSize;
            float4 clipR = projectRendered(float4(uvToNdc(uvR), dR, 1.0));
            if (clipInViewVolume(clipR)) {
                float dx = ndcToUv(clipR.xy / clipR.w).x * float(outputSize.x) - dstF.x;
                if (abs(dx) > 1.05) {
                    sx = (dx > 0.0) ? 1 : -1;
                    writeSplat(dstPx + int2(sx, 0), payload);
                }
            }
        }
    }
    if (depthPx.y + 1 < int(depthSize.y)) {
        float dD = t_Depth.Load(int3(int2(depthRect.xy) + depthPx + int2(0, 1), 0));
        uint dD25 = (packDepthKey(dD, false) >> 1u) & 0x1FFFFFFu;
        if (abs(int(dD25) - int(curD)) <= 0x6000) {
            float2 uvD = (float2(depthPx + int2(0, 1)) + 0.5) * invDepthSize;
            float4 clipD = projectRendered(float4(uvToNdc(uvD), dD, 1.0));
            if (clipInViewVolume(clipD)) {
                float dy = ndcToUv(clipD.xy / clipD.w).y * float(outputSize.y) - dstF.y;
                if (abs(dy) > 1.05) {
                    sy = (dy > 0.0) ? 1 : -1;
                    writeSplat(dstPx + int2(0, sy), payload);
                }
            }
        }
    }
    if (sx != 0 && sy != 0) {
        writeSplat(dstPx + int2(sx, sy), payload);
    }
}
