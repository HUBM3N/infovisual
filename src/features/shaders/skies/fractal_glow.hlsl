// =============================================================================
// [1] Fractal Glow  (from fractal_glow.hlsl)
// =============================================================================
float FG_Param(int i)
{
    if (i == 0) return PackSlider(1, 0.0, 1.0, 3.0); // Speed
    if (i == 1) return PackSlider(2, 0.2, 1.0, 4.0); // Brightness
    if (i == 2) return PackSlider(3, 0.3, 1.0, 3.0); // Picture Size
    return 0.0;
}

// =============================================================================
// Fractal Glow - Sky Shader for Starline
// Port of a Shadertoy remix (Star Nest volumetric, kaliset layers, a golfed
// swirl loop and a "happy star"). Everything as in the original.
// The original is a flat 2D screen effect; to fill the sky it is shown through a
// virtual 16:9 screen wrapped around you (front = the original picture, behind = mirrored).
// =============================================================================

static const float2 FG_FG_RES = float2(1920.0, 1080.0);

float3 FG_FgGMod3(float3 x, float3 y) { return x - y * floor(x / y); }

float4 FG_FgTex(float3 p, float iTime)
{
    float t = iTime * 0.1 + 78.0;
    float4 o = float4(p.xyz, 3.0 * sin(t * 0.1));
    float4 dec = float4(1.0, 0.9, 0.1, 0.15) + float4(0.06 * cos(t * 0.1), 0.0, 0.0, 0.14 * cos(t * 0.23));
    [loop]
    for (int i = 0; i < 23; i++)          // original: for (int i=0; i++ < 23;) -> 23 passes
    {
        float4 r = abs(o / dot(o, o) - dec);
        o = float4(r.x, r.z, r.y, r.w);   // GLSL "o.xzyw = r"
    }
    return o;
}

// Star Nest (original mainVR)
float3 FG_FgStarNest(float3 from, float3 dir, float iTime)
{
    float s = 0.1, fade = 1.0;
    float3 v = float3(0.0, 0.0, 0.0);
    float rc = cos(iTime * 0.01), rs = sin(iTime * 0.01);
    [loop]
    for (int r = 0; r < 15; r++)
    {
        float3 p = from + s * dir * 0.5;
        p = abs(0.85.xxx - FG_FgGMod3(p, (0.85 * 2.0).xxx));
        float pa = 0.0, a = 0.0;
        [loop]
        for (int i = 0; i < 13; i++)
        {
            p = abs(p) / dot(p, p) - 0.50;
            p.xy = float2(rc * p.x + rs * p.y, -rs * p.x + rc * p.y);
            a += abs(length(p) - pa);
            pa = length(p);
        }
        float dm = max(0.0, 0.300 - a * a * 0.001);
        a *= a * a;
        if (r > 6) fade *= 1.413 - dm;
        v += fade;
        v += float3(s, s * s, s * s * s * s) * a * 0.0015 * fade;
        fade *= 0.730;
        s += 0.10;
    }
    v = lerp(length(v).xxx, v, 0.850);
    return v * 0.03;
}

float FG_FgHappyStar(float2 uv, float anim)
{
    uv = abs(uv) + 1e-6;
    float2 pos = min(uv.xy / uv.yx, anim);
    float p = (2.0 - pos.x - pos.y);
    return (2.0 + p * (p * p - 1.5)) / (uv.x + uv.y);
}

// The original mainImage, for one (virtual) pixel
float3 FG_FgImage(float2 fragCoord, float iTime)
{
    const float2 res = FG_FG_RES;
    float2 uv = fragCoord / res - 0.5;
    float2 uv2 = fragCoord / res - 0.5 - 0.2;

    // golfed swirl loop
    float2 v = res;
    float2 u = 0.2 * (fragCoord + fragCoord - v) / v.y;
    float4 z = float4(1.0, 2.0, 3.0, 0.0);
    float4 o = z;
    float a = 0.5;
    float t = iTime * 0.1;
    [loop]
    for (int k = 1; k < 19; k++)
    {
        float i = float(k);
        a += 0.03;
        t += 1.0;
        v = cos(t - 7.0 * u * pow(a, i)) - 5.0 * u;
        // u *= mat2(cos(i + .02*t - vec4(0,11,33,0)))
        float4 m = cos(i + 0.02 * t - float4(0.0, 11.0, 33.0, 0.0));
        u = float2(dot(u, m.xy), dot(u, m.zw));
        u += tanh(40.0 * dot(u, u) * cos(100.0 * u.yx + t)) / 200.0
           + 0.2 * a * u
           + cos(4.0 / exp(dot(o, o) / 100.0) + t) / 300.0;
        float2 q = (1.0 + i * dot(v, v)) * sin(1.5 * u / (0.5 - dot(u, u)) - 9.0 * u.yx + t);
        o += (1.0 + cos(z + t)) / max(length(q), 1e-6);
    }
    o = 25.6 / (min(o, 13.0) + 164.0 / o) - dot(u, u) / 250.0;

    float3 dir = float3(uv * 1.8, 1.0);
    float2 uv3 = (fragCoord - res * 0.5) / res.y;

    // kaliset layers
    float3 col3 = float3(0.0, 0.0, 0.0);
    float t3 = iTime * 0.05;
    [loop]
    for (int l = 0; l <= 16; l++)
    {
        float li = float(l) / 16.0;
        float dd = frac(li + t3);
        float ss = lerp(5.0, 0.5, dd);
        float f = dd * smoothstep(1.0, 0.9, dd);
        col3 += FG_FgTex(float3(uv3 * ss, li * 4.0), iTime).xyz * f;
    }
    col3 /= 16.0;
    col3 *= float3(0.5, 1.5, 2.0);
    col3 = pow(max(col3, 0.0), 0.6);

    float3 col = float3(0.0, 0.0, 0.0);
    float tc = iTime * 0.03;
    [loop]
    for (int l2 = 0; l2 <= 16; l2++)
    {
        float li = float(l2) / 16.0;
        float dd = frac(li + tc);
        float ss = lerp(5.0, 0.5, dd);
        float f = dd * smoothstep(1.0, 0.9, dd);
        col += FG_FgTex(float3(uv * ss, li * 4.0), iTime).xyz * f;
    }
    col /= 16.0;
    col *= float3(2.0, 1.0, 2.0);
    col = pow(max(col, 0.0), 0.5);

    float3 from = float3(1.0, 0.5, 0.5) + col * o.xyz;
    float3 fc = FG_FgStarNest(from, dir, iTime);
    fc *= col;
    fc += col3 * 0.5;
    float anim = sin(iTime * 12.0) * 0.1 + 1.0;
    fc *= FG_FgHappyStar(uv2, anim) * float3(0.55, 0.5, 0.55) * 0.1 + o.xyz;
    fc *= o.xyz * 2.21;
    return fc;
}

// =============================================================================
// Starline entry point
// =============================================================================
float3 FG_EvaluateSky(float3 direction, float time)
{
    float speedMult  = FG_Param(0);   // Speed
    float brightness = FG_Param(1);   // Brightness
    float scale      = FG_Param(2);   // Picture Size

    float iTime = fmod(time * speedMult, 3600.0);

    float3 d = normalize(direction);
    float2 uvC = float2(-d.y, d.z) / (1.0 + abs(d.x)) * 2.0 / max(scale, 0.05);
    float2 fragCoord = uvC * FG_FG_RES.y + 0.5 * FG_FG_RES;

    float3 col = FG_FgImage(fragCoord, iTime);
    return pow(saturate(col), 2.2) * brightness;
}
