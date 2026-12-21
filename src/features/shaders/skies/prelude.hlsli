// Shared by every shader sky in this folder. From amphs (sky_prelude.hlsli + the amphs_skies.hlsl head), DX9 form:
// ps_3_0, no cbuffers. Each sky exposes  float3 <PREFIX>_EvaluateSky(float3 direction, float time), z up, linear out.
// Param() = the packs' 0..1 sliders, 0.5 = the original look, baked in so fxc folds it.
#define Param(i) 0.5
static const float4 Frame     = float4(1024.0, 1024.0, 1.0 / 1024.0, 0.0);
static const float4 Primary   = float4(0.25, 0.45, 1.0, 1.0);
static const float4 Secondary = float4(1.0, 0.35, 0.75, 1.0);
float3 Palette(float x) { return lerp(Primary.rgb, Secondary.rgb, saturate(x)); }
float PackSlider(int slot, float mn, float df, float mx) { return df; }

// Hash continuo o bastante pra celulas inteiras ate ~1e5.
float Hash3(float3 p)
{
    p = frac(p * float3(0.1031, 0.1030, 0.0973));
    p += dot(p, p.yzx + 33.33);
    return frac((p.x + p.y) * p.z);
}

// Value noise 3D suave, [0, 1].
float Noise3(float3 p)
{
    float3 i = floor(p);
    float3 f = frac(p);
    float3 u = f * f * (3.0 - 2.0 * f);
    float a = Hash3(i);
    float b = Hash3(i + float3(1.0, 0.0, 0.0));
    float c = Hash3(i + float3(0.0, 1.0, 0.0));
    float d = Hash3(i + float3(1.0, 1.0, 0.0));
    float e = Hash3(i + float3(0.0, 0.0, 1.0));
    float g = Hash3(i + float3(1.0, 0.0, 1.0));
    float h = Hash3(i + float3(0.0, 1.0, 1.0));
    float k = Hash3(i + float3(1.0, 1.0, 1.0));
    return lerp(lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y),
                lerp(lerp(e, g, u.x), lerp(h, k, u.x), u.y), u.z);
}

// 5 oitavas normalizadas, [0, 1] (media ~0.5).
float Fbm3(float3 p)
{
    float v = 0.0, a = 0.5, n = 0.0;
    [unroll] for (int k = 0; k < 5; ++k)
    {
        v += a * Noise3(p);
        n += a;
        p = p * 2.03 + float3(17.1, 9.2, 4.7);
        a *= 0.5;
    }
    return v / n;
}

// Uma camada de estrelas: no maximo 1 estrela por celula de uma grade 3D
// cortando a esfera. A estrela so existe se o ponto dela na esfera ficar no
// miolo da propria celula (margem >= 3 raios), entao nunca e' cortada pela
// borda da celula e emenda sozinha entre as faces do cubemap.
float3 amphs_star_layer(float3 d, float cells, float density, float size_px, float bright, float time, bool fine)
{
    float3 p = d * cells;
    float3 c = floor(p);
    float h = Hash3(c);
    [branch] if (h > density) return 0.0;
    float h2 = Hash3(c + 17.31);
    float h3 = Hash3(c + 41.70);
    float h4 = Hash3(c + 73.13);
    float3 q = normalize(c + float3(h2, h3, h4) * 0.6 + 0.2) * cells;

    // Raio angular: `size_px` pixels da resolucao de detalhe (Frame.y por 90 graus).
    float px_ang = 1.5707963 / max(Frame.y, 64.0);
    float r = size_px * px_ang * (0.55 + 0.9 * h2);
    float energy = 1.0;
    if (fine)
    {
        // Estrela menor que ~1 px vira 1 px mais fraca (mesma energia): sem cintilar ao girar.
        float rmin = px_ang * 0.85;
        if (r < rmin) { energy = (r * r) / (rmin * rmin); r = rmin; }
    }
    float m = min(0.45, 3.0 * r * cells);
    float3 fq = q - c;
    if (any(fq < m) || any(fq > 1.0 - m)) return 0.0;

    float3 dir = q / cells;
    float3 dv = d - dir;
    float core = exp(-dot(dv, dv) / (r * r));
    float tw = 0.72 + 0.28 * sin(time * (1.1 + h3 * 3.3) + h4 * 6.2831853);
    float3 tint = lerp(float3(1.0, 0.80, 0.62), float3(0.72, 0.84, 1.0), h4);
    tint = lerp(float3(1.0, 1.0, 1.0), tint, 0.65);
    float mag = 0.12 + 2.6 * pow(h3, 5.0);
    return tint * (core * mag * tw * bright * energy);
}

float3 amphs_stars(float3 d, float amount, float time, bool fine)
{
    amount = saturate(amount);
    if (amount <= 0.0) return 0.0;
    float3 s = 0.0;
    s += amphs_star_layer(d,  90.0, 0.30 * amount + 0.05, 1.25, 1.00, time, fine);
    s += amphs_star_layer(d, 230.0, 0.45 * amount,        0.95, 0.45, time, fine);
    s += amphs_star_layer(d, 560.0, 0.40 * amount,        0.75, 0.18, time, fine);
    return s * (0.5 + amount);
}

float3 SkyStars(float3 direction, float amount, float time)
{
    return amphs_stars(normalize(direction), amount, time, false);
}

// Igual, filtrando as estrelas pequenas (nunca menores que ~1 px de detalhe).
float3 SkyStarsFine(float3 direction, float amount, float time)
{
    return amphs_stars(normalize(direction), amount, time, true);
}

// ---- the amphs skies head: glsl names + the panorama projection of their bake
#define vec2 float2
#define vec3 float3
#define vec4 float4
#define ivec2 int2
#define ivec3 int3
#define ivec4 int4
#define bvec2 bool2
#define bvec3 bool3
#define mat2 float2x2
#define mat3 float3x3
#define mat4 float4x4
#define fract frac
#define mix lerp
#define mod(x,y) ((x)-(y)*floor((x)/(y)))
#define inversesqrt rsqrt
#define TAU 6.28318530718
#define PI  3.14159265359

// "Uniforms" do skyrender, preenchidos por SR_Begin a cada pixel.
static float  iTime       = 0.0;
static float  iLoop       = 0.0;
static float3 iResolution = float3(4096.0, 2048.0, 1.0);
static float  iFrameCount = 120.0;
static float  iFrame      = 0.0;
static float4 iMouse      = float4(0.0, 0.0, 0.0, 0.0);

// Mesma projecao do skyrender.cpp (u -> longitude, v -> latitude, Z-up).
float3 skyDir(float2 uv)
{
    float lon = (uv.x * 2.0 - 1.0) * PI;
    float lat = (0.5 - uv.y) * PI;
    float cl = cos(lat);
    return float3(cl * cos(lon), cl * sin(lon), sin(lat));
}

float3 skyDirFrag(float2 fragCoord)
{
    return skyDir(float2(fragCoord.x / iResolution.x, 1.0 - fragCoord.y / iResolution.y));
}

// Direcao -> fragCoord do bake (inversa exata do skyDirFrag).
float2 SR_Begin(float3 d, float time, float cycle)
{
    float c = max(cycle, 0.05);
    iTime = time;
    iLoop = frac(time / c);
    iFrame = floor(iLoop * iFrameCount);
    float res = clamp(Frame.y * 2.0, 1024.0, 4096.0);
    iResolution = float3(res * 2.0, res, 1.0);
    float u = atan2(d.y, d.x) / TAU + 0.5;
    float v = 0.5 - asin(clamp(d.z, -1.0, 1.0)) / PI;
    return float2(u * iResolution.x, (1.0 - v) * iResolution.y);
}

// Slider 0..1 com 0.5 = valor original.
float SR_Slider(int slot, float mn, float df, float mx)
{
    float s = saturate(Param(slot));
    return (s < 0.5) ? lerp(mn, df, s * 2.0) : lerp(df, mx, (s - 0.5) * 2.0);
}
