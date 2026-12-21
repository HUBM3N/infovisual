// =============================================================================
// [0] Protean Clouds  (from protean_clouds.hlsl)
// =============================================================================
float PC_Param(int i)
{
    if (i == 0) return PackSlider(1, 0.0, 1.0, 3.0); // Flight Speed
    if (i == 1) return PackSlider(2, -1.0, 0.0, 1.0); // Cloud Thickness
    if (i == 2) return PackSlider(3, 0.2, 1.0, 4.0); // Brightness
    if (i == 3) return PackSlider(4, 30.0, 70.0, 130.0); // Quality (Steps)
    return 0.0;
}

// =============================================================================
// Protean Clouds - Sky Shader for Starline
// Original "Protean clouds" by nimitz (@stormoid) - https://www.shadertoy.com/view/3l23Rh
// License: CC BY-NC-SA 3.0
// Ported from GLSL to HLSL (direction-based sky dome, Z up)
// =============================================================================

// GLSL "p = p * m3" with column-major mat3 == HLSL "mul(PC_PC_M3, p)" with the same numbers
static const float3x3 PC_PC_M3 = float3x3( 0.33338,  0.56034, -0.71817,
                                       -0.87887,  0.32651, -0.15323,
                                        0.15162,  0.69596,  0.61339) * 1.93;

// GLSL "v *= mat2(c, s, -s, c)"
float2 PC_PcRot(float2 v, float a)
{
    float c = cos(a), s = sin(a);
    return float2(v.x * c + v.y * s, -v.x * s + v.y * c);
}

float PC_PcMag2(float2 p) { return dot(p, p); }

float PC_PcLinstep(float mn, float mx, float x) { return saturate((x - mn) / (mx - mn)); }

float2 PC_PcDisp(float t) { return float2(sin(t * 0.22), cos(t * 0.175)) * 2.0; }

// Volume: x = density/distance, y = squared distance from the tunnel axis
float2 PC_PcMap(float3 p, float iTime, float prm1, float densityOffset)
{
    float3 p2 = p;
    p2.xy -= PC_PcDisp(p.z);
    p.xy = PC_PcRot(p.xy, sin(p.z + iTime) * (0.1 + prm1 * 0.05) + iTime * 0.09);
    float cl = PC_PcMag2(p2.xy);
    float d = 0.0;
    p *= 0.61;
    float z = 1.0;
    float trk = 1.0;
    float dspAmp = 0.1 + prm1 * 0.2;

    [unroll]
    for (int i = 0; i < 5; i++)
    {
        p += sin(p.zxy * 0.75 * trk + iTime * trk * 0.8) * dspAmp;
        d -= abs(dot(cos(p), sin(p.yzx)) * z);
        z *= 0.57;
        trk *= 1.4;
        p = mul(PC_PC_M3, p);
    }
    d = abs(d + prm1 * 3.0) + prm1 * 0.3 - 2.5 + densityOffset;
    return float2(d + cl * 0.2 + 0.25, cl);
}

float4 PC_PcRender(float3 ro, float3 rd, float time, float iTime, float prm1, float densityOffset, int maxSteps)
{
    float4 rez = float4(0.0, 0.0, 0.0, 0.0);
    float t = 1.5;
    float fogT = 0.0;

    [loop]
    for (int i = 0; i < 130; i++)
    {
        if (i >= maxSteps || rez.a > 0.99) break;

        float3 pos = ro + t * rd;
        float2 mpv = PC_PcMap(pos, iTime, prm1, densityOffset);
        float den = saturate(mpv.x - 0.3) * 1.12;
        float dn = clamp(mpv.x + 2.0, 0.0, 3.0);

        float4 col = float4(0.0, 0.0, 0.0, 0.0);
        [branch]
        if (mpv.x > 0.6)
        {
            col = float4(sin(float3(5.0, 0.4, 0.2) + mpv.y * 0.1 + sin(pos.z * 0.4) * 0.5 + 1.8) * 0.5 + 0.5, 0.08);
            col *= den * den * den;
            col.rgb *= PC_PcLinstep(4.0, -2.5, mpv.x) * 2.3;
            float dif = clamp((den - PC_PcMap(pos + 0.8, iTime, prm1, densityOffset).x) / 9.0, 0.001, 1.0);
            dif += clamp((den - PC_PcMap(pos + 0.35, iTime, prm1, densityOffset).x) / 2.5, 0.001, 1.0);
            col.rgb *= den * (float3(0.005, 0.045, 0.075) + 1.5 * float3(0.033, 0.07, 0.03) * dif);
        }

        float fogC = exp(t * 0.2 - 2.2);
        col += float4(0.06, 0.11, 0.11, 0.1) * saturate(fogC - fogT);
        fogT = fogC;
        rez = rez + col * (1.0 - rez.a);
        t += clamp(0.5 - dn * dn * 0.05, 0.09, 0.3);
    }
    return saturate(rez);
}

float PC_PcGetSat(float3 c)
{
    float mi = min(min(c.x, c.y), c.z);
    float ma = max(max(c.x, c.y), c.z);
    return (ma - mi) / (ma + 1e-7);
}

// Saturation-preserving color blend (from nimitz' "Will it blend")
float3 PC_PcILerp(float3 a, float3 b, float x)
{
    float3 ic = lerp(a, b, x) + float3(1e-6, 0.0, 0.0);
    float sd = abs(PC_PcGetSat(ic) - lerp(PC_PcGetSat(a), PC_PcGetSat(b), x));
    float3 dir = normalize(float3(2.0 * ic.x - ic.y - ic.z, 2.0 * ic.y - ic.x - ic.z, 2.0 * ic.z - ic.y - ic.x));
    float lgt = dot(float3(1.0, 1.0, 1.0), ic);
    float ff = dot(dir, normalize(ic));
    ic += 1.5 * dir * sd * ff * lgt;
    return saturate(ic);
}

// =============================================================================
// Starline entry point
// =============================================================================
float3 PC_EvaluateSky(float3 direction, float time)
{
    float speedMult     = PC_Param(0);         // Flight Speed
    float densityOffset = PC_Param(1);         // Cloud Thickness (positive = thicker)
    float brightness    = PC_Param(2);         // Brightness
    int   maxSteps      = (int)PC_Param(3);    // Quality (march steps)

    // Wrap time once per hour so the numbers stay precise during long sessions
    float iTime = fmod(time * speedMult, 3600.0);
    float flyTime = iTime * 3.0;

    // --- Camera of the original shader (flying forward along +Z through the tunnel) ---
    float3 ro = float3(0.0, 0.0, flyTime);
    ro += float3(sin(iTime) * 0.5, 0.0, 0.0);
    float dspAmp = 0.85;
    ro.xy += PC_PcDisp(ro.z) * dspAmp;
    float tgtDst = 3.5;

    float3 target   = normalize(ro - float3(PC_PcDisp(flyTime + tgtDst) * dspAmp, flyTime + tgtDst));
    float3 rightdir = normalize(cross(target, float3(0.0, 1.0, 0.0)));
    float3 updir    = normalize(cross(rightdir, target));
    rightdir        = normalize(cross(updir, target));

    // --- Map the Starline sky direction (Z up, +X forward) onto that camera ---
    // Smooth over the whole sphere, so there are no seams between cube faces.
    float a = -direction.y;   // right
    float b =  direction.z;   // up
    float f =  direction.x;   // forward
    float3 rd = normalize(a * rightdir + b * updir - f * target);
    rd.xy = PC_PcRot(rd.xy, -PC_PcDisp(flyTime + 3.5).x * 0.2);

    float prm1 = smoothstep(-0.4, 0.4, sin(iTime * 0.3));
    float4 scn = PC_PcRender(ro, rd, flyTime, iTime, prm1, densityOffset, maxSteps);

    float3 col = scn.rgb;
    col = PC_PcILerp(col.bgr, col.rgb, clamp(1.0 - prm1, 0.05, 1.0));
    col = pow(max(col, 0.0), float3(0.55, 0.65, 0.6)) * float3(1.0, 0.97, 0.9);

    // The original outputs display (sRGB) colors; Starline wants linear RGB
    return pow(max(col, 0.0), 2.2) * brightness;
}
