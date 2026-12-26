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

float4 sampleWarped(float2 uv, int2 px)
{
    if ((flags & 4u) != 0u) {
        const int2 maxPx = max(int2(size) - 1, int2(0, 0));
        const int2 source = clamp(int2(uv * float2(size)), int2(0, 0), maxPx);
        // Test both ends to avoid drawing a second displaced copy.
        if (stableHud(px) || stableHud(source)) return t_Frame.Load(int3(clamp(px, int2(0, 0), maxPx), 0));
    }
    return t_Frame.SampleLevel(s_Linear, uv, 0.0);
}
