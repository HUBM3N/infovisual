// =============================================================================
// [0] Spiral Galaxy  (from spiral_galaxy.hlsl)
// =============================================================================
float GX_Param(int i)
{
    if (i == 0) return PackSlider(1, 0.0, 1.0, 3.0); // Rotation Speed
    if (i == 1) return PackSlider(2, 0.0, 1.0, 4.0); // Core Glow
    if (i == 2) return PackSlider(3, 0.5, 1.6, 4.0); // Galaxy Size
    if (i == 3) return PackSlider(4, 0.0, 1.0, 3.0); // Stars
    return 0.0;
}

// =============================================================================
// Spiral Galaxy Sky Shader for Starline
// Original: "Galaxy" by Frank Hugenroth /frankenburgh/ 07/2015
// Released at nordlicht/bremen 2015 - https://www.shadertoy.com/view/lty3Rt
// Ported from GLSL to HLSL (direction-based sky dome)
// =============================================================================

// -----------------------------------------------------------------------------
// Noise (own names, so nothing clashes with Starline's Hash3/Noise3/Fbm3)
// -----------------------------------------------------------------------------
float GX_GxHash(float n)
{
    return frac(cos(n) * 41415.92653);
}

float GX_GxNoise(float3 x)
{
    float3 p = floor(x);
    float3 f = smoothstep(0.0, 1.0, frac(x));
    float  n = p.x + p.y * 57.0 + 113.0 * p.z;

    // DX9: 8 corners as two float4s, sine-free hash (the original cos hash went over 4096 slots)
    float4 c = float4(0.0, 1.0, 57.0, 58.0);
    float4 a = frac((n + c) * 0.1031), b = frac((n + 113.0 + c) * 0.1031);
    a *= a + 33.33; a = frac(a * (a + a));
    b *= b + 33.33; b = frac(b * (b + b));
    a = lerp(a, b, f.z);
    a.xy = lerp(a.xz, a.yw, f.x);
    return lerp(a.x, a.y, f.y);
}

// GLSL mat3 is column-major, so GLSL "m * p" == HLSL "mul(p, GX_GX_M)" with the same numbers
static const float3x3 GX_GX_M = float3x3( 0.00,  1.60,  1.20,
                                      -1.60,  0.72, -0.96,
                                      -1.20, -0.96,  1.28);

float GX_GxFbmSlow(float3 p)
{
    float f = 0.5000 * GX_GxNoise(p); p = mul(p, GX_GX_M) * 1.2;
    f += 0.2500 * GX_GxNoise(p);      p = mul(p, GX_GX_M) * 1.3;
    f += 0.1666 * GX_GxNoise(p);      p = mul(p, GX_GX_M) * 1.4;
    f += 0.0834 * GX_GxNoise(p);
    return f;
}

float GX_GxFbm(float3 p)
{
    float f = 0.0, a = 1.0, s = 0.0;
    f += a * GX_GxNoise(p); p = mul(p, GX_GX_M) * 1.149; s += a; a *= 0.75;
    f += a * GX_GxNoise(p); p = mul(p, GX_GX_M) * 1.41;  s += a; a *= 0.75;
    f += a * GX_GxNoise(p); p = mul(p, GX_GX_M) * 1.51;  s += a; a *= 0.65;
    f += a * GX_GxNoise(p); p = mul(p, GX_GX_M) * 1.21;  s += a; a *= 0.35;
    f += a * GX_GxNoise(p); p = mul(p, GX_GX_M) * 1.41;  s += a; a *= 0.75;
    f += a * GX_GxNoise(p);
    return f / s;
}

// GLSL "v * mat2(c, -s, s, c)"
float2 GX_GxRotate(float2 v, float a)
{
    float c = cos(a), s = sin(a);
    return float2(v.x * c - v.y * s, v.x * s + v.y * c);
}

float GX_GxSmoothInv(float x)
{
    return 1.0 - smoothstep(0.0, 1.0, x);
}

// =============================================================================
// Starline entry point
// =============================================================================
float3 GX_EvaluateSky(float3 direction, float time)
{
    float speedMult = GX_Param(0);   // Rotation Speed
    float glow      = GX_Param(1);   // Core Glow (1 = original)
    float zoom      = GX_Param(2);   // Galaxy Zoom (1.6 = original framing)
    float starMult  = GX_Param(3);   // Stars

    float t = time * speedMult * 0.1;

    // --- Camera of the original shader (Y up, galaxy disc in the XZ plane) ---
    float3 campos = float3(500.0, 850.0, -cos((t - 1.4) / 2.0) * 2000.0); // slow fly-in / fly-out
    float  roll = 0.34;
    float3 cw = normalize(-campos);
    float3 cp = float3(sin(roll), cos(roll), 0.0);
    float3 cu = normalize(cross(cw, cp));
    float3 cv = normalize(cross(cu, cw));

    // --- Map the Starline sky direction (Z up) onto that camera ---
    // The galaxy sits in front (+X), about 25 degrees above the horizon.
    float3 skyFwd   = normalize(float3(1.0, 0.0, 0.45));
    float3 skyRight = normalize(cross(skyFwd, float3(0.0, 0.0, 1.0)));
    float3 skyUp    = cross(skyRight, skyFwd);

    float a = dot(direction, skyRight);
    float b = dot(direction, skyUp);
    float f = dot(direction, skyFwd);
    // Smooth over the whole sphere, no seams between cube faces
    float3 rd = normalize(a * cu + b * cv + f * (1.6 / max(zoom, 0.05)) * cw);

    float sundot = saturate(dot(cw, rd));

    // --- Background ---
    // galaxy center glow
    float3 col = glow * 1.2 * min(float3(1.0, 1.0, 1.0), float3(2.0, 1.0, 0.5) * pow(sundot, 100.0));
    // haze around the core
    col += 0.3 * float3(0.8, 0.9, 1.2) * pow(sundot, 8.0);

    // stars
    float stars = 85.5 * pow(saturate(GX_GxFbmSlow(rd * 312.0)), 7.0) * pow(saturate(GX_GxFbmSlow(rd.zxy * 440.3)), 8.0);

    // moving background fog
    float3 cpos = 1500.0 * rd + float3(831.0 - t * 30.0, 321.0, 1000.0);
    col += float3(0.4, 0.5, 1.0) * (GX_GxFbmSlow(cpos * 0.0035) - 0.5);

    cpos += float3(831.0 - t * 33.0, 321.0, 999.0);
    col += float3(0.6, 0.3, 0.6) * 10.0 * pow(saturate(GX_GxFbmSlow(cpos * 0.0045)), 10.0);

    cpos += float3(3831.0 - t * 39.0, 221.0, 999.0);
    col += 0.03 * float3(0.6, 0.0, 0.0) * 10.0 * pow(saturate(GX_GxFbmSlow(cpos * 0.0145)), 2.0);

    cpos = 1500.0 * rd + float3(831.0, 321.0, 999.0);
    col += stars * starMult * GX_GxFbm(cpos * 0.0021);

    // --- Galaxy disc ---
    float2 shift = float2(t * 100.0, t * 180.0);
    float4 sum = float4(0.0, 0.0, 0.0, 0.0);
    // Only rays that go down towards the disc (prevents a mirrored ghost galaxy behind you
    // and a division by zero at the disc's horizon)
    bool   towardsDisc = rd.y < -0.0001;
    float  ry = towardsDisc ? rd.y : -0.0001;
    float  c0 = campos.y / ry;
    float3 cpos2 = campos - c0 * rd;
    float  radius = towardsDisc ? length(cpos2.xz) / 1000.0 : 2.0;

    if (towardsDisc && radius < 1.8)
    {
        [loop]
        for (int q = 10; q > -10; q--)
        {
            if (sum.w > 0.999) continue;
            float  lc = (float(q) * 8.0 - campos.y) / ry;
            float3 lp = campos + lc * rd;

            float  see   = dot(normalize(lp), normalize(campos));
            float3 shine = lerp(float3(1.3, 1.2, 1.2), float3(0.0, 0.0, 0.0), smoothstep(0.0, 1.0, see));

            float lr = length(lp.xz) / 999.0;
            if (lr > 1.0) continue;

            lp.xz = GX_GxRotate(lp.xz, 3.0 * lr - t);

            lp += float3(831.0 + shift.x, 321.0 + float(q) * lerp(250.0, 50.0, lr) - shift.x * 0.2, 1330.0 + shift.y);
            lp *= lerp(0.0025, 0.0028, lr);
            float alpha = smoothstep(0.50, 1.0, GX_GxFbm(lp));
            alpha *= 1.3 * pow(saturate(GX_GxSmoothInv(lr)), 0.3);
            float3 dustcolor  = lerp(float3(2.0, 1.3, 1.0), float3(0.1, 0.2, 0.3), sqrt(max(lr, 0.0)));
            float3 localcolor = lerp(dustcolor, shine, alpha);

            float gstar  = 2.0 * pow(saturate(GX_GxNoise(lp * 21.40)), 22.0);
            float gstar2 = 3.0 * pow(saturate(GX_GxNoise(lp * 26.55)), 34.0);
            float gholes = 1.0 * pow(saturate(GX_GxNoise(lp * 11.55)), 14.0);
            localcolor += float3(1.0, 0.6, 0.3) * gstar * starMult;
            localcolor += float3(1.0, 1.0, 0.7) * gstar2 * starMult;
            localcolor -= gholes;

            alpha = (1.0 - sum.w) * alpha;
            sum += float4(localcolor * alpha, alpha);
        }

        // dark dust ring around the core
        [loop]
        for (int k = 0; k < 20; k++)
        {
            if (sum.w > 0.999) continue;
            float  lc = (float(k) * 4.0 - campos.y) / ry;
            float3 lp = campos + lc * rd;

            float lr = length(lp.xz) / 200.0;
            if (lr > 1.0) continue;

            lp.xz = GX_GxRotate(lp.xz, 3.2 * lr - t * 1.1);

            lp += float3(831.0 + shift.x, 321.0 + float(k) * lerp(250.0, 50.0, lr) - shift.x * 0.2, 1330.0 + shift.y);
            float alpha = 0.1 + smoothstep(0.6, 1.0, GX_GxFbm(lp));
            alpha *= 1.2 * (pow(saturate(GX_GxSmoothInv(lr)), 0.72) - pow(saturate(GX_GxSmoothInv(lr * 1.875)), 0.2));

            alpha = (1.0 - sum.w) * alpha;
            sum += float4(0.0, 0.0, 0.0, alpha);
        }
    }

    float da = smoothstep(1.0 - radius * 0.5, 1.0, sum.w);
    sum.rgb /= sum.w + 0.0001;
    sum.rgb -= 0.2 * float3(0.8, 0.75, 0.7) * pow(sundot, 10.0) * da;
    sum.rgb += min(glow, 10.0) * 0.2 * float3(1.2, 1.2, 1.2) * pow(sundot, 5.0) * (1.0 - da);

    col = lerp(col, sum.rgb, sum.w);

    // blue haze ring around the core
    col = lerp(col, float3(0.3, 0.5, 0.9),
               29.0 * (pow(sundot, 50.0) - pow(sundot, 60.0)) / (2.0 + 9.0 * abs(rd.y)));

    // The original outputs display (sRGB) colors; Starline wants linear RGB
    return pow(max(col, 0.0), 2.2);
}
