// Universal 32-bit scatter pass 2 (DX12 SM 6.0): barrier-free generation-stamped
// race-free deterministic depth-winner coord store.

#include "latewarp_common.hlsli"

RWStructuredBuffer<uint> b_Scatter32 : register(u1);

void writeCoordIfWinner(int2 px, uint depthKey, uint packedCoord, uint planeOffset)
{
    if (px.x < 0 || px.y < 0 || px.x >= int(outputSize.x) || px.y >= int(outputSize.y)) {
        return;
    }
    uint idx = uint(px.y) * outputSize.x + uint(px.x);
    if (b_Scatter32[idx] == depthKey) {
        InterlockedMax(b_Scatter32[planeOffset + idx], packedCoord);
    }
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= depthSize.x || tid.y >= depthSize.y) {
        return;
    }

    uint planeOffset = outputSize.x * outputSize.y;
    int2 depthPx = int2(tid.xy);
    float2 invDepthSize = 1.0 / float2(depthSize);
    float2 srcUv = (float2(depthPx) + 0.5) * invDepthSize;
    uint2 srcOutPx = uint2(clamp(srcUv * float2(outputSize), float2(0.0, 0.0), float2(outputSize) - 1.0));
    uint packedCoord = packScatterCoord(srcOutPx);
    float rawDepth = t_Depth.Load(int3(int2(depthRect.xy) + depthPx, 0));

    if (isNoWarp(int2(srcOutPx))) {
        writeCoordIfWinner(int2(srcOutPx), packDepthKey(rawDepth, true), packedCoord, planeOffset);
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
    uint depthKey = packDepthKey(rawDepth, false);
    uint curD = (depthKey >> 1u) & 0x1FFFFFFu;
    writeCoordIfWinner(dstPx, depthKey, packedCoord, planeOffset);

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
                    writeCoordIfWinner(dstPx + int2(sx, 0), depthKey, packedCoord, planeOffset);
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
                    writeCoordIfWinner(dstPx + int2(0, sy), depthKey, packedCoord, planeOffset);
                }
            }
        }
    }
    if (sx != 0 && sy != 0) {
        writeCoordIfWinner(dstPx + int2(sx, sy), depthKey, packedCoord, planeOffset);
    }
}
