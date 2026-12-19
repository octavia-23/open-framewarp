// Universal 32-bit scatter pass 1 (DX12 SM 6.0): barrier-free generation-stamped
// 32-bit InterlockedMax (clears skipped 62/63 frames).

#include "latewarp_common.hlsli"

RWStructuredBuffer<uint> b_Scatter32 : register(u1);

void writeDepth(int2 px, uint depthKey)
{
    if (px.x < 0 || px.y < 0 || px.x >= int(outputSize.x) || px.y >= int(outputSize.y)) {
        return;
    }
    uint idx = uint(px.y) * outputSize.x + uint(px.x);
    InterlockedMax(b_Scatter32[idx], depthKey);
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
    float rawDepth = t_Depth.Load(int3(depthPx, 0));

    if (isNoWarp(int2(srcOutPx))) {
        writeDepth(int2(srcOutPx), packDepthKey(rawDepth, true));
        return;
    }

    float4 renderedClip = float4(uvToNdc(srcUv), rawDepth, 1.0);
    float4 targetClip = mulRowVec(renderedClip, renderedToTargetRow);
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
    writeDepth(dstPx, depthKey);

    bool stretchX = false;
    bool stretchY = false;
    if (depthPx.x + 1 < int(depthSize.x)) {
        float dR = t_Depth.Load(int3(depthPx + int2(1, 0), 0));
        float2 uvR = (float2(depthPx + int2(1, 0)) + 0.5) * invDepthSize;
        float4 clipR = mulRowVec(float4(uvToNdc(uvR), dR, 1.0), renderedToTargetRow);
        if (clipInViewVolume(clipR) && abs(ndcToUv(clipR.xy / clipR.w).x * float(outputSize.x) - dstF.x) > 1.05) {
            stretchX = true;
            writeDepth(dstPx + int2(1, 0), depthKey);
        }
    }
    if (depthPx.y + 1 < int(depthSize.y)) {
        float dD = t_Depth.Load(int3(depthPx + int2(0, 1), 0));
        float2 uvD = (float2(depthPx + int2(0, 1)) + 0.5) * invDepthSize;
        float4 clipD = mulRowVec(float4(uvToNdc(uvD), dD, 1.0), renderedToTargetRow);
        if (clipInViewVolume(clipD) && abs(ndcToUv(clipD.xy / clipD.w).y * float(outputSize.y) - dstF.y) > 1.05) {
            stretchY = true;
            writeDepth(dstPx + int2(0, 1), depthKey);
        }
    }
    if (stretchX && stretchY) {
        writeDepth(dstPx + int2(1, 1), depthKey);
    }
}
