// =============================================================================
// [1] Cinematic Black Hole  (from cinematic_blackhole.hlsl)
// =============================================================================
float CBH_Param(int i)
{
    if (i == 0) return PackSlider(1, 0.2, 1.0, 4.0); // Disk Brightness
    if (i == 1) return PackSlider(2, 0.1, 1.0, 3.0); // Plasma Spin Speed
    if (i == 2) return PackSlider(3, 0.1, 1.0, 2.5); // Lensing Power
    if (i == 3) return PackSlider(4, 0.2, 1.0, 3.0); // Photon Ring Glow
    return 0.0;
}

// =============================================================================
// Cinematic Black Hole Sky Shader für Starline
// Portiert von GLSL nach HLSL (Direction-basierte Himmelskuppel)
// =============================================================================

float CBH_hash21(float2 p)
{
    p = frac(p * float2(123.34, 345.45));
    p += dot(p, p + 34.345);
    return frac(p.x * p.y);
}

// -----------------------------------------------------------------------------
// Prozedurales Sternenfeld (Drei Dichteschichten)
// -----------------------------------------------------------------------------
float3 CBH_RenderStars(float2 uv)
{
    float3 col = float3(0.0, 0.0, 0.0);

    // 1. Kleine Sterne
    float2 p = uv * 85.0;
    float2 id = floor(p);
    float2 gv = frac(p) - 0.5;
    float h = CBH_hash21(id);
    float mask = step(0.965, h);
    float2 offset = float2(CBH_hash21(id + 17.13), CBH_hash21(id + 51.71)) - 0.5;
    float d = length(gv - offset * 0.65);
    float star = smoothstep(0.055, 0.0, d) * mask;
    star *= lerp(0.35, 1.25, frac(h * 71.37));
    col += float3(1.0, 0.88, 0.68) * star;

    // 2. Distante schwache Sterne
    p = uv * 170.0;
    id = floor(p);
    gv = frac(p) - 0.5;
    h = CBH_hash21(id + 91.7);
    mask = step(0.985, h);
    offset = float2(CBH_hash21(id + 13.7), CBH_hash21(id + 73.1)) - 0.5;
    d = length(gv - offset * 0.7);
    star = smoothstep(0.025, 0.0, d) * mask;
    col += float3(0.65, 0.75, 0.85) * star;

    // 3. Helle Vordergrundsterne
    p = uv * 32.0;
    id = floor(p);
    gv = frac(p) - 0.5;
    h = CBH_hash21(id + 123.0);
    mask = step(0.985, h);
    offset = float2(CBH_hash21(id + 3.1), CBH_hash21(id + 8.4)) - 0.5;
    d = length(gv - offset * 0.5);
    star = smoothstep(0.10, 0.0, d) * mask;
    col += float3(1.0, 0.92, 0.75) * star * 3.8;

    return col;
}

// -----------------------------------------------------------------------------
// Gravitationslinse (Verzerrung um das Zentrum)
// -----------------------------------------------------------------------------
float2 CBH_BlackHoleDistort(float2 uv, float lensingPower)
{
    float2 p = uv * 2.0;
    float r = length(p);

    float influence = (1.0 - smoothstep(0.18, 1.8, r)) * lensingPower;
    float angle = atan2(p.y, p.x);
    angle -= influence * 2.2;

    p = float2(cos(angle), sin(angle)) * r;
    float2 d = p * 5.0;
    float factor = 2.0 / max(length(d) - 1.0, 0.05);

    return lerp(uv, p * 1.25, saturate(factor * 0.5));
}

// -----------------------------------------------------------------------------
// Rotierende Akkretionsscheibe
// -----------------------------------------------------------------------------
float CBH_RotatingAccretionDisk(float2 uv, float radius, float t)
{
    float r = length(uv);

    float flowX = uv.x;
    float swirl = uv.y * uv.y * 4.0;
    float wave = sin(uv.x * 18.0 - t * 99.0);
    flowX += swirl * wave * 0.055;

    float diskWidth = 0.020 + r * 0.030;
    float disk = exp(-pow(abs(uv.y) / max(diskWidth, 1e-4), 2.0));

    float range = 1.0 - smoothstep(radius * 0.7, radius * 4.5, abs(flowX));
    disk *= range;

    float plasma = sin(flowX * 32.0 - t * 3.0 + uv.y * 18.0);
    plasma = 0.5 + 0.5 * plasma;

    float inner = exp(-abs(r - radius) * 25.0);
    disk *= (0.30 + plasma * 1.15);
    disk += inner * 1.5;

    return disk;
}

// -----------------------------------------------------------------------------
// Spiralförmiges Plasma-Glühen
// -----------------------------------------------------------------------------
float CBH_SpiralGlow(float2 uv, float radius, float t)
{
    float r = length(uv);
    float angle = atan2(uv.y, uv.x);

    float spiral = angle * 3.5 + r * 55.0 - t * 9.3;
    float s = 0.5 + 0.5 * sin(spiral);

    float radial = exp(-abs(r - radius * 0.45) * 8.0);
    float vertical = exp(-abs(uv.y) * 7.0);

    return s * radial * vertical;
}

// =============================================================================
// Einstiegspunkt für Starline
// =============================================================================
float3 CBH_EvaluateSky(float3 direction, float time)
{
    float diskBright   = CBH_Param(0);
    float speedMult    = CBH_Param(1);
    float lensingPower = CBH_Param(2);
    float ringGlowMult = CBH_Param(3);

    float t = time * speedMult;

    // Horizontale Platzierung des Zentrums (+X-Richtung)
    // direction.z zeigt in Starline nach oben (Himmelshöhe)
    float3 center = float3(1.0, 0.0, 0.0);
    float cosA = dot(direction, center);

    // Wenn der Strahl vom Schwarzen Loch abgewandt ist, rendern wir den Hintergrund
    if (cosA <= 0.05)
    {
        return SkyStarsFine(direction, 0.5, time);
    }

    // Tangentiale Planarprojektion um das Zentrum
    float2 uv = float2(direction.y, direction.z) / (cosA * 1.25);
    uv.y += 0.05;

    float r = length(uv);
    float radius = 0.215;

    // 1. Gravitationslinsen-Verzerrung
    float2 starUV = CBH_BlackHoleDistort(uv, lensingPower);
    starUV += t * 0.02;

    // 2. Kosmischer Hintergrund
    float3 col = float3(0.005, 0.004, 0.006);

    // Prozedurale Nebelstrukturen
    float neb1 = exp(-length((starUV - float2(-0.22, 0.12)) * float2(1.1, 0.65)) * 2.5);
    float neb2 = exp(-length((starUV - float2(0.22, 0.05)) * float2(1.0, 0.75)) * 2.8);
    float neb3 = exp(-length((starUV - float2(0.0, -0.25)) * float2(1.4, 0.6)) * 3.0);

    col += float3(0.14, 0.025, 0.012) * neb1 * 5.0;
    col += float3(0.015, 0.055, 0.025) * neb2 * 5.0;
    col += float3(0.055, 0.012, 0.035) * neb3 * 5.0;

    // Sterne im Hintergrund einmischen
    col += CBH_RenderStars(starUV);

    // 3. Akkretionsscheibe
    float disk = CBH_RotatingAccretionDisk(uv, radius, t);
    float3 diskColor = lerp(float3(1.0, 0.08, 0.015), float3(1.0, 0.78, 0.30), saturate(disk * 0.55));
    col += diskColor * disk * (0.75 * diskBright);

    // 4. Spiralplasma
    float spiral = CBH_SpiralGlow(uv, radius, t);
    col += float3(1.0, 0.16, 0.025) * spiral * (1.15 * diskBright);

    // 5. Horizontales Scheibenglühen
    float diskGlow = exp(-abs(uv.y) * 28.0) * exp(-abs(uv.x) * 5.0);
    col += float3(1.0, 0.13, 0.02) * diskGlow * (2.55 * diskBright);

    // 6. Photonenring (Hauptring)
    float ringDist = abs(r - radius);
    float ring = 1.0 - smoothstep(0.0015, 0.019, ringDist);
    float hot = exp(-abs(uv.y) * 11.0);
    float3 ringColor = lerp(float3(1.0, 0.28, 0.06), float3(1.0, 0.95, 0.78), hot);
    col += ringColor * ring * (3.0 * ringGlowMult);

    // Ringglühen
    float ringGlow = exp(-ringDist * 45.0);
    col += float3(1.0, 0.20, 0.035) * ringGlow * (5.65 * ringGlowMult);

    // 7. Zweiter innerer Photonenring
    float ringDist2 = abs(r - radius * 0.91);
    float ring2 = 1.0 - smoothstep(0.0015, 0.005, ringDist2);
    float hot2 = exp(-abs(uv.y) * 8.0);
    float3 ringColor2 = lerp(float3(1.0, 0.28, 0.06), float3(1.0, 0.95, 0.78), hot2);
    col += ringColor2 * ring2 * (3.0 * ringGlowMult);

    // 8. Horizontaler Lichtstreif
    float beam = exp(-abs(uv.y) * 55.0) * (1.0 - smoothstep(0.025, 0.45, abs(uv.x)));
    col += float3(1.0, 0.72, 0.32) * beam * 5.3;

    float streak = exp(-abs(uv.y) * 28.0) * exp(-abs(uv.x) * 5.5);
    col += float3(1.0, 0.18, 0.025) * streak * 1.35;

    // 9. Äußeres Halo & Globales Leuchten
    float hole = saturate(1.0 - smoothstep(radius - 0.004, radius + 0.003, r));
    float halo = exp(-abs(r - radius) * 95.0) * hole;
    col += float3(1.0, 0.22, 0.045) * halo * 0.55;

    float glow = (1.0 / (1.0 + r * r * 160.0)) * (1.0 - hole);
    col += float3(1.0, 0.16, 0.025) * glow * (2.55 * ringGlowMult);

    // 10. Ereignishorizont (Schwarzer Kern)
    col = lerp(col, float3(0.0002, 0.0002, 0.0002), hole);

    // 11. Reinhard-Tonemapping
    col = col / (1.0 + col);
    col = pow(max(col, 0.0), 0.90);

    // Weiches Ausblenden an den Rändern des Gesichtsfelds in die Starline-Sterne
    float edgeMask = smoothstep(0.05, 0.35, cosA);
    float3 nativeStars = SkyStarsFine(direction, 0.6, time);

    return lerp(nativeStars, col, edgeMask);
}
