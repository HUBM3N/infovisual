// Screen looks from amphs (postfx_ps_*.hlsl), DX9 form: light rays, kill effects, psychedelic, rain on the lens,
// night vision, thermal, crt. One ps_3_0 per LOOK, drawn by looks.cpp. SOURCE OF RECORD for fx_looks.h.
// Rebuild after ANY edit here:   python src/features/shaders/fx_looks_build.py
//
//   s0 = the frame so far, linear + clamp        c7 = w, h, 1/w, 1/h        c8..c11 = settings of the LOOK, named below
// LOOK 0..7 = kill effects (order = the menu's), then the K_ numbers.
#define K_RAYS    8
#define K_PSYCHE  9
#define K_RAIN    10
#define K_NVG     11
#define K_THERMAL 12
#define K_CRT     13

sampler2D s0 : register(s0);
float4 c7  : register(c7);
float4 c8  : register(c8);
float4 c9  : register(c9);
float4 c10 : register(c10);
float4 c11 : register(c11);

static const float TAU = 6.28318530718;
#define aspect (c7.x * c7.w)

float3 scene(float2 uv) { return tex2Dlod(s0, float4(uv, 0, 0)).rgb; }
float  luma(float3 c)   { return dot(c, float3(0.299, 0.587, 0.114)); }

// sine-free, stable at big ids
float hash12(float2 p)
{
    float3 p3 = frac(p.xyx * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}
float vnoise(float2 p)
{
    float2 i = floor(p), f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(hash12(i), hash12(i + float2(1, 0)), f.x),
                lerp(hash12(i + float2(0, 1)), hash12(i + float2(1, 1)), f.x), f.y);
}
// -0.5..0.5, size = block side in px
float grain(float2 px, float size, float time)
{
    return hash12(floor(px / max(size, 1.0)) + float2(frac(time * 0.731) * 101.0, frac(time * 0.457) * 97.0)) - 0.5;
}
float vignette_mask(float r, float radius, float softness) { return 1.0 - smoothstep(radius, radius + max(softness, 0.001), r); }

// ==== kill effects ===========================================================================
// c8 = progress 0..1, strength 0..1, elapsed s, seed    c9 = rgb, rainbow    c10.x = grey world
#if LOOK < 8
#define t (c8.x)
#define s (c8.y)
#define elapsed (c8.z)
#define seed (c8.w)
static const float k_corner = 0.10;

float fbm(float2 p)
{
    float v = 0.0, amp = 0.5;
    [unroll] for (int i = 0; i < 4; ++i) { v += amp * vnoise(p); p = p * 2.03 + 17.1; amp *= 0.5; }
    return v / 0.9375;
}
float3 hue(float h) { return lerp(1.0, saturate(abs(frac(h + float3(0.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0), 0.7); }
float2 centered(float2 uv) { return (uv - 0.5) * float2(aspect, 1.0); }

// distance to the nearest screen edge (rounded corners), screen height = 1
float edge_d(float2 uv)
{
    float2 q = abs(centered(uv)) - (0.5 * float2(aspect, 1.0) - k_corner);
    return max(k_corner - length(max(q, 0.0)) - min(max(q.x, q.y), 0.0), 0.0);
}
// edge -> centre, in uv
float2 inward(float2 uv)
{
    float2 c = centered(uv);
    float2 q = abs(c) - (0.5 * float2(aspect, 1.0) - k_corner);
    float2 n = (q.x > 0.0 && q.y > 0.0) ? normalize(max(q, 1e-5)) : (q.x > q.y ? float2(1.0, 0.0) : float2(0.0, 1.0));
    return -n * float2(c.x < 0.0 ? -1.0 : 1.0, c.y < 0.0 ? -1.0 : 1.0) / float2(aspect, 1.0);
}
// 0..1 around the frame, clockwise from top left
float perim01(float2 uv)
{
    float2 c = centered(uv);
    float hw = 0.5 * aspect, hh = 0.5, v;
    if (hh - abs(c.y) < hw - abs(c.x)) v = c.y < 0.0 ? c.x + hw : 2.0 * hw + 2.0 * hh + (hw - c.x);
    else                               v = c.x > 0.0 ? 2.0 * hw + (c.y + hh) : 4.0 * hw + 2.0 * hh + (hh - c.y);
    return v / (4.0 * (hw + hh));
}
// x = distance to edge e, y = coordinate along it. max() of the 4 = no seam in the corners
float2 edge_frame(float2 uv, int e)
{
    float2 c = centered(uv);
    float hw = 0.5 * aspect;
    return e == 0 ? float2(c.x + hw, c.y) : e == 1 ? float2(hw - c.x, -c.y) : e == 2 ? float2(c.y + 0.5, -c.x) : float2(0.5 - c.y, c.x);
}

float3 look(float2 uv, float2 px)
{
    float  d = edge_d(uv), along = perim01(uv);
    float2 inw = inward(uv);
    float3 tint = c9.w > 0.5 ? hue(frac(along + elapsed * 0.45 + seed)) : c9.rgb;
    float2 base = uv, off = 0.0, cdir = inw;   // sample point, its shift, direction of the colour split
    float  chroma = 0.0, darken = 1.0;
    float3 add = 0.0;

#if LOOK == 0      // pulse: three wave fronts coming in from the edges, bending the picture
    float env = smoothstep(0.0, 0.05, t) * (1.0 - smoothstep(0.45, 1.0, t)), push = 0.0;
    [unroll] for (int k = 0; k < 3; ++k) {
        float f = (t * 1.15 - k * 0.14) * 0.62;
        float x = (d - f) / (0.022 + 0.035 * max(f, 0.0));
        push += exp(-x * x) * step(0.0, f) * pow(saturate(1.0 - f / 0.62), 1.3) * (1.0 - 0.28 * k);
    }
    float fade = 1.0 - smoothstep(0.7, 1.0, t);
    off = inw * push * fade * 0.03 * s;
    chroma = push * fade * 0.006 * s;
    add = tint * (push * fade * 0.85 + exp(-d / 0.045) * env * 0.75) * s * 1.4;
#elif LOOK == 1    // shockwave: ring out of the crosshair, an echo behind it, a flash when it hits the edges
    float2 c = centered(uv);
    float dist = length(c);
    float2 dir = dist > 1e-5 ? (c / max(dist, 1e-5)) / float2(aspect, 1.0) : 0.0;
    float fade = pow(1.0 - t, 0.7), r = 1.1 * (1.0 - pow(1.0 - t, 1.7)), width = 0.04 + 0.08 * t;
    float x = (dist - r) / width, x2 = (dist - r * 0.62) / (width * 0.8), xh = (dist - r) / (width * 3.0);
    float ring = exp(-x * x) * fade, ring2 = exp(-x2 * x2) * fade * 0.45, halo = exp(-xh * xh) * fade * 0.18;
    float edge_hit = exp(-d / 0.06) * smoothstep(0.3, 0.6, t) * (1.0 - smoothstep(0.7, 1.0, t));
    float push = ring + ring2 * 0.6;
    off = -dir * push * 0.075 * s;
    cdir = dir;
    chroma = push * 0.008 * s;
    add = tint * ((ring * 0.9 + ring2 * 0.55 + halo) * smoothstep(0.03, 0.18, dist) + edge_hit * 0.7) * s * 1.1;
#elif LOOK == 2    // ripple: water rings coming in, lit crests
    float env = smoothstep(0.0, 0.06, t) * (1.0 - smoothstep(0.5, 1.0, t));
    float front = 0.06 + t * 0.5, phase = d * 75.0 - elapsed * 20.0;
    float damp = exp(-d * 6.0) * env * (1.0 - smoothstep(front, front + 0.06, d));
    float wv = sin(phase) * damp;
    off = inw * wv * 0.016 * s;
    chroma = abs(wv) * 0.004 * s;
    add = tint * (pow(saturate(sin(phase)), 6.0) * damp + exp(-d / 0.035) * env * 0.55) * s * 1.4;
#elif LOOK == 3    // electric: bolts along the 4 edges
    float env = smoothstep(0.0, 0.03, t) * (1.0 - smoothstep(0.45, 1.0, t));
    float jt = floor(elapsed * 24.0), bolt = 0.0, core_sum = 0.0;
    [branch] if (d < 0.14) {
        [loop] for (int e = 0; e < 4; ++e) {
            float2 fr = edge_frame(uv, e);
            [loop] for (int l = 0; l < 2; ++l) {
                float n  = fbm(float2(fr.y * 11.0 + e * 7.1 + l * 3.3 + seed * 13.0, jt * 0.37 + l * 9.0));
                float n2 = vnoise(float2(fr.y * 38.0 + e * 2.7, jt * 0.9 + l * 4.0));
                float ln = abs(fr.x - (0.018 + l * 0.026 + (n - 0.5) * 0.06 + (n2 - 0.5) * 0.012));
                float flick = 0.45 + 0.55 * step(0.28, hash12(float2(jt + l * 17.0, e + seed * 31.0)));
                float core = exp(-ln / 0.0018) * flick;
                bolt += (core + exp(-ln / 0.013) * 0.35 * flick) * (1.0 - 0.35 * l);
                core_sum += core;
            }
        }
    }
    float near = exp(-d / 0.1);
    off = inw * (hash12(float2(jt, seed * 7.0)) - 0.5) * 0.005 * s * env * near;
    chroma = 0.004 * s * env * near;
    add = (lerp(tint, 1.0, saturate(core_sum * 0.5)) * bolt + tint * near * 0.22) * env * s * 1.6;
#elif LOOK == 4    // glitch: shifted rows, colour split, blocks, strongest at the edges
    float env = smoothstep(0.0, 0.03, t) * (1.0 - smoothstep(0.55, 1.0, t));
    float st = floor(elapsed * 20.0), edge_m = 1.0 - smoothstep(0.0, 0.22, d), row = floor(uv.y * 36.0);
    float shift = (hash12(float2(row, st + seed * 91.0)) > 0.62 ? hash12(float2(row * 1.7, st + 3.0)) - 0.5 : 0.0)
                * 0.09 * s * env * (0.3 + 0.7 * edge_m);
    off = float2(shift, 0.0);
    cdir = float2(1.0, 0.0);
    chroma = (0.004 + abs(shift) * 0.4) * env * s * (0.4 + 0.6 * edge_m);
    float blk = step(0.955 - 0.09 * edge_m, hash12(floor(uv * float2(64.0, 36.0)) + st * 1.31 + seed * 5.0)) * edge_m;
    darken = 1.0 - 0.18 * edge_m * env * (0.5 + 0.5 * sin(px.y * 1.6));
    add = tint * (blk * 0.6 + edge_m * edge_m * 0.25) * env * s * 1.4;
#elif LOOK == 5    // heartbeat: two beats, zoom punch, edges pulse
    float t2 = t - 0.3;
    float beat = exp(-t * 12.0) * smoothstep(0.0, 0.025, t) + (t2 > 0.0 ? exp(-t2 * 12.0) * smoothstep(0.0, 0.025, t2) * 0.85 : 0.0);
    beat *= 1.0 - smoothstep(0.75, 1.0, t);
    base = 0.5 + (uv - 0.5) * (1.0 - 0.035 * s * beat);
    cdir = (uv - 0.5) / max(length(uv - 0.5), 1e-4);
    chroma = 0.007 * s * beat;
    float v = 1.0 - smoothstep(0.0, 0.17 + 0.13 * beat, d);
    darken = 1.0 - 0.35 * v * beat * s;
    add = tint * v * v * beat * s * 2.2;
#elif LOOK == 6    // neon: a tube that flickers on, two comets running around it
    float env = smoothstep(0.0, 0.03, t) * (1.0 - smoothstep(0.6, 1.0, t));
    float on = t < 0.14 ? step(0.4, hash12(float2(floor(elapsed * 40.0), seed * 11.0))) : 1.0;
    float ln = abs(d - 0.018), core = exp(-ln / 0.0016), glow = exp(-ln / 0.014) * 0.55 + exp(-d / 0.09) * 0.16;
    float comet = exp(-frac(frac(t * 1.3 + seed) - along) * 12.0) + exp(-frac(frac(t * 1.3 + 0.5 + seed) - along) * 12.0);
    add = lerp(tint, 1.0, saturate(core * comet * 0.6)) * (core * (0.55 + comet * 1.6) + glow * (0.6 + comet)) * on * env * s * 1.5;
#else              // flames: fire from the 4 edges, heat haze
    float env = smoothstep(0.0, 0.08, t) * (1.0 - smoothstep(0.55, 1.0, t)), flame = 0.0, heat = 0.5;
    [branch] if (d < 0.4) {
        [loop] for (int e = 0; e < 4; ++e) {
            float2 fr = edge_frame(uv, e);
            float n  = fbm(float2(fr.y * 16.0 + e * 13.7 + seed * 5.0, fr.x * 5.0 - elapsed * 6.0));
            float n2 = vnoise(float2(fr.y * 4.0 + e * 3.1, -elapsed * 2.5));
            float height = (0.035 + 0.085 * s) * env * (0.6 + 0.8 * n2);
            float f = saturate((height * (0.35 + n * 1.1) - fr.x) / max(height, 1e-3));
            flame = max(flame, f * f * (3.0 - 2.0 * f));
            heat = max(heat, n);
        }
    }
    off = float2(heat - 0.5, vnoise(uv * 14.0 - elapsed * 3.0) - 0.5) * 0.009 * s * saturate(flame * 1.5 + exp(-d / 0.08) * env);
    darken = 1.0 - 0.3 * smoothstep(0.0, 0.5, flame);
    add = (tint * (smoothstep(0.0, 0.35, flame) * 0.55 + smoothstep(0.2, 0.7, flame) * 0.7)
           + float3(1.0, 0.93, 0.8) * smoothstep(0.7, 1.0, flame) * 0.7) * s * 1.3;
#endif

    float2 suv = saturate(base - off), co = cdir * chroma;
    float3 col = float3(scene(saturate(suv + co)).r, scene(suv).g, scene(saturate(suv - co)).b);
    // grey world for a moment (amphs kill shockwave), slightly cold and dark
    float l = luma(col);
    col = lerp(col, l * float3(0.90, 0.92, 0.98), c10.x * smoothstep(0.0, 0.04, t) * (1.0 - smoothstep(0.4, 1.0, t)));
    return col * darken + add;
}
#undef t
#undef s
#undef elapsed
#undef seed

// ==== light rays =============================================================================
// c8 = intensity, length, decay per step, threshold    c9 = rgb    c10 = source in uv
#elif LOOK == K_RAYS
float gate(float3 c) { return saturate((max(c.r, max(c.g, c.b)) - c8.w) / max(1.0 - c8.w, 0.001)); }
float3 look(float2 uv, float2 px)
{
    float3 base = scene(uv);
    float2 stp = (c10.xy - uv) * (c8.y / 48.0);
    // fixed sub-step phase breaks the rings, no flicker
    float2 p = uv - stp * frac(dot(px, float2(0.754877666, 0.569840291)));
    float3 shafts = 0.0;
    float  weight = 1.0;
    [loop] for (int i = 0; i < 48; ++i) {
        p += stp;
        float3 c = scene(p);
        float2 in01 = step(0.0, p) * step(p, 1.0);
        shafts += c * (gate(c) * weight * (1.0 - smoothstep(0.35, 0.85, p.y)) * in01.x * in01.y);   // low highlights count less
        weight *= c8.z;
    }
    // share of the upper screen that is over the threshold: an all-bright sky would white out the frame
    float cover = 0.0;
    [loop] for (int y = 0; y < 4; ++y) [loop] for (int x = 0; x < 8; ++x) cover += gate(scene(float2((x + 0.5) / 8.0, (y + 0.5) / 8.0)));
    float3 glow = shafts * (4.0 * c8.x * c8.y / 48.0) * c9.rgb / (1.0 + cover * 0.25);
    float3 over = max(glow - 0.6, 0.0);
    glow = min(glow, 0.6) + 0.4 * (1.0 - exp(-over / 0.4));
    return base + glow * (1.0 - base);
}

// ==== psychedelic ============================================================================
// c8 = colour split, its speed, swirl, hue turn (rad)    c9 = wave amount, wave count, mirrors, time
#elif LOOK == K_PSYCHE
float2 mirror(float2 v) { return 1.0 - abs(frac(v * 0.5) * 2.0 - 1.0); }
float2 rot(float2 p, float a) { float sn, cs; sincos(a, sn, cs); return float2(p.x * cs - p.y * sn, p.x * sn + p.y * cs); }
float3 look(float2 uv, float2 px)
{
    float  time = c9.w;
    float2 asp = float2(aspect, 1.0), p = (uv - 0.5) * asp;
    [branch] if (c9.z >= 2.0) {
        float seg = TAU / c9.z, r = length(p), a = atan2(p.y, p.x) + time * 0.15;
        a = abs(a - seg * floor(a / seg) - seg * 0.5);
        p = r * float2(cos(a), sin(a));
    }
    p += c9.x * float2(sin(p.y * c9.y + time * 2.0), cos(p.x * c9.y + time * 1.7));
    p = rot(p, c8.z * sin(time * 0.7) * length(p) * 1.5);
    float2 suv = mirror(p / asp + 0.5);
    float2 dir = (suv - 0.5) * asp;
    if (c8.z > 0.0) dir = rot(dir, time * 1.3);
    float2 off = dir * c8.x * (0.55 + 0.45 * sin(time * c8.y * 3.0)) * 0.02 / asp;
    float3 c = float3(scene(mirror(suv + off)).r, scene(suv).g, scene(mirror(suv - off)).b);
    float3 k = 0.57735027;
    float sn, cs; sincos(c8.w, sn, cs);
    return c * cs + cross(k, c) * sn + k * dot(k, c) * (1.0 - cs);
}

// ==== rain on the lens =======================================================================
// Water = height field, tallest drop wins; the slope of a drop bends the picture like a lens.
// c8 = time, intensity, density 0..1, flow    c9 = size, fog, drift, smear    c10 = rush, jolt
#elif LOOK == K_RAIN
float3 hash32(float2 p)
{
    float3 p3 = frac(p.xyx * float3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yxz + 33.33);
    return frac((p3.xxy + p3.yzz) * p3.zyx);
}
struct Water { float h; float2 q; float r; float wet; float edge; };   // height, place in the drop, radius, wet trail, px to rim

void add_drop(inout Water w, float2 d, float radius, float squash)
{
    float2 q = d / max(radius, 1e-5);
    q.y *= squash;
    q.x /= 1.0 + 0.18 * saturate(q.y);
    float h = 1.0 - dot(q, q);
    if (h > w.h) { w.h = h; w.q = q; w.r = radius; w.edge = (1.0 - length(q)) * radius; }
}
// still droplets: born, grow, dry up, born elsewhere
void condensation(inout Water w, float2 p, float cells, float seed, float chance, float max_r)
{
    float2 g = p * cells, id = floor(g);
    float3 a = hash32(id + seed * 19.17);
    float  ti = c8.x * (0.035 + a.x * 0.06) + a.y, cycle = floor(ti), phase = ti - cycle;
    float3 b = hash32(id + cycle * 7.31 + seed * 3.7);
    float  r = max_r * lerp(0.35, 1.0, b.x * b.x) * smoothstep(0.0, 0.12, phase) * (1.0 - smoothstep(0.55, 1.0, phase));
    if (b.z > chance || r <= 0.002) r = 0.0;
    float2 c = max_r + frac(b.xy + a.z) * (1.0 - 2.0 * max_r);
    add_drop(w, (frac(g) - c) / cells, r / cells, 1.0 + 0.3 * c10.y * sin(c8.x * 40.0 + a.x * TAU));
}
float path_x(float y, float3 r)
{
    return 0.5 + (r.x - 0.5) * 0.2 + 0.07 * sin(y * TAU * 1.3 + r.y * TAU) + 0.025 * sin(y * TAU * 3.7 + r.z * TAU);
}
// big drops running down in jerks, wet trail and beads behind
void sliding(inout Water w, float2 p, float cell_w, float tall, float seed, float chance, float rate, float inertia)
{
    p.x -= c9.z * inertia;
    float2 cell = float2(cell_w, cell_w * tall), g = p / cell;
    g.y += hash12(float2(floor(g.x), seed * 11.3));
    float2 id = floor(g), f = frac(g);
    float3 a = hash32(id + seed * 5.23);
    float  ti = c8.w * (0.22 + 0.4 * a.x) * rate + a.y, cycle = floor(ti), phase = ti - cycle;
    float3 r = hash32(id + cycle * 13.7 + seed * 2.9);
    [branch] if (r.z <= chance) {
        float k = 3.0 + floor(a.z * 3.0);
        float drop_y = lerp(0.08, 0.92, phase - 0.92 * sin(TAU * k * phase) / (TAU * k));   // always down, stop and go
        float vis = smoothstep(0.0, 0.06, phase) * (1.0 - smoothstep(0.88, 1.0, phase));
        float radius = cell_w * lerp(0.13, 0.2, r.x) * vis;
        float2 d = (f - float2(path_x(drop_y, r), drop_y)) * cell;
        float lateral = c9.w * inertia;
        if (d.x * lateral < 0.0) d.x /= 1.0 + 0.25 * saturate(abs(lateral));
        if (d.y < 0.0) d.y /= 1.0 + 0.6 * c10.x;
        add_drop(w, d, radius, 0.88 * (1.0 + 0.22 * c10.y * sin(c8.x * 45.0 + r.y * TAU)));

        float trail = 0.55 + 0.25 * c10.x, behind = drop_y - f.y;
        [branch] if (behind > 0.0 && behind < trail) {
            float along = 1.0 - behind / trail;
            float width = radius * lerp(0.22, 0.68, along);
            float film = (1.0 - smoothstep(width * 0.45, max(width, 1e-5), abs((f.x - path_x(f.y, r)) * cell_w))) * smoothstep(0.0, 0.45, along);
            w.wet = max(w.wet, film * vis);
            float  seg = cell_w * 0.34 / cell.y, sid = floor(f.y / seg), by = (sid + 0.5) * seg, bb = drop_y - by;
            float3 b = hash32(float2(sid, id.x * 3.1 + id.y * 17.0 + cycle * 1.37 + seed));
            if (b.x < 0.6 && bb > radius / cell.y * 1.6 && bb < trail) {
                float br = radius * lerp(0.12, 0.3, b.y * b.y) * smoothstep(0.0, 0.3, 1.0 - bb / trail);
                add_drop(w, (f - float2(path_x(by, r) + (b.z - 0.5) * width / cell_w, by)) * cell, br, 1.0);
            }
        }
    }
}
// fogged glass: 12 taps turned per pixel
float3 frosted(float2 uv, float2 px, float radius)
{
    float2 d; sincos(hash12(px) * TAU, d.y, d.x);
    float3 sum = scene(uv);
    [loop] for (float i = 0.5; i < 12.0; i += 1.0) {
        sum += scene(uv + d * sqrt(i / 12.0) * radius * c7.zw);
        d = float2(d.x * -0.73736888 - d.y * 0.67549029, d.x * 0.67549029 + d.y * -0.73736888);
    }
    return sum / 13.0;
}
float3 look(float2 uv, float2 px)
{
    float2 p = float2(uv.x * aspect, uv.y);
    float  size = c9.x, dens = c8.z, time = c8.x;
    Water w = (Water)0;
    condensation(w, p, 46.0 / size, 1.0, lerp(0.25, 0.95, dens), 0.3);
    condensation(w, p + float2(0.37, 0.11), 19.0 / size, 2.0, lerp(0.05, 0.35, dens), 0.32);
    sliding(w, p, 0.15 * size, 4.0, 3.0, lerp(0.3, 0.9, dens), 1.0, 1.0);
    sliding(w, p + float2(0.051, 0.27), 0.21 * size, 3.5, 4.0, lerp(0.15, 0.6, dens), 0.75, 1.3);
    sliding(w, p + float2(0.093, 0.53), 0.1 * size, 5.0, 5.0, lerp(0.2, 0.7, dens), 1.3, 0.7);

    float drop = w.h > 0.0 ? saturate(w.edge * c7.y / 1.2) : 0.0, extra = max(c8.y - 1.0, 0.0);
    float3 clean = scene(uv), base = clean;
    [branch] if (c9.y > 0.001) {
        float  patches = vnoise(p * 3.5 + float2(0.0, time * 0.004)) * 0.6 + vnoise(p * 9.0 - time * 0.006) * 0.4;
        float2 c = uv - 0.5;
        float  amount = saturate(c9.y * (0.55 + 0.6 * patches + 0.45 * saturate(dot(c, c) * 2.2))) * (1.0 - max(drop, w.wet));
        float3 blurred = frosted(uv, px, 7.0 * c7.y / 1080.0);
        base = lerp(base, lerp(blurred, luma(blurred), 0.25) * 1.04 + 0.025, amount);
    }
    base = lerp(base, scene(uv + float2((vnoise(p * 60.0) - 0.5) * 0.0025 * w.wet, 0.0)), w.wet * 0.85) * (1.0 - 0.04 * w.wet);

    // inside a drop: the scene upside down and small, dark rim, light pooled at the bottom, two glints
    float2 offs = -w.q * w.r * 2.6;
    float3 inside = scene(uv + float2(offs.x / aspect, offs.y));
    float3 n = normalize(float3(w.q * 1.35, max(w.h, 0.05) + 0.35));
    float  rim = smoothstep(0.0, 0.55, w.h);
    inside *= lerp(0.55, 1.0, rim * rim * (3.0 - 2.0 * rim));
    inside += pow(saturate(dot(n, normalize(float3(-0.25, 0.75, 0.6)))), 6.0) * (1.0 - rim * 0.5) * (0.08 + 0.06 * extra) * (0.6 + inside);
    inside += (pow(saturate(dot(n, normalize(float3(-0.45, -0.6, 1.66)))), 90.0) * 0.9
             + pow(saturate(dot(n, normalize(float3(0.35, -0.2, 1.0)))), 40.0) * 0.12) * (0.75 + 0.5 * extra);
    return lerp(clean, lerp(base, inside, drop), saturate(c8.y));
}

// ==== night vision ===========================================================================
// c8 = rgb, vignette    c9 = grain, glow, gain, time
#elif LOOK == K_NVG
float3 look(float2 uv, float2 px)
{
    float l = pow(saturate(luma(scene(uv)) * c9.z), 0.55), g = 0.0;
    [unroll] for (int y = -1; y <= 1; ++y) [unroll] for (int x = -1; x <= 1; ++x) g += luma(scene(uv + float2(x, y) * c7.zw * 6.0));
    l += smoothstep(0.30, 1.0, g / 9.0 * c9.z) * c9.y;
    l += grain(px, 1.0, c9.w) * c9.x * 0.6 * (1.0 - l * 0.5);
    l = 1.0 - exp(-max(l, 0.0) * 1.7);   // soft knee: burnt green, never white
    float r = length((uv - 0.5) * float2(aspect, 1.0)) * 2.0;
    return c8.rgb * (l * 0.96 + 0.04) * vignette_mask(r, lerp(2.4, 0.78, c8.w), lerp(0.6, 0.30, c8.w));
}

// ==== thermal ================================================================================
// c8 = palette (0 white hot, 1 black hot, 2 ironbow), blur, grain, time
#elif LOOK == K_THERMAL
float3 look(float2 uv, float2 px)
{
    float2 o = c7.zw * c8.y * 2.0;
    float heat = (luma(scene(uv)) + luma(scene(uv + o)) + luma(scene(uv - o)) + luma(scene(uv + float2(o.x, -o.y))) + luma(scene(uv - float2(o.x, -o.y)))) * 0.2;
    heat = saturate(pow(saturate((heat - 0.08) / 0.84), 1.15) + grain(px, 2.0, c8.w) * c8.z * 0.25);
    float k = heat * 5.0;
    float3 iron = lerp(0.0, float3(0.12, 0.00, 0.38), saturate(k));
    iron = lerp(iron, float3(0.60, 0.00, 0.62), saturate(k - 1.0));
    iron = lerp(iron, float3(0.92, 0.30, 0.08), saturate(k - 2.0));
    iron = lerp(iron, float3(1.00, 0.78, 0.00), saturate(k - 3.0));
    iron = lerp(iron, 1.0, saturate(k - 4.0));
    return c8.x < 0.5 ? heat : c8.x < 1.5 ? 1.0 - heat : iron;
}

// ==== crt ====================================================================================
// c8 = pixel size, scanlines, line count, curvature    c9 = rgb mask, colour split, vignette
#elif LOOK == K_CRT
float3 look(float2 uv, float2 px)
{
    float2 c = uv * 2.0 - 1.0;
    c *= 1.0 + c8.w * dot(c, c);
    float2 inside = 1.0 - abs(c), cuv = c * 0.5 + 0.5;
    float2 puv = (floor(cuv * c7.xy / c8.x) + 0.5) * c8.x * c7.zw;
    float2 off = float2(c9.y * c8.x * 0.5 * c7.z, 0.0);
    float3 col = float3(scene(puv + off).r, scene(puv).g, scene(puv - off).b);
    col *= 1.0 - c8.y * (0.5 - 0.5 * cos(cuv.y * c8.z * TAU)) * 0.85;
    col *= 1.0 + c8.y * 0.25;
    float m = floor(fmod(px.x, 3.0));
    if (c9.x > 0.5) col *= (m < 0.5 ? float3(1.0, 0.65, 0.65) : m < 1.5 ? float3(0.65, 1.0, 0.65) : float3(0.65, 0.65, 1.0)) * 1.15;
    float2 asp = float2(aspect, 1.0);
    col *= lerp(1.0, vignette_mask(length((cuv - 0.5) * asp) / length(asp * 0.5), 0.55, 0.55), c9.z);
    float2 edge = c8.w > 0.0 ? smoothstep(0.0, 0.012, inside) : 1.0;   // tube edge, black outside
    return col * edge.x * edge.y;
}
#endif

float4 main(float2 uv : TEXCOORD0) : COLOR0 { return float4(saturate(look(uv, floor(uv * c7.xy))), 1.0); }
