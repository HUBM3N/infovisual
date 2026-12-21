// =============================================================================
// [2] Light Tunnel  (from light_tunnel.hlsl)
// =============================================================================
float LT_Param(int i)
{
    if (i == 0) return PackSlider(1, 0.0, 1.0, 3.0); // Flight Speed
    if (i == 1) return PackSlider(2, 0.2, 1.0, 4.0); // Brightness
    if (i == 2) return PackSlider(3, 0.0, 1.0, 3.0); // Light Glow
    if (i == 3) return PackSlider(4, 32.0, 80.0, 128.0); // Quality (Steps)
    return 0.0;
}

// =============================================================================
// Light Tunnel - Sky Shader for Starline
// Original: compact "tunnel with a wandering light" Shadertoy one-liner
// Ported from GLSL to HLSL (direction-based sky dome, Z up)
// Changes: letterbox bars removed, steps / glow adjustable.
// =============================================================================

float3 LT_LtTanh(float3 x)
{
    float3 e = exp(2.0 * clamp(x, -10.0, 10.0));
    return (e - 1.0) / (e + 1.0);
}

// =============================================================================
// Starline entry point
// =============================================================================
float3 LT_EvaluateSky(float3 direction, float time)
{
    float speedMult  = LT_Param(0);         // Flight Speed
    float brightness = LT_Param(1);         // Brightness
    float lightGlow  = LT_Param(2);         // Light Glow
    int   steps      = (int)LT_Param(3);    // Quality (march steps)

    float t = fmod(time * speedMult, 3600.0);

    // Original: rays go along +Z through the tunnel. Starline: Z up, +X forward.
    float3 rd = normalize(float3(-direction.y, direction.z, direction.x));
    float lenU = max(length(rd.xy), 0.02);   // stands in for length(uv) of the original

    float3 lightPos = float3(sin(sin(t * 0.2) + t * 0.4) * 6.0,
                             1.0 + sin(sin(t * 0.5) + t * 0.2) * 4.0,
                             32.0 + t * 4.0 + cos(t * 0.3) * 8.0);

    float d = 0.0, e = 1.0, s = 0.0;
    float3 o = float3(0.0, 0.0, 0.0);
    float glowSum = 0.0;
    float3 p;

    [loop]
    for (int i = 0; i < 128; i++)
    {
        if (i >= steps) break;

        p = float3(rd.xy * d, d * rd.z + t * 4.0);
        // GLSL "p.xy *= mat2(cos(.01*p.z + vec4(0,33,11,0)))"
        float4 cs = cos(0.01 * p.z + float4(0.0, 33.0, 11.0, 0.0));
        p.xy = float2(p.x * cs.x + p.y * cs.y, p.x * cs.z + p.y * cs.w);
        e = max(length(p - lightPos) - 0.1, 0.001);

        [loop]
        for (s = 0.01; s < 2.0; s += s)
        {
            p.yz -= abs(dot(sin(0.6 * t + 0.3 * p / s), float3(s, s, s)));
            p.yz += abs(dot(sin(0.5 * t + 0.2 * p / s), float3(s, s, s) * 0.5));
        }

        p *= float3(0.25, 0.5, 1.0);
        s = min(0.001 + 0.5 * abs(e), 0.1 + 0.27 * abs(6.0 - length(p.xy)));
        d += s;
        glowSum += 2.0 / s;
        o += 10.0 * float3(6.0, 2.0, 1.0) / e * lightGlow;
    }
    // fewer steps -> scale up so the brightness stays similar
    float k = 128.0 / float(max(steps, 1));
    float3 col = LT_LtTanh((o + glowSum) * k / 5000.0 / lenU);

    // The original outputs display (sRGB) colors; Starline wants linear RGB
    return pow(saturate(col), 2.2) * brightness;
}
