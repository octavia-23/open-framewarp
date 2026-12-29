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
        rw_Output[uint2(dstPx) + outputRect.xy] = storeColor(compositeOutput(dstPx, dstUv, false));
        return;
    }

    float rawDepth = readDepth(dstUv);
    float4 targetClip = float4(uvToNdc(dstUv), rawDepth, 1.0);
    float4 renderedClip = projectTarget(targetClip);

    if (!clipInViewVolume(renderedClip)) {
        rw_Output[uint2(dstPx) + outputRect.xy] = storeColor(compositeOutput(dstPx, dstUv, false));
        return;
    }

    float2 srcUv = ndcToUv(renderedClip.xy / renderedClip.w);
    int2 srcPx = int2(clamp(srcUv * float2(outputSize), float2(0.0, 0.0), float2(outputSize) - 1.0));
    bool valid = inBounds01(srcUv) && !isNoWarp(srcPx);

    rw_Output[uint2(dstPx) + outputRect.xy] = storeColor(compositeOutput(dstPx, srcUv, valid));
}
