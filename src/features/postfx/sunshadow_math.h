#pragma once
// Engine-free half of the sun shadows (sunshadow.cpp): map sun out of the bsp, caster tile framing, culling.
// Gate test: tests/sunshadow_test.cpp.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace sunsh {

struct V { float x = 0.f, y = 0.f, z = 0.f; };
inline V operator+(V a, V b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
inline V operator-(V a, V b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
inline V operator*(V a, float f) { return { a.x * f, a.y * f, a.z * f }; }
inline float Dot(V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V Cross(V a, V b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
inline float Len(V a) { return std::sqrt(Dot(a, a)); }
inline V Norm(V a) { const float l = Len(a); return l > 1e-6f ? a * (1.f / l) : V{ 0.f, 0.f, -1.f }; }

// ---- LZMA1 -------------------------------------------------------------------------------------
// TF2 ships most maps with LZMA lumps: "LZMA", u32 size, u32 packed size, 5 prop bytes, stream
// (public/tier1/lzmaDecoder.h lzma_header_t). Plain decoder, whole output in one buffer.
class Lzma {
    const uint8_t *m_p, *m_end;
    uint32_t m_range = 0xFFFFFFFF, m_code = 0;
    bool m_bad = false;

    void Normalize() { if (m_range < (1u << 24)) { m_range <<= 8; m_code = (m_code << 8) | Next(); } }
    uint8_t Next() { if (m_p < m_end) return *m_p++; m_bad = true; return 0; }
    int Bit(uint16_t& prob)
    {
        const uint32_t bound = (m_range >> 11) * prob;
        int b;
        if (m_code < bound) { m_range = bound; prob += (uint16_t)((2048 - prob) >> 5); b = 0; }
        else { m_range -= bound; m_code -= bound; prob -= (uint16_t)(prob >> 5); b = 1; }
        Normalize();
        return b;
    }
    uint32_t Direct(int n)
    {
        uint32_t r = 0;
        while (n--) {
            m_range >>= 1;
            const uint32_t b = m_code >= m_range;
            if (b) m_code -= m_range;
            Normalize();
            r = (r << 1) | b;
        }
        return r;
    }
    uint32_t Tree(uint16_t* p, int bits) { uint32_t m = 1; for (int i = 0; i < bits; ++i) m = (m << 1) | Bit(p[m]); return m - (1u << bits); }
    uint32_t Reverse(uint16_t* p, int bits)
    {
        uint32_t m = 1, r = 0;
        for (int i = 0; i < bits; ++i) { const uint32_t b = Bit(p[m]); m = (m << 1) | b; r |= b << i; }
        return r;
    }
    struct LenCoder { uint16_t choice[2], low[16][8], mid[16][8], high[256]; };
    uint32_t Length(LenCoder& l, int ps)
    {
        if (!Bit(l.choice[0])) return Tree(l.low[ps], 3);
        if (!Bit(l.choice[1])) return 8 + Tree(l.mid[ps], 3);
        return 16 + Tree(l.high, 8);
    }
    struct Model {
        uint16_t match[12][16], rep[12], rep0[12], rep0Long[12][16], rep1[12], rep2[12];
        uint16_t slot[4][64], spec[128], align[16];
        LenCoder len, repLen;
    };

public:
    static bool IsPacked(const uint8_t* d, size_t n) { return n > 17 && !memcmp(d, "LZMA", 4); }

    static bool Unpack(const uint8_t* d, size_t n, std::string& out)
    {
        if (!IsPacked(d, n)) return false;
        uint32_t size, packed;
        memcpy(&size, d + 4, 4); memcpy(&packed, d + 8, 4);
        if (!size || size > (64u << 20) || packed > n - 17 || d[12] >= 9 * 5 * 5) return false;
        Lzma z; z.m_p = d + 17; z.m_end = z.m_p + packed;
        return z.Run(d[12], size, out);
    }

private:
    bool Run(int props, uint32_t size, std::string& out)
    {
        const int lc = props % 9, lp = (props / 9) % 5, pb = props / 45;
        std::vector<uint16_t> lit((size_t)0x300 << (lc + lp), 1024);
        auto model = std::vector<Model>(1);
        Model& m = model[0];
        std::fill_n(reinterpret_cast<uint16_t*>(&m), sizeof(Model) / 2, (uint16_t)1024);

        Next();
        for (int i = 0; i < 4; ++i) m_code = (m_code << 8) | Next();

        out.clear(); out.reserve(size);
        uint32_t rep[4] = {};
        int st = 0;
        while (out.size() < size && !m_bad) {
            const uint32_t pos = (uint32_t)out.size();
            const int ps = pos & ((1 << pb) - 1);
            if (!Bit(m.match[st][ps])) {
                const uint8_t prev = pos ? (uint8_t)out[pos - 1] : 0;
                uint16_t* p = &lit[(size_t)0x300 * (((pos & ((1 << lp) - 1)) << lc) + (prev >> (8 - lc)))];
                uint32_t s = 1;
                if (st >= 7) {
                    if (rep[0] >= pos) return false;
                    uint32_t mb = (uint8_t)out[pos - rep[0] - 1];
                    while (s < 0x100) {
                        const uint32_t b = (mb >> 7) & 1; mb <<= 1;
                        const uint32_t g = Bit(p[((1 + b) << 8) + s]);
                        s = (s << 1) | g;
                        if (g != b) break;
                    }
                }
                while (s < 0x100) s = (s << 1) | Bit(p[s]);
                out.push_back((char)(uint8_t)s);
                st = st < 4 ? 0 : (st < 10 ? st - 3 : st - 6);
                continue;
            }
            uint32_t len;
            if (Bit(m.rep[st])) {
                if (!pos) return false;
                if (!Bit(m.rep0[st])) {
                    if (!Bit(m.rep0Long[st][ps])) {
                        if (rep[0] >= pos) return false;
                        st = st < 7 ? 9 : 11;
                        out.push_back(out[pos - rep[0] - 1]);
                        continue;
                    }
                } else {
                    uint32_t d;
                    if (!Bit(m.rep1[st])) d = rep[1];
                    else { if (!Bit(m.rep2[st])) d = rep[2]; else { d = rep[3]; rep[3] = rep[2]; } rep[2] = rep[1]; }
                    rep[1] = rep[0]; rep[0] = d;
                }
                len = Length(m.repLen, ps);
                st = st < 7 ? 8 : 11;
            } else {
                rep[3] = rep[2]; rep[2] = rep[1]; rep[1] = rep[0];
                len = Length(m.len, ps);
                st = st < 7 ? 7 : 10;
                const uint32_t ds = Tree(m.slot[(std::min)(len, 3u)], 6);
                if (ds < 4) rep[0] = ds;
                else {
                    const int nb = (int)(ds >> 1) - 1;
                    uint32_t d = (2 | (ds & 1)) << nb;
                    if (ds < 14) d += Reverse(m.spec + d - ds, nb);
                    else { d += Direct(nb - 4) << 4; d += Reverse(m.align, 4); }
                    rep[0] = d;
                    if (d == 0xFFFFFFFF) break;   // end marker
                }
            }
            if (rep[0] >= pos) return false;
            for (uint32_t i = 0, n = len + 2; i < n && out.size() < size; ++i) out.push_back(out[out.size() - rep[0] - 1]);
        }
        return out.size() == size && !m_bad;
    }
};

// ---- map sun -----------------------------------------------------------------------------------
// Travel direction from pitch / yaw, vrad's way (utils/vrad/lightmap.cpp SetupLightNormalFromProps): negative = down.
inline V SunDir(float pitch, float yaw)
{
    const float k = 3.14159265f / 180.f, p = pitch * k, y = yaw * k;
    return { std::cos(y) * std::cos(p), std::sin(y) * std::cos(p), std::sin(p) };
}

// First light_environment of the entity lump = what vrad baked the sun shadows with. False = none, or it points up.
// color = its _light, brightest channel 1.
inline bool ParseSun(const std::string& ents, V& dir, V* color = nullptr)
{
    size_t at = 0;
    while ((at = ents.find('{', at)) != std::string::npos) {
        const size_t end = ents.find('}', at);
        if (end == std::string::npos) return false;
        float pitch = 0.f, angle = 0.f, a[3] = {}, l[3] = {};
        bool sun = false;
        std::string key;
        for (size_t q = ents.find('"', at); q < end;) {
            const size_t e = ents.find('"', q + 1);
            if (e == std::string::npos) break;
            std::string s = ents.substr(q + 1, e - q - 1);
            if (key.empty()) { key = s; for (char& c : key) c = (char)tolower((unsigned char)c); if (key.empty()) key = "?"; }
            else {
                if (key == "classname") sun = s == "light_environment";
                else if (key == "pitch") pitch = (float)atof(s.c_str());
                else if (key == "angle") angle = (float)atof(s.c_str());
                else if (key == "angles") {
                    char* c = s.data();
                    for (float& f : a) f = std::strtof(c, &c);
                } else if (key == "_light") {
                    char* c = s.data();
                    for (float& f : l) f = std::strtof(c, &c);
                }
                key.clear();
            }
            q = ents.find('"', e + 1);
        }
        const float top = (std::max)({ l[0], l[1], l[2] });
        if (sun && color && top > 0.f) *color = { (std::max)(l[0] / top, 0.f), (std::max)(l[1] / top, 0.f), (std::max)(l[2] / top, 0.f) };
        if (sun) { dir = SunDir(pitch ? pitch : a[0], angle ? angle : a[1]); return dir.z < -0.01f; }
        at = end + 1;
    }
    return false;
}

// ---- map lights --------------------------------------------------------------------------------
// LUMP_WORLDLIGHTS (15, hdr 54): every light vrad lit the map with (public/bspfile.h dworldlight_t, 88 bytes;
// lump version 1 of newer engines puts 12 more after the normal). Strength in vrad's own units, so a lamp and
// the sun compare: stock maps have the sun near 2, a ceiling lamp 100 u off near 1..2.5.
enum { emitSurface, emitPoint, emitSpot, emitSky, emitQuake, emitSkyAmbient };
struct MapLight {
    V pos, normal, color;      // normal: where a spot / surface / the sun sends its light. color: brightest channel 1
    int type = emitPoint;
    float power = 0.f, stopdot = 0.f, stopdot2 = 0.f, exponent = 0.f, radius = 0.f, c = 0.f, l = 0.f, q = 0.f;
};

// False = not that lump. sun = its emit_skylight (power 0: the map has none). Sky ambient has no direction: not a
// lamp, sky gets it (power 0: none).
inline bool ParseLights(const uint8_t* d, size_t n, int version, std::vector<MapLight>& out, MapLight& sun, MapLight* sky = nullptr)
{
    size_t stride = version >= 1 ? 100 : 88;
    if (n % stride && n % (188 - stride) == 0) stride = 188 - stride;   // the size knows better than the version field
    const size_t skip = stride - 88;
    out.clear();
    sun = {};
    if (sky) *sky = {};
    if (!n || n % stride) return false;
    for (size_t at = 0; at < n; at += stride) {
        float f[9], g[7];
        int i[3];
        memcpy(f, d + at, 36); memcpy(i, d + at + 36 + skip, 12); memcpy(g, d + at + 48 + skip, 28);
        MapLight m;
        m.pos = { f[0], f[1], f[2] }; m.normal = { f[6], f[7], f[8] };
        m.type = i[1];
        m.power = f[3] * 0.299f + f[4] * 0.587f + f[5] * 0.114f;
        const float top = (std::max)({ f[3], f[4], f[5] });
        if (!std::isfinite(m.power + Dot(m.pos, m.pos) + Dot(m.normal, m.normal)) || m.power <= 0.f || top <= 0.f) continue;
        m.color = { (std::max)(f[3] / top, 0.f), (std::max)(f[4] / top, 0.f), (std::max)(f[5] / top, 0.f) };
        m.stopdot = g[0]; m.stopdot2 = g[1]; m.exponent = g[2]; m.radius = g[3]; m.c = g[4]; m.l = g[5]; m.q = g[6];
        if (m.type == emitSky) { if (sun.power <= 0.f) sun = m; continue; }
        if (m.type == emitSkyAmbient) { if (sky && sky->power <= 0.f) *sky = m; continue; }
        if (m.type == emitSurface || m.type == emitPoint || m.type == emitSpot) out.push_back(m);
    }
    return true;
}

// What a sun shadow multiplies open ground by, per channel, as vrad baked the map's own: lit ground = sun * sin(height)
// + sky, shaded ground = sky alone (utils/vrad/lightmap.cpp: GatherSampleSkyLightSSE dot(n, to sun), GatherSampleAmbientSkySSE
// 1 under open sky). Linear light -> the frame's gamma 2.2. So a player's shadow is as deep and as blue as the
// building's shadow next to it. Plus the sunlit ground around giving light back into the shade: without it ctf_2fort
// (sun 10 x its sky) came out at 0.34, deeper than its baked shadows are. Never past 0.9: a white sky would shade to nothing.
// False = no sun or no sky light: the caller keeps its own colour.
// ponytail: one bounce share for every place (0.15 of the sun on the ground), vrad's real one differs by spot; per
// map fit against the lightmaps if a map reads off.
constexpr float k_shadeBounce = 0.15f;
inline bool MapShade(const MapLight& sun, const MapLight& sky, V sunDir, float out[3])
{
    if (sun.power <= 0.f || sky.power <= 0.f || sunDir.z > -0.01f) return false;
    const auto raw = [](const MapLight& m) {   // color has its brightest channel at 1, power is the luma of the real one
        const float l = m.color.x * 0.299f + m.color.y * 0.587f + m.color.z * 0.114f;
        return m.color * (m.power / (std::max)(l, 1e-6f));
    };
    const V s = raw(sun) * -sunDir.z, a = raw(sky);
    const float sv[3] = { s.x, s.y, s.z }, av[3] = { a.x, a.y, a.z };
    for (int i = 0; i < 3; ++i) out[i] = (std::min)(std::pow((av[i] + k_shadeBounce * sv[i]) / (std::max)(av[i] + (1.f + k_shadeBounce) * sv[i], 1e-6f), 1.f / 2.2f), 0.9f);
    return true;
}

// Light a lamp sends to p with nothing in the way and no surface angle (vrad GatherSampleStandardLightSSE).
inline float LightAt(const MapLight& m, V p)
{
    const V d = p - m.pos;
    const float d2 = (std::max)(Dot(d, d), 1.f), len = std::sqrt(d2);
    if (m.radius > 0.f && len > m.radius) return 0.f;
    const float along = Dot(d, m.normal) / len, fall = m.c + m.l * len + m.q * d2;
    float f = 0.f;
    if (m.type == emitSurface) f = (std::max)(along, 0.f) / d2;
    else if (fall > 1e-9f) {
        f = 1.f / fall;
        if (m.type == emitSpot) {
            if (along <= m.stopdot2) return 0.f;
            f *= along;
            if (along <= m.stopdot && m.stopdot > m.stopdot2) {
                float k = std::clamp((along - m.stopdot2) / (m.stopdot - m.stopdot2), 0.f, 1.f);
                if (m.exponent != 0.f && m.exponent != 1.f) k = std::pow(k, m.exponent);
                f *= k;
            }
        }
    }
    return m.power * f;
}

// The few lamps that matter at a spot, strongest first. Walls are the caller's rays.
constexpr int k_lampPick = 6;
struct LampPick { int idx[k_lampPick]; float e[k_lampPick]; int n = 0; };

inline void PickLamps(const std::vector<MapLight>& ls, V p, LampPick& out)
{
    out.n = 0;
    for (size_t i = 0; i < ls.size(); ++i) {
        const float e = LightAt(ls[i], p);
        if (e <= 0.f || (out.n == k_lampPick && e <= out.e[k_lampPick - 1])) continue;
        int k = out.n < k_lampPick ? out.n++ : k_lampPick - 1;
        for (; k > 0 && out.e[k - 1] < e; --k) { out.e[k] = out.e[k - 1]; out.idx[k] = out.idx[k - 1]; }
        out.e[k] = e; out.idx[k] = (int)i;
    }
}

// All of them as one light. mean = where the light travels, as long as it is one-sided: 1 = a single lamp,
// near 0 = lamps all around, and a shadow under that would be a lie. soft = tan of how wide the lamps look.
struct Lamp { V mean, color{ 1.f, 1.f, 1.f }; float power = 0.f, soft = 0.25f; };

inline Lamp MixLamps(const std::vector<MapLight>& ls, const LampPick& pk, const float* seen, V p)
{
    Lamp o;
    V col;
    float soft = 0.f;
    for (int i = 0; i < pk.n; ++i) {
        const MapLight& m = ls[pk.idx[i]];
        const V d = p - m.pos;
        const float len = (std::max)(Len(d), 1.f);
        // a lamp one walks through has no side to throw a shadow to, and its direction would spin
        const float w = pk.e[i] * seen[i] * std::clamp((len - 24.f) / 40.f, 0.f, 1.f);
        o.mean = o.mean + d * (w / len); o.power += w; col = col + m.color * w;
        soft += w * std::clamp(10.f / len, 0.03f, 0.3f);   // a lamp about 20 u across
    }
    if (o.power <= 1e-6f) return {};
    const float inv = 1.f / o.power;
    o.mean = o.mean * inv; o.color = col * inv; o.soft = soft * inv;
    return o;
}

// ---- sun reach grid ----------------------------------------------------------------------------
// Does the sun get to a place: one ray per 64 u cell, kept in a block of cells around the eye that the screen
// passes read per pixel. Texel = cell index wrapped, so walking only re-traces the slab that came in.
// ponytail: one block, 1024 u to each side and 512 up / down; past it the passes fall back to "is the eye
// outdoors". A second, coarser block is the upgrade if far rooms matter.
constexpr int   k_volXY = 32, k_volZ = 16, k_volCells = k_volXY * k_volXY * k_volZ;
constexpr float k_volCell = 64.f;
constexpr uint8_t k_volNone = 128;                 // no answer: inside a wall, or not traced yet. Else 0 / 255
constexpr uint32_t k_volEmpty = 0xFFFFFFFFu;

inline int VolCell(float w) { return (int)std::floor(w / k_volCell); }
inline int VolTexel(int ix, int iy, int iz) { return ((iz & (k_volZ - 1)) * k_volXY + (iy & (k_volXY - 1))) * k_volXY + (ix & (k_volXY - 1)); }
inline uint32_t VolKey(int ix, int iy, int iz) { return (uint32_t)((ix + 512) & 1023) | ((uint32_t)((iy + 512) & 1023) << 10) | ((uint32_t)((iz + 512) & 1023) << 20); }
// The cell a texel stands for while the block is centred on cell `at` (block = at - half .. at + half - 1)
inline int VolCellOf(int texel, int at, int size) { const int lo = at - size / 2; return lo + ((texel - lo) & (size - 1)); }

struct VolOff { int8_t x, y, z; };
// Every cell of the block as an offset from the eye's cell, nearest first
inline std::vector<VolOff> VolOrder()
{
    std::vector<VolOff> o;
    o.reserve(k_volCells);
    for (int z = -k_volZ / 2; z < k_volZ / 2; ++z) for (int y = -k_volXY / 2; y < k_volXY / 2; ++y) for (int x = -k_volXY / 2; x < k_volXY / 2; ++x)
        o.push_back({ (int8_t)x, (int8_t)y, (int8_t)z });
    std::stable_sort(o.begin(), o.end(), [](VolOff a, VolOff b) { return a.x * a.x + a.y * a.y + a.z * a.z < b.x * b.x + b.y * b.y + b.z * b.z; });
    return o;
}

// What a texel shows: its own answer, or for a cell with none the mean of the answers next to it, or `fallback`.
inline uint8_t VolShow(const uint8_t* raw, int t, uint8_t fallback)
{
    if (raw[t] != k_volNone) return raw[t];
    const int x = t % k_volXY, y = t / k_volXY % k_volXY, z = t / (k_volXY * k_volXY);
    const int near_[6] = { VolTexel(x - 1, y, z), VolTexel(x + 1, y, z), VolTexel(x, y - 1, z), VolTexel(x, y + 1, z), VolTexel(x, y, z - 1), VolTexel(x, y, z + 1) };
    int sum = 0, n = 0;
    for (int k : near_) if (raw[k] != k_volNone) { sum += raw[k]; ++n; }
    return n ? (uint8_t)(sum / n) : fallback;
}

// view-space point -> grid uvw (the sampler wraps): rows for the three world axes
inline void VolRows(V org, V right, V up, V fwd, float r[3][4])
{
    const float inv[3] = { 1.f / (k_volXY * k_volCell), 1.f / (k_volXY * k_volCell), 1.f / (k_volZ * k_volCell) };
    const float o[3] = { org.x, org.y, org.z }, a[3][3] = { { right.x, up.x, fwd.x }, { right.y, up.y, fwd.y }, { right.z, up.z, fwd.z } };
    for (int i = 0; i < 3; ++i) { for (int k = 0; k < 3; ++k) r[i][k] = a[i][k] * inv[i]; r[i][3] = o[i] * inv[i]; }
}

// ---- world shape -------------------------------------------------------------------------------
// The map's own brushes as a signed distance field around the eye: what a light ray meets after it has left the
// frame (the depth buffer ends at the rim, the map does not). Engine-free: lumps in, bytes out, runs on a worker.
// A brush = planes facing out (public/bspfile.h dbrush_t, dbrushside_t, dplane_t); vbsp adds the six axis planes
// to every one (utils/vbsp/writebsp.cpp "add any axis planes"), so its box is in the planes.
// Terrain (displacements, 245 of 249 installed maps have them) goes in as a 24 u slab under each of its triangles,
// a brush like any other to the baker.
// ponytail: static props (game lump 35) are not in it: rays past the rim go through them. Their collision hulls
// into the same field is the upgrade.
constexpr int   k_sdfXY = 128, k_sdfZ = 64, k_sdfCells = k_sdfXY * k_sdfXY * k_sdfZ;
constexpr float k_sdfCell = 16.f;       // a 16 u wall always holds a cell centre or lies between two that read +-8: never lost
constexpr float k_sdfFar = 40.f;        // how far a brush is looked at around itself: past that a cell reads "40 or more".
                                        // 95.5 (all a byte holds) until terrain came in: its thousands of small slabs each
                                        // touched 30 times the cells. A ray's reach is 112 u: three steps of 40.
constexpr float k_sdfDeep = 32.f;       // deepest inside. byte = d * 2 + 64

inline uint8_t SdfByte(float d) { return (uint8_t)std::clamp(d * 2.f + 64.5f, 0.f, 255.f); }
inline float   SdfUnits(uint8_t b) { return (float)b * 0.5f - k_sdfDeep; }

struct Brush { float lo[3], hi[3]; int first, count; };          // planes: 4 floats each (normal, dist) in Solids::planes
struct Solids { std::vector<float> planes; std::vector<Brush> brushes; int skipped = 0, terrain = 0; };   // terrain = how many of the brushes are slabs
struct SolidLumps {
    std::string planes, brushes, sides, texinfo, models, nodes, leafs, leafBrushes; int leafVersion = 1;   // 1 18 19 6 14 5 10 17, lump 10's version
    std::string disps, dispVerts, faces, surfEdges, edges, points;                                         // 26 33 7 13 12 3: terrain, may be empty
};

// One displacement's grid, row by row: n + 1 points a side (public/builddisp.cpp GenerateDispSurf). The face's four
// corners in its own winding, turned so the one nearest startPosition comes first; a point = its place on the flat
// face (between edge 0->1 and edge 3->2) + its vector * distance. normal = the side the terrain shows on. False = bad data.
inline bool DispGrid(const SolidLumps& l, size_t d, std::vector<V>& pts, int& n, V& normal)
{
    const size_t nFaces = l.faces.size() / 56, nSurf = l.surfEdges.size() / 4, nEdges = l.edges.size() / 4, nPts = l.points.size() / 12, nVerts = l.dispVerts.size() / 20;
    if ((d + 1) * 176 > l.disps.size()) return false;
    const char* di = l.disps.data() + d * 176;
    float start[3]; int vertStart, power; uint16_t face;
    memcpy(start, di, 12); memcpy(&vertStart, di + 12, 4); memcpy(&power, di + 20, 4); memcpy(&face, di + 36, 2);
    if (power < 2 || power > 4 || face >= nFaces) return false;
    n = 1 << power;
    const size_t count = (size_t)(n + 1) * (n + 1);
    if (vertStart < 0 || (size_t)vertStart + count > nVerts) return false;
    const char* f = l.faces.data() + (size_t)face * 56;
    uint16_t plane; int firstEdge; int16_t numEdges;
    memcpy(&plane, f, 2); memcpy(&firstEdge, f + 4, 4); memcpy(&numEdges, f + 8, 2);
    if (numEdges != 4 || firstEdge < 0 || (size_t)firstEdge + 4 > nSurf || ((size_t)plane + 1) * 20 > l.planes.size()) return false;
    float pn[3]; memcpy(pn, l.planes.data() + (size_t)plane * 20, 12);
    normal = V{ pn[0], pn[1], pn[2] };   // `side` does not turn it (vrad, engine)
    V c[4];
    int first = 0; float best = 1e30f;
    for (int k = 0; k < 4; ++k) {
        int se; memcpy(&se, l.surfEdges.data() + (size_t)(firstEdge + k) * 4, 4);
        const size_t e = (size_t)(se < 0 ? -(long long)se : se);
        if (e >= nEdges) return false;
        uint16_t v; memcpy(&v, l.edges.data() + e * 4 + (se < 0 ? 2 : 0), 2);
        if (v >= nPts) return false;
        float p[3]; memcpy(p, l.points.data() + (size_t)v * 12, 12);
        c[k] = { p[0], p[1], p[2] };
        const V off = c[k] - V{ start[0], start[1], start[2] };
        if (Dot(off, off) < best) { best = Dot(off, off); first = k; }
    }
    const V p0 = c[first], p1 = c[(first + 1) & 3], p2 = c[(first + 2) & 3], p3 = c[(first + 3) & 3];
    pts.resize(count);
    for (int i = 0; i <= n; ++i) {
        const float fi = (float)i / (float)n;
        const V a = p0 + (p1 - p0) * fi, b = p3 + (p2 - p3) * fi;
        for (int j = 0; j <= n; ++j) {
            float v[4]; memcpy(v, l.dispVerts.data() + ((size_t)vertStart + (size_t)i * (n + 1) + j) * 20, 16);
            const V at = a + (b - a) * ((float)j / (float)n) + V{ v[0], v[1], v[2] } * v[3];
            if (!std::isfinite(Dot(at, at)) || Dot(at, at) > 1e10f) return false;
            pts[(size_t)i * (n + 1) + j] = at;
        }
    }
    return true;
}

// A flat piece of terrain (3 or 4 corners in order) as a brush: its plane on top (facing the way `side` does), the
// same 24 u under it (a cell centre always lies inside, so the field reads solid), a wall along each edge, its box.
inline void AddSlab(Solids& out, const V* p, int corners, V side)
{
    V n = corners == 4 ? Cross(p[2] - p[0], p[3] - p[1]) : Cross(p[1] - p[0], p[2] - p[0]);
    const float area = Len(n);
    if (area < 1.f) return;                       // a sliver: nothing a 16 u cell would see
    n = n * ((Dot(n, side) < 0.f ? -1.f : 1.f) / area);
    constexpr float k_deep = 24.f;
    Brush br{ { 1e9f, 1e9f, 1e9f }, { -1e9f, -1e9f, -1e9f }, (int)(out.planes.size() / 4), 0 };
    const auto plane = [&](V m, float d) { const float q[4] = { m.x, m.y, m.z, d }; out.planes.insert(out.planes.end(), q, q + 4); ++br.count; };
    V mid;
    float top = -1e30f;
    for (int k = 0; k < corners; ++k) { mid = mid + p[k] * (1.f / (float)corners); top = (std::max)(top, Dot(n, p[k])); }
    plane(n, top);
    plane(n * -1.f, k_deep - top);
    for (int k = 0; k < corners; ++k) {
        V m = Norm(Cross(p[(k + 1) % corners] - p[k], n));
        if (Dot(m, mid - p[k]) > 0.f) m = m * -1.f;
        plane(m, (std::max)(Dot(m, p[k]), Dot(m, p[(k + 1) % corners])));
        const V low = p[k] - n * k_deep;
        const float hi[3] = { (std::max)(p[k].x, low.x), (std::max)(p[k].y, low.y), (std::max)(p[k].z, low.z) };
        const float lo[3] = { (std::min)(p[k].x, low.x), (std::min)(p[k].y, low.y), (std::min)(p[k].z, low.z) };
        for (int x = 0; x < 3; ++x) { br.hi[x] = (std::max)(br.hi[x], hi[x]); br.lo[x] = (std::min)(br.lo[x], lo[x]); }
    }
    for (int x = 0; x < 3; ++x) {
        V m; (x == 0 ? m.x : x == 1 ? m.y : m.z) = 1.f;
        plane(m, br.hi[x]); plane(m * -1.f, -br.lo[x]);
    }
    out.brushes.push_back(br);
    ++out.terrain;
}

// Every displacement as slabs. At most 8 quads a side: a 16 u cell sees no more of a power 4 one. A quad that is flat
// to 3 u is one slab, a bent one two triangles (most ground is flat enough: a third fewer planes to ask per cell).
// Returns how many displacements were not understood.
inline int AddTerrain(const SolidLumps& l, Solids& out)
{
    int bad = 0, n = 0;
    std::vector<V> g;
    V side;
    for (size_t d = 0; d < l.disps.size() / 176; ++d) {
        if (!DispGrid(l, d, g, n, side)) { ++bad; continue; }
        const int step = n > 8 ? n / 8 : 1, row = n + 1;
        for (int i = 0; i < n; i += step) for (int j = 0; j < n; j += step) {
            const V q[4] = { g[(size_t)i * row + j], g[(size_t)(i + step) * row + j], g[(size_t)(i + step) * row + j + step], g[(size_t)i * row + j + step] };
            const V qn = Norm(Cross(q[2] - q[0], q[3] - q[1]));
            if (std::fabs(Dot(qn, q[1] - q[0])) < 3.f && std::fabs(Dot(qn, q[3] - q[0])) < 3.f) { AddSlab(out, q, 4, side); continue; }
            const V t0[3] = { q[0], q[1], q[2] }, t1[3] = { q[0], q[2], q[3] };
            AddSlab(out, t0, 3, side);
            AddSlab(out, t1, 3, side);
        }
    }
    return bad;
}

// What stands in the map and is seen: solid or glass, of the world model (a door's brushes move, a trigger's are
// nothing), with at least one drawn face (a clip wall, a sealing nodraw block shade nothing one can see) and no sky
// face (the sky's box is a brush too). False = lumps not understood.
// Which brushes belong to a model (0 = the world, others: doors and such): every leaf under its head node. False = bad data.
inline bool WorldBrushes(const SolidLumps& l, std::vector<uint8_t>& world, size_t model = 0)
{
    const size_t nNodes = l.nodes.size() / 32, nLeafBrushes = l.leafBrushes.size() / 2, nBrushes = l.brushes.size() / 12;
    // leaf: 32 bytes, 56 in lump version 0 (ambient light cube inside). By the version, as a size of n * 224 fits both;
    // a size that does not fit it gets the other.
    size_t leaf = l.leafVersion == 0 ? 56 : 32;
    if (l.leafs.size() % leaf) leaf = 88 - leaf;
    const size_t nLeafs = l.leafs.size() % leaf ? 0 : l.leafs.size() / leaf;
    if (!nLeafs || l.models.size() / 48 <= model) return false;
    const auto i32 = [](const std::string& s, size_t at) { int v; memcpy(&v, s.data() + at, 4); return v; };
    const auto u16 = [](const std::string& s, size_t at) { uint16_t v; memcpy(&v, s.data() + at, 2); return v; };
    world.assign(nBrushes, 0);
    std::vector<int> todo{ i32(l.models, model * 48 + 36) };
    for (size_t guard = 0; !todo.empty() && guard < nNodes + nLeafs + 1; ++guard) {
        const int n = todo.back(); todo.pop_back();
        if (n >= 0) {
            if ((size_t)n >= nNodes) return false;
            todo.push_back(i32(l.nodes, (size_t)n * 32 + 4)); todo.push_back(i32(l.nodes, (size_t)n * 32 + 8));
            continue;
        }
        const size_t at = (size_t)(-1 - n);
        if (at >= nLeafs) return false;
        const size_t first = u16(l.leafs, at * leaf + 24), count = u16(l.leafs, at * leaf + 26);
        for (size_t k = first; k < first + count && k < nLeafBrushes; ++k) { const size_t b = u16(l.leafBrushes, k * 2); if (b < nBrushes) world[b] = 1; }
    }
    return true;
}

inline bool ParseSolids(const SolidLumps& l, Solids& out)
{
    out = {};
    const size_t nPlanes = l.planes.size() / 20, nBrushes = l.brushes.size() / 12, nSides = l.sides.size() / 8, nTex = l.texinfo.size() / 72;
    if (!nPlanes || !nBrushes || !nSides || l.planes.size() % 20 || l.brushes.size() % 12 || l.sides.size() % 8) return false;
    const auto i32 = [](const std::string& s, size_t at) { int v; memcpy(&v, s.data() + at, 4); return v; };
    const auto u16 = [](const std::string& s, size_t at) { uint16_t v; memcpy(&v, s.data() + at, 2); return v; };

    std::vector<uint8_t> world;
    if (!WorldBrushes(l, world)) return false;

    for (size_t b = 0; b < nBrushes; ++b) {
        const int first = i32(l.brushes, b * 12), count = i32(l.brushes, b * 12 + 4), contents = i32(l.brushes, b * 12 + 8);
        if (!world[b] || !(contents & 0x3) || first < 0 || count < 4 || (size_t)first + (size_t)count > nSides) continue;   // CONTENTS_SOLID | CONTENTS_WINDOW
        Brush br{ { -1e9f, -1e9f, -1e9f }, { 1e9f, 1e9f, 1e9f }, (int)(out.planes.size() / 4), 0 };
        bool drawn = false, sky = false, ok = true;
        for (int s = first; s < first + count && ok; ++s) {
            const size_t plane = u16(l.sides, (size_t)s * 8);
            const int16_t tex = (int16_t)u16(l.sides, (size_t)s * 8 + 2), bevel = (int16_t)u16(l.sides, (size_t)s * 8 + 6);
            if (plane >= nPlanes) { ok = false; break; }
            float p[4];
            memcpy(p, l.planes.data() + plane * 20, 16);
            if (!std::isfinite(p[0] + p[1] + p[2] + p[3])) { ok = false; break; }
            if (!bevel && tex >= 0 && (size_t)tex < nTex) {
                const int flags = i32(l.texinfo, (size_t)tex * 72 + 64);
                sky   |= (flags & 0x6) != 0;                // SURF_SKY2D | SURF_SKY
                drawn |= (flags & 0x3C6) == 0;              // none of sky, SURF_TRIGGER, SURF_NODRAW, SURF_HINT, SURF_SKIP
            }
            for (int k = 0; k < 3; ++k) {
                if (p[k] > 0.9999f)  br.hi[k] = (std::min)(br.hi[k], p[3]);
                if (p[k] < -0.9999f) br.lo[k] = (std::max)(br.lo[k], -p[3]);
            }
            out.planes.insert(out.planes.end(), p, p + 4);
            ++br.count;
        }
        for (int k = 0; k < 3 && ok; ++k) ok = br.lo[k] > -40000.f && br.hi[k] < 40000.f && br.hi[k] > br.lo[k];   // all six axis planes there
        if (!ok || !drawn || sky) { out.planes.resize((size_t)br.first * 4); out.skipped += !ok; continue; }
        out.brushes.push_back(br);
    }
    out.skipped += AddTerrain(l, out);
    return true;
}

// The field for the block of cells that starts at cell org (world = cell * 16). Outside a brush the largest plane
// distance is the distance to it, or a little under it past an edge (the axis planes hold that inside its box): a
// ray stepping by it never jumps a wall. Inside it is how deep. out = k_sdfCells bytes.
inline void BakeSdf(const Solids& s, const int org[3], uint8_t* out)
{
    memset(out, SdfByte(k_sdfFar), k_sdfCells);
    static const int dims[3] = { k_sdfXY, k_sdfXY, k_sdfZ };
    std::vector<float> base;
    for (const Brush& b : s.brushes) {
        int lo[3], hi[3];
        bool in = true;
        for (int k = 0; k < 3 && in; ++k) {   // cells whose centre lies within k_sdfFar of its box
            lo[k] = (std::max)((int)std::ceil((b.lo[k] - k_sdfFar) / k_sdfCell - 0.5f) - org[k], 0);
            hi[k] = (std::min)((int)std::floor((b.hi[k] + k_sdfFar) / k_sdfCell - 0.5f) - org[k], dims[k] - 1);
            in = lo[k] <= hi[k];
        }
        if (!in) continue;
        const float* p = s.planes.data() + (size_t)b.first * 4;
        base.resize((size_t)b.count);
        for (int z = lo[2]; z <= hi[2]; ++z) for (int y = lo[1]; y <= hi[1]; ++y) {
            const float cy = ((float)(org[1] + y) + 0.5f) * k_sdfCell, cz = ((float)(org[2] + z) + 0.5f) * k_sdfCell;
            for (int i = 0; i < b.count; ++i) base[i] = p[i * 4 + 1] * cy + p[i * 4 + 2] * cz - p[i * 4 + 3];
            uint8_t* row = out + ((size_t)z * k_sdfXY + y) * k_sdfXY;
            for (int x = lo[0]; x <= hi[0]; ++x) {
                const float cx = ((float)(org[0] + x) + 0.5f) * k_sdfCell;
                float d = -1e9f;
                for (int i = 0; i < b.count; ++i) d = (std::max)(d, base[i] + p[i * 4] * cx);
                const uint8_t v = SdfByte(d);
                if (v < row[x]) row[x] = v;
            }
        }
    }
}

// The block around a spot: its first cell, snapped to 4 cells so a re-bake a few steps on reads the same at a place
inline void SdfOrigin(V eye, int org[3])
{
    static const int dims[3] = { k_sdfXY, k_sdfXY, k_sdfZ };
    const float e[3] = { eye.x, eye.y, eye.z };
    for (int k = 0; k < 3; ++k) org[k] = ((int)std::floor(e[k] / (k_sdfCell * 4.f) + 0.5f)) * 4 - dims[k] / 2;
}

// view-space point -> field uvw (clamped sampler): rows for the three world axes
inline void SdfRows(V eye, V right, V up, V fwd, const int org[3], float r[3][4])
{
    const float inv[3] = { 1.f / (k_sdfXY * k_sdfCell), 1.f / (k_sdfXY * k_sdfCell), 1.f / (k_sdfZ * k_sdfCell) };
    const float o[3] = { eye.x, eye.y, eye.z }, a[3][3] = { { right.x, up.x, fwd.x }, { right.y, up.y, fwd.y }, { right.z, up.z, fwd.z } };
    for (int i = 0; i < 3; ++i) { for (int k = 0; k < 3; ++k) r[i][k] = a[i][k] * inv[i]; r[i][3] = (o[i] - (float)org[i] * k_sdfCell) * inv[i]; }
}

// ---- gun normals -------------------------------------------------------------------------------
// The depth buffer knows a model's flat polygons, the model itself has smooth normals. To get those the viewmodel is
// drawn a second time, white, lit by nothing but an ambient cube whose six faces are picked so that the lit colour
// IS the world normal: the engine's vertex shader adds n.x^2 * face(+-x) + n.y^2 * face(+-y) + n.z^2 * face(+-z)
// (stdshaders common_vs_fxc.h AmbientLight), and with face(+x) = (1, .5, .5), face(-x) = (0, .5, .5) and so on, red
// comes out as 0.5 + 0.5 * sign(n.x) * n.x^2. All of it times a scale nobody tells us (tone mapping, overbright),
// and gamma encoded: the scale is measured off the picture (the three channels of a true pixel add up in one way only).
constexpr float k_cubeScale = 0.3f;   // head room: the engine's own scale can reach 3 before a channel clips

inline void NormalCube(float cube[6][3])   // +x -x +y -y +z -z
{
    for (int f = 0; f < 6; ++f) for (int c = 0; c < 3; ++c) cube[f][c] = k_cubeScale * (c == f / 2 ? (f & 1 ? 0.f : 1.f) : 0.5f);
}
inline float SrgbToLinear(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
inline float LinearToSrgb(float c) { return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.f / 2.4f) - 0.055f; }
inline V EncodeNormal(V n)                 // linear, scale 1
{
    const auto ch = [](float v) { return 0.5f + (v < 0.f ? -0.5f : 0.5f) * v * v; };
    return { ch(n.x), ch(n.y), ch(n.z) };
}
// How far a (linear colour / scale) is from being a normal at all: 0 = it is one
inline float NormalMiss(V a) { return std::fabs(2.f * (std::fabs(a.x - 0.5f) + std::fabs(a.y - 0.5f) + std::fabs(a.z - 0.5f)) - 1.f); }
inline V DecodeNormal(V a)
{
    const auto ch = [](float v) { const float s = 2.f * (v - 0.5f); return (s < 0.f ? -1.f : 1.f) * std::sqrt(std::fabs(s)); };
    return Norm(V{ ch(a.x), ch(a.y), ch(a.z) });
}

// The scale of a picture of such normals (b g r x bytes, black = nothing drawn): the one under which its pixels are
// normals. Both readings of the bytes are tried, gamma encoded and plain. ok() = it is such a picture.
struct NormalFit {
    float scale = 0.f, miss = 1.f;   // miss: mean NormalMiss at that scale
    bool gamma = true;
    int samples = 0;
    bool ok() const { return samples >= 24 && miss < 0.08f; }
};

inline NormalFit FitNormalScale(const uint8_t* bgrx, int pixels)
{
    NormalFit best;
    std::vector<V> lin[2];
    for (int i = 0; i < pixels; ++i) {
        const uint8_t* p = bgrx + (size_t)i * 4;
        if (p[0] + p[1] + p[2] < 12) continue;
        const V raw{ p[2] / 255.f, p[1] / 255.f, p[0] / 255.f };
        lin[0].push_back(raw);
        lin[1].push_back({ SrgbToLinear(raw.x), SrgbToLinear(raw.y), SrgbToLinear(raw.z) });
    }
    best.samples = (int)lin[0].size();
    if (best.samples < 24) return best;
    for (int g = 0; g < 2; ++g) {
        const auto miss = [&](float s) {
            float sum = 0.f;
            for (const V& v : lin[g]) sum += (std::min)(NormalMiss(v * (1.f / s)), 1.f);
            return sum / (float)lin[g].size();
        };
        float at = 0.f, low = 1e9f;
        for (int k = 0; k < 120; ++k) { const float s = 0.03f * std::pow(2.f / 0.03f, (float)k / 119.f), m = miss(s); if (m < low) { low = m; at = s; } }
        for (float span = 0.03f; span > 0.0005f; span *= 0.5f)   // the grid is 3.6 % wide: close in
            for (float s : { at * (1.f - span), at * (1.f + span) }) { const float m = miss(s); if (m < low) { low = m; at = s; } }
        if (low < best.miss) { best.miss = low; best.scale = at; best.gamma = g == 1; }
    }
    return best;
}

// ---- caster tile -------------------------------------------------------------------------------
// Ortho box looking down the sun: x / y across it, d = units along it from the near plane at `eye`.
struct Tile {
    V eye, x, y, dir;
    float half = 1.f, range = 1.f;
};

inline Tile FrameCaster(V mins, V maxs, V dir, float pad)
{
    Tile t;
    t.dir = dir;
    t.x = Norm(Cross(dir, std::fabs(dir.z) > 0.99f ? V{ 1.f, 0.f, 0.f } : V{ 0.f, 0.f, 1.f }));
    t.y = Cross(t.x, dir);
    const V c = (mins + maxs) * 0.5f, e = (maxs - mins) * 0.5f;
    const auto across = [&](V a) { return std::fabs(e.x * a.x) + std::fabs(e.y * a.y) + std::fabs(e.z * a.z); };
    t.half = (std::max)(across(t.x), across(t.y)) + pad;
    const float deep = across(dir) + 1.f;
    t.eye = c - dir * deep;
    t.range = deep * 2.f;
    return t;
}

// VMatrix layout (row major, column vectors), right handed like the engine's own view: x right, y up, z back
inline void ViewMatrix(const Tile& t, float m[4][4])
{
    const V back = t.dir * -1.f, r[3] = { t.x, t.y, back };
    for (int i = 0; i < 3; ++i) { m[i][0] = r[i].x; m[i][1] = r[i].y; m[i][2] = r[i].z; m[i][3] = -Dot(r[i], t.eye); }
    m[3][0] = m[3][1] = m[3][2] = 0.f; m[3][3] = 1.f;
}
inline void OrthoMatrix(const Tile& t, float m[4][4])
{
    memset(m, 0, 16 * sizeof(float));
    m[0][0] = m[1][1] = 1.f / t.half; m[2][2] = -1.f / t.range; m[3][3] = 1.f;   // z 0..1 over range
}

struct Cam { V org, right, up, fwd; float tanX = 1.f, tanY = 1.f; };

// view-space point (right, up, forward off the eye) -> tile uv + depth in units. + half a texel: d3d9 samples there
inline void TileRows(const Tile& t, const Cam& c, int size, float r[3][4])
{
    const V off = c.org - t.eye;
    const float s = 0.5f / t.half, h = 0.5f + 0.5f / (float)size;
    const auto row = [&](float* o, V a, float k, float add) {
        o[0] = Dot(a, c.right) * k; o[1] = Dot(a, c.up) * k; o[2] = Dot(a, c.fwd) * k; o[3] = Dot(a, off) * k + add;
    };
    row(r[0], t.x, s, h); row(r[1], t.y, -s, h); row(r[2], t.dir, 1.f, 0.f);
}

// Casters are ranked by score and cut at a limit. `cut` = score of the best one left out (0 = none left out).
// 1 well above it, 0 at it: who is about to be dropped has already faded.
inline float RankFade(float score, float cut) { return cut > 0.f ? std::clamp((score - cut) / (0.25f * cut), 0.f, 1.f) : 1.f; }

// Is a point (+ slack) inside the shadow volume: the gun sits at the eye
inline bool CoversPoint(const Tile& t, V p, float cap, float slack)
{
    const V o = p - t.eye;
    const float d = Dot(o, t.dir);
    return std::fabs(Dot(o, t.x)) < t.half + slack && std::fabs(Dot(o, t.y)) < t.half + slack && d > -slack && d < cap + slack;
}

// Screen rect (0..1) of everything the tile can shade out to depth `cap`. False = off screen.
inline bool ShadowRect(const Tile& t, const Cam& c, float cap, float zNear, float rc[4])
{
    float lo[2] = { 1e9f, 1e9f }, hi[2] = { -1e9f, -1e9f };
    int behind = 0, outL = 0, outR = 0, outT = 0, outB = 0;
    for (int i = 0; i < 8; ++i) {
        const V w = t.eye + t.x * (i & 1 ? t.half : -t.half) + t.y * (i & 2 ? t.half : -t.half) + t.dir * (i & 4 ? cap : 0.f) - c.org;
        const float x = Dot(w, c.right) / c.tanX, y = Dot(w, c.up) / c.tanY, z = Dot(w, c.fwd);
        outL += x < -z; outR += x > z; outB += y < -z; outT += y > z;   // clip planes, valid behind the eye too
        if (z < zNear) { ++behind; continue; }
        const float u = 0.5f + 0.5f * x / z, v = 0.5f - 0.5f * y / z;
        lo[0] = (std::min)(lo[0], u); hi[0] = (std::max)(hi[0], u); lo[1] = (std::min)(lo[1], v); hi[1] = (std::max)(hi[1], v);
    }
    if (behind == 8 || outL == 8 || outR == 8 || outT == 8 || outB == 8) return false;
    if (behind) { rc[0] = rc[1] = 0.f; rc[2] = rc[3] = 1.f; return true; }
    rc[0] = std::clamp(lo[0], 0.f, 1.f); rc[1] = std::clamp(lo[1], 0.f, 1.f);
    rc[2] = std::clamp(hi[0], 0.f, 1.f); rc[3] = std::clamp(hi[1], 0.f, 1.f);
    return rc[2] > rc[0] && rc[3] > rc[1];
}

}   // namespace sunsh
