// =============================================================================
// [1] Storm Tunnel  (from storm_tunnel.hlsl)
// =============================================================================
float ST_Param(int i)
{
    if (i == 0) return PackSlider(1, 0.0, 1.0, 3.0); // Storm Speed
    if (i == 1) return PackSlider(2, 0.2, 1.0, 4.0); // Brightness
    if (i == 2) return PackSlider(3, 0.0, 1.0, 3.0); // Lightning
    if (i == 3) return PackSlider(4, 0.1, 0.3, 0.6); // Cloud Density (lower = more)
    if (i == 4) return PackSlider(5, 0.0, 0.4, 1.0); // Camera Sway
    return 0.0;
}

// =============================================================================
// Storm Tunnel - Sky Shader for Starline
// Original: volumetric cloud tunnel with lightning by srtuss, 2015 (Shadertoy)
// Ported from GLSL to HLSL (direction-based sky dome, Z up)
// Changes: texture noise replaced by procedural noise (Starline has no textures),
//          lens raindrops removed (a sky has no lens), camera sway adjustable.
// =============================================================================

struct CtHit
{
    float3 p;
    float  dist;
    float3 n;
    float2 uv;
};

CtHit CtNewHit()
{
    CtHit h;
    h.p = float3(0.0, 0.0, 0.0);
    h.dist = 1e30;
    h.n = float3(0.0, 0.0, 0.0);
    h.uv = float2(0.0, 0.0);
    return h;
}

// Ray vs. infinite cylinder along Z (r is the squared radius, like the original)
CtHit CtRayCyl(float3 ro, float3 rd, float r)
{
    CtHit i = CtNewHit();
    float3 e = ro;
    float a = max(dot(rd.xy, rd.xy), 1e-6);
    float b = 2.0 * dot(e.xy, rd.xy);
    float cc = dot(e.xy, e.xy) - r;
    float f = b * b - 4.0 * a * cc;
    if (f > 0.0)
    {
        f = sqrt(f);
        float t = (-b + f) / (2.0 * a);
        if (t > 0.001)
        {
            i.dist = t;
            i.p = e + rd * t;
            i.n = -float3(normalize(i.p.xy), 0.0);
        }
    }
    return i;
}

void ST_CtPlane(inout CtHit hit, float3 ro, float3 rd, float3 o, float3 n, float3 tg, float2 si)
{
    ro -= o;
    float denom = dot(rd, n);
    if (abs(denom) < 1e-6) return;
    float t = -dot(ro, n) / denom;
    if (t < 0.0) return;
    float3 its = ro + rd * t;
    float2 uv = float2(dot(its, tg), dot(its, cross(tg, n)));
    if (abs(uv.x) > si.x || abs(uv.y) > si.y) return;
    hit.dist = t;
    hit.uv = uv;
}

float2 ST_CtRotate(float2 p, float a)
{
    float c = cos(a), s = sin(a);
    return float2(p.x * c - p.y * s, p.x * s + p.y * c);
}

// --- Procedural replacement for the original noise texture -------------------
float ST_CtHash3(float3 p)
{
    p = frac(p * 0.1031);
    p += dot(p, p.zyx + 31.32);
    return frac((p.x + p.y) * p.z);
}

float ST_CtNoise3(float3 x)
{
    float3 p = floor(x);
    float3 f = frac(x);
    f = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(lerp(ST_CtHash3(p + float3(0, 0, 0)), ST_CtHash3(p + float3(1, 0, 0)), f.x),
                     lerp(ST_CtHash3(p + float3(0, 1, 0)), ST_CtHash3(p + float3(1, 1, 0)), f.x), f.y),
                lerp(lerp(ST_CtHash3(p + float3(0, 0, 1)), ST_CtHash3(p + float3(1, 0, 1)), f.x),
                     lerp(ST_CtHash3(p + float3(0, 1, 1)), ST_CtHash3(p + float3(1, 1, 1)), f.x), f.y), f.z);
}

float ST_CtFbm(float3 p, float iTime)
{
    p += (ST_CtNoise3(p * 3.0) - 0.5) * 0.3;
    float mtn = iTime * 0.15;
    float v = 0.0, fq = 1.0, am = 0.5;
    [loop]
    for (int i = 0; i < 6; i++)
    {
        v += ST_CtNoise3(p * fq + mtn * fq) * am;
        fq *= 2.0;
        am *= 0.5;
    }
    return v;
}

float ST_CtFbmHQ(float3 p, float iTime)
{
    p += (ST_CtNoise3(p * 3.0) - 0.5) * 0.4;
    float mtn = iTime * 0.2;
    float v = 0.0, fq = 1.0, am = 0.5;
    [loop]
    for (int i = 0; i < 9; i++)
    {
        v += ST_CtNoise3(p * fq + mtn * fq) * am;
        fq *= 2.0;
        am *= 0.5;
    }
    return v;
}

float ST_CtDensity(float3 p, float iTime, float edg)
{
    float v = ST_CtFbm(p, iTime);
    float fo = length(p.yx) - 1.5;
    v *= exp(fo * fo * -5.0);
    return smoothstep(edg, edg + 0.1, v);
}

// --- Lightning ---------------------------------------------------------------
float ST_CtHash1(float p) { return frac(sin(p * 172.435) * 29572.683) - 0.5; }

float ST_CtNs(float p)
{
    float fr = frac(p);
    float fl = floor(p);
    return lerp(ST_CtHash1(fl), ST_CtHash1(fl + 1.0), fr);
}

float ST_CtFbm1(float p) { return ST_CtNs(p) * 0.4 + ST_CtNs(p * 2.0 - 10.0) * 0.125 + ST_CtNs(p * 8.0 + 10.0) * 0.025; }

float ST_CtFbmd(float p)
{
    float h = 0.01;
    return atan2(ST_CtFbm1(p + h) - ST_CtFbm1(p - h), h);
}

float ST_CtArcSmp(float x, float seed) { return ST_CtFbm1(x * 3.0 + seed * 1111.111) * (1.0 - exp(-x * 5.0)); }

float ST_CtArc(float2 p, float seed, float len)
{
    p *= len;
    float v = abs(p.y - ST_CtArcSmp(p.x, seed));
    v += exp((2.0 - p.x) * -4.0);
    v = exp(v * -60.0) + exp(v * -10.0) * 0.6;
    v *= smoothstep(0.0, 0.05, p.x);
    return v;
}

float ST_CtArcc(float2 p, float sd)
{
    float v = ST_CtArc(p, sd, 1.0);
    float rnd = frac(sd);
    [loop]
    for (int i = 0; i < 4; i++)
    {
        float sp = rnd + 0.01;
        float2 mrk = float2(sp, ST_CtArcSmp(sp, sd));
        v += ST_CtArc(ST_CtRotate(p - mrk, ST_CtFbmd(sp)), mrk.x, mrk.x * 0.4 + 1.5);
        rnd = frac(sin(rnd * 195.2837) * 1720.938);
    }
    return v;
}

// =============================================================================
// Starline entry point
// =============================================================================
float3 ST_EvaluateSky(float3 direction, float time)
{
    float speedMult  = ST_Param(0);   // Storm Speed
    float brightness = ST_Param(1);   // Brightness
    float lightning  = ST_Param(2);   // Lightning
    float cloudEdge  = ST_Param(3);   // Cloud Density (lower = more clouds)
    float sway       = ST_Param(4);   // Camera Sway

    float iTime = fmod(time * speedMult, 3600.0);

    // Original camera: Y up, flying along +Z through the tunnel.
    // Starline: Z up, +X forward -> right = -Y, up = Z, forward = X
    float3 rd = normalize(float3(-direction.y, direction.z, direction.x));

    float camtm = iTime * 0.15;
    float3 ro = float3(cos(camtm), 0.0, camtm);
    rd.xz = ST_CtRotate(rd.xz, sin(camtm) * sway);
    rd.yz = ST_CtRotate(rd.yz, sin(camtm * 1.3) * sway);

    // per-direction jitter against banding (the original used the pixel position)
    float sd = frac(sin(dot(direction, float3(12.9898, 78.233, 37.719)) + iTime) * 43758.5453);

    const float densA = 1.0;
    const float densB = 2.0;
    const int STP = 15;

    float dacc = 0.0, lacc = 0.0;
    float3 lightPos = float3(cos(iTime * 8.0) * 0.5, sin(iTime * 4.0) * 0.5, ro.z + 4.0 + sin(iTime));

    CtHit tunRef = CtNewHit();
    [loop]
    for (int i = 0; i < STP; i++)
    {
        CtHit itsc = CtRayCyl(ro, rd, densB + float(i) * (densA - densB) / float(STP) + sd * 0.07);
        float d = ST_CtDensity(itsc.p, iTime, cloudEdge);
        float3 tol = lightPos - itsc.p;
        float dtol = length(tol);
        tol = tol * 0.1 / max(dtol, 1e-4);

        float dl = ST_CtDensity(itsc.p + tol, iTime, cloudEdge);
        lacc += max(d - dl, 0.0) * exp(dtol * -0.2);
        dacc += d;
        tunRef = itsc;
    }
    dacc /= float(STP);

    CtHit outer = CtRayCyl(ro, rd, 4.0);
    float3 sky = float3(0.6, 0.3, 0.2) * 0.9 * pow(saturate(ST_CtFbmHQ(outer.p, iTime)), 2.0);
    lacc = max(lacc * 0.3 + 0.3, 0.0);
    float3 cloud = pow(float3(lacc, lacc, lacc), float3(0.7, 1.0, 1.0));
    float3 col = lerp(sky, cloud, dacc);
    col *= exp(min(tunRef.dist, 100.0) * -0.1);

    // Lightning arcs
    float4 rnd = float4(0.1, 0.2, 0.3, 0.4);
    float arcv = 0.0, arclight = 0.0;
    [loop]
    for (int k = 0; k < 3; k++)
    {
        float v = 0.0;
        rnd = frac(sin(rnd * 1.111111) * 298729.258972);
        float ts = rnd.z * 4.0 * 1.61803398875 + 1.0;
        float arcfl = floor(iTime / ts + rnd.y) * ts;
        float arcfr = frac(iTime / ts + rnd.y) * ts;

        CtHit arcits = CtNewHit();
        float arca = rnd.x + arcfl * 2.39996;
        float arcz = ro.z + 1.0 + rnd.x * 12.0;
        ST_CtPlane(arcits, ro, rd, float3(0.0, 0.0, arcz), float3(0.0, 0.0, -1.0), float3(cos(arca), sin(arca), 0.0), float2(2.0, 2.0));

        float arcseed = floor(iTime * 17.0 + rnd.y);
        if (arcits.dist < 20.0)
        {
            arcits.uv *= 0.8;
            float sx = (arcits.uv.x >= 0.0) ? 1.0 : -1.0;
            v = ST_CtArcc(float2(1.0 - abs(arcits.uv.x), arcits.uv.y * sx) * 1.4, arcseed * 0.033333);
        }
        float arcdur = rnd.x * 0.2 + 0.05;
        float arcint = smoothstep(0.1 + arcdur, arcdur, arcfr);
        v *= arcint;
        arcv += v;
        arclight += exp(abs(arcz - tunRef.p.z) * -0.3) * frac(sin(arcseed) * 198721.6231) * arcint;
    }
    float3 arccol = float3(0.9, 0.7, 0.7);
    col += arclight * arccol * 0.5 * lightning;
    col = lerp(col, arccol, saturate(arcv * lightning));

    // Original grade; its final pow(1/2.2) is left out because Starline wants linear RGB
    col = pow(max(col, 0.0), float3(1.0, 0.8, 0.5) * 1.5) * 1.5;
    return col * brightness;
}
