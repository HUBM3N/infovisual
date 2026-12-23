#pragma once
// The map's light, worked out again (menu: "Replace the map's lighting"). Engine-free half of sunshadow.cpp's relight:
//   MapMesh    the level's drawn faces + terrain as triangles, out of the same bsp lumps ParseSolids reads
//   Bvh        rays through them, for the bake on the workers
//   LightVol   a block of cells over the whole playable map: how much sky a place sees, what the map's lamps give it and
//              from where, and what the surfaces around it give back (one bounce, in their own colours)
// The sun itself is not in here: the GPU draws the mesh once from the sun into one depth map (sunshadow.cpp).
// Nothing depends on what is on the screen. Light is in the lightmap's own unit: 1 = a white lightmap texel.
// Gate test: tests/sunshadow_test.cpp ("maps <dir> score" scores it against vrad's real lightmaps).
#include "sunshadow_math.h"
#include <array>
#include <atomic>
#include <cstddef>

namespace sunsh {

struct Tri { V p[3], n[3]; };           // wound so that cross(p1 - p0, p2 - p0) faces out
struct MapMesh {
    std::vector<Tri> tris;             // what is drawn and lightmapped: world faces, terrain
    std::vector<Tri> solid;            // what stops light, as vrad has it: every side of every opaque world brush (undrawn ones too), terrain
    std::vector<V> refl;               // per solid: the texture's mean colour (texdata reflectivity)
    std::vector<uint8_t> sun;          // per solid: light from the sky gets to it at all = goes into the sun's depth map
    std::vector<Tri> sky;              // sky faces: a ray that meets one sees the sky
    V lo, hi;                          // the playable part's box
    bool hasSkyBox = false;            // a 3D sky room exists (left out of everything here)
    V skyLo, skyHi;                    // where
    std::vector<std::array<float, 6>> luv;   // per tri of `tris`: its corners in its face's lightmap, luxels
    std::vector<int> face;             // per tri of `tris`: which face of the lump
};

// Tree under the world model: leaf index of a point, -1 = data ends
inline int LeafAt(const SolidLumps& l, V p)
{
    if (l.models.size() < 48) return -1;
    int n; memcpy(&n, l.models.data() + 36, 4);
    for (int guard = 0; n >= 0 && guard < 4096; ++guard) {
        if (((size_t)n + 1) * 32 > l.nodes.size()) return -1;
        int e[3]; memcpy(e, l.nodes.data() + (size_t)n * 32, 12);
        if (e[0] < 0 || ((size_t)e[0] + 1) * 20 > l.planes.size()) return -1;
        float q[4]; memcpy(q, l.planes.data() + (size_t)e[0] * 20, 16);
        n = Dot(V{ q[0], q[1], q[2] }, p) - q[3] >= 0.f ? e[1] : e[2];
    }
    return n < 0 ? -1 - n : -1;
}

struct LeafInfo { int contents = 0, area = 0, cluster = -1; V lo, hi; };
inline size_t LeafSize(const SolidLumps& l) { size_t s = l.leafVersion == 0 ? 56 : 32; return l.leafs.size() % s ? 88 - s : s; }
inline bool ReadLeaf(const SolidLumps& l, int i, LeafInfo& o)
{
    const size_t s = LeafSize(l);
    if (i < 0 || ((size_t)i + 1) * s > l.leafs.size()) return false;
    int16_t v[10]; memcpy(v, l.leafs.data() + (size_t)i * s, 20);
    memcpy(&o.contents, v, 4); o.cluster = v[2]; o.area = v[3] & 0x1FF;
    o.lo = { (float)v[4], (float)v[5], (float)v[6] }; o.hi = { (float)v[7], (float)v[8], (float)v[9] };
    return true;
}

// origin of the next entity of a class from `from` on (moved past it). False = none
inline bool FindEntityOrigin(const std::string& ents, const char* cls, V& out, size_t& from)
{
    const std::string want = std::string("\"classname\" \"") + cls + "\"";
    const size_t at = ents.find(want, from);
    if (at == std::string::npos) return false;
    from = at + want.size();
    const size_t open = ents.rfind('{', at), close = ents.find('}', at), o = open == std::string::npos ? open : ents.find("\"origin\" \"", open);
    if (o == std::string::npos || o > close) return false;
    return sscanf(ents.c_str() + o + 10, "%f %f %f", &out.x, &out.y, &out.z) == 3;
}

// Smooth normals of a displacement's grid, out = the side it shows
inline void GridNormals(const std::vector<V>& pts, int size, V side, V flat, std::vector<V>& nrm)
{
    const int row = size + 1;
    nrm.assign(pts.size(), V{});
    for (int i = 0; i < size; ++i) for (int j = 0; j < size; ++j) {
        const size_t a = (size_t)i * row + j, b = a + row, c = b + 1, d = a + 1;
        V q = Cross(pts[c] - pts[a], pts[d] - pts[b]);
        if (Dot(q, side) < 0.f) q = q * -1.f;
        for (size_t k : { a, b, c, d }) nrm[k] = nrm[k] + q;
    }
    for (V& v : nrm) v = Dot(v, v) > 1e-12f ? Norm(v) : flat;
}

struct Bvh {
    struct Node { float lo[3], hi[3]; int first, count; };   // count 0: children at first, first + 1
    std::vector<Node> nodes;
    std::vector<int>  ids;                                    // tri index, bit 30 = a sky face
    std::vector<Tri>  tri;                                    // in ids' order
    static constexpr int k_sky = 1 << 30;

    void Build(const MapMesh& m)
    {
        nodes.clear(); ids.clear(); tri.clear();
        for (size_t i = 0; i < m.solid.size(); ++i) ids.push_back((int)i);
        for (size_t i = 0; i < m.sky.size(); ++i) ids.push_back((int)i | k_sky);
        if (ids.empty()) return;
        const auto of = [&](int id) -> const Tri& { return id & k_sky ? m.sky[id & ~k_sky] : m.solid[id]; };
        nodes.push_back({ {}, {}, 0, (int)ids.size() });
        for (size_t at = 0; at < nodes.size(); ++at) {
            const int first = nodes[at].first, count = nodes[at].count;
            float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f }, cl[3], ch[3];
            memcpy(cl, lo, 12); memcpy(ch, hi, 12);
            for (int i = first; i < first + count; ++i) {
                const Tri& t = of(ids[i]);
                for (int k = 0; k < 3; ++k) {
                    const float a = (&t.p[0].x)[k], b = (&t.p[1].x)[k], c = (&t.p[2].x)[k], mid = a + b + c;
                    lo[k] = (std::min)({ lo[k], a, b, c }); hi[k] = (std::max)({ hi[k], a, b, c });
                    cl[k] = (std::min)(cl[k], mid); ch[k] = (std::max)(ch[k], mid);
                }
            }
            memcpy(nodes[at].lo, lo, 12); memcpy(nodes[at].hi, hi, 12);
            if (count <= 4) continue;
            // cut where rays meet least: 16 slices an axis, box area * tris on both sides (a map is long thin walls, halving by
            // count alone made rays 2 x dearer)
            int ax = -1, cut = 0; float best = 1e30f;
            const auto slice = [&](int id, int k) {
                const Tri& t = of(id);
                return (std::min)(15, (int)(((&t.p[0].x)[k] + (&t.p[1].x)[k] + (&t.p[2].x)[k] - cl[k]) * (16.f / (std::max)(ch[k] - cl[k], 1e-6f))));
            };
            struct Bin { float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f }; int n = 0;
                void Add(const float* l, const float* h, int c) { for (int k = 0; k < 3; ++k) { lo[k] = (std::min)(lo[k], l[k]); hi[k] = (std::max)(hi[k], h[k]); } n += c; }
                float Cost() const { if (!n) return 0.f; const float x = hi[0] - lo[0], y = hi[1] - lo[1], z = hi[2] - lo[2]; return (x * y + y * z + z * x) * n; } };
            for (int k = 0; k < 3; ++k) {
                if (ch[k] - cl[k] < 1e-3f) continue;
                Bin bin[16], left; float lc[16];
                for (int i = first; i < first + count; ++i) {
                    const Tri& t = of(ids[i]); float a[3], b[3];
                    for (int j = 0; j < 3; ++j) { a[j] = (std::min)({ (&t.p[0].x)[j], (&t.p[1].x)[j], (&t.p[2].x)[j] }); b[j] = (std::max)({ (&t.p[0].x)[j], (&t.p[1].x)[j], (&t.p[2].x)[j] }); }
                    bin[slice(ids[i], k)].Add(a, b, 1);
                }
                for (int j = 0; j < 15; ++j) { left.Add(bin[j].lo, bin[j].hi, bin[j].n); lc[j] = left.n ? left.Cost() : 1e30f; }
                Bin right;
                for (int j = 15; j > 0; --j) { right.Add(bin[j].lo, bin[j].hi, bin[j].n); if (right.n && lc[j - 1] + right.Cost() < best) { best = lc[j - 1] + right.Cost(); ax = k; cut = j; } }
            }
            int half = 0;
            if (ax >= 0) half = (int)(std::partition(ids.begin() + first, ids.begin() + first + count, [&](int id) { return slice(id, ax) < cut; }) - ids.begin()) - first;
            if (half <= 0 || half >= count) half = count / 2;
            nodes[at].count = 0; nodes[at].first = (int)nodes.size();
            nodes.push_back({ {}, {}, first, half }); nodes.push_back({ {}, {}, first + half, count - half });
        }
        tri.reserve(ids.size());
        for (int id : ids) tri.push_back(of(id));
    }

    struct Hit { float t = 1e30f; int id = -1; bool back = false; bool sky() const { return id >= 0 && (id & k_sky); } };
    // First thing on p + d * t, t < far. any: stop at the first solid one found (is something in the way), sky faces not asked.
    Hit Trace(V p, V d, float far_, bool any) const
    {
        Hit h; h.t = far_;
        if (nodes.empty()) return h;
        const float o[3] = { p.x, p.y, p.z }, dv[3] = { d.x, d.y, d.z };
        float inv[3]; for (int k = 0; k < 3; ++k) inv[k] = 1.f / (std::fabs(dv[k]) > 1e-9f ? dv[k] : (dv[k] < 0.f ? -1e-9f : 1e-9f));
        const auto box = [&](const Node& n) {
            float a = 0.f, b = h.t;
            for (int k = 0; k < 3; ++k) {
                const float u = (n.lo[k] - o[k]) * inv[k], v = (n.hi[k] - o[k]) * inv[k];
                a = (std::max)(a, (std::min)(u, v)); b = (std::min)(b, (std::max)(u, v));
            }
            return a <= b ? a : 1e30f;
        };
        constexpr int k_stack = 128;                       // a tree this deep needs a map made to be one
        int stack[k_stack], top = 0;
        stack[top++] = 0;
        while (top) {
            const Node& n = nodes[stack[--top]];
            if (box(n) >= 1e30f) continue;
            if (!n.count) {
                const float a = box(nodes[n.first]), b = box(nodes[n.first + 1]);
                const bool swap = b < a;                       // nearer child last on the stack = first out
                if (top + 2 > k_stack) continue;
                if ((swap ? a : b) < 1e30f) stack[top++] = n.first + !swap;
                if ((swap ? b : a) < 1e30f) stack[top++] = n.first + swap;
                continue;
            }
            for (int i = n.first; i < n.first + n.count; ++i) {
                if (any && (ids[i] & k_sky)) continue;
                const Tri& t = tri[i];
                const V e1 = t.p[1] - t.p[0], e2 = t.p[2] - t.p[0], q = Cross(d, e2);
                const float det = Dot(e1, q);
                if (std::fabs(det) < 1e-9f) continue;
                const float f = 1.f / det;
                const V s = p - t.p[0];
                const float u = f * Dot(s, q);
                if (u < 0.f || u > 1.f) continue;
                const V r = Cross(s, e1);
                const float v = f * Dot(d, r);
                if (v < 0.f || u + v > 1.f) continue;
                const float at = f * Dot(e2, r);
                if (at <= 0.01f || at >= h.t) continue;
                h.t = at; h.id = ids[i]; h.back = det < 0.f;
                if (any) return h;
            }
        }
        return h;
    }
};

// One convex brush side: a big square on its plane, cut by all the others. Empty = nothing left.
inline void SideWinding(const std::vector<float>& planes, size_t side, std::vector<V>& w, std::vector<V>& tmp)
{
    const float* q = &planes[side * 4];
    const V n{ q[0], q[1], q[2] }, t = Norm(std::fabs(n.z) > 0.7f ? Cross(n, V{ 1.f, 0.f, 0.f }) : Cross(n, V{ 0.f, 0.f, 1.f })), u = Cross(n, t), c = n * q[3];
    constexpr float k_big = 60000.f;
    w = { c - t * k_big - u * k_big, c + t * k_big - u * k_big, c + t * k_big + u * k_big, c - t * k_big + u * k_big };
    for (size_t o = 0; o < planes.size() / 4 && !w.empty(); ++o) {
        if (o == side) continue;
        const float* k = &planes[o * 4];
        const V m{ k[0], k[1], k[2] };
        tmp.clear();
        for (size_t i = 0; i < w.size(); ++i) {
            const V& a = w[i], & b = w[(i + 1) % w.size()];
            const float da = Dot(m, a) - k[3], db = Dot(m, b) - k[3];
            if (da <= 0.02f) tmp.push_back(a);
            if ((da > 0.02f) != (db > 0.02f)) tmp.push_back(a + (b - a) * ((da - 0.02f) / (da - db)));
        }
        w.swap(tmp);
        if (w.size() < 3) w.clear();
    }
}

// Textures that are lamps, from the light lump: per texinfo, 1 = some surface light hangs on it (dworldlight_t.texinfo)
inline std::vector<uint8_t> GlowTextures(const uint8_t* d, size_t n, int version)
{
    std::vector<uint8_t> out;
    size_t stride = version >= 1 ? 100 : 88;
    if (n % stride && n % (188 - stride) == 0) stride = 188 - stride;
    for (size_t at = 0; at + stride <= n; at += stride) {
        int type, tex; memcpy(&type, d + at + stride - 48, 4); memcpy(&tex, d + at + stride - 8, 4);
        if (type != emitSurface || tex < 0 || tex > 0xFFFF) continue;
        if ((size_t)tex >= out.size()) out.resize((size_t)tex + 1, 0);
        out[tex] = 1;
    }
    return out;
}

// A sky face lies between this triangle and the sun (sky: a Bvh of the sky faces alone): the sun's ray from it ends as
// vrad's must. The middle, then a little in from each corner.
inline bool UnderSky(const Bvh& sky, const Tri& q, V sunDir)
{
    const V c = (q.p[0] + q.p[1] + q.p[2]) * (1.f / 3.f), to = sunDir * -1.f;
    for (int i = -1; i < 3; ++i) {
        const Bvh::Hit h = sky.Trace(i < 0 ? c : q.p[i] + (c - q.p[i]) * 0.05f, to, 1e6f, false);
        if (h.id >= 0 && !h.back) return true;
    }
    return false;
}
// Past this place, along the light, the sun enters the map through a sky face (sky: a Bvh of the sky faces alone)
inline bool SkyDeeper(const Bvh& sky, V p, V sunDir)
{
    for (int i = 0; i < 64; ++i) {
        const Bvh::Hit h = sky.Trace(p, sunDir, 1e6f, false);
        if (h.id < 0) return false;
        if (h.back) return true;                            // met from its outer side
        p = p + sunDir * (h.t + 0.5f);
    }
    return false;
}
// Does this triangle belong in the sun's depth map / may the sun's map be asked for it. Yes under the sky. Not when it
// stands outside and the map lies deeper on its ray: it would shade what vrad's ray, ending at the sky, never met. Else
// (a room behind the far sky wall, under rock: nothing of the map behind it) yes again: its roof must shade its floor.
inline bool SunSide(const Bvh& sky, const Tri& q, V sunDir)
{
    return UnderSky(sky, q, sunDir) || !SkyDeeper(sky, (q.p[0] + q.p[1] + q.p[2]) * (1.f / 3.f), sunDir);
}

// The level, from the lumps. sunDir: where the sun's light goes. False = nothing usable.
// glow: per texinfo, a texture the map uses as a lamp (GlowTextures): it shines by itself, like an unlit one it is not in `tris`.
inline bool BuildMesh(const SolidLumps& l, const std::string& texdata, const std::string& ents, V sunDir, MapMesh& out, const std::vector<uint8_t>* glow = nullptr)
{
    out = {};
    const size_t nFaces = l.faces.size() / 56, nSurf = l.surfEdges.size() / 4, nEdges = l.edges.size() / 4, nPts = l.points.size() / 12, nTex = l.texinfo.size() / 72, nPlanes = l.planes.size() / 20;
    if (!nFaces || l.models.size() < 48) return false;
    int span[2]; memcpy(span, l.models.data() + 40, 8);     // the world model's faces: doors are other models and keep their own light

    // Areas (what areaportals part): the 3D sky's room is one, mappers keep a few closed rooms far outside too. The map is
    // the biggest one, those with a spawn point, and whatever touches these.
    struct Area { V lo{ 1e30f, 1e30f, 1e30f }, hi{ -1e30f, -1e30f, -1e30f }; int leaves = 0; bool in = false; };
    std::vector<Area> areas(512);
    const auto grow = [](V& lo, V& hi, V a, V b) {
        lo = { (std::min)(lo.x, a.x), (std::min)(lo.y, a.y), (std::min)(lo.z, a.z) };
        hi = { (std::max)(hi.x, b.x), (std::max)(hi.y, b.y), (std::max)(hi.z, b.z) };
    };
    const auto touch = [](V alo, V ahi, V lo, V hi, float r) {
        return alo.x < hi.x + r && alo.y < hi.y + r && alo.z < hi.z + r && ahi.x > lo.x - r && ahi.y > lo.y - r && ahi.z > lo.z - r;
    };
    LeafInfo li;
    for (int i = 0; ReadLeaf(l, i, li); ++i) if (li.cluster >= 0 && !(li.contents & 1)) { grow(areas[li.area].lo, areas[li.area].hi, li.lo, li.hi); ++areas[li.area].leaves; }
    V at; size_t from = 0;
    int skyArea = -1;
    if (FindEntityOrigin(ents, "sky_camera", at, from) && ReadLeaf(l, LeafAt(l, at), li) && li.area > 0) skyArea = li.area;
    out.hasSkyBox = skyArea > 0;
    if (out.hasSkyBox) { out.skyLo = areas[skyArea].lo; out.skyHi = areas[skyArea].hi; }
    size_t top = 0;
    for (size_t i = 0; i < areas.size(); ++i) if ((int)i != skyArea && areas[i].leaves > areas[top].leaves) top = i;
    areas[top].in = areas[top].leaves > 0;
    const auto spread = [&] {
        for (bool more = true; more;) {
            more = false;
            for (size_t i = 0; i < areas.size(); ++i) if (!areas[i].in && areas[i].leaves && (int)i != skyArea)
                for (const Area& o : areas) if (o.in && touch(o.lo, o.hi, areas[i].lo, areas[i].hi, 32.f)) { areas[i].in = more = true; break; }
        }
        out.lo = { 1e30f, 1e30f, 1e30f }; out.hi = { -1e30f, -1e30f, -1e30f };
        for (const Area& a : areas) if (a.in) grow(out.lo, out.hi, a.lo, a.hi);
    };
    spread();
    // a far spawn room joins if the box does not blow up for it (koth_viaduct's Halloween room is 14000 u away: cells of
    // 178 u for the whole map). Who stands outside the box keeps the game's light (sunshadow.cpp asks).
    for (from = 0; FindEntityOrigin(ents, "info_player_teamspawn", at, from);)
        if (ReadLeaf(l, LeafAt(l, at + V{ 0.f, 0.f, 8.f }), li) && li.area != skyArea && areas[li.area].leaves && !areas[li.area].in) {
            V lo = out.lo, hi = out.hi; grow(lo, hi, areas[li.area].lo, areas[li.area].hi);
            const V a = hi - lo, b = out.hi - out.lo;
            if (a.x * a.y * a.z < b.x * b.y * b.z * 3.f) { areas[li.area].in = true; spread(); }
        }
    const bool boxed = out.hi.x > out.lo.x;                   // no leaf data: everything counts
    const auto inSky = [&](const V* p, size_t n) {
        V c; for (size_t i = 0; i < n; ++i) c = c + p[i] * (1.f / n);
        return out.hasSkyBox && touch(c, c, areas[skyArea].lo, areas[skyArea].hi, 1.f);
    };
    const auto outside = [&](const V* p, size_t n, float slack) {
        V lo = p[0], hi = p[0], c; for (size_t i = 0; i < n; ++i) { grow(lo, hi, p[i], p[i]); c = c + p[i] * (1.f / n); }
        if (boxed && !touch(lo, hi, out.lo, out.hi, slack)) return true;
        return out.hasSkyBox && touch(c, c, areas[skyArea].lo, areas[skyArea].hi, slack);
    };
    const auto turned = [](Tri t, V face, Tri& o) {
        const V n = Cross(t.p[1] - t.p[0], t.p[2] - t.p[0]);
        if (!(Dot(n, n) > 1e-4f)) return false;
        for (const V& p : t.p) if (!(Dot(p, p) < 1e10f)) return false;   // junk in the file: the tree's slices would overflow
        if (Dot(n, face) < 0.f) { std::swap(t.p[1], t.p[2]); std::swap(t.n[1], t.n[2]); }
        o = t;
        return true;
    };
    const auto texture = [&](int ti, int& flags, V& refl) {
        int tex[2] = { 0, -1 };
        if (ti >= 0 && (size_t)ti < nTex) memcpy(tex, l.texinfo.data() + (size_t)ti * 72 + 64, 8);
        flags = tex[0]; refl = { 0.35f, 0.35f, 0.35f };
        if (tex[1] < 0 || ((size_t)tex[1] + 1) * 32 > texdata.size()) return;
        memcpy(&refl, texdata.data() + (size_t)tex[1] * 32, 12);
        if (!std::isfinite(refl.x + refl.y + refl.z)) refl = { 0.35f, 0.35f, 0.35f };
        refl = { std::clamp(refl.x, 0.f, 0.9f), std::clamp(refl.y, 0.f, 0.9f), std::clamp(refl.z, 0.f, 0.9f) };
    };
    V flo{ 1e30f, 1e30f, 1e30f }, fhi{ -1e30f, -1e30f, -1e30f };
    std::vector<V> pts, nrm, tmp;
    Tri t;
    // a drawn tri with its lightmap corners. `turned` may have swapped two of them: found again by place
    const auto draw = [&](const Tri& d, int fi, const V* from, const float (*uv)[2]) {
        std::array<float, 6> o{};
        for (int k = 0; k < 3; ++k) for (int j = 0; j < 3; ++j) if (d.p[k].x == from[j].x && d.p[k].y == from[j].y && d.p[k].z == from[j].z) { o[k * 2] = uv[j][0]; o[k * 2 + 1] = uv[j][1]; break; }
        out.tris.push_back(d); out.luv.push_back(o); out.face.push_back(fi);
    };
    for (int fi = (std::max)(span[0], 0); fi < span[0] + span[1] && (size_t)fi < nFaces; ++fi) {
        const char* f = l.faces.data() + (size_t)fi * 56;
        uint16_t plane; int firstEdge; int16_t s[3];         // edges, texinfo, dispinfo
        memcpy(&plane, f, 2); memcpy(&firstEdge, f + 4, 4); memcpy(s, f + 8, 6);
        if (s[1] < 0 || (size_t)s[1] >= nTex || firstEdge < 0 || s[0] < 3 || (size_t)firstEdge + (size_t)s[0] > nSurf || plane >= nPlanes) continue;
        int flags; V refl;
        texture(s[1], flags, refl);
        const bool sky = (flags & 0x6) != 0;
        if (!sky && (flags & (0x8 | 0x40 | 0x80 | 0x100 | 0x200))) continue;   // water, trigger, nodraw, hint, skip
        float pn[3]; memcpy(pn, l.planes.data() + (size_t)plane * 20, 12);
        const V n = V{ pn[0], pn[1], pn[2] };   // the face's own way already (vrad reads it so). Its `side` byte only says which of a plane pair it is
        if (!sky && ((flags & 0x400) || (glow && (size_t)s[1] < glow->size() && (*glow)[s[1]]))) continue;   // SURF_NOLIGHT
        if (s[2] >= 0) {                                     // terrain: its grid stands in for the flat face
            int size = 0; V side;
            if (sky || !DispGrid(l, (size_t)s[2], pts, size, side)) continue;
            const int row = size + 1;
            GridNormals(pts, size, side, n, nrm);
            int lm[2]; memcpy(lm, f + 36, 8);                // lightmap size less one: the grid's rows run along v, its columns along u
            const auto quad = [&](int i, int j, int k) { static const int o[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } }; return (size_t)(i + o[k][0]) * row + j + o[k][1]; };
            for (int i = 0; i < size; ++i) for (int j = 0; j < size; ++j) {
                static const int split[2][2][3] = { { { 0, 1, 2 }, { 0, 2, 3 } }, { { 0, 1, 3 }, { 1, 2, 3 } } };   // the engine's grid turns the cut every quad
                for (const auto& tr : split[(i + j) & 1]) {
                    V from[3]; float uv[3][2];
                    for (int k = 0; k < 3; ++k) {
                        const size_t q = quad(i, j, tr[k]);
                        from[k] = t.p[k] = pts[q]; t.n[k] = nrm[q];
                        uv[k][0] = 0.5f + (float)(q % row) / size * lm[0]; uv[k][1] = 0.5f + (float)(q / row) / size * lm[1];
                    }
                    if (!turned(t, t.n[0] + t.n[1] + t.n[2], t)) continue;
                    if (outside(t.p, 3, 1.f)) { if (!inSky(t.p, 3)) draw(t, fi, from, uv); continue; }
                    for (const V& p : t.p) grow(flo, fhi, p, p);
                    draw(t, fi, from, uv); out.solid.push_back(t); out.refl.push_back(refl); out.sun.push_back(1);
                }
            }
            continue;
        }
        pts.clear();
        for (int k = 0; k < s[0]; ++k) {
            int se; memcpy(&se, l.surfEdges.data() + ((size_t)firstEdge + k) * 4, 4);
            const size_t e = (size_t)(se < 0 ? -(long long)se : se);
            if (e >= nEdges) { pts.clear(); break; }
            uint16_t v; memcpy(&v, l.edges.data() + e * 4 + (se < 0 ? 2 : 0), 2);
            if (v >= nPts) { pts.clear(); break; }
            V p; memcpy(&p, l.points.data() + (size_t)v * 12, 12);
            if (!std::isfinite(Dot(p, p))) { pts.clear(); break; }
            pts.push_back(p);
        }
        if (pts.size() < 3) continue;
        // past the box: drawn white like all others, so it is matched and gets the rim's light. It shapes nothing else
        const bool far_ = outside(pts.data(), pts.size(), 1.f);
        if (far_ && (sky || inSky(pts.data(), pts.size()))) continue;
        float lv[2][4]; int mins[2];
        memcpy(lv, l.texinfo.data() + (size_t)s[1] * 72 + 32, 32); memcpy(mins, f + 28, 8);
        for (size_t k = 2; k < pts.size(); ++k) {
            const V from[3] = { pts[0], pts[k - 1], pts[k] };
            float uv[3][2];
            for (int j = 0; j < 3; ++j) for (int a = 0; a < 2; ++a) uv[j][a] = Dot(from[j], V{ lv[a][0], lv[a][1], lv[a][2] }) + lv[a][3] - mins[a] + 0.5f;
            if (!turned(Tri{ { pts[0], pts[k - 1], pts[k] }, { n, n, n } }, n, t)) continue;
            if (sky) { out.sky.push_back(t); continue; }
            if (!far_) for (const V& p : t.p) grow(flo, fhi, p, p);
            draw(t, fi, from, uv);
        }
    }
    if (flo.x > fhi.x || out.tris.empty()) return false;

    // the walls as vrad's rays have them (utils/vrad AddBrushesForRayTrace)
    std::vector<uint8_t> world;
    if (WorldBrushes(l, world)) {
        // brush entities the mapper lets throw baked shadows too
        std::vector<V> moved(world.size());
        for (size_t k = 0; (k = ents.find("\"vrad_brush_cast_shadows\" \"1\"", k)) != std::string::npos; ++k) {
            const size_t open = ents.rfind('{', k), close = ents.find('}', k);
            if (open == std::string::npos || close == std::string::npos) break;
            const std::string e = ents.substr(open, close - open);
            const size_t m = e.find("\"model\" \"*"), o = e.find("\"origin\" \"");
            int model = 0; V by;
            if (m == std::string::npos || sscanf(e.c_str() + m + 10, "%d", &model) != 1 || model <= 0) continue;
            if (o != std::string::npos) sscanf(e.c_str() + o + 10, "%f %f %f", &by.x, &by.y, &by.z);
            std::vector<uint8_t> own;
            if (!WorldBrushes(l, own, (size_t)model)) continue;
            for (size_t b = 0; b < own.size(); ++b) if (own[b] && !world[b]) { world[b] = 1; moved[b] = by; }
        }
        std::vector<float> planes; std::vector<int> tex;
        for (size_t b = 0; b < world.size(); ++b) {
            int h[3]; memcpy(h, l.brushes.data() + b * 12, 12);   // first side, sides, contents
            if (!world[b] || !(h[2] & (0x1 | 0x80 | 0x4000)) || h[0] < 0 || h[1] < 4 || h[1] > 256 || ((size_t)h[0] + h[1]) * 8 > l.sides.size()) continue;   // MASK_OPAQUE
            planes.clear(); tex.clear();
            bool skyBrush = false, ok = true;
            for (int k = 0; k < h[1]; ++k) {
                int16_t s[4]; memcpy(s, l.sides.data() + ((size_t)h[0] + k) * 8, 8);   // plane, texinfo, dispinfo, bevel
                if ((uint16_t)s[0] >= nPlanes) { ok = false; break; }
                if (s[3] & 0xFF) continue;
                float q[4]; memcpy(q, l.planes.data() + (size_t)(uint16_t)s[0] * 20, 16);
                q[3] += Dot(V{ q[0], q[1], q[2] }, moved[b]);
                ok &= std::isfinite(q[0] + q[1] + q[2] + q[3]);
                int flags; V refl; texture(s[1], flags, refl);
                skyBrush |= (flags & 0x6) != 0;
                planes.insert(planes.end(), q, q + 4);
                tex.push_back(s[2] > 0 || (flags & 0x6) ? -2 : s[1]);   // terrain's flat base and sky stop nothing
            }
            if (!ok) continue;
            for (size_t k = 0; k < tex.size(); ++k) {
                if (tex[k] == -2) continue;
                SideWinding(planes, k, pts, tmp);
                if (pts.size() < 3 || outside(pts.data(), pts.size(), 64.f)) continue;
                const V n{ planes[k * 4], planes[k * 4 + 1], planes[k * 4 + 2] };
                int flags; V refl; texture(tex[k], flags, refl);
                for (size_t i = 2; i < pts.size(); ++i) {
                    if (!turned(Tri{ { pts[0], pts[i - 1], pts[i] }, { n, n, n } }, n, t)) continue;
                    out.solid.push_back(t); out.refl.push_back(refl); out.sun.push_back(!skyBrush);
                }
            }
        }
    }
    if (!boxed) { out.lo = flo; out.hi = fhi; }
    // no higher or wider than what is drawn: the air under a tall sky needs no cells
    out.lo = { (std::max)(out.lo.x, flo.x - 64.f), (std::max)(out.lo.y, flo.y - 64.f), (std::max)(out.lo.z, flo.z - 64.f) };
    out.hi = { (std::min)(out.hi.x, fhi.x + 64.f), (std::min)(out.hi.y, fhi.y + 64.f), (std::min)(out.hi.z, fhi.z + 64.f) };

    // A room that stands in the void beside the map (spawn rooms, a second stage) shades nothing of it: vrad's sun ray
    // ends at the sky, one depth map from the sun does not know where that is. So what stands outside the sky with the
    // map deeper on its ray is left out (SunSide). Not everything outside, as it once was: a fort behind the far sky
    // wall lost its own roof and the sun lit its rooms (ctf_2fort: a fifth of all faces turned to the sun, 2026-12-23).
    if (!out.sky.empty()) {
        MapMesh only; only.sky = out.sky;
        Bvh b; b.Build(only);
        for (size_t i = 0; i < out.solid.size(); ++i) if (out.sun[i]) out.sun[i] = SunSide(b, out.solid[i], sunDir);
    }
    return true;
}

// A ray with no sky face on it never brought sun: vrad's ray must END at the sky. The sun's depth map starts as "all in
// the way" and the sky faces turned to the light open their rays (maplight.cpp MapLight_Ready). n: a sky face's normal
inline bool SkyOpens(V n, V sunDir) { return Dot(n, sunDir) > 0.f; }

// Static props (game lump 'sprp', unpacked), in the lump's order = the engine's. skip: throws no sun shadow -- the mapper
// said so, it stands in the 3D sky's room, or no sky lies between it and the sun.
struct PropInfo { V at; bool skip; };
inline std::vector<PropInfo> ReadProps(const std::string& s, const MapMesh& m, V sunDir)
{
    std::vector<PropInfo> out;
    size_t at = 0; int n = 0;
    const auto count = [&](size_t item) {                    // a counted list; false = the lump ends first
        if (at + 4 > s.size()) return false;
        memcpy(&n, s.data() + at, 4); at += 4;
        return n >= 0 && (size_t)n <= (s.size() - at) / item;
    };
    if (!count(128)) return out;
    at += (size_t)n * 128;                                  // model names
    if (!count(2)) return out;
    at += (size_t)n * 2;                                    // leafs
    if (!count(56) || !n || (s.size() - at) % n) return out;
    const size_t size = (s.size() - at) / n;                // 56 (version 4) .. 76, the part read here never moved
    MapMesh only; only.sky = m.sky;
    Bvh b; if (!m.sky.empty()) b.Build(only);
    for (int i = 0; i < n; ++i) {
        PropInfo p; memcpy(&p.at, s.data() + at + i * size, 12);
        const V q = p.at + V{ 0.f, 0.f, 16.f };
        p.skip = ((uint8_t)s[at + i * size + 31] & 0x10) != 0;   // STATIC_PROP_NO_SHADOW
        if (m.hasSkyBox && q.x > m.skyLo.x && q.y > m.skyLo.y && q.z > m.skyLo.z && q.x < m.skyHi.x && q.y < m.skyHi.y && q.z < m.skyHi.z) p.skip = true;
        if (!p.skip && !m.sky.empty()) { const Bvh::Hit h = b.Trace(q, sunDir * -1.f, 1e6f, false); p.skip = h.id < 0 || h.back; }
        out.push_back(p);
    }
    return out;
}

// ---- the light volume
// a = lamps rgb + the map's own sun gets here (every cell), b = the way to them (length = how one-sided) + sky seen, c = bounce of sun and sky rgb + of the lamps (luma).
// Light is stored as sqrt(x / range): 8 bits hold a dim room and a sunlit yard.
constexpr float k_lvLamp = 8.f, k_lvBounce = 4.f;
struct LightVol {
    int nx = 0, ny = 0, nz = 0;
    V org;                        // centre of cell 0
    float cell = 64.f;
    std::vector<uint8_t> a, b, c; // BGRA bytes, as the GPU takes them
    std::vector<uint8_t> open;    // 1 = baked, 3 = filled from its neighbours (FillWalls). SizeVol: 2 = asked for, a surface is near; high air is never read
    size_t Cells() const { return (size_t)nx * ny * nz; }
    size_t At(int x, int y, int z) const { return ((size_t)z * ny + y) * nx + x; }
    V Mid(int x, int y, int z) const { return org + V{ x * cell, y * cell, z * cell }; }
};
inline uint8_t LvByte(float x, float range) { return (uint8_t)(std::sqrt(std::clamp(x / range, 0.f, 1.f)) * 255.f + 0.5f); }
inline float LvUnits(uint8_t v, float range) { const float f = v / 255.f; return f * f * range; }
inline uint8_t LvSigned(float x) { return (uint8_t)(std::clamp(x * 0.5f + 0.5f, 0.f, 1.f) * 255.f + 0.5f); }

constexpr float k_lvCells = 1.0e6f;
inline void SizeVol(const MapMesh& m, LightVol& v)
{
    const V e = m.hi - m.lo + V{ 0.f, 0.f, 60.f };              // air over the highest roof, or its light is read out of the roof
    v.cell = (std::max)(40.f, std::cbrt(e.x * e.y * e.z / k_lvCells));
    v.cell = (std::max)({ v.cell, e.x / 254.f, e.y / 254.f, e.z / 254.f });
    v.nx = (int)(e.x / v.cell) + 1; v.ny = (int)(e.y / v.cell) + 1; v.nz = (int)(e.z / v.cell) + 1;
    v.org = m.lo + V{ e.x - (v.nx - 1) * v.cell, e.y - (v.ny - 1) * v.cell, e.z - (v.nz - 1) * v.cell } * 0.5f;
    v.a.assign(v.Cells() * 4, 0); v.b.assign(v.Cells() * 4, 128); v.c.assign(v.Cells() * 4, 0); v.open.assign(v.Cells(), 0);
    for (const Tri& t : m.tris) {
        int lo[3], hi[3]; const int n[3] = { v.nx, v.ny, v.nz };
        for (int k = 0; k < 3; ++k) {
            const float a = (&t.p[0].x)[k], b = (&t.p[1].x)[k], c = (&t.p[2].x)[k], o = (&v.org.x)[k];
            lo[k] = (std::max)(0, (int)std::floor(((std::min)({ a, b, c }) - o) / v.cell) - 1);
            hi[k] = (std::min)(n[k] - 1, (int)std::ceil(((std::max)({ a, b, c }) - o) / v.cell) + 1);
        }
        const V q = Norm(Cross(t.p[1] - t.p[0], t.p[2] - t.p[0]));
        for (int z = lo[2]; z <= hi[2]; ++z) for (int y = lo[1]; y <= hi[1]; ++y) for (int x = lo[0]; x <= hi[0]; ++x) {
            const float d = Dot(v.Mid(x, y, z) - t.p[0], q);      // the filter reads 0.6 cells out from the face, + a cell's diagonal
            if (d > -v.cell && d < v.cell * 2.3f) v.open[v.At(x, y, z)] = 2;
        }
    }
}

// even spread over the sphere, the same for every cell: grain in a volume shows as blotches, a small steady error does not
inline V Spread(int i, int n)
{
    const float z = 1.f - (2.f * i + 1.f) / n, r = std::sqrt((std::max)(1.f - z * z, 0.f)), a = 2.39996323f * i;
    return { r * std::cos(a), r * std::sin(a), z };
}

struct LightSrc { std::vector<MapLight> lamps; V sun, sky, sunDir, mapSun, mapDir; };   // map*: the sun its lightmaps were made with   // sun, sky: colour * power, lightmap units

inline V RawColor(const MapLight& m)
{
    const float l = m.color.x * 0.299f + m.color.y * 0.587f + m.color.z * 0.114f;
    return m.color * (m.power / (std::max)(l, 1e-6f));
}

// The most a lamp can give at a distance, whichever way it points
inline float LightTop(const MapLight& m, float d)
{
    if (m.type == emitSurface) return m.power / (std::max)(d * d, 1.f);
    if (m.radius > 0.f && d > m.radius) return 0.f;
    const float a = m.c + m.l * d + m.q * d * d;
    return a > 1e-6f ? m.power / a : m.power;
}

// First round, one slab of cells: which are air, the sky they see, the lamps that reach them.
inline void BakeDirect(const SolidLumps* tree, const Bvh& bvh, const LightSrc& src, LightVol& v, int z)
{
    constexpr int k_n = 32, k_block = 12;
    std::vector<MapLight> near_;
    for (int by = 0; by < v.ny; by += k_block) for (int bx = 0; bx < v.nx; bx += k_block) {
    near_.clear();                                        // the lamps that could count here: 1700 on ctf_2fort, a few dozen near one block
    {
        const V lo = v.Mid(bx, by, z), hi = v.Mid(bx + k_block - 1, by + k_block - 1, z);
        for (const MapLight& m : src.lamps) {
            const V n{ std::clamp(m.pos.x, lo.x, hi.x), std::clamp(m.pos.y, lo.y, hi.y), std::clamp(m.pos.z, lo.z, hi.z) };
            if (LightTop(m, Len(n - m.pos)) > 0.003f) near_.push_back(m);
        }
    }
    for (int y = by; y < (std::min)(by + k_block, v.ny); ++y) for (int x = bx; x < (std::min)(bx + k_block, v.nx); ++x) {
        const V p = v.Mid(x, y, z);
        const size_t at = v.At(x, y, z);
        // Does the MAP's own sun get here: every cell, high air too (a prop's top, a player on a roof). What the game lit
        // (props, players) carries that sun; with the sun moved by hand the shader takes it out again by this.
        v.a[at * 4 + 3] = bvh.Trace(p, Len(src.mapDir) > 0.5f ? src.mapDir * -1.f : V{ 0.f, 0.f, 1.f }, 1e6f, false).sky() ? 255 : 0;   // no sun in the map: straight up, never read
        if (!v.open[at]) continue;
        v.open[at] = 0;
        LeafInfo li;
        if (tree && ReadLeaf(*tree, LeafAt(*tree, p), li) && ((li.contents & 1) || li.cluster < 0)) continue;
        int back = 0; float sky = 0.f;
        for (int i = 0; i < k_n; ++i) {
            if (i == 8 && back >= 7) break;
            const Bvh::Hit h = bvh.Trace(p, Spread(i * 13 % k_n, k_n), 1e6f, false);   // * 13: the first eight already look all around
            if (h.sky()) sky += Spread(i * 13 % k_n, k_n).z > 0.f;
            else if (h.id < 0 || h.back) ++back;
        }
        if (back > k_n / 3) continue;                     // inside something, or out in the void
        v.open[at] = 1;
        LampPick pk; PickLamps(near_, p, pk);
        V sum, dir; float power = 0.f;
        for (int i = 0; i < pk.n; ++i) {
            const MapLight& m = near_[pk.idx[i]];
            const V d = p - m.pos;
            const float len = (std::max)(Len(d), 1.f);
            // from the lamp outward: a texture light lies on its face, its own surface is not in the way
            if (len > 8.f && bvh.Trace(m.pos + d * (2.f / len), d * (1.f / len), len - 4.f, true).id >= 0) continue;
            const float e = (std::min)(pk.e[i], k_lvLamp);
            sum = sum + RawColor(m) * (e / (std::max)(m.power, 1e-6f));
            dir = dir - d * (e / len); power += e;
        }
        if (power > 0.f) dir = dir * (1.f / power);
        uint8_t* a = &v.a[at * 4], *b = &v.b[at * 4];
        a[0] = LvByte(sum.z, k_lvLamp); a[1] = LvByte(sum.y, k_lvLamp); a[2] = LvByte(sum.x, k_lvLamp);   // a[3]: the map's sun, above
        b[0] = LvSigned(dir.z); b[1] = LvSigned(dir.y); b[2] = LvSigned(dir.x);
        b[3] = (uint8_t)((std::min)(sky / (k_n / 2), 1.f) * 255.f + 0.5f);
    }
    }
}

// Light on a surface at p facing n, off the volume alone: nearest cell. The shader does the same with a filter.
// Bounce is kept as one mean over all directions. Where the upper half is open sky, what comes back comes from below:
// ground must not light itself. sky = share of the upper half that is sky, nz = the surface's normal.
inline float BounceWay(float sky, float nz)
{
    const float k = 2.f / (2.f - sky);
    return 1.f + ((nz > 0.f ? k * (1.f - sky) : k) - 1.f) * std::fabs(nz);
}
struct VolLight { V lamps, bounce; float sky = 0.f, lampBounce = 0.f; V lampRgb, way; float mapSun = 0.f; };   // lampRgb, way: the lamps' light before a surface's facing counts, and the way to them (length = how one-sided)
inline V LampTerm(V rgb, V dir, V n)
{
    const float f = (std::min)(Len(dir), 1.f);
    return rgb * ((std::max)(Dot(dir, n), 0.f) + (1.f - f) * 0.25f);   // dir's length is the one-sided share, the rest comes from all around
}
inline VolLight VolAt(const LightVol& v, V p, V n)
{
    VolLight o;
    const V q = (p + n * (v.cell * 0.6f) - v.org) * (1.f / v.cell);
    float w = 0.f; V a, d;
    const int x0 = (int)std::floor(q.x), y0 = (int)std::floor(q.y), z0 = (int)std::floor(q.z);
    for (int i = 0; i < 8; ++i) {
        const int x = x0 + (i & 1), y = y0 + (i >> 1 & 1), z = z0 + (i >> 2);
        if (x < 0 || y < 0 || z < 0 || x >= v.nx || y >= v.ny || z >= v.nz) continue;
        const size_t at = v.At(x, y, z) * 4;
        const float k = (1.f - std::fabs(q.x - x)) * (1.f - std::fabs(q.y - y)) * (1.f - std::fabs(q.z - z));
        w += k;
        a = a + V{ v.a[at + 2] / 255.f, v.a[at + 1] / 255.f, v.a[at] / 255.f } * k;
        d = d + V{ v.b[at + 2] / 127.5f - 1.f, v.b[at + 1] / 127.5f - 1.f, v.b[at] / 127.5f - 1.f } * k;
        o.sky += v.b[at + 3] / 255.f * k; o.mapSun += v.a[at + 3] / 255.f * k;
        o.bounce = o.bounce + V{ v.c[at + 2] / 255.f, v.c[at + 1] / 255.f, v.c[at] / 255.f } * k; o.lampBounce += v.c[at + 3] / 255.f * k;
    }
    if (w <= 1e-4f) return {};
    const float k = 1.f / w;
    a = a * k; o.bounce = o.bounce * k; o.lampBounce *= k; o.mapSun *= k;
    o.lampRgb = V{ a.x * a.x, a.y * a.y, a.z * a.z } * k_lvLamp; o.way = d * k;
    o.lamps = LampTerm(o.lampRgb, o.way, n);
    const float way = BounceWay(o.sky * k, n.z);
    o.sky *= k * (0.5f + 0.5f * n.z);
    o.bounce = V{ o.bounce.x * o.bounce.x, o.bounce.y * o.bounce.y, o.bounce.z * o.bounce.z } * (k_lvBounce * way); o.lampBounce *= o.lampBounce * k_lvBounce;
    return o;
}

// ---- The viewmodel's light. The game's own stays (its light cache: the leaf's ambient light, the lamps, the map's sun),
// and only what was CHANGED is swapped in it, at the moment the engine hands it to the studio renderer (visuals.cpp):
// the room's light by the sliders, the map's sun for ours where the sun was moved or set anew. Nothing changed = the very
// numbers the game had. (A light worked out from the volume alone left the gun near black in rooms the game lights well.)
// EngineLight = the engine's LightDesc_t (public/mathlib/lightdesc.h), 88 bytes. studiorender.dll's SetLocalLights copies
// 0x58 bytes a light and works the flags out itself from the three attenuation terms (read off the binary 2026-12-22).
struct EngineLight { int type; float color[3], pos[3], dir[3], range, falloff, att0, att1, att2, theta, phi, thetaDot, phiDot; unsigned flags; float oneOver, rangeSq; };
static_assert(sizeof(EngineLight) == 88 && offsetof(EngineLight, dir) == 28 && offsetof(EngineLight, att0) == 48 && offsetof(EngineLight, flags) == 76, "LightDesc_t");
struct GunLightSet { V sun, sky, lamps, bounce, all; float lampBounce = 1.f; };   // the light as set: MapLightFrame's sunNow, skyNow, lamps, bounce, all
struct GunDelta {
    float room[6][3];                       // cube faces (+x -x +y -y +z -z): the room's light as set OVER as the map has it. 1 at the defaults
    float lamps[3];                         // the lamps as set over as the map has them: for the lights the game hands over
    float wasFold[6][3];                    // the map's sun as it lies in a cube (each face by its angle), as far as it reaches the eye
    float sunDir[3], sunCol[3];             // ours: the way it travels, its colour as far as it reaches the eye
    bool  sunChanged = false;               // moved off the map's, or set to another colour
    bool  any = false;                      // something to do at all
};
// The volume only says by how MUCH the sliders change the room at the eye (a ratio a face). The light itself is the game's:
// the volume's own measure of a room is off by a few times either way, and taking that from the game's cube left it black.
inline void MakeGunDelta(const LightVol& v, V at, V sunDir, float eyeSun, V mapDir, V sunGame, float eyeSunWas, V skyWas, const GunLightSet& s, GunDelta& o)
{
    o = {};
    static const V k_face[6] = { { 1.f, 0.f, 0.f }, { -1.f, 0.f, 0.f }, { 0.f, 1.f, 0.f }, { 0.f, -1.f, 0.f }, { 0.f, 0.f, 1.f }, { 0.f, 0.f, -1.f } };
    const float off = v.cell * 0.6f;
    const V sunNow = s.sun * std::clamp(eyeSun, 0.f, 1.f), sunWas = sunGame * std::clamp(eyeSunWas, 0.f, 1.f);
    bool room = false;
    for (int i = 0; i < 6; ++i) {
        const VolLight e = VolAt(v, at + (k_face[4] - k_face[i]) * off, k_face[i]);   // VolAt steps off along the normal: all six read the cell over `at`
        const V was = skyWas * e.sky + e.lamps + e.bounce + V{ e.lampBounce, e.lampBounce, e.lampBounce };
        const V now = s.sky * e.sky + V{ e.lamps.x * s.lamps.x, e.lamps.y * s.lamps.y, e.lamps.z * s.lamps.z } + V{ e.bounce.x * s.bounce.x, e.bounce.y * s.bounce.y, e.bounce.z * s.bounce.z } +
                      s.lamps * (e.lampBounce * s.lampBounce) + s.all;
        const V fw = sunWas * (std::max)(-Dot(k_face[i], mapDir), 0.f);
        for (int c = 0; c < 3; ++c) {
            const float a = (&now.x)[c], b = (&was.x)[c];
            const bool same = std::fabs(a - b) < 1e-5f;                              // the defaults: 1 to the bit, the game's cube is not touched
            o.room[i][c] = same ? 1.f : std::clamp((a + 0.02f) / (b + 0.02f), 0.f, 8.f);
            room |= !same;
            o.wasFold[i][c] = (&fw.x)[c];
        }
    }
    o.lamps[0] = s.lamps.x; o.lamps[1] = s.lamps.y; o.lamps[2] = s.lamps.z;
    o.sunDir[0] = sunDir.x; o.sunDir[1] = sunDir.y; o.sunDir[2] = sunDir.z;
    o.sunCol[0] = sunNow.x; o.sunCol[1] = sunNow.y; o.sunCol[2] = sunNow.z;
    o.sunChanged = Dot(sunDir, mapDir) < 0.9998f || Len(s.sun - sunGame) > 1e-3f;
    o.any = o.sunChanged || room || Len(s.lamps - V{ 1.f, 1.f, 1.f }) > 1e-5f;
}
// ---- Grass. A tuft has one colour, its light as vrad worked it out for a flat patch facing up: the map's sun as far as it
// got there + the room. The two are told apart by their colours: least squares of sun and the volume's room over the three
// channels, the room's strength held softly at 0.75 of the volume's (what it is over real maps). Against rays on
// pl_frontier, cp_gorge, ctf_2fort, koth_harvest: tufts in the sun come out at 0.85 .. 1, in shade at 0 .. 0.01, and a
// tree's shade, which no ray of ours would know, is in it. A channel the game cut off at 1 was at least that: worked out
// anew from the other two, a few rounds.
struct TuftLight { V sunWas, skyWas; float upWas = 1.f, upNow = 1.f; GunLightSet set; int moved = 0; };   // up*: how square each sun falls on flat ground
inline V TuftNow(const LightVol& v, V p, V lit, bool cut, const TuftLight& t, float seen)   // seen: our sun reaches it. Read when it was moved
{
    const VolLight e = VolAt(v, p, V{ 0.f, 0.f, 1.f });
    const GunLightSet& s = t.set;
    const V sun = t.sunWas * t.upWas, room = t.skyWas * e.sky + e.lamps + e.bounce + V{ e.lampBounce, e.lampBounce, e.lampBounce };
    const V now = s.sky * e.sky + V{ e.lamps.x * s.lamps.x, e.lamps.y * s.lamps.y, e.lamps.z * s.lamps.z } + V{ e.bounce.x * s.bounce.x, e.bounce.y * s.bounce.y, e.bounce.z * s.bounce.z } +
                  s.lamps * (e.lampBounce * s.lampBounce);
    constexpr float k_room = 0.75f, k_hold = 0.1f;
    const float ss = Dot(sun, sun), rr = Dot(room, room) + 1e-6f, sr = Dot(sun, room), rh = rr * (1.f + k_hold);
    const bool over[3] = { cut && lit.x > 0.995f, cut && lit.y > 0.995f, cut && lit.z > 0.995f }, any = over[0] || over[1] || over[2];
    float in = over[0] && over[1] && over[2] ? 1.f : e.mapSun, k = k_room;   // the sun's share (white all over: only the sun does that), the room's strength
    for (int round = 0; round < (any ? 7 : 1); ++round) {
        for (int c = 0; c < 3; ++c) if (over[c]) (&lit.x)[c] = (std::max)(1.f, in * (&sun.x)[c] + k * (&room.x)[c]);
        const float a = Dot(lit, sun), b = Dot(lit, room) + k_hold * rr * k_room;
        in = ss > 1e-6f ? std::clamp((a * rh - b * sr) / (ss * rh - sr * sr), 0.f, 1.f) : 0.f;
        k = std::clamp((b - in * sr) / rh, 0.f, 4.f);
    }
    V o = t.moved ? s.sun * (t.upNow * seen) : s.sun * (t.upWas * in);
    for (int c = 0; c < 3; ++c)
        (&o.x)[c] += (std::max)((&lit.x)[c] - in * (&sun.x)[c], 0.f) * std::clamp(((&now.x)[c] + 0.02f) / ((&room.x)[c] + 0.02f), 0.f, 8.f) + (&s.all.x)[c];
    return o;
}
// The game's two ways to keep it: bytes as shown (cut off at 1), or three bytes and a power of two (ColorRGBExp32)
inline V TuftGet(const uint8_t b[4], bool bytes)
{
    if (bytes) return { std::pow(b[0] / 255.f, 2.2f), std::pow(b[1] / 255.f, 2.2f), std::pow(b[2] / 255.f, 2.2f) };
    const float k = std::ldexp(1.f / 255.f, (signed char)b[3]);
    return { b[0] * k, b[1] * k, b[2] * k };
}
inline void TuftPut(V c, bool bytes, uint8_t b[4])
{
    const float top = (std::max)({ c.x, c.y, c.z, 0.f });
    int e = 0;
    if (!bytes) { if (top > 1e-6f) std::frexp((std::min)(top, 16.f), &e); b[3] = (uint8_t)(signed char)e; }   // top / 2^e in 0.5 .. 1
    for (int i = 0; i < 3; ++i) {
        const float x = (std::max)((&c.x)[i], 0.f);
        b[i] = (uint8_t)((std::min)(bytes ? std::pow(x, 1.f / 2.2f) : std::ldexp(x, -e), 1.f) * 255.f + 0.5f);
    }
}

// The engine's own light for a model (ambient cube + n lights, 4 at most) -> the same with the changes in. maxLights = the
// game's r_worldlights: a sun of ours that finds no room among the lights lies in the cube, as the engine itself would
// lay it. known = the lights are the engine's real ones (false: only the cube is on hand yet, taken as "no sun among them").
inline int AdjustGunLight(const GunDelta& d, int maxLights, float cube[6][3], EngineLight* l, int n, bool known)
{
    if (!d.any) return n;
    static const V k_face[6] = { { 1.f, 0.f, 0.f }, { -1.f, 0.f, 0.f }, { 0.f, 1.f, 0.f }, { 0.f, -1.f, 0.f }, { 0.f, 0.f, 1.f }, { 0.f, 0.f, -1.f } };
    const auto lum = [](const float* c) { return c[0] * 0.299f + c[1] * 0.587f + c[2] * 0.114f; };
    int sun = -1;
    for (int k = 0; known && k < n; ++k) if (l[k].type == 2) { sun = k; break; }   // MATERIAL_LIGHT_DIRECTIONAL: only the sun is one
    const bool on = d.sunCol[0] + d.sunCol[1] + d.sunCol[2] > 1e-4f;
    bool fold = false;
    if (d.sunChanged && sun < 0) {
        // The map's sun is not among the lights: it lies in the cube, or the game never gave it (its own ray from the
        // model was blocked where ours from the eye was not). The cube itself tells: a sun in it stands out on the face
        // turned to it against the face turned away. Of the four sides first: up against down is the sky's doing too.
        int best = -1;
        for (int i = 0; i < 4; ++i) if (best < 0 || lum(d.wasFold[i]) > lum(d.wasFold[best])) best = i;
        if (lum(d.wasFold[best]) < 0.25f * (std::max)(lum(d.wasFold[4]), lum(d.wasFold[5]))) best = lum(d.wasFold[4]) > lum(d.wasFold[5]) ? 4 : 5;
        const float in = lum(d.wasFold[best]);
        const float had = in > 1e-4f ? std::clamp((lum(cube[best]) - lum(cube[best ^ 1])) / in, 0.f, 1.f) : 0.f;
        for (int i = 0; i < 6; ++i) for (int c = 0; c < 3; ++c) cube[i][c] -= d.wasFold[i][c] * had;
    }
    for (int i = 0; i < 6; ++i) for (int c = 0; c < 3; ++c) cube[i][c] = (std::max)(cube[i][c], 0.f) * d.room[i][c];
    for (int k = 0; known && k < n; ++k) if (l[k].type != 2) for (int c = 0; c < 3; ++c) l[k].color[c] *= d.lamps[c];   // the lamps the game hands over as lights
    if (d.sunChanged) {
        const auto ours = [&](EngineLight& e) {
            e = {};
            e.type = 2; e.att0 = 1.f;                         // InitDirectional: no falloff, no range
            for (int c = 0; c < 3; ++c) { e.color[c] = d.sunCol[c]; e.dir[c] = d.sunDir[c]; }
        };
        if (sun >= 0) {                                       // ours takes the map's place among the lights, or it goes
            if (on) ours(l[sun]);
            else { for (int k = sun; k + 1 < n; ++k) l[k] = l[k + 1]; l[n - 1] = {}; --n; }
        } else if (on && known && n < (std::min)(maxLights, 4)) ours(l[n++]);
        else fold = on;
    }
    if (fold) {                                               // by the angle, from the direction as handed in (Flip World turns it first)
        const V to{ -d.sunDir[0], -d.sunDir[1], -d.sunDir[2] };
        for (int i = 0; i < 6; ++i) { const float t = (std::max)(Dot(k_face[i], to), 0.f); for (int c = 0; c < 3; ++c) cube[i][c] += d.sunCol[c] * t; }
    }
    return n;
}

// Second round: what the surfaces around a cell send back of the sun, the sky and the lamps. k_more: light that goes
// round more than once, as if every further round lost the same share (ponytail: one number for all rooms).
constexpr float k_more = 1.35f;
inline void BakeBounce(const MapMesh& m, const Bvh& bvh, const LightSrc& src, LightVol& v, int z)
{
    constexpr int k_n = 32;
    const V to = src.sunDir * -1.f;
    for (int y = 0; y < v.ny; ++y) for (int x = 0; x < v.nx; ++x) {
        const size_t at = v.At(x, y, z);
        if (!v.open[at]) continue;
        const V p = v.Mid(x, y, z);
        V sum; float lamp = 0.f;
        for (int i = 0; i < k_n; ++i) {
            const V d = Spread(i, k_n);
            const Bvh::Hit h = bvh.Trace(p, d, 1e6f, false);
            if (h.id < 0 || h.sky() || h.back) continue;
            const Tri& t = m.solid[h.id];
            const V n = Norm(t.n[0] + t.n[1] + t.n[2]), hp = p + d * (h.t - 0.5f);
            const V r = m.refl[h.id];
            const VolLight l = VolAt(v, hp, n);              // v.c is still being written: bounce of this round is not read
            V e = src.sky * l.sky;
            const float c = Dot(n, to);
            if (c > 0.f) { const Bvh::Hit s = bvh.Trace(hp, to, 1e6f, false); if (s.sky() || (s.id < 0 && m.sky.empty())) e = e + src.sun * c; }
            sum = sum + V{ e.x * r.x, e.y * r.y, e.z * r.z };
            lamp += l.lamps.x * r.x * 0.299f + l.lamps.y * r.y * 0.587f + l.lamps.z * r.z * 0.114f;
        }
        uint8_t* c = &v.c[at * 4];
        const float k = k_more / k_n;
        c[0] = LvByte(sum.z * k, k_lvBounce); c[1] = LvByte(sum.y * k, k_lvBounce); c[2] = LvByte(sum.x * k, k_lvBounce); c[3] = LvByte(lamp * k, k_lvBounce);
    }
}

// Cells inside walls take the mean of the open ones beside them, two rings: the GPU's filter reads across a surface
// and must not pull darkness out of the wall.
inline void FillWalls(LightVol& v)
{
    for (int ring = 0; ring < 2; ++ring) {
        const std::vector<uint8_t> was = v.open;
        for (int z = 0; z < v.nz; ++z) for (int y = 0; y < v.ny; ++y) for (int x = 0; x < v.nx; ++x) {
            const size_t at = v.At(x, y, z);
            if (was[at]) continue;
            int sum[12] = {}, n = 0;
            for (int dz = -1; dz <= 1; ++dz) for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
                const int X = x + dx, Y = y + dy, Z = z + dz;
                if (X < 0 || Y < 0 || Z < 0 || X >= v.nx || Y >= v.ny || Z >= v.nz) continue;
                const size_t o = v.At(X, Y, Z);
                if (!was[o]) continue;
                ++n;
                for (int k = 0; k < 4; ++k) { sum[k] += v.a[o * 4 + k]; sum[4 + k] += v.b[o * 4 + k]; sum[8 + k] += v.c[o * 4 + k]; }
            }
            if (!n) continue;
            for (int k = 0; k < 4; ++k) { v.a[at * 4 + k] = (uint8_t)(sum[k] / n); v.b[at * 4 + k] = (uint8_t)(sum[4 + k] / n); v.c[at * 4 + k] = (uint8_t)(sum[8 + k] / n); }
            v.open[at] = 3;                              // filled, not baked: a second bounce round must not trace from inside a wall
        }
    }
}

// ---- the map's own lightmaps, less their sun
// vrad's texels hold all of a place's light at 8 - 32 u a texel. Everything but the sun is kept as it stands there; the
// sun is taken out per texel and comes back from the depth map, sharp. One atlas, rgb = sqrt(light / 16) in 16 bits,
// a = 1 where a face has a lightmap (0: the shader takes the volume's light).
constexpr float k_lmRange = 16.f;
struct LmFace { int face, w, h, x, y; };
struct LightAtlas {
    int w = 0, h = 0;
    std::vector<LmFace> faces;
    std::vector<uint16_t> px;                             // 4 a texel
};
inline float LumOf(V c) { return c.x * 0.299f + c.y * 0.587f + c.z * 0.114f; }

// Place every lit face of the drawn mesh. uv: per tri, atlas coordinates 0..1. False = no lightmaps, uv points at an empty texel.
inline bool PackAtlas(const SolidLumps& l, size_t lightBytes, const MapMesh& m, LightAtlas& a, std::vector<std::array<float, 6>>& uv)
{
    a = {};
    std::vector<int> slot(l.faces.size() / 56, -1);
    size_t area = 4;
    int last = -1;
    for (int f : m.face) {
        if (f == last) continue;
        last = f;
        if (slot[f] >= 0) continue;
        const char* d = l.faces.data() + (size_t)f * 56;
        int ofs, sz[2]; memcpy(&ofs, d + 20, 4); memcpy(sz, d + 36, 8);
        if (d[16] != 0 || ofs < 0 || sz[0] < 0 || sz[1] < 0 || sz[0] > 256 || sz[1] > 256) continue;   // style 0 = always on
        const size_t n = (size_t)(sz[0] + 1) * (sz[1] + 1);
        if ((size_t)ofs + n * 4 > lightBytes) continue;
        slot[f] = (int)a.faces.size(); area += n;
        a.faces.push_back({ f, sz[0] + 1, sz[1] + 1, 0, 0 });
    }
    std::vector<int> order(a.faces.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = (int)i;
    std::sort(order.begin(), order.end(), [&](int x, int y) { return a.faces[x].h != a.faces[y].h ? a.faces[x].h > a.faces[y].h : x < y; });
    a.w = area < 900u * 1024 ? 1024 : area < 3600u * 1024 ? 2048 : 4096;
    int x = 0, y = 2, high = 0;                             // rows by height. The first two hold the empty texel
    for (int i : order) {
        LmFace& f = a.faces[i];
        if (x + f.w > a.w) { x = 0; y += high; high = 0; }
        f.x = x; f.y = y; x += f.w; high = (std::max)(high, f.h);
    }
    a.h = y + high;
    const bool ok = !a.faces.empty() && a.h <= 8192;
    if (!ok) { a = {}; a.w = 4; a.h = 4; std::fill(slot.begin(), slot.end(), -1); }
    a.px.assign((size_t)a.w * a.h * 4, 0);
    uv.resize(m.tris.size());
    for (size_t i = 0; i < m.tris.size(); ++i) {
        const int s = slot[m.face[i]];
        for (int k = 0; k < 3; ++k) {
            float u = 1.f, v = 1.f;
            if (s >= 0) {                                   // rounding at a face's rim must not read its neighbour
                const LmFace& f = a.faces[s];
                u = f.x + std::clamp(m.luv[i][k * 2], 0.5f, f.w - 0.5f); v = f.y + std::clamp(m.luv[i][k * 2 + 1], 0.5f, f.h - 0.5f);
            }
            uv[i][k * 2] = u / a.w; uv[i][k * 2 + 1] = v / a.h;
        }
    }
    return ok;
}

// One face into the atlas: its texels less the sun. Any thread, faces never share a texel. Wants the volume finished.
inline void BakeFace(const SolidLumps& l, const std::string& light, const Bvh& bvh, const LightSrc& src, const LightVol& vol, LightAtlas& a, const LmFace& f)
{
    const char* d = l.faces.data() + (size_t)f.face * 56;
    uint16_t plane; int16_t s[3]; int ofs, mins[2];        // s: edges, texinfo, dispinfo
    memcpy(&plane, d, 2); memcpy(s, d + 8, 6); memcpy(&ofs, d + 20, 4); memcpy(mins, d + 28, 8);
    float lv[2][4], pq[4]; memcpy(lv, l.texinfo.data() + (size_t)s[1] * 72 + 32, 32); memcpy(pq, l.planes.data() + (size_t)plane * 20, 16);
    const V N{ pq[0], pq[1], pq[2] }, A{ lv[0][0], lv[0][1], lv[0][2] }, B{ lv[1][0], lv[1][1], lv[1][2] }, X = Cross(A, B), flat = N;
    const float dt = Dot(N, X);
    std::vector<V> grid, gnrm; int gn = 0; V side;
    const bool terrain = s[2] >= 0 && DispGrid(l, (size_t)s[2], grid, gn, side);
    if (terrain) GridNormals(grid, gn, side, flat, gnrm);
    const auto spot = [&](float x, float y, V& n) {         // luxel -> place
        n = flat;
        if (!terrain) return (Cross(B, N) * (mins[0] + x - lv[0][3]) + Cross(N, A) * (mins[1] + y - lv[1][3]) + X * pq[3]) * (1.f / (std::fabs(dt) > 1e-9f ? dt : 1e-9f));
        const float gx = std::clamp(x / (std::max)(f.w - 1, 1), 0.f, 1.f) * gn, gy = std::clamp(y / (std::max)(f.h - 1, 1), 0.f, 1.f) * gn;
        const int ix = (std::min)((int)gx, gn - 1), iy = (std::min)((int)gy, gn - 1);
        const float tx = gx - ix, ty = gy - iy;
        const auto mix = [&](const std::vector<V>& g) {
            const size_t o = (size_t)iy * (gn + 1) + ix, u = o + gn + 1;
            return (g[o] * (1.f - tx) + g[o + 1] * tx) * (1.f - ty) + (g[u] * (1.f - tx) + g[u + 1] * tx) * ty;
        };
        n = Norm(mix(gnrm));
        return mix(grid);
    };
    const int n = f.w * f.h;
    const V to = src.mapDir * -1.f;
    const bool sun = LumOf(src.mapSun) > 0.f;
    std::vector<V> lum(n), guess(n), rest(n);
    std::vector<float> ndl(n);
    std::vector<uint8_t> air(n);                            // sees a good piece of sky
    std::vector<uint8_t> cls(n);                            // 1 all shade, 2 all sun, 0 some of each
    for (int y = 0; y < f.h; ++y) for (int x = 0; x < f.w; ++x) {
        const int i = y * f.w + x;
        const uint8_t* e = (const uint8_t*)light.data() + ofs + (size_t)i * 4;
        const float k = std::ldexp(1.f / 255.f, (int8_t)e[3]);
        lum[i] = { e[0] * k, e[1] * k, e[2] * k };
        V q; const V p = spot((float)x, (float)y, q);
        const VolLight v = VolAt(vol, p, q);
        guess[i] = src.sky * v.sky + v.lamps + v.bounce + V{ v.lampBounce, v.lampBounce, v.lampBounce };
        ndl[i] = Dot(q, to); air[i] = v.sky > 0.12f;
        cls[i] = 1;
        if (!sun || ndl[i] <= 0.f) continue;
        int seen = 0;
        static const float o[5][2] = { { 0, 0 }, { -.4f, -.4f }, { .4f, -.4f }, { -.4f, .4f }, { .4f, .4f } };
        for (const auto& c : o) { V r; seen += bvh.Trace(spot(x + c[0], y + c[1], r) + q, to, 1e6f, false).sky(); }
        cls[i] = seen == 5 ? 2 : seen ? 0 : 1;
    }
    // Next to a shadow's rim a texel holds some of both (vrad filters), and props are not in our rays: what does not add
    // up is no witness and takes the light of the texels around it.
    const int wide = terrain ? 3 : 1;                       // terrain is filtered wider
    std::vector<uint8_t> sure(n);
    for (int y = 0; y < f.h; ++y) for (int x = 0; x < f.w; ++x) {
        const int i = y * f.w + x;
        bool same = cls[i] != 0;
        for (int dy = -wide; dy <= wide; ++dy) for (int dx = -wide; dx <= wide; ++dx) {
            const int X = x + dx, Y = y + dy;
            if (X >= 0 && Y >= 0 && X < f.w && Y < f.h) same &= cls[(size_t)Y * f.w + X] == cls[i];
        }
        rest[i] = lum[i];
        if (!same) continue;
        // brighter than the open air there can be, and the sun could have done it: a gap our rays do not know
        if (cls[i] == 1) { sure[i] = !(air[i] && ndl[i] > 0.05f && LumOf(lum[i]) > 1.7f * LumOf(guess[i]) + 0.05f); continue; }
        const V less = lum[i] - src.mapSun * ndl[i];
        const float g = LumOf(guess[i]), had = LumOf(lum[i]);
        if (LumOf(less) > 2.f * g + 0.1f) continue;         // more is left than the place has: the light was not the sun's alone, or a texture's own
        if (LumOf(less) > 0.4f * g) {
            rest[i] = { (std::max)(less.x, 0.3f * guess[i].x), (std::max)(less.y, 0.3f * guess[i].y), (std::max)(less.z, 0.3f * guess[i].z) };
            sure[i] = 1;
        } else if (had < 1.3f * g) sure[i] = 1;              // a prop's shade: no sun was in it
    }
    const std::vector<uint8_t> first = sure;
    for (int round = 0; round < f.w + f.h; ++round) {
        const std::vector<uint8_t> was = sure;
        bool more = false;
        for (int y = 0; y < f.h; ++y) for (int x = 0; x < f.w; ++x) {
            const int i = y * f.w + x;
            if (was[i]) continue;
            V sum; float w = 0.f;
            for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
                const int X = x + dx, Y = y + dy;
                if (X >= 0 && Y >= 0 && X < f.w && Y < f.h && was[(size_t)Y * f.w + X]) { sum = sum + rest[(size_t)Y * f.w + X]; w += 1.f; }
            }
            if (w > 0.f) { rest[i] = sum * (1.f / w); sure[i] = 1; more = true; }
        }
        if (!more) break;
    }
    // what was filled in came in straight fronts: smoothed, the witnesses stay as they are
    for (int round = 0; round < 6; ++round) {
        const std::vector<V> was = rest;
        for (int y = 0; y < f.h; ++y) for (int x = 0; x < f.w; ++x) {
            const int i = y * f.w + x;
            if (first[i] || !sure[i]) continue;
            V sum; float w = 0.f;
            for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
                const int X = x + dx, Y = y + dy;
                if (X >= 0 && Y >= 0 && X < f.w && Y < f.h) { sum = sum + was[(size_t)Y * f.w + X]; w += 1.f; }
            }
            rest[i] = sum * (1.f / w);
        }
    }
    for (int i = 0; i < n; ++i) {
        if (!sure[i]) rest[i] = { (std::min)(lum[i].x, guess[i].x), (std::min)(lum[i].y, guess[i].y), (std::min)(lum[i].z, guess[i].z) };   // a face with no witness at all
        uint16_t* o = &a.px[((size_t)(f.y + i / f.w) * a.w + f.x + i % f.w) * 4];
        const auto put = [](float c) { return (uint16_t)(std::sqrt(std::clamp(c / k_lmRange, 0.f, 1.f)) * 65535.f + 0.5f); };
        o[0] = put(rest[i].x); o[1] = put(rest[i].y); o[2] = put(rest[i].z); o[3] = 65535;
    }
}

// view space point -> volume uvw
inline void LightVolRows(const LightVol& v, V eye, V right, V up, V fwd, float r[3][4])
{
    const V off = eye - v.org;
    const float n[3] = { (float)v.nx, (float)v.ny, (float)v.nz };
    for (int k = 0; k < 3; ++k) {
        const float s = 1.f / (v.cell * n[k]);
        r[k][0] = (&right.x)[k] * s; r[k][1] = (&up.x)[k] * s; r[k][2] = (&fwd.x)[k] * s; r[k][3] = (&off.x)[k] * s + 0.5f / n[k];
    }
}

}   // namespace sunsh
