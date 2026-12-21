// =============================================================================
// [2] Horizon Clouds  (from horizon_clouds.hlsl)
// =============================================================================
float HC_Param(int i)
{
    if (i == 0) return PackSlider(1, 0.0, 1.0, 3.0); // Wind Speed
    if (i == 1) return PackSlider(2, 0.2, 1.0, 4.0); // Brightness
    return 0.0;
}

// =============================================================================
// Horizon Clouds - Sky Shader for Starline
// Original: parallax cloud layers with water reflection
// Copyright (c) 2015 Kari Kuvaja - MIT License (see original for full text)
// Ported from GLSL to HLSL (direction-based sky dome, Z up)
// Changes: noise textures (iChannel0/1) replaced by procedural noise
//          (Starline has no textures); the screen coordinates of the original
//          are taken from the view direction (azimuth / elevation), so the
//          clouds, horizon and sun halo wrap all the way around you.
// =============================================================================

static const float HC_HC_CLOUD_HEIGHT = 3.0;
static const float HC_HC_UV_FREQ = 0.007;
static const float HC_HC_CLOUD_FILTER = 0.3;
static const float2 HC_HC_MOUSE = float2(-0.5, -0.5);   // original with the mouse at rest

float HC_HcHash(float2 p)
{
    float3 p3 = frac(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}

// Bilinear value noise = stand-in for a 256x256 noise texture lookup texture(ch, uv).r
float HC_HcTex(float2 uv, float seed)
{
    float2 p = uv * 256.0 - 0.5 + seed;
    float2 i = floor(p);
    float2 f = frac(p);
    float a = HC_HcHash(i);
    float b = HC_HcHash(i + float2(1.0, 0.0));
    float c = HC_HcHash(i + float2(0.0, 1.0));
    float d = HC_HcHash(i + float2(1.0, 1.0));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

float HC_HcFilter(float f, float a)
{
    f = saturate(f - a);
    return f / (1.0 - a);
}

float HC_HcFbm(float2 uv)
{
    // The finest original octaves (x64..x256) were averaged away by texture mipmaps;
    // without mipmaps they would only sparkle, so they are left out.
    float f = (HC_HcTex(uv * 2.0, 0.0) - 0.5) * 0.4;
    f += (HC_HcTex(uv * 4.0, 0.0) - 0.5) * 0.125;
    f += (HC_HcTex(uv * 8.0, 0.0) - 0.5) * 0.125 * 0.5;
    f += (HC_HcTex(uv * 16.0, 0.0) - 0.5) * 0.125 * 0.25;
    f += (HC_HcTex(uv * 32.0, 0.0) - 0.5) * 0.125 * 0.24;
    f += 0.5;
    return saturate(f);
}

// Original getuv(uv, l) with the ray (uv.x, uv.y, 0.4) replaced by the real view ray
float2 HC_HcGetUv(float3 rd, float l)
{
    float ay = max(abs(rd.y), 1e-4);
    return float2(rd.x / ay * l, rd.z / ay * l);
}

float4 HC_HcClouds(float3 rd, float t, float freq)
{
    float4 col = float4(0.0, 0.0, 0.0, 0.0);
    float2 _uv = HC_HcGetUv(rd, 1.0);
    _uv.y += t;
    float l = 1.0;
    [loop]
    for (int i = 0; i < 6; ++i)
    {
        float h = HC_HcFbm(_uv * freq) * 0.5;
        h += HC_HcFbm(float2(-t * 0.001, t * 0.0015) + _uv * freq * 1.1) * 0.35;
        h += HC_HcFbm(float2(t * 0.001, -t * 0.0025) + _uv * freq * 1.2) * 0.15;

        float f = HC_HcFilter(h, HC_HC_CLOUD_FILTER + HC_HC_MOUSE.x / 6.0 + cos(t / 3.0) / 8.0 * 0.1);
        f -= (l - 1.0) * HC_HC_CLOUD_HEIGHT;
        f = saturate(f);

        col += f * float4(0.9, 0.9, 1.0, 1.0) * (1.0 - col.a);
        if (f > 0.39)
        {
            float overflow = f - 0.4;
            col -= 0.8 * overflow * float4(0.6, 0.6, 0.7, 1.0);
        }
        l *= 1.09 - h * (0.19 * (1.0 + (HC_HC_MOUSE.y + 0.2 + sin(t / 2.0) / 9.0) * 0.2));
        _uv = HC_HcGetUv(rd, l);
        _uv.y += t;
    }
    return col;
}

float HC_HcWfbm(float2 uv)
{
    float f = (HC_HcTex(uv * 1.0, 71.0) - 0.5) * 0.5;
    f += (HC_HcTex(uv * 2.0, 71.0) - 0.5) * 0.5 * 0.5;
    f += (HC_HcTex(uv * 4.0, 71.0) - 0.5) * 0.25 * 0.5;
    f += (HC_HcTex(uv * 8.0, 71.0) - 0.5) * 0.25 * 0.5 * 0.5;
    f += (HC_HcTex(uv * 16.0, 71.0) - 0.5) * 0.25 * 0.5 * 0.5 * 0.5;
    return f + 0.5;
}

float3 HC_HcGrad(float2 uv)
{
    float2 off = float2(0.15, 0.0);
    float3 g = float3(HC_HcWfbm(uv + off.xy) - HC_HcWfbm(uv - off.xy),
                      off.x,
                      HC_HcWfbm(uv + off.yx) - HC_HcWfbm(uv - off.yx));
    return normalize(g);
}

// =============================================================================
// Starline entry point
// =============================================================================
float3 HC_EvaluateSky(float3 direction, float time)
{
    float speedMult  = HC_Param(0);   // Wind Speed
    float brightness = HC_Param(1);   // Brightness

    float iTime = fmod(time * speedMult, 3600.0);

    // view ray: x = right, y = up, z = forward (Starline: Z up, +X forward)
    float3 rd = normalize(float3(-direction.y, direction.z, direction.x));

    // "screen" coordinates of the original from azimuth / elevation (0,0 = sun on the horizon ahead)
    float horiz = max(length(rd.xz), 1e-4);
    float2 uv = float2(atan2(rd.x, rd.z) * 0.4, rd.y / horiz * 0.4);

    float4 dark = float4(0.1, 0.2, 0.3, 0.0) * 1.5;
    float4 light = float4(0.3, 0.4, 0.55, 0.0) * 1.5;
    float4 bg = lerp(light, dark, min(abs(uv.y) * 6.5, 1.8));   // capped at the original's screen edge

    float2 _uv = uv;
    _uv.y -= iTime * 0.01;
    _uv.x *= 0.1;
    float2 guv = float2(0.0, 0.0);
    if (uv.y < 0.0)
    {
        float3 g = HC_HcGrad(_uv * 5.0);
        guv = float2(g.x / g.y, g.z / g.y);
    }

    // water reflection: wobble the view ray like the original wobbled the screen uv
    float wob = 0.015 * lerp(-0.0, 1.0, saturate(abs(uv.y) * 5.0 - 0.04));
    float3 rdc = normalize(rd + float3(guv.x, guv.y, 0.0) * wob / 0.4 * max(rd.z, 0.1));
    float4 col = HC_HcClouds(rdc, iTime * 0.4, HC_HC_UV_FREQ);

    float4 fc = lerp(bg, col, col.a);

    if (uv.y < 0.0)
    {
        _uv = uv;
        fc = lerp(dark, fc, 1.0 - smoothstep(-0.05, 0.0, uv.y) * 0.75);
        _uv.x *= 0.1;
        fc = lerp(fc, 1.0.xxxx, 1.0 - smoothstep(0.0, 0.025, length(_uv)));
        _uv.y *= 0.05;
        _uv.x *= 0.35;
        fc = lerp(fc, 1.0.xxxx, 1.0 - smoothstep(0.0, 0.005, length(_uv)));
    }
    else
    {
        float4 wcolor = light * 0.3;
        fc = lerp(wcolor, fc, smoothstep(0.0, 0.1, uv.y));
        float2 u2 = uv;
        u2.x *= 0.1;
        fc = lerp(fc, 1.0.xxxx, 1.0 - smoothstep(0.0, 0.1, length(u2)));
    }

    float2 u3 = uv;
    u3.x *= 0.015;
    fc = lerp(fc, 1.0.xxxx, 1.0 - smoothstep(0.0, 0.01, length(u3)));
    fc = lerp(fc, 1.0.xxxx, 1.0 - smoothstep(0.0, 0.005, length(u3)));

    // contrast
    const float contr = 0.3;
    fc = fc * contr + (1.0 - contr) * fc * fc * (3.0 - 2.0 * fc);

    // The original outputs display (sRGB) colors; Starline wants linear RGB
    return pow(saturate(fc.rgb), 2.2) * brightness;
}
