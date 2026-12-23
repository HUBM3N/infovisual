// Sun shadows + light: 13 ps_3_0 passes. SOURCE OF RECORD for fx_sunshadow.h.
// Rebuild after ANY edit (project root):  bash src/features/shaders/fx_sunshadow_build.sh
//
//   PASS 0  contact: several rays per pixel through the depth buffer to the sun
//   PASS 1  one caster: soft shadow from its sun-view depth tile, blur grows with blocker distance (pcss)
//   PASS 2  mask blur, one axis      PASS 3  same + multiply shade onto the frame
//   PASS 4  normals off the depth    PASS 5  smooth them, one axis (low poly models stop looking faceted)
//   PASS 6  bounce: rays around the normal pick up the lit frame; alpha = how open the spot is. World: long rays,
//           steps bunched near the surface, so one fan gives the corner shade (72 u) and the wide colour spill of a ray traced frame
//   PASS 7  bounce blur, one axis    PASS 8  add light: highlight, bounce, corner shade; gun: light of the place around it
//   PASS 9  gun normals to 1/4 size  PASS 10 blur them wide, one axis: one round surface instead of flat sides
//   PASS 12 (after 6) what each caster takes of the light around it, by where it stands: the same in and out of view
//   PASS 11 the gun's own normals: the viewmodel was drawn a second time, lit by an ambient cube that makes the lit
//           colour the world normal (sunshadow_math.h "gun normals"). Decoded here to view space; a pixel that is no
//           normal under the measured scale gets the wide one of PASS 10. PASS 8 reads the result where it read PASS 10's.
// The gun's light uses ONLY the wide normals and only as a slow gain on the pixel's own colour: the depth buffer
// knows flat polygons, the model is shaded smooth, so anything sharp taken off depth normals draws the polygons.
// Mask: r = lit by casters, g = lit by contact, b = 1 - penumbra (px / 16), a = 1 - "this pixel is a caster itself"
// (a player, a building, a prop: things the map's lightmaps know nothing of). Passes blend with MIN.
//
//   c0 = zNear, zFar, tan(fovX/2), tan(fovY/2)     c1 = 1/frame w, 1/frame h, mask w, fade 1/(end - start)
//   c2 = to light (view space), tan(softness)      c3 = fade start, fade end, raw depth scale, sun reach off the grid
//   c9..c11 = view -> sun reach grid u, v, w (xyz turn + scale, w = the eye); c12 = grid on, world up (view space)
//   c13..c15 = view -> world shape field u, v, w (the map's brushes as a distance field, a fixed block around the eye)
//   PASS 0  c4 = length, thickness, steps, strength; c5 = rays
//   PASS 1  c4..c6 = view -> tile u, v, depth; c7 = depth range, cap, strength, 1/tile px; c8 = uv per unit, bias, the sun's (1) or a lamp's (0), the caster's feet: height off the eye (1e9 = do not mark it)
//   PASS 2/3 c4 = blur axis (uv), blur step, bright only; c5 = shadow colour, strength; c6 = fog start, 1/range, density, debug
//   PASS 5/7/10 c4 = blur axis (uv); PASS 7 reads c5.x of PASS 6 too        PASS 9  c4 = one texel of the normals (uv)
//   PASS 11 c5 = 1 / scale of the second draw, its bytes are gamma encoded, mirror side; c6..c8 = the eye's right, up, forward in the world
//   PASS 12 c4 = foot of a caster (view), radius; c6 = height, amount, reach. PASS 3 c7 = gain, 1 at most (gun: the world's light as we set it against the game's own, else 1), w 1: second go, rgb = gain over 1
//   PASS 6  c4 = length, thickness, steps, rays; c5 = thickness grows with the step (world 1, gun 0), reach past the frame's rim (uv, 0 = none),
//           world shape field bound (rays that leave the frame go on through the map)
//   PASS 8  c4 = up x (gun), highlight, bounce, corner shade; c5 = light colour, gun: how much of its key light (c2) reaches it,
//           world: what a sunlit spot keeps with all of the sky shut out;
//           c6 = gun, mirror side, gun light, gloss; c7 = fog start, 1/range, density, gun: world shape field bound; c8 = one bounce texel (uv), up y z (gun: world up in view space)
// View space: x right, y up, z forward, units. Sampled depth is raw d3d z.
// Gun pass: its own tan / z range, depth scale 10 (raw slice 0..0.1), so world pixels read as sky and stay out.

sampler2D s_depth  : register(s0);
sampler2D s_tile   : register(s1);   // PASS 8: world without the gun, frame / 64
sampler2D s_mask   : register(s2);
sampler2D s_frame  : register(s3);
sampler2D s_normal : register(s4);   // xyz, view z (sky: 0 0 0, 60000)
sampler2D s_small  : register(s5);   // PASS 6: frame / 4, PASS 8: frame / 16. PASS 7, 8 bounce on s1 / s0
sampler2D s_wide   : register(s6);   // PASS 8, gun: normals / 4, blurred wide
sampler3D s_reach  : register(s7);   // does the sun get there: 64 u world cells around the eye, wraps
sampler3D s_solid  : register(s8);   // distance to the map's nearest brush / terrain: 16 u cells, value * 127.5 - 32 = units (under 0: inside), 40 at most
float4 c0 : register(c0);
float4 c1 : register(c1);
float4 c2 : register(c2);
float4 c3 : register(c3);
float4 c4 : register(c4);
float4 c5 : register(c5);
float4 c6 : register(c6);
float4 c7 : register(c7);
float4 c8 : register(c8);
float4 c9 : register(c9);
float4 c10 : register(c10);
float4 c11 : register(c11);
float4 c12 : register(c12);
float4 c13 : register(c13);
float4 c14 : register(c14);
float4 c15 : register(c15);

#define SKY_Z 60000.0
#define SHADE_U 112.0  // reach of the world's corner shade, units
static const float2 k_rot = float2(-0.73736888, 0.67549029);   // golden angle
static const float2 k_quad[4] = { float2(0, 0), float2(1, 0), float2(0, 1), float2(1, 1) };

float raw_at(float2 uv) { return saturate(tex2Dlod(s_depth, float4(uv, 0, 0)).r * c3.z); }
float linear_z(float d) { return (c0.x * c0.y) / (c0.y - d * (c0.y - c0.x)); }
float3 view_pos(float2 uv, float z) { return float3((uv.x * 2.0 - 1.0) * c0.z, (1.0 - uv.y * 2.0) * c0.w, 1.0) * z; }
float3 at(float2 uv) { return view_pos(uv, linear_z(raw_at(uv))); }
float2 to_uv(float3 q) { return float2(0.5 + 0.5 * q.x / (q.z * c0.z), 0.5 - 0.5 * q.y / (q.z * c0.w)); }
float4 normal_z(float2 uv) { return tex2Dlod(s_normal, float4(uv, 0, 0)); }
float luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }
float2 spin(float2 d) { return float2(d.x * k_rot.x - d.y * k_rot.y, d.x * k_rot.y + d.y * k_rot.x); }

float ign(float2 v) { return frac(52.9829189 * frac(dot(v, float2(0.06711056, 0.00583715)))); }
// facing away = the sun never lit it, no shadow to add
float facing(float3 n) { return smoothstep(0.0, 0.25, dot(n, c2.xyz)); }
float dist_fade(float z) { return 1.0 - saturate((z - c3.x) * c1.w); }
float pen_px(float units, float z) { return 1.0 - saturate(units * 0.5 / (z * c0.z * c1.x) / 16.0); }

// Sun reaching the place p (view space): rooms, and the shade of buildings the map has baked in. The frame cannot
// tell: a lamp lit floor is as bright as a sunlit one. Read half a cell off the surface, so the cell inside the wall
// behind it has no say. Off the grid (far, the gun's own pass): c3.w.
float reach_at(float3 p, float3 n)
{
    float3 q = p + n * 32.0;
    float3 d = float3(dot(c9.xyz, q), dot(c10.xyz, q), dot(c11.xyz, q));
    // the block is centred on the eye's cell, not the eye: the short side is 15 cells of 32 across (0.47), 7 of 16 up / down
    // (0.44), less half a texel for the filter. Past that the sampler wraps to the far side's cells.
    float inside = saturate((0.44 - max(abs(d.x), max(abs(d.y), abs(d.z) * 1.1))) * 12.0) * c12.x;
    float v = tex3Dlod(s_reach, float4(d + float3(c9.w, c10.w, c11.w), 0)).r;
    // a cell is "no sun" when at least 3 of its 4 rays say so (0.25 and less), "sun" from 2 of 4 up
    return lerp(c3.w, smoothstep(0.3, 0.49, v), inside);
}

// Units from q (view space) to the map's nearest brush or terrain, under 0 inside. Never more than the true distance,
// so a ray may step by it; 40 = "that or more". Past the block (1024 u to each side of where it was baked, 512 up / down): nothing near.
float solid_at(float3 q)
{
    float3 w = float3(dot(c13.xyz, q), dot(c14.xyz, q), dot(c15.xyz, q)) + float3(c13.w, c14.w, c15.w);
    float3 o = abs(w - 0.5);
    float d = tex3Dlod(s_solid, float4(w, 0)).r * 127.5 - 32.0;
    return max(o.x, max(o.y, o.z)) < 0.49 ? d : 40.0;
}

// Marches p + d * len. Returns 0..1 where it hit, or -1. uv of the hit in s.
// grow: a far step is longer than the surface is thick, the ray would jump through a floor. The gap since the last step counts as solid too.
// edge: how far past the frame's rim (uv) the ray may go on, 0 = it ends there. Out there nothing is known, so the
// surface seen at the rim is taken to carry on as a plane: a wall half out of view keeps shading the floor next to it,
// and shade no longer thins out toward the rim of the frame or comes and goes as the eye turns. sure, on a hit: 1 in
// the frame, down to 0 at the end of that reach. On a miss: the share of the ray that was looked at before it left,
// and s.x = the share that ran inside the frame itself (past the rim only that one plane was asked).
float march(float3 p, float3 d, float len, float thick, float steps, float jit, float grow, float edge, out float2 s, out float sure)
{
    float hit = -1.0, last = 0.0, seen = 1.0, inside = 1.0;
    s = 0.0; sure = 1.0;
    [loop] for (int i = 0; i < 32; i++)
    {
        if ((float)i >= steps || hit >= 0.0) break;
        float t = ((float)i + 0.15 + 0.85 * jit) / steps;
        t *= sqrt(t);                                  // steps bunch up near the surface
        float3 q = p + d * (len * t);
        if (q.z <= c0.x) { seen = last; break; }
        s = to_uv(q);
        float2 o = max(-s, s - 1.0);
        float past = max(o.x, o.y);
        if (past > 0.0) inside = min(inside, last);
        if (past > edge) { seen = last; break; }
        float behind;
        [branch] if (past > 0.0) {
            s = saturate(s);
            float4 m = normal_z(s);
            behind = m.w < SKY_Z * 0.9 ? dot(m.xyz, view_pos(s, m.w) - q) : -1.0;
            sure = 1.0 - past / max(edge, 1e-4);
        } else behind = q.z - linear_z(raw_at(s));
        if (behind > 0.04 + q.z * 0.0015 && behind < thick + min(grow * len * (t - last), thick)) hit = t;   // capped: a ray well behind a thin post is not a hit
        last = t;
    }
    if (hit < 0.0) { sure = seen; s = float2(min(inside, seen), 0.0); }
    return hit;
}

#if PASS == 0
float4 main(float2 uv : TEXCOORD0, float2 vpos : VPOS) : COLOR0
{
    float raw = raw_at(uv);
    float z = linear_z(raw);
    if (raw >= 0.9999 || z >= c3.y) return 1.0;
    float3 n = normal_z(uv).xyz;
    float face = facing(n);
    if (face <= 0.0) return 1.0;
    float3 p = view_pos(uv, z);
    float sun = reach_at(p, n);       // no sun in this room / this shade: nothing of it to block
    if (sun <= 0.004) return 1.0;
    p += n * (0.06 + z * 0.002);

    // rays spread evenly over the sun's disc, each pixel turns the set: far hits scatter, near hits stay sharp
    float3 tx = normalize(cross(c2.xyz, abs(c2.y) > 0.9 ? float3(1, 0, 0) : float3(0, 1, 0)));
    float3 ty = cross(tx, c2.xyz);
    float j = ign(vpos), sa, ca;
    sincos(j * 6.2831853, sa, ca);
    float2 dir = float2(ca, sa);
    float occ = 0.0, far_ = 0.0;
    [loop] for (int r = 0; r < 12; r++)
    {
        if ((float)r >= c5.x || (r == 2 && occ <= 0.0)) break;   // two misses: open spot, most of the frame
        float2 o = dir * (sqrt(((float)r + 0.5) / c5.x) * c2.w);
        dir = spin(dir);
        float2 s;
        float sure;
        float hit = march(p, normalize(c2.xyz + tx * o.x + ty * o.y), c4.x, c4.y, c4.z, frac(j + r * 0.618034), 0.0, 0.0, s, sure);
        if (hit >= 0.0) { occ += 1.0 - smoothstep(0.4, 1.0, hit); far_ = max(far_, hit); }
    }
    occ *= face * dist_fade(z) * c4.w * sun / c5.x;
    // - 0.2: grain needs some blur even where the shadow is sharp
    return float4(1.0, 1.0 - occ, occ > 0.0 ? pen_px(far_ * c4.x * c2.w, z) - 0.2 : 1.0, 1.0);
}

#elif PASS == 1
#define SEARCH 16
#define TAPS 32

float4 main(float2 uv : TEXCOORD0, float2 vpos : VPOS) : COLOR0
{
    float raw = raw_at(uv);
    float z = linear_z(raw);
    if (raw >= 0.9999 || z >= c3.y) return 1.0;
    float3 p = view_pos(uv, z);
    float3 l0 = float3(dot(c4, float4(p, 1)), dot(c5, float4(p, 1)), dot(c6, float4(p, 1)));
    if (any(l0.xy < 0.0) || any(l0.xy > 1.0) || l0.z <= 0.0 || l0.z >= c7.y) return 1.0;

    float3 n = normal_z(uv).xyz;
    // Is this pixel the caster itself: under the tile's first surface (not in front of it), inside its box, off the
    // ground it stands on. The light passes treat such a pixel as a thing no lightmap has shaded.
    float b0 = tex2Dlod(s_tile, float4(l0.xy, 0, 0)).r;
    float body = (b0 < 0.9999 && l0.z > b0 * c7.x - (4.0 * c8.y + 2.0) && l0.z < c7.x && dot(c12.yzw, p) > c8.w) ? 1.0 : 0.0;
    // the sun's shadow only lands where the sun does: not in a doorway's room, not on top of a building's baked shade
    float there = lerp(1.0, reach_at(p, n), c8.z) * dist_fade(z);
    // Its own far side. The game lights a model's far side nearly like the near one (half lambert, no shadow of its
    // own); in a traced frame that side is in shade, and that is what makes a figure stand in the light of the place.
    // By how deep the pixel lies under the caster's lit surface, never by its normal: depth normals are flat per
    // polygon and drew every side of an arm as its own band. Depth runs on smooth round a limb. The deepest of four
    // texels: a lit surface seen at a slant must not shade itself.
    float2 hx = float2(0.5 * c7.w, 0.0);
    float deep = max(max(tex2Dlod(s_tile, float4(l0.xy + hx.xy, 0, 0)).r, tex2Dlod(s_tile, float4(l0.xy - hx.xy, 0, 0)).r),
                     max(tex2Dlod(s_tile, float4(l0.xy + hx.yx, 0, 0)).r, tex2Dlod(s_tile, float4(l0.xy - hx.yx, 0, 0)).r));
    float under = l0.z - deep * c7.x - (2.0 * c8.y + 1.5);
    float own = body * (deep < 0.9999 ? smoothstep(0.0, 11.0, under) : 0.0) * c7.z * there * 0.58;
    float4 none = float4(1.0 - own, 1.0, own > 0.0 ? 0.35 : 1.0, 1.0 - body);   // b: blurred wide, it is a soft turn into shade
    float face = facing(n) * there;
    if (face <= 0.004) return none;
    p += n * (c8.y + z * 0.0015);
    float3 l = float3(dot(c4, float4(p, 1)), dot(c5, float4(p, 1)), dot(c6, float4(p, 1)));
    float cut = l.z - c8.y;

    float sa, ca;
    sincos(ign(vpos) * 6.2831853, sa, ca);
    float2 dir0 = float2(ca, sa), dir = dir0;

    // blockers: how far above this pixel the caster is
    float reach = max(min(l.z * c2.w * c8.x, 0.25), 1.5 * c7.w);
    float sum = 0.0, cnt = 0.0;
    [loop] for (int i = 0; i < SEARCH; i++)
    {
        float b = tex2Dlod(s_tile, float4(l.xy + dir * (reach * sqrt((i + 0.5) / SEARCH)), 0, 0)).r;
        dir = spin(dir);
        float w = (b < 0.9999 && b * c7.x < cut) ? 1.0 : 0.0;   // 1 = nothing drawn there
        sum += b * c7.x * w; cnt += w;
    }
    if (cnt <= 0.0) return none;

    float pen = max(l.z - sum / cnt, 0.0) * c2.w;
    float rad = max(min(pen * c8.x, 0.25), 1.5 * c7.w);
    float occ = 0.0;
    dir = dir0;
    [loop] for (int k = 0; k < TAPS; k++)
    {
        float b = tex2Dlod(s_tile, float4(l.xy + dir * (rad * sqrt((k + 0.5) / TAPS)), 0, 0)).r;
        dir = spin(dir);
        occ += (b < 0.9999 && b * c7.x < cut) ? 1.0 : 0.0;
    }
    occ *= c7.z / TAPS * face * (1.0 - smoothstep(c7.y * 0.85, c7.y, l.z));
    return float4(1.0 - max(occ, own), 1.0, min(pen_px(pen, z), none.b), none.a);
}

#elif PASS == 2 || PASS == 3
float4 blurred(float2 uv, float4 nz)
{
    float4 c = tex2Dlod(s_mask, float4(uv, 0, 0));
    if (c4.z <= 0.0) return c;
    // widest penumbra around: lit pixels at its rim must blur as much as the dark ones, or the rim stays dotted
    float3 low = c.rgb;
    [unroll] for (int k = 0; k < 8; k++) low = min(low, tex2Dlod(s_mask, float4(uv + c4.xy * (k * 2.0 - 7.0 + (k < 4 ? -0.5 : 0.5)), 0, 0)).rgb);   // between texels: all 8 each side
    float b = low.b;
    float2 stp = c4.xy * (c4.z * (0.8 + 1.7 * saturate(1.0 - b)));
    [branch] if (min(min(low.r, low.g), b) >= 0.999) return c;   // nothing near to spread
    float3 p = view_pos(uv, nz.w);
    float tol = rcp(0.15 + nz.w * 0.01);
    float4 s = c;
    float sw = 1.0;
    [unroll] for (int i = -4; i <= 4; i++)
    {
        if (i != 0)
        {
            float2 t = uv + stp * i;
            float4 m = normal_z(t);
            float w = exp(-i * i * 0.12) * saturate(1.0 - abs(dot(nz.xyz, view_pos(t, m.w) - p)) * tol) * saturate(dot(m.xyz, nz.xyz) * 2.0 - 0.6);
            s += tex2Dlod(s_mask, float4(t, 0, 0)) * w;
            sw += w;
        }
    }
    return s / sw;
}

float4 main(float2 uv : TEXCOORD0) : COLOR0
{
    float4 nz = normal_z(uv);
    float raw = raw_at(uv);
    float z = linear_z(raw);
    bool none = raw >= 0.9999 || z >= c3.y || nz.w >= SKY_Z * 0.9;
#if PASS == 3
    if (c7.w > 0.5) return float4(none ? 0.0 : c7.rgb, 1.0);   // the gun's second go, blend frame + frame * this: light the first one cannot multiply in
#endif
    if (none) return 1.0;
    float4 m = blurred(uv, nz);
#if PASS == 2
    return m;
#else
    // baked shade already has no sun: contact only counts where the frame is bright
    float sunny = lerp(1.0, smoothstep(0.08, 0.4, luma(tex2Dlod(s_frame, float4(uv, 0, 0)).rgb)), c4.w);
    float lit = min(m.r, 1.0 - (1.0 - m.g) * sunny);
    lit = lerp(lit, 1.0, saturate((z - c6.x) * c6.y) * c6.z);   // our fog override covers it
    if (c6.w > 0.5) return float4(lit.xxx, 1.0);
    return float4(lerp(float3(1, 1, 1), c5.rgb, (1.0 - lit) * c5.a) * c7.rgb, 1.0);
#endif
}

#elif PASS == 4
float4 main(float2 uv : TEXCOORD0) : COLOR0
{
    float raw = raw_at(uv);
    if (raw >= 0.9999) return float4(0, 0, 0, SKY_Z);
    float3 p = view_pos(uv, linear_z(raw));
    // neighbour with the smaller depth step is still on this surface (fx_ao_prepare.hlsl)
    float3 xr = at(uv + float2(c1.x, 0)) - p, xl = p - at(uv - float2(c1.x, 0));
    float3 yd = at(uv + float2(0, c1.y)) - p, yu = p - at(uv - float2(0, c1.y));
    // at the frame's rim one side is this texel again (no step at all): take the other, or the rim has no normal
    float3 n = cross((abs(yd.z) < abs(yu.z) && dot(yd, yd) > 0.0) || dot(yu, yu) <= 0.0 ? yd : yu,
                     (abs(xr.z) < abs(xl.z) && dot(xr, xr) > 0.0) || dot(xl, xl) <= 0.0 ? xr : xl);
    n *= rsqrt(max(dot(n, n), 1e-20));
    return float4(n * (dot(n, p) > 0.0 ? -1.0 : 1.0), p.z);
}

#elif PASS == 5
float4 main(float2 uv : TEXCOORD0) : COLOR0
{
    float4 c = normal_z(uv);
    if (c.w >= SKY_Z * 0.9) return c;
    float3 s = c.xyz;
    float tol = rcp(c.w * 0.04 + 0.1);
    [unroll] for (int i = -4; i <= 4; i++)
    {
        if (i != 0)
        {
            float4 m = normal_z(uv + c4.xy * i);
            // bends up to ~45 deg melt together, real corners stay
            s += m.xyz * (exp(-i * i * 0.1) * saturate(1.0 - abs(m.w - c.w) * tol) * smoothstep(0.55, 0.8, dot(m.xyz, c.xyz)));
        }
    }
    return float4(s * rsqrt(max(dot(s, s), 1e-8)), c.w);
}

#elif PASS == 6
float4 main(float2 uv : TEXCOORD0, float2 vpos : VPOS) : COLOR0
{
    float4 nz = normal_z(uv);
    float raw = raw_at(uv);
    float z = linear_z(raw);
    if (raw >= 0.9999 || nz.w >= SKY_Z * 0.9 || z >= c3.y) return float4(0, 0, 0, 1);
    float3 n = nz.xyz, p = view_pos(uv, z) + n * (0.08 + z * 0.004);
    float3 tx = normalize(cross(n, abs(n.y) > 0.9 ? float3(1, 0, 0) : float3(0, 1, 0))), ty = cross(tx, n);
    float j = ign(vpos), sa, ca;
    sincos(j * 6.2831853, sa, ca);
    float2 dir = float2(ca, sa);
    float3 sum = 0.0;
    // World: a second noise for where the steps fall and how high the fan sits. With the first one for both, a ray's
    // step offset followed from the way it pointed, so every pixel looking at the same box stepped alike: rings on the floor.
    float j2 = ign(vpos.yx + 31.7);
    // a caster (mask alpha): no lightmap holds its shade, on itself or on what stands next to it
    float body = (1.0 - tex2Dlod(s_mask, float4(uv, 0, 0)).a) * c5.x;
    float closed = 0.0, known = 0.0, shown = 0.0, lift = lerp(0.5, frac(j2 * 13.37), c5.x), jstep = lerp(j, j2, c5.x);
    [loop] for (int r = 0; r < 8; r++)
    {
        if ((float)r >= c4.w) break;
        // cosine spread around the normal. Each pixel lifts its fan by its own amount: with the same few heights
        // everywhere, a box left one ring on the floor per ray, where that ray stopped reaching its top.
        float u = ((float)r + lift) / c4.w;
        float3 d = (tx * dir.x + ty * dir.y) * sqrt(u) + n * sqrt(1.0 - u);
        dir = spin(dir);
        float2 s;
        float sure;
        float hit = march(p, d, c4.x, c4.y, c4.z, frac(jstep + r * 0.618034), c5.x, c5.y, s, sure);
        // a ray that left the frame early says nothing: it is not "open". It counts by the share of the shade's range it saw.
        float part = c5.y > 0.0 ? (hit >= 0.0 ? sure : saturate(sure * c4.x / SHADE_U)) : 1.0;
        known += part;
        // With the map's own shape at hand it does say something: the ray goes on through the brushes out there, and a
        // wall that is not in view shades the floor that is. Only shade: what colour that wall has, nobody knows.
        // The ray has met something when a brush is within 4 u of it (none from 9: a wall thinner than a cell never
        // reads as 0, an 8 u one reads 4 at worst), and that brush is not this surface's own: it must be nearer than
        // half of the ray's height over the surface's plane (a floor is always near a ray that runs low over it).
        // "Nearer than the plane" alone shaded every floor along a tall wall: a ray going up beside it never meets it.
        [branch] if (c5.z > 0.5 && hit < 0.0 && s.x < 1.0) {
            float t = max(s.x * c4.x, 6.0), stop = 0.0;
            [unroll] for (int k = 0; k < 6; k++)
            {
                float3 q = p + d * t;
                float ds = solid_at(q), tight = saturate(1.0 - t / SHADE_U);
                stop = max(stop, min(saturate(1.8 - ds * 0.2), saturate(3.0 - 4.0 * ds / max(dot(n, q - p), 2.0))) * tight * tight);
                t += max(ds, 8.0);
            }
            closed += stop * 0.7;   // a lit thing in the way gives some light back; how lit this one is, is not known: the middle
            part = 1.0;
        }
        shown += part;
        if (hit >= 0.0) {
            float near_ = 1.0 - hit;
            float front = saturate(-dot(normal_z(s).xyz, d) * 4.0) * sure;   // its back side sends nothing here
            // World: what was hit must stand up out of this surface's own plane. A point in the plane (the same wall, the
            // same floor, found through a normal that is a little off or the grown thickness) shades nothing and lights nothing.
            // (a hit past the rim has no depth of its own to ask: the ray's own point stands in)
            float3 hp = sure < 1.0 ? p + d * (c4.x * hit) : at(s);
            float over = lerp(1.0, saturate(dot(n, hp - p) / (1.0 + 0.03 * c4.x * hit)), c5.x);
            // far hits: the long rays are for a soft end of the shade, not for dirt and colour all over an open floor
            float3 lit = tex2Dlod(s_small, float4(s, 0, 0)).rgb;
            sum += lit * (front * over * lerp(0.35 + 0.65 * near_, 0.08 + 0.92 * near_ * near_, c5.x));
            // World shade has its own shorter range (SHADE_U): the map's lightmaps hold the shade of rooms and walls already, ours
            // on top of that over the rays' whole length took a quarter of the light out of a corridor. Colour keeps the long reach.
            float tight = saturate(1.0 - hit * c4.x / SHADE_U);
            float cast = (1.0 - tex2Dlod(s_mask, float4(s, 0, 0)).a) * (1.0 - body);   // a caster over something that is none: PASS 12 shades that, whether the caster is in view or not
            // and a brightly lit thing in the way gives back near half of what it blocks (0.8 of it until 2026-12-21: no lit
            // box shaded the floor it stood on, and next to a traced frame every thing but the darkest one floated): sunlit ground does not shade the wall
            // standing on it (that shade ate the ground's own glow on the wall), a dark box shades the ground all the same.
            // On the caster itself the old 0.8 stays: more
            // drew a dark smear where the head meets the body (half size shade on a low poly model).
            closed += over * sure * lerp(near_ * near_, tight * tight * (1.0 - lerp(0.45, 0.8, body) * saturate((luma(lit) - 0.35) * 2.5)) * (1.0 - cast), c5.x);
        }
    }
    // by the rays that know something, not by all of them: or shade and spill thin out toward the frame's rim. Half
    // of them at least, so one ray's word is never taken for the whole fan.
    // (colour by the rays that saw the frame, shade by those plus the ones the map answered)
    known = max(known, 0.5 * c4.w);
    return float4(sum / known, 1.0 - closed / max(shown, 0.5 * c4.w));
}

#elif PASS == 12
// One caster as an upright capsule: the light from all around it keeps off what stands next to it (Quilez 2006, sphere
// occlusion, from the nearest point of the capsule's middle line). Blended dest * this: colour 1, alpha = open.
float4 main(float2 uv : TEXCOORD0) : COLOR0
{
    float4 nz = normal_z(uv);
    if (nz.w >= SKY_Z * 0.9 || nz.w >= c3.y) return 1.0;
    float3 p = view_pos(uv, linear_z(raw_at(uv)));
    float3 up = c12.yzw, o = p - c4.xyz;
    float along = clamp(dot(o, up), min(c4.w, c6.x * 0.5), max(c6.x - c4.w, c6.x * 0.5));
    float3 to = up * along - o;
    float d = max(length(to), 1e-3);
    float body = 1.0 - tex2Dlod(s_mask, float4(uv, 0, 0)).a;          // not on itself or on the next caster
    float r = c4.w / max(d, c4.w), shade = saturate(dot(nz.xyz, to) / d + 0.15) * r * r * saturate(1.0 - (d - c4.w) / c6.z);
    return float4(1, 1, 1, 1.0 - 0.55 * shade * c6.y * (1.0 - body));
}

#elif PASS == 7
float4 main(float2 uv : TEXCOORD0) : COLOR0
{
    float4 nz = normal_z(uv), s = tex2Dlod(s_tile, float4(uv, 0, 0));
    if (nz.w >= SKY_Z * 0.9) return s;
    float3 p = view_pos(uv, nz.w);
    float sw = 1.0, tol = rcp(0.3 + nz.w * 0.015);
    // World (c5.x, left from the bounce pass): a step of the kernel is a step on the surface. On a floor seen at a
    // slant one texel up the screen is many units into the distance, and the full kernel spread the thin band of
    // shade at a far box's foot over the whole floor behind it: only the nearest thing looked seated.
    float3 e = normalize(float3(c4.x, -c4.y, 0.0));
    float slant = dot(nz.xyz, e) / max(abs(dot(nz.xyz, normalize(p))), 0.05);
    float2 stp = c4.xy / lerp(1.0, min(sqrt(1.0 + slant * slant), 3.0), c5.x);
    [unroll] for (int i = -4; i <= 4; i++)
    {
        if (i != 0)
        {
            float2 t = uv + stp * i;
            float4 m = normal_z(t);
            float w = exp(-i * i * 0.1) * saturate(1.0 - abs(dot(nz.xyz, view_pos(t, m.w) - p)) * tol) * saturate(dot(m.xyz, nz.xyz) * 2.0 - 0.8);
            s += tex2Dlod(s_tile, float4(t, 0, 0)) * w;
            sw += w;
        }
    }
    return s / sw;
}

#elif PASS == 9
float4 main(float2 uv : TEXCOORD0) : COLOR0
{
    float3 s = 0.0;
    float zs = 0.0, cnt = 0.0;
    // all 16 texels under this one, each at its centre: a barrel 1 px wide still gets a normal
    [unroll] for (int j = 0; j < 4; j++)
    {
        [unroll] for (int i = 0; i < 4; i++)
        {
            float4 m = normal_z(uv + c4.xy * (float2(i, j) - 1.5));
            if (m.w < SKY_Z * 0.9) { s += m.xyz; zs += m.w; cnt += 1.0; }
        }
    }
    if (cnt < 0.5) return float4(0, 0, 0, SKY_Z);
    return float4(s / cnt, zs / cnt);
}

#elif PASS == 10
float4 main(float2 uv : TEXCOORD0) : COLOR0
{
    float4 c = normal_z(uv);
    if (c.w >= SKY_Z * 0.9) return c;
    float3 s = c.xyz;
    float tol = rcp(c.w * 0.15 + 0.5);
    [unroll] for (int i = -4; i <= 4; i++)
    {
        if (i != 0)
        {
            float4 m = normal_z(uv + c4.xy * i);
            // no cut by angle: that is what kept the flat sides apart. Only another part further off drops out, and softly.
            s += m.xyz * (exp(-i * i * 0.08) * saturate(1.0 - abs(m.w - c.w) * tol) * step(m.w, SKY_Z * 0.9));
        }
    }
    return float4(s * rsqrt(max(dot(s, s), 1e-8)), c.w);
}

#elif PASS == 11
float4 main(float2 uv : TEXCOORD0) : COLOR0
{
    float4 wide = float4(tex2Dlod(s_wide, float4(uv, 0, 0)).xyz, normal_z(uv).w);   // depth of this pixel, not of the wide blur: PASS 5 smooths the result by it
    float3 c = tex2Dlod(s_tile, float4(uv, 0, 0)).rgb;
    float3 lin = lerp(c, lerp(c / 12.92, pow(abs((c + 0.055) / 1.055), 2.4), step(0.04045, c)), c5.y);
    float3 a = (lin * c5.x - 0.5) * 2.0;                  // sign(n) * n^2 per axis
    float sum = abs(a.x) + abs(a.y) + abs(a.z);          // 1 for a normal
    if (c.r + c.g + c.b < 0.02 || abs(sum - 1.0) > 0.3) return wide;
    float3 n = normalize(sign(a) * sqrt(abs(a)));
    return float4(dot(c6.xyz, n) * c5.z, dot(c7.xyz, n), dot(c8.xyz, n), wide.w);
}

#else
// Blended dest * alpha + colour.
float2 ball(float3 d) { return float2(0.5 + 0.42 * d.x * c6.y, 0.5 - 0.42 * d.y); }   // direction -> spot of the frame

// Bounce is half size: taken per texel and weighed by depth, so a wall's shade stays off the box in front of it.
// flat: 1 = by depth alone (the gun, a caster: their depth normals are flat per polygon, and weighing by them cut the
// shade to the polygons' outlines)
float4 bounce_at(float2 uv, float z, float3 n, float flat)
{
    float2 t = uv / c8.xy - 0.5, b = floor(t), fr = t - b;
    float tol = rcp(z * 0.06 + 0.4);
    float4 s = 0.0;
    float sw = 0.0;
    [unroll] for (int i = 0; i < 4; i++)
    {
        float2 o = k_quad[i], q = (b + o + 0.5) * c8.xy;
        float4 m = normal_z(q);
        // world: by the way it faces too. At a box's foot the floor is as deep as the box, and the floor's shade ran up the box's edge as a dark streak.
        float w = (o.x > 0.5 ? fr.x : 1.0 - fr.x) * (o.y > 0.5 ? fr.y : 1.0 - fr.y) * (0.02 + saturate(1.0 - abs(m.w - z) * tol) * lerp(saturate(dot(m.xyz, n) * 2.0 - 0.8), 1.0, flat));
        s += tex2Dlod(s_depth, float4(q, 0, 0)) * w;
        sw += w;
    }
    return s / max(sw, 1e-5);
}

float4 main(float2 uv : TEXCOORD0) : COLOR0
{
    float4 nz = normal_z(uv);
    float z = nz.w;
    if (z >= SKY_Z * 0.9 || z >= c3.y) return float4(0, 0, 0, 1);
    float3 v = normalize(view_pos(uv, z));
    float3 f = tex2Dlod(s_frame, float4(uv, 0, 0)).rgb;
    float4 mask = tex2Dlod(s_mask, float4(uv, 0, 0));
    float body = (1.0 - mask.a) * (1.0 - c6.x);   // a caster: a player, a building, a prop. The gun's pass marks none.
    float4 gi = bounce_at(uv, z, nz.xyz, max(c6.x, body));

    // surface colour guess: this pixel against the light level around it
    // four taps half a texel out: one tap's coarse texels crawled over a wall as the eye turned, and the bounce on it with them
    float2 lv = c1.xy * 8.0;
    float level = max(luma(tex2Dlod(s_small, float4(uv + lv, 0, 0)).rgb + tex2Dlod(s_small, float4(uv - lv, 0, 0)).rgb +
                           tex2Dlod(s_small, float4(uv + float2(lv.x, -lv.y), 0, 0)).rgb + tex2Dlod(s_small, float4(uv - float2(lv.x, -lv.y), 0, 0)).rgb) * 0.25, 0.12);
    float3 albedo = saturate(f * (0.5 / level));
    // bounced light keeps its colour and then some: a red wall next to a floor must read as red on it
    float3 bounce = max(lerp(luma(gi.rgb).xxx, gi.rgb, 1.6), 0.0);
    // (the gun's own. Deeper there, 2.6, read as a dark smear down the arm's edge to a cold eye, 2026-12-21. The world sets its own below.)
    float keep = lerp(1.0, saturate(1.0 - (1.0 - gi.a) * 1.8), c4.w);
    // tint = light that takes the surface's colour (bounce, the place around the gun). shine = light on top of it.
    float3 tint = albedo * bounce * (c4.z * 1.5), shine;
    // world: more of it, the spill is what reads as ray traced. With a knee: weak spill shows, the foot of a wall on sunlit sand does not glow.
    tint *= lerp(2.2 / (1.0 + 5.0 * luma(tint)), 1.0, c6.x);

    if (c6.x > 0.5)
    {
        float3 n = tex2Dlod(s_wide, float4(uv, 0, 0)).xyz;
        float nl = dot(n, n);
        n = nl > 0.01 ? n * rsqrt(nl) : nz.xyz;
        float sun = c5.w * min(mask.x, mask.y);             // a ray fan from the eye told us how much sun gets here
        float ndl = saturate(dot(n, c2.xyz) * 0.6 + 0.4);   // wrapped: no hard line where the light leaves

        // light of the place: what the frame shows in the direction a surface faces, against the frame's middle.
        // Sky above, floor below, a red wall beside. A gain on the gun's own colour, never a picture laid on it.
        float2 at = ball(n);
        float3 around = (tex2Dlod(s_tile, float4(at, 0, 0)).rgb * 2.0 +
                         tex2Dlod(s_tile, float4(at + float2(0.09, 0.0), 0, 0)).rgb + tex2Dlod(s_tile, float4(at - float2(0.09, 0.0), 0, 0)).rgb +
                         tex2Dlod(s_tile, float4(at + float2(0.0, 0.14), 0, 0)).rgb + tex2Dlod(s_tile, float4(at - float2(0.0, 0.14), 0, 0)).rgb) / 6.0;
        float3 mid = (tex2Dlod(s_tile, float4(0.3, 0.35, 0, 0)).rgb + tex2Dlod(s_tile, float4(0.7, 0.35, 0, 0)).rgb +
                      tex2Dlod(s_tile, float4(0.3, 0.75, 0, 0)).rgb + tex2Dlod(s_tile, float4(0.7, 0.75, 0, 0)).rgb) * 0.25;
        float3 place = lerp(1.0, clamp(around / max(luma(mid), 0.08), 0.6, 1.45), c6.z * 0.5);
        // The walls around the eye, from the map's own shape: also the one beside the player and the one behind him,
        // which the frame never shows. A side of the gun that faces a near wall gets less of the light from all
        // around. Three spots out from the eye along the (wide, smooth) normal: open = far from any brush for how far
        // out the spot is. Not the floor: terrain is not in the field, and a gun that is darker underneath over a brush
        // floor than over a hill is worse than one the floor never shades (the frame's own picture holds the ground).
        [branch] if (c7.w > 0.5) {
            static const float k_out[3] = { 24.0, 56.0, 88.0 };
            float3 wn = float3(n.x * c6.y, n.y, n.z), wup = float3(c4.x * c6.y, c8.z, c8.w);
            float open = 0.0, least = 40.0;   // least: a thin wall once met stays in the way, though past it the field reads open again
            [unroll] for (int k = 0; k < 3; k++)
            {
                least = min(least, solid_at(wn * k_out[k]));
                open += saturate(least / (0.45 * k_out[k]));   // 0.45: the field holds 40 u at most, the far spot must still read open
            }
            open = lerp(3.0, open, saturate(1.0 + 1.5 * dot(wn, wup)));   // facing down by 42 deg and more: the floor, left out
            place *= 1.0 - 0.45 * c6.z * (1.0 - open / 3.0);
        }
        // Form. The game lights a viewmodel with a half lambert: the side away from the light stays nearly as bright
        // as the side toward it, and the gun reads as a flat cut-out. Here the key light (the sun or the lamps where
        // they reach it, the sky overhead where they do not) gives to the side that faces it and takes from the one
        // that does not: top against underside in shade, sunward against far side in the sun. Off the wide normals
        // and as a gain on the gun's own colour, like everything else on it: one smooth turn, no polygon shows.
        // The sky is the steady half of it, the sun only leans it over: with the sun as all of it, a beam passing
        // overhead swung the whole gun's shading from one frame to the next.
        float3 up = float3(c4.x, c8.z, c8.w);
        // At full gun light: +20 % facing it, -15 % side on, half of the light gone facing away (what the ground gives back).
        float3 lean = lerp(up, c2.xyz, sun * 0.2);
        place *= 1.0 + c6.z * (0.44 * dot(n, lean * rsqrt(max(dot(lean, lean), 1e-6))) - 0.19);
        // it takes more than it gives, and gives no more than the pixel has room for: a sunlit hand burnt white
        place = min(place, max(1.0, 0.88 / max(f.r, max(f.g, f.b))));
        float3 key = lerp(up, c2.xyz, sun);
        key *= rsqrt(max(dot(key, key), 1e-6));
        float low = min(min(place.r, place.g), min(place.b, 1.0));
        keep *= low;                                        // the darker side goes through the blend's alpha
        tint += f * keep * (place / low - 1.0);
        // highlight: from the sun where it reaches the gun, from the sky overhead where it does not (in shade the gun
        // looked flat without one). One soft spot off the wide normals, stronger at grazing angles. No picture of the
        // frame in it: that was the chrome look.
        float3 h = key - v;
        float edge = 0.45 + 0.55 * pow(1.0 - saturate(-dot(v, n)), 3.0);
        float spot = pow(saturate(dot(n, h * rsqrt(max(dot(h, h), 1e-6)))), c6.w) * edge;
        float3 sky = clamp(tex2Dlod(s_tile, float4(ball(up), 0, 0)).rgb / max(luma(mid), 0.08), 0.5, 1.5);
        float3 glow = lerp(sky * 0.5, c5.rgb, sun);
        shine = f * c5.rgb * (ndl * sun * 0.3 * c6.z) + glow * (spot * c4.y * c6.z * 1.4 * keep * (0.5 + 0.5 * luma(albedo)));
    }
    else
    {
        // sun reaching this spot: baked shade shows as a dark area. No sunlight is added: the map has it painted in,
        // and room for more only exists on dark texels, which washed the texture out.
        float3 n = nz.xyz;
        float reach = reach_at(view_pos(uv, z), n);
        float sunny = reach * smoothstep(0.14, 0.42, min(level, luma(f) * 1.5));   // min: sky next to a dark wall is not sun on it
        float ndl = saturate(dot(n, c2.xyz));
        float sun = sunny * min(mask.x, mask.y);
        float3 h = c2.xyz - v;
        h *= rsqrt(max(dot(h, h), 1e-6));
        float fr = 0.06 + 0.94 * pow(1.0 - saturate(dot(c2.xyz, h)), 5.0);
        float gloss = (c6.w + 8.0) * 0.125 * pow(saturate(dot(n, h)), c6.w) * fr;
        gloss *= smoothstep(0.0, 0.15, ndl) * (0.35 + luma(albedo));
        shine = c5.rgb * min(gloss * sun * c4.y * 0.9, 0.7);
        // Shade of a closed in spot, as a ray traced frame has it. It takes away the light that comes from all around,
        // not the sun's own: in full sun less of it stays. And light bounces on inside a corner by the surface's colour
        // (Jimenez 2016): a red corner goes deep red, a white one stays light, none goes dirty grey.
        // Deep and wide, as under the truck or the balcony of a traced frame: where the sun reaches. Indoors the map has
        // the room's shade baked in and the deep one took 8 % of the light out of a corridor. On a caster: as it was.
        float ao = saturate(1.0 - (1.0 - gi.a) * lerp(lerp(3.4, 4.8, reach), 3.2, body) * lerp(1.0, 0.8, sun * smoothstep(0.0, 0.3, ndl)));
        float3 a3 = 2.0404 * albedo - 0.3324, b3 = 0.6417 - 4.7951 * albedo, c3_ = 2.7552 * albedo + 0.6903;
        // half of the fit: all of it leaves next to no shade on bright sand, and the shade is what seats a thing on the ground
        float3 shade = lerp(1.0, lerp(ao, clamp(((ao * a3 + b3) * ao + c3_) * ao, ao, 1.0), 0.5), c4.w);
        // A closed in spot loses the sky's light. The sun's own still lands on it: in full sun it keeps the sun's share
        // (c5.w, off the map's sun against its sky), however closed in. Without this a sunlit box foot went as dark as
        // one in shade ("too dark", 2026-12-21). In a shadow, baked or ours, sun is 0 and the deep shade stays.
        // Two thirds of the way to it, not a hard floor: that cut the shade's slope off flat, a band with an edge, and
        // with no shade left at all the box's colour spill on the sand read as a glow.
        shade = max(shade, lerp(shade, c5.w * sun * smoothstep(0.0, 0.3, ndl), 0.65));
        // out of doors the light left in a closed in spot is the sky's: cooler than the sun next to it
        shade = saturate(1.0 - (1.0 - shade) * lerp(1.0, float3(1.1, 1.0, 0.84), reach));
        keep = min(shade.r, min(shade.g, shade.b));         // the darkest channel goes through the blend's alpha
        tint += f * (shade - keep);
    }
    // shine fills the room left under white and no more: sunlit sand stays sand
    float top = max(f.r, max(f.g, f.b));
    shine *= smoothstep(0.02, lerp(0.75, 0.35, c6.x), 1.0 - top * keep);
    float peak = max(shine.r, max(shine.g, shine.b));
    shine *= min(1.0, max(0.97 - top * keep, 0.0) / max(peak, 1e-3));
    // tint past white turns into a shift of colour: the whole pixel is scaled back under its old peak, by a tenth
    // at most (more would ring a white wall next to a red one with a dark band)
    float3 add = tint + shine, now = f * keep + add;
    float fit = clamp(max(0.97, top * keep) / max(max(now.r, max(now.g, now.b)), 1e-3), 0.9, 1.0);
    float fade = dist_fade(z) * (1.0 - saturate((z - c7.x) * c7.y) * c7.z);
    return float4(add * (fit * fade), lerp(1.0, keep * fit, fade));
}
#endif
