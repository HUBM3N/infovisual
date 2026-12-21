// Gate test for src/features/postfx/sunshadow_math.h + the shader header's freshness. No device, no game.
//   sunshadow_test                      checks
//   sunshadow_test maps <tf/maps dir>   also: every installed map's sun, one line each
#include "../src/features/postfx/sunshadow_math.h"
#include "sunshadow_boxes.h"
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>

using namespace sunsh;

static int s_checks = 0, s_failed = 0;
#define CHECK(x) do { ++s_checks; if (!(x)) { ++s_failed; std::printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)
static bool Near(float a, float b, float e = 1e-3f) { return std::fabs(a - b) <= e; }

static std::string Slurp(const std::string& p)
{
    std::ifstream f(p, std::ios::binary);
    return { std::istreambuf_iterator<char>(f), {} };
}

// python lzma (FORMAT_RAW, lc3 lp0 pb2) over k_packedText, wrapped in valve's header
static const char* const k_text = "{\n\"classname\" \"worldspawn\"\n}\n{\n\"classname\" \"light_environment\"\n\"angles\" \"0 45 0\"\n\"pitch\" \"-50\"\n}\n";
static const unsigned char k_packed[] = {
#include "sunshadow_lzma.inc"
};

// One displacement added to a set of lumps: a 256 u square in the z = 0 plane that shows upward, power 2 (5 x 5 points),
// grid point (ri, rj) raised by h. startCorner = which of the face's corners its startPosition names.
static void DispLumps(SolidLumps& l, int startCorner, int ri, int rj, float h)
{
    const auto put = [](std::string& s, const void* p, size_t n) { s.append((const char*)p, n); };
    const float pts[4][3] = { { 0, 0, 0 }, { 256, 0, 0 }, { 256, 256, 0 }, { 0, 256, 0 } }, pl[4] = { 0, 0, 1, 0 };
    const uint16_t plane = (uint16_t)(l.planes.size() / 20);
    const int type = 2;
    put(l.planes, pl, 16); put(l.planes, &type, 4);
    put(l.points, pts, sizeof(pts));
    for (uint16_t k = 0; k < 4; ++k) { const uint16_t e[2] = { k, (uint16_t)((k + 1) & 3) }; put(l.edges, e, 4); const int se = k; put(l.surfEdges, &se, 4); }
    char face[56] = {}; const int16_t four = 4;
    memcpy(face, &plane, 2); memcpy(face + 8, &four, 2);
    put(l.faces, face, 56);
    char disp[176] = {}; const int power = 2;
    memcpy(disp, pts[startCorner], 12); memcpy(disp + 20, &power, 4);
    put(l.disps, disp, 176);
    for (int i = 0; i < 5; ++i) for (int j = 0; j < 5; ++j) { const float v[5] = { 0, 0, 1, i == ri && j == rj ? h : 0.f, 0 }; put(l.dispVerts, v, 20); }
}

static void M4(const float m[4][4], V p, float o[4])
{
    for (int i = 0; i < 4; ++i) o[i] = m[i][0] * p.x + m[i][1] * p.y + m[i][2] * p.z + m[i][3];
}

int main(int argc, char** argv)
{
    // ---- lzma
    {
        std::string out;
        CHECK(Lzma::Unpack(k_packed, sizeof(k_packed), out) && out == k_text);
        for (size_t n = 0; n < sizeof(k_packed); ++n) CHECK(!Lzma::Unpack(k_packed, n, out));        // cut short
        for (size_t i = 12; i < sizeof(k_packed); ++i) {                                              // garbled: no crash, no overrun
            std::vector<unsigned char> bad(k_packed, k_packed + sizeof(k_packed));
            bad[i] ^= 0x5A;
            Lzma::Unpack(bad.data(), bad.size(), out);
            CHECK(out.size() <= std::strlen(k_text));
        }
        CHECK(!Lzma::Unpack((const unsigned char*)k_text, std::strlen(k_text), out));                // plain lump
    }

    // ---- sun parse
    {
        V d;
        CHECK(ParseSun(k_text, d) && Near(d.z, -0.76604f) && Near(d.x, 0.45452f) && Near(d.y, 0.45452f));
        CHECK(!ParseSun("{\n\"classname\" \"worldspawn\"\n}\n", d));
        CHECK(!ParseSun("", d) && !ParseSun("{ \"classname\" \"light_env", d));
        CHECK(!ParseSun("{\"classname\" \"light_environment\" \"pitch\" \"30\"}", d));                // points up: no use
        CHECK(ParseSun("{\"Pitch\" \"-90\" \"classname\" \"light_environment\"}", d) && Near(d.z, -1.f)); // any order, any case
        CHECK(ParseSun("{\"classname\" \"light_environment\" \"angles\" \"-30 90 0\"}", d) && Near(d.y, 0.8660f) && Near(d.z, -0.5f));
        CHECK(ParseSun("{\"classname\" \"light_environment\" \"pitch\" \"-30\"}{\"classname\" \"light_environment\" \"pitch\" \"-60\"}", d) && Near(d.z, -0.5f)); // vrad: first
        CHECK(ParseSun("{\"target\" \"\" \"classname\" \"light_environment\" \"pitch\" \"-30\"}", d));  // empty value
    }

    {
        V d, c{ 9.f, 9.f, 9.f };
        CHECK(ParseSun("{\"classname\" \"light\" \"_light\" \"0 0 255 9\"}{\"classname\" \"light_environment\" \"_light\" \"250 200 100 800\" \"pitch\" \"-30\"}", d, &c));
        CHECK(Near(c.x, 1.f) && Near(c.y, 0.8f) && Near(c.z, 0.4f));
        c = { 9.f, 9.f, 9.f };
        CHECK(ParseSun("{\"classname\" \"light_environment\" \"pitch\" \"-30\"}", d, &c) && c.x == 9.f);   // no colour: caller's stays
    }

    // ---- map lights: vrad's lump, vrad's falloff
    {
        const auto rec = [](std::vector<unsigned char>& b, size_t stride, V pos, V rgb, V nrm, int type, const float tail[7]) {
            const size_t at = b.size(), skip = stride - 88;
            b.resize(at + stride, 0);
            const float f[9] = { pos.x, pos.y, pos.z, rgb.x, rgb.y, rgb.z, nrm.x, nrm.y, nrm.z };
            memcpy(b.data() + at, f, 36); memcpy(b.data() + at + 40 + skip, &type, 4); memcpy(b.data() + at + 48 + skip, tail, 28);
        };
        const float quad[7] = { 0, 0, 0, 0, 0, 0, 1 };                    // 1 / d^2
        const float cone[7] = { 0.9f, 0.6f, 1, 0, 0, 0, 1 };              // inner cos, outer cos, exponent
        const float cut[7]  = { 0, 0, 0, 150, 0, 0, 1 };                  // _distance 150
        for (size_t stride : { (size_t)88, (size_t)100 }) {
            std::vector<unsigned char> b;
            rec(b, stride, { 0, 0, 0 }, { 2, 1.5f, 1 }, SunDir(-45.f, 90.f), emitSky, quad);
            rec(b, stride, { 0, 0, 0 }, { 1, 1, 1 }, {}, emitSkyAmbient, quad);
            rec(b, stride, { 0, 0, 100 }, { 20000, 20000, 20000 }, {}, emitPoint, quad);
            rec(b, stride, { 500, 0, 100 }, { 10000, 10000, 10000 }, { 0, 0, -1 }, emitSpot, cone);
            rec(b, stride, { 0, 500, 0 }, { 10000, 0, 0 }, { 0, 0, 1 }, emitSurface, quad);
            rec(b, stride, { 0, 0, 0 }, { 0, 0, 0 }, {}, emitPoint, quad);                             // black: dropped
            rec(b, stride, { 900, 0, 0 }, { 10000, 10000, 10000 }, {}, emitPoint, cut);
            std::vector<MapLight> ls; MapLight sun;
            CHECK(ParseLights(b.data(), b.size(), stride == 100, ls, sun) && ls.size() == 4);
            CHECK(Near(sun.power, 2 * 0.299f + 1.5f * 0.587f + 0.114f) && Near(sun.normal.z, -0.7071f) && Near(sun.color.x, 1.f) && Near(sun.color.z, 0.5f));
            // shadow colour off the map's light: sun (2, 1.5, 1) at 45 deg over a sky of (1, 1, 1)
            {
                MapLight sky; float sh[3] = {};
                CHECK(ParseLights(b.data(), b.size(), stride == 100, ls, sun, &sky) && Near(sky.power, 1.f));
                CHECK(MapShade(sun, sky, Norm(sun.normal), sh));
                for (int i = 0; i < 3; ++i) { const float su = (2.f - 0.5f * i) * 0.70711f; CHECK(Near(sh[i], std::pow((1.f + 0.15f * su) / (1.f + 1.15f * su), 1.f / 2.2f))); }
                CHECK(sh[0] < sh[1] && sh[1] < sh[2]);                                                 // warm sun: the shade is the sky's, blue
                CHECK(!MapShade(sun, MapLight{}, Norm(sun.normal), sh) && !MapShade(MapLight{}, sky, Norm(sun.normal), sh));   // one of the two missing
                MapLight moon = sun; moon.power *= 1000.f;
                CHECK(MapShade(moon, sky, Norm(sun.normal), sh) && sh[0] > 0.39f && sh[0] < 0.41f);   // never to black: the ground's bounce stays
                moon.power = sun.power * 0.001f;
                CHECK(MapShade(moon, sky, Norm(sun.normal), sh) && sh[2] == 0.9f);                    // never to nothing
            }
            CHECK(!ParseLights(b.data(), b.size() - 1, stride == 100, ls, sun) && ls.empty());        // not whole records
            CHECK(!ParseLights(b.data(), 0, 0, ls, sun));
            CHECK(ParseLights(b.data(), b.size(), stride != 100, ls, sun) && ls.size() == 4);          // wrong version field: the size decides
            CHECK(ls.size() == 4);
            if (ls.size() != 4) continue;
            CHECK(Near(LightAt(ls[0], { 0, 0, 0 }), 2.f) && Near(LightAt(ls[0], { 0, 100, 100 }), 2.f) && Near(LightAt(ls[0], { 0, 0, -100 }), 0.5f));
            CHECK(Near(LightAt(ls[1], { 500, 0, 0 }), 1.f));                                           // down the axis, 100 u
            CHECK(LightAt(ls[1], { 600, 0, 0 }) > 0.f && LightAt(ls[1], { 600, 0, 0 }) < 0.4f);         // 45 deg: cos 0.707, in the fringe
            CHECK(LightAt(ls[1], { 700, 0, 0 }) == 0.f && LightAt(ls[1], { 500, 0, 200 }) == 0.f);      // outside the cone, behind it
            CHECK(Near(LightAt(ls[2], { 0, 500, 100 }), 0.299f) && LightAt(ls[2], { 0, 500, -100 }) == 0.f);   // surface: one side only
            CHECK(LightAt(ls[3], { 1000, 0, 0 }) > 0.f && LightAt(ls[3], { 1100, 0, 0 }) == 0.f);       // _distance cuts it

            // the strongest first, walls are the caller's
            LampPick pk; PickLamps(ls, { 450, 0, 0 }, pk);                                             // under the spot: it leads, the point lamp follows
            CHECK(pk.n == 2 && pk.idx[0] == 1 && pk.idx[1] == 0 && pk.e[0] > pk.e[1] && pk.e[1] > 0.f);
            PickLamps(ls, { 0, 0, 0 }, pk);                                                            // here only the lamp overhead reaches
            CHECK(pk.n == 1 && pk.idx[0] == 0);
            const float all[k_lampPick] = { 1, 1, 1, 1, 1, 1 }, none[k_lampPick] = {};
            Lamp m = MixLamps(ls, pk, all, { 0, 0, 0 });
            CHECK(Near(m.power, 2.f) && Near(m.mean.z, -1.f) && Near(Len(m.mean), 1.f));               // one lamp: straight away from it
            CHECK(MixLamps(ls, pk, none, { 0, 0, 0 }).power == 0.f);                                    // all behind walls: no light, no shadow
        }
        // one lamp: light travels straight away from it. Two the same on opposite sides: no sideways pull left.
        std::vector<MapLight> two(2);
        two[0].pos = { -100, 0, 0 }; two[1].pos = { 100, 0, 0 };
        for (MapLight& l : two) { l.type = emitPoint; l.power = 10000.f; l.q = 1.f; l.color = { 1, 1, 1 }; }
        LampPick pk; PickLamps(two, { 0, 0, 0 }, pk);
        const float seen[k_lampPick] = { 1, 1, 1, 1, 1, 1 }, left[k_lampPick] = { 1, 0 };
        CHECK(pk.n == 2 && Len(MixLamps(two, pk, seen, { 0, 0, 0 }).mean) < 1e-3f);
        Lamp one = MixLamps(two, pk, left, { 0, 0, 0 });
        CHECK(Near(Len(one.mean), 1.f) && std::fabs(one.mean.x) > 0.999f && Near(one.soft, 0.1f));    // 10 / 100 u
        // walking through a lamp: its pull fades out instead of flipping (was a spin of the shadow)
        float last = 1.f;
        for (int i = 0; i <= 100; ++i) {
            const V p{ -100.f + (float)i, 0.f, 0.f };
            LampPick q; PickLamps(two, p, q);
            const Lamp l = MixLamps(two, q, seen, p);
            CHECK(std::isfinite(l.mean.x) && Len(l.mean) <= 1.001f);
            if (i >= 1 && i <= 24) CHECK(l.mean.x <= 0.f);   // inside 24 u of the left lamp only the right one counts: light goes -x
            last = l.mean.x;
        }
        (void)last;
    }

    // ---- sun reach grid: texel <-> world cell, order, fill, rows
    {
        CHECK(VolCell(0.f) == 0 && VolCell(63.9f) == 0 && VolCell(64.f) == 1 && VolCell(-0.1f) == -1 && VolCell(-64.f) == -1 && VolCell(-64.1f) == -2);
        CHECK(VolTexel(0, 0, 0) == 0 && VolTexel(-1, 0, 0) == k_volXY - 1 && VolTexel(k_volXY, 0, 0) == 0 && VolTexel(0, 0, -1) == (k_volZ - 1) * k_volXY * k_volXY);
        for (int at : { 0, 5, -3, 100, -200 }) {
            // every cell of the block has its own texel, and the texel knows which cell that is
            std::vector<int> seen(k_volXY, 0);
            for (int c = at - k_volXY / 2; c < at + k_volXY / 2; ++c) { CHECK(VolCellOf(c & (k_volXY - 1), at, k_volXY) == c); ++seen[c & (k_volXY - 1)]; }
            for (int v : seen) CHECK(v == 1);
            for (int c = at - k_volZ / 2; c < at + k_volZ / 2; ++c) CHECK(VolCellOf(c & (k_volZ - 1), at, k_volZ) == c);
        }
        CHECK(VolKey(1, 2, 3) != VolKey(2, 1, 3) && VolKey(-1, 0, 0) != VolKey(1, 0, 0) && VolKey(0, 0, 0) != k_volEmpty && VolKey(-256, 255, -256) != k_volEmpty);
        const std::vector<VolOff> order = VolOrder();
        CHECK((int)order.size() == k_volCells && order[0].x == 0 && order[0].y == 0 && order[0].z == 0);
        std::vector<unsigned char> hit(k_volCells, 0);
        int lastD = 0; bool sorted = true;
        for (const VolOff o : order) { const int d = o.x * o.x + o.y * o.y + o.z * o.z; sorted = sorted && d >= lastD; lastD = d; ++hit[VolTexel(o.x, o.y, o.z)]; }
        CHECK(sorted);
        bool once = true; for (unsigned char h : hit) once = once && h == 1;
        CHECK(once);

        std::vector<uint8_t> raw(k_volCells, k_volNone);
        CHECK(VolShow(raw.data(), VolTexel(3, 3, 3), 77) == 77);                                       // nothing known near: the fallback
        raw[VolTexel(4, 3, 3)] = 255; raw[VolTexel(3, 3, 2)] = 0;
        CHECK(VolShow(raw.data(), VolTexel(3, 3, 3), 77) == 127);                                      // a wall cell: mean of what is next to it
        CHECK(VolShow(raw.data(), VolTexel(4, 3, 3), 77) == 255 && VolShow(raw.data(), VolTexel(3, 3, 2), 77) == 0);
        raw[VolTexel(0, 0, 0)] = 255;
        CHECK(VolShow(raw.data(), VolTexel(-1, 0, 0), 9) == 255);                                      // across the wrap

        // rows: a view-space point lands on world / block size (the sampler wraps the rest)
        Cam c; c.org = { -820.f, 3000.f, 68.f };
        c.fwd = Norm({ 0.8f, 0.5f, -0.2f }); c.right = Norm(Cross(c.fwd, { 0.f, 0.f, 1.f })); c.up = Cross(c.right, c.fwd);
        float r[3][4]; VolRows(c.org, c.right, c.up, c.fwd, r);
        const V w{ -700.f, 3210.f, 12.f }, o = w - c.org, q{ Dot(o, c.right), Dot(o, c.up), Dot(o, c.fwd) };
        const float size[3] = { k_volXY * k_volCell, k_volXY * k_volCell, k_volZ * k_volCell }, world[3] = { w.x, w.y, w.z };
        for (int i = 0; i < 3; ++i) CHECK(Near(r[i][0] * q.x + r[i][1] * q.y + r[i][2] * q.z + r[i][3], world[i] / size[i], 1e-4f));
    }

    // ---- tile: engine matrices and shader rows must name the same texel + depth
    for (float pitch : { -15.f, -50.f, -90.f }) for (float yaw : { 0.f, 77.f, 200.f }) {
        const V dir = SunDir(pitch, yaw), lo{ 100.f, -50.f, 10.f }, hi{ 150.f, 0.f, 93.f };
        const Tile t = FrameCaster(lo, hi, dir, 5.f);
        CHECK(Near(Len(t.x), 1.f) && Near(Len(t.y), 1.f) && Near(Dot(t.x, t.y), 0.f) && Near(Dot(t.x, dir), 0.f));
        const V back = Cross(t.x, t.y);
        CHECK(Near(Len(back + dir), 0.f));   // right handed: same winding as the engine's camera, culling holds
        float v[4][4], p[4][4]; ViewMatrix(t, v); OrthoMatrix(t, p);

        Cam c; c.org = { -20.f, 30.f, 68.f };
        c.fwd = Norm({ 0.8f, 0.5f, -0.2f }); c.right = Norm(Cross(c.fwd, { 0.f, 0.f, 1.f })); c.up = Cross(c.right, c.fwd);
        float r[3][4]; TileRows(t, c, 512, r);

        for (int i = 0; i < 9; ++i) {
            const V w = i == 8 ? V{ 125.f, -25.f, 40.f } : V{ i & 1 ? lo.x : hi.x, i & 2 ? lo.y : hi.y, i & 4 ? lo.z : hi.z };
            float e[4], n[4]; M4(v, w, e); M4(p, { e[0], e[1], e[2] }, n);
            CHECK(std::fabs(n[0]) < 1.f && std::fabs(n[1]) < 1.f && n[2] > 0.f && n[2] < 1.f && n[3] == 1.f);   // caster fits
            const V o = w - c.org, q{ Dot(o, c.right), Dot(o, c.up), Dot(o, c.fwd) };
            const auto row = [&](int k) { return r[k][0] * q.x + r[k][1] * q.y + r[k][2] * q.z + r[k][3]; };
            CHECK(Near(row(0), 0.5f + 0.5f * n[0] + 0.5f / 512.f) && Near(row(1), 0.5f - 0.5f * n[1] + 0.5f / 512.f));
            CHECK(Near(row(2), n[2] * t.range, 0.02f));
        }
    }

    // ---- screen rect + gun test
    {
        Cam c; c.org = { 0.f, 0.f, 64.f }; c.fwd = { 1.f, 0.f, 0.f }; c.right = { 0.f, -1.f, 0.f }; c.up = { 0.f, 0.f, 1.f };
        c.tanX = 1.f; c.tanY = 0.5625f;
        const V dir = SunDir(-50.f, 90.f);
        float rc[4];
        const Tile front = FrameCaster({ 290.f, -10.f, 0.f }, { 310.f, 10.f, 80.f }, dir, 4.f);
        CHECK(ShadowRect(front, c, 150.f, 7.f, rc) && rc[0] >= 0.f && rc[2] <= 1.f && rc[2] - rc[0] < 0.6f);
        CHECK(rc[0] < 0.5f && rc[2] > 0.5f);
        const Tile behind = FrameCaster({ -410.f, -10.f, 0.f }, { -390.f, 10.f, 80.f }, dir, 4.f);
        CHECK(!ShadowRect(behind, c, 150.f, 7.f, rc));
        const Tile at = FrameCaster({ -20.f, -20.f, 0.f }, { 20.f, 20.f, 80.f }, dir, 4.f);
        CHECK(ShadowRect(at, c, 150.f, 7.f, rc) && rc[0] == 0.f && rc[3] == 1.f);                     // around the eye: whole frame
        const Tile side = FrameCaster({ 90.f, 890.f, 0.f }, { 110.f, 910.f, 80.f }, dir, 4.f);
        CHECK(!ShadowRect(side, c, 150.f, 7.f, rc));
        // out of view, but its shadow falls into it
        const Tile thrown = FrameCaster({ 290.f, -420.f, 0.f }, { 310.f, -400.f, 80.f }, SunDir(-10.f, 90.f), 4.f);
        CHECK(!ShadowRect(thrown, c, 60.f, 7.f, rc) && ShadowRect(thrown, c, 500.f, 7.f, rc));

        const Tile sunward = FrameCaster({ -20.f, -90.f, 60.f }, { 20.f, -50.f, 160.f }, SunDir(-35.f, 90.f), 4.f);
        CHECK(CoversPoint(sunward, c.org, 300.f, 32.f));
        CHECK(!CoversPoint(sunward, c.org, 20.f, 0.f));                                               // ground came first
        CHECK(!CoversPoint(front, c.org, 300.f, 32.f));

        // at the caster limit a shadow fades before it is dropped: no pop when two swap rank
        CHECK(RankFade(0.5f, 0.f) == 1.f);                                   // nobody left out: full
        CHECK(RankFade(1.f, 0.5f) == 1.f && RankFade(0.625f, 0.5f) == 1.f);  // well clear of the cut
        CHECK(RankFade(0.5f, 0.5f) == 0.f && RankFade(0.4f, 0.5f) == 0.f);   // at the cut: gone already
        CHECK(Near(RankFade(0.5625f, 0.5f), 0.5f));
        float last = 0.f;                                                    // never steps: 1000 scores, each within 1 % of the one before
        for (int i = 0; i <= 1000; ++i) { const float f = RankFade(0.5f + 0.2f * (float)i / 1000.f, 0.5f); CHECK(f >= last && f - last < 0.01f); last = f; }
    }

    // ---- world shape: the map's brushes as a distance field
    {
        // one wall that counts, and four that must not: the sky's box, a sealing nodraw block, a trigger (no solid
        // contents), a door (not of the world model)
        std::vector<BoxBrush> boxes = { { { 0, 0, 0 }, { 64, 64, 64 } },
                                        { { 200, 0, 0 }, { 264, 64, 64 }, 1, 0x4 }, { { 0, 200, 0 }, { 64, 264, 64 }, 1, 0x80 },
                                        { { 0, -200, 0 }, { 64, -136, 64 }, 0, 0 }, { { -200, 0, 0 }, { -136, 64, 64 }, 1, 0, false } };
        SolidLumps l; Solids s;
        BoxLumps(boxes, l);
        CHECK(ParseSolids(l, s) && s.brushes.size() == 1 && s.skipped == 0 && s.planes.size() == 24);
        CHECK(s.brushes.size() == 1 && s.brushes[0].lo[0] == 0.f && s.brushes[0].hi[2] == 64.f);
        BoxLumps(boxes, l, 56);                                                                        // old leaf layout (lump version 0)
        CHECK(ParseSolids(l, s) && s.brushes.size() == 1);
        l.leafVersion = 1; CHECK(ParseSolids(l, s) && s.brushes.size() == 1);                          // version field wrong: the size that fits
        l.leafs.resize(56 * 4); l.leafVersion = 0;                                                     // 224 bytes fit both sizes: the version decides
        CHECK(ParseSolids(l, s) && s.brushes.size() == 1);
        boxes[1].surf = 0; boxes[2].surf = 0; boxes[3].contents = 2; boxes[4].world = true;            // all five real: glass counts too
        BoxLumps(boxes, l);
        CHECK(ParseSolids(l, s) && s.brushes.size() == 5);
        { SolidLumps bad = l; bad.nodes.resize(31); Solids o; CHECK(!ParseSolids(bad, o)); }           // cut lumps: no, and no crash
        { SolidLumps bad = l; const int far_ = 9999; memcpy(bad.nodes.data() + 4, &far_, 4); Solids o; CHECK(!ParseSolids(bad, o)); }
        { SolidLumps bad = l; bad.planes.resize(20 * 5); Solids o; CHECK(ParseSolids(bad, o) && o.brushes.empty() && o.skipped == 5); }   // sides point past the planes
        { SolidLumps bad; Solids o; CHECK(!ParseSolids(bad, o)); }
        { SolidLumps loop = l; const int self[2] = { 0, 0 }; memcpy(loop.nodes.data() + 4, self, 8); Solids o; ParseSolids(loop, o); CHECK(o.brushes.empty()); }   // a node that is its own child ends

        BoxLumps({ boxes[0] }, l);
        CHECK(ParseSolids(l, s));
        int org[3];
        SdfOrigin({ 30.f, 40.f, 20.f }, org);
        CHECK(org[0] == -64 && org[1] == -60 && org[2] == -32 && org[0] % 4 == 0);                     // the block's middle is at the spot, on a 64 u raster
        std::vector<uint8_t> f(k_sdfCells);
        BakeSdf(s, org, f.data());
        const auto at = [&](float x, float y, float z) {                                              // the cell that holds a world point
            const int ix = (int)std::floor(x / k_sdfCell) - org[0], iy = (int)std::floor(y / k_sdfCell) - org[1], iz = (int)std::floor(z / k_sdfCell) - org[2];
            return SdfUnits(f[((size_t)iz * k_sdfXY + iy) * k_sdfXY + ix]);
        };
        CHECK(at(72, 40, 40) == 8.f && at(88, 40, 40) == 24.f && at(40, 40, 72) == 8.f && at(-8, 40, 40) == 8.f);   // off a face: the distance
        CHECK(at(56, 40, 40) == -8.f && at(40, 40, 40) == -24.f && at(24, 24, 24) == -24.f);          // inside: how deep
        CHECK(at(400, 40, 40) == k_sdfFar && at(40, 40, 400) == k_sdfFar && at(72 + 96, 40, 40) == k_sdfFar);   // far: "nothing within reach"
        CHECK(at(72, 72, 40) == 8.f);                                                                 // past an edge: under the true 11.3, never over
        // everywhere: never more than the true distance (a ray stepping by it cannot jump the box), never under 1/sqrt(3) of it
        bool safe = true, tight = true;
        for (int i = 0; i < k_sdfCells; i += 37) {
            const int ix = i % k_sdfXY, iy = i / k_sdfXY % k_sdfXY, iz = i / (k_sdfXY * k_sdfXY);
            const float c[3] = { (org[0] + ix + 0.5f) * k_sdfCell, (org[1] + iy + 0.5f) * k_sdfCell, (org[2] + iz + 0.5f) * k_sdfCell };
            float out2 = 0.f;
            for (int k = 0; k < 3; ++k) { const float o = (std::max)({ c[k] - 64.f, -c[k], 0.f }); out2 += o * o; }
            if (out2 <= 0.f) continue;
            const float real = (std::min)(std::sqrt(out2), k_sdfFar), got = SdfUnits(f[i]);
            safe &= got <= real + 0.5f; tight &= got >= real * 0.577f - 0.5f;
        }
        CHECK(safe && tight);
        // a 16 u wall wherever it stands on the raster: some cell reads it as solid or two read it 8 u off, so a ray sees it
        for (float x0 = 100.f; x0 < 116.f; x0 += 1.f) {
            BoxLumps({ { { x0, -500, -500 }, { x0 + 16.f, 500, 500 } } }, l);
            CHECK(ParseSolids(l, s));
            BakeSdf(s, org, f.data());
            float low = 99.f;
            for (float x = 80.f; x < 140.f; x += 16.f) low = (std::min)(low, at(x, 40, 40));
            CHECK(low <= 8.f);
        }
        // ---- terrain: a displacement's grid, by the engine's rule, as slabs in the same field
        {
            SolidLumps t;
            BoxLumps({ { { 5000, 5000, 5000 }, { 5064, 5064, 5064 } } }, t);   // some brush far off: the brush lumps must be there
            DispLumps(t, 0, 1, 2, 48.f);
            std::vector<V> g; int n = 0; V up;
            CHECK(DispGrid(t, 0, g, n, up) && n == 4 && g.size() == 25 && up.z == 1.f);
            CHECK(g.size() == 25 && Near(g[1 * 5 + 2].x, 64.f) && Near(g[1 * 5 + 2].y, 128.f) && Near(g[1 * 5 + 2].z, 48.f));   // (i, j) -> (64 i, 64 j)
            CHECK(g.size() == 25 && Near(g[4 * 5 + 0].x, 256.f) && Near(g[4 * 5 + 0].y, 0.f) && g[24].z == 0.f);
            CHECK(!DispGrid(t, 1, g, n, up));                                                         // no such displacement
            Solids ts;
            CHECK(ParseSolids(t, ts) && ts.terrain == 20 && ts.brushes.size() == 21 && ts.skipped == 0);   // 4 x 4 quads: 12 flat ones, the 4 at the raised point two triangles each
            int o[3]; SdfOrigin({ 128.f, 128.f, 0.f }, o);
            std::vector<uint8_t> tf(k_sdfCells);
            BakeSdf(ts, o, tf.data());
            const auto th = [&](float x, float y, float z) {
                const int ix = (int)std::floor(x / k_sdfCell) - o[0], iy = (int)std::floor(y / k_sdfCell) - o[1], iz = (int)std::floor(z / k_sdfCell) - o[2];
                return SdfUnits(tf[((size_t)iz * k_sdfXY + iy) * k_sdfXY + ix]);
            };
            CHECK(Near(th(200, 200, 8), 8.f, 0.6f) && Near(th(200, 200, 24), 24.f, 0.6f));            // over the flat part: the height
            // in the slab, and out of its underside. (216, 200): 8 u clear of the triangle's edges. On an edge two slabs meet
            // and each reads 0 there, not "deep inside": the field under terrain is "solid", its depth is not to be trusted.
            CHECK(Near(th(216, 200, -8), -8.f, 0.6f) && Near(th(216, 200, -40), 16.f, 0.6f));
            CHECK(th(200, 200, -8) <= 0.f);
            CHECK(th(72, 136, 56) > 0.f && th(72, 136, 56) < 16.f && th(72, 152, 8) < 0.f);             // over the raised point, and inside the hill
            CHECK(Near(th(152, 72, 8), 8.f, 0.6f));                                                    // (128, 64) is flat here
            // the same data with the start corner moved on: the grid turns with it, the hill stands at (128, 64)
            SolidLumps t2;
            BoxLumps({ { { 5000, 5000, 5000 }, { 5064, 5064, 5064 } } }, t2);
            DispLumps(t2, 1, 1, 2, 48.f);
            CHECK(DispGrid(t2, 0, g, n, up) && Near(g[1 * 5 + 2].x, 128.f) && Near(g[1 * 5 + 2].y, 64.f) && Near(g[1 * 5 + 2].z, 48.f));
            CHECK(ParseSolids(t2, ts));
            BakeSdf(ts, o, tf.data());
            CHECK(th(152, 72, 8) < 0.f && Near(th(72, 152, 8), 8.f, 0.6f));
            // cut or wild data: left out and counted, never read past the end
            { SolidLumps b = t; b.dispVerts.resize(20 * 24); Solids x; CHECK(ParseSolids(b, x) && x.terrain == 0 && x.skipped == 1); }
            { SolidLumps b = t; const int pw = 9; memcpy(b.disps.data() + 20, &pw, 4); Solids x; CHECK(ParseSolids(b, x) && x.terrain == 0 && x.skipped == 1); }
            { SolidLumps b = t; const int far_ = 1 << 30; memcpy(b.surfEdges.data(), &far_, 4); Solids x; CHECK(ParseSolids(b, x) && x.terrain == 0 && x.skipped == 1); }
            { SolidLumps b = t; b.faces.clear(); Solids x; CHECK(ParseSolids(b, x) && x.terrain == 0 && x.skipped == 1); }
        }

        // view-space point -> the field's uvw
        const V eye{ 30.f, 40.f, 20.f }, fwd{ 0.6f, 0.8f, 0.f }, right{ 0.8f, -0.6f, 0.f }, up{ 0.f, 0.f, 1.f }, q{ 10.f, 20.f, 30.f };
        float r[3][4];
        SdfRows(eye, right, up, fwd, org, r);
        const V w = eye + right * q.x + up * q.y + fwd * q.z;
        const float world[3] = { w.x, w.y, w.z }, size[3] = { k_sdfXY * k_sdfCell, k_sdfXY * k_sdfCell, k_sdfZ * k_sdfCell };
        for (int i = 0; i < 3; ++i) CHECK(Near(r[i][0] * q.x + r[i][1] * q.y + r[i][2] * q.z + r[i][3], (world[i] - org[i] * k_sdfCell) / size[i], 1e-4f));
        CHECK(SdfByte(-99.f) == 0 && SdfByte(999.f) == 255 && SdfUnits(SdfByte(8.f)) == 8.f && SdfUnits(SdfByte(-8.f)) == -8.f);
    }

    // ---- gun normals: the ambient cube trick's colours, and the scale read back off a picture of them
    {
        float cube[6][3];
        NormalCube(cube);
        CHECK(cube[0][0] == k_cubeScale && cube[1][0] == 0.f && cube[0][1] == k_cubeScale * 0.5f && cube[3][1] == 0.f && cube[4][2] == k_cubeScale && cube[5][0] == k_cubeScale * 0.5f);
        // what the engine's vertex shader makes of that cube is EncodeNormal * k_cubeScale, for any normal
        bool same = true, back = true;
        std::vector<V> ns;
        for (int i = 0; i < 400; ++i) {
            const float a = i * 2.39996f, z = 1.f - 2.f * (i + 0.5f) / 400.f, r = std::sqrt(1.f - z * z);
            const V n{ r * std::cos(a), r * std::sin(a), z };
            ns.push_back(n);
            const float nn[3] = { n.x, n.y, n.z };
            float lit[3] = {};
            for (int ax = 0; ax < 3; ++ax) for (int c = 0; c < 3; ++c) lit[c] += nn[ax] * nn[ax] * cube[ax * 2 + (nn[ax] < 0.f)][c];
            const V e = EncodeNormal(n) * k_cubeScale;
            same &= Near(lit[0], e.x, 1e-5f) && Near(lit[1], e.y, 1e-5f) && Near(lit[2], e.z, 1e-5f);
            back &= NormalMiss(EncodeNormal(n)) < 1e-4f && Dot(DecodeNormal(EncodeNormal(n)), n) > 0.9999f;
        }
        CHECK(same && back);
        CHECK(NormalMiss({ 0.5f, 0.5f, 0.5f }) > 0.9f && NormalMiss(EncodeNormal(ns[7]) * 1.3f) > 0.1f);   // grey, and a normal at the wrong scale
        // a 32 x 18 picture of a gun's worth of normals (the half sphere toward the eye), black around it
        const auto picture = [&](float scale, bool gamma, int every) {
            std::vector<uint8_t> px(32 * 18 * 4, 0);
            int k = 0;
            for (int i = 0; i < 32 * 18; i += every) {
                while (ns[k % 400].x > 0.2f) ++k;   // facing away from an eye that looks down +x: not seen
                const V e = EncodeNormal(ns[k++ % 400]) * scale;
                const float c[3] = { e.z, e.y, e.x };   // b g r
                for (int ch = 0; ch < 3; ++ch) { const float v = (std::min)(c[ch], 1.f); px[(size_t)i * 4 + ch] = (uint8_t)((gamma ? LinearToSrgb(v) : v) * 255.f + 0.5f); }
            }
            return px;
        };
        for (float scale : { 0.12f, 0.3f, 0.45f, 0.9f }) for (int gamma = 0; gamma < 2; ++gamma) {
            const NormalFit f = FitNormalScale(picture(scale, gamma != 0, 3).data(), 32 * 18);
            CHECK(f.ok() && f.gamma == (gamma != 0) && std::fabs(f.scale / scale - 1.f) < 0.03f && f.samples == 192);
        }
        CHECK(!FitNormalScale(picture(0.45f, true, 40).data(), 32 * 18).ok());                        // 15 pixels of gun: too few to tell
        { std::vector<uint8_t> grey(32 * 18 * 4); for (size_t i = 0; i < grey.size(); ++i) grey[i] = (uint8_t)(40 + i * 7 % 180); CHECK(!FitNormalScale(grey.data(), 32 * 18).ok()); }   // some other picture
        { std::vector<uint8_t> none(32 * 18 * 4, 0); const NormalFit f = FitNormalScale(none.data(), 32 * 18); CHECK(!f.ok() && f.samples == 0); }
        CHECK(Near(SrgbToLinear(LinearToSrgb(0.3f)), 0.3f, 1e-4f) && Near(LinearToSrgb(1.f), 1.f, 1e-4f) && SrgbToLinear(0.f) == 0.f);
    }

    // ---- shader header belongs to the hlsl beside it, constants match what sunshadow.cpp uploads
    {
        const std::string dir = SUN_SRC_DIR, hlsl = Slurp(dir + "/shaders/fx_sunshadow.hlsl"), h = Slurp(dir + "/shaders/fx_sunshadow.h"), cpp = Slurp(dir + "/postfx/sunshadow.cpp");
        CHECK(!hlsl.empty() && !h.empty() && !cpp.empty());
        CHECK(std::filesystem::last_write_time(dir + "/shaders/fx_sunshadow.h") + std::chrono::seconds(2) >= std::filesystem::last_write_time(dir + "/shaders/fx_sunshadow.hlsl"));
        for (const char* n : { "k_fxSunContact[]", "k_fxSunCaster[]", "k_fxSunBlur[]", "k_fxSunComposite[]", "k_fxSunNormals[]", "k_fxSunSmooth[]", "k_fxSunBounce[]", "k_fxSunBounceBlur[]", "k_fxSunLight[]", "k_fxSunNormalDown[]", "k_fxSunNormalWide[]", "k_fxSunNormalTrue[]" }) CHECK(h.find(n) != std::string::npos);
        CHECK(hlsl.find("register(c15)") != std::string::npos && hlsl.find("register(c16)") == std::string::npos);
        CHECK(cpp.find("k_consts = 16,") != std::string::npos);                                       // every register saved
        CHECK(hlsl.find("register(s8)") != std::string::npos && hlsl.find("register(s9)") == std::string::npos && cpp.find("k_stages = 9,") != std::string::npos);   // every sampler too
        CHECK(cpp.find("D3DSAMP_ADDRESSW") != std::string::npos);                                     // the grid wraps on three axes: the third one goes back too
        // sun shadows showed indoors (2026-12-21): contact, casters and glints each ask the grid whether the sun gets to the pixel
        const auto pass = [&](const char* from, const char* to) { const size_t a = hlsl.find(from), b = hlsl.find(to, a); return a == std::string::npos ? std::string() : hlsl.substr(a, b - a); };
        CHECK(pass("#if PASS == 0", "#elif PASS == 1").find("reach_at(") != std::string::npos);
        CHECK(pass("#elif PASS == 1", "#elif PASS == 2").find("reach_at(") != std::string::npos);
        CHECK(pass("sun reaching this spot", "#endif").find("reach_at(") != std::string::npos);
        // the gun's light must never read the per pixel normals again (flat per polygon: streaks and hatch, 2026-12-21)
        const size_t gunAt = hlsl.find("if (c6.x > 0.5)"), gunEnd = hlsl.find("else", gunAt);
        CHECK(gunAt != std::string::npos && hlsl.substr(gunAt, gunEnd - gunAt).find("s_wide") != std::string::npos);
        CHECK(hlsl.find("ball(r)") == std::string::npos);                                             // no mirror picture on the gun
        // rays past the frame's rim go on through the map's brushes, and the worker never touches the buffer the frames read
        CHECK(pass("#elif PASS == 6", "#elif PASS == 7").find("solid_at(") != std::string::npos && hlsl.substr(gunAt, gunEnd - gunAt).find("solid_at(") != std::string::npos);
        CHECK(cpp.find("buf = s_sdfPub == 0 ? 1 : 0") != std::string::npos && cpp.find("if (!moved || s_frameNo - s_sdfPubFrame <= k_ring + 2) return;") != std::string::npos);
        CHECK(cpp.find("if (s_sdfPub >= 0) s_sdfPubFrame = s_frameNo;") != std::string::npos);        // a level change: the old level's frames in flight still read its buffer
        const std::string sfx = Slurp(dir + "/postfx/screenfx.cpp"), vis = Slurp(dir + "/world/visuals.cpp");
        // the gun's second draw: only inside DrawViewModels, engine lighting off around it and back on, the Vector overload (slot 16, not 17)
        CHECK(vis.find("if (!g_inDrawViewModels ||") != std::string::npos && vis.find("[22])(g_modelRender, true)") != std::string::npos && vis.find("[22])(g_modelRender, false)") != std::string::npos);
        CHECK(vis.find("[16])(g_studioRender, &cube[0][0])") != std::string::npos && vis.find("[18])(g_studioRender, 0, nullptr)") != std::string::npos);
        CHECK(pass("#elif PASS == 11", "#else").find("return wide;") != std::string::npos);            // no normal there: the wide one, never junk
        const size_t w0 = sfx.find("SunShadow_Draw("), w1 = sfx.find("Ssao_Draw(");
        CHECK(w0 != std::string::npos && w0 < w1);
        CHECK(vis.find("if (g_sunShadowPass)") != std::string::npos && vis.find("s_holdShadows.Apply(SunShadow_HidesStock(), 0.f)") != std::string::npos);
    }

    if (argc > 2 && !std::strcmp(argv[1], "maps")) {
        for (const auto& e : std::filesystem::directory_iterator(argv[2])) {
            if (e.path().extension() != ".bsp") continue;
            std::ifstream f(e.path(), std::ios::binary);
            char head[16] = {}; f.read(head, 16);
            int lump[2]; std::memcpy(lump, head + 8, 8);
            if (std::memcmp(head, "VBSP", 4) || lump[0] <= 0 || lump[1] <= 0) continue;
            std::string raw((size_t)lump[1], '\0'), ents;
            f.seekg(lump[0]); f.read(raw.data(), lump[1]);
            const auto* d = (const unsigned char*)raw.data();
            const bool packed = Lzma::IsPacked(d, raw.size()), ok = packed && Lzma::Unpack(d, raw.size(), ents);
            if (packed) CHECK(ok); else ents = raw;
            V s; const bool sun = ParseSun(ents, s);
            std::printf("%s %zu %d %.4f %.4f %.4f", e.path().filename().string().c_str(), ents.size(), (int)sun, s.x, s.y, s.z);

            // its lamps: the light lump must parse whole, and its sun must be the entity lump's sun
            char full[1036] = {}; f.clear(); f.seekg(0); f.read(full, sizeof(full));
            std::string lights; int ver = 0;
            for (int id : { 54, 15 }) {
                int l[4]; std::memcpy(l, full + 8 + 16 * id, 16);
                if (l[0] <= 0 || l[1] <= 0) continue;
                std::string r((size_t)l[1], '\0'); f.clear(); f.seekg(l[0]); f.read(r.data(), l[1]);
                const auto* rd = (const unsigned char*)r.data();
                if (Lzma::IsPacked(rd, r.size())) { CHECK(Lzma::Unpack(rd, r.size(), lights)); } else lights = r;
                ver = l[2];
                break;
            }
            std::vector<MapLight> ls; MapLight ms, sky;
            const bool ok2 = ParseLights((const uint8_t*)lights.data(), lights.size(), ver, ls, ms, &sky);
            { float sh[3] = {}; const bool has = sun && MapShade(ms, sky, s, sh); std::printf("  shade %d %.3f %.3f %.3f", (int)has, sh[0], sh[1], sh[2]); }
            if (!lights.empty()) CHECK(ok2);
            if (sun && ms.power > 0.f) CHECK(Dot(Norm(ms.normal), s) > 0.999f);
            LampPick pk; float top = 0.f;
            const auto t0 = std::chrono::steady_clock::now();
            for (int k = 0; k < 64; ++k) { PickLamps(ls, { (float)(k * 61 % 4000) - 2000.f, (float)(k * 37 % 4000) - 2000.f, 100.f }, pk); if (pk.n) top = (std::max)(top, pk.e[0]); }
            const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / 64.0;
            std::printf("  lamps %zu sun %.2f pick %.1f us top %.2f", ls.size(), ms.power, us, top);

            // its brushes: the lumps must parse, and a block of the field must bake in a worker's time
            const auto lumpOf = [&](int id) {
                int l[4]; std::memcpy(l, full + 8 + 16 * id, 16);
                std::string r, o;
                if (l[0] <= 0 || l[1] <= 0) return o;
                r.resize((size_t)l[1]); f.clear(); f.seekg(l[0]); f.read(r.data(), l[1]);
                const auto* rd = (const unsigned char*)r.data();
                if (Lzma::IsPacked(rd, r.size())) { CHECK(Lzma::Unpack(rd, r.size(), o)); return o; }
                return r;
            };
            SolidLumps sl{ lumpOf(1), lumpOf(18), lumpOf(19), lumpOf(6), lumpOf(14), lumpOf(5), lumpOf(10), lumpOf(17) };
            std::memcpy(&sl.leafVersion, full + 8 + 16 * 10 + 8, 4);
            sl.disps = lumpOf(26); sl.dispVerts = lumpOf(33); sl.faces = lumpOf(7); sl.surfEdges = lumpOf(13); sl.edges = lumpOf(12); sl.points = lumpOf(3);
            // Is the grid turned the way the engine turns it? Mappers sew neighbouring displacements: a raised point on
            // one's rim has a twin on the next one's rim. Turned wrong, raised rim points land where no twin is.
            int rimUp = 0, rimSewn = 0;
            {
                std::vector<std::vector<V>> rims;
                std::vector<V> g; int n = 0; V side;
                for (size_t d = 0; d < sl.disps.size() / 176; ++d) {
                    rims.emplace_back();
                    if (!DispGrid(sl, d, g, n, side)) continue;
                    for (int i = 0; i <= n; ++i) for (int j = 0; j <= n; ++j) {
                        if (i && j && i < n && j < n) continue;
                        float v[4]; std::memcpy(v, sl.dispVerts.data() + ((size_t)[&] { int vs; std::memcpy(&vs, sl.disps.data() + d * 176 + 12, 4); return vs; }() + (size_t)i * (n + 1) + j) * 20, 16);
                        if (std::fabs(v[3]) > 4.f) rims.back().push_back(g[(size_t)i * (n + 1) + j]);
                    }
                }
                // every rim point of every displacement, by 64 u cell
                std::vector<std::pair<long long, std::pair<int, V>>> all;
                std::vector<V> g2;
                for (size_t d = 0; d < sl.disps.size() / 176; ++d) {
                    if (!DispGrid(sl, d, g2, n, side)) continue;
                    for (int i = 0; i <= n; ++i) for (int j = 0; j <= n; ++j) {
                        if (i && j && i < n && j < n) continue;
                        const V p = g2[(size_t)i * (n + 1) + j];
                        all.push_back({ ((long long)std::floor(p.x / 64.f) * 73856093LL) ^ ((long long)std::floor(p.y / 64.f) * 19349663LL) ^ ((long long)std::floor(p.z / 64.f) * 83492791LL), { (int)d, p } });
                    }
                }
                std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
                for (size_t d = 0; d < rims.size(); ++d) for (const V& p : rims[d]) {
                    ++rimUp;
                    bool twin = false;
                    for (int dx = -1; dx <= 1 && !twin; ++dx) for (int dy = -1; dy <= 1 && !twin; ++dy) for (int dz = -1; dz <= 1 && !twin; ++dz) {
                        const long long key = ((long long)(std::floor(p.x / 64.f) + dx) * 73856093LL) ^ ((long long)(std::floor(p.y / 64.f) + dy) * 19349663LL) ^ ((long long)(std::floor(p.z / 64.f) + dz) * 83492791LL);
                        auto it = std::lower_bound(all.begin(), all.end(), key, [](const auto& a, long long k) { return a.first < k; });
                        for (; it != all.end() && it->first == key && !twin; ++it) twin = it->second.first != (int)d && Len(it->second.second - p) < 2.f;
                    }
                    rimSewn += twin;
                }
            }
            Solids so;
            const bool ok3 = ParseSolids(sl, so);
            CHECK(ok3);
            const std::string disp = lumpOf(26);
            // the busiest spot: the block around the brush with the most brushes near it (every 16th tried)
            double worst = 0; int filled = 0;
            std::vector<uint8_t> field(k_sdfCells);
            for (size_t k = 0; k < so.brushes.size(); k += (std::max)(so.brushes.size() / 6, (size_t)1)) {
                const Brush& b = so.brushes[k];
                int org[3]; SdfOrigin({ (b.lo[0] + b.hi[0]) * 0.5f, (b.lo[1] + b.hi[1]) * 0.5f, (b.lo[2] + b.hi[2]) * 0.5f }, org);
                const auto b0 = std::chrono::steady_clock::now();
                BakeSdf(so, org, field.data());
                const double ms_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - b0).count();
                if (ms_ > worst) { worst = ms_; filled = 0; for (uint8_t v : field) filled += v != SdfByte(k_sdfFar); }
            }
            std::printf("  brushes %zu of %zu (bad %d) disp %zu slabs %d sewn %d of %d bake %.1f ms filled %d %%\n", so.brushes.size() - so.terrain, sl.brushes.size() / 12, so.skipped,
                        disp.size() / 176, so.terrain, rimSewn, rimUp, worst, (int)(100.0 * filled / k_sdfCells));
        }
    }
    std::printf("%s -- %d checks, %d failed\n", s_failed ? "FAILED" : "PASSED", s_checks, s_failed);
    return s_failed ? 1 : 0;
}
