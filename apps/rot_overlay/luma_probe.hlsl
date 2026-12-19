// 64x36 box-averaged luma probe for automatic render-to-capture delay estimation.
// Runs only when a new captured frame arrives (~20-60 Hz); output is only 9.2 KiB.

Texture2D<float4> t_Frame : register(t0);
RWStructuredBuffer<float> rw_Luma : register(u0);

cbuffer ProbeCB : register(b0) {
    uint2 srcSize;
    uint2 dstSize; // 64 x 36
};

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= dstSize.x || tid.y >= dstSize.y) {
        return;
    }

    uint x0 = (tid.x * srcSize.x) / dstSize.x;
    uint y0 = (tid.y * srcSize.y) / dstSize.y;
    uint x1 = max(x0 + 1u, ((tid.x + 1u) * srcSize.x) / dstSize.x);
    uint y1 = max(y0 + 1u, ((tid.y + 1u) * srcSize.y) / dstSize.y);

    // Sample up to 4x4 stratified taps per tile so even 4K downsamples stay sub-10us.
    uint stepX = max(1u, (x1 - x0) / 4u);
    uint stepY = max(1u, (y1 - y0) / 4u);

    float sum = 0.0;
    float cnt = 0.0;
    for (uint y = y0; y < y1; y += stepY) {
        for (uint x = x0; x < x1; x += stepX) {
            float3 rgb = t_Frame.Load(int3(int(x), int(y), 0)).rgb;
            sum += dot(rgb, float3(0.2126, 0.7152, 0.0722));
            cnt += 1.0;
        }
    }

    rw_Luma[tid.y * dstSize.x + tid.x] = (cnt > 0.0) ? (sum / cnt) : 0.0;
}
