// =============================================================================
// [3] Binary Black Holes  (from binary_blackholes.hlsl)
// =============================================================================
float BB_Param(int i)
{
    if (i == 0) return PackSlider(1, 0.0, 1.0, 3.0); // Speed
    if (i == 1) return PackSlider(2, 0.2, 1.0, 4.0); // Brightness
    if (i == 2) return PackSlider(3, 40.0, 100.0, 300.0); // Quality (Ray Steps)
    return 0.0;
}

// =============================================================================
// Binary Black Holes - Sky Shader for Starline
// Fork of "Binary Black Holes + Cubemap" (Cotterzz), "Binary Black Holes" (Nxrix)
// and "Nebula in Space" (LizardLover42) - Shadertoy / sleditor
// Ported from GLSL to HLSL. Camera orbit exactly as in the original.
// Changes: the space cubemap (iChannel0) is replaced by a procedural nebula +
//          Starline's star field, the noise texture (iChannel1) by procedural noise.
// =============================================================================

static const float BB_BB_PI = 3.14159265;
static const float BB_BB_RS1 = 2.0;
static const float BB_BB_RS2 = 1.0;
static const float BB_BB_LENSING = 1.0;
static const float BB_BB_POT_INNER = -0.3;
static const float BB_BB_POT_OUTER = -0.09;
static const float3 BB_BB_BH1 = float3(-27.0, 0.0, 0.0);
static const float3 BB_BB_BH2 = float3(32.0, 0.0, 0.0);
static const float BB_BB_INV_PI = 1.0 / 3.14159265;
static const float BB_BB_INV6RS1 = 1.0 / (6.0 * 2.0);
static const float BB_BB_INV6RS2 = 1.0 / (6.0 * 1.0);
static const float BB_BB_DISK_OPACITY = 0.85;
static const float BB_BB_ESCAPE = 200.0;
static const float BB_BB_CAM_DIST = 75.0;

float BB_BbHash2(float2 p)
{
    float3 p3 = frac(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}

float BB_BbHash3(float3 p)
{
    p = frac(p * 0.1031);
    p += dot(p, p.zyx + 31.32);
    return frac((p.x + p.y) * p.z);
}

// stand-in for texture(iChannel1, p / 128.0).r  (256px noise texture, bilinear)
float BB_BbNoise(float2 p)
{
    float2 q = p * 2.0 - 0.5;
    float2 i = floor(q);
    float2 f = frac(q);
    return lerp(lerp(BB_BbHash2(i), BB_BbHash2(i + float2(1, 0)), f.x),
                lerp(BB_BbHash2(i + float2(0, 1)), BB_BbHash2(i + float2(1, 1)), f.x), f.y);
}

float BB_BbVNoise3(float3 x)
{
    float3 p = floor(x);
    float3 f = frac(x);
    f = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(lerp(BB_BbHash3(p + float3(0, 0, 0)), BB_BbHash3(p + float3(1, 0, 0)), f.x),
                     lerp(BB_BbHash3(p + float3(0, 1, 0)), BB_BbHash3(p + float3(1, 1, 0)), f.x), f.y),
                lerp(lerp(BB_BbHash3(p + float3(0, 0, 1)), BB_BbHash3(p + float3(1, 0, 1)), f.x),
                     lerp(BB_BbHash3(p + float3(0, 1, 1)), BB_BbHash3(p + float3(1, 1, 1)), f.x), f.y), f.z);
}

// Space background (replaces the nebula cubemap)
float3 BB_BbSkybox(float3 rd, float time)
{
    float3 p = rd * 3.0;
    float n = 0.0, a = 0.5;
    [unroll]
    for (int i = 0; i < 5; i++)
    {
        n += a * BB_BbVNoise3(p);
        p *= 2.03;
        a *= 0.5;
    }
    float m = BB_BbVNoise3(rd * 1.7 + 11.0);
    float neb = pow(saturate(n * 1.25 - 0.35), 3.0);
    float3 nebCol = lerp(float3(0.35, 0.08, 0.45), float3(0.05, 0.25, 0.55), m);
    return nebCol * neb * 0.6 + SkyStarsFine(rd, 0.6, time);
}

float BB_BbLs(float x)
{
    float m = x * BB_BB_INV_PI;
    m = m - 2.0 * floor(m / 2.0);   // GLSL mod(x, 2.0)
    return 1.0 - abs(m - 1.0) * 2.0;
}

float BB_BbRoche(float3 p)
{
    float r1 = length(p - BB_BB_BH1);
    float r2 = length(p - BB_BB_BH2);
    return -BB_BB_RS1 / max(r1, 0.1) - BB_BB_RS2 / max(r2, 0.1);
}

float3 BB_BbDiskColor(float temp, float angle, float dop, float blend, float iTime)
{
    float t_noise = temp * 0.6 + 0.5 * BB_BbNoise(float2((temp - iTime * 0.1) * 40.0, BB_BbLs(angle - iTime) * 6.0));
    float d_factor = -clamp(dop, -1.0, 1.0) * 0.15 + 1.1;
    float t_adjusted = t_noise * 1.5 / (t_noise * d_factor + 0.5);
    float t_factor = t_adjusted * 0.5 + 0.5;
    float t_half = t_adjusted * 0.5 + 0.4;
    float t_pow5 = exp(5.0 * log(max(t_adjusted, 0.001)));
    float t_pow20 = exp(20.0 * log(max(t_adjusted, 0.001)));
    float3 warm = float3(t_half, t_pow5 * 0.6, t_pow20 * 0.3) * t_factor;
    warm = lerp(warm, float3(temp, 0.0, 0.0), saturate(1.0 - pow(max(temp, 0.0), 0.3)));
    float3 cool = warm.zyx;
    return lerp(warm, cool, blend) * 1.2;
}

float3 BB_BbBend(float3 ro, float3 rd, float3 p, float rs)
{
    float3 r = ro - p;
    float r2 = dot(r, r);
    float r1 = rsqrt(r2);
    float3 L = cross(r, rd);
    return -1.5 * rs * BB_BB_LENSING * (r * dot(L, L)) * (r1 / (r2 * r2));
}

bool BB_BbHitDisk(float3 oro, float3 ro, float3 rd, float iTime, out float4 colAlpha)
{
    colAlpha = float4(0.0, 0.0, 0.0, 0.0);
    float s1 = oro.y;
    float s2 = ro.y;
    if (s1 * s2 >= 0.0) return false;
    float t = s1 / (s1 - s2);
    if (t < 0.0 || t > 1.0) return false;
    float3 p = lerp(oro, ro, t);

    float d1 = length(p - BB_BB_BH1);
    float d2 = length(p - BB_BB_BH2);
    if (d1 < BB_BB_RS1 * 3.0 || d2 < BB_BB_RS2 * 3.0) return false;

    float potential = BB_BbRoche(p);
    if (potential < BB_BB_POT_INNER || potential > BB_BB_POT_OUTER) return false;

    float temp = (potential - BB_BB_POT_OUTER) / (BB_BB_POT_INNER - BB_BB_POT_OUTER);
    temp = pow(max(temp, 0.0), 0.6);

    float3 L1 = lerp(BB_BB_BH1, BB_BB_BH2, BB_BB_RS1 / (BB_BB_RS1 + BB_BB_RS2));
    float distToL1 = length(p.xz - L1.xz);
    temp = min(temp + exp(-distToL1 * 0.08) * 0.4, 1.0);

    float blend = d1 / (d1 + d2);
    float3 cm = (BB_BB_BH1 * BB_BB_RS1 + BB_BB_BH2 * BB_BB_RS2) / (BB_BB_RS1 + BB_BB_RS2);
    float2 relCM = p.xz - cm.xz;
    float angle = atan2(relCM.y, relCM.x) + potential * 20.0;

    float3 toBH1 = normalize(float3(p.x - BB_BB_BH1.x, 0.0, p.z - BB_BB_BH1.z));
    float3 toBH2 = normalize(float3(p.x - BB_BB_BH2.x, 0.0, p.z - BB_BB_BH2.z));
    float3 toNearest = normalize(lerp(toBH1, toBH2, blend));
    float3 tangent = normalize(float3(-toNearest.z, 0.0, toNearest.x));
    float3 toL1 = normalize(float3(L1.x - p.x, 0.0, L1.z - p.z));
    float streamFactor = exp(-distToL1 * 0.05);
    tangent = normalize(lerp(tangent, toL1, streamFactor * 0.5));

    float dop = dot(tangent, rd);
    float3 diskCol = BB_BbDiskColor(temp, angle, dop, blend, iTime);
    colAlpha = float4(diskCol, BB_BB_DISK_OPACITY * (0.5 + 0.5 * temp));
    return true;
}

float3 BB_BbTrace(float3 ro, float3 rd, float iTime, float time, int maxSteps)
{
    float3 acc = float3(0.0, 0.0, 0.0);
    float accA = 0.0;
    [loop]
    for (int i = 0; i < 300; i++)
    {
        if (i >= maxSteps) break;
        float r1 = length(ro - BB_BB_BH1);
        float r2 = length(ro - BB_BB_BH2);
        if (r1 < BB_BB_RS1 || r2 < BB_BB_RS2) return acc;
        if (r1 > BB_BB_ESCAPE && r2 > BB_BB_ESCAPE)
            return acc + (1.0 - accA) * BB_BbSkybox(rd, time);

        float3 oro = ro;
        float h = clamp(min(r1 * BB_BB_INV6RS1, r2 * BB_BB_INV6RS2), 1.0, 16.0);
        float3 a = BB_BbBend(ro, rd, BB_BB_BH1, BB_BB_RS1) + BB_BbBend(ro, rd, BB_BB_BH2, BB_BB_RS2);
        rd = normalize(rd + a * h);
        ro += rd * h;

        float4 hit;
        if (BB_BbHitDisk(oro, ro, rd, iTime, hit))
        {
            float alpha = hit.a * (1.0 - accA);
            acc += hit.rgb * alpha;
            accA += alpha;
            if (accA > 0.99) return acc;
        }
    }
    return acc + (1.0 - accA) * BB_BbSkybox(rd, time);
}

float3 BB_BbTanh(float3 x)
{
    float3 e = exp(2.0 * clamp(x, -10.0, 10.0));
    return (e - 1.0) / (e + 1.0);
}

// =============================================================================
// Starline entry point
// =============================================================================
float3 BB_EvaluateSky(float3 direction, float time)
{
    float speedMult  = BB_Param(0);         // Speed
    float brightness = BB_Param(1);         // Brightness
    int   maxSteps   = (int)BB_Param(2);    // Quality (ray steps, 100 = original)

    float iTime = fmod(time * speedMult, 3600.0);

    // camera orbit exactly as in the original (mouse at rest)
    float rotX = iTime * 0.2;
    float rotY = BB_BB_PI * 0.5;
    float3 camO = float3(cos(rotX), cos(rotY) + 0.3, sin(rotX));
    float3 camD = normalize(-camO);
    float3 camR = normalize(cross(camD, float3(0.0, 1.0, 0.0)));
    float3 camU = cross(camR, camD);

    // Starline: Z up, +X forward -> camera right / up / forward
    float3 rd = normalize(-direction.y * camR + direction.z * camU + direction.x * camD);
    float3 ro = float3(2.5, 0.0, 0.0) + camO * BB_BB_CAM_DIST;

    float3 col = BB_BbTanh(BB_BbTrace(ro, rd, iTime, time, maxSteps) * 1.5);
    // The original outputs display (sRGB) colors; Starline wants linear RGB
    return pow(saturate(col), 2.2) * brightness;
}
