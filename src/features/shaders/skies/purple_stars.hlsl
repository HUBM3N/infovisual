// =============================================================================
// [5] Purple Nebula  (from purple_nebula.hlsl)
// =============================================================================
float PN_Param(int i)
{
    if (i == 0) return PackSlider(1, 0.0, 1.0, 3.0); // Drift Speed
    if (i == 1) return PackSlider(2, 0.2, 1.0, 4.0); // Brightness
    if (i == 2) return PackSlider(3, 0.0, 1.0, 3.0); // Stars
    if (i == 3) return PackSlider(4, 0.0, 0.4, 1.0); // Nebula
    if (i == 4) return PackSlider(5, 0.5, 1.5, 4.0); // Pattern Scale
    return 0.0;
}

// =============================================================================
// Purple Nebula - Sky Shader for Starline
// Original: 2D starfield with Perlin nebula (Shadertoy)
// Ported from GLSL to HLSL. The original is a flat 2D picture; here it is
// wrapped around the sky with triplanar mapping (three projections blended
// by view direction), so there are no seams between the cube faces.
// =============================================================================

static const float PN_PN_PI = 3.1415926535897;

float PN_PnRand2(float2 uv)
{
    return frac(sin(dot(uv, float2(13.337, 61.998))) * 48675.75647);
}

float2 PN_PnRotate(float2 uv, float a)
{
    float c = cos(a), s = sin(a);
    return float2(uv.y * c + uv.x * s, uv.x * c - uv.y * s);
}

float2 PN_PnRand2x2(float2 uv) { return float2(PN_PnRand2(uv), PN_PnRand2(-uv)); }

float3 PN_PnRand2x3(float2 uv)
{
    return float3(PN_PnRand2(uv), PN_PnRand2(-uv), PN_PnRand2(float2(-uv.x - 5.0, uv.y + 1.0)));
}

float PN_PnPerl(float2 uv, float t)
{
    float2 id = floor(uv);
    float2 loc = frac(uv);
    float2 sloc = smoothstep(0.0, 1.0, loc);
    float k = PN_PN_PI * 2.0 + t;
    return lerp(
        lerp(dot(loc,                     PN_PnRotate(float2(1.0, 1.0), PN_PnRand2(id) * k)),
             dot(loc - float2(1.0, 0.0),  PN_PnRotate(float2(1.0, 1.0), PN_PnRand2(id + float2(1.0, 0.0)) * k)), sloc.x),
        lerp(dot(loc - float2(0.0, 1.0),  PN_PnRotate(float2(1.0, 1.0), PN_PnRand2(id + float2(0.0, 1.0)) * k)),
             dot(loc - float2(1.0, 1.0),  PN_PnRotate(float2(1.0, 1.0), PN_PnRand2(id + float2(1.0, 1.0)) * k)), sloc.x),
        sloc.y);
}

float PN_PnFperl(float2 uv, float t, int iter)
{
    float o = 0.0, k = 0.0, p = 1.0;
    [loop]
    for (int i = 0; i < iter; i++)
    {
        o += PN_PnPerl(uv * p, t * p) / p;
        k += 1.0 / p;
        p *= 2.0;
    }
    return o / k;
}

// Voronoi distance and the random colour of the nearest cell, in one pass
float PN_PnVor(float2 uv, out float3 cellCol)
{
    float2 id = floor(uv);
    float2 loc = frac(uv);
    float o = 1000.0;
    cellCol = float3(0.0, 0.0, 0.0);
    [unroll]
    for (int x = -1; x <= 1; x++)
    {
        [unroll]
        for (int y = -1; y <= 1; y++)
        {
            float2 off = float2(x, y);
            float d = distance(sin(2.5 * PN_PN_PI * PN_PnRand2x2(id + off)) * 0.8 + 0.2, loc - off);
            if (d < o)
            {
                o = d;
                cellCol = PN_PnRand2x3(id + off);
            }
        }
    }
    return o;
}

float3 PN_PnStar(float2 uv)
{
    float3 cellCol;
    float val = PN_PnVor(uv * 3.0, cellCol);
    val = pow(0.01 / max(val, 1e-4), 1.7);
    return val * cellCol * PN_PnFperl(uv / 2.0, 0.0, 2);
}

float3 PN_PnFstar(float2 uv, int iter, float t)
{
    float3 o = float3(0.0, 0.0, 0.0);
    float p = 1.0;
    [loop]
    for (int i = 0; i < iter; i++)
    {
        o += PN_PnStar(PN_PnRotate(uv + float2(t, 0.0) / p, float(i)) * p);
        p *= 1.5;
    }
    return o;
}

float PN_PnFnebula(float2 uv, int iter, float t)
{
    float o = 0.0, p = 1.0;
    [loop]
    for (int i = 0; i < iter; i++)
    {
        o += PN_PnFperl(PN_PnRotate(uv + float2(t, 0.0) / p, float(i)) * p / 2.0, 0.0, 6);
        p *= 1.5;
    }
    return o;
}

// The original mainImage, for one 2D coordinate
float3 PN_PnImage(float2 uv, float t, float starAmt, float nebulaAmt)
{
    float3 c = PN_PnFstar(uv, 7, t) * 10.0 * starAmt;
    // GLSL "mat3(1,.45,.4, .4,.4,1, 1,1,1) * col" (columns)
    c = float3(1.0, 0.45, 0.4) * c.r + float3(0.4, 0.4, 1.0) * c.g + float3(1.0, 1.0, 1.0) * c.b;
    c = float3(0.0, 0.0, 0.05) + saturate(float3(0.0, 0.0, 0.03) + c);

    float n = PN_PnFnebula(uv, 7, t) * nebulaAmt;
    n = saturate(n);
    n = 1.0 - n;
    n = 0.5 / max(n, 1e-3) - 0.5;
    float3 vnb = saturate(n * float3(0.7, 0.1, 1.0));
    return vnb + c;
}

// =============================================================================
// Starline entry point
// =============================================================================
float3 PN_EvaluateSky(float3 direction, float time)
{
    float speedMult  = PN_Param(0);   // Drift Speed
    float brightness = PN_Param(1);   // Brightness
    float starAmt    = PN_Param(2);   // Stars
    float nebulaAmt  = PN_Param(3);   // Nebula (0.4 = original)
    float scale      = PN_Param(4);   // Pattern Scale

    float t = fmod(time * speedMult, 3600.0) / 5.0;
    float3 d = normalize(direction);

    // Triplanar: blend the three axis projections, sharp weights so mostly one is used
    float3 w = pow(abs(d), 8.0);
    w /= (w.x + w.y + w.z);

    float3 col = float3(0.0, 0.0, 0.0);
    [branch] if (w.x > 0.01) col += w.x * PN_PnImage(d.yz / max(abs(d.x), 0.2) * scale + float2(11.3, 0.0), t, starAmt, nebulaAmt);
    [branch] if (w.y > 0.01) col += w.y * PN_PnImage(d.zx / max(abs(d.y), 0.2) * scale + float2(0.0, 23.7), t, starAmt, nebulaAmt);
    [branch] if (w.z > 0.01) col += w.z * PN_PnImage(d.xy / max(abs(d.z), 0.2) * scale + float2(-31.1, 7.9), t, starAmt, nebulaAmt);

    // The original outputs display (sRGB) colors; Starline wants linear RGB
    return pow(saturate(col), 2.2) * brightness;
}
