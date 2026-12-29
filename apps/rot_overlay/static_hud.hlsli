// Two distinct earlier captures. Treat stable pixels as screen-space only
// when nearby pixels changed. This excludes whole static walls and menus.
// Note: translucent HUD blended over a changing scene cannot be separated
// from color history alone; use Control's clean scene/HUD layers when available.
Texture2D<float4> t_History0 : register(t1);
Texture2D<float4> t_History1 : register(t2);

bool stableHud(int2 p)
{
    const int2 maxPx = max(int2(size) - 1, int2(0, 0));
    const int2 cp = clamp(p, int2(0, 0), maxPx);
    const float3 current = t_Frame.Load(int3(cp, 0)).rgb;
    const float3 a = t_History0.Load(int3(cp, 0)).rgb;
    const float3 b = t_History1.Load(int3(cp, 0)).rgb;
    if (any(!isfinite(current)) || any(!isfinite(a)) || any(!isfinite(b))) return false;
    // Scale stability tolerance for HDR/scRGB values > 1.0 while keeping SDR [0,1] exact.
    // Clamp tolerance floor to 1.0 so negative scRGB values remain well-behaved.
    const float maxAbs = max(abs(current.r), max(abs(current.g), abs(current.b)));
    const float scale = max(1.0, maxAbs);
    if (!all(max(abs(current - a), abs(current - b)) <= 0.009 * scale)) return false;
    const int2 offsets[4] = {int2(6, 0), int2(-6, 0), int2(0, 6), int2(0, -6)};
    [unroll] for (int i = 0; i < 4; ++i) {
        const int2 q = clamp(cp + offsets[i], int2(0, 0), maxPx);
        const float3 neighbor = t_Frame.Load(int3(q, 0)).rgb;
        const float3 h0 = t_History0.Load(int3(q, 0)).rgb;
        const float3 h1 = t_History1.Load(int3(q, 0)).rgb;
        if (any(!isfinite(neighbor)) || any(!isfinite(h0)) || any(!isfinite(h1))) continue;
        // Keep history-delta threshold unscaled so dark moving scenes trigger next to bright HDR HUD.
        if (any(abs(neighbor - current) > 0.10) &&
            any(abs(neighbor - h0) > 0.04) &&
            any(abs(neighbor - h1) > 0.04)) return true;
    }
    return false;
}

#ifndef RESHADE_ROTATION
Texture2D<float4> confidenceMask : register(t3);
Texture2D<float4> reconstructed : register(t4);

// Collapse the middle cubic weights into one bilinear fetch in each
// direction. Omit the four small corner lobes and renormalize.
float4 cubic5(float2 uv)
{
    float2 base = floor(uv*size-0.5)+0.5;
    float2 t = uv*size-base;
    float2 a = -0.5*t*(1-t)*(1-t);
    float2 d = -0.5*t*t*(1-t);
    float2 bc = 1-a-d;
    float2 c = t*(0.5+t*(2-1.5*t));
    float2 m = (base+c/bc)*invSize;
    float4 value = t_Frame.SampleLevel(s_Linear,m,0)*bc.x*bc.y;
    value += t_Frame.SampleLevel(s_Linear,float2((base.x-1)*invSize.x,m.y),0)*a.x*bc.y;
    value += t_Frame.SampleLevel(s_Linear,float2((base.x+2)*invSize.x,m.y),0)*d.x*bc.y;
    value += t_Frame.SampleLevel(s_Linear,float2(m.x,(base.y-1)*invSize.y),0)*a.y*bc.x;
    value += t_Frame.SampleLevel(s_Linear,float2(m.x,(base.y+2)*invSize.y),0)*d.y*bc.x;
    return value / (bc.x+bc.y-bc.x*bc.y);
}

#endif
float4 sampleWarped(float2 uv, int2 px)
{
#ifndef RESHADE_ROTATION
    bool outside = any(uv < 0) || any(uv > 1);
    if ((flags & 128u) && px.x < int(size.x/2)) return t_Frame.Load(int3(px,0));
    if (flags & 256u) {
        float h = confidenceMask[px].r;
        return float4(h, h*h, 0, 1);
    }
    if ((flags & 512u) && outside) return float4(1,0.1,0,1);
    if (flags & 1024u) return float4(reconstructed.SampleLevel(s_Linear,(px+0.5)*invSize,0).rgb,1);
    bool displaced = false;
    if (flags & 16u) {
        if (confidenceMask[px].r >= 0.65) return t_Frame[px];
        displaced = confidenceMask.SampleLevel(s_Linear,uv,0).r > 0.45;
    }
    if ((flags & 32u) && (outside || displaced)) {
        float4 fill = reconstructed.SampleLevel(s_Linear,(uv-0.5)/1.25+0.5,0);
        if (fill.a > 0.01) return float4(fill.rgb,1);
    }
    if (displaced) return t_Frame[px];
#endif
    uv = saturate(uv);
    if ((flags & 4u) != 0u) {
        const int2 maxPx = max(int2(size) - 1, int2(0, 0));
        const int2 source = clamp(int2(uv * float2(size)), int2(0, 0), maxPx);
        // Test both ends to avoid drawing a second displaced copy.
        if (stableHud(px) || stableHud(source)) return t_Frame.Load(int3(clamp(px, int2(0, 0), maxPx), 0));
    }
#ifndef RESHADE_ROTATION
    if (flags & 8u) return cubic5(uv);
#endif
    return t_Frame.SampleLevel(s_Linear, uv, 0.0);
}
