// Fast single-pass gather warp for small camera rotations (< 2 deg).
// Zero scatter buffer, zero atomics, zero noise.

#include "latewarp_common.hlsli"

RWTexture2D<float4> rw_Output : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= outputSize.x || tid.y >= outputSize.y) {
        return;
    }

    int2 dstPx = int2(tid.xy);
    float2 dstUv = (float2(dstPx) + 0.5) * invOutputSize;
    if (isNoWarp(dstPx)) {
        rw_Output[dstPx] = float4(compositeOutput(dstPx, dstUv, false), 1.0);
        return;
    }

    float rawDepth = t_Depth.SampleLevel(s_PointClamp, dstUv, 0.0);
    float4 targetClip = float4(uvToNdc(dstUv), rawDepth, 1.0);
    float4 renderedClip = mulRowVec(targetClip, targetToRenderedRow);

    if (!clipInViewVolume(renderedClip)) {
        rw_Output[dstPx] = float4(compositeOutput(dstPx, dstUv, false), 1.0);
        return;
    }

    float2 srcUv = ndcToUv(renderedClip.xy / renderedClip.w);
    int2 srcPx = int2(srcUv * float2(outputSize));
    bool valid = inBounds01(srcUv) && !isNoWarp(srcPx);

    rw_Output[dstPx] = float4(compositeOutput(dstPx, srcUv, valid), 1.0);
}
