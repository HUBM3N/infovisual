#include "maplight.h"
#include "features/shaders/fx_maplight.h"        // fx_maplight_build.sh from fx_maplight.hlsl
#include "features/core/jobs.h"
#include "common.h"                              // VCall
#include <array>
#include <memory>
#include <mutex>

// The map's own light taken out and replaced. How:
//   out   the engine binds a lightmap page before each batch of world faces. While the main view is drawn we hand it its
//         own white page instead (the one mat_fullbright uses), so the frame holds bare textures. Doors and other brush
//         entities, models, the 3D sky, water views keep the game's light: they are not in our mesh.
//   in    right after the last solid thing, before glass and smoke and before the anti aliasing is resolved, the map's
//         triangles are drawn once more over themselves: colour * light. Room light = the map's own lightmap texels with
//         the sun taken out of them (BakeFace), sun = one depth map of the whole map (every opaque brush, terrain, static
//         props). A volume of sky / lamps / bounce, traced on the workers when a map is entered, says how the settings
//         change a place and stands in where a face has no lightmap. All of it lies in the world, not on the screen.
// Proof before white: the light must be ready on the render thread, the last white frames must have been lit, the eye
// must stand inside the volume. Anything missing = the game's lightmaps stay.
// Scored against vrad's lightmaps by `sunshadow_test maps <dir> score`.

using namespace sunsh;

// ==== lumps =================================================================================
struct RawLumps { std::array<std::vector<unsigned char>, 15> l; std::vector<unsigned char> props, light; int leafVersion = 1; };

std::shared_ptr<RawLumps> MapLumps_Read(const char* level, int& missing)
{
    // planes, brushes, sides, texinfo, models, nodes, leafs, leaf brushes; then what may be missing: terrain (displacements,
    // their points), faces, surfedges, edges, vertexes, texdata
    static const int k_ids[15] = { 1, 18, 19, 6, 14, 5, 10, 17, 26, 33, 7, 13, 12, 3, 2 };
    std::vector<unsigned char> head;
    missing = -1;
    if (!Fx_ReadGameFile(level, head, 0, 1036) || head.size() < 1036 || memcmp(head.data(), "VBSP", 4)) return nullptr;
    auto raw = std::make_shared<RawLumps>();
    memcpy(&raw->leafVersion, head.data() + 8 + 16 * 10 + 8, 4);
    for (int i = 0; i < 15; ++i) {
        int e[2];
        memcpy(e, head.data() + 8 + 16 * k_ids[i], 8);
        const bool there = e[0] > 0 && e[1] > 0 && e[1] <= (64 << 20);
        if (i >= 8 && !there) continue;
        if (!there || !Fx_ReadGameFile(level, raw->l[i], e[0], e[1])) { missing = k_ids[i]; return nullptr; }
    }
    // lightmaps: the HDR pair (light 53, faces 58: the same faces, other offsets) where the map has it, else 8
    const auto lump = [&](int id, std::vector<unsigned char>& to) {
        int e[2]; memcpy(e, head.data() + 8 + 16 * id, 8);
        return e[0] > 0 && e[1] > 0 && e[1] <= (128 << 20) && Fx_ReadGameFile(level, to, e[0], e[1]);
    };
    std::vector<unsigned char> hdrFaces;
    if (lump(53, raw->light) && lump(58, hdrFaces)) raw->l[10] = std::move(hdrFaces);
    else if (!lump(8, raw->light)) raw->light.clear();
    // static props: a lump inside the game lump, its offset counts from the file's start. Packed: the length in the
    // directory is the unpacked one, the packed one stands in the packer's own header
    int e[2], n = 0;
    memcpy(e, head.data() + 8 + 16 * 35, 8);
    std::vector<unsigned char> dir;
    if (e[0] > 0 && e[1] >= 4 && Fx_ReadGameFile(level, dir, e[0], (std::min)(e[1], 1028)) && dir.size() >= 4) memcpy(&n, dir.data(), 4);
    for (int i = 0; i < n && 4 + ((size_t)i + 1) * 16 <= dir.size(); ++i) {
        int id, at[2];
        memcpy(&id, dir.data() + 4 + i * 16, 4); memcpy(at, dir.data() + 12 + i * 16, 8);
        if (id != 0x73707270 || at[0] <= 0 || at[1] < 17) continue;   // 'sprp'
        std::vector<unsigned char> h;
        if (Fx_ReadGameFile(level, h, at[0], 17) && h.size() >= 17 && !memcmp(h.data(), "LZMA", 4)) { memcpy(&at[1], h.data() + 8, 4); at[1] += 17; }
        if (at[1] < 17 || at[1] > (64 << 20) || !Fx_ReadGameFile(level, raw->props, at[0], at[1])) raw->props.clear();
    }
    return raw;
}

void MapLumps_Unpack(const RawLumps& raw, SolidLumps& l, std::string* texdata, std::string* props)
{
    if (props && !Lzma::Unpack(raw.props.data(), raw.props.size(), *props)) props->assign(raw.props.begin(), raw.props.end());
    l.leafVersion = raw.leafVersion;
    std::string* const to[15] = { &l.planes, &l.brushes, &l.sides, &l.texinfo, &l.models, &l.nodes, &l.leafs, &l.leafBrushes,
                                  &l.disps, &l.dispVerts, &l.faces, &l.surfEdges, &l.edges, &l.points, texdata };
    for (int i = 0; i < 15; ++i) {
        if (!to[i]) continue;
        const std::vector<unsigned char>& r = raw.l[i];
        if (!Lzma::Unpack(r.data(), r.size(), *to[i])) to[i]->assign(r.begin(), r.end());
    }
}

namespace {

// ==== the bake (workers) ====================================================================
struct Vtx { V p, n; float u, v; };
struct Chunk { V lo, hi; int first, count; };             // tris of the drawn mesh, one block of the map
struct Level { SolidLumps l; std::string texdata, ents, props, light; std::vector<uint8_t> glow; LightSrc src; };
struct Bake {
    int id = 0, ver = 0;
    std::shared_ptr<RawLumps> raw;
    std::shared_ptr<Level> lv;
    MapMesh mesh; Bvh bvh; LightVol vol;
    std::shared_ptr<const Bake> before;                    // same level, another sun: its first round still holds
    std::shared_ptr<LightAtlas> atlas;                     // the map's lightmaps less their sun. Another sun keeps it
    std::atomic<int> z[3]{}, done[3]{};                    // sky + lamps, bounce (slices of the volume), lightmaps (k_faceStep faces)
    std::vector<Vtx> verts, sun, sky;                      // drawn / into the sun map: what stops the sun / the sky's faces, which let it in
    std::vector<Chunk> chunks;
    std::vector<PropInfo> props;                           // which of the static props throw a sun shadow
    V sunDir;
    DWORD t0 = 0;
};

std::atomic<int> s_id{ 0 };                                // the bake that is wanted: an older one stops at its next slice
std::mutex s_lock;                                         // s_out
std::shared_ptr<const Bake> s_out;                         // a finished one, for the main thread
std::atomic<int> s_doneSlices{ 0 }, s_allSlices{ 0 };      // for the menu line

constexpr int k_faceStep = 64;

void Pack(Bake& b)
{
    std::vector<std::array<float, 6>> uv;
    auto a = std::make_shared<LightAtlas>();
    PackAtlas(b.lv->l, b.lv->light.size(), b.mesh, *a, uv);
    b.atlas = b.before ? b.before->atlas : a;
    // drawn mesh by blocks of 1024 u, so a frame only draws what it looks at
    std::vector<std::pair<uint32_t, int>> order;
    order.reserve(b.mesh.tris.size());
    for (size_t i = 0; i < b.mesh.tris.size(); ++i) {
        const Tri& t = b.mesh.tris[i];
        const V c = ((t.p[0] + t.p[1] + t.p[2]) * (1.f / 3.f) - b.mesh.lo) * (1.f / 1024.f);
        const auto k = [](float x) { return (uint32_t)std::clamp((int)x, 0, 63); };
        order.push_back({ k(c.x) | k(c.y) << 6 | k(c.z) << 12, (int)i });
    }
    std::sort(order.begin(), order.end());
    for (size_t i = 0; i < order.size(); ++i) {
        const Tri& t = b.mesh.tris[order[i].second];
        if (!i || order[i].first != order[i - 1].first) b.chunks.push_back({ t.p[0], t.p[0], (int)i, 0 });
        Chunk& c = b.chunks.back();
        ++c.count;
        for (int k = 0; k < 3; ++k) {
            const V p = t.p[k];
            c.lo = { (std::min)(c.lo.x, p.x), (std::min)(c.lo.y, p.y), (std::min)(c.lo.z, p.z) };
            c.hi = { (std::max)(c.hi.x, p.x), (std::max)(c.hi.y, p.y), (std::max)(c.hi.z, p.z) };
            b.verts.push_back({ p, t.n[k], uv[order[i].second][k * 2], uv[order[i].second][k * 2 + 1] });
        }
    }
    for (size_t i = 0; i < b.mesh.solid.size(); ++i)
        if (b.mesh.sun[i]) for (int k = 0; k < 3; ++k) b.sun.push_back({ b.mesh.solid[i].p[k], b.mesh.solid[i].n[k], 0.f, 0.f });
    // vrad's sun ray must end at the sky: the map starts "all in the way" and these open its rays (MapLight_Ready).
    // All of them: which are turned to the light is asked when the map is drawn, the sun may have been moved since
    for (const Tri& t : b.mesh.sky) for (int k = 0; k < 3; ++k) b.sky.push_back({ t.p[k], t.n[k], 0.f, 0.f });
}

void Fan(const std::shared_ptr<Bake>& b, int phase);

int Steps(const Bake& b, int phase) { return phase < 2 ? b.vol.nz : b.before ? 0 : ((int)b.atlas->faces.size() + k_faceStep - 1) / k_faceStep; }

void Finish(const std::shared_ptr<Bake>& b)
{
    b->mesh = {}; b->bvh = {}; b->before.reset();
    std::lock_guard<std::mutex> g(s_lock);
    if (b->id == s_id) s_out = b;
}

// One slice a job, then back to the end of the queue: fonts and icons get their turn between two.
void Slice(const std::shared_ptr<Bake>& b, int phase)
{
    if (b->id != s_id) return;
    const int z = b->z[phase]++, all = Steps(*b, phase);
    if (z >= all) return;
    try {
        if (!phase) BakeDirect(&b->lv->l, b->bvh, b->lv->src, b->vol, z);
        else if (phase == 1) BakeBounce(b->mesh, b->bvh, b->lv->src, b->vol, z);
        else for (size_t i = (size_t)z * k_faceStep; i < (std::min)((size_t)(z + 1) * k_faceStep, b->atlas->faces.size()); ++i)
            BakeFace(b->lv->l, b->lv->light, b->bvh, b->lv->src, b->vol, *b->atlas, b->atlas->faces[i]);
    } catch (...) { return; }                              // out of memory: this bake never finishes, the game's light stays
    ++s_doneSlices;
    if (++b->done[phase] < all) { Jobs::Submit([b, phase] { Slice(b, phase); }); return; }
    if (phase == 1) FillWalls(b->vol);
    if (phase < 2 && Steps(*b, phase + 1)) Fan(b, phase + 1); else Finish(b);
}

void Fan(const std::shared_ptr<Bake>& b, int phase)
{
    // one worker stays free for the rest of the overlay
    for (int i = (std::max)(Jobs::WorkerCount() - 1, 1); i > 0; --i) Jobs::Submit([b, phase] { Slice(b, phase); });
}

void Start(const std::shared_ptr<Bake>& b)
{
    if (b->id != s_id) return;
    try {
        if (b->raw) { MapLumps_Unpack(*b->raw, b->lv->l, &b->lv->texdata, &b->lv->props); const auto& r = b->raw->light; if (!Lzma::Unpack(r.data(), r.size(), b->lv->light)) b->lv->light.assign(r.begin(), r.end()); b->raw.reset(); }
        if (!BuildMesh(b->lv->l, b->lv->texdata, b->lv->ents, b->sunDir, b->mesh, &b->lv->glow)) {
            DebugLog("^FX: map light -- this map's shape was not understood, its own light stays");
            return;
        }
        b->bvh.Build(b->mesh);
        Pack(*b);
        b->props = ReadProps(b->lv->props, b->mesh, b->sunDir);
        s_doneSlices = 0;
        if (b->before) {
            b->vol = b->before->vol;
            for (uint8_t& o : b->vol.open) if (o != 1) o = 0;
            s_allSlices = b->vol.nz;
            Fan(b, 1);
        } else {
            SizeVol(b->mesh, b->vol);
            s_allSlices = b->vol.nz * 2 + Steps(*b, 2);
            Fan(b, 0);
        }
    } catch (...) { DebugLog("^FX: map light -- out of memory, the map's own light stays"); }
}

// ==== main thread ===========================================================================
std::string s_level;
std::shared_ptr<Level> s_lv;
bool s_wantLoad = false, s_hasSun = false;
V    s_mapSun;                                             // the map's own, lightmap units
std::shared_ptr<const Bake> s_have;                        // main thread's hold on the one in use
std::shared_ptr<const Bake> s_pub;                         // under s_lock: the same, for the render thread
int   s_ver = 0;
V     s_bakeSun, s_sunSeen; float s_sunStill = 0.f;        // the sun the bake has / the one asked for, seconds unchanged
int   s_sunKey = 0, s_keySize = 0, s_keyVer = -1; V s_keySun;
Tile  s_sunTile;

// whitening
volatile bool s_open = false;                              // this frame's world batches get the white page
bool  s_whitened = false, s_inBrush = false, s_eyeIn = false;
volatile LONG s_sinceWhite = 100;                          // frames since the last white one
DWORD s_backMs = 3000;                                     // the next back-off: four times as long each time, back to 3 s once a frame was lit
DWORD s_mainTid = 0, s_backOff = 0;                        // no white before s_backOff (0 = none set)
int   s_quiet = 0, s_unlit = 0;                            // frames since the render thread last said ready / white frames since it last lit one. Frames, not ms: a hitch is no failure
float s_fog[3] = {}, s_fogColor[3] = {};
bool  s_fogOn = false;
uint32_t s_epoch = 0;
int*  s_viewId = nullptr;
bool  s_hooked = false, s_hookFail = false;

// render thread's word
volatile LONG s_readyVer = -1, s_sunGen = 0, s_sunGenKey = -1;
volatile LONG s_readyNo = 0, s_litNo = 0;                  // count up with every frame that was ready / lit
volatile LONG s_thingOk = 0;                               // the things' own targets exist
bool s_thingWant = false;                                  // main thread: the last frame's things were asked for, so this one's are drawn twice
volatile bool s_propFail = false;

using BindPage_t = void(__fastcall*)(void*, int);
using DrawBrush_t = void(__fastcall*)(void*, void*, void*, const float*, const float*, int);
BindPage_t  o_bind[2] = {};
void*       s_bindAt[2] = {};
DrawBrush_t o_brush = nullptr;

constexpr int k_slotBind = 10, k_slotFogMode = 47, k_slotFogColor = 52, k_slotFogDist = 139, k_slotBrush = 51, k_slotQueue = 147;   // check_vtables.py pins them
constexpr int k_offFogDensity = 0x340;                     // CMatQueuedRenderContext, written by its FogMaxDensity (slot 167)

void ReadFog(void* rc)
{
    s_fogOn = false;
    float a = 0.f, b = 0.f, z = 0.f;
    unsigned char c[3] = {};
    if (VCall<int>(rc, k_slotFogMode) != 1) return;       // MATERIAL_FOG_LINEAR
    VCall<void>(rc, k_slotFogDist, &a, &b, &z);
    VCall<void>(rc, k_slotFogColor, &c[0]);
    if (!std::isfinite(a + b) || b - a < 1.f) return;
    float most = 1.f;                                      // the direct context keeps none that can be asked
    if (VCall<void*>(rc, k_slotQueue)) most = *reinterpret_cast<const float*>(reinterpret_cast<uintptr_t>(rc) + k_offFogDensity);
    s_fog[0] = a; s_fog[1] = b; s_fog[2] = most > 0.f && most <= 1.f ? most : 1.f;
    for (int i = 0; i < 3; ++i) s_fogColor[i] = std::pow(c[i] / 255.f, 2.2f);
    s_fogOn = true;
}

}   // namespace

int MapLight_Page(void* rc, int page)
{
    if (!s_open || page < 0 || s_inBrush || GetCurrentThreadId() != s_mainTid || *s_viewId != 0) return page;   // VIEW_MAIN
    if (VCall<void*>(g_matSystem, 98) != rc) return page;  // a recorded call being played back
    if (!s_whitened) { s_whitened = true; s_sinceWhite = 0; ReadFog(rc); }
    return -2;                                             // MATERIAL_SYSTEM_LIGHTMAP_PAGE_WHITE_BUMP
}
void MapLight_SetViewId(int* p) { s_viewId = p; }

namespace {

template <int I> void __fastcall h_Bind(void* rc, int page)
{
    MiscHookGuard g;
    o_bind[I](rc, MapLight_Page(rc, page));
}

void __fastcall h_DrawBrushModel(void* self, void* ent, void* model, const float* origin, const float* angles, int mode)
{
    MiscHookGuard g;
    const bool main = GetCurrentThreadId() == s_mainTid, was = s_inBrush;
    if (main) s_inBrush = true;                            // a door: not in our mesh, keeps the light it has
    o_brush(self, ent, model, origin, angles, mode);
    if (main) s_inBrush = was;
}

// Main thread, first frame it is asked for. The queued and the direct context are two classes: whichever is met gets its hook.
void Install()
{
    if (s_hookFail) return;
    if (!s_viewId) {
        HMODULE client = GetModuleHandleA("client.dll");
        const uint8_t* at = client ? PatternScan(client, "83 3D ? ? ? ? 00 41 0F B6 F8 4C 8B B9 00 01 00 00") : nullptr;   // DrawTranslucentRenderables: g_CurrentViewID
        if (at) { int rel; memcpy(&rel, at + 2, 4); s_viewId = (int*)(at + 7 + rel); }
    }
    if (s_viewId && !o_brush && g_renderView)
        InstallHookAt((*(void***)g_renderView)[k_slotBrush], "map light: DrawBrushModelEx", (void*)&h_DrawBrushModel, (void**)&o_brush);
    void* rc = VCall<void*>(g_matSystem, 98);
    void* fn = rc ? (*(void***)rc)[k_slotBind] : nullptr;
    if (s_viewId && o_brush && fn && fn != s_bindAt[0] && fn != s_bindAt[1]) {
        const int i = s_bindAt[0] ? 1 : 0;
        if (!s_bindAt[i] && InstallHookAt(fn, "map light: BindLightmapPage", i ? (void*)&h_Bind<1> : (void*)&h_Bind<0>, (void**)&o_bind[i])) s_bindAt[i] = fn;
    }
    s_hooked = s_viewId && o_brush && s_bindAt[0];
    if (!s_hooked) {
        s_hookFail = true;
        DebugLog("^FX: map light -- engine functions not found (view id %d, brush %d, page %d), the map's own light stays", s_viewId != nullptr, o_brush != nullptr, s_bindAt[0] != nullptr);
    }
}

bool Wanted() { return g_rtsEnable && g_rtsMapLight && !g_eject; }
V Tint(V c, const float t[3], float k) { return { c.x * t[0] * k, c.y * t[1] * k, c.z * t[2] * k }; }
float Luma(V c) { return c.x * 0.299f + c.y * 0.587f + c.z * 0.114f; }
void Put(float o[3], V c) { o[0] = c.x; o[1] = c.y; o[2] = c.z; }

}   // namespace

void MapLight_Level(const char* level, const std::string& ents, const std::string& lightLump, int lightVersion,
                    const std::vector<MapLight>& lamps, const MapLight& sun, const MapLight& sky)
{
    ++s_id;
    s_level = level;
    s_open = false;
    s_have.reset();
    s_readyVer = -1;
    { std::lock_guard<std::mutex> g(s_lock); s_out.reset(); s_pub.reset(); }
    s_lv = std::make_shared<Level>();
    s_lv->ents = ents;
    s_lv->src.lamps = lamps;
    s_hasSun = sun.power > 0.f;
    s_lv->src.sun = s_lv->src.mapSun = s_mapSun = s_hasSun ? RawColor(sun) : V{};
    s_lv->src.mapDir = s_hasSun ? Norm(sun.normal) : V{ 0.f, 0.f, -1.f };
    if (sky.power > 0.f) s_lv->src.sky = RawColor(sky);
    s_lv->glow = GlowTextures((const uint8_t*)lightLump.data(), lightLump.size(), lightVersion);
    s_wantLoad = !lamps.empty() || s_hasSun || sky.power > 0.f;   // no light lump: nothing to light it with
}

bool MapLight_ThingsOpen()
{
    return s_open && s_thingWant && s_thingOk && g_rtsThingExact && !g_eject && s_viewId && *s_viewId == 0 && GetCurrentThreadId() == s_mainTid;
}

static int s_opaque = 100;                                 // frames since that moment last came by
void MapLight_OpaqueSeen() { s_opaque = 0; }
bool MapLight_White() { return s_whitened; }
bool MapLight_Owed() { return s_sinceWhite < 4; }

static void BackOff(DWORD now) { s_backOff = (now + s_backMs) | 1; s_backMs = (std::min)(s_backMs * 4, (DWORD)600000); }

void MapLight_FrameStart()
{
    if (s_sinceWhite < 100) ++s_sinceWhite;
    if (s_opaque < 100) ++s_opaque;
    if (!Wanted()) Grass_Show(false);
    if (!Wanted() && !s_open && !s_whitened) return;
    const DWORD now = GetTickCount();
    s_mainTid = GetCurrentThreadId();
    s_inBrush = false;
    if (s_whitened) {                                      // drawn white and nobody came to light it: a view we do not know. Leave it alone for a while
        s_whitened = false;
        BackOff(now);
        static int lines = 0;
        if (++lines <= 10) DebugLog("^FX: map light -- a white frame was not picked up, the map's own light for a while");
    }
    static LONG ready = 0, lit = 0;
    if (ready != s_readyNo) { ready = s_readyNo; s_quiet = 0; } else ++s_quiet;
    if (lit != s_litNo) { lit = s_litNo; s_unlit = 0; s_backMs = 3000; }
    if (s_unlit > 8) {                                     // picked up, but the render thread lights nothing
        s_unlit = 0;
        BackOff(now);
    }
    if (s_backOff && (int)(now - s_backOff) >= 0) s_backOff = 0;
    const uint32_t epoch = g_matEpoch.load(std::memory_order_relaxed);
    const bool same = epoch == s_epoch;
    s_epoch = epoch;
    s_open = Wanted() && s_hooked && same && s_have && s_readyVer == s_have->ver && !g_rtsDebug && s_eyeIn &&
             s_quiet <= 8 && s_opaque <= 4 && !s_backOff && ScreenFx_DepthLive();
    if (!s_open) Grass_Show(false);
}

void MapLight_Frame(const Cam& cam, V dir, float eyeSun, float eyeSunWas, float dt, float zNear, float zFar, MapLightFrame& f)
{
    f = {};
    f.gun[0] = f.gun[1] = f.gun[2] = 1.f;
    s_thingWant = false;                                   // until this frame's `things` is known, further down
    f.white = s_whitened;
    s_unlit += f.white;
    s_whitened = false;
    s_open = false;                                        // the world is done: whatever binds a page from here on is not it
    if ((!Wanted() && !f.white) || !s_lv) return;
    Install();
    if (s_hookFail) return;

    // ---- the bake: once a level, again (second round only) when the sun was moved by hand and stands still
    if (Dot(dir, s_sunSeen) < 0.99999f) { s_sunSeen = dir; s_sunStill = 0.f; } else s_sunStill += dt;
    V sunCol = s_mapSun;
    if (!s_hasSun && g_rtsSunManual) sunCol = { 1.f, 0.93f, 0.82f };        // a sun set by hand on a map without one
    if (s_wantLoad && Jobs::WorkerCount() > 0) {
        s_wantLoad = false;
        int missing = -1;
        auto b = std::make_shared<Bake>();
        b->raw = MapLumps_Read(s_level.c_str(), missing);
        if (!b->raw) DebugLog("^FX: map light -- lump %d not readable, the map's own light stays", missing);
        else {
            b->id = s_id; b->ver = ++s_ver; b->lv = s_lv; b->sunDir = s_bakeSun = dir; b->t0 = GetTickCount();
            b->lv->src.sunDir = dir; b->lv->src.sun = sunCol;
            Jobs::Submit([b] { Start(b); });
        }
    }
    {
        std::lock_guard<std::mutex> g(s_lock);
        if (s_out) {
            s_have = s_pub = std::move(s_out);
            DebugLog("^FX: map light -- %zu faces, %d x %d x %d cells of %.0f u, %zu lamps, made in %.1f s", s_have->verts.size() / 3, s_have->vol.nx, s_have->vol.ny, s_have->vol.nz,
                     s_have->vol.cell, s_have->lv->src.lamps.size(), (GetTickCount() - s_have->t0) / 1000.f);
        }
    }
    s_eyeIn = false;
    if (!s_have) return;
    const Bake& b = *s_have;
    if (s_sunStill > 0.7f && Dot(dir, s_bakeSun) < 0.9998f && Jobs::WorkerCount() > 0) {
        auto n = std::make_shared<Bake>();
        n->lv = std::make_shared<Level>(*s_lv);            // the old one may still be read
        n->lv->src.sunDir = dir; n->lv->src.sun = sunCol;
        n->id = ++s_id; n->ver = ++s_ver; n->sunDir = s_bakeSun = dir; n->before = s_have; n->t0 = GetTickCount();
        Jobs::Submit([n] { Start(n); });
    }

    // ---- this frame
    const LightVol& v = b.vol;
    const V in = cam.org - v.org, top = V{ (v.nx - 1) * v.cell, (v.ny - 1) * v.cell, (v.nz - 1) * v.cell };
    s_eyeIn = in.x > -v.cell && in.y > -v.cell && in.z > -v.cell && in.x < top.x + v.cell && in.y < top.y + v.cell && in.z < top.z + 4096.f;
    f.on = true; f.ver = b.ver;
    f.sunSize = 2048 << std::clamp(g_rtsMapSunSize, 0, 2);
    if (Dot(dir, s_keySun) < 0.999999f || f.sunSize != s_keySize || s_keyVer != b.ver) {
        s_keySun = dir; s_keySize = f.sunSize; s_keyVer = b.ver; ++s_sunKey;
        V hi = v.org + top; hi.z += 512.f;                 // roofs over the highest cell
        s_sunTile = FrameCaster(v.org, hi, dir, v.cell + 256.f);
        s_sunTile.eye = s_sunTile.eye - dir * 2048.f; s_sunTile.range += 4096.f;   // a tower past the box still stands in the sun's way
    }
    f.sunKey = s_sunKey;
    const Tile& t = s_sunTile;
    const auto row = [](float* o, V a, float w) { o[0] = a.x; o[1] = a.y; o[2] = a.z; o[3] = w; };
    row(f.sunClip[0], t.x * (1.f / t.half), -Dot(t.x, t.eye) / t.half);
    row(f.sunClip[1], t.y * (1.f / t.half), -Dot(t.y, t.eye) / t.half);
    row(f.sunClip[2], t.dir * (1.f / t.range), -Dot(t.dir, t.eye) / t.range);
    f.sunClip[3][3] = 1.f;
    row(f.clip[0], cam.right * (1.f / cam.tanX), -Dot(cam.right, cam.org) / cam.tanX);
    row(f.clip[1], cam.up * (1.f / cam.tanY), -Dot(cam.up, cam.org) / cam.tanY);
    const float q = zFar / (zFar - zNear);
    row(f.clip[2], cam.fwd * q, -Dot(cam.fwd, cam.org) * q - zNear * q);
    row(f.clip[3], cam.fwd, -Dot(cam.fwd, cam.org));
    TileRows(t, cam, f.sunSize, f.sunRows);
    const Cam none{ V{}, V{ 1.f, 0.f, 0.f }, V{ 0.f, 1.f, 0.f }, V{ 0.f, 0.f, 1.f } };   // the world as its own view
    TileRows(t, none, f.sunSize, f.sunPlace);
    LightVolRows(v, V{}, none.right, none.up, none.fwd, f.volPlace);
    Put(f.eye, cam.org); Put(f.sunTo, dir * -1.f);
    f.sunRange = t.range; f.uvPerUnit = 0.5f / t.half; f.readOff = v.cell * 0.6f;
    LightVolRows(v, cam.org, cam.right, cam.up, cam.fwd, f.vol);

    // ---- the settings. "Was" = the light as vrad had it: what a model the game lit is measured against
    const float all = std::clamp(g_rtsMapBright, 0.f, 4.f), bk = std::clamp(g_rtsMapBounce, 0.f, 4.f);
    const float grey = Luma(sunCol);                       // "pure white": as strong as the map's, without its colour. The tint then is the sun's colour itself
    const V sky = s_lv->src.sky, sunNow = Tint(g_rtsSunWhite ? V{ grey, grey, grey } : sunCol, g_rtsSunTint, std::clamp(g_rtsSunBright, 0.f, 4.f)), skyNow = Tint(sky, g_rtsSkyTint, std::clamp(g_rtsSkyBright, 0.f, 4.f));
    const V lampNow = Tint(V{ 1.f, 1.f, 1.f }, g_rtsLampTint, std::clamp(g_rtsLampBright, 0.f, 4.f));
    // what bounces is mostly the sun's: its setting, with the sky's by their share
    const V sum = sunCol * 0.5f + sky, sumNow = sunNow * 0.5f + skyNow;
    const V bounce{ sumNow.x / (std::max)(sum.x, 1e-3f), sumNow.y / (std::max)(sum.y, 1e-3f), sumNow.z / (std::max)(sum.z, 1e-3f) };
    const float low = std::clamp(g_rtsMapMin, 0.f, 1.f) * 0.5f;
    Put(f.sunWas, sunCol); Put(f.skyWas, sky);
    Put(f.sunNow, sunNow * all); Put(f.skyNow, skyNow * all); Put(f.lamps, lampNow * all); Put(f.bounce, bounce * (bk * all));
    f.all[0] = f.all[1] = f.all[2] = low * all; f.lampBounce = bk;
    f.sunMoved = g_rtsSunManual && (!s_hasSun || Dot(dir, s_lv->src.mapDir) < 0.9998f);   // a degree off
    Put(f.mapSunTo, s_lv->src.mapDir * -1.f); Put(f.sunGame, s_hasSun ? s_mapSun : V{});
    f.things = low * all > 0.f || bk != 1.f || f.sunMoved;
    for (int i = 0; i < 3; ++i) f.things |= std::fabs(f.sunNow[i] - f.sunWas[i]) + std::fabs(f.skyNow[i] - f.skyWas[i]) + std::fabs(f.lamps[i] - 1.f) + std::fabs(f.bounce[i] - 1.f) > 1e-3f;

    s_thingWant = f.white && f.things;
    if (s_thingWant && !g_eject) {                         // drawn later this frame, with the see-through things
        TuftLight t;
        t.sunWas = sunCol * (s_hasSun ? 1.f : 0.f); t.skyWas = sky; t.moved = f.sunMoved;
        t.upWas = (std::max)(-s_lv->src.mapDir.z, 0.f); t.upNow = (std::max)(-dir.z, 0.f);
        t.set.sun = sunNow * all; t.set.sky = skyNow * all; t.set.lamps = lampNow * all; t.set.bounce = bounce * (bk * all);
        t.set.all = V{ f.all[0], f.all[1], f.all[2] }; t.set.lampBounce = bk;
        const SolidLumps& l = b.lv->l;
        Grass_Frame(v, b.ver, (int)(l.leafs.size() / LeafSize(l)), cam.org, dir, t);
    } else Grass_Show(false);
    // The gun is the game's too: lit by the map's own sun wherever the game's own rays let it reach the eye, while the world
    // around it has ours. Same measure, at the eye: in our shade it dims, in our sun where the map had shade it brightens.
    // Only cells near a surface were worked out (SizeVol): in mid air (a jump, a high ledge) the eye's own holds nothing,
    // and "no sky, no lamps" against a sun would swing the gun between black and white. The first cell under it that has.
    V eyeAt = cam.org;
    for (int k = 0; k < 8; ++k) {
        const V at = cam.org - V{ 0.f, 0.f, k * v.cell }, q = (at - v.org) * (1.f / v.cell);
        const int x = (int)std::lround(q.x), y = (int)std::lround(q.y), z = (int)std::lround(q.z + 0.6f);
        if (x >= 0 && y >= 0 && z >= 0 && x < v.nx && y < v.ny && z < v.nz && v.open[v.At(x, y, z)]) { eyeAt = at; break; }
    }
    const VolLight e = VolAt(v, eyeAt, V{ 0.f, 0.f, 1.f });
    const float gameSun = s_hasSun ? eyeSunWas : 0.f;
    if (f.white && s_eyeIn) {    // better: its own light with our changes in it, at the source (visuals.cpp). The measure below is for when that is off
        GunLightSet set;
        set.sun = V{ f.sunNow[0], f.sunNow[1], f.sunNow[2] }; set.sky = V{ f.skyNow[0], f.skyNow[1], f.skyNow[2] };
        set.lamps = V{ f.lamps[0], f.lamps[1], f.lamps[2] }; set.bounce = V{ f.bounce[0], f.bounce[1], f.bounce[2] };
        set.all = V{ f.all[0], f.all[1], f.all[2] }; set.lampBounce = f.lampBounce;
        MakeGunDelta(v, eyeAt, dir, eyeSun, f.sunMoved ? s_lv->src.mapDir : dir, s_hasSun ? s_mapSun : V{}, gameSun, sky, set, f.gunDelta);   // moved = set by hand, as for the things
    }
    for (int i = 0; f.white && s_eyeIn && i < 3; ++i) {   // the world in the game's own light: so is the gun
        const float lamp = (&e.lamps.x)[i], bo = (&e.bounce.x)[i];
        const float was = f.sunWas[i] * gameSun * 0.5f + f.skyWas[i] * e.sky + lamp + bo + e.lampBounce + 0.02f;
        const float now = f.sunNow[i] * eyeSun * 0.5f + f.skyNow[i] * e.sky + lamp * f.lamps[i] + bo * f.bounce[i] + e.lampBounce * f.lampBounce * f.lamps[i] + f.all[i] + 0.02f;
        f.gun[i] = std::pow(std::clamp(now / was, 0.f, 4.59f), 1.f / 2.2f);   // 2 in bytes: all the gun's pass can add
    }
    // fog: what the engine drew the world with. Our own override goes through the same engine state.
    if (f.white && s_fogOn) {
        f.fogStart = s_fog[0]; f.fogInv = 1.f / (s_fog[1] - s_fog[0]); f.fogMax = s_fog[2];
        memcpy(f.fogColor, s_fogColor, sizeof(f.fogColor));
    }
}

// ---- static props into the sun map: the engine draws them, some a frame, once per map and sun
static void* PropAt(void* mgr, int i)
{
    void* unk = VCall<void*>(mgr, 4, i);                   // IStaticPropMgr::GetStaticPropByIndex -> ICollideable
    void* ent = unk ? VCall<void*>(unk, 0) : nullptr;      // GetEntityHandle
    return ent ? VCall<void*>(ent, 5) : nullptr;           // IClientUnknown::GetClientRenderable
}

// ---- props half faded by distance. The engine draws a prop between its fade's start and end (alpha 1 .. 254) with the
// see-through things, AFTER the moment ours are relit: it kept the map's old light, orange dots under a purple sun
// (2026-12-23). While things are relit such a prop is drawn solid until it is gone altogether: right light, no soft fade.
// Main thread, while the view's lists are built (FrameStart said what this frame is, the last frame's settings hold).
static bool NoHalfFade() { return s_open && s_thingWant && !g_eject && GetCurrentThreadId() == s_mainTid; }

constexpr int k_slotPropFade = 12, k_offPropAlpha = 0x34, k_offMgrFade = 0xA8;   // check_vtables.py pins them
using PropFade_t = void(__fastcall*)(void*);
static PropFade_t o_propFade = nullptr;
static float* s_fadeScale = nullptr;                       // the prop manager's distance factor

// Asked again, the way the engine itself does it with fades off (cl_leveloverview): distance factor under 0 = alpha 255
__declspec(noinline) static void PropSolid(void* r)
{
    const float was = *s_fadeScale;
    __try {
        uint8_t* const alpha = (uint8_t*)r + k_offPropAlpha;
        if (*alpha == 0 || *alpha == 255) return;
        *alpha = 255;                                      // read before it is worked out, for materials that look at it
        *s_fadeScale = -1.f;
        o_propFade(r);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    *s_fadeScale = was;
}

// ---- things with a see-through part (a train cart with glass tubes, a teleporter, a flask, a door with a window). One such
// material on a model without the "two pass" mark and the engine draws ALL of it with the see-through things, after the
// moment ours are relit: the cart kept the map's old light beside a flat car in ours (pl_frontier's lilchewchew_v3,
// 2026-12-23; 115 stock models). While things are relit such a model counts as marked: its solid parts are drawn with the
// solid things, the see-through ones after, as before (the studio renderer / DrawBrushModel pick part by part). Asked by
// every entity's ComputeFxBlend, every frame, before the view's lists are built, so it ends by itself.
constexpr int k_slotModelType = 9, k_slotSeeThrough = 12, k_slotTwoPass = 13;   // IVModelInfo, check_vtables.py pins them
using ModelIs_t = bool(__fastcall*)(void*, const void*);
static ModelIs_t o_twoPass = nullptr;
static bool __fastcall h_TwoPass(void* mi, const void* model)
{
    MiscHookGuard g;
    if (o_twoPass(mi, model)) return true;
    if (!model || !NoHalfFade()) return false;
    const int type = VCall<int>(mi, k_slotModelType, model);
    return (type == 1 || type == 3) && VCall<bool>(mi, k_slotSeeThrough, model);   // mod_brush, mod_studio
}

static void InstallTwoPass()
{
    static bool done = false;
    if (done || !g_modelInfo) return;
    done = true;
    InstallHookAt((*(void***)g_modelInfo)[k_slotTwoPass], "map light: two pass models", (void*)&h_TwoPass, (void**)&o_twoPass);
}

// The same for static props: they are asked once, at map load, so the leaf system's own mark is set, prop by prop as the
// view's list is built, and taken off the same way. Off or on, the mark alone changes nothing about a half faded prop.
constexpr int k_offPropModel = 0x28, k_offPropHandle = 0x40, k_slotSetGroup = 13;   // CStaticProp's renderable, CClientLeafSystem
__declspec(noinline) static void PropParts(uint8_t* r)
{
    __try {
        const void* model = *(void**)(r + k_offPropModel);
        void* const leafs = Grass_LeafSystem();
        const uint16_t handle = *(uint16_t*)(r + k_offPropHandle);
        if (!leafs || !o_twoPass || !model || handle == 0xFFFF || r[k_offPropAlpha] != 255 || GetCurrentThreadId() != s_mainTid) return;
        if (!VCall<bool>(g_modelInfo, k_slotSeeThrough, model) || o_twoPass(g_modelInfo, model)) return;
        VCall<void>(leafs, k_slotSetGroup, (int)handle, NoHalfFade() ? 9 : 8);   // RENDER_GROUP_TWOPASS / TRANSLUCENT_ENTITY
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// CStaticProp::ComputeFxBlend: works out the alpha, puts the prop in the solid or the see-through list by it
static void __fastcall h_PropFade(void* r)
{
    MiscHookGuard g;
    o_propFade(r);
    if (NoHalfFade()) PropSolid(r);
    PropParts((uint8_t*)r);
}

// UTIL_ComputeEntityFade: the same for props that are entities
using EntFade_t = unsigned char(__fastcall*)(void*, float, float, float);
static EntFade_t o_entFade = nullptr;
static unsigned char __fastcall h_EntFade(void* ent, float lo, float hi, float scale)
{
    MiscHookGuard g;
    const unsigned char a = o_entFade(ent, lo, hi, scale);
    return a && NoHalfFade() ? 255 : a;
}

static void InstallFades(void* prop)
{
    static bool done = false;
    if (done) return;
    done = true;
    uint8_t* fn = (uint8_t*)(*(void***)prop)[k_slotPropFade];
    static const uint8_t k_head[7] = { 0x48, 0x8D, 0x51, 0xF8, 0x48, 0x8D, 0x0D };   // lea rdx, [rcx - 8]; lea rcx, [the manager]
    if (fn && !memcmp(fn, k_head, sizeof(k_head))) {
        int rel; memcpy(&rel, fn + 7, 4);
        s_fadeScale = (float*)(fn + 11 + rel + k_offMgrFade);
        InstallHookAt(fn, "map light: static prop fade", (void*)&h_PropFade, (void**)&o_propFade);
    }
    HMODULE client = GetModuleHandleA("client.dll");
    uint8_t* ent = client ? PatternScan(client, "4C 8B DC 49 89 73 ? 55 49 8D 6B ? 48 81 EC ? ? ? ? 80 3D ? ? ? ? 00 48 8B F1 41 0F 29 73 ? 0F 28 F2") : nullptr;
    if (ent) InstallHookAt(ent, "map light: entity fade", (void*)&h_EntFade, (void**)&o_entFade);
    if (!o_propFade || !o_entFade) DebugLog("^FX: map light -- fade functions not found (static %d, entity %d): half faded props keep the map's light", o_propFade != nullptr, o_entFade != nullptr);
}

int MapLight_NextProps(void** out, int cap, MapSunView& v)
{
    static int cursor = 0; static LONG gen = 0;
    static void* mgr = GetInterface("engine.dll", "StaticPropMgrClient004");
    InstallTwoPass();
    if (!s_have || !mgr || s_propFail || s_sunGenKey != s_sunKey) return 0;
    if (gen != s_sunGen) { gen = s_sunGen; cursor = 0; }   // the map was drawn anew
    if (cursor < 0) return 0;
    int n = 0;
    for (; n < cap; ++cursor) {
        void* r = PropAt(mgr, cursor);
        if (!r) { cursor = -1; break; }                    // past the last one
        InstallFades(r);
        const std::vector<PropInfo>& known = s_have->props;
        if ((size_t)cursor < known.size()) {
            const V* at = VCall<const V*>(r, 1);           // GetRenderOrigin: is this the lump's i-th prop
            if (at && Len(*at - known[cursor].at) < 1.f) { if (known[cursor].skip) continue; }
            else { static int lines = 0; if (++lines <= 3) DebugLog("^FX: map light -- prop %d is not where the map file has it, drawn anyway", cursor); }
        }
        out[n++] = r;
    }
    v = { s_sunTile, s_keySize };
    return n;
}

const char* MapLight_Status()
{
    if (!Wanted()) return "";
    if (s_hookFail) return "Not available on this game build, the map keeps its own light";
    static char line[96];
    if (!s_have) {
        const int all = s_allSlices;
        if (!s_lv) return "Starts on a map";
        snprintf(line, sizeof(line), "Working out this map's light: %d %%", all ? (std::min)(s_doneSlices * 100 / all, 99) : 0);
        return line;
    }
    return s_eyeIn ? "" : "Outside the lit part of the map, the game's light is shown";
}

// ==== render thread =========================================================================
namespace {
IDirect3DVertexShader9* s_vs = nullptr;
enum { pMatch, pNothing, pLight, pCaster, pThings, pShade, pThingsDeep, pMax };
IDirect3DPixelShader9* s_ps[pMax] = {};
IDirect3DVertexDeclaration9* s_decl = nullptr;
IDirect3DVertexBuffer9 *s_vb = nullptr, *s_sunVb = nullptr;
int s_vbVer = -1, s_sunTris = 0;
std::shared_ptr<const Bake> s_up;                          // the bake whose data is on the card (chunks are read every frame)
IDirect3DVolumeTexture9* s_volTex[3] = {};
int s_volVer = -1;
IDirect3DTexture9* s_sunTex = nullptr; IDirect3DSurface9 *s_sunDs = nullptr, *s_sunRt = nullptr;
int s_sunSize = 0, s_sunDrawn = -1;                        // key of what the sun map holds
IDirect3DTexture9 *s_lmTex = nullptr, *s_world = nullptr; IDirect3DSurface9 *s_worldRt = nullptr;
std::weak_ptr<const LightAtlas> s_lmOf;                    // whose texels s_lmTex holds
// What of the world each caster's light meets first: one cell a caster (sunshadow.cpp has 24 at most), drawn every frame
constexpr int k_stopCell = 256, k_stopGrid = 5;
IDirect3DTexture9* s_stopTex = nullptr; IDirect3DSurface9 *s_stopDs = nullptr, *s_stopRt = nullptr;
// The things' second draw: frame size, no anti aliasing (a pixel's middle is asked), its own depth to be read after
IDirect3DTexture9 *s_thingTex = nullptr, *s_thingDepth = nullptr; IDirect3DSurface9 *s_thingRt = nullptr, *s_thingDs = nullptr;
int s_thingFrame = -1;                                     // the frame whose things they hold
struct { bool on; IDirect3DSurface9 *rt, *ds; D3DVIEWPORT9 vp; RECT sc; DWORD scOn; } s_thingKeep = {};
int s_w = 0, s_h = 0;
bool s_fail = false; int s_failSize = 0;                   // for good, or until another sun map size is asked for
struct { bool on; IDirect3DSurface9 *rt, *ds; D3DVIEWPORT9 vp; RECT sc; DWORD scOn; } s_keep = {};

template <class T> void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }

bool Fail(const char* what)
{
    s_fail = true;
    DebugLog("^FX: map light -- %s failed, the map's own light stays", what);
    return false;
}

void Set(IDirect3DDevice9* dev, int reg, float x, float y, float z, float w) { const float v[4] = { x, y, z, w }; dev->SetPixelShaderConstantF(reg, v, 1); }

void Port(IDirect3DDevice9* dev, IDirect3DSurface9* s, int w, int h)
{
    dev->SetRenderTarget(0, s);
    const D3DVIEWPORT9 v{ 0, 0, (DWORD)w, (DWORD)h, 0.f, 1.f };
    dev->SetViewport(&v);
}

// our triangles. VS constants are the engine's: what it cached there must be there again after
struct MeshDraw {
    IDirect3DDevice9* dev; float keep[4][4];
    MeshDraw(IDirect3DDevice9* d, IDirect3DVertexBuffer9* vb, const float m[4][4], IDirect3DPixelShader9* ps) : dev(d)
    {
        dev->GetVertexShaderConstantF(0, keep[0], 4);
        dev->SetVertexShader(s_vs); dev->SetVertexDeclaration(s_decl); dev->SetStreamSource(0, vb, 0, sizeof(Vtx));
        dev->SetVertexShaderConstantF(0, m[0], 4);
        dev->SetPixelShader(ps);
    }
    ~MeshDraw() { dev->SetVertexShaderConstantF(0, keep[0], 4); dev->SetStreamSource(0, nullptr, 0, 0); ScreenFx_BindQuad(dev); }
};

bool Fill(IDirect3DDevice9* dev, IDirect3DVertexBuffer9*& vb, const std::vector<Vtx>& from)
{
    Drop(vb);
    if (from.empty()) return true;
    const UINT n = (UINT)(from.size() * sizeof(Vtx));
    void* to = nullptr;
    if (FAILED(dev->CreateVertexBuffer(n, D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &vb, nullptr)) || FAILED(vb->Lock(0, n, &to, 0))) { Drop(vb); return false; }
    memcpy(to, from.data(), n);
    vb->Unlock();
    return true;
}

bool Volumes(IDirect3DDevice9* dev, const LightVol& v)
{
    const std::vector<uint8_t>* const from[3] = { &v.a, &v.b, &v.c };
    for (int i = 0; i < 3; ++i) {
        Drop(s_volTex[i]);
        // one upload a bake: DYNAMIC as a d3d9ex device refuses MANAGED (sunshadow.cpp)
        if (FAILED(dev->CreateVolumeTexture(v.nx, v.ny, v.nz, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &s_volTex[i], nullptr))) { s_volTex[i] = nullptr; return false; }
        D3DLOCKED_BOX box{};
        if (FAILED(s_volTex[i]->LockBox(0, &box, nullptr, D3DLOCK_DISCARD))) return false;
        for (int z = 0; z < v.nz; ++z) for (int y = 0; y < v.ny; ++y)
            memcpy((uint8_t*)box.pBits + (size_t)z * box.SlicePitch + (size_t)y * box.RowPitch, from[i]->data() + v.At(0, y, z) * 4, (size_t)v.nx * 4);
        s_volTex[i]->UnlockBox(0);
    }
    return true;
}

bool Lightmaps(IDirect3DDevice9* dev, const std::shared_ptr<LightAtlas>& a)
{
    if (s_lmTex && s_lmOf.lock() == a) return true;
    Drop(s_lmTex);
    D3DLOCKED_RECT r{};
    if (FAILED(dev->CreateTexture(a->w, a->h, 1, D3DUSAGE_DYNAMIC, D3DFMT_A16B16G16R16, D3DPOOL_DEFAULT, &s_lmTex, nullptr))) { s_lmTex = nullptr; return false; }
    if (FAILED(s_lmTex->LockRect(0, &r, nullptr, D3DLOCK_DISCARD))) { Drop(s_lmTex); return false; }
    for (int y = 0; y < a->h; ++y) memcpy((uint8_t*)r.pBits + (size_t)y * r.Pitch, &a->px[(size_t)y * a->w * 4], (size_t)a->w * 8);
    s_lmTex->UnlockRect(0);
    s_lmOf = a;
    return true;
}

bool SunTarget(IDirect3DDevice9* dev, int size)
{
    if (s_sunTex && s_sunSize == size) return true;
    Drop(s_sunRt); Drop(s_sunDs); Drop(s_sunTex);
    s_sunDrawn = -1; s_sunSize = size;
    // the colour half is never read: a NULL target takes no memory where the driver has it
    if (FAILED(dev->CreateTexture(size, size, 1, D3DUSAGE_DEPTHSTENCIL, (D3DFORMAT)MAKEFOURCC('I','N','T','Z'), D3DPOOL_DEFAULT, &s_sunTex, nullptr)) ||
        FAILED(s_sunTex->GetSurfaceLevel(0, &s_sunDs)) ||
        (FAILED(dev->CreateRenderTarget(size, size, (D3DFORMAT)MAKEFOURCC('N','U','L','L'), D3DMULTISAMPLE_NONE, 0, FALSE, &s_sunRt, nullptr)) &&
         FAILED(dev->CreateRenderTarget(size, size, D3DFMT_R5G6B5, D3DMULTISAMPLE_NONE, 0, FALSE, &s_sunRt, nullptr)))) {
        Drop(s_sunRt); Drop(s_sunDs); Drop(s_sunTex);
        return false;
    }
    return true;
}

bool StopTarget(IDirect3DDevice9* dev)
{
    if (s_stopTex) return true;
    const int size = k_stopCell * k_stopGrid;
    if (FAILED(dev->CreateTexture(size, size, 1, D3DUSAGE_DEPTHSTENCIL, (D3DFORMAT)MAKEFOURCC('I','N','T','Z'), D3DPOOL_DEFAULT, &s_stopTex, nullptr)) ||
        FAILED(s_stopTex->GetSurfaceLevel(0, &s_stopDs)) ||
        (FAILED(dev->CreateRenderTarget(size, size, (D3DFORMAT)MAKEFOURCC('N','U','L','L'), D3DMULTISAMPLE_NONE, 0, FALSE, &s_stopRt, nullptr)) &&
         FAILED(dev->CreateRenderTarget(size, size, D3DFMT_R5G6B5, D3DMULTISAMPLE_NONE, 0, FALSE, &s_stopRt, nullptr)))) {
        Drop(s_stopRt); Drop(s_stopDs); Drop(s_stopTex);
        return false;
    }
    return true;
}

// Not needed to light the world: without them things keep the worked-out measure
bool s_thingFail = false;                                  // refused once at this size: not asked for again every frame
void Things(IDirect3DDevice9* dev, int w, int h)
{
    if (s_thingTex || s_thingFail) return;
    const bool ok = SUCCEEDED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &s_thingTex, nullptr)) && SUCCEEDED(s_thingTex->GetSurfaceLevel(0, &s_thingRt)) &&
                    SUCCEEDED(dev->CreateTexture(w, h, 1, D3DUSAGE_DEPTHSTENCIL, (D3DFORMAT)MAKEFOURCC('I','N','T','Z'), D3DPOOL_DEFAULT, &s_thingDepth, nullptr)) && SUCCEEDED(s_thingDepth->GetSurfaceLevel(0, &s_thingDs));
    if (!ok) { Drop(s_thingRt); Drop(s_thingTex); Drop(s_thingDs); Drop(s_thingDepth); s_thingFail = true; DebugLog("^FX: map light -- no targets for the things' own light, it is worked out instead"); }
    s_thingOk = ok ? 1 : 0; s_thingFrame = -1;
}

bool Screen(IDirect3DDevice9* dev, int w, int h)
{
    if (s_world && s_w == w && s_h == h) return true;
    Drop(s_worldRt); Drop(s_world);
    s_thingOk = 0; s_thingFail = false; Drop(s_thingRt); Drop(s_thingTex); Drop(s_thingDs); Drop(s_thingDepth);
    s_w = w; s_h = h;
    return SUCCEEDED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &s_world, nullptr)) && SUCCEEDED(s_world->GetSurfaceLevel(0, &s_worldRt));
}

}   // namespace

bool MapLight_Ready(IDirect3DDevice9* dev, const MapLightFrame& f, int w, int h)
{
    if (!f.on || (s_fail && f.sunSize == s_failSize)) return false;
    s_fail = false; s_failSize = f.sunSize;
    if (!s_vs) {
        static const struct { const BYTE* code; size_t len; } k_src[1 + pMax] = {
            { k_fxMapMeshVs, sizeof(k_fxMapMeshVs) }, { k_fxMapMatch, sizeof(k_fxMapMatch) }, { k_fxMapNothing, sizeof(k_fxMapNothing) },
            { k_fxMapLight, sizeof(k_fxMapLight) }, { k_fxMapCaster, sizeof(k_fxMapCaster) }, { k_fxMapThings, sizeof(k_fxMapThings) }, { k_fxMapShade, sizeof(k_fxMapShade) },
            { k_fxMapThingsDeep, sizeof(k_fxMapThingsDeep) } };
        for (int i = 0; i <= pMax; ++i) {
            std::vector<DWORD> code((k_src[i].len + 3) / 4);
            memcpy(code.data(), k_src[i].code, k_src[i].len);
            if (i ? FAILED(dev->CreatePixelShader(code.data(), &s_ps[i - 1])) : FAILED(dev->CreateVertexShader(code.data(), &s_vs))) return Fail("a shader");
        }
        static const D3DVERTEXELEMENT9 k_el[4] = { { 0, 0, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_POSITION, 0 }, { 0, 12, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_NORMAL, 0 }, { 0, 24, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 0 }, D3DDECL_END() };
        if (FAILED(dev->CreateVertexDeclaration(k_el, &s_decl))) return Fail("the vertex layout");
    }
    if (!Screen(dev, w, h)) return Fail("a screen target");
    if (!s_thingKeep.on) Things(dev, w, h);
    if (!s_up || s_up->ver != f.ver) {
        std::shared_ptr<const Bake> b;
        { std::lock_guard<std::mutex> g(s_lock); b = s_pub; }
        if (!b || b->ver != f.ver) return false;           // a frame of the level before
        s_up = b;
    }
    if (s_vbVer != f.ver) {
        if (!Fill(dev, s_vb, s_up->verts) || !Fill(dev, s_sunVb, s_up->sun) || !s_vb) return Fail("the map's vertex buffer");
        s_sunTris = (int)s_up->sun.size() / 3;
        s_vbVer = f.ver; s_sunDrawn = -1;
    }
    if (s_volVer != f.ver) {
        if (!Volumes(dev, s_up->vol)) return Fail("a volume texture");
        s_volVer = f.ver;
    }
    if (!Lightmaps(dev, s_up->atlas)) return Fail("the lightmap texture");
    if (!SunTarget(dev, f.sunSize)) return Fail("the sun's depth map");
    if (!StopTarget(dev)) return Fail("the casters' wall map");
    if (s_sunDrawn != f.sunKey) {
        Port(dev, s_sunRt, s_sunSize, s_sunSize);
        dev->SetDepthStencilSurface(s_sunDs);
        // A ray no sky face lies on never brought sun (a room at the map's rim, under rock: before this its floor read
        // "sun" through roof and walls, 2026-12-23): depth 0 = all of it in the way. A map without sky faces: as it was.
        const std::vector<Vtx>& sky = s_up->sky;
        dev->Clear(0, nullptr, D3DCLEAR_ZBUFFER, 0, sky.empty() ? 1.f : 0.f, 0);
        {   // the rim stays open: what lies past the map's edge is asked at its last texel (clamp) and had sun before
            const LONG n = s_sunSize;
            const D3DRECT rim[4] = { { 0, 0, n, 1 }, { 0, n - 1, n, n }, { 0, 0, 1, n }, { n - 1, 0, n, n } };
            dev->Clear(4, rim, D3DCLEAR_ZBUFFER, 0, 1.f, 0);
        }
        DWORD func = D3DCMP_LESSEQUAL;
        dev->GetRenderState(D3DRS_ZFUNC, &func);
        dev->SetRenderState(D3DRS_ZENABLE, TRUE); dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
        // The sky faces turned to the light open their rays: "nothing in the way" (the shaders: over 0.9999), wherever along
        // the ray the face stands. So no depth of its own: z row = a constant, which also keeps a high sky from being cut off
        static std::vector<Vtx> open;                      // render thread only
        open.clear();
        const V light{ -f.sunTo[0], -f.sunTo[1], -f.sunTo[2] };
        for (size_t i = 0; i + 2 < sky.size(); i += 3) if (SkyOpens(sky[i].n, light)) open.insert(open.end(), sky.begin() + i, sky.begin() + i + 3);
        if (!open.empty()) {
            float m[4][4];
            memcpy(m, f.sunClip, sizeof(m));
            m[2][0] = m[2][1] = m[2][2] = 0.f; m[2][3] = 0.99999f;
            dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_ALWAYS);
            MeshDraw draw(dev, nullptr, m, s_ps[pNothing]);
            for (size_t i = 0; i < open.size(); i += 30000) dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, (UINT)((std::min)(open.size() - i, (size_t)30000) / 3), &open[i], sizeof(Vtx));
        }
        dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
        if (s_sunVb && s_sunTris) { MeshDraw m(dev, s_sunVb, f.sunClip, s_ps[pNothing]); dev->DrawPrimitive(D3DPT_TRIANGLELIST, 0, s_sunTris); }
        dev->SetRenderState(D3DRS_ZENABLE, FALSE); dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE); dev->SetRenderState(D3DRS_ZFUNC, func);
        dev->SetDepthStencilSurface(nullptr);
        s_sunDrawn = f.sunKey;
        s_sunGenKey = f.sunKey; ++s_sunGen;                // main thread: now the props
    }
    ++s_readyNo; s_readyVer = f.ver;
    return true;
}

void MapLight_Failed(const char* what) { Fail(what); }

// The engine's draws between these two land in the things' targets, not in the frame. Same view, same depth range.
void MapLight_ThingsBegin(IDirect3DDevice9* dev, int frameNo)
{
    if (s_thingKeep.on) return;
    s_thingKeep = {};
    s_thingKeep.on = true;
    if (FAILED(dev->GetRenderTarget(0, &s_thingKeep.rt))) s_thingKeep.rt = nullptr;
    if (FAILED(dev->GetDepthStencilSurface(&s_thingKeep.ds))) s_thingKeep.ds = nullptr;
    dev->GetViewport(&s_thingKeep.vp); dev->GetScissorRect(&s_thingKeep.sc); dev->GetRenderState(D3DRS_SCISSORTESTENABLE, &s_thingKeep.scOn);
    D3DSURFACE_DESC d{};
    if (s_thingKeep.rt) s_thingKeep.rt->GetDesc(&d);
    if (!s_thingRt || !s_thingDs || (int)d.Width != s_w || (int)d.Height != s_h) {
        // nowhere to draw to (gone since the draw was sent, a view of another size): the recorded draw must not reach the frame
        const RECT none{ 0, 0, 0, 0 };
        dev->SetScissorRect(&none); dev->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
        return;
    }
    dev->SetDepthStencilSurface(nullptr);                  // the frame's own depth is anti aliased, ours is not
    dev->SetRenderTarget(0, s_thingRt);
    dev->SetDepthStencilSurface(s_thingDs);
    if (s_thingFrame != frameNo) {                         // the first of this frame
        s_thingFrame = frameNo;
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0, 1.f, 0);
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, s_thingKeep.scOn);
    }
    dev->SetViewport(&s_thingKeep.vp); dev->SetScissorRect(&s_thingKeep.sc);   // setting a target reset both
}

void MapLight_ThingsEnd(IDirect3DDevice9* dev)
{
    if (!s_thingKeep.on) return;
    dev->SetDepthStencilSurface(nullptr);
    dev->SetRenderTarget(0, s_thingKeep.rt);
    dev->SetDepthStencilSurface(s_thingKeep.ds);
    dev->SetViewport(&s_thingKeep.vp); dev->SetScissorRect(&s_thingKeep.sc); dev->SetRenderState(D3DRS_SCISSORTESTENABLE, s_thingKeep.scOn);
    Drop(s_thingKeep.rt); Drop(s_thingKeep.ds);
    s_thingKeep = {};
}

void MapLight_PropsBegin(IDirect3DDevice9* dev)
{
    if (s_keep.on) return;
    s_keep = {};
    s_keep.on = true;
    if (FAILED(dev->GetRenderTarget(0, &s_keep.rt))) s_keep.rt = nullptr;
    if (FAILED(dev->GetDepthStencilSurface(&s_keep.ds))) s_keep.ds = nullptr;
    dev->GetViewport(&s_keep.vp); dev->GetScissorRect(&s_keep.sc); dev->GetRenderState(D3DRS_SCISSORTESTENABLE, &s_keep.scOn);
    if (!s_sunRt || !s_sunDs) {                            // gone since the draws were sent: they must not reach the frame
        const RECT none{ 0, 0, 0, 0 };
        dev->SetScissorRect(&none); dev->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
        return;
    }
    dev->SetDepthStencilSurface(nullptr);
    Port(dev, s_sunRt, s_sunSize, s_sunSize);
    dev->SetDepthStencilSurface(s_sunDs);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
}

void MapLight_PropsEnd(IDirect3DDevice9* dev)
{
    if (!s_keep.on) return;
    if (s_sunRt) {
        // the engine clamps a viewport it sets itself to the frame's size: props would lie squeezed in a corner of the map
        D3DVIEWPORT9 vp{}; IDirect3DSurface9* rt = nullptr;
        dev->GetViewport(&vp); dev->GetRenderTarget(0, &rt);
        if ((rt != s_sunRt || vp.Width != (DWORD)s_sunSize || vp.Height != (DWORD)s_sunSize) && !s_propFail) {
            s_propFail = true; s_sunDrawn = -1;            // draw the map anew without them
            DebugLog("^FX: map light -- a prop draw moved the target (%lu x %lu): props throw no sun shadow", vp.Width, vp.Height);
        }
        if (rt) rt->Release();
    }
    dev->SetDepthStencilSurface(nullptr);
    dev->SetRenderTarget(0, s_keep.rt);
    dev->SetDepthStencilSurface(s_keep.ds);
    dev->SetViewport(&s_keep.vp); dev->SetScissorRect(&s_keep.sc); dev->SetRenderState(D3DRS_SCISSORTESTENABLE, s_keep.scOn);
    Drop(s_keep.rt); Drop(s_keep.ds);
    s_keep = {};
}

static void Sampler(IDirect3DDevice9* dev, int stage, IDirect3DBaseTexture9* t, DWORD filter)
{
    dev->SetTexture(stage, t);
    dev->SetSamplerState(stage, D3DSAMP_MAGFILTER, filter); dev->SetSamplerState(stage, D3DSAMP_MINFILTER, filter);
    for (D3DSAMPLERSTATETYPE a : { D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_ADDRESSW }) dev->SetSamplerState(stage, a, D3DTADDRESS_CLAMP);
}
static void Set3(IDirect3DDevice9* dev, int reg, const float* v, float w) { Set(dev, reg, v[0], v[1], v[2], w); }

// All eight corners of a box past one and the same side
static bool Out(const V& lo, const V& hi, const float clip[4][4])
{
    int out = 0xFF;
    for (int i = 0; i < 8 && out; ++i) {
        const float q[4] = { i & 1 ? hi.x : lo.x, i & 2 ? hi.y : lo.y, i & 4 ? hi.z : lo.z, 1.f };
        float r[4];
        for (int k = 0; k < 4; ++k) r[k] = clip[k][0] * q[0] + clip[k][1] * q[1] + clip[k][2] * q[2] + clip[k][3];
        out &= (r[0] < -r[3]) | (r[0] > r[3]) << 1 | (r[1] < -r[3]) << 2 | (r[1] > r[3]) << 3 | (r[3] < 0.f) << 4;
    }
    return out != 0;
}
static bool OutOfTile(const V& lo, const V& hi, const MapCaster& c)
{
    int out = 0xFF;
    for (int i = 0; i < 8 && out; ++i) {
        const float q[3] = { i & 1 ? hi.x : lo.x, i & 2 ? hi.y : lo.y, i & 4 ? hi.z : lo.z };
        float r[3];
        for (int k = 0; k < 3; ++k) r[k] = c.rows[k][0] * q[0] + c.rows[k][1] * q[1] + c.rows[k][2] * q[2] + c.rows[k][3];
        out &= (r[0] < 0.f) | (r[0] > 1.f) << 1 | (r[1] < 0.f) << 2 | (r[1] > 1.f) << 3 | (r[2] < 0.f) << 4 | (r[2] > c.cap) << 5;
    }
    return out != 0;
}

// The very numbers the engine placed its corners with, from its own vertex constants (cViewProj, c8 - c11): depth then
// agrees to the last bits. Only if they are what we worked out ourselves: some other view's are left alone.
static bool EngineClip(IDirect3DDevice9* dev, const float want[4][4], float m[4][4])
{
    if (FAILED(dev->GetVertexShaderConstantF(8, m[0], 4))) return false;
    for (int r = 0; r < 4; ++r) for (int k = 0; k < 4; ++k)
        if (!(std::fabs(m[r][k] - want[r][k]) < (k < 3 ? 0.002f : 0.5f) + 0.001f * std::fabs(want[r][k]))) return false;
    return true;
}

// The world as each caster's light meets it, nearest first, from the plane the caster's tile starts at: its shadow lies on
// that first surface and on nothing behind it. The map's own triangles, whether the eye sees them or not.
static void StopTiles(IDirect3DDevice9* dev, const MapWorldPass& p)
{
    if (!p.count || !s_stopRt) return;
    IDirect3DSurface9 *rt = nullptr, *ds = nullptr; D3DVIEWPORT9 vp{}; RECT sc{};
    dev->GetRenderTarget(0, &rt); dev->GetDepthStencilSurface(&ds); dev->GetViewport(&vp); dev->GetScissorRect(&sc);
    static const D3DRENDERSTATETYPE k_rs[] = { D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ZFUNC, D3DRS_DEPTHBIAS, D3DRS_SLOPESCALEDEPTHBIAS, D3DRS_COLORWRITEENABLE, D3DRS_SCISSORTESTENABLE };
    static const DWORD k_set[] = { TRUE, TRUE, D3DCMP_LESSEQUAL, 0, 0, 0, FALSE };
    DWORD keep[_countof(k_rs)];
    for (int i = 0; i < _countof(k_rs); ++i) { dev->GetRenderState(k_rs[i], &keep[i]); dev->SetRenderState(k_rs[i], k_set[i]); }
    const int size = k_stopCell * k_stopGrid;
    dev->SetDepthStencilSurface(nullptr);
    Port(dev, s_stopRt, size, size);
    dev->SetDepthStencilSurface(s_stopDs);
    dev->Clear(0, nullptr, D3DCLEAR_ZBUFFER, 0, 1.f, 0);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);    // a cell's triangles stay in their cell
    {
        float m[4][4] = {};
        MeshDraw draw(dev, s_vb, m, s_ps[pNothing]);
        for (int i = 0; i < p.count && i < k_stopGrid * k_stopGrid; ++i) {
            const MapCaster& c = p.casters[i];
            // the tile's own corners (its uv carries half a tile texel, sunshadow_math.h TileRows), depth 0..1 over its reach
            for (int a = 0; a < 4; ++a) { m[0][a] = c.rows[0][a] * 2.f; m[1][a] = c.rows[1][a] * -2.f; m[2][a] = c.rows[2][a] / c.cap; m[3][a] = 0.f; }
            m[0][3] -= 1.f + c.texel; m[1][3] += 1.f + c.texel; m[3][3] = 1.f;
            dev->SetVertexShaderConstantF(0, m[0], 4);
            const DWORD x = (DWORD)(i % k_stopGrid * k_stopCell), y = (DWORD)(i / k_stopGrid * k_stopCell);
            const D3DVIEWPORT9 cell{ x, y, (DWORD)k_stopCell, (DWORD)k_stopCell, 0.f, 1.f };
            const RECT r{ (LONG)x, (LONG)y, (LONG)x + k_stopCell, (LONG)y + k_stopCell };
            dev->SetViewport(&cell); dev->SetScissorRect(&r);
            for (const Chunk& k : s_up->chunks) if (!OutOfTile(k.lo, k.hi, c)) dev->DrawPrimitive(D3DPT_TRIANGLELIST, k.first * 3, k.count);
        }
    }
    dev->SetDepthStencilSurface(nullptr);
    dev->SetRenderTarget(0, rt);
    dev->SetDepthStencilSurface(ds);
    dev->SetViewport(&vp); dev->SetScissorRect(&sc);
    for (int i = 0; i < _countof(k_rs); ++i) dev->SetRenderState(k_rs[i], keep[i]);
    if (rt) rt->Release();
    if (ds) ds->Release();
}

void MapLight_World(IDirect3DDevice9* dev, const MapWorldPass& p)
{
    const MapLightFrame& f = *p.f;
    StopTiles(dev, p);
    Set3(dev, 0, f.sunTo, (std::max)(p.soft, 0.002f));
    Set(dev, 1, 1.f / (float)s_sunSize, f.uvPerUnit, 1.f / (f.uvPerUnit * (float)s_sunSize), f.sunRange);
    dev->SetPixelShaderConstantF(2, f.sunPlace[0], 3);
    dev->SetPixelShaderConstantF(5, f.volPlace[0], 3);
    Set3(dev, 8, f.skyWas, f.readOff); Set3(dev, 9, f.sunNow, f.things ? 1.f : 0.f); Set3(dev, 10, f.skyNow, 0.f);
    Set3(dev, 11, f.lamps, f.lampBounce); Set3(dev, 12, f.bounce, 0.f); Set3(dev, 13, f.all, 0.f);
    Set(dev, 14, f.fogStart, f.fogInv, f.fogMax, 0.f); Set3(dev, 15, f.fogColor, 0.f);
    Sampler(dev, 0, s_lmTex, D3DTEXF_LINEAR);
    Sampler(dev, 1, s_volTex[0], D3DTEXF_LINEAR); Sampler(dev, 3, s_volTex[1], D3DTEXF_LINEAR); Sampler(dev, 5, s_volTex[2], D3DTEXF_LINEAR);
    Sampler(dev, 8, s_sunTex, D3DTEXF_POINT); Sampler(dev, 2, nullptr, D3DTEXF_POINT); Sampler(dev, 4, s_stopTex, D3DTEXF_POINT);

    IDirect3DSurface9* ds = nullptr; D3DSURFACE_DESC dd{};
    dev->GetDepthStencilSurface(&ds);
    if (ds) { ds->GetDesc(&dd); ds->Release(); }
    const bool stencil = dd.Format == D3DFMT_D24S8 || dd.Format == D3DFMT_D24FS8 || dd.Format == (D3DFORMAT)MAKEFOURCC('I','N','T','Z');
    static const D3DRENDERSTATETYPE k_rs[] = { D3DRS_ZFUNC, D3DRS_DEPTHBIAS, D3DRS_SLOPESCALEDEPTHBIAS, D3DRS_STENCILFUNC, D3DRS_STENCILREF, D3DRS_STENCILMASK, D3DRS_STENCILWRITEMASK,
                                               D3DRS_STENCILPASS, D3DRS_STENCILFAIL, D3DRS_STENCILZFAIL, D3DRS_TWOSIDEDSTENCILMODE, D3DRS_MULTISAMPLEANTIALIAS, D3DRS_MULTISAMPLEMASK };
    DWORD keep[_countof(k_rs)];
    for (int i = 0; i < _countof(k_rs); ++i) dev->GetRenderState(k_rs[i], &keep[i]);
    const auto rs = [&](D3DRENDERSTATETYPE s, DWORD v) { dev->SetRenderState(s, v); };
    // A step toward the eye: what the engine laid ON a wall (posters, bullet holes) is lit with it, and rounding never leaves
    // a hole. 20 steps of 24 bits: 0.2 u at 1000 u, 3 u at 4000.
    const float bias = -1.2e-6f, slope = -1.f;
    rs(D3DRS_ZENABLE, TRUE); rs(D3DRS_ZFUNC, D3DCMP_LESSEQUAL); rs(D3DRS_DEPTHBIAS, *(const DWORD*)&bias); rs(D3DRS_SLOPESCALEDEPTHBIAS, *(const DWORD*)&slope);
    rs(D3DRS_ALPHABLENDENABLE, TRUE); rs(D3DRS_BLENDOP, D3DBLENDOP_ADD); rs(D3DRS_SRCBLEND, D3DBLEND_DESTCOLOR); rs(D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
    rs(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);   // alpha is the frame's depth
    rs(D3DRS_MULTISAMPLEANTIALIAS, TRUE); rs(D3DRS_MULTISAMPLEMASK, 0xFFFFFFFF);
    if (stencil) {   // where two faces run into each other the bias lets both through: a sample is lit once
        dev->Clear(0, nullptr, D3DCLEAR_STENCIL, 0, 1.f, 0);
        rs(D3DRS_STENCILENABLE, TRUE); rs(D3DRS_TWOSIDEDSTENCILMODE, FALSE); rs(D3DRS_STENCILFUNC, D3DCMP_EQUAL);
        rs(D3DRS_STENCILPASS, D3DSTENCILOP_INVERT); rs(D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP); rs(D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP);
        rs(D3DRS_STENCILREF, 0); rs(D3DRS_STENCILMASK, 0x80); rs(D3DRS_STENCILWRITEMASK, 0x80);
    }
    float clip[4][4];
    const bool own = !EngineClip(dev, f.clip, clip);
    if (own) memcpy(clip, f.clip, sizeof(clip));
    static thread_local std::vector<const Chunk*> seen;
    seen.clear();
    for (const Chunk& c : s_up->chunks) if (!Out(c.lo, c.hi, clip)) seen.push_back(&c);
    {
        MeshDraw m(dev, s_vb, clip, s_ps[pLight]);
        for (const Chunk* c : seen) dev->DrawPrimitive(D3DPT_TRIANGLELIST, c->first * 3, c->count);
        dev->SetPixelShader(s_ps[pCaster]);
        for (int i = 0; i < p.count; ++i) {
            const MapCaster& c = p.casters[i];
            if (stencil) {   // seven have a bit of their own; ponytail: from the eighth on a seam may be shaded twice
                const DWORD bit = i < 7 ? 1u << i : 0u;
                rs(D3DRS_STENCILREF, 0x80); rs(D3DRS_STENCILMASK, 0x80 | bit); rs(D3DRS_STENCILWRITEMASK, bit);
            }
            dev->SetPixelShaderConstantF(16, c.rows[0], 3);
            Set(dev, 19, c.range, c.cap, c.strength, c.texel);
            Set(dev, 20, c.uvPerUnit, c.bias, p.strength, c.soft);
            Set3(dev, 21, c.light, (float)c.kind);
            Set(dev, 22, p.fadeStart, p.fadeInv, 1.f / k_stopGrid, 1.f / (k_stopGrid * k_stopCell));
            Set(dev, 23, (float)(i % k_stopGrid), (float)(i / k_stopGrid), 0.5f / k_stopCell - 0.5f * c.texel, 1.f / k_stopCell);
            dev->SetTexture(2, c.tile);
            rs(D3DRS_SCISSORTESTENABLE, TRUE); dev->SetScissorRect(&c.rect);
            for (const Chunk* k : seen) if (!OutOfTile(k->lo, k->hi, c)) dev->DrawPrimitive(D3DPT_TRIANGLELIST, k->first * 3, k->count);
        }
    }
    if (stencil && p.depth && f.things) {                  // models and doors: whatever sample no wall was lit in
        Set(dev, 0, p.proj[0], p.proj[1], p.proj[2], p.proj[3]);
        Set(dev, 1, 1.f / (float)s_w, 1.f / (float)s_h, f.readOff, 0.f);
        Set3(dev, 2, p.sunTo, 0.f);
        Set(dev, 3, 1.f / (f.uvPerUnit * (float)s_sunSize), 1.f / (float)s_sunSize, f.uvPerUnit, (std::max)(p.soft, 0.002f));
        dev->SetPixelShaderConstantF(4, f.sunRows[0], 3);
        dev->SetPixelShaderConstantF(8, f.vol[0], 3);
        for (int i = 0; i < 3; ++i) Set3(dev, 11 + i, p.cam[i], 0.f);
        Set3(dev, 14, f.sunGame, f.sunRange); Set3(dev, 15, f.sunNow, 0.f); Set3(dev, 21, f.mapSunTo, f.sunMoved ? 1.f : 0.f); Set3(dev, 16, f.skyWas, 0.f); Set3(dev, 17, f.skyNow, 0.f);
        Set3(dev, 18, f.lamps, 0.f); Set3(dev, 19, f.bounce, 0.f); Set3(dev, 20, f.all, f.lampBounce);
        Sampler(dev, 0, p.depth, D3DTEXF_POINT);
        // By the sample: not where the world was lit (stencil), not the sky (nothing nearer than the quad's own depth, just
        // short of the far end). What is left of a pixel on a thing's outline is the thing's share of it.
        const float k_far = 0.9999f;
        rs(D3DRS_ZENABLE, TRUE); rs(D3DRS_ZFUNC, D3DCMP_GREATER); rs(D3DRS_DEPTHBIAS, 0); rs(D3DRS_SLOPESCALEDEPTHBIAS, 0); rs(D3DRS_SCISSORTESTENABLE, FALSE);
        rs(D3DRS_STENCILREF, 0); rs(D3DRS_STENCILMASK, 0x80); rs(D3DRS_STENCILWRITEMASK, 0);
        dev->SetPixelShader(s_ps[pThings]);
        // the things' own light, where this frame's were drawn a second time (else: worked out, as before)
        const bool own = s_thingOk && s_thingTex && s_thingDepth && s_thingFrame == f.frameNo && !s_thingKeep.on;
        Sampler(dev, 6, own ? s_thingTex : nullptr, D3DTEXF_POINT); Sampler(dev, 2, own ? s_thingDepth : nullptr, D3DTEXF_POINT);
        Set3(dev, 23, f.fogColor, f.fogMax);
        // a moved sun: shade that became sunlight needs more than one doubling, so a second go of each
        const auto go = [&](float second) { Set(dev, 22, second, own ? 1.f : 0.f, f.fogStart, f.fogInv); ScreenFx_DrawQuad(dev, s_w, s_h, k_far); };
        const auto whose = [&](float w) { Set(dev, 1, 1.f / (float)s_w, 1.f / (float)s_h, f.readOff, w); };
        if (!own) { go(0.f); if (f.sunMoved) go(1.f); }
        else {
            // The models first, each pixel as deep as its model lies, every sample reached marked (0x40; the casters' bits
            // live on world samples only). Then the rest (doors, brush entities) by the unmarked samples: so a pixel on a
            // model's outline gives the model's share the model's light and the door's share the door's.
            whose(1.f);
            dev->SetPixelShader(s_ps[pThingsDeep]);
            rs(D3DRS_STENCILMASK, 0xC0); rs(D3DRS_STENCILWRITEMASK, 0x40);   // pass = invert, set for the world above
            go(0.f);
            rs(D3DRS_STENCILWRITEMASK, 0);
            if (f.sunMoved) { rs(D3DRS_STENCILREF, 0x40); go(1.f); rs(D3DRS_STENCILREF, 0); }
            whose(2.f);
            dev->SetPixelShader(s_ps[pThings]);
            go(0.f); if (f.sunMoved) go(1.f);
        }
        dev->SetTexture(6, nullptr); dev->SetTexture(2, nullptr);
        static bool said = false;
        if (own && !said) { said = true; DebugLog("^FX: map light -- things lit by their own measured light (second draw), fog %.2f", f.fogMax); }
    }
    if (stencil) dev->Clear(0, nullptr, D3DCLEAR_STENCIL, 0, 1.f, 0);
    for (int i = 0; i < _countof(k_rs); ++i) dev->SetRenderState(k_rs[i], keep[i]);
    dev->SetTexture(4, nullptr);                           // a depth map: never left bound
    ++s_litNo;
    static bool logged = false;
    if (!logged) { logged = true; DebugLog("^FX: map light -- lit its first frame, %dx%d, msaa %d, fog %.2f, corners placed by %s, lightmaps %dx%d", s_w, s_h, (int)dd.MultiSampleType, f.fogMax,
                                           own ? "our own matrix" : "the engine's matrix", s_up->atlas->w, s_up->atlas->h); }
}

void MapLight_Shade(IDirect3DDevice9* dev, const MapLightFrame& f, IDirect3DTexture9* depth, IDirect3DTexture9* mask, IDirect3DSurface9* target, const float proj[4], const float shade[3], float alpha)
{
    Set(dev, 0, proj[0], proj[1], proj[2], proj[3]);
    Set(dev, 1, 1.f / (float)s_w, 1.f / (float)s_h, 0.f, alpha);
    for (int i = 0; i < 3; ++i) Set(dev, 11 + i, 0.f, 0.f, 0.f, shade[i]);
    Port(dev, s_worldRt, s_w, s_h);
    dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.f, 0);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE); dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xf);
    Sampler(dev, 0, depth, D3DTEXF_POINT);
    dev->SetTexture(6, nullptr);
    {
        MeshDraw m(dev, s_vb, f.clip, s_ps[pMatch]);
        for (const Chunk& c : s_up->chunks) if (!Out(c.lo, c.hi, f.clip)) dev->DrawPrimitive(D3DPT_TRIANGLELIST, c.first * 3, c.count);
    }
    Port(dev, target, s_w, s_h);
    Sampler(dev, 2, mask, D3DTEXF_LINEAR); Sampler(dev, 6, s_world, D3DTEXF_POINT);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE); dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_DESTCOLOR); dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
    dev->SetPixelShader(s_ps[pShade]);
    ScreenFx_DrawQuad(dev, s_w, s_h);
    dev->SetTexture(6, nullptr);
}

void MapLight_Destroy()
{
    if (s_keep.on && g_d3dDev) MapLight_PropsEnd(g_d3dDev);
    Drop(s_vs); for (auto& p : s_ps) Drop(p);
    Drop(s_decl); Drop(s_vb); Drop(s_sunVb);
    for (auto& t : s_volTex) Drop(t);
    Drop(s_sunRt); Drop(s_sunDs); Drop(s_sunTex);
    Drop(s_stopRt); Drop(s_stopDs); Drop(s_stopTex);
    if (s_thingKeep.on && g_d3dDev) MapLight_ThingsEnd(g_d3dDev);
    s_thingOk = 0; s_thingFail = false; s_thingFrame = -1; Drop(s_thingRt); Drop(s_thingTex); Drop(s_thingDs); Drop(s_thingDepth);
    Drop(s_worldRt); Drop(s_world); Drop(s_lmTex); s_lmOf.reset();
    s_up.reset();
    s_vbVer = s_volVer = s_sunDrawn = -1; s_sunSize = s_w = s_h = 0;
    s_readyVer = -1; s_sunGenKey = -1;
    s_fail = false; s_propFail = false;
}
