#include "screenfx.h"
#include "sunshadow_math.h"
#include "maplight.h"
#include "fbmath.h"            // AngleVectors
#include "features/world/flipworld.h"         // FlipWorld_Mirroring
#include "features/shaders/fx_sunshadow.h"      // fx_sunshadow_build.sh from fx_sunshadow.hlsl
#include "common.h"         // VCall
#include "features/core/jobs.h"
#include <array>
#include <atomic>
#include <climits>
#include <memory>
#include <mutex>

// Sun shadows that look ray traced. Two sources, one mask:
//   casters  players, buildings, props: the ENGINE redraws each one from the sun into its own depth tile, the
//            screen pass softens by blocker distance (sharp at the feet, wide further off)
//   contact  short rays through the depth buffer toward the sun: hats, ledges, small props
// Then the light half (g_rtsLight): highlight where the sun reaches, one bounce off the lit frame, corner shade.
// A caster's own pixels are marked in the mask's alpha (its tile tells: under its lit surface, inside its box, off
// the ground): no lightmap has shaded a player, so his far side goes into shade and the light half shades him deeper.
// Light rays that leave the frame carry on over the plane seen at its rim (g_rtsEdge) and count as "unknown", not "open".
// The gun gets both in its own pass (ViewDrawFade): own projection, own 0..0.1 depth slice. Its light is a slow gain
// on its own colour, steered by normals blurred wide at 1/4 size: depth normals are flat per polygon, the model is
// shaded smooth, and every sharper use of them drew the polygons on it (streaks, hatch).
// Sun = the map's light_environment, what vrad baked the world's own shadows with. shadow_control (stock player
// shadows) is 24+ degrees off that on half of the stock maps, so it is not used.
// Where the sun does not reach, the map's own lamps take over (worldlights lump): a caster's shadow falls away from
// the lamps that light it, the gun's highlight comes from the lamps around the eye.
// "Does the sun reach this place" is a grid of world cells around the eye, one ray each, traced once and kept: the
// passes read it per pixel, so no sun shadow or glint shows in a room or inside a building's baked shade, and
// nothing about it changes from frame to frame.
// The map's own brushes are a distance field around the eye (sunshadow_math.h "world shape"): a light ray that has
// left the frame goes on through it, so a wall out of view still shades the floor in view, and the gun is shaded by
// the walls beside and behind the eye. Baked on a worker, re-baked as the eye walks.
//
// Threads: SunShadow_Frame on the main thread at the post slot, before the depth passes are queued. Its engine
// draws and our functors (tile switch) land on the same call queue in order. Tiles are raw d3d9 targets swapped
// in under the engine: no matsystem RT = no device restore, no map-load cost, works on toggle.

bool g_sunShadowPass = false;   // main thread: h_DrawModelExecute draws plain while set

static void GunNrmBegin(IDirect3DDevice9* dev, int frameNo);   // render thread, further down
static void GunNrmEnd(IDirect3DDevice9* dev);

namespace {

using namespace sunsh;

constexpr int k_ring = 4, k_maxCasters = 24, k_maxParts = 24;

struct CasterDraw { float rows[3][4]; float light[4]; float range, cap, strength, full, uvPerUnit, bias, feet, rect[4]; bool onScreen, onGun, sun; int kind; };   // strength = on the screen passes (one light wins a caster). full = on a world lit by maplight.cpp, which weighs it per pixel. kind: MapCaster's   // feet = just over its lowest point, height off the eye   // light = to it (view space), tan(softness). sun = its light is the sun, not lamps
struct Frame {
    float sun[3], up[3], color[3], tanX, tanXVm, aspect, zNear, zFar, outdoor;   // up = the sky, view space. outdoor = sun around the eye
    float key[3], keyColor[3], keyAmt;   // the gun's light: the sun, or the lamps around the eye where it does not reach. to it (view space), how much arrives
    float vol[3][4];                     // view -> sun reach grid
    int   volVer;                        // which grid contents belong to this frame (s_volSnap of its slot)
    float cam[3][3];                     // the eye's right, up, forward in the world: a world normal -> view space
    int   no;                            // frame count: whose normals the gun's normal target holds
    float sdf[3][4];                     // view -> world shape field
    int   sdfVer, sdfBuf;                // its contents: version, which of the two buffers
    bool  sdfOn;
    bool  overcast;                      // the map has no direct sun: no sun contact shadows, no glints
    float shade[3], sunKeep;             // the map's own shadow colour (MapShade), what a sunlit spot keeps with the sky shut out
    bool  mapShade;                      // shade holds one (the map has a sun + sky pair and the menu asks for it)
    bool  mirrored, casters;           // casters = that half ran, so stock shadows may go
    bool  gunRelit;                    // the viewmodel was drawn in its own light with our changes in it (visuals.cpp): no gain on top
    MapLightFrame map;                 // "Replace the map's lighting"
    struct { float at[3], r, h, amount, rect[4]; } body[k_maxCasters];   // casters as upright capsules (view space foot, radius, height): the shade they leave on what stands next to them
    int   bodies;
    float eye[3], fade[2];               // where the eye is; caster shadows on the world fade out from here on, 1/range
    int   count, wantTiles, tileSize;  // tiles the render thread must have before the next frame uses them
    CasterDraw c[k_maxCasters];
};

Frame         s_frames[k_ring];
int           s_next = 0, s_last = -1;
volatile int  s_drawSlot = -1;         // render thread: set by the End functor, spent by SunShadow_Draw
volatile bool s_tileFail = false;      // target creation failed, or an engine draw moved the target under us
volatile DWORD s_drawnAt = 0;          // render thread: tick of the last frame whose caster half reached the screen
volatile DWORD s_slotAt = 0;           // tick s_drawSlot was set
volatile LONG s_ready = 0;             // tiles that exist, size << 8 | count. Made ahead: a failed creation never meets a queued draw

float HalfTan(float deg, float lo, float hi) { return std::tan(std::clamp(deg, lo, hi) * 0.5f * 3.14159265f / 180.f); }
float SoftTan() { return HalfTan(g_rtsSoftness, 0.f, 20.f); }

// ==== render thread: tiles ==================================================================
enum Op { OpTile, OpEnd, OpGunBegin, OpGunEnd, OpPropsBegin, OpPropsEnd, OpThingsBegin, OpThingsEnd };
struct TileFn { void** vfptr; unsigned userId; int slot, op, idx, size; };

IDirect3DTexture9* s_tileTex[k_maxCasters] = {};
IDirect3DSurface9* s_tileSurf[k_maxCasters] = {};
IDirect3DSurface9* s_tileColor = nullptr;   // throwaway colour, d3d9 wants a target
int s_tileSize = 0;

struct Keep { bool on; IDirect3DSurface9 *rt, *ds; D3DVIEWPORT9 vp; RECT sc; DWORD scOn; };
Keep s_keep = {};

void ReleaseTiles()
{
    for (auto& s : s_tileSurf) if (s) { s->Release(); s = nullptr; }
    for (auto& t : s_tileTex)  if (t) { t->Release(); t = nullptr; }
    if (s_tileColor) { s_tileColor->Release(); s_tileColor = nullptr; }
    s_tileSize = 0;
    s_ready = 0;
}

bool EnsureTile(IDirect3DDevice9* dev, int i, int size)
{
    if (size != s_tileSize) { ReleaseTiles(); s_tileSize = size; }
    if (!s_tileColor && FAILED(dev->CreateRenderTarget(size, size, D3DFMT_X8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &s_tileColor, nullptr)))
        s_tileColor = nullptr;
    if (!s_tileTex[i] && FAILED(dev->CreateTexture(size, size, 1, D3DUSAGE_DEPTHSTENCIL, (D3DFORMAT)MAKEFOURCC('I','N','T','Z'),
                                                   D3DPOOL_DEFAULT, &s_tileTex[i], nullptr)))
        s_tileTex[i] = nullptr;
    if (s_tileTex[i] && !s_tileSurf[i] && FAILED(s_tileTex[i]->GetSurfaceLevel(0, &s_tileSurf[i]))) s_tileSurf[i] = nullptr;
    return s_tileColor && s_tileSurf[i];
}

void EndTiles(IDirect3DDevice9* dev)
{
    if (!s_keep.on) return;
    dev->SetDepthStencilSurface(nullptr);
    dev->SetRenderTarget(0, s_keep.rt);
    dev->SetDepthStencilSurface(s_keep.ds);
    dev->SetViewport(&s_keep.vp);
    dev->SetScissorRect(&s_keep.sc);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, s_keep.scOn);
    if (s_keep.rt) s_keep.rt->Release();
    if (s_keep.ds) s_keep.ds->Release();
    s_keep = {};
}

// An engine draw that pushed its own target (hw morph) would leave the rest of the model on the frame.
bool StillOurs(IDirect3DDevice9* dev)
{
    IDirect3DSurface9* rt = nullptr;
    dev->GetRenderTarget(0, &rt);
    const bool ok = rt == s_tileColor;
    if (rt) rt->Release();
    return ok;
}

void RunFn(void* self)
{
    ++g_hookDepth;   // eject drains on it
    struct Dec { ~Dec() { --g_hookDepth; } } dec;
    const TileFn f = *static_cast<TileFn*>(self);
    IDirect3DDevice9* dev = g_d3dDev;
    if (!dev) return;
    if (f.op == OpGunBegin) { GunNrmBegin(dev, f.idx); return; }
    if (f.op == OpGunEnd)   { GunNrmEnd(dev); return; }
    if (f.op == OpPropsBegin) { MapLight_PropsBegin(dev); return; }
    if (f.op == OpPropsEnd)   { MapLight_PropsEnd(dev); return; }
    if (f.op == OpThingsBegin) { MapLight_ThingsBegin(dev, f.idx); return; }
    if (f.op == OpThingsEnd)   { MapLight_ThingsEnd(dev); return; }

    if (s_keep.on && !s_tileFail && !StillOurs(dev)) {
        s_tileFail = true;
        DebugLog("^FX: sun shadows -- a model draw changed the render target, caster shadows off");
    }
    if (f.op == OpEnd) { EndTiles(dev); s_slotAt = GetTickCount(); s_drawSlot = f.slot; return; }

    // no eject check: the engine draws behind this one are already recorded and must not reach the frame
    if (!s_keep.on) {
        s_keep = {};
        s_keep.on = true;
        if (FAILED(dev->GetRenderTarget(0, &s_keep.rt))) s_keep.rt = nullptr;
        if (FAILED(dev->GetDepthStencilSurface(&s_keep.ds))) s_keep.ds = nullptr;
        dev->GetViewport(&s_keep.vp);
        dev->GetScissorRect(&s_keep.sc);
        dev->GetRenderState(D3DRS_SCISSORTESTENABLE, &s_keep.scOn);
    }
    dev->SetDepthStencilSurface(nullptr);   // msaa frame depth refuses a plain target
    if (!EnsureTile(dev, f.idx, f.size)) {
        if (!s_tileFail) DebugLog("^FX: sun shadows -- %d px tile creation failed, caster shadows off", f.size);
        s_tileFail = true;
        EndTiles(dev);
        return;
    }
    dev->SetRenderTarget(0, s_tileColor);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetDepthStencilSurface(s_tileSurf[f.idx]);
    const D3DVIEWPORT9 vp{ 0, 0, (DWORD)f.size, (DWORD)f.size, 0.f, 1.f };
    dev->SetViewport(&vp);
    dev->Clear(0, nullptr, D3DCLEAR_ZBUFFER, 0, 1.f, 0);
}

int   __fastcall Fn_One(void*) { return 1; }
void* __fastcall Fn_Dtor(void* p, unsigned) { return p; }
void  __fastcall Fn_Call(void* p) { RunFn(p); }
void* s_fnVt[4] = { (void*)&Fn_One, (void*)&Fn_One, (void*)&Fn_Dtor, (void*)&Fn_Call };   // CFunctor, see screenfx.cpp
TileFn s_fn[k_ring][k_maxCasters + 3];

// Main thread. False = went nowhere, engine draws after it would land on the frame.
bool Exec(int slot, int op, int idx, int size)
{
    TileFn& f = s_fn[slot][op == OpEnd ? k_maxCasters : op == OpPropsBegin ? k_maxCasters + 1 : op == OpPropsEnd ? k_maxCasters + 2 : idx];
    f = { s_fnVt, 0, slot, op, idx, size };
    if (ScreenFx_QueueFunctor(&f)) return true;
    if (GetCurrentThreadId() != ScreenFx_PresentTid()) return false;
    RunFn(&f);
    return true;
}

// ---- the gun's own normals: each viewmodel part is drawn a second time into a target of ours (visuals.cpp does the
// draw, right behind the real one: same matrices, same depth range, so it lands on the same pixels). Two functors
// around it switch the target, like the tiles'.
constexpr int k_gunParts = 8;
TileFn s_gunFn[k_ring][k_gunParts * 2];
int  s_gunFns = 0;                     // main thread: functors handed out this frame
bool s_gunOpen = false;                // main thread: between Begin and End
volatile LONG s_gunNrmOk = 0;          // render thread: the target exists. Made ahead, like the tiles: a draw is only sent when it has somewhere to go.
volatile bool s_gunRefit = true;       // another level: measure the scale again at once

bool ExecGun(int op)
{
    if (s_last < 0 || s_gunFns >= k_gunParts * 2) return false;
    TileFn& f = s_gunFn[s_last][s_gunFns];
    f = { s_fnVt, 0, s_last, op, s_frames[s_last].no, 0 };
    if (!ScreenFx_QueueFunctor(&f)) {
        if (GetCurrentThreadId() != ScreenFx_PresentTid()) return false;
        RunFn(&f);
    }
    ++s_gunFns;
    return true;
}

// ==== main thread: the sun ==================================================================
std::string s_level;
V s_mapSun = SunDir(-80.f, 30.f), s_mapSunColor;
std::vector<MapLight> s_lights;   // the map's lamps. Empty = lump not readable: shade gets the old overhead shadow
float s_sunPower = 2.f;           // the sun in the lamps' units
float s_mapShade[3] = {};         // what the map's own sun shadows multiply open ground by (MapShade)
bool  s_mapShadeOk = false;       // false: no sun + sky pair in the light lump, the menu's colour stays
float s_sunKeep = 0.85f;          // what sunlit ground keeps with the whole sky shut out (corner shade's floor in the sun). 0.85 = the installed maps' median
bool  s_overcast = false;         // lamps known and no sun among them (koth_overcast, night maps): the sky is the light,
                                  // straight down and wide. A hard sun shadow there was a shadow of nothing.

void VolReset(bool fresh, int burst);
void LampReset();
void SdfReset();

// One bsp lump, unpacked. head = the file's first 1036 bytes: ident, version, 64 x { offset, length, version, fourCC }.
bool ReadLump(const char* level, const std::vector<unsigned char>& head, int i, std::string& out, int* version = nullptr)
{
    int e[4];
    memcpy(e, head.data() + 8 + 16 * i, 16);
    if (version) *version = e[2];
    std::vector<unsigned char> raw;
    out.clear();
    if (e[0] <= 0 || e[1] <= 0 || !Fx_ReadGameFile(level, raw, e[0], e[1])) return false;
    if (!Lzma::Unpack(raw.data(), raw.size(), out)) out.assign(raw.begin(), raw.end());
    return true;
}

void LoadSun()
{
    const char* level = Fx_LevelName();
    if (!level || !*level || s_level == level) return;
    s_level = level;
    VolReset(true, 2048);    // another world: nothing traced in the old one holds
    s_gunRefit = true;
    LampReset();

    std::vector<unsigned char> head;
    std::string ents, lights;
    int lump = 54, version = 0;   // LUMP_WORLDLIGHTS_HDR, else LUMP_WORLDLIGHTS: same lamps, the map's own pick first
    MapLight sun, sky;
    s_lights.clear();
    SdfReset();
    if (Fx_ReadGameFile(level, head, 0, 1036) && !memcmp(head.data(), "VBSP", 4)) {
        ReadLump(level, head, 0, ents);   // LUMP_ENTITIES
        if (!ReadLump(level, head, lump, lights, &version)) ReadLump(level, head, lump = 15, lights, &version);
        if (!ParseLights((const uint8_t*)lights.data(), lights.size(), version, s_lights, sun, &sky) && !lights.empty())
            DebugLog("^FX: sun shadows -- light lump %d (version %d, %zu bytes) not understood, lamps off", lump, version, lights.size());
    }
    MapLight_Level(level, ents, lights, version, s_lights, sun, sky);
    s_overcast = !s_lights.empty() && sun.power <= 0.f;
    s_sunPower = sun.power > 0.f ? sun.power : s_overcast ? 1.f : 2.f;   // 2 = what stock maps have, 1 = a grey sky against lamps
    s_mapSunColor = { 1.f, 0.93f, 0.82f };
    const bool found = ParseSun(ents, s_mapSun, &s_mapSunColor);
    if (!found) s_mapSun = SunDir(-80.f, 30.f);   // no sun in the map: nearly overhead, the engine's own default
    if (s_overcast) s_mapSun = { 0.f, 0.f, -1.f };
    s_mapShadeOk = MapShade(sun, sky, Norm(sun.normal), s_mapShade);   // the lump's own sun: same one as the entity's on all 249 maps (sunshadow_test maps)
    s_sunKeep = 0.85f;
    if (s_mapShadeOk) {   // the sky's share of the light, linear, is what MapShade's green holds without its bounce part: 1 - that = the sun's
        const float lin = std::pow(s_mapShade[1], 2.2f), skyPart = (std::max)(lin * (1.f + k_shadeBounce) - k_shadeBounce, 0.f);
        s_sunKeep = std::clamp(std::pow(1.f - skyPart, 1.f / 2.2f), 0.6f, 0.95f);
    }
    if (s_mapShadeOk) DebugLog("^FX: sun shadows -- shadow colour from the map's sun and sky: %.2f %.2f %.2f", s_mapShade[0], s_mapShade[1], s_mapShade[2]);
    else DebugLog("^FX: sun shadows -- no sun and sky pair in the light lump, shadow colour = the menu's");
    DebugLog("^FX: sun shadows -- %s: %s, light goes (%.2f %.2f %.2f), entity lump %zu bytes, %zu lamps (lump %d), sun power %.2f",
             level, s_overcast ? "no direct sun (overcast / night), sky light from overhead" : found ? "sun read from the map" : "no sun in the map, using default",
             s_mapSun.x, s_mapSun.y, s_mapSun.z, ents.size(), s_lights.size(), lump, s_sunPower);
}

// ==== main thread: casters ==================================================================
// IClientRenderable slots (sdk public/iclientrenderable.h; check_vtables.py pins them)
enum { rShouldDraw = 3, rHandle = 8, rDrawModel = 10, rBoundsWorld = 21, rParent = 28, rFirstChild = 29, rNextPeer = 30, rCastType = 31 };

bool InLeafSystem(void* r)
{
    const uint16_t* h = VCall<const uint16_t*>(r, rHandle);
    __try { return h && *h != 0xFFFF; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool Casts(void* r) { return InLeafSystem(r) && VCall<int>(r, rCastType) != 0 && VCall<bool>(r, rShouldDraw); }

// arms / gun attachments: parent is the viewmodel, they never leave first person
bool IsViewmodelPart(void* ent)
{
    void* net = VCall<void*>(ent, 4);   // IClientUnknown::GetClientNetworkable
    ClientClass* c = net ? VCall<ClientClass*>(net, 2) : nullptr;
    __try { return c && c->m_pNetworkName && (strstr(c->m_pNetworkName, "VM") || strstr(c->m_pNetworkName, "ViewModel")); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return true; }
}

bool Cloaked(void* ent)
{
    if (g_offPlayerCond <= 0) return false;
    __try { return (*reinterpret_cast<const int*>(reinterpret_cast<uintptr_t>(ent) + g_offPlayerCond) & (1 << 4)) != 0; }   // TF_COND_STEALTHED
    __except (EXCEPTION_EXECUTE_HANDLER) { return true; }
}

struct Caster { int ent; void* part[k_maxParts]; int parts; V mins, maxs; float score, fade, foot[4]; bool near_; };   // foot = screen rect of the shade around it, near_ = that is in view

void AddParts(Caster& c, void* r, int depth)
{
    if (c.parts >= k_maxParts) return;
    V lo, hi;
    VCall<void>(r, rBoundsWorld, &lo, &hi);
    const V e = hi - lo;
    const bool sane = std::isfinite(Dot(lo, lo) + Dot(hi, hi)) && e.x >= 0.f && e.y >= 0.f && e.z >= 0.f && Len(e) > 0.f && Len(e) < 1500.f;
    if (!sane) return;
    if (!c.parts) { c.mins = lo; c.maxs = hi; }
    c.mins = { (std::min)(c.mins.x, lo.x), (std::min)(c.mins.y, lo.y), (std::min)(c.mins.z, lo.z) };
    c.maxs = { (std::max)(c.maxs.x, hi.x), (std::max)(c.maxs.y, hi.y), (std::max)(c.maxs.z, hi.z) };
    c.part[c.parts++] = r;
    if (depth >= 3) return;
    int guard = 0;
    for (void* k = VCall<void*>(r, rFirstChild); k && guard < 64; k = VCall<void*>(k, rNextPeer), ++guard)
        if (Casts(k)) AddParts(c, k, depth + 1);
}

bool Trace(V a, V b, FxTraceHit& h, bool brushesOnly = false)
{
    const float from[3] = { a.x, a.y, a.z }, to[3] = { b.x, b.y, b.z };
    return Dof_TraceWorld(from, to, 0x1 | 0x80 | 0x4000, brushesOnly, &h);   // MASK_OPAQUE, brushes + static props
}

float SeesSun(V p, V dir)
{
    FxTraceHit h{};
    if (!Trace(p, p - dir * 16384.f, h) || h.startsolid) return 0.f;
    return h.fraction >= 1.f || (h.surfFlags & 0x4) ? 1.f : 0.f;   // SURF_SKY
}

// Sun reaching a caster, eased so doorways fade instead of pop.
float s_lit[2049], s_litWant[2049];
int   s_litFrame[2049];
int   s_frameNo = 0;
float s_ease = 1.f;

float Lit(int i, V mid, V up, V dir)
{
    const bool known = s_litFrame[i] == s_frameNo - 1;
    if (!known || (s_frameNo + i) % 4 == 0)   // long rays: every 4th frame each, the easing hides it
        s_litWant[i] = (SeesSun(mid, dir) + SeesSun(mid + up, dir) + SeesSun(mid - up, dir)) / 3.f;
    s_lit[i] = known ? s_lit[i] + (s_litWant[i] - s_lit[i]) * s_ease : s_litWant[i];
    s_litFrame[i] = s_frameNo;
    return s_lit[i];
}

// ---- the map's lamps at a spot. Slot 0 = the eye, else the caster's entity index.
// Which lamps, and which of them a wall hides, is looked up every 8th frame per slot; the mix follows the spot every
// frame and is eased, so a lamp going behind a pillar turns the shadow instead of snapping it.
int s_eyeFrame = -2;   // EyeSun's frame
struct LampState { Lamp now; LampPick pick; float seen[k_lampPick]; int frame; };
LampState s_lamp[2049];
float s_dt = 0.f;

// How deep a caster's shadow reaches, eased: the rays that find the ground jump between a ledge and the floor under
// it from one frame to the next, and the far half of the shadow blinked with them.
float s_cap[2][2049];         // [0] its sun shadow, [1] its lamp shadow
int   s_capFrame[2][2049];

void LampReset()
{
    for (LampState& s : s_lamp) s.frame = -2;
    for (auto& kind : s_capFrame) for (int& fr : kind) fr = -2;
    s_eyeFrame = -2;   // a new level: what the eye knew of the old one does not ease in
}

// Full shadow from a quarter of what a lamp gives 100 u off (sunshadow_math.h: 1..2.5), less below
float LampAmount(float power) { return (std::min)(power / 0.5f, 1.f); }

const Lamp& LampAt(int i, V p)
{
    LampState& s = s_lamp[i];
    const bool known = s.frame == s_frameNo - 1;
    if (!known || (s_frameNo + i) % 8 == 0) {
        PickLamps(s_lights, p, s.pick);
        for (int k = 0; k < s.pick.n; ++k) {
            // brushes only: the lamp's own fixture is a prop around its origin. Stopping within 24 u of it = seen.
            const V at = s_lights[s.pick.idx[k]].pos;
            FxTraceHit h{};
            s.seen[k] = Trace(p, at, h, true) && !h.startsolid && (1.f - h.fraction) * Len(at - p) < 24.f ? 1.f : 0.f;
        }
    }
    const Lamp want = MixLamps(s_lights, s.pick, s.seen, p);
    const float k = known ? 1.f - std::exp(-6.f * s_dt) : 1.f;
    s.now.mean  = s.now.mean + (want.mean - s.now.mean) * k;
    s.now.color = s.now.color + (want.color - s.now.color) * k;
    s.now.power += (want.power - s.now.power) * k;
    s.now.soft  += (want.soft - s.now.soft) * k;
    s.frame = s_frameNo;
    return s.now;
}

// ---- sun reach grid (sunshadow_math.h): main thread traces and eases it, each frame's slot carries a copy for
// the render thread, so a queued frame draws with exactly the grid it was made with.
uint8_t  s_volRaw[k_volCells], s_volWant[k_volCells], s_volShown[k_volCells], s_volSnap[k_ring][k_volCells];
uint32_t s_volKey[k_volCells];
int      s_volAt[3] = { INT_MIN, 0, 0 }, s_volCursor = 0, s_volVer = 0, s_volFallback = -1;
bool     s_volFresh = true, s_volMoving = true, s_volAll = true;   // all = every cell's shown value is to be worked out again
int      s_volBurst = 2048;      // rays for the fresh frame
V        s_volSun;
std::vector<int> s_volTouched;   // texels that got their answer this frame

// fresh = a new place: its nearest cells are traced at once and shown without the fade. 2048 rays at a level's start
// (lost in the load), 512 on a respawn: that one is a frame in the middle of play, and every death has one.
void VolReset(bool fresh = true, int burst = 512)
{
    s_volBurst = burst;
    memset(s_volKey, 0xFF, sizeof(s_volKey));
    memset(s_volRaw, k_volNone, sizeof(s_volRaw));
    s_volAt[0] = INT_MIN;
    s_volFresh = fresh;
    s_volMoving = s_volAll = true;
}

void VolTick(const Cam& cam, V sun, float outdoor, Frame& f, int slot)
{
    // sun moved by hand: no burst, or dragging the slider would trace thousands of rays a frame
    if (Dot(sun, s_volSun) < 0.99995f) { VolReset(s_volAt[0] == INT_MIN && s_volFresh, s_volBurst); s_volSun = sun; }
    const int at[3] = { VolCell(cam.org.x), VolCell(cam.org.y), VolCell(cam.org.z) };
    if (memcmp(at, s_volAt, sizeof(at))) {
        const bool jumped = s_volAt[0] != INT_MIN && (std::abs(at[0] - s_volAt[0]) > 4 || std::abs(at[1] - s_volAt[1]) > 4 || std::abs(at[2] - s_volAt[2]) > 4);
        if (jumped) VolReset();   // respawn, teleport: the old place's cells would sit in view until re-traced
        memcpy(s_volAt, at, sizeof(at));
        s_volCursor = 0;
        // cells that left the block: their texels stand for new ones now
        for (int t = 0; !jumped && t < k_volCells; ++t) {
            if (s_volKey[t] == k_volEmpty) continue;
            const int ix = VolCellOf(t % k_volXY, at[0], k_volXY), iy = VolCellOf(t / k_volXY % k_volXY, at[1], k_volXY), iz = VolCellOf(t / (k_volXY * k_volXY), at[2], k_volZ);
            if (s_volKey[t] != VolKey(ix, iy, iz)) { s_volKey[t] = k_volEmpty; s_volRaw[t] = k_volNone; s_volAll = true; }
        }
    }

    // Nearest first, by a budget of rays. Walking brings in ~40 cells a frame; a new place gets the cells around the
    // eye at once (a few ms, once) and the rest over the next second or two. Until then a cell reads as the eye's own
    // place does (fallback below), which is right for most of them.
    // One ray says "sun". "No sun" takes three more from other spots of the cell and then is a share: a beam or a
    // wire overhead blocks one ray of four, and a whole 64 u cell without sun under it was a hole in every shadow there.
    static const std::vector<VolOff> order = VolOrder();
    static const V k_more[3] = { { 20.f, 12.f, 8.f }, { -12.f, 20.f, -8.f }, { -20.f, -12.f, 16.f } };
    const int budget = s_volFresh ? s_volBurst : 160;
    int traced = 0;
    s_volTouched.clear();
    for (; s_volCursor < k_volCells && traced < budget; ++s_volCursor) {
        const VolOff o = order[s_volCursor];
        const int ix = at[0] + o.x, iy = at[1] + o.y, iz = at[2] + o.z, t = VolTexel(ix, iy, iz);
        const uint32_t key = VolKey(ix, iy, iz);
        if (s_volKey[t] == key) continue;
        s_volKey[t] = key;
        s_volTouched.push_back(t);
        const V mid = { ((float)ix + 0.5f) * k_volCell, ((float)iy + 0.5f) * k_volCell, ((float)iz + 0.5f) * k_volCell };
        // brushes only: cheaper than asking every prop on the way, and rooms are brushes
        const auto ray = [&](V from, bool& lit) {
            FxTraceHit h{};
            ++traced;
            if (!Trace(from, from - sun * 16384.f, h, true) || h.startsolid) return false;
            lit = h.fraction >= 1.f || (h.surfFlags & 0x4);   // SURF_SKY
            return true;
        };
        bool lit = false;
        if (!ray(mid, lit)) { s_volRaw[t] = k_volNone; continue; }   // inside a wall
        int rays = 1, hits = lit;
        for (int k = 0; !lit && k < 3; ++k) { bool l = false; if (ray(mid + k_more[k], l)) { ++rays; hits += l; } }
        s_volRaw[t] = (uint8_t)(255 * hits / rays);
        if (s_volRaw[t] == k_volNone) s_volRaw[t] = k_volNone - 1;   // 2 of 4: not the "no answer" value
    }

    // What each cell should show (a cell with no answer borrows from the ones next to it, or from the eye's place).
    // Worked out again only where an answer came in, so a settled grid costs nothing.
    const int fallback = (int)(std::clamp(outdoor, 0.f, 1.f) * 15.f + 0.5f) * 17;   // 16 steps: the eye's own value creeps, every step is a full pass
    if (fallback != s_volFallback) { s_volFallback = fallback; s_volAll = true; }
    if (s_volAll) {
        for (int t = 0; t < k_volCells; ++t) s_volWant[t] = VolShow(s_volRaw, t, (uint8_t)fallback);
    } else {
        for (const int t : s_volTouched) {
            const int x = t % k_volXY, y = t / k_volXY % k_volXY, z = t / (k_volXY * k_volXY);
            const int near_[7] = { t, VolTexel(x - 1, y, z), VolTexel(x + 1, y, z), VolTexel(x, y - 1, z), VolTexel(x, y + 1, z), VolTexel(x, y, z - 1), VolTexel(x, y, z + 1) };
            for (const int k : near_) s_volWant[k] = VolShow(s_volRaw, k, (uint8_t)fallback);
        }
    }
    // What the passes see follows over a quarter second: a cell that gets its answer late fades to it.
    if (s_volAll || !s_volTouched.empty() || s_volMoving) {
        const int step = s_volFresh ? 255 : (std::max)((int)(255.f * 4.f * s_dt), 1);
        bool changed = false, left = false;
        for (int t = 0; t < k_volCells; ++t) {
            const int d = (int)s_volWant[t] - (int)s_volShown[t];
            if (!d) continue;
            s_volShown[t] = (uint8_t)((int)s_volShown[t] + std::clamp(d, -step, step));
            changed = true;
            left |= s_volShown[t] != s_volWant[t];
        }
        s_volMoving = left;
        s_volVer += changed;
    }
    s_volAll = s_volFresh = false;
    memcpy(s_volSnap[slot], s_volShown, sizeof(s_volShown));
    f.volVer = s_volVer;
    VolRows(cam.org, cam.right, cam.up, cam.fwd, f.vol);
}

// ---- world shape (sunshadow_math.h): the map's brushes as a distance field in a block around the eye.
// Main thread: reads the level's lumps as they lie in the file, hands blocks out, takes them back. Worker: unpacks,
// reads the brushes, bakes (25 ms on a median map, 63 on the worst of 249). Two buffers: frames in flight read the
// published one, a bake writes the other, and none starts until every frame made before the last swap has drawn.
uint8_t s_sdfBuf[2][k_sdfCells];
std::mutex s_sdfLock;                                   // the next three
std::shared_ptr<const Solids> s_solids;
int s_solidsLevel = -1;
struct SdfDone { bool fresh = false; int buf = 0, level = 0, org[3] = {}; } s_sdfDone;
std::atomic<bool> s_sdfBusy{ false };                   // a bake is out
int s_sdfLevel = 0;                                     // main thread: counts levels. A worker's answer for an older one is dropped.
int s_sdfPub = -1, s_sdfOrg[3] = {}, s_sdfVer = 0, s_sdfPubFrame = 0, s_sdfLogged = -1;   // main thread: the block the passes read
bool s_sdfWant = false;                                 // main thread: this level's lumps are still to be read

// another level: what was baked is of the old one
void SdfReset()
{
    ++s_sdfLevel;
    if (s_sdfPub >= 0) s_sdfPubFrame = s_frameNo;   // frames of the old level still in flight read its buffer: no bake into it before they have drawn
    s_sdfPub = -1;
    s_sdfWant = true;
    std::lock_guard<std::mutex> g(s_sdfLock);
    s_solids.reset(); s_solidsLevel = -1;
}

// Main thread, once a level, on the first frame the workers are up (a job handed to a pool that is not running is
// dropped without a word, and this level would never get its shape).
void SdfLoad(const char* level)
{
    int missing = -1;
    const auto raw = MapLumps_Read(level, missing);
    if (!raw) {
        if (missing >= 0) DebugLog("^FX: sun shadows -- lump %d not readable: no world shape, rays end at the frame's rim", missing);
        return;
    }
    Jobs::Submit([raw, lv = s_sdfLevel] {
        auto s = std::make_shared<Solids>();
        try {
            SolidLumps l;
            MapLumps_Unpack(*raw, l, nullptr);
            if (!ParseSolids(l, *s)) s->brushes.clear();    // empty = not understood: the main thread says so
        } catch (...) { s->brushes.clear(); }               // out of memory: the same
        std::lock_guard<std::mutex> g(s_sdfLock);
        if (lv < s_solidsLevel) return;                     // a newer level's answer is in already (two workers, any order)
        s_solids = std::move(s);
        s_solidsLevel = lv;
    });
}

void SdfTick(const Cam& cam, Frame& f)
{
    if (Jobs::WorkerCount() <= 0) return;
    if (s_sdfWant) { s_sdfWant = false; SdfLoad(s_level.c_str()); }
    std::shared_ptr<const Solids> solids;
    {
        std::lock_guard<std::mutex> g(s_sdfLock);
        if (s_sdfDone.fresh) {
            s_sdfDone.fresh = false;
            if (s_sdfDone.level == s_sdfLevel) {
                s_sdfPub = s_sdfDone.buf; memcpy(s_sdfOrg, s_sdfDone.org, sizeof(s_sdfOrg));
                ++s_sdfVer; s_sdfPubFrame = s_frameNo;
            }
        }
        if (s_solidsLevel == s_sdfLevel) solids = s_solids;
    }
    if (solids && s_sdfLogged != s_sdfLevel) {
        s_sdfLogged = s_sdfLevel;
        DebugLog("^FX: sun shadows -- world shape: %zu brushes + %d terrain slabs (%d odd ones left out)%s", solids->brushes.size() - solids->terrain, solids->terrain, solids->skipped,
                 solids->brushes.empty() ? ", none usable: rays end at the frame's rim" : "");
    }
    if (s_sdfPub >= 0) {
        f.sdfOn = true; f.sdfBuf = s_sdfPub; f.sdfVer = s_sdfVer;
        SdfRows(cam.org, cam.right, cam.up, cam.fwd, s_sdfOrg, f.sdf);
    }
    if (!solids || solids->brushes.empty() || s_sdfBusy) return;
    // A new block once the eye is a quarter of the way from the middle of this one to its side (256 u, 128 up / down)
    int org[3];
    SdfOrigin(cam.org, org);
    const bool moved = s_sdfPub < 0 || std::abs(org[0] - s_sdfOrg[0]) > 16 || std::abs(org[1] - s_sdfOrg[1]) > 16 || std::abs(org[2] - s_sdfOrg[2]) > 8;
    if (!moved || s_frameNo - s_sdfPubFrame <= k_ring + 2) return;
    s_sdfBusy = true;
    Jobs::Submit([solids, buf = s_sdfPub == 0 ? 1 : 0, lv = s_sdfLevel, o0 = org[0], o1 = org[1], o2 = org[2]] {
        struct Free { ~Free() { s_sdfBusy = false; } } free_;   // whatever happens: or no block is ever baked again
        const int o[3] = { o0, o1, o2 };
        BakeSdf(*solids, o, s_sdfBuf[buf]);
        std::lock_guard<std::mutex> g(s_sdfLock);
        s_sdfDone = { true, buf, lv, { o0, o1, o2 } };
    });
}

// Sun at the gun. One ray from the eye blinked the gun every time a beam or wire passed overhead. Eight rays, spread
// over the sun's disc and along the gun: a thin thing dims it by the share of the disc it covers, a wall's edge
// fades in over the gun's length, and the easing rounds off the steps of eight.
float s_eyeSun = 1.f, s_outdoor = 1.f, s_outRay[4] = { 1.f, 1.f, 1.f, 1.f };

void EyeSun(const Cam& cam, V dir, float dt, bool wantGun, float& gun, float& outdoor)
{
    static const float k_disc[8][2] = { { 0.f, 0.f }, { 0.62f, 0.f }, { -0.31f, 0.54f }, { -0.31f, -0.54f },
                                        { 0.5f, 0.87f }, { -1.f, 0.f }, { 0.5f, -0.87f }, { 0.f, 0.3f } };
    const V sx = Norm(Cross(dir, std::fabs(dir.z) > 0.99f ? V{ 1.f, 0.f, 0.f } : V{ 0.f, 0.f, 1.f })), sy = Cross(sx, dir);
    const float disc = (std::max)(SoftTan(), 0.02f);
    float lit = wantGun ? 0.f : 8.f;   // viewmodel off: nobody reads it, save the rays
    for (int i = 0; wantGun && i < 8; ++i) {
        const V from = cam.org + cam.fwd * (4.f + 3.f * (float)i) - cam.up * 4.f + cam.right * 3.f;
        lit += SeesSun(from, Norm(dir + sx * (k_disc[i][0] * disc) + sy * (k_disc[i][1] * disc)));
    }
    lit /= 8.f;

    // The world's highlights only need "is this an outdoor place": four spots around the eye, one traced a frame,
    // followed slowly. Whatever crosses one ray moves the picture by a fraction of a percent.
    const bool known = s_eyeFrame == s_frameNo - 1;
    static const float k_at[4][2] = { { 72.f, 0.f }, { 0.f, 72.f }, { -72.f, 0.f }, { 0.f, -72.f } };
    for (int i = 0; i < 4; ++i)
        if (!known || (s_frameNo & 3) == i) {
            FxTraceHit h{};
            const V to = cam.org + V{ k_at[i][0], k_at[i][1], 8.f };
            const bool blocked = Trace(cam.org, to, h) && (h.startsolid || h.fraction < 1.f);   // behind a wall: look from the eye
            s_outRay[i] = SeesSun(blocked ? cam.org : to, dir);
        }
    const float out = (s_outRay[0] + s_outRay[1] + s_outRay[2] + s_outRay[3]) * 0.25f;
    s_eyeSun  = known ? s_eyeSun + (lit - s_eyeSun) * (1.f - std::exp(-8.f * dt)) : lit;
    s_outdoor = known ? s_outdoor + (out - s_outdoor) * (1.f - std::exp(-1.2f * dt)) : out;
    s_eyeFrame = s_frameNo;
    gun = s_eyeSun; outdoor = s_outdoor;
}

// Where the shadow lands: tile depth of the furthest first hit. Past it = under the floor.
// The sun the GAME lights the gun with: the map's own, through the map's own gaps. Ours unless the sun was moved by hand.
float s_eyeSunMap = 1.f;
float EyeSunMap(const Cam& cam, float ours, float dt, bool wantGun)
{
    if (!g_rtsSunManual || !wantGun || Dot(SunDir(-std::clamp(g_rtsSunPitch, 5.f, 90.f), g_rtsSunYaw), s_mapSun) > 0.9998f) return s_eyeSunMap = ours;   // set by hand to where the map has it: the same sun, one measure
    const V from = cam.org + cam.fwd * 8.f - cam.up * 4.f;
    const float lit = (SeesSun(from, s_mapSun) + SeesSun(from + cam.fwd * 12.f, s_mapSun)) * 0.5f;
    return s_eyeSunMap += (lit - s_eyeSunMap) * (1.f - std::exp(-8.f * dt));
}

float GroundDepth(const Tile& t, const Caster& c, float reach)
{
    const V mid = (c.mins + c.maxs) * 0.5f, e = (c.maxs - c.mins) * 0.35f;
    const V from[5] = { mid, mid + V{ e.x, e.y, e.z }, mid + V{ -e.x, e.y, e.z }, mid + V{ e.x, -e.y, e.z }, mid + V{ -e.x, -e.y, e.z } };
    float deepest = 0.f;
    for (const V& p : from) {
        FxTraceHit h{};
        if (Trace(p, p + t.dir * reach, h) && !h.startsolid && h.fraction < 1.f)
            deepest = (std::max)(deepest, Dot(V{ h.endpos[0], h.endpos[1], h.endpos[2] } - t.eye, t.dir));
    }
    return deepest;
}

std::vector<Caster> s_found;
constexpr float k_bodyReach = 64.f;     // how far out a caster shades what stands next to it

void FindCasters(const Cam& cam, V dir, float zNear)
{
    s_found.clear();
    const int players = std::clamp(VCall<int>(g_engine, 21), 1, 100);   // GetMaxClients
    const int top = (std::min)(GetHighestEntityIndex(), 2048);
    const float maxDist = std::clamp(g_rtsDistance, 100.f, 8000.f), reach = std::clamp(g_rtsLength, 32.f, 4096.f);
    for (int i = 1; i <= top; ++i) {
        void* ent = GetClientEntity(i);
        void* r = ent ? VCall<void*>(ent, 5) : nullptr;   // IClientUnknown::GetClientRenderable
        if (!r || !Casts(r)) continue;
        void* parent = VCall<void*>(r, rParent);
        if (parent && Casts(parent)) continue;            // drawn with its parent
        if (parent && IsViewmodelPart(ent)) continue;
        if (i <= players && Cloaked(ent)) continue;

        Caster c{};
        c.ent = i;
        AddParts(c, r, 0);
        if (!c.parts) continue;
        const float radius = Len(c.maxs - c.mins) * 0.5f, dist = Len((c.mins + c.maxs) * 0.5f - cam.org);
        if (radius < 3.f || dist - radius > maxDist) continue;
        const Tile t = FrameCaster(c.mins, c.maxs, dir, 4.f);
        float rc[4];
        const bool gun = g_rtsGun && CoversPoint(t, cam.org, t.range + reach, 32.f);
        // the shade at its foot is in view longer than the caster itself, or its sun shadow
        const V grow{ k_bodyReach, k_bodyReach, k_bodyReach };
        const Tile around = FrameCaster(c.mins - grow, c.maxs + grow, V{ 0.f, 0.f, -1.f }, 0.f);
        c.near_ = ShadowRect(around, cam, around.range, zNear, c.foot);
        if (!gun && !c.near_ && !ShadowRect(t, cam, t.range + reach, zNear, rc)) continue;
        c.score = radius / (std::max)(dist, 16.f);
        s_found.push_back(c);
    }
    const size_t keep = (size_t)std::clamp(g_rtsMaxCasters, 1, k_maxCasters);
    std::sort(s_found.begin(), s_found.end(), [](const Caster& a, const Caster& b) { return a.score > b.score; });
    // the last ones in fade out before they drop off the list: at the limit a shadow used to pop on and off
    const float cut = s_found.size() > keep ? s_found[keep].score : 0.f;
    if (s_found.size() > keep) s_found.resize(keep);
    for (Caster& c : s_found) c.fade = RankFade(c.score, cut);
}

constexpr float k_indoorSoft = 0.25f;   // tan of the half angle: a big dim sky


void ToView(const Cam& cam, V dir, float* out) { out[0] = -Dot(dir, cam.right); out[1] = -Dot(dir, cam.up); out[2] = -Dot(dir, cam.fwd); }

// IMatRenderContext slots, check_vtables.py pins them on the direct and the queued context
enum { cMatrixMode = 20, cPush = 21, cPop = 22, cLoad = 24, cViewport = 38, cGetViewport = 39 };
enum { mView = 0, mProjection = 1, mModel = 10 };   // MaterialMatrixMode_t

void DrawTiles(int slot, Frame& f, const Cam& cam, V sun, float zNear, int viewW, int viewH)
{
    const float indoorK = std::clamp(g_rtsIndoor, 0.f, 1.f);
    f.tileSize = 256 << std::clamp(g_rtsMapSize, 0, 2);
    while (f.tileSize > 64 && f.tileSize > (std::min)(viewW, viewH)) f.tileSize /= 2;
    f.wantTiles = (std::min)(std::clamp(g_rtsMaxCasters, 1, k_maxCasters) * 2, k_maxCasters);   // a caster the sun and a lamp both reach has two
    FindCasters(cam, sun, zNear);
    for (const Caster& c : s_found) {
        if (!c.near_ || g_rtsBody <= 0.f) continue;
        auto& b = f.body[f.bodies++];
        const V foot = V{ (c.mins.x + c.maxs.x) * 0.5f, (c.mins.y + c.maxs.y) * 0.5f, c.mins.z } - cam.org;
        b.at[0] = Dot(foot, cam.right); b.at[1] = Dot(foot, cam.up); b.at[2] = Dot(foot, cam.fwd);
        // the box holds arms and gun too: a body fills about two thirds of its half width
        b.h = c.maxs.z - c.mins.z;
        b.r = std::clamp(((c.maxs.x - c.mins.x) + (c.maxs.y - c.mins.y)) * 0.25f * 0.66f, 2.f, 96.f);
        b.amount = c.fade * std::clamp(g_rtsBody, 0.f, 1.f);
        memcpy(b.rect, c.foot, sizeof(b.rect));
    }
    void* rc = s_found.empty() ? nullptr : VCall<void*>(g_matSystem, 98);   // GetRenderContext, no ref (screenfx.cpp)
    if (!rc) return;

    // the engine clamps a viewport to the frame it thinks it draws on
    const int size = f.tileSize, ready = s_ready;
    if ((ready >> 8) != size) return;        // made at the end of this frame's passes

    const float reach = std::clamp(g_rtsLength, 32.f, 4096.f);
    int vp[4] = {};
    float blend = 1.f, color[3] = { 1.f, 1.f, 1.f };
    const float one[3] = { 1.f, 1.f, 1.f };
    bool open = false, full = false;

    // Two rounds: every caster's winning shadow first, by rank, as ever. Then the other one of those that have two, from
    // the tiles that are left: a second shadow never costs a caster further down its only one.
    struct Pick { float sunS, lampS, sunF, lampF, lampSoft; V lampDir; bool indoor; } picks[k_maxCasters];
    for (int round = 0; round < 2 && !full; ++round)
    for (size_t ci = 0; ci < s_found.size() && !full; ++ci) {
        const Caster& c = s_found[ci];
        Pick& pk = picks[ci];
        if (!round) {
        const V mid = (c.mins + c.maxs) * 0.5f, up = { 0.f, 0.f, (c.maxs.z - c.mins.z) * 0.4f };
        const float lit = Lit(c.ent, mid, up, sun);
        // Whose light is stronger on this caster: the sun's or the lamps'. One shadow, from the winner; it fades out
        // before the other fades in. No lamp data: a weak wide shadow from overhead keeps feet on the floor.
        float share = lit, focus = 1.f, lampSoft = k_indoorSoft;
        V lampDir = { 0.f, 0.f, -1.f };
        if (!s_lights.empty()) {
            const Lamp& l = LampAt(c.ent, mid);
            const float sunE = s_sunPower * lit;
            share = sunE + l.power > 1e-6f ? sunE / (sunE + l.power) : 0.f;
            focus = Len(l.mean);
            if (focus > 1e-3f) lampDir = l.mean * (1.f / focus);
            lampSoft = k_indoorSoft + (l.soft - k_indoorSoft) * (std::min)(focus, 1.f);   // lamps all around: wide and faint
            // and by how much light there is at all: one lamp far off is "one clear direction" too, and its shadow
            // came out as black as one right under a lamp
            focus = (std::min)(focus * 1.25f, 1.f) * LampAmount(l.power);
        }
        const bool  indoor = share < 0.5f;
        // The screen passes: one shadow, the winner's. A world lit by maplight.cpp weighs every shadow per pixel by the
        // light that really lands there (the sun's only in the sun, the lamps' only of the lamps' share), so there both
        // are thrown in full wherever their light reaches the caster at all: half in a doorway = a sun shadow on the
        // sunlit floor outside and a lamp shadow on the floor inside.
        const bool  both = f.map.white && !f.overcast && !s_lights.empty();
        const float sunS  = indoor ? 0.f : (share - 0.5f) * 2.f * (f.overcast ? indoorK : 1.f) * c.fade;
        const float lampS = indoor ? (0.5f - share) * 2.f * indoorK * focus * c.fade : 0.f;
        const float sunF  = both ? (std::min)(lit * 3.f, 1.f) * c.fade : sunS;
        const float lampF = both ? indoorK * focus * c.fade : lampS;
        pk = { sunS, lampS, sunF, lampF, lampSoft, lampDir, indoor };
        }
        const bool  lamp = pk.indoor == !round;                        // first round the winner's, second the other's
        const float strength = lamp ? pk.lampS : pk.sunS, mapStrength = lamp ? pk.lampF : pk.sunF;
        if ((std::max)(strength, f.map.white ? mapStrength : 0.f) < 0.02f) continue;
        if (f.count >= (ready & 0xff)) { full = true; break; }
        const V     dir  = lamp ? pk.lampDir : sun;
        const float soft = lamp ? pk.lampSoft : f.overcast ? k_indoorSoft : SoftTan();

        Tile t = FrameCaster(c.mins, c.maxs, dir, 4.f);
        float ground = GroundDepth(t, c, t.range + (lamp ? (std::min)(reach, 200.f) : reach));
        if (ground <= 0.f) continue;
        if (s_capFrame[lamp][c.ent] == s_frameNo - 1) ground = s_cap[lamp][c.ent] + (ground - s_cap[lamp][c.ent]) * s_ease;
        s_cap[lamp][c.ent] = ground; s_capFrame[lamp][c.ent] = s_frameNo;

        const float cap = ground + 24.f;
        t = FrameCaster(c.mins, c.maxs, dir, 4.f + (std::min)(soft * cap, t.half * 0.6f));   // room for the penumbra
        CasterDraw& d = f.c[f.count];
        d.onGun    = strength >= 0.02f && g_rtsGun && CoversPoint(t, cam.org, cap, 32.f);
        d.onScreen = ShadowRect(t, cam, cap, zNear, d.rect);
        if (!d.onGun && !d.onScreen) continue;
        TileRows(t, cam, size, d.rows);
        ToView(cam, dir, d.light); d.light[3] = soft;
        d.kind = lamp ? (s_lights.empty() ? 2 : 0) : f.overcast ? 2 : 1;
        d.range = t.range; d.cap = cap; d.strength = strength; d.full = mapStrength; d.uvPerUnit = 0.5f / t.half; d.sun = d.kind == 1;
        d.bias = 0.4f + 3.f * t.half / (float)size;                    // 1.5 texels + rounding
        d.feet = c.mins.z + 3.f - cam.org.z;                           // the ground it stands on is not the caster

        ScreenFx_FlushRenderContext();                                 // buffered draws belong to the target before this one
        if (!Exec(slot, OpTile, f.count, size)) { full = true; break; }
        if (!open) {
            open = true;
            VCall<void>(rc, cGetViewport, &vp[0], &vp[1], &vp[2], &vp[3]);
            VCall<void>(rc, cMatrixMode, (int)mProjection); VCall<void>(rc, cPush);
            VCall<void>(rc, cMatrixMode, (int)mView);       VCall<void>(rc, cPush);
            if (g_renderView) { blend = VCall<float>(g_renderView, 5); VCall<void>(g_renderView, 7, &color[0]); }
        }
        float view[4][4], proj[4][4];
        ViewMatrix(t, view); OrthoMatrix(t, proj);
        VCall<void>(rc, cViewport, 0, 0, size, size);
        VCall<void>(rc, cMatrixMode, (int)mProjection); VCall<void>(rc, cLoad, (const void*)proj);
        VCall<void>(rc, cMatrixMode, (int)mView);       VCall<void>(rc, cLoad, (const void*)view);
        VCall<void>(rc, cMatrixMode, (int)mModel);                     // what a model draw starts from

        g_sunShadowPass = true;
        for (int i = 0; i < c.parts; ++i) {
            if (g_renderView) { VCall<void>(g_renderView, 4, 1.f); VCall<void>(g_renderView, 6, &one[0]); }
            VCall<int>(c.part[i], rDrawModel, 1);                      // STUDIO_RENDER
        }
        g_sunShadowPass = false;
        ++f.count;
    }
    if (!open) return;

    ScreenFx_FlushRenderContext();
    VCall<void>(rc, cMatrixMode, (int)mProjection); VCall<void>(rc, cPop);
    VCall<void>(rc, cMatrixMode, (int)mView);       VCall<void>(rc, cPop);
    VCall<void>(rc, cMatrixMode, (int)mModel);
    VCall<void>(rc, cViewport, vp[0], vp[1], vp[2], vp[3]);
    if (g_renderView) { VCall<void>(g_renderView, 4, blend); VCall<void>(g_renderView, 6, (const float*)&color[0]); }
}

// Faded out by distance = its draw does nothing; the sun does not care how far off the eye is
unsigned char PropAlpha(void* r, int set)
{
    __try {
        unsigned char* a = reinterpret_cast<unsigned char*>(r) + 0x34;   // CStaticProp renderable, check_vtables.py
        const unsigned char was = *a;
        if (set >= 0) *a = (unsigned char)set;
        return was;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// The map's props into its sun depth map, some each frame until all are in (maplight.cpp)
void DrawSunProps(int slot)
{
    void* props[48];
    MapSunView v{};
    const int n = MapLight_NextProps(props, 48, v);
    void* rc = n ? VCall<void*>(g_matSystem, 98) : nullptr;
    if (!rc || !g_renderView) return;
    float view[4][4], proj[4][4], color[3] = { 1.f, 1.f, 1.f };
    const float one[3] = { 1.f, 1.f, 1.f };
    ViewMatrix(v.tile, view); OrthoMatrix(v.tile, proj);
    ScreenFx_FlushRenderContext();
    const float blend = VCall<float>(g_renderView, 5);
    VCall<void>(g_renderView, 7, &color[0]);
    VCall<void>(rc, cMatrixMode, (int)mProjection); VCall<void>(rc, cPush); VCall<void>(rc, cLoad, (const void*)proj);
    VCall<void>(rc, cMatrixMode, (int)mView);       VCall<void>(rc, cPush); VCall<void>(rc, cLoad, (const void*)view);
    VCall<void>(rc, cMatrixMode, (int)mModel);
    if (Exec(slot, OpPropsBegin, 0, 0)) {
        g_sunShadowPass = true;
        for (int i = 0; i < n; ++i) {
            VCall<void>(g_renderView, 4, 1.f); VCall<void>(g_renderView, 6, &one[0]);
            const unsigned char was = PropAlpha(props[i], 255);
            VCall<int>(props[i], rDrawModel, 1);
            PropAlpha(props[i], was);
        }
        g_sunShadowPass = false;
        ScreenFx_FlushRenderContext();
        Exec(slot, OpPropsEnd, 0, 0);
    }
    VCall<void>(rc, cMatrixMode, (int)mProjection); VCall<void>(rc, cPop);
    VCall<void>(rc, cMatrixMode, (int)mView);       VCall<void>(rc, cPop);
    VCall<void>(rc, cMatrixMode, (int)mModel);
    VCall<void>(g_renderView, 4, blend); VCall<void>(g_renderView, 6, (const float*)&color[0]);
}

}   // namespace

// ---- things in the game's own light: their second draw (visuals.cpp) happens while the engine draws the frame's solid
// things, BEFORE that frame is put together here. So these functors have a store of their own, by the frame to come.
namespace {
constexpr int k_thingFns = 1024;       // two a batch of props, two a model part
TileFn s_thingFn[k_ring][k_thingFns];
int  s_thingFns = 0, s_thingFnFrame = -1;
bool s_thingOpen = false;
bool ExecThing(int op, int frameNo)
{
    TileFn& f = s_thingFn[frameNo % k_ring][s_thingFns];
    f = { s_fnVt, 0, 0, op, frameNo, 0 };
    if (!ScreenFx_QueueFunctor(&f)) {
        if (GetCurrentThreadId() != ScreenFx_PresentTid()) return false;
        RunFn(&f);
    }
    ++s_thingFns;
    return true;
}
}

bool SunShadow_ThingLightBegin()
{
    if (!g_rtsEnable || !g_rtsMapLight || g_eject || s_thingOpen || !MapLight_ThingsOpen()) return false;
    const int no = s_frameNo + 1;      // the frame these draws belong to gets its number when the solid part is over
    if (s_thingFnFrame != no) { s_thingFnFrame = no; s_thingFns = 0; }
    if (s_thingFns + 2 > k_thingFns) return false;
    ScreenFx_FlushRenderContext();     // the real draw is buffered: it belongs to the frame, not to our target
    if (!ExecThing(OpThingsBegin, no)) return false;
    s_thingOpen = true;
    return true;
}

void SunShadow_ThingLightEnd()
{
    if (!s_thingOpen) return;
    s_thingOpen = false;
    ScreenFx_FlushRenderContext();
    ExecThing(OpThingsEnd, s_thingFnFrame);
}

bool SunShadow_GunNormalsBegin()
{
    if (!g_rtsEnable || !g_rtsGun || !g_rtsLight || !g_rtsGunTrue || g_eject || !s_gunNrmOk || s_gunOpen || s_gunFns + 2 > k_gunParts * 2) return false;
    ScreenFx_FlushRenderContext();   // the real draw is buffered: it belongs to the frame, not to our target
    if (!ExecGun(OpGunBegin)) return false;
    s_gunOpen = true;
    return true;
}

void SunShadow_GunNormalsEnd()
{
    if (!s_gunOpen) return;
    s_gunOpen = false;
    ScreenFx_FlushRenderContext();
    ExecGun(OpGunEnd);
}

void SunShadow_NormalCube(float cube[6][3]) { NormalCube(cube); }

static bool s_early = false;           // this frame's half ran at the opaque moment already
void SunShadow_Frame(const float origin[3], const float angles[3], float fov, float fovVm, float aspect, float zNear, float zFar, int w, int h, bool opaque)
{
    if (!opaque && s_early) {              // the post slot of a frame whose world is lit: only what may take its time is left
        s_early = false;
        if (s_last >= 0 && s_frames[s_last].map.on && ScreenFx_DepthLive()) DrawSunProps(s_last);
        return;
    }
    s_early = false;
    // (a frame whose world is white already gets its light, whatever was switched off since)
    if (!MapLight_White() && (!g_rtsEnable || g_eject)) return;
    LoadSun();
    ++s_frameNo;
    static double s_clock = 0.0;
    const double now = AnimTime();
    const float dt = (float)std::clamp(now - s_clock, 0.0, 0.25);
    s_ease = 1.f - std::exp(-10.f * dt);
    s_dt = dt;
    s_clock = now;

    float a[3][3];
    fbm::AngleVectors(angles, a[0], a[1], a[2]);
    Cam cam;
    cam.org   = { origin[0], origin[1], origin[2] };
    cam.fwd   = { a[0][0], a[0][1], a[0][2] };
    cam.right = { a[1][0], a[1][1], a[1][2] };
    cam.up    = { a[2][0], a[2][1], a[2][2] };
    cam.tanX  = HalfTan(fov, 1.f, 170.f);
    cam.tanY  = cam.tanX / (std::max)(aspect, 0.01f);

    const V dir = g_rtsSunManual ? SunDir(-std::clamp(g_rtsSunPitch, 5.f, 90.f), g_rtsSunYaw) : s_mapSun;
    const int slot = s_next;
    Frame& f = s_frames[slot];
    f = {};
    f.no = s_frameNo;
    s_gunFns = 0; s_gunOpen = false;
    const V axes[3] = { cam.right, cam.up, cam.fwd };
    for (int i = 0; i < 3; ++i) { f.cam[i][0] = axes[i].x; f.cam[i][1] = axes[i].y; f.cam[i][2] = axes[i].z; }
    ToView(cam, dir, f.sun);
    ToView(cam, V{ 0.f, 0.f, -1.f }, f.up);
    const V sunColor = g_rtsSunWhite && g_rtsMapLight ? V{ 1.f, 1.f, 1.f } : s_mapSunColor;
    f.color[0] = sunColor.x; f.color[1] = sunColor.y; f.color[2] = sunColor.z;
    memcpy(f.shade, s_mapShade, sizeof(f.shade)); f.sunKeep = s_sunKeep; f.mapShade = g_rtsMapShade && s_mapShadeOk;   // LoadSun writes them on this thread, the render thread reads the frame's copy
    f.zNear = zNear; f.zFar = zFar;
    f.tanX = cam.tanX; f.tanXVm = fovVm > 1.f && fovVm < 179.f ? HalfTan(fovVm, 1.f, 170.f) : cam.tanX; f.aspect = aspect;
    f.overcast = s_overcast && !g_rtsSunManual;   // a sun set by hand is a sun
    float eyeSun = 1.f;
    f.outdoor = 1.f;
    EyeSun(cam, dir, dt, g_rtsGun, eyeSun, f.outdoor);
    if (f.overcast) { eyeSun *= 0.5f; f.outdoor = 0.f; }   // sky light: half a key light on the gun, nothing for the sun's passes
    else VolTick(cam, dir, f.outdoor, f, slot);
    if (g_rtsLight) SdfTick(cam, f);

    // The gun's key light: the sun where it reaches the eye, else the lamps around it.
    V key = dir, keyColor = sunColor;
    f.keyAmt = eyeSun;
    if (g_rtsGun && !s_lights.empty()) {
        const Lamp& l = LampAt(0, cam.org + cam.fwd * 12.f - cam.up * 4.f);
        const float sunE = s_sunPower * eyeSun, focus = (std::min)(Len(l.mean), 1.f);
        const float share = sunE + l.power > 1e-6f ? sunE / (sunE + l.power) : 1.f;
        if (focus > 1e-3f) key = Norm(dir * share + l.mean * ((1.f - share) / focus));
        keyColor = sunColor * share + l.color * (1.f - share);
        f.keyAmt = eyeSun * share + focus * LampAmount(l.power) * 0.7f * (1.f - share);   // 0.7: a lamp never lights the gun like the sun does
    }
    ToView(cam, key, f.key);
    f.keyColor[0] = keyColor.x; f.keyColor[1] = keyColor.y; f.keyColor[2] = keyColor.z;

    MapLight_Frame(cam, dir, eyeSun, EyeSunMap(cam, eyeSun, dt, g_rtsGun), dt, zNear, zFar, f.map);
    f.map.frameNo = f.no;
    f.eye[0] = cam.org.x; f.eye[1] = cam.org.y; f.eye[2] = cam.org.z;
    f.fade[0] = (std::max)(g_rtsDistance, 100.f) * 1.25f * 0.7f; f.fade[1] = 1.f / (f.fade[0] / 0.7f * 0.3f);

    // depth proven live = our functors do run at this position, so tile switches will too
    if (g_rtsCasters && !s_tileFail && ScreenFx_DepthLive()) {
        DrawTiles(slot, f, cam, dir, zNear, w, h);
        f.casters = true;
    }
    if (Exec(slot, OpEnd, 0, 0)) { s_last = slot; s_next = (slot + 1) % k_ring; s_early = opaque; }
}

// Main thread, ViewDrawFade: Flip World has mirrored the world by now, the gun never is
static int s_gunRelitNo = -1;          // Frame::no whose viewmodel was drawn in its own light with our changes in it
void SunShadow_SealGun()
{
    if (s_last < 0) return;
    s_frames[s_last].mirrored = FlipWorld_Mirroring();
    s_frames[s_last].gunRelit = s_gunRelitNo == s_frames[s_last].no;
}

// Main thread, while the engine draws the viewmodel. Is there anything to change in its light this frame.
bool SunShadow_GunAdjustWanted()
{
    if (!g_rtsEnable || !g_rtsGun || !g_rtsGunRelight || !g_rtsMapLight || g_eject || s_last < 0) return false;
    const Frame& f = s_frames[s_last];
    return f.no == s_frameNo && f.map.gunDelta.any;       // this frame's world is lit by us, and not as the map has it
}

// The engine's own light for the viewmodel (ambient cube, n lights of 88 bytes, 4 at most), changed in place. Returns the
// number of lights after. known = the lights are the engine's real ones (false: the cube came first).
int SunShadow_GunAdjust(float cube[6][3], unsigned char lights[4][88], int n, int maxLights, bool known)
{
    if (s_last < 0) return n;
    const Frame& f = s_frames[s_last];
    GunDelta d = f.map.gunDelta;
    // Flip World shows the world mirrored and the gun as it is: the light must come from where the picture has it
    if (FlipWorld_Mirroring()) {
        const V right{ f.cam[0][0], f.cam[0][1], f.cam[0][2] }, a{ d.sunDir[0], d.sunDir[1], d.sunDir[2] }, m = a - right * (2.f * Dot(a, right));
        d.sunDir[0] = m.x; d.sunDir[1] = m.y; d.sunDir[2] = m.z;
    }
    EngineLight l[4] = {};
    n = std::clamp(n, 0, 4);
    memcpy(l, lights, (size_t)n * sizeof(EngineLight));
    n = AdjustGunLight(d, maxLights, cube, l, n, known);
    memcpy(lights, l, sizeof(l));
    s_gunRelitNo = f.no;
    return n;
}

bool SunShadow_HidesStock()
{
    return g_rtsEnable && g_rtsCasters && g_rtsHideStock && !g_eject && !s_tileFail && s_drawnAt &&
           (int)(GetTickCount() - s_drawnAt) < 1000;   // signed: the render thread may stamp after this clock read
}

// ==== render thread: the screen passes ======================================================
enum { psContact, psCaster, psBlur, psComposite, psNormals, psSmooth, psBounce, psBounceBlur, psLight, psNormalDown, psNormalWide, psNormalTrue, psBody, psMax };
static IDirect3DPixelShader9* s_ps[psMax] = {};
static bool s_psFailed = false, s_lightFailed = false;

struct Target { IDirect3DTexture9* tex; IDirect3DSurface9* surf; int w, h; };
constexpr int k_levels = 6;            // frame / 2 .. 64. / 16 = light level around a pixel, / 64 = the place as the gun sees it
static Target s_mask[2], s_nrm[2], s_gi[2], s_wide[2], s_copy, s_small[2][k_levels];   // small [0] world without the gun, [1] with it
static int s_w = 0, s_h = 0;
static int s_gunSlot = -1;

// ---- the gun's own normals (see sunshadow_math.h "gun normals")
static Target s_gunNrm, s_gunTrue, s_gunProbe;   // the engine's second draw (frame size) / decoded, view space (mask size) / 32 x 18 of the first, to measure
static IDirect3DSurface9 *s_gunDs = nullptr, *s_gunSys = nullptr;   // depth of that draw / the probe in system memory
static int s_gunNrmFrame = -1;                   // Frame::no whose normals s_gunNrm holds
static NormalFit s_gunFit;
static int s_gunFitAge = 0;
static struct { bool on; IDirect3DSurface9 *rt, *ds; D3DVIEWPORT9 vp; RECT sc; DWORD scOn; } s_gunKeep = {};

static void GunNrmBegin(IDirect3DDevice9* dev, int frameNo)
{
    if (s_gunKeep.on) return;
    s_gunKeep = {};
    s_gunKeep.on = true;
    if (FAILED(dev->GetRenderTarget(0, &s_gunKeep.rt))) s_gunKeep.rt = nullptr;
    if (FAILED(dev->GetDepthStencilSurface(&s_gunKeep.ds))) s_gunKeep.ds = nullptr;
    dev->GetViewport(&s_gunKeep.vp);
    dev->GetScissorRect(&s_gunKeep.sc);
    dev->GetRenderState(D3DRS_SCISSORTESTENABLE, &s_gunKeep.scOn);
    D3DSURFACE_DESC d{};
    if (s_gunKeep.rt) s_gunKeep.rt->GetDesc(&d);
    if (!s_gunNrm.surf || !s_gunDs || (int)d.Width != s_gunNrm.w || (int)d.Height != s_gunNrm.h) {
        // Nowhere to draw to (targets gone since the draw was sent, or a view of another size). The engine's draw
        // behind this functor is recorded already and must not reach the frame: nothing passes an empty scissor.
        const RECT none{ 0, 0, 0, 0 };
        dev->SetScissorRect(&none);
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
        return;
    }
    dev->SetDepthStencilSurface(nullptr);   // msaa frame depth refuses a plain target
    dev->SetRenderTarget(0, s_gunNrm.surf);
    dev->SetDepthStencilSurface(s_gunDs);
    if (s_gunNrmFrame != frameNo) {         // first part of this frame
        s_gunNrmFrame = frameNo;
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0, 1.f, 0);
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, s_gunKeep.scOn);
    }
    dev->SetViewport(&s_gunKeep.vp);        // setting a target reset both: the viewmodel's depth range lives in the viewport
    dev->SetScissorRect(&s_gunKeep.sc);
}

static void GunNrmEnd(IDirect3DDevice9* dev)
{
    if (!s_gunKeep.on) return;
    dev->SetDepthStencilSurface(nullptr);
    dev->SetRenderTarget(0, s_gunKeep.rt);
    dev->SetDepthStencilSurface(s_gunKeep.ds);
    dev->SetViewport(&s_gunKeep.vp);
    dev->SetScissorRect(&s_gunKeep.sc);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, s_gunKeep.scOn);
    if (s_gunKeep.rt) s_gunKeep.rt->Release();
    if (s_gunKeep.ds) s_gunKeep.ds->Release();
    s_gunKeep = {};
}

// Is this frame's second draw a picture of normals, and at what scale: read off a 32 x 18 copy of it, every 30th
// frame (one small read back; the scale only drifts with the map's tone mapping). No = the passes use the smooth
// depth normals as before, pixel for pixel the old picture.
static bool GunFit(IDirect3DDevice9* dev)
{
    if (s_gunRefit) { s_gunRefit = false; s_gunFitAge = 0; }
    if (s_gunFitAge++ % 30 == 0) {
        D3DLOCKED_RECT lr{};
        if (SUCCEEDED(dev->StretchRect(s_gunNrm.surf, nullptr, s_gunProbe.surf, nullptr, D3DTEXF_POINT)) &&
            SUCCEEDED(dev->GetRenderTargetData(s_gunProbe.surf, s_gunSys)) && SUCCEEDED(s_gunSys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
            uint8_t px[32 * 18 * 4];
            for (int y = 0; y < 18; ++y) memcpy(px + y * 32 * 4, (const uint8_t*)lr.pBits + (size_t)y * lr.Pitch, 32 * 4);
            s_gunSys->UnlockRect();
            const NormalFit fit = FitNormalScale(px, 32 * 18);
            static int lines = 0;
            if (fit.samples >= 24 && (fit.ok() != s_gunFit.ok() || !lines) && ++lines <= 12)
                DebugLog(fit.ok() ? "^FX: sun shadows -- gun normals: the model's own, scale %.3f, %s, off by %.3f over %d px"
                                  : "^FX: sun shadows -- gun normals: second draw not understood (best scale %.3f, %s, off by %.3f over %d px), smooth depth normals stay",
                         fit.scale, fit.gamma ? "gamma" : "linear", fit.miss, fit.samples);
            if (fit.samples >= 24) s_gunFit = fit;   // too little of the gun in view to tell: what was known stands
        }
    }
    return s_gunFit.ok();
}
static bool s_worldSmall = false;      // small [0] is from this frame
static D3DFORMAT s_fmt = D3DFMT_UNKNOWN;

// sun reach grid. TF2 x64 runs a d3d9ex device, which refuses MANAGED: DEFAULT + DYNAMIC there, gone in SunShadow_Destroy
// before a Reset like every other target here.
static IDirect3DVolumeTexture9* s_volTex = nullptr;
static int  s_volUp = -1;              // contents on the card (Frame::volVer), -1 = none
static bool s_volFail = false, s_volDynamic = false;

// world shape field: same pool rule
static IDirect3DVolumeTexture9* s_sdfTex = nullptr;
static int  s_sdfUp = -1;
static bool s_sdfFail = false, s_sdfDynamic = false;

static bool SdfUpload(IDirect3DDevice9* dev, const Frame& f)
{
    if (s_sdfFail || !f.sdfOn) return false;
    if (!s_sdfTex) {
        s_sdfUp = -1;
        s_sdfDynamic = false;
        if (FAILED(dev->CreateVolumeTexture(k_sdfXY, k_sdfXY, k_sdfZ, 1, 0, D3DFMT_L8, D3DPOOL_MANAGED, &s_sdfTex, nullptr))) {
            s_sdfTex = nullptr;
            s_sdfDynamic = SUCCEEDED(dev->CreateVolumeTexture(k_sdfXY, k_sdfXY, k_sdfZ, 1, D3DUSAGE_DYNAMIC, D3DFMT_L8, D3DPOOL_DEFAULT, &s_sdfTex, nullptr));
        }
        if (!s_sdfTex) {
            s_sdfFail = true;
            DebugLog("^FX: sun shadows -- no volume texture for the world shape: rays end at the frame's rim");
            return false;
        }
    }
    if (s_sdfUp == f.sdfVer) return true;
    D3DLOCKED_BOX box{};
    if (FAILED(s_sdfTex->LockBox(0, &box, nullptr, s_sdfDynamic ? D3DLOCK_DISCARD : 0))) return false;
    const uint8_t* src = s_sdfBuf[f.sdfBuf & 1];
    for (int z = 0; z < k_sdfZ; ++z) for (int y = 0; y < k_sdfXY; ++y)
        memcpy((unsigned char*)box.pBits + (size_t)z * box.SlicePitch + (size_t)y * box.RowPitch, src + ((size_t)z * k_sdfXY + y) * k_sdfXY, k_sdfXY);
    s_sdfTex->UnlockBox(0);
    s_sdfUp = f.sdfVer;
    return true;
}

static bool VolUpload(IDirect3DDevice9* dev, const Frame& f, int slot)
{
    if (s_volFail) return false;
    if (!s_volTex) {
        s_volUp = -1;
        s_volDynamic = false;
        if (FAILED(dev->CreateVolumeTexture(k_volXY, k_volXY, k_volZ, 1, 0, D3DFMT_L8, D3DPOOL_MANAGED, &s_volTex, nullptr))) {
            s_volTex = nullptr;
            s_volDynamic = SUCCEEDED(dev->CreateVolumeTexture(k_volXY, k_volXY, k_volZ, 1, D3DUSAGE_DYNAMIC, D3DFMT_L8, D3DPOOL_DEFAULT, &s_volTex, nullptr));
        }
        if (!s_volTex) {
            s_volFail = true;
            DebugLog("^FX: sun shadows -- no volume texture on this card: indoors is judged at the eye only");
            return false;
        }
    }
    if (s_volUp == f.volVer) return true;
    D3DLOCKED_BOX box{};
    if (FAILED(s_volTex->LockBox(0, &box, nullptr, s_volDynamic ? D3DLOCK_DISCARD : 0))) return false;
    for (int z = 0; z < k_volZ; ++z) for (int y = 0; y < k_volXY; ++y)
        memcpy((unsigned char*)box.pBits + (size_t)z * box.SlicePitch + (size_t)y * box.RowPitch, &s_volSnap[slot][(z * k_volXY + y) * k_volXY], k_volXY);
    s_volTex->UnlockBox(0);
    s_volUp = f.volVer;
    return true;
}

static void Free(Target& t)
{
    if (t.surf) t.surf->Release();
    if (t.tex)  t.tex->Release();
    t = {};
}

static void ReleaseMasks()
{
    for (Target* t : { &s_mask[0], &s_mask[1], &s_nrm[0], &s_nrm[1], &s_gi[0], &s_gi[1], &s_wide[0], &s_wide[1], &s_copy, &s_gunNrm, &s_gunTrue, &s_gunProbe }) Free(*t);
    for (IDirect3DSurface9** p : { &s_gunDs, &s_gunSys }) if (*p) { (*p)->Release(); *p = nullptr; }
    s_gunNrmOk = 0; s_gunNrmFrame = -1;
    for (auto& set : s_small) for (Target& t : set) Free(t);
    s_w = s_h = 0;
    s_worldSmall = false;
}

static bool Make(IDirect3DDevice9* dev, Target& t, int w, int h, D3DFORMAT fmt)
{
    w = (std::max)(w, 1); h = (std::max)(h, 1);
    if (t.tex && t.w == w && t.h == h) return true;
    Free(t);
    if (FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, fmt, D3DPOOL_DEFAULT, &t.tex, nullptr)) ||
        FAILED(t.tex->GetSurfaceLevel(0, &t.surf))) { Free(t); return false; }
    t.w = w; t.h = h;
    return true;
}

void SunShadow_Destroy()
{
    if (s_keep.on && g_d3dDev) EndTiles(g_d3dDev);
    if (s_gunKeep.on && g_d3dDev) GunNrmEnd(g_d3dDev);
    ReleaseTiles();
    ReleaseMasks();
    for (auto& p : s_ps) if (p) { p->Release(); p = nullptr; }
    if (s_volTex) { s_volTex->Release(); s_volTex = nullptr; }
    s_volFail = false;
    if (s_sdfTex) { s_sdfTex->Release(); s_sdfTex = nullptr; }
    s_sdfFail = false;
    MapLight_Destroy();
    s_gunSlot  = -1;      // s_drawSlot stays: a depth rebuild runs between End and this frame's draw
    s_psFailed = s_lightFailed = false;
    s_tileFail = false;   // new device state, or toggled off and on: worth another try
}

static bool Ready(IDirect3DDevice9* dev, const D3DSURFACE_DESC& desc)
{
    static const BYTE* const k_src[psMax] = { k_fxSunContact, k_fxSunCaster, k_fxSunBlur, k_fxSunComposite, k_fxSunNormals,
                                              k_fxSunSmooth, k_fxSunBounce, k_fxSunBounceBlur, k_fxSunLight, k_fxSunNormalDown, k_fxSunNormalWide, k_fxSunNormalTrue, k_fxSunBody };
    static const size_t k_len[psMax] = { sizeof(k_fxSunContact), sizeof(k_fxSunCaster), sizeof(k_fxSunBlur), sizeof(k_fxSunComposite),
                                         sizeof(k_fxSunNormals), sizeof(k_fxSunSmooth), sizeof(k_fxSunBounce), sizeof(k_fxSunBounceBlur), sizeof(k_fxSunLight),
                                         sizeof(k_fxSunNormalDown), sizeof(k_fxSunNormalWide), sizeof(k_fxSunNormalTrue), sizeof(k_fxSunBody) };
    for (int i = 0; i < psMax && !s_psFailed; ++i) {
        if (s_ps[i]) continue;
        std::vector<DWORD> code((k_len[i] + 3) / 4);
        memcpy(code.data(), k_src[i], k_len[i]);
        if (FAILED(dev->CreatePixelShader(code.data(), &s_ps[i]))) {
            s_ps[i] = nullptr;
            s_psFailed = true;
            DebugLog("^FX: sun shadows -- the card refused shader %d, off", i);
        }
    }
    if (s_psFailed) return false;

    const float scale = std::clamp(g_rtsScale, 0.25f, 1.f);
    const int w = (int)desc.Width, h = (int)desc.Height;
    const int mw = (std::max)((int)(w * scale + 0.5f), 16), mh = (std::max)((int)(h * scale + 0.5f), 16);
    if (s_w != w || s_h != h || s_fmt != desc.Format) ReleaseMasks();
    bool ok = Make(dev, s_copy, w, h, desc.Format);
    for (int i = 0; i < 2 && ok; ++i)
        ok = Make(dev, s_mask[i], mw, mh, D3DFMT_A8R8G8B8) && Make(dev, s_nrm[i], mw, mh, D3DFMT_A16B16G16R16F);
    bool lit = g_rtsLight && !s_lightFailed && ok;
    for (int i = 0; i < 2 && lit; ++i) {
        lit = Make(dev, s_gi[i], mw / 2, mh / 2, D3DFMT_A16B16G16R16F) && Make(dev, s_wide[i], mw / 4, mh / 4, D3DFMT_A16B16G16R16F);
        for (int l = 0; l < k_levels && lit; ++l) lit = Make(dev, s_small[i][l], w >> (l + 1), h >> (l + 1), desc.Format);
        if (!lit) { s_lightFailed = true; DebugLog("^FX: sun shadows -- light targets failed, shadows only"); }
    }
    // the gun's own normals: optional, the passes fall back on the depth's
    bool own = lit && g_rtsGun && g_rtsGunTrue;
    if (own && !s_gunNrmOk) {
        own = Make(dev, s_gunNrm, w, h, D3DFMT_A8R8G8B8) && Make(dev, s_gunTrue, mw, mh, D3DFMT_A16B16G16R16F) && Make(dev, s_gunProbe, 32, 18, D3DFMT_A8R8G8B8);
        if (own && !s_gunDs && FAILED(dev->CreateDepthStencilSurface(w, h, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, TRUE, &s_gunDs, nullptr))) s_gunDs = nullptr;
        if (own && !s_gunSys && FAILED(dev->CreateOffscreenPlainSurface(32, 18, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &s_gunSys, nullptr))) s_gunSys = nullptr;
        own = own && s_gunDs && s_gunSys;
        if (!own) { static bool logged = false; if (!logged) { logged = true; DebugLog("^FX: sun shadows -- gun normal targets failed, smooth depth normals stay"); } }
    }
    if (!own && (s_gunNrm.tex || s_gunDs)) {
        for (Target* t : { &s_gunNrm, &s_gunTrue, &s_gunProbe }) Free(*t);
        for (IDirect3DSurface9** p : { &s_gunDs, &s_gunSys }) if (*p) { (*p)->Release(); *p = nullptr; }
    }
    s_gunNrmOk = own ? 1 : 0;
    if (!lit) {
        for (Target& t : s_gi) Free(t);
        for (Target& t : s_wide) Free(t);
        for (auto& set : s_small) for (Target& t : set) Free(t);
        s_worldSmall = false;
    }
    if (!ok) {
        static bool logged = false;
        if (!logged) { logged = true; DebugLog("^FX: sun shadows -- screen targets failed"); }
        ReleaseMasks();
        return false;
    }
    s_w = w; s_h = h; s_fmt = desc.Format;
    return true;
}

// Everything the passes touch, put back when it goes out of scope.
struct StateGuard
{
    static constexpr int k_stages = 9, k_consts = 24, k_nrs = 15, k_nsamp = 7;
    static constexpr D3DRENDERSTATETYPE k_rs[k_nrs] = {
        D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE, D3DRS_SRCBLEND, D3DRS_DESTBLEND,
        D3DRS_BLENDOP, D3DRS_CULLMODE, D3DRS_SCISSORTESTENABLE, D3DRS_SRGBWRITEENABLE, D3DRS_COLORWRITEENABLE,
        D3DRS_STENCILENABLE, D3DRS_CLIPPLANEENABLE, D3DRS_FILLMODE, D3DRS_SEPARATEALPHABLENDENABLE };
    static constexpr DWORD k_rsSet[k_nrs] = { FALSE, FALSE, FALSE, FALSE, D3DBLEND_ONE, D3DBLEND_ONE, D3DBLENDOP_MIN, D3DCULL_NONE, FALSE,
                                              FALSE, 0xf, FALSE, 0, D3DFILL_SOLID, FALSE };
    static constexpr D3DSAMPLERSTATETYPE k_samp[k_nsamp] = { D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_ADDRESSW, D3DSAMP_MAGFILTER,
                                                             D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER, D3DSAMP_SRGBTEXTURE };
    IDirect3DDevice9* dev;
    IDirect3DSurface9 *target, *ds = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DVertexDeclaration9* decl = nullptr;
    IDirect3DBaseTexture9* tex[k_stages]{};
    IDirect3DVertexBuffer9* stream = nullptr;
    IDirect3DIndexBuffer9* idx = nullptr;
    UINT off = 0, stride = 0;
    DWORD rs[k_nrs]{}, samp[k_stages][k_nsamp]{}, fvf = 0;
    float c[k_consts][4]{};
    D3DVIEWPORT9 vp{};
    RECT sc{};

    StateGuard(IDirect3DDevice9* d, IDirect3DSurface9* t) : dev(d), target(t)
    {
        if (FAILED(dev->GetDepthStencilSurface(&ds))) ds = nullptr;
        for (int i = 0; i < k_nrs; ++i) dev->GetRenderState(k_rs[i], &rs[i]);
        for (int u = 0; u < k_stages; ++u) {
            dev->GetTexture(u, &tex[u]);
            for (int i = 0; i < k_nsamp; ++i) dev->GetSamplerState(u, k_samp[i], &samp[u][i]);
        }
        dev->GetPixelShader(&ps); dev->GetVertexShader(&vs); dev->GetVertexDeclaration(&decl); dev->GetFVF(&fvf);
        dev->GetStreamSource(0, &stream, &off, &stride); dev->GetIndices(&idx);
        dev->GetViewport(&vp); dev->GetScissorRect(&sc);
        dev->GetPixelShaderConstantF(0, c[0], k_consts);

        dev->SetDepthStencilSurface(nullptr);
        ScreenFx_BindQuad(dev);
        for (int i = 0; i < k_nrs; ++i) dev->SetRenderState(k_rs[i], k_rsSet[i]);
        for (int u = 0; u < k_stages; ++u) {
            const DWORD filter = u == 2 || u >= 5 ? D3DTEXF_LINEAR : D3DTEXF_POINT;   // INTZ + per pixel normals never filtered
            const DWORD addr = u == 7 ? D3DTADDRESS_WRAP : D3DTADDRESS_CLAMP;         // 7 = sun reach grid: texel = world cell, wrapped. 8 = world shape: one fixed block
            const DWORD set[k_nsamp] = { addr, addr, addr, filter, filter, D3DTEXF_NONE, 0 };
            for (int i = 0; i < k_nsamp; ++i) dev->SetSamplerState(u, k_samp[i], set[i]);
            dev->SetTexture(u, nullptr);
        }
    }
    ~StateGuard()
    {
        dev->SetPixelShaderConstantF(0, c[0], k_consts);
        dev->SetPixelShader(ps);
        dev->SetVertexShader(vs);
        if (decl) dev->SetVertexDeclaration(decl); else dev->SetFVF(fvf);
        dev->SetStreamSource(0, stream, off, stride);
        dev->SetIndices(idx);
        for (int u = 0; u < k_stages; ++u) {
            dev->SetTexture(u, tex[u]);
            for (int i = 0; i < k_nsamp; ++i) dev->SetSamplerState(u, k_samp[i], samp[u][i]);
        }
        for (int i = 0; i < k_nrs; ++i) dev->SetRenderState(k_rs[i], rs[i]);
        dev->SetRenderTarget(0, target);
        dev->SetViewport(&vp);
        dev->SetScissorRect(&sc);
        dev->SetDepthStencilSurface(ds);
        for (IUnknown* p : { (IUnknown*)ds, (IUnknown*)ps, (IUnknown*)vs, (IUnknown*)decl, (IUnknown*)stream, (IUnknown*)idx }) if (p) p->Release();
        for (auto* t : tex) if (t) t->Release();
    }
    void Filter(int stage, DWORD f) { dev->SetSamplerState(stage, D3DSAMP_MAGFILTER, f); dev->SetSamplerState(stage, D3DSAMP_MINFILTER, f); }
    void Const(int reg, float x, float y, float z, float w) { const float v[4] = { x, y, z, w }; dev->SetPixelShaderConstantF(reg, v, 1); }
    void To(IDirect3DSurface9* s, int w, int h)
    {
        dev->SetRenderTarget(0, s);
        const D3DVIEWPORT9 v{ 0, 0, (DWORD)w, (DWORD)h, 0.f, 1.f };
        dev->SetViewport(&v);
    }
    void Quad(int shader, const Target& t) { To(t.surf, t.w, t.h); dev->SetPixelShader(s_ps[shader]); ScreenFx_DrawQuad(dev, t.w, t.h); }
};

// frame -> full copy -> halves, each a 2x2 mean
static bool CopyDown(IDirect3DDevice9* dev, IDirect3DSurface9* target, Target* set)
{
    if (FAILED(dev->StretchRect(target, nullptr, s_copy.surf, nullptr, D3DTEXF_NONE))) return false;
    IDirect3DSurface9* from = s_copy.surf;
    for (int l = 0; l < k_levels; ++l) {
        if (FAILED(dev->StretchRect(from, nullptr, set[l].surf, nullptr, D3DTEXF_LINEAR))) return false;
        from = set[l].surf;
    }
    return true;
}

// The moment after the last solid thing: a world drawn white gets its light, on the bound target and its depth, before the
// anti aliasing is resolved and before anything see-through.
static int s_worldLit = -1;            // Frame::no that was lit
void SunShadow_LightWorld(IDirect3DDevice9* dev, IDirect3DTexture9* (*depthNow)(IDirect3DDevice9*))
{
    if (!dev || s_drawSlot < 0 || GetTickCount() - s_slotAt > 500) return;
    const Frame& f = s_frames[s_drawSlot];
    if (!f.map.white || !f.map.on || s_worldLit == f.no) return;
    IDirect3DSurface9 *rt = nullptr, *bb = nullptr;
    D3DSURFACE_DESC d{};
    const bool ours = SUCCEEDED(dev->GetRenderTarget(0, &rt)) && SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && rt == bb && SUCCEEDED(bb->GetDesc(&d));
    if (ours && ScreenFx_QuadReady(dev)) {
        IDirect3DTexture9* depth = f.map.things ? depthNow(dev) : nullptr;   // only models under changed settings ask for it
        StateGuard g(dev, rt);
        if (MapLight_Ready(dev, f.map, (int)d.Width, (int)d.Height)) {
            dev->SetRenderTarget(0, rt); dev->SetDepthStencilSurface(g.ds); dev->SetViewport(&g.vp);
            MapCaster c[k_maxCasters];
            MapWorldPass p{ &f.map, c, 0, SoftTan(), std::clamp(std::clamp(g_rtsStrength, 0.f, 1.f) / 0.65f, 0.f, 1.f), f.fade[0], f.fade[1], depth, f.cam };
            p.proj[0] = f.zNear; p.proj[1] = f.zFar; p.proj[2] = f.tanX; p.proj[3] = f.tanX / (std::max)(f.aspect, 0.01f);
            memcpy(p.sunTo, f.sun, sizeof(p.sunTo));
            for (int i = 0; i < f.count && !s_tileFail; ++i) {
                const CasterDraw& o = f.c[i];
                if (!o.onScreen || !s_tileTex[i] || o.full < 0.02f) continue;
                MapCaster& m = c[p.count++];
                const auto place = [&](const float* v, float* to) { for (int k = 0; k < 3; ++k) to[k] = v[0] * f.cam[0][k] + v[1] * f.cam[1][k] + v[2] * f.cam[2][k]; };   // view -> world
                m.tile = s_tileTex[i];
                for (int r = 0; r < 3; ++r) { place(o.rows[r], m.rows[r]); m.rows[r][3] = o.rows[r][3] - (m.rows[r][0] * f.eye[0] + m.rows[r][1] * f.eye[1] + m.rows[r][2] * f.eye[2]); }
                place(o.light, m.light);
                m.range = o.range; m.cap = o.cap; m.strength = o.full; m.texel = 1.f / (float)(std::max)(s_tileSize, 1); m.uvPerUnit = o.uvPerUnit; m.bias = o.bias; m.soft = o.light[3]; m.kind = o.kind;
                m.rect = { (LONG)(o.rect[0] * d.Width), (LONG)(o.rect[1] * d.Height), (LONG)std::ceil(o.rect[2] * d.Width), (LONG)std::ceil(o.rect[3] * d.Height) };
            }
            MapLight_World(dev, p);
            s_worldLit = f.no;
        }
    }
    if (rt) rt->Release();
    if (bb) bb->Release();
}

static void Passes(IDirect3DDevice9* dev, IDirect3DSurface9* target, const D3DSURFACE_DESC& desc,
                   IDirect3DTexture9* depth, const FxViewSetup& view, const Frame& f, int slot, bool gun)
{
    if (!ScreenFx_QuadReady(dev) || !Ready(dev, desc)) return;
    if (f.casters && !gun && !s_tileFail) s_drawnAt = GetTickCount() | 1;   // we can draw: stock shadows may go

    const auto wants = [&](const CasterDraw& c) { return gun ? c.onGun : c.onScreen; };
    int casters = 0;
    if (!s_tileFail) for (int i = 0; i < f.count; ++i) casters += wants(f.c[i]) && s_tileTex[i];
    const float rays = gun ? f.keyAmt : 1.f;   // the gun: how much of its key light gets to it. None = nothing to block
    const bool contact = gun ? (g_rtsGunLength > 0.f && rays > 0.02f) : (g_rtsContact && g_rtsContactLength > 0.f);
    const bool show = g_rtsDebug && !gun;      // mask view stays up with nothing to shade
    const bool light = g_rtsLight && !s_lightFailed && !g_rtsDebug;
    if (!gun) s_worldSmall = false;
    const bool relight = !gun && f.map.on && !show;
    // the gun under a world we lit: its own gain, also with nothing to shade it (in our shade no ray is sent at all)
    static const float k_one[3] = { 1.f, 1.f, 1.f };
    const float* gunGain = f.gunRelit ? k_one : f.map.gun;   // drawn in our light already: nothing to make up for
    const bool gain = gun && std::fabs(gunGain[0] - 1.f) + std::fabs(gunGain[1] - 1.f) + std::fabs(gunGain[2] - 1.f) > 0.01f;
    if (!contact && !casters && !show && !light && !relight && !gain) return;

    const int quality = std::clamp(g_rtsRays, 0, 2);
    float bright = contact && !gun ? std::clamp(g_rtsBright, 0.f, 1.f) : 0.f;
    if (bright > 0.f && FAILED(dev->StretchRect(target, nullptr, s_copy.surf, nullptr, D3DTEXF_NONE))) bright = 0.f;

    const bool grid = !gun && !f.overcast && VolUpload(dev, f, slot);   // the gun's depth is its own slice, not places in the world
    // g_rtsEdge 0 = nothing past the frame's rim at all. The gun asks it about the walls around the eye.
    const bool solid = light && g_rtsEdge > 0.f && SdfUpload(dev, f);
    // the gun's own normals, if this frame's second draw of it arrived and reads as normals
    const bool own = gun && light && g_rtsGunTrue && s_gunNrmOk && s_gunNrmFrame == f.no && s_gunTrue.tex && GunFit(dev);
    StateGuard g(dev, target);
    const float tanX = gun ? f.tanXVm : f.tanX, tanY = tanX / (std::max)(f.aspect, 0.01f);   // FxAspect of this frame's setup, not the latest one
    const float side = gun && f.mirrored ? -1.f : 1.f;   // Flip World: the sun hangs on the mirrored side of the frame
    const float fadeEnd = (std::max)(g_rtsDistance, 100.f) * 1.25f, fadeStart = fadeEnd * 0.7f;
    const int mw = s_mask[0].w, mh = s_mask[0].h;
    const float px = 1.f / (float)mw, py = 1.f / (float)mh;
    const float* sunTo = gun ? f.key : f.sun;
    const auto toSun = [&] { g.Const(2, sunTo[0] * side, sunTo[1], sunTo[2], gun ? (std::max)(SoftTan(), 0.04f) : SoftTan()); };
    const auto base = [&] {                               // what every pass here reads
        g.Const(0, gun ? view.zNearVm : f.zNear, gun ? view.zFarVm : f.zFar, tanX, tanY);
        g.Const(1, 1.f / (float)s_w, 1.f / (float)s_h, (float)mw, 1.f / (fadeEnd - fadeStart));
        toSun();
        g.Const(3, fadeStart, fadeEnd, gun ? 10.f : 1.f, gun ? 1.f : f.outdoor);   // gun = raw depth 0..0.1 (viewrender.cpp:1109), world past it reads as sky
        for (int i = 0; i < 3; ++i) g.Const(9 + i, f.vol[i][0], f.vol[i][1], f.vol[i][2], f.vol[i][3]);
        g.Const(12, grid ? 1.f : 0.f, f.up[0], f.up[1], f.up[2]);
        for (int i = 0; i < 3; ++i) g.Const(13 + i, f.sdf[i][0], f.sdf[i][1], f.sdf[i][2], f.sdf[i][3]);
        dev->SetTexture(0, depth);
        dev->SetTexture(7, grid ? s_volTex : nullptr);
        dev->SetTexture(8, solid ? s_sdfTex : nullptr);
        for (int u = 0; u < 7; ++u) g.Filter(u, u == 2 || u >= 5 ? D3DTEXF_LINEAR : D3DTEXF_POINT);
        dev->SetSamplerState(7, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP); dev->SetSamplerState(7, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP); dev->SetSamplerState(7, D3DSAMP_ADDRESSW, D3DTADDRESS_WRAP);
        g.Filter(7, D3DTEXF_LINEAR); g.Filter(8, D3DTEXF_LINEAR);
    };
    base();

    // ---- normals off the depth, one light smoothing: what the shadow passes weigh their blur with
    g.Quad(psNormals, s_nrm[0]);
    dev->SetTexture(4, s_nrm[0].tex); g.Const(4, px, 0.f, 0.f, 0.f); g.Quad(psSmooth, s_nrm[1]);
    dev->SetTexture(4, s_nrm[1].tex); g.Const(4, 0.f, py, 0.f, 0.f); g.Quad(psSmooth, s_nrm[0]);
    // ---- gun light: the same normals at 1/4 size, blurred wide and by depth only. Every step is a whole texel of a
    // dense first round, so no pixel lattice is left on its own (steps of 2, 4, 8 full size pixels left a 2 px checker).
    if (gun && light) {
        dev->SetTexture(4, s_nrm[0].tex); g.Const(4, px, py, 0.f, 0.f); g.Quad(psNormalDown, s_wide[0]);
        const float wx = 1.f / (float)s_wide[0].w, wy = 1.f / (float)s_wide[0].h;
        static const float k_step[3] = { 1.f, 2.f, 2.f };
        for (float k : k_step) {
            dev->SetTexture(4, s_wide[0].tex); g.Const(4, wx * k, 0.f, 0.f, 0.f); g.Quad(psNormalWide, s_wide[1]);
            dev->SetTexture(4, s_wide[1].tex); g.Const(4, 0.f, wy * k, 0.f, 0.f); g.Quad(psNormalWide, s_wide[0]);
        }
        // The model's own normals where the second draw has them, the wide ones where it does not (a pixel that is
        // not a normal under the measured scale: a rim, a part drawn some other way).
        if (own) {
            dev->SetTexture(1, s_gunNrm.tex); dev->SetTexture(6, s_wide[0].tex); dev->SetTexture(4, s_nrm[0].tex);
            g.Const(5, 1.f / s_gunFit.scale, s_gunFit.gamma ? 1.f : 0.f, side, 0.f);
            for (int i = 0; i < 3; ++i) g.Const(6 + i, f.cam[i][0], f.cam[i][1], f.cam[i][2], 0.f);
            g.Quad(psNormalTrue, s_gunTrue);
            dev->SetTexture(1, nullptr); dev->SetTexture(6, nullptr);
            // One light smoothing, as the depth normals get: a byte of the second draw is a coarse step where a normal's
            // component is near 0 (it is stored squared), and the steps showed as dots and lines in the light.
            for (float k : { 1.f, 2.f }) {   // the second round on every other texel: what the first left of the steps
                dev->SetTexture(4, s_gunTrue.tex); g.Const(4, px * k, 0.f, 0.f, 0.f); g.Quad(psSmooth, s_nrm[1]);
                dev->SetTexture(4, s_nrm[1].tex);  g.Const(4, 0.f, py * k, 0.f, 0.f); g.Quad(psSmooth, s_gunTrue);
            }
        }
    }
    dev->SetTexture(4, s_nrm[0].tex);

    // ---- the map's own light: the world got it before anything see-through was drawn (SunShadow_LightWorld). Here: keep its
    // resources ready, models and doors take their share further down
    if (relight) { MapLight_Ready(dev, f.map, s_w, s_h); base(); dev->SetTexture(4, s_nrm[0].tex); }
    const bool lit = relight && s_worldLit == f.no;

    // ---- mask: contact, then every caster inside its own screen rect
    g.To(s_mask[0].surf, mw, mh);
    dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFFFFFFFF, 1.f, 0);
    if (contact) {
        static const float k_rays[2][3] = { { 2.f, 4.f, 8.f }, { 4.f, 8.f, 12.f } }, k_steps[3] = { 12.f, 16.f, 24.f };
        g.Const(4, std::clamp(gun ? g_rtsGunLength : g_rtsContactLength, 0.5f, 256.f), gun ? 2.5f : std::clamp(g_rtsContactThickness, 0.5f, 64.f),
                k_steps[quality], rays);
        g.Const(5, k_rays[gun][quality], 0.f, 0.f, 0.f);
        g.Quad(psContact, s_mask[0]);
    }
    if (casters) {
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
        for (int i = 0; i < f.count; ++i) {
            const CasterDraw& c = f.c[i];
            if (!wants(c) || !s_tileTex[i] || c.strength < 0.02f) continue;   // one thrown for the lit world alone
            RECT rc = { 0, 0, mw, mh };   // gun has its own fov: whole frame, its pixels are few
            if (!gun) rc = { (LONG)(c.rect[0] * mw), (LONG)(c.rect[1] * mh), (LONG)std::ceil(c.rect[2] * mw), (LONG)std::ceil(c.rect[3] * mh) };
            float c4[5][4] = {};
            memcpy(c4, c.rows, sizeof(c.rows));
            for (int r = 0; r < 3; ++r) c4[r][0] *= side;
            c4[3][0] = c.range; c4[3][1] = c.cap; c4[3][2] = c.strength; c4[3][3] = 1.f / (float)(std::max)(s_tileSize, 1);
            c4[4][0] = c.uvPerUnit; c4[4][1] = c.bias; c4[4][2] = c.sun && !gun ? 1.f : 0.f;
            c4[4][3] = gun ? 1e9f : c.feet;   // world: mark the caster's own pixels, the light passes shade them in full
            g.Const(2, c.light[0] * side, c.light[1], c.light[2], c.light[3]);
            dev->SetPixelShaderConstantF(4, c4[0], 5);
            dev->SetTexture(1, s_tileTex[i]);
            g.To(s_mask[0].surf, mw, mh);
            dev->SetScissorRect(&rc);     // after the target: setting one resets it
            dev->SetPixelShader(s_ps[psCaster]);
            ScreenFx_DrawQuad(dev, mw, mh);
        }
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        dev->SetTexture(1, nullptr);
        toSun();
    }

    // ---- mask blur twice (second round finer: fills what the first left), last axis multiplies onto the frame
    const float blur = std::clamp(g_rtsBlur, 0.f, 3.f) * (float)mh / 900.f;
    const auto blurTo = [&](int from, float x, float y, float k) {
        dev->SetTexture(2, s_mask[from].tex); g.Const(4, x, y, blur * k, 0.f); g.Quad(psBlur, s_mask[1 - from]);
    };
    const bool shade = contact || casters || show;
    if (shade) {
        blurTo(0, px, 0.f, 1.f);
        blurTo(1, 0.f, py, 1.f);
        blurTo(0, px, 0.f, 0.55f);
    } else {                               // light only: an open mask is all it needs
        g.To(s_mask[1].surf, mw, mh);
        dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFFFFFFFF, 1.f, 0);
    }
    const bool fog = !gun && g_enableFog && g_fogEnd > g_fogStart;   // only our own fog override is readable (ssao.cpp)
    const float fogAt = fog ? g_fogStart : 0.f, fogInv = fog ? 1.f / (g_fogEnd - g_fogStart) : 0.f, fogMax = fog ? std::clamp(g_fogDensity, 0.f, 1.f) : 0.f;
    g.Const(4, 0.f, py, blur * 0.55f, bright);
    // Shadow colour: the map's own (as deep and as blue as its baked shadows) with the sun where the map has it, else the
    // menu's. Strength 0.65 (the slider's default) = the map's depth exactly, under it lighter, over it deeper.
    const float str = std::clamp(g_rtsStrength, 0.f, 1.f);
    float col[3];
    for (int i = 0; i < 3; ++i) col[i] = f.mapShade ? std::pow(f.shade[i], str / 0.65f) : g_rtsColor[i];
    g.Const(5, col[0], col[1], col[2], (f.mapShade ? 1.f : str) * (gun ? 0.85f : 1.f));
    g.Const(6, fogAt, fogInv, fogMax, show ? 1.f : 0.f);
    // the gun in the world's light as we set it: what is under 1 rides on the shadow pass, what is over 1 is added after it
    float less[3] = { 1.f, 1.f, 1.f }, more[3] = {};
    for (int i = 0; gun && i < 3; ++i) { less[i] = (std::min)(gunGain[i], 1.f); more[i] = std::clamp(gunGain[i] - 1.f, 0.f, 1.f); }
    g.Const(7, less[0], less[1], less[2], 0.f);
    dev->SetTexture(2, s_mask[1].tex);
    dev->SetTexture(3, bright > 0.f ? s_copy.tex : nullptr);
    g.To(target, s_w, s_h);
    dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    if (!show) {
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ZERO);
        dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
    }
    constexpr DWORD k_rgb = D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE;
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, k_rgb);
    dev->SetPixelShader(s_ps[psComposite]);
    if (lit) {
        if (shade) {
            // the mask still lacks its last blur (the composite shader does that one)
            dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE); dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xf);
            g.Const(4, 0.f, py, blur * 0.55f, 0.f); g.Quad(psBlur, s_mask[0]);
            const float proj[4] = { f.zNear, f.zFar, tanX, tanY };
            MapLight_Shade(dev, f.map, depth, s_mask[0].tex, target, proj, col, f.mapShade ? 1.f : str);
            base();
            dev->SetTexture(4, s_nrm[0].tex); dev->SetTexture(2, s_mask[1].tex);
            dev->SetRenderState(D3DRS_COLORWRITEENABLE, k_rgb);
            g.To(target, s_w, s_h);
        }
    } else if (shade || less[0] + less[1] + less[2] < 2.99f) ScreenFx_DrawQuad(dev, s_w, s_h);
    if (!show && more[0] + more[1] + more[2] > 0.01f) {
        g.Const(7, more[0], more[1], more[2], 1.f);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_DESTCOLOR); dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
        ScreenFx_DrawQuad(dev, s_w, s_h);
    }
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xf);

    // ---- light, off the shaded frame
    dev->SetTexture(3, nullptr);
    if (light && CopyDown(dev, target, s_small[gun])) {
        if (!gun) s_worldSmall = true;
        static const float k_giRays[3] = { 2.f, 4.f, 8.f };
        // world: long rays (the wide soft shade + colour spill of a ray traced frame), two more steps for the reach, and a
        // step's own length counts as solid or far steps jump through floors. Gun: as it was.
        g.Const(4, gun ? 8.f : std::clamp(g_rtsBounceLength, 8.f, 256.f), gun ? 3.f : 16.f, gun ? 10.f : 12.f, k_giRays[quality]);
        g.Const(5, gun ? 0.f : 1.f, gun ? 0.f : std::clamp(g_rtsEdge, 0.f, 1.f), !gun && solid ? 1.f : 0.f, 0.f);
        dev->SetTexture(5, s_small[gun][1].tex);
        g.Quad(psBounce, s_gi[0]);
        // Casters shade what stands next to them by where they are, not by what the frame shows of them: the rays above leave
        // them out, so the floor stays as it was when the player walks out of the picture.
        if (!gun && f.bodies) {
            dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE); dev->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
            dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ZERO); dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
            for (int i = 0; i < f.bodies; ++i) {
                const auto& b = f.body[i];
                g.Const(4, b.at[0], b.at[1], b.at[2], b.r);
                g.Const(6, b.h, b.amount, k_bodyReach, 0.f);
                const float gw = (float)s_gi[0].w, gh = (float)s_gi[0].h;
                const RECT rc = { (LONG)(b.rect[0] * gw), (LONG)(b.rect[1] * gh), (LONG)std::ceil(b.rect[2] * gw), (LONG)std::ceil(b.rect[3] * gh) };
                g.To(s_gi[0].surf, s_gi[0].w, s_gi[0].h);
                dev->SetScissorRect(&rc);
                dev->SetPixelShader(s_ps[psBody]);
                ScreenFx_DrawQuad(dev, s_gi[0].w, s_gi[0].h);
            }
            dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE); dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        }
        dev->SetTexture(0, nullptr);
        const float gx = 1.f / (float)s_gi[0].w, gy = 1.f / (float)s_gi[0].h;
        for (int i = 0; i < (gun ? 2 : 3); ++i) {   // steps 1, 2, 3: wide kernel, few taps. The odd third mixes the lattices of the second.
            const float k = (float)(i + 1);
            dev->SetTexture(1, s_gi[0].tex); g.Const(4, gx * k, 0.f, 0.f, 0.f); g.Quad(psBounceBlur, s_gi[1]);
            dev->SetTexture(1, s_gi[1].tex); g.Const(4, 0.f, gy * k, 0.f, 0.f); g.Quad(psBounceBlur, s_gi[0]);
        }
        dev->SetTexture(0, s_gi[0].tex); g.Filter(0, D3DTEXF_LINEAR);
        // the gun's surroundings: a few dozen texels for the whole frame, or the picture behind the gun shows up on it and crawls as it moves
        dev->SetTexture(1, s_small[gun && s_worldSmall ? 0 : gun][k_levels - 1].tex); g.Filter(1, D3DTEXF_LINEAR);
        dev->SetTexture(2, s_mask[1].tex);
        dev->SetTexture(3, s_copy.tex);
        dev->SetTexture(5, s_small[gun][3].tex);
        dev->SetTexture(6, gun ? (own ? s_gunTrue.tex : s_wide[0].tex) : nullptr);
        const float gunLight = std::clamp(g_rtsGunLight, 0.f, 1.5f);
        g.Const(4, gun ? f.up[0] * side : 0.f, std::clamp(g_rtsHighlight, 0.f, 2.f), lit ? 0.f : std::clamp(g_rtsBounce, 0.f, 2.f),   // lit: the bake has the bounce, and not only what the frame shows of it
                std::clamp(g_rtsCorners, 0.f, 1.f));
        const float* tint = gun ? f.keyColor : f.color;
        g.Const(5, tint[0], tint[1], tint[2], gun ? f.keyAmt : f.sunKeep);
        g.Const(6, gun ? 1.f : 0.f, side, gunLight, gun ? 10.f : 44.f);
        g.Const(7, fogAt, fogInv, fogMax, gun && solid ? 1.f : 0.f);
        g.Const(8, gx, gy, f.up[1], f.up[2]);
        g.To(target, s_w, s_h);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
        dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCALPHA);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, k_rgb);
        dev->SetPixelShader(s_ps[psLight]);
        ScreenFx_DrawQuad(dev, s_w, s_h);
    }

    static int s_logged[2] = { -1, -1 };   // first draw, then each time casters show up / go away
    if (s_logged[gun] < 0 || (casters > 0) != (s_logged[gun] > 0)) {
        static int lines = 0;
        s_logged[gun] = casters > 0;
        if (++lines <= 40)
            DebugLog("^FX: sun shadows drew %s %dx%d mask %dx%d casters=%d tile=%d contact=%d sun=%.2f light=%d rays=%d",
                     gun ? "gun" : "world", s_w, s_h, mw, mh, casters, s_tileSize, (int)contact, rays, (int)light, quality);
    }
}

void SunShadow_Draw(IDirect3DDevice9* dev, IDirect3DSurface9* target, const D3DSURFACE_DESC& desc,
                    IDirect3DTexture9* depth, const FxViewSetup& view)
{
    const int slot = s_drawSlot;
    s_drawSlot = -1;                       // one frame's tiles draw once, never a stale set
    if (slot < 0) return;                  // second view of this frame: the gun's slot stays
    s_gunSlot = -1;
    if (!dev || !target || !depth || GetTickCount() - s_slotAt > 500) return;   // left over from before a toggle
    s_gunSlot = slot;
    const Frame& f = s_frames[slot];
    Passes(dev, target, desc, depth, view, f, slot, false);

    if (!f.casters || s_tileFail || s_ready == ((f.tileSize << 8) | f.wantTiles)) return;
    int have = 0;
    while (have < f.wantTiles && EnsureTile(dev, have, f.tileSize)) ++have;
    s_ready = (f.tileSize << 8) | have;
    if (have < f.wantTiles) { s_tileFail = true; DebugLog("^FX: sun shadows -- only %d of %d tiles at %d px, caster shadows off", have, f.wantTiles, f.tileSize); }
}

void SunShadow_DrawGun(IDirect3DDevice9* dev, IDirect3DSurface9* target, const D3DSURFACE_DESC& desc,
                       IDirect3DTexture9* depth, const FxViewSetup& view)
{
    const int slot = s_gunSlot;
    s_gunSlot = -1;
    if (dev && target && depth && slot >= 0) Passes(dev, target, desc, depth, view, s_frames[slot], slot, true);
}
