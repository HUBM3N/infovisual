// =============================================================================
// [0] Cosmic Dream  (from cosmic_dream.hlsl)
// =============================================================================
float CD_Param(int i)
{
    if (i == 0) return PackSlider(1, 0.0, 1.0, 3.0); // Speed
    if (i == 1) return PackSlider(2, 0.2, 1.0, 4.0); // Brightness
    if (i == 2) return PackSlider(3, 0.3, 1.0, 3.0); // Picture Size
    return 0.0;
}

// =============================================================================
// Cosmic Dream - Sky Shader for Starline
// Port of a Shadertoy remix (fbm smoke, Star Nest volumetric, oil noise,
// glowing points, "happy star" sparkles). Everything as in the original.
// The original is a flat 2D screen effect; to fill the sky it is shown through a
// virtual 16:9 screen wrapped around you (front = the original picture, behind = mirrored).
// =============================================================================

static const float2 CD_CD_RES = float2(1920.0, 1080.0);
static const float CD_CD_PI = 3.14159;

float CD_CdGMod(float x, float y) { return x - y * floor(x / y); }
float3 CD_CdGMod3(float3 x, float3 y) { return x - y * floor(x / y); }

float3 CD_CdRandom3(float3 c)
{
    float j = 4096.0 * sin(dot(c, float3(17.0, 59.4, 15.0)));
    float3 r;
    r.z = frac(512.0 * j);
    j *= 0.125;
    r.x = frac(512.0 * j);
    j *= 0.125;
    r.y = frac(512.0 * j);
    return r - 0.5;
}

float CD_CdSimplex3d(float3 p)
{
    const float F3 = 0.3333333;
    const float G3 = 0.1666667;
    float3 s = floor(p + dot(p, F3.xxx));
    float3 x = p - s + dot(s, G3.xxx);
    float3 e = step(float3(0.0, 0.0, 0.0), x - x.yzx);
    float3 i1 = e * (1.0 - e.zxy);
    float3 i2 = 1.0 - e.zxy * (1.0 - e);
    float3 x1 = x - i1 + G3;
    float3 x2 = x - i2 + 2.0 * G3;
    float3 x3 = x - 1.0 + 3.0 * G3;
    float4 w, d;
    w.x = dot(x, x);
    w.y = dot(x1, x1);
    w.z = dot(x2, x2);
    w.w = dot(x3, x3);
    w = max(0.6 - w, 0.0);
    d.x = dot(CD_CdRandom3(s), x);
    d.y = dot(CD_CdRandom3(s + i1), x1);
    d.z = dot(CD_CdRandom3(s + i2), x2);
    d.w = dot(CD_CdRandom3(s + 1.0), x3);
    w *= w;
    w *= w;
    d *= w;
    return dot(d, 52.0.xxxx);
}

float CD_CdRandom(float2 st)
{
    return frac(sin(dot(st, float2(12.9898, 78.233))) * 43758.5453123);
}

float CD_CdNoise(float2 st)
{
    float2 i = floor(st);
    float2 f = frac(st);
    float a = CD_CdRandom(i);
    float b = CD_CdRandom(i + float2(1.0, 0.0));
    float c = CD_CdRandom(i + float2(0.0, 1.0));
    float d = CD_CdRandom(i + float2(1.0, 1.0));
    float2 u = f * f * (3.0 - 2.0 * f);
    return lerp(a, b, u.x) + (c - a) * u.y * (1.0 - u.x) + (d - b) * u.x * u.y;
}

float CD_CdFbm(float2 p, float iTime)
{
    float nVal = 0.0;
    float amp = 0.45;
    [unroll]
    for (int i = 0; i < 4; i++)
    {
        nVal += amp * CD_CdSimplex3d(float3(p, 0.2 * iTime));
        nVal += amp * CD_CdNoise(p + iTime);
        p *= 3.0;
        amp *= 0.45;
    }
    return nVal;
}

float CD_CdHappyStar(float2 uv, float anim)
{
    uv = abs(uv) + 1e-6;
    float2 pos = min(uv.xy / uv.yx, anim);
    float p = (2.0 - pos.x - pos.y);
    return (2.0 + p * (p * p - 1.5)) / (uv.x + uv.y);
}

// GLSL "v *= rotMat(r)" with rotMat = mat2(c,-s,s,c)
float2 CD_CdRotMat(float2 v, float r)
{
    float c = cos(r), s = sin(r);
    return float2(c * v.x - s * v.y, s * v.x + c * v.y);
}

// GLSL "v *= mat2(co, si, -si, co)"
float2 CD_CdMa(float2 v, float co, float si) { return float2(co * v.x + si * v.y, -si * v.x + co * v.y); }

float CD_CdAbs1d(float x) { return abs(frac(x) - 0.5); }
float CD_CdSin1d(float p) { return sin(p * 6.283184) * 0.25 + 0.25; }

float3 CD_CdOilnoise(float2 pos, float3 RGB, float iTime)
{
    float2 q = float2(1.0, 1.0);
    float result = 0.0;
    float t = iTime * 0.1 + ((0.25 + 0.05 * sin(iTime * 0.1)) / (length(pos.xy) + 0.07)) * 2.2;
    float si = sin(t);
    float co = cos(t);
    float s = 14.2;
    float gain = 0.44;
    float2 aPos = float2(0.0, 0.0);
    const float D2R = 3.141592 / 180.0;
    [loop]
    for (int i = 0; i < 15; i++)
    {
        pos = CD_CdRotMat(pos, D2R * 30.0);
        float time = (sin(iTime) * 0.5 + 0.5) * 0.2 + iTime * 0.8;
        q = pos * s + aPos + time;
        q = cos(q);
        q = CD_CdMa(q, co, si);
        result += CD_CdSin1d(dot(q, float2(0.3, 0.3))) * gain;
        s *= 1.07;
        aPos += cos(smoothstep(0.0, 0.15, q));
        aPos = CD_CdRotMat(aPos, D2R * 1.0);
        aPos *= 1.232;
    }
    result = pow(max(result, 1e-6), 4.504);
    return saturate(RGB / max(CD_CdAbs1d(dot(q, float2(-0.240, 0.000))), 1e-6) * 0.5 / result);
}

// The original mainImage, for one (virtual) pixel
float3 CD_CdImage(float2 fragCoord, float iTime)
{
    const float2 res = CD_CD_RES;
    float2 uv = (fragCoord - 0.5 * res) / res.y;
    float2 uv2 = uv;
    float2 uv3 = uv + float2(0.5, 0.2);
    float3 col = float3(0.0, 0.0, 0.0);

    uv2.x += 0.1 * cos(iTime);
    uv2.y += 0.1 * sin(iTime);
    uv.y *= res.y / res.x;
    float3 dir = float3(uv * 0.8, 1.0);
    float2 uPos = fragCoord / res.y - float2((res.x / res.y) / 2.0, 0.5);

    // glowing points
    float3 blueGodColor = float3(0.0, 0.0, 0.0);
    [loop]
    for (int k = 1; k < 80; k++)
    {
        float i = float(k);
        float tt = iTime * 0.5 - 0.006 * i * i;
        float2 pt = float2(0.75 * sin(tt), 0.5 * sin(tt));
        pt += float2(0.75 * cos(tt * 4.0), 0.5 * sin(tt * 3.0));
        pt /= 11.0 * sin(i);
        float2 dd = uPos - pt;
        float cc = 0.0005 / max(dot(dd, dd), 1e-8) / i;
        blueGodColor += float3(cc / 3.0, cc / 3.0, cc);
    }
    float3 color = pow(max(blueGodColor, 0.0), float3(0.1, 0.3, 0.8));

    float3 from = float3(1.0, 0.5, 0.5);
    float2 uv0 = uv;
    float2 st = fragCoord / res;
    st.x = ((st.x - 0.5) * (res.x / res.y)) + 0.5;
    float t2 = iTime * 0.1 + ((0.25 + 0.05 * sin(iTime * 0.1)) / (length(uv3) + 0.57)) * 25.2;
    float si = sin(t2);
    float co = cos(t2);

    st *= 3.0;
    float3 rgb = float3(0.30, 0.8, 1.200);
    float2 pix = 1.0 / res;
    float3 col2 = CD_CdOilnoise(st + pix * float2(1.5, 0.5), rgb, iTime);

    uv *= 5.0;
    uv2 *= 2.0 * (cos(iTime * 2.0) - 2.5);
    float anim = sin(iTime * 12.0) * 0.1 + 1.0;

    col += 3.0 * (CD_CdFbm(uv + CD_CdFbm(uv + CD_CdFbm(uv, iTime), iTime), iTime) - 0.4) * (1.5 - length(uv0));
    col *= float3(0.9, 0.9, 1.0);

    // Star Nest
    float s = 0.1, fade = 1.0;
    float3 v = float3(0.0, 0.0, 0.0);
    float rc = cos(iTime * 0.05), rs = sin(iTime * 0.05);
    [loop]
    for (int r = 0; r < 20; r++)
    {
        float3 p = from + s * dir + 0.5;
        p = abs(0.85.xxx - CD_CdGMod3(p, (0.85 * 2.0).xxx));
        float pa = 0.0, a = 0.0;
        [loop]
        for (int i = 0; i < 12; i++)
        {
            p = abs(p) / dot(p, p) - 0.53;
            p.xy = float2(rc * p.x + rs * p.y, -rs * p.x + rc * p.y);
            a += abs(length(p) - pa);
            pa = length(p);
        }
        float dm = max(0.0, 0.300 - a * a * 0.001);
        a *= a * a;
        if (r > 6) fade *= 1.2 - dm;
        v += fade;
        v += float3(s, s * s, s * s * s * s) * a * 0.0015 * fade;
        fade *= 0.730;
        s += 0.1;
    }
    v = lerp(length(v).xxx, v, 0.850);

    float3 o = v * 0.03 + col + col2 + color * 2.0;
    o += CD_CdHappyStar(CD_CdMa(uv3, co, si), anim) * float3(0.15 + 0.1 * cos(iTime), 0.2, 0.15 + 0.1 * sin(iTime)) * 0.3;
    float hs = CD_CdHappyStar(uv2, anim);
    o += hs * float3(0.25 + 0.1 * cos(iTime), 0.2 + 0.1 * sin(iTime), 0.15) * 0.5;
    o *= hs * float3(0.25 + 0.1 * cos(iTime), 0.2 + 0.1 * sin(iTime), 0.15) * 2.0;
    return o;
}

// =============================================================================
// Starline entry point
// =============================================================================
float3 CD_EvaluateSky(float3 direction, float time)
{
    float speedMult  = CD_Param(0);   // Speed
    float brightness = CD_Param(1);   // Brightness
    float scale      = CD_Param(2);   // Picture Size (higher = bigger)

    float iTime = fmod(time * speedMult, 3600.0);

    // virtual screen around the viewer: right = -Y, up = Z, forward = +X
    float3 d = normalize(direction);
    float2 uvC = float2(-d.y, d.z) / (1.0 + abs(d.x)) * 2.0 / max(scale, 0.05);
    float2 fragCoord = uvC * CD_CD_RES.y + 0.5 * CD_CD_RES;

    float3 col = CD_CdImage(fragCoord, iTime);
    // The original outputs display (sRGB) colors; Starline wants linear RGB
    return pow(saturate(col), 2.2) * brightness;
}
