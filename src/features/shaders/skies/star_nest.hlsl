// =============================================================================
// [2] Star Nest  (from star_nest.hlsl)
// =============================================================================
float SN_Param(int i)
{
    if (i == 0) return PackSlider(1, 0.0, 1.0, 3.0); // Flight Speed
    if (i == 1) return PackSlider(2, 0.2, 1.2, 4.0); // Nebula Brightness
    if (i == 2) return PackSlider(3, 0.45, 0.53, 0.6); // Fractal Shape
    if (i == 3) return PackSlider(4, 0.0, 0.85, 1.5); // Color Saturation
    return 0.0;
}

// =============================================================================
// Star Nest Sky Shader für Starline
// Original von Pablo Román Andrioli (MIT License)
// Portiert von GLSL nach HLSL (Vollsphärische Auswertung)
// =============================================================================

#define SN_ITERATIONS 15
#define SN_VOLSTEPS 18
#define SN_STEPSIZE 0.1
#define SN_TILE 0.850
#define SN_DARKMATTER 0.300
#define SN_DISTFADING 0.730

float3 SN_EvaluateSky(float3 direction, float time)
{
    // Slider-Parameter aus JSON
    float speedMult  = SN_Param(0);
    float brightMult = SN_Param(1);
    float forma      = SN_Param(2);
    float satLevel   = SN_Param(3);

    // Zeit für Flug durch das Fraktal
    float t = time * 0.010 * speedMult + 0.25;

    // In Starline ist direction bereits der normalisierte 3D-Strahl (Z ist oben)
    float3 dir = normalize(direction);

    // Kamera-Ursprung wandert durch den Raum
    float3 fromPos = float3(1.0, 0.5, 0.5) + float3(t * 2.0, t, -2.0);

    float s = 0.1;
    float fade = 1.0;
    float3 v = float3(0.0, 0.0, 0.0);
    float baseBrightness = 0.0015 * brightMult;

    // Volumetrisches Raymarching durch das fraktale Gitter
    [loop]
    for (int r = 0; r < SN_VOLSTEPS; r++)
    {
        float3 p = fromPos + s * dir * 0.5;

        // Fraktale Spiegelfaltung (Tiling Fold)
        // HLSL fmod kann negativ sein, daher abs(SN_TILE - fmod)
        p = abs(float3(SN_TILE, SN_TILE, SN_TILE) - fmod(abs(p), float3(SN_TILE * 2.0, SN_TILE * 2.0, SN_TILE * 2.0)));

        float pa = 0.0;
        float a = 0.0;

        [loop]
        for (int i = 0; i < SN_ITERATIONS; i++)
        {
            // Die Kernformel: Invertierte Kugelspiegelung
            p = abs(p) / max(dot(p, p), 1e-4) - forma;
            a += abs(length(p) - pa);
            pa = length(p);
        }

        // Dunkle Materie / Nebelblockade
        float dm = max(0.0, SN_DARKMATTER - a * a * 0.001);
        a *= a * a; // Kontrast verstärken

        if (r > 6)
        {
            fade *= (1.0 - dm);
        }

        v += fade;
        // Färbung basierend auf Distanz & Tiefe
        v += float3(s, s * s, s * s * s * s) * (a * baseBrightness * fade);

        fade *= SN_DISTFADING;
        s += SN_STEPSIZE;
    }

    // Sättigung anpassen
    float3 col = lerp(float3(length(v), length(v), length(v)), v, satLevel);

    // Grundhelligkeit skalieren (Original: v * 0.01)
    return saturate(col * 0.01);
}
