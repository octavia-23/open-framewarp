// Per-capture auxiliary passes. The pull pyramid covers 125% of the image
// in both axes. Alpha denotes support, never the game alpha channel.
Texture2D<float4> inputA : register(t0);
Texture2D<float4> inputB : register(t1);
Texture2D<float4> previousMask : register(t2);
Texture2D<float4> continuity : register(t3);
Texture2D<float4> currentMask : register(t4);
RWTexture2D<float4> result : register(u0);
SamplerState linearClamp : register(s0);
cbuffer Parameters : register(b0) {
    float4 rotation[3];
    uint2 size;
    float2 invSize;
    float2 tangent;
    float zoom, radius;
    uint flags, bottom;
    float2 pad;
    float4 previous[3];
};

float2 oldUV(float2 uv)
{
    float2 p = (uv - 0.5) * float2(2,-2) * tangent;
    float3 ray = previous[0].xyz * p.x + previous[1].xyz * p.y + previous[2].xyz;
    return ray.z > 0.001 ? 0.5 + float2(0.5,-0.5) * ray.xy / (ray.z * tangent) : -10;
}
bool inside(float2 uv) { return all(uv >= 0) && all(uv <= 1); }
float difference(float3 a, float3 b) {
    float3 d = abs(a-b) / max(1.0, max(abs(a), abs(b)));
    return max(d.r, max(d.g, d.b));
}

// Compare a sparse grid after undoing camera rotation. One group per image.
groupshared float error[256];
[numthreads(16,16,1)]
void continuityCS(uint3 id : SV_GroupThreadID, uint lane : SV_GroupIndex)
{
    float2 uv = (id.xy + 0.5) / 16.0;
    float2 old = oldUV(uv);
    error[lane] = inside(old) ? difference(inputA.SampleLevel(linearClamp,uv,0).rgb,
                                           inputB.SampleLevel(linearClamp,old,0).rgb) : 0.25;
    GroupMemoryBarrierWithGroupSync();
    for (uint n=128; n>0; n>>=1) {
        if (lane<n) error[lane] += error[lane+n];
        GroupMemoryBarrierWithGroupSync();
    }
    if (!lane) result[uint2(0,0)] = (flags & 64) && error[0] < 256*0.22 ? 1 : 0;
}

[numthreads(8,8,1)]
void maskCS(uint3 id : SV_DispatchThreadID)
{
    int2 p = id.xy;
    if (any(id.xy >= size)) return;
    if (continuity[uint2(0,0)].r < 0.5) { result[p] = 0; return; }
    float prior = previousMask[p].r;
    float3 color = inputA[p].rgb;
    float delta = difference(color, inputB[p].rgb);
    float2 uv = (p+0.5)*invSize;
    float confidence = max(0, prior-0.02);
    if (delta > 0.045) confidence = 0;
    else if (length((oldUV(uv)-uv)*size) > 0.75) {
        int2 offsets[] = {int2(5,0),int2(-5,0),int2(0,5),int2(0,-5)};
        float evidence = 0;
        [unroll] for (int i=0;i<4;i++) {
            int2 q = clamp(p+offsets[i],0,int2(size)-1);
            float3 neighbor = inputA[q].rgb;
            evidence = max(evidence, min(difference(color,neighbor),difference(neighbor,inputB[q].rgb)));
        }
        confidence = delta < 0.018 && evidence > 0.04 ? min(1,prior+0.38) : max(0,prior-0.12);
    }
    result[p] = confidence;
}

[numthreads(8,8,1)]
void seedCS(uint3 id : SV_DispatchThreadID)
{
    uint2 dim;
    result.GetDimensions(dim.x,dim.y);
    if (any(id.xy>=dim)) return;
    float2 uv = ((id.xy+0.5)/dim-0.5)*1.25+0.5;
    float2 old = oldUV(uv);
    float4 v = 0;
    if (inside(uv)) {
        if (currentMask.SampleLevel(linearClamp,uv,0).r < 0.45)
            v = float4(inputA.SampleLevel(linearClamp,uv,0).rgb,1);
    } else if (continuity[uint2(0,0)].r > 0.5 && inside(old) &&
               previousMask.SampleLevel(linearClamp,old,0).r < 0.45) {
        v = float4(inputB.SampleLevel(linearClamp,old,0).rgb,1);
    }
    result[id.xy] = v;
}

[numthreads(8,8,1)]
void pullCS(uint3 id : SV_DispatchThreadID)
{
    uint2 dim, src;
    result.GetDimensions(dim.x,dim.y);
    if (any(id.xy>=dim)) return;
    inputA.GetDimensions(src.x,src.y);
    float4 sum = 0;
    [unroll] for (int y=0;y<2;y++) [unroll] for (int x=0;x<2;x++) {
        float4 v = inputA[min(id.xy*2+uint2(x,y),src-1)];
        sum += float4(v.rgb*v.a,v.a);
    }
    result[id.xy] = float4(sum.rgb/max(sum.a,1e-6),saturate(sum.a));
}

[numthreads(8,8,1)]
void pushCS(uint3 id : SV_DispatchThreadID)
{
    uint2 dim;
    result.GetDimensions(dim.x,dim.y);
    if (any(id.xy>=dim)) return;
    float4 v = inputA[id.xy];
    float4 coarse = inputB.SampleLevel(linearClamp,(id.xy+0.5)/dim,0);
    result[id.xy] = v.a > 0 ? v : coarse;
}
