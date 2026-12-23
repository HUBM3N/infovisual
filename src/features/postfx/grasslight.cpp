// Grass tufts in our light (part of maplight.cpp's "Replace the map's lighting").
// The engine draws them with the see-through things, AFTER the moment ours are relit, each in one colour vrad worked out:
// orange grass on teal ground (2026-12-23). No draw to catch up with there, but the colours lie in the game's memory and
// are read anew every frame, so they are rewritten at the source: TuftNow (maplight_math.h) splits each in sun and room
// and puts ours in. What was there is kept and put back the moment the world is the game's own again, and on eject.
// Main thread only. Every offset is pinned by tools/check_vtables.py ("grass").
#include "maplight.h"
#include "common.h"
#include <chrono>
#include <cstring>
#include <vector>

using namespace sunsh;

namespace {
struct Tuft { uint8_t* at; V p; uint8_t was[4], now[4]; bool fast; uint8_t seen; };   // seen: our sun reaches it, 0 / 1
struct Clump { V mid; int first, n, ver, sunVer; };        // ver 0: never worked out, the game's bytes are in place

constexpr int k_slotLeafData = 7;                          // CClientLeafSystem::GetSubSystemDataInLeaf(leaf, 0 = detail objects)
constexpr int k_offOld = 0x30, k_offOldCount = 0x40, k_offFast = 0xB0;           // CDetailObjectSystem
constexpr int k_oldSize = 56, k_oldAt = 16, k_oldColor = 40, k_oldBits = 44;     // CDetailModel; bits 2..3 = type, 0 is a model
constexpr int k_listCount = 8, k_listAt = 16;                                    // CFastDetailLeafSpriteList
constexpr int k_x4Size = 128, k_x4Color = 80;                                    // FastSpriteX4_t: x4 y4 z4 .. rgba[4]
constexpr int k_clump = 16;
constexpr float k_near = 2000.f;                           // the game fades tufts out around 1200 .. 1600 u

uint8_t* s_sys = nullptr;
void*    s_leafSys = nullptr;
std::vector<Tuft> s_tufts;
std::vector<Clump> s_clumps;
uint32_t s_epoch = 0;                                      // the map s_tufts point into, 0 = none read
const void* s_of[2] = {}; int s_ofCount = 0;               // the game's own arrays then
bool     s_shown = false, s_failed = false;
int      s_ver = 0, s_sunVer = 0, s_bakeVer = 0;
size_t   s_cursor = 0;
TuftLight s_set;
V        s_dir;

void Find()
{
    static bool done = false;
    if (done) return;
    done = true;
    HMODULE client = GetModuleHandleA("client.dll");
    if (!client || s_sys) return;
    s_leafSys = GetInterface("client.dll", "ClientLeafSystem002");
    // BuildRenderablesList: DetailObjectSystem()->GetDetailModel(idx)
    if (const uint8_t* at = PatternScan(client, "E8 ? ? ? ? 8B D7 48 8B C8 4C 8B 00 41 FF 50 70")) {
        int rel; memcpy(&rel, at + 1, 4);
        const uint8_t* fn = at + 5 + rel;                  // lea rax, [the object]; ret
        if (fn[0] == 0x48 && fn[1] == 0x8D && fn[2] == 0x05 && fn[7] == 0xC3) { memcpy(&rel, fn + 3, 4); s_sys = (uint8_t*)fn + 7 + rel; }
    }
    if (!s_sys || !s_leafSys) DebugLog("^FX: map light -- grass system not found (%d, %d), grass keeps the map's light", s_sys != nullptr, s_leafSys != nullptr);
}

// All tufts of the map; out null = only count. -1: not laid out as we know it
__declspec(noinline) int Read(int leaves, Tuft* out, int cap)
{
    int n = 0;
    __try {
        uint8_t* const fast = *(uint8_t**)(s_sys + k_offFast);
        for (int leaf = 0; fast && leaf < leaves; ++leaf) {
            const uint8_t* list = VCall<const uint8_t*>(s_leafSys, k_slotLeafData, leaf, 0);
            if (!list) continue;
            const int count = *(const int*)(list + k_listCount);
            uint8_t* const x4 = *(uint8_t**)(list + k_listAt);
            if (!count) continue;
            if (count < 0 || count > 65535 || x4 < fast || (x4 - fast) % k_x4Size) return -1;
            for (int i = 0; i < count; ++i, ++n) {
                uint8_t* const four = x4 + (i >> 2) * k_x4Size, *const at = four + k_x4Color + (i & 3) * 4;
                if (at[3] != 255) return -1;               // the fourth byte is always 255
                if (!out) continue;
                if (n >= cap) return -1;
                const float* xyz = (const float*)four + (i & 3);
                Tuft& t = out[n];
                t.at = at; t.p = V{ xyz[0], xyz[4], xyz[8] }; t.fast = true; t.seen = 0;
                memcpy(t.was, at, 4); memcpy(t.now, at, 4);
            }
        }
        uint8_t* const old = *(uint8_t**)(s_sys + k_offOld);
        const int count = *(const int*)(s_sys + k_offOldCount);
        if (count < 0 || count > 1 << 20) return -1;
        for (int i = 0; old && i < count; ++i) {
            uint8_t* const m = old + (size_t)i * k_oldSize;
            if (!(m[k_oldBits] >> 2 & 3)) continue;        // a model: drawn with the solid things, relit there
            if (out) {
                if (n >= cap) return -1;
                Tuft& t = out[n];
                t.at = m + k_oldColor; memcpy(&t.p, m + k_oldAt, 12); t.fast = false; t.seen = 0;
                memcpy(t.was, t.at, 4); memcpy(t.now, t.at, 4);
            }
            ++n;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    return n;
}

// false = the memory was not writable: grass stays the game's from here on
__declspec(noinline) bool Write(const Tuft* t, int n, bool ours)
{
    __try {
        for (; n > 0; --n, ++t) memcpy(t->at, ours ? t->now : t->was, 4);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return true;
}

void Drop() { s_tufts.clear(); s_clumps.clear(); s_epoch = 0; s_shown = false; }   // no write: the memory may be gone

void Broken() { s_failed = true; Drop(); DebugLog("^FX: map light -- grass memory not writable, it keeps the map's light"); }

// Still the map and the arrays that were read?
bool Ours()
{
    if (!s_epoch) return false;
    if (s_epoch == g_matEpoch.load(std::memory_order_relaxed) && s_of[0] == *(void**)(s_sys + k_offFast) && s_of[1] == *(void**)(s_sys + k_offOld) && s_ofCount == *(int*)(s_sys + k_offOldCount)) return true;
    Drop();
    return false;
}

void Collect(int leaves)
{
    s_epoch = g_matEpoch.load(std::memory_order_relaxed);
    s_of[0] = *(void**)(s_sys + k_offFast); s_of[1] = *(void**)(s_sys + k_offOld); s_ofCount = *(int*)(s_sys + k_offOldCount);
    const int n = Read(leaves, nullptr, 0);
    if (n > 0) s_tufts.resize(n);
    if (n < 0 || (n > 0 && Read(leaves, s_tufts.data(), n) != n)) {
        s_failed = true; Drop();
        DebugLog("^FX: map light -- grass is not laid out as expected, it keeps the map's light");
        return;
    }
    for (int i = 0; i < n; i += k_clump) {
        Clump c{ V{}, i, (std::min)(k_clump, n - i), 0, 0 };
        for (int k = 0; k < c.n; ++k) c.mid = c.mid + s_tufts[i + k].p * (1.f / c.n);
        s_clumps.push_back(c);
    }
    s_cursor = 0;
    DebugLog("^FX: map light -- %d grass tufts", n);
}

bool SeesSun(V p, V dir)
{
    const V to = p - dir * 16384.f;
    const float a[3] = { p.x, p.y, p.z }, b[3] = { to.x, to.y, to.z };
    FxTraceHit h{};
    return Dof_TraceWorld(a, b, 0x1 | 0x80 | 0x4000, false, &h) && !h.startsolid && (h.fraction >= 1.f || (h.surfFlags & 0x4));   // as sunshadow.cpp's
}

void Light(Clump& c, const LightVol& v)
{
    for (int i = c.first; i < c.first + c.n; ++i) {
        Tuft& t = s_tufts[i];
        if (s_set.moved && c.sunVer != s_sunVer) t.seen = SeesSun(t.p + V{ 0.f, 0.f, 8.f }, s_dir);   // off the ground it stands in
        TuftPut(TuftNow(v, t.p, TuftGet(t.was, t.fast), t.fast, s_set, t.seen), t.fast, t.now);
    }
    c.ver = s_ver;
    if (s_set.moved) c.sunVer = s_sunVer;
}
}   // namespace

void Grass_SetSystem(void* sys, void* leafSys) { s_sys = (uint8_t*)sys; s_leafSys = leafSys; }
void* Grass_LeafSystem() { Find(); return s_leafSys; }

void Grass_Show(bool ours)
{
    if (!Ours() || ours == s_shown) return;
    s_shown = ours;
    for (const Clump& c : s_clumps)
        if (c.ver && !Write(&s_tufts[c.first], c.n, ours)) { Broken(); return; }
}

void Grass_Frame(const LightVol& v, int bakeVer, int leaves, V eye, V dir, const TuftLight& set)
{
    Find();
    if (s_failed || !s_sys || !s_leafSys) return;
    if (!Ours()) Collect(leaves);
    if (s_tufts.empty()) return;
    if (!s_ver || bakeVer != s_bakeVer || memcmp(&set, &s_set, sizeof(set))) { ++s_ver; s_bakeVer = bakeVer; s_set = set; }
    if (!s_sunVer || Dot(dir, s_dir) < 0.999999f) { ++s_sunVer; ++s_ver; s_dir = dir; }
    Grass_Show(true);
    // A slice a frame, what stands around the eye first, going round so a slider being dragged starves nobody
    const auto t0 = std::chrono::steady_clock::now();
    for (int far_ = 0; far_ < 2; ++far_)
        for (size_t k = 0; k < s_clumps.size(); ++k) {
            const size_t i = (s_cursor + k) % s_clumps.size();
            Clump& c = s_clumps[i];
            if (c.ver == s_ver || (!far_ && Len(c.mid - eye) > k_near)) continue;
            Light(c, v);
            if (!Write(&s_tufts[c.first], c.n, true)) { Broken(); return; }
            if (std::chrono::steady_clock::now() - t0 > std::chrono::microseconds(400)) { s_cursor = i + 1; return; }
        }
}
