// The map's light replaced ("Replace the map's lighting", maplight.cpp). SOURCE OF RECORD for fx_maplight.h.
// Rebuild after ANY edit (project root):  bash src/features/shaders/fx_maplight_build.sh
// The engine drew the world under a white lightmap, so the frame holds bare textures. Right after the last solid thing,
// before glass and smoke, the map's own triangles are drawn over it once more, onto the same MSAA target with the same
// depth: the colour already there times the light of the place. Each sample is lit by its own surface, so an edge is
// smoothed AFTER the light. (Lighting the smoothed frame drew a bright rim round every prop, 2026-12-22.)
//   PASS 0  vs: the map's own triangles, rows c0..c3 = place -> clip
//   PASS 1  which pixels ARE the world (off the smoothed depth, for PASS 6 only)
//   PASS 2  nothing (sun depth map: depth only)
//   PASS 3  the world's light. Blend: frame * 2 * this
//   PASS 4  one player's / prop's shadow on the world: what is left of the light. Same blend, after PASS 3. It takes the
//           light it stands in and no other: the sun's only where the sun lands (the sun map), the lamps' only their share
//           of the room's light. And it ends at the first wall or floor in that light (s_stop): what lies behind never saw it.
//   PASS 5  things the game lit (models, doors): the user's settings against the map's own light. Same moment, same
//           target, same blend: every sample the world pass left alone (stencil)
//   PASS 6  the shade on them (players' own, contact), on the finished frame
//   PASS 7  PASS 5 for the models alone, by their own measured light, writing how deep into each pixel it may go
//
// PASS 3, 4 (world space)
//   c0 = to the sun, tan(softness)      c1 = 1/map px, uv per unit, units per texel, depth range
//   c2..c4 = place -> sun map u, v, depth units     c5..c7 = place -> light volume u, v, w
//   c8 = sky as the map has it, w: units to read the volume off a surface     c9 = sun as set, w: settings differ from the map's
//   c10 = sky as set   c11 = lamps gain, w: lamp bounce gain   c12 = bounce gain   c13 = light everywhere
//   c14 = fog start, 1/range, most   c15 = fog colour (linear)
//   PASS 4: c16..c18 = place -> tile u, v, depth   c19 = depth range, cap, strength, 1/tile px   c20 = uv per unit, bias, strength of all, tan(softness)
//           c21 = to its light, w: whose shadow (0 the lamps', 1 the sun's, 2 the room's light as a whole)
//           c22 = distance fade start, 1/range, uv of one cell of s_stop, 1/its px
//           c23 = its cell there (x, y), half a texel there less half a tile texel, one texel of the cell (both in tile uv)
// PASS 1, 5, 6 (view space: x right, y up, z forward, units)
//   c0 = zNear, zFar, tan(fovX/2), tan(fovY/2)   c1 = 1/frame w, 1/frame h, units to read the volume off a surface, caster shade alpha (PASS 5: whose go, 0 all / 1 models / 2 the rest)
//   c2 = to the sun   c3 = units per texel of the sun map, 1/its px, uv per unit, tan(softness)   c4..c6 = view -> sun map   c8..c10 = view -> volume
//   c11..c13 = eye's right, up, forward in the world. w: caster shade colour   c14 = sun, map (w: depth range)   c15 = sun, set
//   c16 = sky, map   c17 = sky, set   c18 = lamps gain   c19 = bounce gain   c20 = light everywhere, lamp bounce gain
//   PASS 5: c22 = the second go, the things' own light is on hand (s_world = it, s_mask = its depth), fog start, 1/range
//           c23 = fog colour (linear), most   c14 = the sun the GAME lit things with (none on a map without one)   c21 = to the map's own sun (world), w: ours was moved off it

sampler2D s_first  : register(s0);   // PASS 3, 4: the map's lightmaps less their sun, sqrt(light / 16), a: there is one. PASS 1, 5, 6: depth
sampler3D s_volA   : register(s1);   // sqrt(lamps / 8), a = the map's own sun gets there
sampler2D s_mask   : register(s2);   // PASS 4: the caster's depth tile. PASS 6: caster / contact mask, blurred
sampler3D s_volB   : register(s3);   // way to the lamps, a = sky seen
sampler2D s_stop   : register(s4);   // PASS 4: the world as each caster's light meets it, nearest first. One cell a caster
sampler3D s_volC   : register(s5);   // sqrt(bounce / 4), a = of the lamps
sampler2D s_world  : register(s6);   // PASS 1's
sampler2D s_map    : register(s8);   // the sun's depth map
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
float4 c16 : register(c16);
float4 c17 : register(c17);
float4 c18 : register(c18);
float4 c19 : register(c19);
float4 c20 : register(c20);
float4 c21 : register(c21);
float4 c22 : register(c22);
float4 c23 : register(c23);

#define THING_GAIN 8.0166   // 1 / pow(99 / 255, 2.2): the grey of iv_vm/light ($color2 99 / 255, visuals.cpp), linear
float luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }
float ign(float2 v) { return frac(52.9829189 * frac(dot(v, float2(0.06711056, 0.00583715)))); }
float2 spin(float2 d) { return float2(d.x * -0.73736888 - d.y * 0.67549029, d.x * 0.67549029 + d.y * -0.73736888); }
float3 rows(float4 a, float4 b, float4 c, float3 p) { return float3(dot(a, float4(p, 1)), dot(b, float4(p, 1)), dot(c, float4(p, 1))); }

// what the volume holds at a place, for a surface facing n (world)
struct Room { float3 lamps, bounce, way; float sky, lampBounce, mapSun; };   // way = to the lamps, as long as the light is one-sided
Room room_at(float3 uvw, float3 n)
{
    Room r;
    float4 at = float4(uvw, 0), a = tex3Dlod(s_volA, at), b = tex3Dlod(s_volB, at), c = tex3Dlod(s_volC, at);
    float3 dir = (b.xyz * 255.0 - 127.5) / 127.5;
    r.lamps = a.rgb * a.rgb * 8.0 * (max(dot(dir, n), 0.0) + (1.0 - min(length(dir), 1.0)) * 0.25);
    r.way = dir;
    r.mapSun = a.a;                                          // the map's own sun gets to this place
    r.sky = b.a * (0.5 + 0.5 * n.z);
    float k = 2.0 / (2.0 - b.a);                             // BounceWay: ground under open sky does not light itself
    r.bounce = c.rgb * c.rgb * 4.0 * lerp(1.0, n.z > 0.0 ? k * (1.0 - b.a) : k, abs(n.z));
    r.lampBounce = c.a * c.a * 4.0;
    return r;
}

// ---- the sun's depth map, asked softly (PASS 3, 4: the world. PASS 5: things)
// 1 = nearer to the light than `cut`. Four texels, weighed: a lone compare draws the map's texels as stairs
float near4(sampler2D s, float2 uv, float px, float scale, float cut)
{
    float2 t = uv / px - 0.5, f = frac(t), o = (floor(t) + 0.5) * px;
    float4 b = float4(tex2Dlod(s, float4(o, 0, 0)).r, tex2Dlod(s, float4(o + float2(px, 0), 0, 0)).r,
                      tex2Dlod(s, float4(o + float2(0, px), 0, 0)).r, tex2Dlod(s, float4(o + px, 0, 0)).r);
    b = (b < 0.9999 && b * scale < cut) ? 1.0 : 0.0;
    return lerp(lerp(b.x, b.y, f.x), lerp(b.z, b.w, f.x), f.y);
}
// Share of a light that is blocked. r = place in its map (uv, depth), lean = how the surface's own depth runs across the
// map: without it a wide blur on a slant finds the surface itself in the way.
float blocked(sampler2D s, float3 r, float2 lean, float px, float perUnit, float scale, float eps, float soft, float most, float2 dir0)
{
    float reach = clamp(most * soft * perUnit, 2.0 * px, 0.25), sum = 0.0, cnt = 0.0;
    float2 dir = dir0;
    [loop] for (int i = 0; i < 12; i++)
    {
        float2 d = dir * (reach * sqrt((i + 0.5) / 12.0));
        float b = tex2Dlod(s, float4(r.xy + d, 0, 0)).r;
        dir = spin(dir);
        float w = (b < 0.9999 && b * scale < r.z + dot(lean, d) - eps - 1.0) ? 1.0 : 0.0;
        sum += b * scale * w; cnt += w;
    }
    float rad = clamp((cnt > 0.0 ? max(r.z - sum / cnt, 0.0) : 0.0) * soft * perUnit, 2.0 * px, reach * 1.5), occ = 0.0;
    dir = dir0;
    [loop] for (int k = 0; k < 20; k++)
    {
        float2 d = dir * (rad * sqrt((k + 0.5) / 20.0));
        occ += near4(s, r.xy + d, px, scale, r.z + dot(lean, d) - eps);
        dir = spin(dir);
    }
    return occ / 20.0;
}
// depth per uv along a surface facing n, off the map's rows
float2 lean_of(float3 u, float3 v, float3 w, float3 n, float perUnit) { return clamp(float2(dot(n, u), dot(n, v)) / (perUnit * min(dot(n, w), -0.12)) * -1.0 / perUnit, -5.0 / perUnit, 5.0 / perUnit); }

#if PASS == 0
struct V2P { float4 pos : POSITION; float4 p : TEXCOORD0; float3 n : TEXCOORD1; float2 uv : TEXCOORD2; };
V2P main(float3 p : POSITION, float3 n : NORMAL, float2 uv : TEXCOORD0)
{
    V2P o;
    float4 w = float4(p, 1);
    o.pos = float4(dot(c0, w), dot(c1, w), dot(c2, w), dot(c3, w));
    o.p = float4(p, o.pos.w); o.n = n; o.uv = uv;
    return o;
}

#elif PASS == 1
float linear_z(float d) { return (c0.x * c0.y) / (c0.y - d * (c0.y - c0.x)); }
float4 main(float4 p : TEXCOORD0, float3 n : TEXCOORD1, float2 vpos : VPOS) : COLOR0
{
    float there = linear_z(tex2Dlod(s_first, float4((vpos + 0.5) * c1.xy, 0, 0)).r), z = p.w;
    float slope = abs(ddx(z)) + abs(ddy(z));               // msaa: the depth is one sample's, somewhere in the pixel
    clip(0.15 + z * 0.0008 + min(slope, 4.0 + z * 0.02) - abs(there - z));
    return float4(normalize(n), 1.0);
}

#elif PASS == 2
float4 main() : COLOR0 { return 0.0; }

#elif PASS == 3 || PASS == 4
float4 main(float4 p : TEXCOORD0_centroid, float3 n : TEXCOORD1_centroid, float2 uv : TEXCOORD2_centroid, float2 vpos : VPOS) : COLOR0
{
    n = normalize(n);
    float sa, ca;
    sincos(ign(vpos) * 6.2831853, sa, ca);
    float2 dir = float2(ca, sa);
#if PASS == 4
    float3 t0 = rows(c16, c17, c18, p.xyz);
    clip(min(min(t0.x, t0.y), min(1.0 - t0.x, 1.0 - t0.y)));
    clip(min(t0.z, c19.y - t0.z));
    float face = smoothstep(0.0, 0.25, dot(n, c21.xyz)) * (1.0 - saturate((p.w - c22.x) * c22.y));
    clip(face - 0.004);
    float3 t = rows(c16, c17, c18, p.xyz + n * (c20.y + p.w * 0.0015));
    float2 lean = lean_of(c16.xyz, c17.xyz, c18.xyz, n, c20.x);
    float occ = blocked(s_mask, t, lean, c19.w, c20.x, c19.x, c20.y, c20.w, t.z, dir);
    occ *= c19.z * face * (1.0 - smoothstep(c19.y * 0.85, c19.y, t0.z));
    clip(occ - 0.002);
    // a wall or a floor between the caster and here: the light never got this far, so there is nothing to take away.
    // Four texels of the cell, each up to a texel off: the surface's own slope over that step is not "in the way"
    float2 su = clamp(t.xy + c23.z, c23.w, 1.0 - c23.w);
    occ *= 1.0 - near4(s_stop, (c23.xy + su) * c22.z, c22.w, c19.y, t.z - c20.y - (abs(lean.x) + abs(lean.y)) * c23.w * 1.25);
    clip(occ - 0.002);
    float3 lampPart = 0.0;
    bool ofLamps = c21.w < 0.5;
#else
    bool ofLamps = false;
#endif
    // ---- the room's light: the map's own texels. The volume only says by how much the user's settings change them
    float4 a = tex2Dlod(s_first, float4(uv, 0, 0));
    float3 rest = a.rgb * a.rgb * 16.0;
    [branch] if (c9.w > 0.5 || a.a < 0.5 || ofLamps) {
        Room r = room_at(rows(c5, c6, c7, p.xyz + n * c8.w), n);
        float3 was = c8.rgb * r.sky + r.lamps + r.bounce + r.lampBounce;
        float3 now = c10.rgb * r.sky + r.lamps * c11.rgb + r.bounce * c12.rgb + r.lampBounce * c11.w * c11.rgb;
        rest = a.a < 0.5 ? now : c9.w > 0.5 ? rest * min((now + 0.002) / (was + 0.002), 8.0) : rest;
#if PASS == 4
        // the lamps' share of the light here, per colour, as far as it comes from where the caster's does: a lamp in
        // the next room lights this floor from elsewhere, and light from all around has no side to throw a shadow to
        lampPart = saturate(r.lamps * c11.rgb / max(now, 1e-4)) * smoothstep(0.0, 0.5, dot(r.way / max(length(r.way), 0.05), c21.xyz));
#endif
    }
    // ---- the sun
    float ndl = dot(n, c0.xyz), vis = 0.0;
    [branch] if (ndl > 0.0 && luma(c9.rgb) > 0.0) {
        float3 s = rows(c2, c3, c4, p.xyz + n * (c1.z * (0.5 + sqrt(1.0 - ndl * ndl)) + p.w * 0.0004));
        vis = 1.0 - blocked(s_map, s, lean_of(c2.xyz, c3.xyz, c4.xyz, n, c1.y), c1.x, c1.y, c1.w, 0.4 * c1.z, c0.w, 700.0, dir);
    }
    float3 direct = c9.rgb * (vis * max(ndl, 0.0)), light = direct + rest + c13.rgb;
#if PASS == 4
    // The sun's shadow takes the sun's light, so there is none where the sun does not land (indoors, behind a wall, under
    // a roof). The lamps' takes the lamps' share of the room. The room's own (overcast sky, a map without lamp data) dims
    // all of the room's light, less where the sun outshines it.
    float share = luma(rest) / max(luma(direct) + luma(rest), 1e-4), cast = 1.0 - occ * c20.z;
    bool ofSun = c21.w > 0.5 && c21.w < 1.5;
    clip(ofSun ? luma(direct) - 1e-4 : 1.0);
    float3 left = c13.rgb + (ofSun ? direct * cast + rest
                           : ofLamps ? direct + rest * (1.0 - occ * c20.z * lampPart)
                           : direct + rest * lerp(1.0, cast, share * share));
#else
    float3 left = light; light = 1.0;
#endif
    // fog lies over the light. How much of the colour here is fog needs the texture: ponytail: taken as 0.18 grey
    float fog = saturate((p.w - c14.x) * c14.y) * c14.z;
    float3 haze = c15.rgb * fog;
    float under = 0.18 * (1.0 - fog) + 1e-5;
    return float4(pow(max((left * under + haze) / (light * under + haze), 0.0), 1.0 / 2.2) * 0.5, 1.0);
}

#elif PASS == 5 || PASS == 7
float linear_z(float d) { return (c0.x * c0.y) / (c0.y - d * (c0.y - c0.x)); }
float4 linear_z4(float4 d) { return (c0.x * c0.y) / (c0.y - d * (c0.y - c0.x)); }
float3 view_at(float2 uv, float z) { return float3((uv.x * 2.0 - 1.0) * c0.z, (1.0 - uv.y * 2.0) * c0.w, 1.0) * z; }
// right, left, below, above
float4 four(sampler2D s, float2 uv)
{
    return float4(tex2Dlod(s, float4(uv + float2(c1.x, 0.0), 0, 0)).r, tex2Dlod(s, float4(uv - float2(c1.x, 0.0), 0, 0)).r,
                  tex2Dlod(s, float4(uv + float2(0.0, c1.y), 0, 0)).r, tex2Dlod(s, float4(uv - float2(0.0, c1.y), 0, 0)).r);
}
// Two of them when the models' own light is on hand: PASS 7 = the models (also from the pixels beside their outline, as deep
// as the model lies; the caller marks every sample reached), then PASS 5 with c1.w 2 = what is left, by the pixel's own
// middle: a door, a brush entity. PASS 5 with c1.w 0 = everything, worked out (no model targets this frame).
// Apart, as writing depth makes the card run the whole of it on every pixel of the screen before it may drop a sample.
#if PASS == 7
struct Out5 { float4 c : COLOR0; float d : DEPTH; };
#define DONE(x) { o.c = x; return o; }
Out5 main(float2 uv : TEXCOORD0, float2 vpos : VPOS)
#else
#define DONE(x) return x
float4 main(float2 uv : TEXCOORD0, float2 vpos : VPOS) : COLOR0
#endif
{
    // This runs once a pixel, the frame is anti aliased by the sample: stencil and depth test (the caller's) let it reach
    // only the samples that ARE things. So the pixel must speak for the thing in it, also when its own middle is sky or a
    // wall: on a thing's outline a neighbour that is the thing stands in (else the thing's share of that pixel kept the
    // old light: a rim round every prop). Depth of the four neighbours is asked anyway, for a normal that does not straddle
    // an edge (the step toward the nearer neighbour of each pair: across where two faces meet, or off the outline, a
    // step is not the surface's).
    float2 uvS = uv;
    float raw = tex2Dlod(s_first, float4(uv, 0, 0)).r;
    float4 rn = four(s_first, uv);
    float z = linear_z(raw);
    float4 zn = linear_z4(rn);
    float slope = min(abs(zn.x - z), abs(zn.y - z)) + min(abs(zn.z - z), abs(zn.w - z));
    float own = c22.y > 0.5 ? tex2Dlod(s_mask, float4(uv, 0, 0)).r : 1.0;
    bool mine = own < 0.9999 && abs(linear_z(own) - z) < 0.3 + z * 0.002 + min(slope, 4.0 + z * 0.02);
#if PASS == 7
    [branch] if (!mine) {
        float4 on = four(s_mask, uv);
        // a thing there, and not behind what this pixel's middle shows: a door's edge in front of a model is not that model's
        float4 ok = (on < 0.9999 && abs(linear_z4(on) - zn) < 0.5 + zn * 0.004 && zn < z + 0.5 + z * 0.004) ? 1.0 : 0.0;
        float2 step = ok.x > 0.5 ? float2(c1.x, 0.0) : ok.y > 0.5 ? float2(-c1.x, 0.0) : ok.z > 0.5 ? float2(0.0, c1.y) : float2(0.0, -c1.y);
        [branch] if (ok.x + ok.y + ok.z + ok.w > 0.5) {
            uvS = uv + step;
            raw = ok.x > 0.5 ? rn.x : ok.y > 0.5 ? rn.y : ok.z > 0.5 ? rn.z : rn.w;
            own = ok.x > 0.5 ? on.x : ok.y > 0.5 ? on.y : ok.z > 0.5 ? on.z : on.w;
            mine = true;
            rn = four(s_first, uvS);
            z = linear_z(raw); zn = linear_z4(rn);
        }
    }
    clip(mine ? 0.99985 - raw : -1.0);                       // no model in this pixel, nor beside it
    // How deep into the pixel the light goes (the caller tests "nearer than this", by the sample): as deep as the model lies
    // there and a little more, so a door or the sky behind its outline keeps what it has (a neighbour standing in for a
    // pixel that is all door drew a halo round every model).
    slope = min(abs(zn.x - z), abs(zn.y - z)) + min(abs(zn.z - z), abs(zn.w - z));
    Out5 o;
    float reach = z * 1.02 + 2.0 + 2.0 * min(slope, 4.0 + z * 0.02);
    o.d = min((c0.y / (c0.y - c0.x)) * (1.0 - c0.x / reach), 0.9999);
    o.c = 0.5;
    [branch] if (mine) {
#else
    clip(0.99985 - raw);                                     // sky
    clip(c1.w > 1.5 && mine ? -1.0 : 1.0);                   // a middle that is a model has had its go
    {
#endif
    float3 p = view_at(uvS, z);
    float3 ax = abs(zn.x - z) < abs(zn.y - z) ? view_at(uvS + float2(c1.x, 0.0), zn.x) - p : p - view_at(uvS - float2(c1.x, 0.0), zn.y);
    float3 ay = abs(zn.z - z) < abs(zn.w - z) ? view_at(uvS + float2(0.0, c1.y), zn.z) - p : p - view_at(uvS - float2(0.0, c1.y), zn.w);
    float3 nv = cross(ay, ax);                               // toward the eye
    nv = dot(nv, nv) > 1e-12 ? normalize(nv) : float3(0, 0, -1);
    nv *= dot(nv, p) > 0.0 ? -1.0 : 1.0;
    float3 nw = c11.xyz * nv.x + c12.xyz * nv.y + c13.xyz * nv.z;
    Room r = room_at(rows(c8, c9, c10, p + nv * c1.z), nw);
    // Our sun on it, asked of the sun's map as softly as the world asks (one hard look drew that map's texels on a rock as
    // blocks, wherever a tree's shadow lay on it). A step more off the surface than a wall gets: the thing is in that map
    // itself, as the engine drew it there, and that need not be the very shape the frame shows (another level of detail).
    float ndl = dot(nv, c2.xyz), vis = 0.0;
    [branch] if (ndl > 0.0) {
        float sa, ca;
        sincos(ign(vpos) * 6.2831853, sa, ca);
        float3 l = rows(c4, c5, c6, p + nv * (c3.x * (1.5 + sqrt(1.0 - ndl * ndl)) + p.z * 0.0004) + c2.xyz * 4.0);   // and 4 u toward the sun, whatever the map's texel is
        vis = (1.0 - blocked(s_map, l, lean_of(c4.xyz, c5.xyz, c6.xyz, nv, c3.z), c3.y, c3.z, c14.w, 0.8 * c3.x, c3.w, 700.0, float2(ca, sa))) * ndl;
    }
    // What the game lit carries the MAP's sun (baked into a prop, from the light cache on a player). The sun moved by hand:
    // that one is taken out where it was (the volume knows, a cell wide) and ours laid on where ours lands. A prop in what
    // used to be shade stands in the sun now and must show it, and the other way round.
#if PASS == 7
    float visWas = vis;                                      // moved: read off the thing's own light, below
#else
    float visWas = c21.w > 0.5 ? r.mapSun * saturate(dot(nw, c21.xyz)) : vis;
#endif
    float3 sunWas = c14.rgb * visWas, sunNow = c15.rgb * vis;
    float3 roomWas = c16.rgb * r.sky + r.lamps + r.bounce + r.lampBounce;
    float3 roomNow = c17.rgb * r.sky + r.lamps * c18.rgb + r.bounce * c19.rgb + r.lampBounce * c20.a * c18.rgb + c20.rgb;
    float3 was = sunWas + roomWas + 0.02, now = sunNow + roomNow + 0.02;
    // Better than working out what the game lit a thing with: it was drawn a second time under a plain grey material
    // (visuals.cpp), so its colour there IS that light, baked or from the light cache, and its depth says whose. Where
    // that is on hand (c22.y) only what CHANGED is laid on it: the map's sun out where it lay, ours in where it lands,
    // the room's light by the settings. A prop nothing changed for keeps every bit of its own shading.
    float fog = 0.0;
#if PASS == 7
    {
        float3 e = tex2Dlod(s_world, float4(uvS, 0, 0)).rgb;
        e = e <= 0.04045 ? e / 12.92 : pow((e + 0.055) / 1.055, 2.4);       // the engine writes sRGB
        fog = saturate((z - c22.z) * c22.w) * c23.w;                         // and laid its fog over it
        float3 lit = max(e - c23.rgb * fog, 0.0) / max(1.0 - fog, 0.05) * THING_GAIN;
        float l = luma(lit), room = luma(roomWas) + 0.004;
        if (c21.w < 0.5) {
            // the same sun, only its setting changed. The volume says it lay here, the thing's own light says it never did
            // (another prop's shade, a cell too coarse): believe the thing
            float had = saturate((l / max(luma(sunWas) + room, 1e-3) - 0.3) / 0.3);
            sunWas *= had; sunNow *= had;
        } else {
            // The sun moved: its old light must go, and the old SHADOWS with it. Those are baked by the vertex, the volume
            // is a cell wide: what it says lay here, taken off as a whole, left their pattern on the thing. So the thing's
            // own light says how much sun is in it: all over what the room gives one (0.7: props shade themselves), as far
            // as the volume has the sun anywhere near and the face can have had it. Or the light has: a leaf is lit by a
            // facing its flat card does not show. Measured on vrad's own vertex light, 4 maps: tools/prop_light_compare.py, "verts".
            float most = saturate(r.mapSun * 4.0) * max(saturate(dot(nw, c21.xyz)) + 0.15, saturate(l / room / 1.5 - 1.0));
            float old = luma(c14.rgb);
            sunWas = c14.rgb * (clamp(l - 0.7 * room, 0.0, most * old) / max(old, 1e-3));
        }
        was = lit + 0.004;
        now = max(lit - sunWas + sunNow + roomNow - roomWas, 0.12 * lit) + 0.004;   // the sun gone leaves what the sky gives, never black
    }
#endif
    float under = 0.18 * (1.0 - fog) + 1e-5;
    float3 haze = c23.rgb * fog;
    now = now * under + haze; was = was * under + haze;
    // The blend doubles what is written: one go lifts a thing to twice its bytes, 4.6 times its light. A prop baked in a
    // dark room that our sun now reaches needs more, so a second go (c22.x) lays on the rest, up to 16 times in all.
    float3 g = pow(clamp(now / was, 0.0, 16.0), 1.0 / 2.2), first = min(g, 2.0);
    clip(max(max(abs(g.x - 1.0), abs(g.y - 1.0)), abs(g.z - 1.0)) - 0.004);   // nothing to change: the bytes stay as they are (0.5 is not a byte)
    if (c22.x > 0.5) { clip(max(max(g.x, g.y), g.z) - 2.0001); DONE(float4(g / first * 0.5, 1.0)); }
    DONE(float4(first * 0.5, 1.0));
    }
#if PASS == 7
    return o;
#else
    return 0.5;
#endif
}

#else
float4 main(float2 uv : TEXCOORD0) : COLOR0
{
    clip(0.99985 - tex2Dlod(s_first, float4(uv, 0, 0)).r);
    clip(0.5 - tex2Dlod(s_world, float4(uv, 0, 0)).a);       // the world has its shadows
    float4 m = tex2Dlod(s_mask, float4(uv, 0, 0));
    return float4(lerp(1.0, float3(c11.w, c12.w, c13.w), (1.0 - min(m.r, m.g)) * c1.w) * 0.5, 1.0);
}
#endif
