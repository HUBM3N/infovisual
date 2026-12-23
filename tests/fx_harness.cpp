// Offline harness for the depth / screen passes: real D3D9 device, real depth resolve (RESZ / NvAPI), real
// shaders, the DLL's own screenfx.cpp pipeline driven through its hooks. No TF2. Needs a GPU, so not a gate test.
//   fx_harness blur <out dir>   motion blur vs ground truth (average of 64 true sub-frames inside the shutter)
//   fx_harness fx   <out dir>   every effect alone: must change the frame, must not black it out, must not
//                               leak device state. PNGs land in <out dir>.
//                               also: dof particle guard (additive z-write-off sprite stays sharper with the guard than
//                               without) and the minecraft sky (only sky pixels change), both asserted.
//   fx_harness sun  <out dir>   sun shadows vs where the shadow must fall: fake engine draws the player with OUR matrices,
//                               floor and gun points checked dark / lit, penumbra grows, queued == direct.
//                               then by eye: light on a smooth low poly gun (streaks, hatch, glow), bright / dark scene,
//                               frame to frame flicker standing, turning and walking under beams.
//   fx_harness skyfile <out dir>   the user's own sky: place, colour, timing, cost, missing file (needs ffmpeg).
//   fx_harness map  <out dir>   the map's light replaced (maplight.cpp): sun, sky, lamp, prop shade, player out of view, settings, fog, state.
//   fx_harness real <out dir> -map <tf dir> <name>   a real level lit by the pass, beside its own baked lightmaps
//   fx_harness look <out dir>   only that second half.     fx_harness cost <out dir> [-size 1600x900]   gpu ms, world + gun
//   fx_harness cubes <out dir> -map <root> <name>   reflections with a real map's cubemaps: <root>/maps/<name>.bsp +
//                               <root>/materials/maps/<name>/c*.vtf unpacked from its pak lump. Look at the PNGs.
// FX_OLD = built against a tree from before fx_vars.h (scores the previous blur with the same scenes).
#include "features/postfx/screenfx.h"
#include "features/world/mcsky.h"
#include "features/world/skyfile.h"
#include "features/world/skyfile_math.h"
#include "features/world/mcsky_math.h"
#include "features/postfx/looks.h"
#include "common.h"
#include "features/core/jobs.h"
#include "sunshadow_boxes.h"
#include "features/postfx/maplight.h"

#include <d3dx9.h>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

// ==== what the passes link against ============================================================
static bool s_verbose = false;
void DebugLog(const char* fmt, ...)
{
    if (!s_verbose) return;
    va_list a; va_start(a, fmt); vprintf(fmt, a); va_end(a); printf("\n");
}
void* GetInterface(const char* module, const char*);
bool  Web_WantsSingleThreadedMat() { return false; }
void  SceneFx_PreHud(IDirect3DDevice9*) {}

static double s_simDt = 0.004, s_simNow = 0.0;
double AnimTime() { return s_simNow; }
#ifndef FX_OLD
double GameClockStep(double) { return s_simDt; }
#endif

ICvar* g_cvar = nullptr;
void*  g_matSystem = nullptr;
void*  g_renderView = nullptr;
void*  g_modelInfo = nullptr;
IEngineClient* g_engine = nullptr;
IClientEntityList* g_entityList = nullptr;
IDirect3DDevice9* g_d3dDev = nullptr;
std::atomic<bool> g_eject{ false };
std::atomic<int>  g_hookDepth{ 0 }, g_miscHookDepth{ 0 };
std::atomic<int>  g_presentCount{ 0 };
std::atomic<uint32_t> g_matEpoch{ 1 };
int   g_offOrigin = 0x100;
int   g_offPlayerCond = 0;
bool  FlipWorld_Mirroring() { return false; }
bool  g_bloomEnable = false, g_colorCorrEnable = false;
bool  g_weatherEnabled = false; int g_rainMode = 4;   // clipart
bool  g_enableFog = false; float g_fogStart = 0, g_fogEnd = 0, g_fogDensity = 0;

bool  g_aoEnable = false, g_aoViewmodel = true, g_aoFogFade = true, g_aoDebug = false;
float g_aoIntensity = 1.6f, g_aoRadius = 40.f, g_aoBias = 0.2f, g_aoBlur = 1.f, g_aoScale = 0.75f, g_aoFadeStart = 1200.f, g_aoFadeEnd = 3000.f;
int   g_aoSamples = 12;
bool  g_dofEnable = false, g_dofAutoFocus = false, g_dofNearBlur = true, g_dofViewmodelSharp = true, g_dofSmooth = true;
float g_dofDistance = 400.f, g_dofFocusSpeed = 8.f, g_dofFocusLimit = 4000.f, g_dofRange = 100.f, g_dofRamp = 400.f,
      g_dofMaxBlur = 14.f, g_dofBokehBoost = 4.f, g_dofBokehThreshold = 0.6f;
bool  g_fbEnable = false, g_fbPlayers = true, g_fbViewmodel = true;
float g_fbShutter = 8.f, g_fbAmount = 1.f, g_fbVmAmount = 1.f, g_fbMaxStreak = 0.1f;
int   g_fbSamples = 32;

using ViewDrawFade_t = void(__fastcall*)(void*, unsigned char*, void*);
static ViewDrawFade_t s_fade = nullptr;
static void __fastcall FadeOriginal(void*, unsigned char*, void*) {}
// the engine's CStaticProp::ComputeFxBlend: its first two instructions as they are, then ours: alpha by the manager's distance factor
static uint8_t* s_fadeBlob = nullptr; static void(__fastcall* s_propFade)(void*) = nullptr; static uint8_t s_fadeTo = 255;
static void __fastcall FadeWorker(uint8_t* mgr, uint8_t* prop) { prop[0x3c] = *(float*)(mgr + 0xA8) < 0.f ? 255 : s_fadeTo; }
static void* FadeBlob()
{
    static const uint8_t head[11] = { 0x48, 0x8D, 0x51, 0xF8, 0x48, 0x8D, 0x0D, 0xF5, 0, 0, 0 };   // manager at blob + 0x100
    s_fadeBlob = (uint8_t*)VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    memcpy(s_fadeBlob, head, 11);
    const uint8_t mov[2] = { 0x48, 0xB8 }, jmp[2] = { 0xFF, 0xE0 }; void* to = (void*)&FadeWorker;
    memcpy(s_fadeBlob + 11, mov, 2); memcpy(s_fadeBlob + 13, &to, 8); memcpy(s_fadeBlob + 21, jmp, 2);
    *(float*)(s_fadeBlob + 0x100 + 0xA8) = 0.75f;
    return s_fadeBlob;
}
// the engine's model info: a model here is { type, has a see-through material, marked two pass }
struct FakeModel { int type; bool glass, marked; };
static int  __fastcall ModelType(void*, const FakeModel* m)    { return m ? m->type : -1; }
static bool __fastcall ModelGlass(void*, const FakeModel* m)   { return m && m->glass; }
static bool __fastcall ModelTwoPass(void*, const FakeModel* m) { return m && m->marked; }
static bool (__fastcall* s_twoPass)(void*, const FakeModel*) = nullptr;
// the engine's grass: its system object, one leaf's list of fast tufts, two of the older kind (the second a model), and the leaf system
struct FakeGrass {
    alignas(16) uint8_t sys[0x100] = {}, x4[2][128] = {}, old[2][56] = {}; uint8_t list[24] = {}; void* vt[20] = {}; void** leafs = vt; int group = -1;
    void Fast(int i, float x, float y, float z, int r, int g, int b) { float* p = (float*)x4[i / 4] + i % 4; p[0] = x; p[4] = y; p[8] = z; uint8_t* c = Color(i); c[0] = (uint8_t)r; c[1] = (uint8_t)g; c[2] = (uint8_t)b; c[3] = 255; }
    uint8_t* Color(int i) { return x4[i / 4] + 80 + i % 4 * 4; }
    void Point(void* fast, void* olds, int n) { *(void**)(sys + 0xB0) = fast; *(void**)(sys + 0x30) = olds; *(int*)(sys + 0x40) = n; }
} static s_grass;
static void* __fastcall LeafData(void*, int leaf, int which) { return leaf == 0 && which == 0 ? s_grass.list : nullptr; }
static void  __fastcall LeafGroup(void*, uint16_t handle, int group) { if (handle == 7) s_grass.group = group; }
extern "C" MH_STATUS WINAPI MH_CreateHook(LPVOID target, LPVOID detour, LPVOID* original)
{
    if (target == (void*)&ModelTwoPass) { s_twoPass = (bool(__fastcall*)(void*, const FakeModel*))detour; *original = target; return MH_OK; }
    if (target == s_fadeBlob) { s_propFade = (void(__fastcall*)(void*))detour; *original = target; return MH_OK; }
    if (!s_fade) s_fade = (ViewDrawFade_t)detour;   // the first one is the fade; the map light's two come later
    *original = (LPVOID)&FadeOriginal;
    return MH_OK;
}
extern "C" MH_STATUS WINAPI MH_EnableHook(LPVOID) { return MH_OK; }

// ---- fake engine interfaces: just the slots the passes call
static uintptr_t __fastcall Ret0(void*)   { return 0; }
static bool      __fastcall RetTrue(void*) { return true; }
static int       __fastcall RetOne(void*)  { return 1; }
static std::string s_level = "maps/harness.bsp";
static const char* __fastcall RetLevel(void*) { return s_level.c_str(); }

static unsigned char s_player[0x200] = {};
static bool s_hasPlayer = false;
static void* __fastcall RetEntity(void*, int i) { return (i == 2 && s_hasPlayer) ? s_player : nullptr; }
static int   __fastcall RetHighest(void*) { return 3; }

// call queue: material system 98 -> context, context 147 -> queue, queue 0 takes the functor
static std::vector<void*>* s_queue = nullptr;
static void* s_ctx = nullptr;
static void* s_cq  = nullptr;
static void* __fastcall RetCtx(void*) { return s_ctx; }
static bool s_directCtx = false;   // direct frames get a context with no queue, like mat_queue_mode 0
static void* __fastcall RetCq(void*)  { return s_queue ? s_cq : nullptr; }
static void  __fastcall TakeFunctor(void*, void* fn) { s_queue->push_back(fn); }
static void  RunFunctor(void* fn) { ((void(__fastcall*)(void*))(*(void***)fn)[3])(fn); }

// recorded engine call: a functor that runs a lambda once, so engine draws replay between ours like in the game
struct LambdaFn { void** vt; std::function<void()> f; };
static void __fastcall RunLambda(void* p) { ((LambdaFn*)p)->f(); delete (LambdaFn*)p; }
static void* s_lambdaVt[4] = { nullptr, nullptr, nullptr, (void*)&RunLambda };
static void Record(std::function<void()> f)
{
    if (g_matSystem && s_queue) s_queue->push_back(new LambdaFn{ s_lambdaVt, std::move(f) });
    else f();
}

// VBaseFileSystem011 over a folder (cubes mode): Read 0, Open 2, Close 3, Seek 4, Tell 5
static std::string s_root;
static int   __fastcall FsRead (void*, void* out, int n, void* h) { return (int)fread(out, 1, n, (FILE*)h); }
static void* __fastcall FsOpen (void*, const char* p, const char*, const char*)
{
    if (strstr(p, "maps/lamps")) return fopen((s_root + "/harness_lamps.bsp").c_str(), "rb");   // sun mode: every lamp world is this one file
    if (strstr(p, "maps/bare"))  return fopen((s_root + "/harness_bare.bsp").c_str(), "rb");    // and every other one this: the scene's boxes as brushes
    return fopen((s_root + "/" + p).c_str(), "rb");
}
static int   __fastcall FsClose(void*, void* h) { return fclose((FILE*)h); }
static int   __fastcall FsSeek (void*, void* h, int pos, int from) { return fseek((FILE*)h, pos, from); }
static unsigned __fastcall FsTell(void*, void* h) { return (unsigned)ftell((FILE*)h); }

struct FakeObj { void** vt; void* slots[160]; FakeObj() { vt = slots; for (auto& s : slots) s = (void*)&Ret0; } };
void* g_viewRender = nullptr;
static FakeObj s_eng, s_ents, s_rv, s_mat, s_ctxObj, s_cqObj, s_fs, s_trace;
// EngineTraceClient003 slot 4 over a world that is a floor at z 0 under a sky at z 600. Raw Ray_t / trace_t
// offsets (public/cmodel.h, gametrace.h x64), so a wrong struct in dof.cpp shows here.
static bool s_noSky = false;   // everything overhead is a roof
static bool s_hall = false;    // a corridor along x, 120 u wide, 144 u high, the red box in it
static bool s_bars = false;    // thin beams at z 300 along x, 8 u wide every 90 u of y: walking along y crosses their shade
static float s_roofSide = 0.f; // +1: roof over x > 150 only, -1: over x < 150 only. A building's edge: sun on one side of the line
static void __fastcall TraceFloor(void*, const float* ray, unsigned, void*, unsigned char* tr)
{
    const float *a = ray, *d = ray + 4;   // m_Start, m_Delta, 16 byte aligned
    float f = 1.f, nz = 0.f; unsigned short flags = 0;
    if (d[2] < 0.f && a[2] + d[2] < 0.f)   { f = a[2] / -d[2]; nz = 1.f; }
    if (d[2] > 0.f && a[2] + d[2] > 600.f) {
        f = (600.f - a[2]) / d[2]; nz = -1.f;
        const bool roof = s_noSky || (a[0] + d[0] * f - 150.f) * s_roofSide > 0.f;
        flags = roof ? 0 : 0x4;   // SURF_SKY
    }
    if (s_bars && d[2] > 0.f && a[2] < 300.f && a[2] + d[2] > 300.f) {
        const float fb = (300.f - a[2]) / d[2], y = a[1] + d[1] * fb;
        if (fmodf(y + 90000.f, 90.f) < 8.f) { f = fb; nz = -1.f; flags = 0; }
    }
    const float end[3] = { a[0] + d[0] * f, a[1] + d[1] * f, a[2] + d[2] * f }, n[3] = { 0.f, 0.f, nz };
    memcpy(tr, a, 12); memcpy(tr + 12, end, 12); memcpy(tr + 24, n, 12); memcpy(tr + 44, &f, 4); memcpy(tr + 74, &flags, 2);
}
static void* s_propMgr = nullptr;   // map mode: one static prop
void* GetInterface(const char* module, const char* name)
{
    if (!strcmp(name, "StaticPropMgrClient004")) return s_propMgr;
    if (!strcmp(name, "EngineTraceClient003")) return &s_trace;
    return (!s_root.empty() && !strcmp(module, "filesystem_stdio.dll")) ? (void*)&s_fs : nullptr;
}

// ==== device + scene ==========================================================================
static int W = 1280, H = 720;   // -size WxH (cost mode); the sun checks use 1280x720 pixel spots
static IDirect3DDevice9* dev = nullptr;
static IDirect3DSurface9 *s_bb = nullptr, *s_ds = nullptr, *s_sys = nullptr, *s_plain = nullptr;
static IDirect3DTexture9* s_tex = nullptr;

struct V { float x, y, z; DWORD c; float u, v; };
static constexpr DWORD k_fvf = D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1;

// map mode, the things' second draw: a face comes out as the light the "game" gave it (its byte, taken as sRGB of albedo 1)
// under the grey of iv_vm/light, written as the engine writes it. 0 = an ordinary draw.
static float s_boxLightK = 0.f;
static void Box(const float lo[3], const float hi[3], DWORD col, const D3DXMATRIX& world, float uvScale)
{
    static const int f[6][4] = { {0,1,3,2}, {4,6,7,5}, {0,4,5,1}, {2,3,7,6}, {0,2,6,4}, {1,5,7,3} };
    static const float shade[6] = { 0.55f, 0.75f, 0.65f, 0.85f, 0.45f, 1.f };
    const auto lin = [](DWORD b) { const float c = b / 255.f; return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f); };
    const auto enc = [](float l) { l = (std::min)(l, 1.f); return (DWORD)((l <= 0.0031308f ? l * 12.92f : 1.055f * powf(l, 1.f / 2.4f) - 0.055f) * 255.f + 0.5f); };
    V v[36]; int n = 0;
    for (int i = 0; i < 6; ++i) {
        const auto at = [&](int k) {
            V o{};
            o.x = (f[i][k] & 4) ? hi[0] : lo[0]; o.y = (f[i][k] & 2) ? hi[1] : lo[1]; o.z = (f[i][k] & 1) ? hi[2] : lo[2];
            DWORD r = (DWORD)(((col >> 16) & 255) * shade[i]), g = (DWORD)(((col >> 8) & 255) * shade[i]), b = (DWORD)((col & 255) * shade[i]);
            if (s_boxLightK > 0.f) { r = enc(lin(r) * s_boxLightK); g = enc(lin(g) * s_boxLightK); b = enc(lin(b) * s_boxLightK); }
            o.c = 0xFF000000 | (r << 16) | (g << 8) | b;
            const float a = (i < 2) ? o.y : o.x, c = (i >= 4) ? o.y : o.z;
            o.u = a * uvScale; o.v = c * uvScale;
            return o;
        };
        const V q[4] = { at(0), at(1), at(2), at(3) };
        v[n++] = q[0]; v[n++] = q[1]; v[n++] = q[2]; v[n++] = q[0]; v[n++] = q[2]; v[n++] = q[3];
    }
    dev->SetTransform(D3DTS_WORLD, &world);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 12, v, sizeof(V));
}

struct Cam { float ang[3]; float org[3]; float fov; };
struct Scene {
    std::function<Cam(double)>    cam;
    std::function<float(double)>  gunDeg;      // swing angle
    std::function<float(double)>  playerY;     // < -9000 = none
};

static constexpr float ZN = 7.f, ZF = 4096.f, VMN = 1.f, VMF = 1000.f, VMFOV = 60.f;

static D3DXMATRIX Proj(float fovX, float zn, float zf)
{
    const float tx = tanf(fovX * 0.5f * 3.14159265f / 180.f), ty = tx * H / W;
    D3DXMATRIX m; memset(&m, 0, sizeof(m));
    m._11 = 1 / tx; m._22 = 1 / ty; m._33 = zf / (zf - zn); m._34 = 1; m._43 = -zn * zf / (zf - zn);
    return m;
}
static void Basis(const float a[3], float b[3][3])
{
    const float k = 3.14159265f / 180.f, sp = sinf(a[0]*k), cp = cosf(a[0]*k), sy = sinf(a[1]*k), cy = cosf(a[1]*k);
    const float f[3] = { cp*cy, cp*sy, -sp }, r[3] = { sy, -cy, 0 }, u[3] = { sp*cy, sp*sy, cp };
    for (int i = 0; i < 3; ++i) { b[0][i] = r[i]; b[1][i] = u[i]; b[2][i] = f[i]; }
}
static D3DXMATRIX ViewM(const Cam& c)
{
    float b[3][3]; Basis(c.ang, b);
    D3DXMATRIX m; D3DXMatrixIdentity(&m);
    for (int i = 0; i < 3; ++i) {
        (&m._11)[i * 4 + 0] = b[0][i]; (&m._11)[i * 4 + 1] = b[1][i]; (&m._11)[i * 4 + 2] = b[2][i];
        (&m._41)[i] = -(b[i][0] * c.org[0] + b[i][1] * c.org[1] + b[i][2] * c.org[2]);
    }
    return m;
}

static void SceneState(float zlo, float zhi)
{
    dev->SetRenderTarget(0, s_bb);
    dev->SetDepthStencilSurface(s_ds);
    const D3DVIEWPORT9 vp{ 0, 0, (DWORD)W, (DWORD)H, zlo, zhi };
    dev->SetViewport(&vp);
    dev->SetVertexShader(nullptr); dev->SetPixelShader(nullptr);
    dev->SetFVF(k_fvf);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_ZENABLE, TRUE); dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xf);
    dev->SetTexture(0, s_tex);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP); dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR); dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
}

#ifndef FX_OLD
static bool s_spriteHook = false, s_noCapture = false, s_drawSprite = true;   // dof guard test: sprite after the opaque moment
static void SkyDraw(const Cam& c);                       // minecraft sky behind the scene
static void OpaqueDone(const Cam& c);                    // UpdateFullScreenDepthTexture moment + the sprite
#endif

// ---- fake render context + renderable: matrices and viewport as sunshadow.cpp loads them, box drawn through them
static float s_mtx[11][4][4]; static int s_mode = 0, s_vp[4] = { 0, 0, W, H };
static bool s_onlyFloor = false;
static DWORD s_floorCol = 0xFFB0A890;
static float s_dim = 1.f;       // box brightness: a dark room
static float s_playerAt[3];
static const float k_plo[3] = { -14, -14, 2 }, k_phi[3] = { 14, 14, 80 };
static float s_plo[3] = { -14, -14, 2 }, s_phi[3] = { 14, 14, 80 };   // the model's box, as drawn and as its bounds say (map mode lays a flat dark one on the ground)
static DWORD s_pcol = 0xFFFFFFFF;
static float s_thingAlbedo = 0.f;   // map mode: the model's own colour under the "game's light" its bytes stand for (0 = white: light over 1 leaves the bytes)
static bool s_boardSeen = false;   // map mode: the static prop (a board in the air, k_propLo / k_propHi) is drawn in the frame too, a model like him
static const float k_boardLo[3] = { 560, -260, 120 }, k_boardHi[3] = { 640, -180, 140 };
static bool s_door = false;         // map mode: a slab behind him that is neither in the level file nor a model (a door, a brush entity)
static const float k_doorLo[3] = { 340, -160, 0 }, k_doorHi[3] = { 346, 120, 150 };
static bool s_thingPlain = false;   // map mode: the model without its pattern, one colour a face: an edge pixel's share of it can be worked out
static bool s_thingTwice = false;   // map mode: the model is drawn a second time for its light, as the game's hooks do
static int  s_thingTwiceDrawn = 0;
static float s_splitSun = 0.f, s_splitShade = 0.f;
static float s_mapSunCol[3] = { 2.f, 2.f, 2.f };
static bool s_slats = false;    // the model is a pallet: boards 8 u wide, 4 u apart, on two runners
static void Box(const float lo[3], const float hi[3], DWORD col, const D3DXMATRIX& world, float uvScale);
static void Thing(const D3DXMATRIX& at)
{
    if (s_splitSun > 0.f) {   // baked with a shadow's edge across it: the y < 0 half lay in the sun, the other did not
        const float k = s_boxLightK, m1[3] = { s_phi[0], 0.f, s_phi[2] }, m0[3] = { s_plo[0], 0.f, s_plo[2] };
        s_boxLightK = k * s_splitSun; Box(s_plo, m1, s_pcol, at, 1.f / 16.f);
        s_boxLightK = k * s_splitShade; Box(m0, s_phi, s_pcol, at, 1.f / 16.f);
        s_boxLightK = k; return;
    }
    if (!s_slats) { Box(s_plo, s_phi, s_pcol, at, 1.f / 16.f); return; }
    for (float y = -40.f; y < 40.f; y += 12.f) { const float lo[3] = { -40, y, 4 }, hi[3] = { 40, y + 8, 6 }; Box(lo, hi, s_pcol, at, 1.f / 16.f); }
    for (float x : { -36.f, 28.f }) { const float lo[3] = { x, -40, 0 }, hi[3] = { x + 8, 40, 4 }; Box(lo, hi, s_pcol, at, 1.f / 16.f); }
}
static void __fastcall CtxMode(void*, int m) { s_mode = m; }
static void __fastcall CtxLoad(void*, const float* m) { memcpy(s_mtx[s_mode], m, 64); }
static void __fastcall CtxViewport(void*, int x, int y, int w, int h) { s_vp[0] = x; s_vp[1] = y; s_vp[2] = w; s_vp[3] = h; }
static void __fastcall CtxGetViewport(void*, int& x, int& y, int& w, int& h) { x = s_vp[0]; y = s_vp[1]; w = s_vp[2]; h = s_vp[3]; }
static uint16_t s_leaf = 1;
static bool s_figure = false;   // the player is a low poly figure (legs, body, arms, head), not a box: something with a near and a far side
static void Figure(const D3DXMATRIX& at);
static void* __fastcall RendHandle(void*) { return &s_leaf; }
static void __fastcall RendBounds(void*, float* lo, float* hi) { for (int i = 0; i < 3; ++i) { lo[i] = s_playerAt[i] + s_plo[i]; hi[i] = s_playerAt[i] + s_phi[i]; } }
static int __fastcall RendDraw(void*, int)
{
    D3DXMATRIX v, p, at; int vp[4]; memcpy(vp, s_vp, sizeof(vp));
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) { v.m[c][r] = s_mtx[0][r][c]; p.m[c][r] = s_mtx[1][r][c]; }   // engine transposes too
    D3DXMatrixTranslation(&at, s_playerAt[0], s_playerAt[1], s_playerAt[2]);
    Record([=] {
        IDirect3DStateBlock9* sb = nullptr; dev->CreateStateBlock(D3DSBT_ALL, &sb);
        const D3DVIEWPORT9 d{ (DWORD)vp[0], (DWORD)vp[1], (DWORD)vp[2], (DWORD)vp[3], 0.f, 1.f };
        dev->SetViewport(&d);
        dev->SetVertexShader(nullptr); dev->SetPixelShader(nullptr); dev->SetFVF(k_fvf);
        dev->SetRenderState(D3DRS_LIGHTING, FALSE); dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        dev->SetRenderState(D3DRS_ZENABLE, TRUE); dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE); dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
        dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        dev->SetTransform(D3DTS_VIEW, &v); dev->SetTransform(D3DTS_PROJECTION, &p);
        if (s_figure) Figure(at); else Thing(at);
        sb->Apply(); sb->Release();
    });
    return 1;
}
static FakeObj s_entObj, s_rend;
static void* __fastcall EntRenderable(void*) { return &s_rend; }

// The scene's fixed boxes: DrawWorld draws them, NewWorld writes the same ones into the level file as brushes.
static const float k_ground[2][3] = { { -2500, -2500, -8 }, { 2500, 2500, 0 } };
static const float k_hallBox[3][2][3] = { { { 100, -68, 0 }, { 1200, -60, 144 } }, { { 100, 60, 0 }, { 1200, 68, 144 } }, { { 100, -68, 144 }, { 1200, 68, 152 } } };
static bool s_wall = false;      // a wall across his shadow's way: 8 u thick, 100 high, just past him along +y
static float s_wallBox[2][3] = { { 240, -14, 0 }, { 360, -6, 100 } };
static float s_skyEndX = 2500.f; // where the sky over the map ends along +x (the ground goes on to 2500)
static void RingBox(int i, float lo[3], float hi[3])
{
    const float a = i * 0.2416f, r = 260.f + (i * 97 % 7) * 130.f;
    const float x = r * cosf(a), y = r * sinf(a), h = 70.f + (i * 53 % 5) * 45.f, w = 26.f + (i * 31 % 4) * 14.f;
    lo[0] = x - w; lo[1] = y - w; lo[2] = 0; hi[0] = x + w; hi[1] = y + w; hi[2] = h;
}

static std::vector<V> s_real;                       // real mode: the level's own triangles instead of the boxes, flat grey
static IDirect3DTexture9 *s_realGrey = nullptr, *s_realTex = nullptr;   // bare / under the map's baked lightmaps
static bool s_realBaked = false;
static void DrawWorld(const Scene& s, double t)
{
    const Cam c = s.cam(t);
    SceneState(0.f, 1.f);
    if (!s_real.empty()) {
        dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, D3DCOLOR_XRGB(120, 165, 215), 1.f, 0);
        const D3DXMATRIX v = ViewM(c), p = Proj(c.fov, ZN, ZF); D3DXMATRIX id; D3DXMatrixIdentity(&id);
        dev->SetTransform(D3DTS_VIEW, &v); dev->SetTransform(D3DTS_PROJECTION, &p); dev->SetTransform(D3DTS_WORLD, &id);
        dev->SetTexture(0, s_realBaked ? s_realTex : s_realGrey);
        for (size_t i = 0; i < s_real.size(); i += 60000) dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, (UINT)((std::min)(s_real.size() - i, (size_t)60000) / 3), &s_real[i], sizeof(V));
        return;
    }
    dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, D3DCOLOR_XRGB(120, 165, 215), 1.f, 0);
#ifndef FX_OLD
    if (g_mcSkyEnable || g_shSkyEnable || g_skyFileEnable) SkyDraw(c);   // the engine draws its 2D sky first thing, depth still at the clear value
#endif
    const D3DXMATRIX v = ViewM(c), p = Proj(c.fov, ZN, ZF);
    dev->SetTransform(D3DTS_VIEW, &v); dev->SetTransform(D3DTS_PROJECTION, &p);
    D3DXMATRIX id; D3DXMatrixIdentity(&id);

    Box(k_ground[0], k_ground[1], s_floorCol, id, 1.f / 128.f);
    static const DWORD cols[6] = { 0xFFD05040, 0xFF4070D0, 0xFFE0C040, 0xFF50B060, 0xFFC0C0C0, 0xFF9050C0 };
    if (!s_onlyFloor) for (int i = 0; i < 26; ++i) {
        float lo[3], hi[3];
        RingBox(i, lo, hi);
        const DWORD c = cols[i % 6];
        const auto dim = [&](int sh) { return (DWORD)(((c >> sh) & 255) * s_dim) << sh; };
        Box(lo, hi, 0xFF000000 | dim(16) | dim(8) | dim(0), id, 1.f / 64.f);
    }
    if (s_hall) {
        const DWORD grey = 0xFF000000 | (DWORD)(0xB0 * s_dim) * 0x010101;
        for (const auto& b : k_hallBox) Box(b[0], b[1], grey, id, 1.f / 64.f);
    }
    if (s_wall) Box(s_wallBox[0], s_wallBox[1], s_floorCol, id, 1.f / 64.f);
    const float py = s.playerY ? s.playerY(t) : -1e5f;
    if (py > -9000.f) {
        D3DXMATRIX at; D3DXMatrixTranslation(&at, 280.f, py, 0.f);   // local: the pattern rides on him
        if (s_figure) Figure(at);
        else {
            DWORD op0 = 0; dev->GetTextureStageState(0, D3DTSS_COLOROP, &op0);
            if (s_thingPlain) dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
            s_boxLightK = s_thingAlbedo; Thing(at); s_boxLightK = 0.f;
            dev->SetTextureStageState(0, D3DTSS_COLOROP, op0);
        }
#ifndef FX_OLD
        // what visuals.cpp does in the game: the same model again under the grey material, into the things' own targets
        if (s_thingTwice && !s_figure && SunShadow_ThingLightBegin()) {
            DWORD op = 0; dev->GetTextureStageState(0, D3DTSS_COLOROP, &op);
            dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);   // the colour alone
            s_boxLightK = 1.f / 8.0166f; Thing(at); s_boxLightK = 0.f;
            dev->SetTextureStageState(0, D3DTSS_COLOROP, op);
            SunShadow_ThingLightEnd();
            ++s_thingTwiceDrawn;
        }
#endif
    }
    if (s_door) {
        DWORD op0 = 0; dev->GetTextureStageState(0, D3DTSS_COLOROP, &op0);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
        Box(k_doorLo, k_doorHi, 0xFF6A8A5A, id, 1.f / 16.f);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, op0);
    }
    if (s_boardSeen) {
        s_boxLightK = s_thingAlbedo; Box(k_boardLo, k_boardHi, 0xFFFFFFFF, id, 1.f / 16.f); s_boxLightK = 0.f;
#ifndef FX_OLD
        if (s_thingTwice && SunShadow_ThingLightBegin()) {
            DWORD op = 0; dev->GetTextureStageState(0, D3DTSS_COLOROP, &op);
            dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
            s_boxLightK = 1.f / 8.0166f; Box(k_boardLo, k_boardHi, 0xFFFFFFFF, id, 1.f / 16.f); s_boxLightK = 0.f;
            dev->SetTextureStageState(0, D3DTSS_COLOROP, op);
            SunShadow_ThingLightEnd();
        }
#endif
    }
#ifndef FX_OLD
    if (s_spriteHook) OpaqueDone(c);
#endif
}

// gun space = view space: x right, y up, z forward. Swings about its grip.
static D3DXMATRIX GunLocal(float deg)
{
    D3DXMATRIX r, t; D3DXMatrixRotationZ(&r, deg * 3.14159265f / 180.f); D3DXMatrixTranslation(&t, 5.f, -5.f, 16.f);
    return r * t;
}
static bool s_gunFin = false, s_gunRound = false;   // round = low poly barrel + scope off turned boxes
static bool s_gunReal = false;                      // what the game draws: few flat sides, colour smooth across them

static D3DXVECTOR3 s_tubeLight(-0.45f, 0.75f, -0.5f);   // to the light, in the space the tube is drawn in
// The gun's second draw, as the game sends it (sunshadow_math.h "gun normals"): white, the lit colour is the world normal
static bool  s_tubeNormals = false;      // Tube writes that colour, not its lit one
static float s_tubeBasis[3][3];          // the eye's right, up, forward in the world (the gun is drawn in view space)
static bool  s_gunTrue = false;          // DrawGun does the second draw
static float s_gunTrueScale = 0.45f;     // what the "engine" multiplies its output by
static bool  s_gunTrueGamma = true;      // its bytes are gamma encoded
static bool  s_gunTrueJunk = false;      // the second draw comes out as something else (the lit colours again): must be refused
// Low poly tube a -> b, shaded per vertex off the SMOOTH normal like the engine's vertex lighting: the colour has no
// facets, the depth buffer does.
static void Tube(const D3DXMATRIX& world, D3DXVECTOR3 a, D3DXVECTOR3 b, float ra, float rb, int sides, DWORD col, DWORD capCol = 0)
{
    D3DXVECTOR3 d = b - a; D3DXVec3Normalize(&d, &d);
    D3DXVECTOR3 up(0, 1, 0); if (fabsf(d.y) > 0.9f) up = D3DXVECTOR3(1, 0, 0);
    D3DXVECTOR3 u, w; D3DXVec3Cross(&u, &d, &up); D3DXVec3Normalize(&u, &u); D3DXVec3Cross(&w, &d, &u);
    D3DXVECTOR3 light = s_tubeLight; D3DXVec3Normalize(&light, &light);
    const auto lit = [&](D3DXVECTOR3 n, DWORD c) {
        D3DXVECTOR3 nw; D3DXVec3TransformNormal(&nw, &n, &world);
        if (s_tubeNormals && !s_gunTrueJunk) {
            D3DXVec3Normalize(&nw, &nw);
            const float (*B)[3] = s_tubeBasis;
            const sunsh::V wn = { B[0][0] * nw.x + B[1][0] * nw.y + B[2][0] * nw.z, B[0][1] * nw.x + B[1][1] * nw.y + B[2][1] * nw.z, B[0][2] * nw.x + B[1][2] * nw.y + B[2][2] * nw.z };
            const sunsh::V e = sunsh::EncodeNormal(wn) * s_gunTrueScale;
            const auto by = [](float v) { v = (std::min)((std::max)(v, 0.f), 1.f); return (DWORD)((s_gunTrueGamma ? sunsh::LinearToSrgb(v) : v) * 255.f + 0.5f); };
            return 0xFF000000 | (by(e.x) << 16) | (by(e.y) << 8) | by(e.z);
        }
        const float k = 0.5f + 0.5f * D3DXVec3Dot(&nw, &light), sh = 0.28f + 0.72f * k * sqrtf(k);
        const DWORD r = (DWORD)(((c >> 16) & 255) * sh), g = (DWORD)(((c >> 8) & 255) * sh), bl = (DWORD)((c & 255) * sh);
        return 0xFF000000 | (r << 16) | (g << 8) | bl;
    };
    std::vector<V> v;
    const auto put = [&](D3DXVECTOR3 p, DWORD c) { v.push_back(V{ p.x, p.y, p.z, c, 0.375f, 0.125f }); };   // one flat texel block
    for (int k = 0; k < sides; ++k) {
        const float a0 = k * 6.2831853f / sides, a1 = (k + 1) * 6.2831853f / sides;
        const D3DXVECTOR3 n0 = u * cosf(a0) + w * sinf(a0), n1 = u * cosf(a1) + w * sinf(a1);
        const D3DXVECTOR3 p00 = a + n0 * ra, p01 = a + n1 * ra, p10 = b + n0 * rb, p11 = b + n1 * rb;
        const DWORD c0 = lit(n0, col), c1 = lit(n1, col);
        put(p00, c0); put(p10, c0); put(p11, c1); put(p00, c0); put(p11, c1); put(p01, c1);
        if (capCol) {
            const DWORD ca = lit(d * -1.f, capCol), cb = lit(d, capCol);
            put(a, ca); put(p01, ca); put(p00, ca); put(b, cb); put(p10, cb); put(p11, cb);
        }
    }
    dev->SetTransform(D3DTS_WORLD, &world);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, (UINT)v.size() / 3, v.data(), sizeof(V));
}

// A player as the game draws one: half lambert off a light from above, so the far side is nearly as bright as the near.
static void Figure(const D3DXMATRIX& at)
{
    const D3DXVECTOR3 was = s_tubeLight;
    s_tubeLight = D3DXVECTOR3(0.f, -0.6f, 0.8f);
    const DWORD shirt = 0xFFB8403A, legs = 0xFF4A4038, skin = 0xFFD8A888;
    for (float side = -1.f; side <= 1.f; side += 2.f) {
        Tube(at, { 0.f, 6.f * side, 2.f }, { 0.f, 5.f * side, 38.f }, 4.5f, 5.5f, 8, legs, legs);
        Tube(at, { 3.f, 12.f * side, 38.f }, { 0.f, 11.f * side, 60.f }, 2.8f, 3.2f, 8, shirt, skin);
    }
    Tube(at, { 0.f, 0.f, 36.f }, { 0.f, 0.f, 63.f }, 9.5f, 10.5f, 10, shirt, shirt);
    Tube(at, { 0.f, 0.f, 63.f }, { 0.f, 0.f, 79.f }, 6.f, 6.5f, 8, skin, skin);
    s_tubeLight = was;
}

static std::function<void()> s_gunAsk;   // map mode: called where the engine draws its viewmodel
static void DrawGun(const Scene& s, double t)
{
    if (s_gunAsk) s_gunAsk();
    if (!s.gunDeg) return;
    SceneState(0.f, 0.1f);
    D3DXMATRIX id; D3DXMatrixIdentity(&id);
    const D3DXMATRIX p = Proj(VMFOV, VMN, VMF);
    dev->SetTransform(D3DTS_VIEW, &id); dev->SetTransform(D3DTS_PROJECTION, &p);
    if (s_gunReal) {
        // sniper rifle held like the game's: forearm from the lower right, wooden stock, barrel, scope with a dark ring.
        // Sizes on screen match a 1600x900 shot scaled to this frame: forearm sides ~60 px wide.
        using P = D3DXVECTOR3;
        D3DXMATRIX m; D3DXMatrixRotationZ(&m, (s.gunDeg(t) - 20.f) * 3.14159265f / 180.f);   // 20 = rest
        const auto parts = [&] {
        Tube(m, P(7.5f, -6.0f, 6.f),    P(3.2f, -2.9f, 12.5f), 1.7f,  1.3f,  10, 0xFFF0A868, 0xFFF0A868);   // right forearm, skin
        Tube(m, P(3.7f, -3.25f, 11.8f), P(2.6f, -2.5f, 13.6f), 1.55f, 1.5f,  10, 0xFF5A4030, 0xFF5A4030);   // glove
        Tube(m, P(-1.5f, -6.0f, 9.f),   P(0.7f, -2.3f, 16.f),  1.6f,  1.2f,  10, 0xFFF0A868, 0xFFF0A868);   // left forearm
        Tube(m, P(4.0f, -2.6f, 8.f),    P(0.2f, -1.4f, 19.f),  1.0f,  0.75f,  8, 0xFFB8682E, 0xFFB8682E);   // wood
        Tube(m, P(0.2f, -1.4f, 19.f),   P(-2.4f, -0.6f, 27.f), 0.35f, 0.35f,  8, 0xFF6C7074, 0xFF6C7074);   // barrel
        Tube(m, P(3.2f, -0.6f, 9.5f),   P(-0.3f, 0.3f, 18.f),  0.9f,  0.9f,   8, 0xFF8C7C44, 0xFF8C7C44);   // scope
        Tube(m, P(3.4f, -0.65f, 9.f),   P(3.2f, -0.6f, 9.5f),  1.2f,  1.2f,   8, 0xFF282828, 0xFF5A6670);   // ring + lens
        };
        parts();
        // the second draw, right behind the real one (direct frames only: a queued frame's gun is drawn at playback, the
        // functors would land in the wrong frame's queue)
        if (s_gunTrue && !s_queue && SunShadow_GunNormalsBegin()) {
            const Cam c = s.cam(t);
            Basis(c.ang, s_tubeBasis);
            DWORD op = 0; dev->GetTextureStageState(0, D3DTSS_COLOROP, &op);
            dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);   // the colour alone: the real one is drawn white
            s_tubeNormals = true; parts(); s_tubeNormals = false;
            dev->SetTextureStageState(0, D3DTSS_COLOROP, op);
            SunShadow_GunNormalsEnd();
        }
        return;
    }
    const D3DXMATRIX m = GunLocal(s.gunDeg(t));
    if (s_gunRound) {
        D3DXMATRIX tilt, turn, off, w; D3DXMatrixRotationX(&tilt, 1.1f);
        for (int part = 0; part < 2; ++part) for (int k = 0; k < 5; ++k) {   // 5 turned boxes = 10 flat sides
            const float r = part ? 1.5f : 1.0f, hw = r * 0.3249f, len = part ? 4.f : 9.f;   // tan(18 deg)
            const float a0[3] = { -hw, part ? 0.f : -6.f, -r }, a1[3] = { hw, len, r };
            D3DXMatrixRotationY(&turn, k * 0.628318f); D3DXMatrixTranslation(&off, 0.f, 0.f, part ? -2.8f : 0.f);
            w = turn * off * tilt * m;
            Box(a0, a1, part ? 0xFF808878 : 0xFFB07850, w, 1.f / 512.f);
        }
        return;
    }
    const float lo[3] = { -1.f, -2.f, -1.f }, hi[3] = { 1.f, 9.f, 1.f };
    Box(lo, hi, 0xFFF0B060, m, 1.f / 4.f);
    if (s_gunFin) { const float fl[3] = { -1.f, 5.f, -3.f }, fh[3] = { 1.f, 5.6f, -1.f }; Box(fl, fh, 0xFFF0B060, m, 1.f / 4.f); }
}

static void FeedBones(const Scene& s, double t)
{
    if (!s.gunDeg) return;
    const Cam c = s.cam(t);
    float b[3][3]; Basis(c.ang, b);
    const D3DXMATRIX m = GunLocal(s.gunDeg(t));

    static unsigned char hdr[0x100] = {};
    const int count = 3; memcpy(hdr + 0x9C, &count, 4);
    static int tag = 0;
    const void* state[1] = { hdr }; const void* model = &tag;
    float m2w[12], bones[3][12];
    for (int r = 0; r < 3; ++r) {
        for (int k = 0; k < 3; ++k) m2w[r * 4 + k] = b[k][r];      // gun space -> world
        m2w[r * 4 + 3] = c.org[r];
    }
    static const float along[3] = { 0.f, 4.f, 8.f };
    for (int i = 0; i < 3; ++i) {
        float loc[3][4];   // bone in gun space
        for (int r = 0; r < 3; ++r) {
            for (int k = 0; k < 3; ++k) loc[r][k] = m.m[k][r];
            loc[r][3] = m.m[3][r] + m.m[1][r] * along[i];
        }
        for (int r = 0; r < 3; ++r) for (int k = 0; k < 4; ++k)
            bones[i][r * 4 + k] = m2w[r*4] * loc[0][k] + m2w[r*4+1] * loc[1][k] + m2w[r*4+2] * loc[2][k] + (k == 3 ? m2w[r*4+3] : 0.f);
    }
    unsigned char info[0x50] = {};
    const float* mp = m2w; memcpy(info + 0x20, &model, 8); memcpy(info + 0x28, &mp, 8);
    FrameBlend_CollectBones(state, info, bones, true);
}

using Image = std::vector<float>;   // rgb 0..255
static Image Grab()
{
    dev->StretchRect(s_bb, nullptr, s_plain, nullptr, D3DTEXF_NONE);
    dev->GetRenderTargetData(s_plain, s_sys);
    Image o((size_t)W * H * 3);
    D3DLOCKED_RECT lr{}; s_sys->LockRect(&lr, nullptr, D3DLOCK_READONLY);
    for (int y = 0; y < H; ++y) {
        const unsigned char* r = (const unsigned char*)lr.pBits + y * lr.Pitch;
        for (int x = 0; x < W; ++x) for (int c = 0; c < 3; ++c) o[((size_t)y * W + x) * 3 + c] = r[x * 4 + 2 - c];
    }
    s_sys->UnlockRect();
    return o;
}
static void Save(const Image& im, const std::string& path)
{
    D3DLOCKED_RECT lr{}; s_sys->LockRect(&lr, nullptr, 0);
    for (int y = 0; y < H; ++y) {
        unsigned char* r = (unsigned char*)lr.pBits + y * lr.Pitch;
        for (int x = 0; x < W; ++x) {
            for (int c = 0; c < 3; ++c) r[x * 4 + 2 - c] = (unsigned char)std::clamp(im[((size_t)y * W + x) * 3 + c] + 0.5f, 0.f, 255.f);
            r[x * 4 + 3] = 255;
        }
    }
    s_sys->UnlockRect();
    D3DXSaveSurfaceToFileA(path.c_str(), D3DXIFF_PNG, s_sys, nullptr, nullptr);
}
static double Rms(const Image& a, const Image& b)
{
    double s = 0; for (size_t i = 0; i < a.size(); ++i) { const double d = a[i] - b[i]; s += d * d; }
    return sqrt(s / a.size());
}
static double Mean(const Image& a) { double s = 0; for (float f : a) s += f; return s / a.size(); }

static void FillSetup(unsigned char* vs, const Cam& c)
{
    const auto put = [&](size_t at, const void* p, size_t n) { memcpy(vs + at, p, n); };
    const int w = W, h = H; const float vmf = VMFOV, zn = ZN, zf = ZF, vn = VMN, vf = VMF;
    put(16, &w, 4); put(24, &h, 4); put(56, &c.fov, 4); put(60, &vmf, 4); put(64, c.org, 12); put(76, c.ang, 12);
    put(88, &zn, 4); put(92, &zf, 4); put(96, &vn, 4); put(100, &vf, 4);
}

static void Pace(double dt)   // old tree measures wall time
{
#ifdef FX_OLD
    static LARGE_INTEGER f{}, last{}; if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER n{}; do QueryPerformanceCounter(&n); while (last.QuadPart && double(n.QuadPart - last.QuadPart) / f.QuadPart < dt);
    last = n;
#else
    (void)dt;
#endif
}

// main thread half of a frame, in engine order
static void MainHalf(const Scene& s, double t, double wallDt)
{
    static unsigned char vs[0x200] = {};
    FillSetup(vs, s.cam(t));
    s_hasPlayer = (bool)s.playerY;
    if (s_hasPlayer) { const float o[3] = { 280.f, s.playerY(t), 0.f }; memcpy(s_player + g_offOrigin, o, 12); memcpy(s_playerAt, o, 12); }
    Pace(wallDt);
    ScreenFx_OnPostScreenSpaceEffects(vs);
}

// what the engine does with a batch of world faces, main thread: asks for its lightmap page
static int s_whiteFrames = 0;
static void WorldBatch() { if (!g_rtsMapLight) return; MapLight_FrameStart(); s_whiteFrames += MapLight_Page(&s_ctxObj, 3) == -2; }

// the moment between solid and see-through things: the pass asks the client for its view there
static unsigned char s_viewSetup[0x200];
static FakeObj s_viewObj;
static const void* __fastcall ViewSetup(void*) { return s_viewSetup; }
static void OpaqueMoment(const Cam& c)
{
    s_viewObj.slots[13] = (void*)&ViewSetup; g_viewRender = &s_viewObj;
    FillSetup(s_viewSetup, c);
    ScreenFx_OnOpaqueDone();
}
static Image RunFrames(const Scene& s, const std::vector<double>& times, double wallScale, bool queued, std::vector<Image>* each = nullptr)
{
    std::vector<void*> q[2]; size_t post[2] = {};   // post = how many the post slot queued
    for (size_t i = 0; i < times.size(); ++i) {
        const double t = times[i], dt = i ? t - times[i - 1] : 0.004;
        s_simDt = dt; s_simNow = t;
        dev->BeginScene();
        if (!queued) {
            g_matSystem = s_directCtx ? &s_mat : nullptr; s_queue = nullptr;
            WorldBatch();
            DrawWorld(s, t);
            if (g_rtsMapLight && !s_spriteHook) OpaqueMoment(s.cam(t));
            MainHalf(s, t, dt * wallScale);
            DrawGun(s, t); FeedBones(s, t);
            s_fade(nullptr, nullptr, nullptr);
        } else {
            // main thread one frame ahead of playback, as under mat_queue_mode 2
            g_matSystem = &s_mat;
            s_queue = &q[i & 1]; q[i & 1].clear();
            WorldBatch();
            if (g_rtsMapLight) OpaqueMoment(s.cam(t));
            MainHalf(s, t, dt * wallScale);
            post[i & 1] = q[i & 1].size();
            FeedBones(s, t);
            // gun pass dispatch is direct when the caller IS the present thread: pretend it is not
            std::thread([&] { s_fade(nullptr, nullptr, nullptr); }).join();
            if (i) {
                DrawWorld(s, times[i - 1]);
                const auto& r = q[(i - 1) & 1];
                const size_t n = post[(i - 1) & 1];
                for (size_t k = 0; k < n; ++k) RunFunctor(r[k]);
                DrawGun(s, times[i - 1]);
                for (size_t k = n; k < r.size(); ++k) RunFunctor(r[k]);
            }
        }
        dev->EndScene();
        if (each) each->push_back(Grab());
        if (i + 1 < times.size()) { ++g_presentCount; ScreenFx_NewFrame(); }
    }
    Image o = Grab();
    ++g_presentCount; ScreenFx_NewFrame();
    g_matSystem = nullptr;
    return o;
}

static Image Truth(const Scene& s, double t, double shutter)
{
    Image acc((size_t)W * H * 3, 0.f);
    const int N = 64;
    for (int k = 0; k < N; ++k) {
        const double at = t + shutter * ((k + 0.5) / N - 0.5);   // gather is centred on the frame
        dev->BeginScene(); DrawWorld(s, at); DrawGun(s, at); dev->EndScene();
        const Image f = Grab();
        for (size_t i = 0; i < acc.size(); ++i) acc[i] += f[i] / N;
    }
    return acc;
}
static Image Sharp(const Scene& s, double t) { dev->BeginScene(); DrawWorld(s, t); DrawGun(s, t); dev->EndScene(); return Grab(); }

static std::vector<double> Times(int n, std::initializer_list<double> dts)
{
    std::vector<double> o; double t = 1.0; size_t k = 0;
    for (int i = 0; i < n; ++i) { o.push_back(t); t += *(dts.begin() + (k++ % dts.size())); }
    return o;
}

// Sun runs: the fake world changes between them (roof on / off, beams), and the pass keeps what it traced per level.
static bool s_lampWorld = false;   // level with a light lump (harness_lamps.bsp in the out dir)
static bool s_sceneBsp = false;    // sun modes: s_root is our own out dir, level files may be written there
static bool s_noBrushes = false;   // -nofield: the level file holds no brushes, the pass knows nothing past the frame's rim (as before 2026-12-21)
static std::vector<unsigned char> s_lampBsp;   // WriteLampBsp's file, before the scene's brushes are added
// the workers of the real thing: here a job runs where it is handed in, so every run is the same
// (map mode: a level's light is minutes of one core, so four threads eat the queue; the caller still waits for all of it)
static bool s_jobPool = false;
namespace Jobs {
    int WorkerCount() { return s_jobPool ? 5 : 1; }
    void Submit(std::function<void()> fn)
    {
        static std::mutex lock; static std::deque<std::function<void()>> todo; static int busy = 0;
        static thread_local bool inPool = false;
        if (!s_jobPool) { fn(); return; }
        { std::lock_guard<std::mutex> g(lock); todo.push_back(std::move(fn)); }
        if (inPool) return;
        std::vector<std::thread> t;
        for (int i = 0; i < 4; ++i) t.emplace_back([] {
            inPool = true;
            for (;;) {
                std::function<void()> f;
                { std::lock_guard<std::mutex> g(lock); if (todo.empty()) { if (!busy) return; } else { f = std::move(todo.front()); todo.pop_front(); ++busy; } }
                if (!f) { std::this_thread::yield(); continue; }
                f(); f = nullptr;
                std::lock_guard<std::mutex> g(lock); --busy;
            }
        });
        for (auto& x : t) x.join();
    }
}
static void NewWorld()
{
    static int no = 0;
    ScreenFx_LevelShutdown();
    s_level = std::string(s_lampWorld ? "maps/lamps" : "maps/bare") + std::to_string(++no) + ".bsp";
    if (!s_sceneBsp) return;
    // what stands in this scene, as the map's brushes: the pass reads them like a real level's
    std::vector<BoxBrush> boxes;
    const auto add = [&](const float* lo, const float* hi) { BoxBrush b{}; memcpy(b.lo, lo, 12); memcpy(b.hi, hi, 12); boxes.push_back(b); };
    add(k_ground[0], k_ground[1]);
    if (!s_onlyFloor) for (int i = 0; i < 26; ++i) { float lo[3], hi[3]; RingBox(i, lo, hi); add(lo, hi); }
    if (s_hall) for (const auto& b : k_hallBox) add(b[0], b[1]);
    if (s_wall) add(s_wallBox[0], s_wallBox[1]);
    sunsh::SolidLumps l;
    const BoxBrush sky{ { -2500.f, -2500.f, -8.f }, { s_skyEndX, 2500.f, 600.f } };
    BoxLumps(boxes, l, 32, g_rtsMapLight ? &sky : nullptr);
    const std::vector<unsigned char> file = s_noBrushes ? (s_lampWorld ? s_lampBsp : std::vector<unsigned char>(1036, 0)) : BoxBsp(l, s_lampWorld ? s_lampBsp : std::vector<unsigned char>());
    FILE* f = fopen((s_root + (s_lampWorld ? "/harness_lamps.bsp" : "/harness_bare.bsp")).c_str(), "wb");
    if (f) { fwrite(file.data(), 1, file.size(), f); fclose(f); }
}

// A bsp that is only a header and LUMP_WORLDLIGHTS: point lamps, vrad's units (1 / d^2 falloff, strength e at 100 u),
// and the sun (emit_skylight, strength 2) unless the map is an overcast one. sky: its sky light too (emit_skyambient, 1 1 1.5)
struct LampAt { float x, y, z, e; };
static void WriteLampBsp(const std::string& dir, std::initializer_list<LampAt> lamps, bool sun = true, bool sky = false)
{
    std::vector<unsigned char> b(1036 + 88 * (lamps.size() + sun + sky), 0);
    const int ver = 20, lump[2] = { 1036, (int)(88 * (lamps.size() + sun + sky)) };
    memcpy(b.data(), "VBSP", 4); memcpy(b.data() + 4, &ver, 4); memcpy(b.data() + 8 + 16 * 15, lump, 8);
    size_t at = 1036;
    if (sun) {
        const float* col = s_mapSunCol; const float down[3] = { 0.f, 0.f, -1.f };
        const int type = 3;   // emit_skylight
        memcpy(b.data() + at + 12, col, 12); memcpy(b.data() + at + 24, down, 12); memcpy(b.data() + at + 40, &type, 4);
        at += 88;
    }
    if (sky) {
        const float col[3] = { 1.f, 1.f, 1.5f };
        const int type = 5;   // emit_skyambient
        memcpy(b.data() + at + 12, col, 12); memcpy(b.data() + at + 40, &type, 4);
        at += 88;
    }
    for (const LampAt& l : lamps) {
        const float pos[3] = { l.x, l.y, l.z }, k = l.e * 10000.f, col[3] = { k, k * 0.8f, k * 0.5f }, quad = 1.f;
        const int type = 1;   // emit_point
        memcpy(b.data() + at, pos, 12); memcpy(b.data() + at + 12, col, 12); memcpy(b.data() + at + 40, &type, 4); memcpy(b.data() + at + 72, &quad, 4);
        at += 88;
    }
    s_lampBsp = b;   // NewWorld writes it, with the scene's brushes
    (void)dir;
}

static Cam Look(float yaw, float y = 0.f) { return Cam{ { 4.f, yaw, 0.f }, { 0.f, y, 68.f }, 90.f }; }

static int Blur(const std::string& dir)
{
    int bad = 0;
    g_fbEnable = true;
    const double sh = g_fbShutter * 0.001;
    struct Case { const char* name; Scene s; std::vector<double> t; double wall; bool queued; };
    const auto fixed = [](double) { return Look(20.f); };
    const double hf = 1.0 / 60.0;
    // camera sampled off the frame clock: mouse counts land up to 1 ms early / late
    const auto noisy = [](double t) { const double e = 0.001 * sin(t * 9173.0); return Look(20.f + (float)((t + e) * 250.0)); };
    std::vector<Case> cases = {
        { "turn",       { [](double t) { return Look((float)(t * 250.0)); } }, Times(24, { 0.004 }), 1.0, false },
        { "flick",      { [](double t) { return Look((float)(t * 900.0)); } }, Times(24, { 0.004 }), 1.0, false },
        { "strafe",     { [](double t) { return Look(20.f, (float)(t * 900.0)); } }, Times(24, { 0.004 }), 1.0, false },
        { "player",     { fixed, nullptr, [](double t) { return 90.f + (float)((t - 1.1) * 1500.0); } }, Times(24, { 0.004 }), 1.0, false },
        { "gun_swing",  { fixed, [](double t) { return 30.f + (float)((t - 1.1) * 700.0); } }, Times(24, { 0.004 }), 1.0, false },
        { "gun_accel",  { fixed, [](double t) { return 40.f * sinf((float)(t * 38.0)); } }, Times(27, { 0.004 }), 1.0, false },
        { "turn_rough", { noisy }, Times(25, { 0.002, 0.007, 0.003, 0.004 }), 1.0, false },
        { "sweep_queued", { [](double t) { return Look(20.f + 14.f * sinf((float)(t * 60.0))); } }, Times(30, { 0.008 }), 1.0, true },
        { "gun_queued", { fixed, [](double t) { return 40.f * sinf((float)(t * 60.0)); } }, Times(30, { 0.008 }), 1.0, true },
        { "record_60fps_slow", { [](double t) { return Look((float)(t * 250.0)); } }, Times(12, { hf }), 3.0, false },
    };
    printf("%-18s %8s %8s %8s   (rms vs 64 true sub-frames, 0..255)\n", "case", "no blur", "blur", "left");
    for (auto& c : cases) {
        ScreenFx_LevelShutdown();
        const Image out = RunFrames(c.s, c.t, c.wall, c.queued);
        const double at = c.queued ? c.t[c.t.size() - 2] : c.t.back();
        const Image truth = Truth(c.s, at, sh), sharp = Sharp(c.s, at);
        const double a = Rms(sharp, truth), b = Rms(out, truth);
        printf("%-18s %8.2f %8.2f %7.0f%%\n", c.name, a, b, a > 0 ? 100.0 * b / a : 0.0);
        // multicore must draw what single thread draws: each queued pass with its OWN frame's numbers
        double pair = 0.0;
        if (c.queued) {
            ScreenFx_LevelShutdown();
            pair = Rms(out, RunFrames(c.s, { c.t.begin(), c.t.end() - 1 }, c.wall, false));
            printf("%-18s queued vs direct %.2f  %s\n", "", pair, pair < 0.05 ? "ok" : "FAIL");
        }
        bad += b > 0.6 * a || pair >= 0.05;
        Save(out, dir + "/" + c.name + "_blur.png");
        Save(truth, dir + "/" + c.name + "_truth.png");
    }
    return bad;
}

#ifndef FX_OLD
// everything a pass may touch, read back
struct Snap {
    DWORD rs[210], ss[8][14]; float c[224][4]; BOOL b[16]; void* tex[8]; void *ps, *vs, *decl, *rt, *ds, *ib, *vb; UINT off, stride; D3DVIEWPORT9 vp;
};
static void Take(Snap& s)
{
    memset(&s, 0, sizeof(s));
    for (int i = 7; i < 210; ++i) dev->GetRenderState((D3DRENDERSTATETYPE)i, &s.rs[i]);
    for (int u = 0; u < 8; ++u) for (int i = 1; i < 14; ++i) dev->GetSamplerState(u, (D3DSAMPLERSTATETYPE)i, &s.ss[u][i]);
    dev->GetPixelShaderConstantF(0, s.c[0], 224); dev->GetPixelShaderConstantB(0, s.b, 16);
    const auto id = [](IUnknown* p) { if (p) p->Release(); return (void*)p; };
    for (int u = 0; u < 8; ++u) { IDirect3DBaseTexture9* t = nullptr; dev->GetTexture(u, &t); s.tex[u] = id(t); }
    IDirect3DPixelShader9* ps = nullptr; dev->GetPixelShader(&ps); s.ps = id(ps);
    IDirect3DVertexShader9* vs = nullptr; dev->GetVertexShader(&vs); s.vs = id(vs);
    IDirect3DVertexDeclaration9* d = nullptr; dev->GetVertexDeclaration(&d); s.decl = id(d);
    IDirect3DSurface9* r = nullptr; dev->GetRenderTarget(0, &r); s.rt = id(r);
    r = nullptr; dev->GetDepthStencilSurface(&r); s.ds = id(r);
    IDirect3DIndexBuffer9* ib = nullptr; dev->GetIndices(&ib); s.ib = id(ib);
    IDirect3DVertexBuffer9* vb = nullptr; dev->GetStreamSource(0, &vb, &s.off, &s.stride); s.vb = id(vb);
    if (!s.vb) s.off = s.stride = 0;
    dev->GetViewport(&s.vp);
}
static int Leaks(const Snap& a, const Snap& b)
{
    int n = 0;
    const auto hit = [&](const char* what, int i) { if (n++ < 6) printf("    leak: %s %d\n", what, i); };
    for (int i = 0; i < 210; ++i) if (a.rs[i] != b.rs[i]) hit("render state", i);
    for (int u = 0; u < 8; ++u) for (int i = 0; i < 14; ++i) if (a.ss[u][i] != b.ss[u][i]) hit("sampler stage*100+state", u * 100 + i);
    for (int i = 0; i < 224; ++i) if (memcmp(a.c[i], b.c[i], 16)) hit("ps constant", i);
    for (int i = 0; i < 16; ++i) if (a.b[i] != b.b[i]) hit("ps bool", i);
    for (int i = 0; i < 8; ++i) if (a.tex[i] != b.tex[i]) hit("texture", i);
    if (a.ps != b.ps) hit("pixel shader", 0); if (a.vs != b.vs) hit("vertex shader", 0); if (a.decl != b.decl) hit("decl", 0);
    if (a.rt != b.rt) hit("render target", 0); if (a.ds != b.ds) hit("depth surface", 0);
    if (a.ib != b.ib) hit("index buffer", 0); if (a.vb != b.vb) hit("stream 0", 0);
    if (memcmp(&a.vp, &b.vp, sizeof(a.vp))) hit("viewport", 0);
    return n;
}

static int s_hookLeaks = 0;

static const float k_defHigh = g_rtsHighlight, k_defBounce = g_rtsBounce, k_defCorner = g_rtsCorners;
// Where must the shadow be? Sun at 45 deg travelling +y: height h on the player lands h further along y.
static int Sun(const std::string& dir)
{
    int bad = 0;
    s_onlyFloor = s_directCtx = true;
    float py = -40.f;
    Cam cam{ { 25.f, 0.f, 0.f }, { 60.f, 0.f, 120.f }, 90.f };
    Scene s = { [&](double) { return cam; }, nullptr, [&](double) { return py; } };
    const auto lum = [&](const Image& im, float x, float y, float z) {   // world point -> mean of a 3x3 pixel patch, 0..1
        float b[3][3]; Basis(cam.ang, b);
        const float o[3] = { x - cam.org[0], y - cam.org[1], z - cam.org[2] }, tx = tanf(cam.fov * 0.5f * 3.14159265f / 180.f), ty = tx * H / W;
        float v[3]; for (int i = 0; i < 3; ++i) v[i] = b[i][0] * o[0] + b[i][1] * o[1] + b[i][2] * o[2];
        const int px = (int)((0.5f + 0.5f * v[0] / (v[2] * tx)) * W), pyy = (int)((0.5f - 0.5f * v[1] / (v[2] * ty)) * H);
        if (v[2] <= 0 || px < 1 || pyy < 1 || px >= W - 1 || pyy >= H - 1) { printf("    point off screen\n"); ++bad; return -1.0; }
        double t = 0; for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) t += im[((size_t)(pyy + j) * W + px + i) * 3 + 1];
        return t / 9.0 / 255.0;
    };
    const auto check = [&](const char* what, double got, double lo, double hi) {
        const bool ok = got >= lo && got <= hi; bad += !ok;
        printf("  %-34s %.3f in %.2f..%.2f  %s\n", what, got, lo, hi, ok ? "ok" : "FAIL");
    };
    const auto run = [&](bool queued, double dt = 0.004) { NewWorld(); return RunFrames(s, Times(10, { dt }), 1.0, queued); };

    g_rtsLight = false;
    g_rtsEnable = g_rtsDebug = g_rtsSunManual = true; g_rtsSunPitch = 45.f; g_rtsSunYaw = 90.f; g_rtsGun = false; g_rtsContact = false;
    g_rtsSoftness = 6.f;
    Image im = run(false); Save(im, dir + "/sun_casters.png");
    check("umbra, chest height", lum(im, 280, py + 40, 0), 0.0, 0.08);
    check("umbra, near feet",    lum(im, 280, py + 22, 0), 0.0, 0.08);
    check("beside it, left",     lum(im, 280 - 26, py + 40, 0), 0.97, 1.0);
    check("beside it, right",    lum(im, 280 + 26, py + 40, 0), 0.97, 1.0);
    check("past the head",       lum(im, 280, py + 108, 0), 0.97, 1.0);
    check("sun side",            lum(im, 280, py - 30, 0), 0.97, 1.0);
    // side edge is x = 294 at every height: width of the 10..90 % band, near the feet and far
    const auto band = [&](float y) { double first = -1, last = -1; for (float x = 280; x < 310; x += 0.25f) { const double l = lum(im, x, y, 0); if (l > 0.1 && first < 0) first = x; if (l > 0.9) { last = x; break; } } return last - first; };
    const double nearW = band(py + 20), farW = band(py + 80);
    check("penumbra far / near", farW / (std::max)(nearW, 0.25), 1.6, 40.0);
    const Image qi = run(true);
    check("queued vs direct, rms", Rms(im, qi), 0.0, 0.0);

    // a wall of shade: no sun at the player -> no shadow (sky off = every sun ray hits)
    s_noSky = true; g_rtsIndoor = 0.f;
    im = run(false, 0.2); check("caster in the shade", lum(im, 280, py + 40, 0), 0.97, 1.0);
    g_rtsIndoor = 1.f;                          // overhead one instead: under him, not along the sun
    im = run(false, 0.2); Save(im, dir + "/sun_indoor.png");
    check("indoor, at the feet", lum(im, 280, py + 16, 0), 0.1, 0.75);
    check("indoor, down the sun", lum(im, 280, py + 55, 0), 0.97, 1.0);
    s_noSky = false; g_rtsIndoor = 0.5f;

    // lamps (the map's light lump): no sun anywhere, one lamp 100 u toward -y of the player and 150 up. His shadow
    // falls away from it, along +y, not under him.
    {
        WriteLampBsp(dir, { { 280.f, py - 100.f, 150.f, 2.f } });
        s_lampWorld = s_noSky = true; g_rtsIndoor = 1.f;
        im = run(false, 0.2); Save(im, dir + "/sun_lamp.png");
        check("lamp: shadow away from it", lum(im, 280, py + 50, 0), 0.0, 0.6);
        check("lamp: none toward it", lum(im, 280, py - 30, 0), 0.97, 1.0);
        check("lamp: none beside it", lum(im, 280 - 40, py + 50, 0), 0.97, 1.0);
        const Image lq = run(true, 0.2); check("lamp: queued vs direct, rms", Rms(im, lq), 0.0, 0.0);
        // the same lamp at a seventh of the strength: still one clear direction, but little light, so a faint shadow
        WriteLampBsp(dir, { { 280.f, py - 100.f, 150.f, 0.3f } });
        im = run(false, 0.2); check("dim lamp: faint shadow", lum(im, 280, py + 50, 0), 0.6, 0.95);
        // one more of the same strength on the other side: the sideways pulls cancel, what is left points down
        WriteLampBsp(dir, { { 280.f, py - 100.f, 150.f, 2.f }, { 280.f, py + 100.f, 150.f, 2.f } });
        im = run(false, 0.2);
        check("two lamps, opposite: none to the side", lum(im, 280, py + 50, 0), 0.9, 1.0);
        check("two lamps, opposite: under him", lum(im, 280, py + 16, 0), 0.0, 0.8);
        // the sun back on, the lamp weak (0.3 at 100 u): the sun wins, its shadow lies where it lay without lamps
        WriteLampBsp(dir, { { 280.f, py - 100.f, 150.f, 0.3f } });
        s_noSky = false;
        im = run(false, 0.2);
        check("weak lamp + sun: the sun's shadow", lum(im, 280, py + 40, 0), 0.0, 0.3);
        check("weak lamp + sun: beside it", lum(im, 280 - 26, py + 40, 0), 0.97, 1.0);
        // the map has a sun (2, overhead) and a sky light (1): the shadow is as deep as that map's baked ones,
        // ((1 + 0.15 * 2) / (1 + 1.15 * 2)) ^ (1 / 2.2) = 0.655 in green, not the menu's colour (0.12 at strength 0.65).
        // lit = what the mask leaves at that spot (the weak lamp's share, the soft rim): the colour only acts on the rest.
        {
            const double lit = lum(im, 280, py + 40, 0);
            WriteLampBsp(dir, { { 280.f, py - 100.f, 150.f, 0.3f } }, true, true);
            g_rtsDebug = false;
            g_rtsEnable = false; const Image none = run(false, 0.2); g_rtsEnable = true;
            im = run(false, 0.2); Save(im, dir + "/sun_mapshade.png");
            const double want = 1.0 - (1.0 - 0.655) * (1.0 - lit), old = 1.0 - (1.0 - 0.12) * 0.65 * (1.0 - lit);
            check("map shade: shadow, on / off", lum(im, 280, py + 40, 0) / lum(none, 280, py + 40, 0), want - 0.015, want + 0.015);
            check("map shade: beside it", lum(im, 280 - 26, py + 40, 0) / lum(none, 280 - 26, py + 40, 0), 0.97, 1.0);
            g_rtsMapShade = false; im = run(false, 0.2); g_rtsMapShade = true;
            check("map shade off: the menu's colour", lum(im, 280, py + 40, 0) / lum(none, 280, py + 40, 0), old - 0.015, old + 0.015);
            g_rtsDebug = true;
        }
        // a map whose lamps are known and that has no sun among them (overcast, night): open sky, but the shadow is the
        // sky's, soft and under him, not thrown along a sun that is not there. Contact shadows have no sun to block.
        WriteLampBsp(dir, { { 2000.f, 2000.f, 150.f, 0.3f } }, false);
        g_rtsSunManual = false; g_rtsContact = true; g_rtsBright = 0.f;
        im = run(false, 0.2); Save(im, dir + "/sun_overcast.png");
        check("overcast map: shadow under him", lum(im, 280, py + 16, 0), 0.1, 0.9);
        check("overcast map: none thrown", lum(im, 280, py + 60, 0), 0.97, 1.0);
        g_rtsSunManual = true; g_rtsContact = false;
        s_lampWorld = false; g_rtsIndoor = 0.5f;
    }

    g_rtsCasters = false; g_rtsContact = true; g_rtsBright = 0.f;
    im = run(false); Save(im, dir + "/sun_contact.png");
    check("contact, at the base", lum(im, 280, py + 19, 0), 0.0, 0.5);
    check("contact, out of reach", lum(im, 280, py + 60, 0), 0.97, 1.0);
    check("contact, sun side", lum(im, 280, py - 24, 0), 0.97, 1.0);
    // the complaint: sun shadows indoors. Roof over x > 150: the box stands under it, the eye (x 60) in the sun.
    // Judged per place, not at the eye: no sun there, so no sun shadow.
    s_roofSide = 1.f;  im = run(false); Save(im, dir + "/sun_contact_indoors.png");
    check("contact under a roof, eye in the sun", lum(im, 280, py + 19, 0), 0.97, 1.0);
    s_roofSide = -1.f; im = run(false);
    check("contact in the sun, eye under a roof", lum(im, 280, py + 19, 0), 0.0, 0.5);
    s_roofSide = 0.f;
    // grain: dots, over half shaded pixels. Same scene with the denoise off = known bad.
    const auto grain = [&](const Image& m) {
        double sum = 0; int n = 0;
        for (int y = 366; y < 440; ++y) for (int x = 640; x < 698; ++x) {   // floor beside the box, clear of its edge
            const auto v = [&](int i, int j) { return (double)m[((size_t)(y + j) * W + x + i) * 3 + 1]; };
            const double c = v(0, 0), a = c - (v(-1, 0) + v(1, 0)) * 0.5, b = c - (v(0, -1) + v(0, 1)) * 0.5;
            const double around = (v(-2, -2) + v(2, -2) + v(-2, 2) + v(2, 2) + v(-1, 0) + v(1, 0) + v(0, -1) + v(0, 1)) / 8.0;
            if (around < 13 || around > 242) continue;
            const double d = a * b > 0 ? (std::min)(fabs(a), fabs(b)) : 0.0; sum += d * d; ++n;   // a dot sticks out both ways, an edge only one
        }
        return n ? sqrt(sum / n) : 0.0;
    };
    const float softWas = g_rtsSoftness; g_rtsSoftness = 12.f;
    im = run(false); const double clean = grain(im); Save(im, dir + "/sun_contact_soft.png");
    g_rtsBlur = 0.f; g_rtsRays = 0; const double raw = grain(run(false)); g_rtsBlur = 1.f; g_rtsRays = 1; g_rtsSoftness = softWas;
    check("grain, raw rays (0..255)", raw, 10.0, 128.0); check("grain, denoised", clean, 0.0, 2.0);
    // sliders pushed to the end (a real saved config): long rays, huge sun
    g_rtsSoftness = 20.f; g_rtsContactLength = 256.f; g_rtsBlur = 3.f;
    im = run(false); Save(im, dir + "/sun_maxed.png"); check("grain, sliders maxed", grain(im), 0.0, 2.0);
    g_rtsSoftness = softWas; g_rtsContactLength = 24.f; g_rtsBlur = 1.f;

    // stock shadows hidden only while ours reach the screen
    g_rtsCasters = true;
    int hid = 0; for (int k = 0; k < 8; ++k) { run(false); hid += SunShadow_HidesStock(); }   // 8 ticks: the stamp may be newer than the clock read
    check("hides stock shadows, 8 of 8", hid, 8, 8);
    g_rtsEnable = false; check("off: gives them back", SunShadow_HidesStock(), 0, 0); g_rtsEnable = true;

    // no row of clean pixels inside the shade under the box (blur skip must see a 2 px shadow)
    g_rtsCasters = false; g_rtsContact = g_rtsDebug = true; g_rtsBright = 0.f; g_rtsSoftness = 12.f; im = run(false);
    int holes = 0;
    for (int x = 716; x < 780; ++x) for (int y = 408; y < 432; ++y) {
        const auto v = [&](int j) { return im[((size_t)(y + j) * W + x) * 3 + 1]; };
        holes += v(0) > v(-1) + 4.f && v(0) > v(1) + 4.f;
    }
    check("holes in the thin shadow", holes, 0, 0);
    if (s_verbose) {
        g_rtsBlur = 0.f; const Image raw0 = run(false); g_rtsBlur = 1.f;
        for (int y = 408; y < 428; ++y) { printf("row %d blur:", y); for (int x = 740; x < 780; x += 5) printf(" %3.0f", im[((size_t)y * W + x) * 3 + 1]); printf("   raw:"); for (int x = 740; x < 780; x += 5) printf(" %3.0f", raw0[((size_t)y * W + x) * 3 + 1]); printf("\n"); }
    }
    g_rtsCasters = true;

    // both over the real frame, for the eye
    g_rtsDebug = false; g_rtsCasters = true; g_rtsBright = 0.7f; g_rtsSoftness = 3.f;
    s_onlyFloor = false; Save(run(false), dir + "/sun_frame.png"); s_onlyFloor = true;

    // ---- light. Sun ahead at 40 deg coming at the eye: glint where the floor mirrors it, 120 / tan(40) = 143 u out.
    {
        const Cam was = cam; const auto ratio = [&](const Image& a, const Image& b, float x, float y, float z) { return lum(a, x, y, z) / (std::max)(lum(b, x, y, z), 0.01); };
        g_rtsCasters = g_rtsContact = false; s_onlyFloor = true; py = -9500.f;
        cam = Cam{ { 35.f, 0.f, 0.f }, { 0.f, 0.f, 120.f }, 90.f }; g_rtsSunPitch = 40.f; g_rtsSunYaw = 180.f;
        g_rtsLight = false; const Image dark = run(false);
        g_rtsLight = true; g_rtsBounce = g_rtsCorners = 0.f; im = run(false); Save(im, dir + "/light_highlight.png");
        const double at = ratio(im, dark, 143, 0, 0), away = ratio(im, dark, 143, 140, 0);
        check("highlight at the mirror spot", at, 1.1, 4.0); check("highlight, spot / off to the side", (at - 1.0) / (std::max)(away - 1.0, 0.01), 3.0, 1e6);
        g_rtsHighlight = 0.f; im = run(false); check("all light sliders 0 = untouched, rms", Rms(im, dark), 0.0, 0.6);

        // red box at (260, 0): the floor right in front of it turns redder, a far spot does not
        const auto redness = [&](const Image& m, float x, float y) {
            float b[3][3]; Basis(cam.ang, b); const float o[3] = { x - cam.org[0], y - cam.org[1], -cam.org[2] }, tx = 1.f, ty = tx * H / W;
            float v[3]; for (int i = 0; i < 3; ++i) v[i] = b[i][0] * o[0] + b[i][1] * o[1] + b[i][2] * o[2];
            const int cx = (int)((0.5f + 0.5f * v[0] / (v[2] * tx)) * W), cy = (int)((0.5f - 0.5f * v[1] / (v[2] * ty)) * H);
            double c[3] = {}; for (int j = -4; j <= 4; ++j) for (int i = -4; i <= 4; ++i) for (int k = 0; k < 3; ++k) c[k] += m[((size_t)(cy + j) * W + cx + i) * 3 + k];
            return (std::max)(c[0], c[2]) / (std::max)(c[1], 1.0);   // channel order agnostic: strongest of the two against green
        };
        // sunlit sand as bright as dustbowl's, default sliders, eye toward the sun: must not burn out or lift the whole frame
        {
            g_rtsHighlight = k_defHigh; g_rtsBounce = k_defBounce; g_rtsCorners = k_defCorner; s_floorCol = 0xFFFFDCA0;
            g_rtsLight = false; const Image sand = run(false); g_rtsLight = true; im = run(false); Save(im, dir + "/light_sand.png");
            const auto burnt = [](const Image& m) { int n = 0; for (float v : m) n += v >= 251.f; return 100.0 * n / m.size(); };
            check("bright sand: burnt channels, % more", burnt(im) - burnt(sand), -1.0, 0.5);
            check("bright sand: mean brightness", Mean(im) / Mean(sand), 0.95, 1.05);
            s_floorCol = 0xFFB0A890; g_rtsBounce = g_rtsCorners = 0.f;
        }
        g_rtsHighlight = 1.f; s_noSky = true; run(false, 0.2); run(false, 0.2); im = run(false, 0.2); s_noSky = false;   // roof overhead: glint mostly gone (follows over ~1 s)
        check("highlight under a roof / outside", (ratio(im, dark, 143, 0, 0) - 1.0) / (at - 1.0), 0.0, 0.6); g_rtsHighlight = 0.f;
        s_onlyFloor = false; cam = Cam{ { 20.f, 0.f, 0.f }, { 80.f, 0.f, 90.f }, 90.f }; g_rtsSunYaw = 0.f;
        g_rtsLight = false; const Image off = run(false); g_rtsLight = true; g_rtsBounce = 1.f; im = run(false); Save(im, dir + "/light_bounce.png");
        check("bounce: floor by the red box, redder", redness(im, 228, 0) / redness(off, 228, 0), 1.03, 2.0);
        // rays reach 160 u now (the wide spill of a ray traced frame): 54 u out it has faded, not gone. Out of reach of every box: nothing.
        check("bounce: 54 u out, share of what is at the box", (redness(im, 180, 0) / redness(off, 180, 0) - 1.0) / (redness(im, 228, 0) / redness(off, 228, 0) - 1.0), -0.1, 0.5);
        check("bounce: open floor, same", redness(im, 330, 200) / redness(off, 330, 200), 0.98, 1.02);
        g_rtsHighlight = k_defHigh; g_rtsBounce = k_defBounce; g_rtsCorners = k_defCorner;
        g_rtsCasters = g_rtsContact = true; py = -40.f;
        Save(run(false), dir + "/light_frame.png");
        const Image qd = run(false), qq = run(true); check("light, queued vs direct, rms", Rms(qd, qq), 0.0, 0.0);
        if (Rms(qd, qq) > 0) {   // where: a clue to which pass
            int n = 0, box[4] = { W, H, 0, 0 }; double top = 0;
            for (size_t i = 0; i < qd.size(); ++i) if (qd[i] != qq[i]) { const int x = (int)(i / 3 % W), y = (int)(i / 3 / W); ++n; top = (std::max)(top, (double)fabsf(qd[i] - qq[i])); box[0] = (std::min)(box[0], x); box[1] = (std::min)(box[1], y); box[2] = (std::max)(box[2], x); box[3] = (std::max)(box[3], y); }
            printf("    %d values differ, max %.0f, inside x %d..%d y %d..%d\n", n, top, box[0], box[2], box[1], box[3]);
        }
        cam = was; s_onlyFloor = true; g_rtsSunPitch = 45.f; g_rtsSunYaw = 90.f; py = -40.f; g_rtsLight = false;
    }

    // ---- cost: gpu timestamps around the post slot, 1280x720 (printed, not judged)
    for (int on = 0; on < 5; ++on) {
        g_rtsEnable = on != 0; g_rtsLight = on >= 2; g_rtsRays = on == 4 ? 2 : on == 3 ? 0 : 1; run(false);
        IDirect3DQuery9 *a = nullptr, *b = nullptr, *dj = nullptr, *fq = nullptr;
        dev->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &a); dev->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &b);
        dev->CreateQuery(D3DQUERYTYPE_TIMESTAMPDISJOINT, &dj); dev->CreateQuery(D3DQUERYTYPE_TIMESTAMPFREQ, &fq);
        std::vector<double> ms;
        g_matSystem = &s_mat; s_queue = nullptr;
        for (int k = 0; a && b && dj && fq && k < 150; ++k) {
            dev->BeginScene(); dj->Issue(D3DISSUE_BEGIN); DrawWorld(s, 1.0);
            a->Issue(D3DISSUE_END); MainHalf(s, 1.0, 0.004); b->Issue(D3DISSUE_END); fq->Issue(D3DISSUE_END); dj->Issue(D3DISSUE_END);
            dev->EndScene(); ++g_presentCount; ScreenFx_NewFrame();
            UINT64 ta = 0, tb = 0, hz = 0; BOOL bad_ = FALSE;
            while (a->GetData(&ta, 8, D3DGETDATA_FLUSH) == S_FALSE) {} while (b->GetData(&tb, 8, D3DGETDATA_FLUSH) == S_FALSE) {}
            while (fq->GetData(&hz, 8, D3DGETDATA_FLUSH) == S_FALSE) {} while (dj->GetData(&bad_, 4, D3DGETDATA_FLUSH) == S_FALSE) {}
            if (!bad_ && hz) ms.push_back(double(tb - ta) * 1000.0 / hz);
        }
        g_matSystem = nullptr;
        for (auto* p : { a, b, dj, fq }) if (p) p->Release();
        std::sort(ms.begin(), ms.end());
        if (!ms.empty()) printf("    gpu, post slot, %-9s %.3f ms (fastest tenth of %zu: other gpu work left out)\n", on == 4 ? "all, high" : on == 3 ? "all, low" : on == 2 ? "all, med" : on ? "shadows" : "off", ms[ms.size() / 10], ms.size());
    }
    g_rtsEnable = true; g_rtsLight = false; g_rtsRays = 1;

    // ---- gun: player between the eye and the sun shades it, nothing else on screen moves
    s.gunDeg = [](double) { return 20.f; };
    const auto gunPass = [&](Image& out) {   // mean over gun pixels, change outside them
        out = run(false);
        const Image off = [&] { g_rtsGun = false; Image o = run(false); g_rtsGun = true; return o; }();
        s.gunDeg = nullptr; g_rtsGun = false; const Image none = run(false); g_rtsGun = true; s.gunDeg = [](double) { return 20.f; };
        double on = 0, was = 0, other = 0; int n = 0;
        for (size_t i = 0; i < out.size(); i += 3) {
            const bool gun = fabsf(off[i] - none[i]) + fabsf(off[i + 1] - none[i + 1]) + fabsf(off[i + 2] - none[i + 2]) > 6.f;
            if (gun) { on += out[i + 1]; was += off[i + 1]; ++n; } else other = (std::max)(other, (double)fabsf(out[i + 1] - off[i + 1]));
        }
        printf("    gun pixels %d\n", n);
        if (n < 500) ++bad;
        return std::pair<double, double>(on / (std::max)(was, 1.0), other);
    };
    g_rtsGun = true; g_rtsGunLength = 0.f;      // catches caster shadows only
    // sun low behind the eye, player 60 u back toward it: at eye height 50 his shade comes from height 61 of 80
    g_rtsSunPitch = 10.f; g_rtsSunYaw = 0.f; py = 0.f;
    cam = Cam{ { 0.f, 0.f, 0.f }, { 340.f, 0.f, 50.f }, 90.f };
    auto g = gunPass(im); Save(im, dir + "/sun_gun_shaded.png");
    check("gun in a player's shadow", g.first, 0.2, 0.75); check("gun pass off the gun", g.second, 0.0, 1.0);
    cam.org[0] = 680.f; g_rtsLength = 100.f;
    g = gunPass(im); check("gun, player's shadow falls short", g.first, 0.995, 1.005);
    g_rtsLength = 1000.f; g_rtsGunLength = 8.f; g_rtsSunPitch = 45.f;
    g = gunPass(im); check("bare block has nothing to shade it", g.first, 0.99, 1.005);
    s_gunFin = true;                            // a fin toward the eye throws its shade down the block
    g = gunPass(im); Save(im, dir + "/sun_gun_self.png");
    check("fin shades the gun", g.first, 0.5, 0.97); check("gun pass off the gun", g.second, 0.0, 1.0);
    s_noSky = true; g = [&] { run(false, 0.2); return gunPass(im); }(); s_noSky = false;
    check("standing in shade: gun left alone", g.first, 0.99, 1.005);
    s_gunFin = false;

    // light on the gun: shows in the shade too (that was the complaint), stays off everything else
    s_gunRound = g_rtsLight = true; g_rtsSunYaw = 30.f; g_rtsSunPitch = 50.f; s_onlyFloor = false; cam = Cam{ { 5.f, 0.f, 0.f }, { 40.f, -20.f, 60.f }, 90.f };
    const auto gunOnly = [&](Image& a) {
        g_rtsGun = false; Image b = run(false, 0.2); g_rtsGun = true; a = run(false, 0.2);
        double d = 0; int n = 0; for (size_t i = 0; i < a.size(); i += 3) { const double e = fabs(a[i + 1] - b[i + 1]); if (e > 1.0) { d += e; ++n; } }
        return n ? d / n : 0.0;
    };
    { const double d = gunOnly(im); Save(im, dir + "/light_gun_sun.png"); check("gun light in the sun, mean change", d, 6.0, 90.0); }
    s_noSky = true; { const double d = gunOnly(im); Save(im, dir + "/light_gun_shade.png"); check("gun light in the shade, mean change", d, 4.0, 60.0); } s_noSky = false;
    g_rtsGun = false; Save(run(false, 0.2), dir + "/light_gun_off.png"); g_rtsGun = true;
    s_gunRound = false;

    g_rtsEnable = g_rtsSunManual = false; g_rtsContact = g_rtsGun = true; s_onlyFloor = s_directCtx = false;
    return bad;
}

// ==== sun shadows: what the eye sees ==========================================================
// The point checks above passed three versions that looked bad in game. These look at the picture the way the eye
// does: is the light on the gun smooth, does anything pulse between frames, does anything burn out.
static float LumAt(const Image& m, size_t px) { return 0.299f * m[px * 3] + 0.587f * m[px * 3 + 1] + 0.114f * m[px * 3 + 2]; }

// Frame `src` (camera `from`) as camera `to` sees it. Same eye, only turned: one warp fits every depth, and no light
// term depends on the turn. D3D9 puts pixel i at ndc 2i/W - 1.
static Image WarpTurn(const Image& src, const Cam& from, const Cam& to, std::vector<unsigned char>& ok)
{
    float bf[3][3], bt[3][3]; Basis(from.ang, bf); Basis(to.ang, bt);
    const float tx = tanf(to.fov * 0.5f * 3.14159265f / 180.f), ty = tx * H / W;
    Image o(src.size(), 0.f); ok.assign((size_t)W * H, 0);
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
        const float vx = (2.f * x / W - 1.f) * tx, vy = (1.f - 2.f * y / H) * ty;
        float w[3], a[3];
        for (int k = 0; k < 3; ++k) w[k] = bt[0][k] * vx + bt[1][k] * vy + bt[2][k];
        for (int k = 0; k < 3; ++k) a[k] = bf[k][0] * w[0] + bf[k][1] * w[1] + bf[k][2] * w[2];
        if (a[2] <= 0.01f) continue;
        const float sx = (a[0] / (a[2] * tx) + 1.f) * 0.5f * W, sy = (1.f - a[1] / (a[2] * ty)) * 0.5f * H;
        const int x0 = (int)floorf(sx), y0 = (int)floorf(sy);
        if (x0 < 0 || y0 < 0 || x0 >= W - 1 || y0 >= H - 1) continue;
        const float fx = sx - x0, fy = sy - y0;
        for (int c = 0; c < 3; ++c) {
            const auto at = [&](int i, int j) { return src[((size_t)(y0 + j) * W + x0 + i) * 3 + c]; };
            o[((size_t)y * W + x) * 3 + c] = (at(0, 0) * (1 - fx) + at(1, 0) * fx) * (1 - fy) + (at(0, 1) * (1 - fx) + at(1, 1) * fx) * fy;
        }
        ok[(size_t)y * W + x] = 1;
    }
    return o;
}

static std::vector<unsigned char> Grow(const std::vector<unsigned char>& m, int r, bool shrink)
{
    std::vector<unsigned char> t(m.size()), o(m.size());
    const unsigned char want = shrink ? 0 : 1;   // shrink: any 0 near wins. grow: any 1 near wins
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
        unsigned char v = !want;
        for (int i = std::max(x - r, 0); i <= std::min(x + r, W - 1); ++i) if (m[(size_t)y * W + i] == want) { v = want; break; }
        t[(size_t)y * W + x] = v;
    }
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
        unsigned char v = !want;
        for (int j = std::max(y - r, 0); j <= std::min(y + r, H - 1); ++j) if (t[(size_t)j * W + x] == want) { v = want; break; }
        o[(size_t)y * W + x] = v;
    }
    return o;
}

// What the pass ADDED to the gun (on - off), inside the gun and away from real edges of the model:
//   fine    a pixel against its 8 neighbours: hatch, dots, grain
//   streak  bend over 4 px each way: steps along the flat sides. The model's own shading is smooth there.
//           8 bit rounding of the two frames alone gives ~0.8; soft contact shade where parts meet adds to it.
//   dots    % of gun pixels, up to 2 px from an outline (the hatch sat near them), that stick out from left / right AND up / down
//   gain    brightness on / off        burnt  % of pixels a channel hit white, more than before
struct GunLook { double fine = 0, streak = 0, dots = 0, gain = 1, burnt = 0; int n = 0; std::vector<unsigned char> gun; };
static GunLook GunStats(const Image& on, const Image& off, const Image& none, const std::string& save)
{
    const size_t N = (size_t)W * H;
    GunLook g; g.gun.assign(N, 0);
    std::vector<unsigned char> edge(N, 0);
    std::vector<float> d(N);
    for (size_t i = 0; i < N; ++i) {
        g.gun[i] = fabsf(off[i * 3] - none[i * 3]) + fabsf(off[i * 3 + 1] - none[i * 3 + 1]) + fabsf(off[i * 3 + 2] - none[i * 3 + 2]) > 6.f;
        d[i] = LumAt(on, i) - LumAt(off, i);
    }
    for (int y = 1; y < H - 1; ++y) for (int x = 1; x < W - 1; ++x) {
        const size_t i = (size_t)y * W + x;
        edge[i] = fabsf(LumAt(off, i + 1) - LumAt(off, i - 1)) + fabsf(LumAt(off, i + W) - LumAt(off, i - W)) > 14.f;
    }
    const std::vector<unsigned char> in = Grow(g.gun, 8, true), near_ = Grow(edge, 14, false);   // 14: contact shade where two parts meet is a real edge
    const std::vector<unsigned char> in2 = Grow(g.gun, 3, true), line = Grow(edge, 2, false);   // the outline between two parts is a stair of single pixels by itself
    double fine = 0, streak = 0, lon = 0, loff = 0; int burnt = 0, all = 0, dots = 0, dotOf = 0;
    Image view(N * 3, 0.f);
    for (int y = 8; y < H - 8; ++y) for (int x = 8; x < W - 8; ++x) {
        const size_t i = (size_t)y * W + x;
        if (g.gun[i]) {
            ++all; lon += LumAt(on, i); loff += LumAt(off, i);
            for (int c = 0; c < 3; ++c) burnt += (on[i * 3 + c] >= 250.f) - (off[i * 3 + c] >= 250.f);
            for (int c = 0; c < 3; ++c) view[i * 3 + c] = 128.f + d[i] * 1.5f;
        }
        if (in2[i] && !line[i]) {
            const double a = d[i] - (d[i - 1] + d[i + 1]) * 0.5, b = d[i] - (d[i - W] + d[i + W]) * 0.5;
            dots += a * b > 0 && (std::min)(fabs(a), fabs(b)) > 1.5; ++dotOf;
        }
        if (!in[i] || near_[i]) continue;
        const double around = (d[i - 1] + d[i + 1] + d[i - W] + d[i + W] + d[i - W - 1] + d[i - W + 1] + d[i + W - 1] + d[i + W + 1]) / 8.0;
        const double f = d[i] - around, sx = d[i - 4] - 2.0 * d[i] + d[i + 4], sy = d[i - 4 * (size_t)W] - 2.0 * d[i] + d[i + 4 * (size_t)W];
        fine += f * f; streak += (std::max)(sx * sx, sy * sy); ++g.n;
    }
    if (g.n) { g.fine = sqrt(fine / g.n); g.streak = sqrt(streak / g.n); }
    if (all) { g.gain = lon / (std::max)(loff, 1.0); g.burnt = 100.0 * burnt / (all * 3.0); }
    if (dotOf) g.dots = 100.0 * dots / dotOf;
    if (!save.empty()) Save(view, save);   // grey = untouched, 1.5x: lines and dots show at a glance
    return g;
}

static const float k_defGunLight = g_rtsGunLight; static const float k_defEdge = g_rtsEdge;

static int SunLook(const std::string& dir)
{
    int bad = 0;
    const auto check = [&](const char* what, double got, double lo, double hi) {
        const bool ok = got >= lo && got <= hi; bad += !ok;
        printf("  %-40s %8.3f in %.2f..%.2f  %s\n", what, got, lo, hi, ok ? "ok" : "FAIL");
    };
    Cam cam{ { 5.f, 0.f, 0.f }, { 40.f, -20.f, 60.f }, 90.f };
    float py = -9500.f;
    std::function<Cam(double)> camAt = [&](double) { return cam; };
    Scene s = { [&](double t) { return camAt(t); }, [](double) { return 20.f; }, [&](double) { return py; } };
    const auto frames = [&](int n, double dt, std::vector<Image>* each = nullptr) { NewWorld(); return RunFrames(s, Times(n, { dt }), 1.0, false, each); };
    const auto run = [&] { return frames(10, 0.2); };
    const auto gunFn = s.gunDeg;

    printf("sun shadows, by eye\n");
    s_directCtx = true; s_onlyFloor = false; s_gunReal = true;
    g_rtsEnable = g_rtsSunManual = g_rtsLight = g_rtsCasters = g_rtsContact = true; g_rtsDebug = false;
    g_rtsSunYaw = 30.f; g_rtsSunPitch = 50.f; g_rtsGunLight = k_defGunLight;

    // form: does the light model the gun, or lie on it flat. The gain (on / off) smoothed over 9 px, its 90th
    // percentile against its 10th: 1 = every part gained alike, the gun reads as a cut-out. The game's own half
    // lambert leaves the far side nearly as bright as the near one; in game the gun "looked flat" (2026-12-21).
    const auto formOf = [&](const Image& on, const Image& off, const std::vector<unsigned char>& gun) {
        std::vector<float> gn;
        for (int y = 4; y < H - 4; y += 3) for (int x = 4; x < W - 4; x += 3) {
            if (!gun[(size_t)y * W + x]) continue;
            double a = 0, b = 0;
            for (int v = -4; v <= 4; ++v) for (int u = -4; u <= 4; ++u) {
                const size_t k = (size_t)(y + v) * W + (x + u);
                if (gun[k]) { a += LumAt(on, k) + 4.0; b += LumAt(off, k) + 4.0; }
            }
            gn.push_back((float)(a / b));
        }
        std::sort(gn.begin(), gn.end());
        return gn.size() > 100 ? (double)gn[gn.size() * 9 / 10] / gn[gn.size() / 10] : 0.0;
    };
    const auto maxDiff = [](const Image& a, const Image& b) { double m = 0; for (size_t i = 0; i < a.size(); ++i) m = (std::max)(m, (double)fabsf(a[i] - b[i])); return m; };

    // ---- the gun: light must lie on it smooth. Shadows off for the numbers (their edges are sharp on purpose).
    for (int shade = 0; shade < 2; ++shade) {
        s_noSky = shade != 0;
        const char* tag = shade ? "shade" : "sun";
        g_rtsGun = false; s.gunDeg = nullptr; const Image none = run(); s.gunDeg = gunFn; const Image off = run();
        g_rtsGun = true; const float len = g_rtsGunLength; g_rtsGunLength = 0.f; const Image on = run();
        const float high = g_rtsHighlight; g_rtsHighlight = 0.f; const Image flat = run(); g_rtsHighlight = high; g_rtsGunLength = len;
        const GunLook g = GunStats(on, off, none, dir + "/look_gun_" + tag + "_added.png");
        Save(off, dir + "/look_gun_" + tag + "_off.png"); Save(run(), dir + "/look_gun_" + tag + ".png");
        char what[64];
        if (g.n < 20000) { printf("    gun pixels judged: %d\n", g.n); ++bad; }
        snprintf(what, sizeof(what), "gun in the %s: hatch / dots", tag);          check(what, g.fine, 0.0, 0.35);
        snprintf(what, sizeof(what), "gun in the %s: dots, %% of its pixels", tag);  check(what, g.dots, 0.0, 0.05);
        snprintf(what, sizeof(what), "gun in the %s: streaks along sides", tag);   check(what, g.streak, 0.0, 1.6);
        snprintf(what, sizeof(what), "gun in the %s: brightness on / off", tag);   check(what, g.gain, shade ? 0.80 : 0.90, shade ? 1.12 : 1.40);
        snprintf(what, sizeof(what), "gun in the %s: burnt, %% more", tag);        check(what, g.burnt, -100.0, 0.3);
        snprintf(what, sizeof(what), "gun in the %s: light does something", tag);  check(what, fabs(g.gain - 1.0) * 100.0 + g.streak, 0.5, 1e9);
        // (off the smooth depth normals: no second draw of the gun here)
        snprintf(what, sizeof(what), "gun in the %s: form, gain p90 / p10", tag);  check(what, formOf(on, off, g.gun), shade ? 1.45 : 1.40, 2.2);   // before the key light modelled it: 1.22 sun, 1.27 shade
        // ---- the same with the gun's own normals: its second draw arrives (here at a scale of 0.45, gamma encoded).
        // The turn of the light now follows the model's real shape: across a barrel, from the top of the stock to its side.
        {
            s_gunTrue = true;
            g_rtsGunLength = 0.f; const Image onT = run(); g_rtsGunLength = len;
            const GunLook gt = GunStats(onT, off, none, dir + "/look_gun_" + tag + "_true_added.png");
            Save(run(), dir + "/look_gun_" + tag + "_true.png");
            snprintf(what, sizeof(what), "own normals, %s: they change the picture", tag);  check(what, maxDiff(onT, on), 4.0, 255.0);
            snprintf(what, sizeof(what), "own normals, %s: hatch / dots", tag);             check(what, gt.fine, 0.0, 0.35);
            // 0.05 for the depth normals. Here two parts that touch get different light (the scope's underside, the stock's
            // top), and on the stair steps of the edge between them a corner pixel "sticks out both ways": 0.05 %, not seen
            // in the picture (2026-12-21).
            snprintf(what, sizeof(what), "own normals, %s: dots, %% of its pixels", tag);   check(what, gt.dots, 0.0, 0.1);
            // 1.6 for the depth normals, where every line in the light is a fault. Here the light does draw lines: the edge
            // between the top of the stock and its side is one, and belongs there (look_gun_*_true.png, 2026-12-21: 1.5 .. 1.7).
            snprintf(what, sizeof(what), "own normals, %s: streaks along sides", tag);      check(what, gt.streak, 0.0, 2.0);
            snprintf(what, sizeof(what), "own normals, %s: brightness on / off", tag);      check(what, gt.gain, shade ? 0.80 : 0.90, shade ? 1.12 : 1.40);
            snprintf(what, sizeof(what), "own normals, %s: burnt, %% more", tag);           check(what, gt.burnt, -100.0, 0.3);
            snprintf(what, sizeof(what), "own normals, %s: form, gain p90 / p10", tag);     check(what, formOf(onT, off, gt.gun), 1.55, 2.6);   // 1.49 / 1.50 off the depth normals
            if (!shade) {
                // plain bytes at twice the scale: the fit finds both, the picture is the same
                s_gunTrueScale = 0.9f; s_gunTrueGamma = false; g_rtsGunLength = 0.f; const Image lin = run();
                // (not to the level: plain bytes are coarser in the dark half than gamma encoded ones, and a normal's small
                // components come out of a square root)
                check("own normals: plain bytes, other scale, same picture (max of 255)", maxDiff(lin, onT), 0.0, 12.0);
                // a second draw that is no picture of normals is refused: pixel for pixel the frame without it
                s_gunTrueScale = 0.45f; s_gunTrueGamma = true; s_gunTrueJunk = true; const Image junk = run(); s_gunTrueJunk = false;
                check("own normals: junk in the second draw is refused (max of 255)", maxDiff(junk, on), 0.0, 0.0);
                g_rtsGunLength = len;
            }
            s_gunTrue = false;
        }
        // highlights: the brightest 1 % of the gun must gain something the eye sees (in game the gun looked flat without),
        // sun or shade, and stay far from a mirror
        {
            std::vector<float> up;
            for (size_t i = 0; i < g.gun.size(); ++i) if (g.gun[i]) up.push_back(LumAt(on, i) - LumAt(flat, i));
            std::sort(up.begin(), up.end());
            const double top = up.empty() ? 0.0 : up[up.size() * 99 / 100];
            snprintf(what, sizeof(what), "gun in the %s: highlight, top 1 %% (of 255)", tag);  check(what, top, shade ? 8.0 : 14.0, 60.0);
        }
    }
    s_noSky = false;

    // ---- the world: bright outdoors must not burn, a dark room must not turn grainy or grey
    {
        const auto worldPair = [&](const char* tag, double lo, double hi, double grainMax) {
            s.gunDeg = nullptr; py = -40.f; cam = Cam{ { 20.f, 0.f, 0.f }, { 80.f, 0.f, 90.f }, 90.f };
            g_rtsEnable = false; const Image off = run(); g_rtsEnable = true; const Image on = run();
            Save(off, dir + "/look_" + tag + "_off.png"); Save(on, dir + "/look_" + tag + ".png");
            int burnt = 0; double grain = 0; int n = 0;
            for (size_t i = 0; i < on.size(); ++i) burnt += (on[i] >= 251.f) - (off[i] >= 251.f);
            for (int y = 2; y < H - 2; ++y) for (int x = 2; x < W - 2; ++x) {
                const size_t i = (size_t)y * W + x;
                // as a gain on the frame (128 = a mid grey pixel, as the turning check does): shade multiplies the floor's own
                // grainy texture, and the plain difference counted that texture as our grain, more of it the deeper the shade
                const auto d = [&](size_t k) { return 128.0 * ((double)LumAt(on, k) + 16.0) / ((double)LumAt(off, k) + 16.0); };
                const double a = d(i) - (d(i - 1) + d(i + 1)) * 0.5, b = d(i) - (d(i - W) + d(i + W)) * 0.5;
                const double v = a * b > 0 ? (std::min)(fabs(a), fabs(b)) : 0.0;   // a dot sticks out both ways
                grain += v * v; ++n;
            }
            char what[64];
            snprintf(what, sizeof(what), "%s: burnt channels, %% more", tag);   check(what, 100.0 * burnt / on.size(), -100.0, 0.3);
            snprintf(what, sizeof(what), "%s: mean brightness on / off", tag);  check(what, Mean(on) / Mean(off), lo, hi);
            // limits = what a frame with no grain to the eye (x3 crop of the gain, 2026-12-21) reads + 15 %: the number also
            // holds the 8 bit rounding of every pixel the pass touched, more of them and darker ones since the shade went deep
            snprintf(what, sizeof(what), "%s: grain in what was added", tag);   check(what, sqrt(grain / n), 0.0, grainMax);
        };
        s_floorCol = 0xFFFFDCA0; worldPair("outdoor", 0.90, 1.05, 0.34);
        s_floorCol = 0xFF4A423A; s_dim = 0.35f; s_noSky = true; worldPair("indoor", 0.85, 1.05, 0.28);
        // a corridor: the shade of its walls must seat things, not take the light out of the whole room (lightmaps hold that already)
        s_hall = true; worldPair("hall", 0.90, 1.02, 0.51); s_hall = false;
        s_floorCol = 0xFFB0A890; s_dim = 1.f; s_noSky = false;
    }

    // ---- nothing moves: every frame the same
    {
        s.gunDeg = gunFn; py = -40.f; cam = Cam{ { 12.f, 10.f, 0.f }, { 60.f, 0.f, 80.f }, 90.f };
        for (int k = 0; k < 5; ++k) run();   // eases from the scene before settle first (the slowest follows over ~1 s)
        std::vector<Image> v; frames(20, 1.0 / 120.0, &v);
        double worst = 0; int n = 0, box[4] = { W, H, 0, 0 };
        for (size_t k = 13; k < v.size(); ++k) for (size_t i = 0; i < v[k].size(); ++i) {
            const double e = fabsf(v[k][i] - v[k - 1][i]);
            if (e > 0) { const int x = (int)(i / 3 % W), y = (int)(i / 3 / W); ++n; box[0] = (std::min)(box[0], x); box[1] = (std::min)(box[1], y); box[2] = (std::max)(box[2], x); box[3] = (std::max)(box[3], y); }
            worst = (std::max)(worst, e);
        }
        if (n) printf("    standing still: %d values changed, inside x %d..%d y %d..%d\n", n, box[0], box[2], box[1], box[3]);
        check("standing still: frame to frame, max", worst, 0.0, 1.0);          // one 8 bit step: a slow ease landing, not flicker
        check("standing still: values that moved at all", n, 0.0, 200.0);      // of 2.7 million a frame
    }

    // ---- a player walks 300 u/s at 120 fps and the eye rides along: over a flat floor the shadow mask is the same
    // picture every frame. Whatever differs is the shadow swimming or blinking.
    {
        const auto playerWas = s.playerY;
        s.gunDeg = nullptr; s_onlyFloor = true; g_rtsDebug = true; g_rtsLight = false;
        camAt = [](double t) { return Cam{ { 25.f, 0.f, 0.f }, { 60.f, 300.f * (float)(t - 1.0), 120.f }, 90.f }; };
        s.playerY = [](double t) { return -40.f + 300.f * (float)(t - 1.0); };
        std::vector<Image> v; frames(40, 1.0 / 120.0, &v);
        double worst = 0, sum = 0; size_t n = 0; int big = 0;
        for (size_t k = 12; k < v.size(); ++k) for (size_t i = 1; i < v[k].size(); i += 3) {
            const double e = fabsf(v[k][i] - v[k - 1][i]);
            worst = (std::max)(worst, e); sum += e; ++n; big += e > 4.0;
        }
        Save(v.back(), dir + "/look_walk_mask.png");
        check("walking player: mask frame to frame, max", worst, 0.0, 16.0);          // of 255, at the shadow's rim: the tile is resampled
        check("walking player: pixels moving > 4, a frame", big / 28.0, 0.0, 40.0);   // of 0.9 million
        check("walking player: mask frame to frame, mean", sum / n, 0.0, 0.02);
        s.playerY = playerWas; s_onlyFloor = false; g_rtsDebug = false; g_rtsLight = true; camAt = [&](double) { return cam; };
    }

    // ---- turning, 36 deg / s at 120 fps: what the pass added must ride along with the picture
    {
        s.gunDeg = nullptr; py = -40.f;
        camAt = [](double t) { return Cam{ { 14.f + 5.f * (float)(t - 1.0), 8.f + 36.f * (float)(t - 1.0), 0.f }, { 60.f, 0.f, 90.f }, 90.f }; };
        const std::vector<double> ts = Times(22, { 1.0 / 120.0 });
        std::vector<Image> on, off;
        g_rtsEnable = false; frames(22, 1.0 / 120.0, &off); g_rtsEnable = true; frames(22, 1.0 / 120.0, &on);
        double sum = 0, base = 0, worst = 0, gsum = 0; size_t n = 0, big = 0;
        Image worstView;
        for (size_t k = 12; k < ts.size(); ++k) {
            Image d0(on[k].size()), d1(on[k].size()), g0(on[k].size()), g1(on[k].size());
            for (size_t i = 0; i < d0.size(); ++i) { d0[i] = on[k - 1][i] - off[k - 1][i]; d1[i] = on[k][i] - off[k][i]; }
            // the same as a gain on the frame (128 = a mid grey pixel): light that takes the surface's colour has the texture in
            // it, and the texture's own resampling with it. In the gain it cancels, what is left is ours.
            for (size_t i = 0; i < g0.size(); ++i) { g0[i] = 128.f * (on[k - 1][i] + 16.f) / (off[k - 1][i] + 16.f); g1[i] = 128.f * (on[k][i] + 16.f) / (off[k][i] + 16.f); }
            std::vector<unsigned char> okg; const Image wg = WarpTurn(g0, camAt(ts[k - 1]), camAt(ts[k]), okg);
            std::vector<unsigned char> ok, ok2;
            const Image w = WarpTurn(d0, camAt(ts[k - 1]), camAt(ts[k]), ok), wo = WarpTurn(off[k - 1], camAt(ts[k - 1]), camAt(ts[k]), ok2);
            double fs = 0; size_t fn = 0;
            Image view(on[k].size(), 0.f);
            for (int y = 40; y < H - 40; ++y) for (int x = 40; x < W - 40; ++x) {
                const size_t i = (size_t)y * W + x;
                if (!ok[i]) continue;
                for (int c = 0; c < 3; ++c) {
                    const double e = d1[i * 3 + c] - w[i * 3 + c], b = off[k][i * 3 + c] - wo[i * 3 + c];
                    fs += e * e; base += b * b; view[i * 3 + c] = 128.f + (float)e * 8.f;
                    const double ge = g1[i * 3 + c] - wg[i * 3 + c]; gsum += ge * ge; big += fabs(e) > 2.0;
                }
                ++fn;
            }
            sum += fs; n += fn;
            if (fn && sqrt(fs / (fn * 3.0)) > worst) { worst = sqrt(fs / (fn * 3.0)); worstView = view; }
        }
        printf("    turning: the frame itself moves %.3f against its own warp (texture resampling, not us)\n", sqrt(base / (n * 3.0)));
        // 0.45 / 0.6 until the bounce got its long reach (2026-12-21): 2.4 times the light added, rms 0.43 -> 0.56. The count
        // below stayed (0.30 -> 0.31 %): the rise is rounding over a larger lit area, not more shimmer. Deeper shade the same
        // day: rms 0.47 -> 0.64, count 0.22 -> 0.33 %.
        check("turning: added light vs its warp, rms", sqrt(sum / (n * 3.0)), 0.0, 0.75);
        check("turning: worst frame", worst, 0.0, 0.8);
        printf("    turning: gain vs its warp %.3f rms\n", sqrt(gsum / (n * 3.0)));
        // two frames rounded to 8 bit differ by up to a level wherever anything was added, flicker or not. Past 2 levels it is ours.
        // 0.4 until the shade went deep (2026-12-21, 0.22 -> 0.53 %): what is off sits on the boxes' outlines and the thin seat
        // lines at far boxes' feet (look_turn_flicker.png), where a sharper, darker shade meets the warp's own resampling.
        // The corridor lost 6 times the light it did before, this count grew 2.4 times.
        check("turning: values off by > 2 levels, %", 100.0 * big / (n * 3.0), 0.0, 0.6);
        if (!worstView.empty()) Save(worstView, dir + "/look_turn_flicker.png");   // grey = steady, 8x
        Save(on.back(), dir + "/look_turn.png");
        camAt = [&](double) { return cam; };
    }

    // ---- a player in the sun, seen from the side: his far side must go into shade (the game's half lambert leaves it
    // nearly as bright as the near one, and he looks pasted on), the near side must stay as it was
    {
        s.gunDeg = nullptr; s_figure = true; s_floorCol = 0xFFFFDCA0;
        const float yawWas = g_rtsSunYaw;
        g_rtsSunYaw = 100.f;   // the light travels to the left of the picture
        cam = Cam{ { 6.f, 14.f, 0.f }, { 175.f, -150.f, 62.f }, 90.f };
        py = -9500.f; g_rtsEnable = false; const Image none = run();
        py = -120.f; const Image off = run(); g_rtsEnable = true; const Image on = run();
        Save(off, dir + "/look_player_off.png"); Save(on, dir + "/look_player.png");
        double cx = 0; size_t n = 0;
        std::vector<unsigned char> is((size_t)W * H, 0);
        for (size_t i = 0; i < is.size(); ++i)
            if (fabsf(off[i * 3] - none[i * 3]) + fabsf(off[i * 3 + 1] - none[i * 3 + 1]) + fabsf(off[i * 3 + 2] - none[i * 3 + 2]) > 30.f) { is[i] = 1; cx += i % W; ++n; }
        cx /= (std::max)(n, (size_t)1);
        double nearOn = 0, nearOff = 0, farOn = 0, farOff = 0;
        for (size_t i = 0; i < is.size(); ++i) {
            if (!is[i]) continue;
            const double x = (double)(i % W) - cx;
            if (x > 4.0) { nearOn += LumAt(on, i); nearOff += LumAt(off, i); }
            if (x < -4.0) { farOn += LumAt(on, i); farOff += LumAt(off, i); }
        }
        if (n < 3000) { printf("    player pixels judged: %zu\n", n); ++bad; }
        check("player: far side, brightness on / off", farOn / (std::max)(farOff, 1.0), 0.55, 0.80);   // 0.90 without the mark on the caster's own pixels
        check("player: near side, brightness on / off", nearOn / (std::max)(nearOff, 1.0), 0.90, 1.10);
        s_figure = false; s_floorCol = 0xFFB0A890; g_rtsSunYaw = yawWas; py = -40.f; cam = Cam{ { 12.f, 10.f, 0.f }, { 60.f, 0.f, 80.f }, 90.f };
    }

    // ---- the frame's rim: turn the eye 24 deg and the things at the rim were in the middle a moment ago. The shade
    // they had there must still be on them: rays that leave the frame used to find nothing, so shade thinned out
    // toward the rim and grew back as a thing came into view.
    {
        s.gunDeg = nullptr; py = -40.f;
        const float bounceWas = g_rtsBounce, highWas = g_rtsHighlight;
        g_rtsBounce = g_rtsHighlight = 0.f;   // shade alone: it is the part that goes missing
        s_hall = true;
        double tooMuch = 0;
        const auto rim = [&](float edge, const char* file) {
            const float was = g_rtsEdge; g_rtsEdge = edge;
            double kept = 0, full = 0, keptMid = 0, fullMid = 0, over = 0; size_t n = 0;
            for (int side = -1; side <= 1; side += 2) {
                // in the corridor, eye at head height: its walls and their creases leave the frame right next to the eye
                const Cam a{ { 12.f, 0.f, 0.f }, { 300.f, 10.f, 68.f }, 90.f }, b{ { 12.f, 24.f * side, 0.f }, { 300.f, 10.f, 68.f }, 90.f };
                Image d[2];
                for (int v = 0; v < 2; ++v) {
                    cam = v ? b : a;
                    g_rtsEnable = false; const Image off = run(); g_rtsEnable = true; const Image on = run();
                    d[v].resize(on.size()); for (size_t i = 0; i < on.size(); ++i) d[v][i] = on[i] - off[i];
                    if (v && side > 0 && file) Save(on, dir + file);
                }
                Image mid((size_t)W * H * 3, 0.f);   // a's middle: what was known in full there
                for (int y = H / 6; y < H - H / 6; ++y) for (int x = W / 6; x < W - W / 6; ++x) for (int c = 0; c < 3; ++c) mid[((size_t)y * W + x) * 3 + c] = 1.f;
                std::vector<unsigned char> ok, ok2;
                const Image w = WarpTurn(d[0], a, b, ok), wm = WarpTurn(mid, a, b, ok2);
                Image lost((size_t)W * H * 3, 128.f);   // grey = as it was in the middle, dark = shade gone, bright = shade new (x8)
                for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
                    const size_t i = (size_t)y * W + x;
                    if (!ok[i] || wm[i * 3] < 0.999f) continue;
                    const double was_ = -LumAt(w, i), now = -LumAt(d[1], i);                      // shade = light taken away
                    for (int c = 0; c < 3; ++c) lost[i * 3 + c] = (float)(std::min)((std::max)(128.0 + (now - was_) * 8.0, 0.0), 255.0);
                    if (x <= W / 10 || x >= W - W / 10) over += (std::max)(now - (std::max)(was_, 0.0), 0.0);   // every rim pixel, shaded before or not
                    if (was_ < 2.0) continue;
                    const double k = (std::min)((std::max)(now, 0.0), was_);
                    if (x > W / 10 && x < W - W / 10) { if (x > W * 3 / 10 && x < W * 7 / 10) { fullMid += was_; keptMid += k; } continue; }   // b's rim only
                    full += was_; kept += k; ++n;
                }
                if (side > 0 && file) Save(lost, dir + "/look_rim_lost.png");
            }
            g_rtsEdge = was;
            printf("    rim, rays reach %.2f past it: %zu shaded pixels, %.1f %% of their shade kept (middle of the frame: %.1f %%), %.1f %% shade too much\n", edge, n, 100.0 * kept / (std::max)(full, 1.0), 100.0 * keptMid / (std::max)(fullMid, 1.0), 100.0 * over / (std::max)(full, 1.0));
            tooMuch = over / (std::max)(full, 1.0);
            return n > 500 ? kept / full : -1.0;
        };
        const double cut = rim(0.f, nullptr), cutMuch = tooMuch, kept = rim(k_defEdge, "/look_rim.png");
        // and no shade made up there: the frame's rim must not read as a dark border
        check("rim: shade added that the middle did not have", tooMuch - cutMuch, -1.0, 0.03);
        // not 100: what stood past the rim and was never in view (the floor under a wall's foot, below the frame) stays unknown
        // 0.74 until the map's own brushes were asked past the rim (2026-12-21: 0.746 -> 0.968, -nofield still gives the old number)
        check("rim: shade kept after a turn", kept, s_noBrushes ? 0.74 : 0.90, 1.0);
        check("rim: more than with rays cut at the rim", kept - cut, 0.025, 1.0);
        s_hall = false;
        g_rtsBounce = bounceWas; g_rtsHighlight = highWas; cam = Cam{ { 12.f, 10.f, 0.f }, { 60.f, 0.f, 80.f }, 90.f };
    }

    // ---- the gun beside a wall: the map's own shape says a wall stands 24 u to the right of the eye, whether the frame
    // shows it or not, and the gun gets less of the light from all around. In the open only its underside does (the ground).
    if (!s_noBrushes) {
        py = -9500.f; g_rtsGun = true;
        const auto gunGain = [&](bool hall, const Cam& at) {
            s_hall = hall; cam = at;
            s.gunDeg = nullptr; const Image none = run(); s.gunDeg = gunFn;
            const float edge = g_rtsEdge; g_rtsEdge = 0.f; const Image flat = run(); g_rtsEdge = edge; const Image on = run();   // edge 0 = nothing known past the frame
            double a = 0, b = 0; size_t n = 0;
            for (size_t i = 0; i < (size_t)W * H; ++i)
                if (fabsf(flat[i * 3] - none[i * 3]) + fabsf(flat[i * 3 + 1] - none[i * 3 + 1]) + fabsf(flat[i * 3 + 2] - none[i * 3 + 2]) > 6.f) { a += LumAt(on, i); b += LumAt(flat, i); ++n; }
            if (hall) { Save(on, dir + "/look_gun_wall.png"); Save(flat, dir + "/look_gun_wall_off.png"); }
            s_hall = false;
            return n > 20000 ? a / (std::max)(b, 1.0) : -1.0;
        };
        const double open = gunGain(false, Cam{ { 5.f, 0.f, 0.f }, { 40.f, -20.f, 60.f }, 90.f });
        const double wall = gunGain(true, Cam{ { 5.f, 0.f, 0.f }, { 600.f, -36.f, 60.f }, 90.f });
        check("gun in the open: world shape on / off", open, 0.93, 1.0);
        check("gun 24 u from a wall: world shape on / off", wall, 0.75, open - 0.02);
        s.gunDeg = nullptr; py = -40.f; cam = Cam{ { 12.f, 10.f, 0.f }, { 60.f, 0.f, 80.f }, 90.f };
    }

    // ---- walking 300 u/s under thin beams (8 u wide, 232 u overhead): the eye's own sun ray is cut again and again.
    // The floor in view has no beam shade on it, so what the pass adds there must not pulse.
    {
        s_bars = true; s_onlyFloor = true; py = -9500.f; g_rtsSunPitch = 40.f; g_rtsSunYaw = 180.f;
        camAt = [](double t) { return Cam{ { 35.f, 0.f, 0.f }, { 0.f, 300.f * (float)(t - 1.0), 120.f }, 90.f }; };
        const int n = 150;   // 1.25 s, 375 u: four beams
        std::vector<Image> on, off, gon;
        s.gunDeg = nullptr;
        g_rtsEnable = false; frames(n, 1.0 / 120.0, &off); g_rtsEnable = true; frames(n, 1.0 / 120.0, &on);
        std::vector<double> add;
        for (int k = 30; k < n; ++k) { double a = 0; for (size_t i = 0; i < (size_t)W * H; ++i) a += fabsf(LumAt(on[k], i) - LumAt(off[k], i)); add.push_back(a / ((double)W * H)); }
        const double hi = *std::max_element(add.begin(), add.end()), lo = *std::min_element(add.begin(), add.end());
        printf("    walking: light added to the floor, mean per pixel %.3f .. %.3f\n", lo, hi);
        check("walking under beams: world light swing", (hi - lo) / (std::max)(hi, 0.05), 0.0, 0.12);

        // the gun does sit in that shade for a few frames: a soft dip is right, a blink is not
        s.gunDeg = gunFn;
        g_rtsGun = false; const Image goff = frames(4, 1.0 / 120.0); s.gunDeg = nullptr; const Image none = frames(4, 1.0 / 120.0); s.gunDeg = gunFn; g_rtsGun = true;
        frames(n, 1.0 / 120.0, &gon);
        std::vector<double> lum;
        for (int k = 30; k < n; ++k) {
            double a = 0; size_t c = 0;
            for (size_t i = 0; i < (size_t)W * H; ++i)
                if (fabsf(goff[i * 3] - none[i * 3]) + fabsf(goff[i * 3 + 1] - none[i * 3 + 1]) + fabsf(goff[i * 3 + 2] - none[i * 3 + 2]) > 6.f) { a += LumAt(gon[k], i); ++c; }
            lum.push_back(a / (std::max)(c, (size_t)1));
        }
        double step = 0; for (size_t k = 1; k < lum.size(); ++k) step = (std::max)(step, fabs(lum[k] - lum[k - 1]));
        const double ghi = *std::max_element(lum.begin(), lum.end()), glo = *std::min_element(lum.begin(), lum.end());
        printf("    walking: gun brightness %.2f .. %.2f of 255\n", glo, ghi);
        check("walking under beams: gun, biggest step, %", 100.0 * step / ghi, 0.0, 0.5);
        check("walking under beams: gun, whole swing, %", 100.0 * (ghi - glo) / ghi, 0.0, 6.0);
        s_bars = false; s_onlyFloor = false; camAt = [&](double) { return cam; };
    }

    s_gunReal = false; s_directCtx = false; g_rtsEnable = g_rtsSunManual = false; g_rtsSunPitch = 50.f; g_rtsSunYaw = 0.f;
    return bad;
}

// gpu cost at this frame size (-size WxH): world passes at the post slot, gun passes at the fade slot
// The map's light replaced. The scene's textures are the frame; what is checked is the light laid on them.
static void* __fastcall PropSelf(void* p) { return p; }
static void* __fastcall PropGet(void* mgr, int i);
static FakeObj s_propObj, s_propRend, s_propMgrObj;
static void* s_propPad[16] = {};   // the renderable: vtable first, the alpha byte at 0x34
static const float k_propLo[3] = { 560, -260, 120 }, k_propHi[3] = { 640, -180, 140 };   // a board in the air, seen by nobody but the sun
static bool s_propBad = false;
static void* __fastcall PropGet(void*, int i) { return i == 0 ? &s_propObj : nullptr; }
static void* __fastcall PropRend(void*) { return s_propPad; }
static int __fastcall PropDraw(void*, int)
{
    D3DXMATRIX v, p;
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) { v.m[c][r] = s_mtx[0][r][c]; p.m[c][r] = s_mtx[1][r][c]; }
    Record([=] {
        IDirect3DStateBlock9* sb = nullptr; dev->CreateStateBlock(D3DSBT_ALL, &sb);
        D3DVIEWPORT9 vp; dev->GetViewport(&vp);
        dev->SetVertexShader(nullptr); dev->SetPixelShader(nullptr); dev->SetFVF(k_fvf);
        dev->SetRenderState(D3DRS_LIGHTING, FALSE); dev->SetRenderState(D3DRS_ZENABLE, TRUE); dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE); dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        dev->SetTransform(D3DTS_VIEW, &v); dev->SetTransform(D3DTS_PROJECTION, &p);
        D3DXMATRIX id; D3DXMatrixIdentity(&id);
        Box(k_propLo, k_propHi, 0xFFFFFFFF, id, 1.f / 16.f);
        sb->Apply(); sb->Release();
        dev->SetViewport(&vp);
        if (s_propBad) { vp.Width = vp.Height = 64; dev->SetViewport(&vp); }
    });
    return 1;
}
static int s_fogMode = 0; static float s_fogTo = 0.f;
static int __fastcall FogMode(void*) { return s_fogMode; }
static void __fastcall FogDist(void*, float* a, float* b, float* z) { *a = 0.f; *b = s_fogTo; *z = 0.f; }
static void __fastcall FogCol(void*, unsigned char* c) { c[0] = c[1] = c[2] = 128; }

// The driver may force anti aliasing off for a program it does not know (NVIDIA control panel): the device says 4, the
// pictures have none. Seen by counting samples. A copy of this exe named csgo.exe gets it.
static bool s_realMsaa = false;
static void SeeMsaa(int msaa)
{
    IDirect3DQuery9* q = nullptr;
    if (FAILED(dev->CreateQuery(D3DQUERYTYPE_OCCLUSION, &q))) return;
    IDirect3DStateBlock9* sb = nullptr; dev->CreateStateBlock(D3DSBT_ALL, &sb);
    struct { float x, y, z, w; } v[3] = { { 0, 0, 0, 1 }, { 200, 0, 0, 1 }, { 0, 200, 0, 1 } };
    dev->BeginScene(); dev->SetFVF(D3DFVF_XYZRHW); dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE); dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    q->Issue(D3DISSUE_BEGIN); dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, v, 16); q->Issue(D3DISSUE_END); dev->EndScene();
    DWORD n = 0; while (q->GetData(&n, 4, D3DGETDATA_FLUSH) == S_FALSE) {}
    q->Release(); if (sb) { sb->Apply(); sb->Release(); }
    s_realMsaa = n > 30000;
    if (msaa) printf("msaa %d asked: %s\n", msaa, s_realMsaa ? "real" : "NOT REAL, the driver turned it off for this exe name (copy it to csgo.exe)");
}

static int SunMap(const std::string& dir)
{
    int bad = 0;
    static int viewId = 0;
    s_jobPool = true;
    MapLight_SetViewId(&viewId);
    s_propMgrObj.slots[4] = (void*)&PropGet; s_propObj.slots[0] = (void*)&PropSelf; s_propObj.slots[5] = (void*)&PropRend;
    s_propPad[0] = s_propRend.slots; s_propRend.slots[10] = (void*)&PropDraw; s_propRend.slots[12] = FadeBlob(); s_propMgr = &s_propMgrObj;
    static FakeObj s_modelInfo; g_modelInfo = &s_modelInfo;
    s_modelInfo.slots[9] = (void*)&ModelType; s_modelInfo.slots[12] = (void*)&ModelGlass; s_modelInfo.slots[13] = (void*)&ModelTwoPass;
    s_ctxObj.slots[47] = (void*)&FogMode; s_ctxObj.slots[139] = (void*)&FogDist; s_ctxObj.slots[52] = (void*)&FogCol;
    Cam cam{ { 25.f, 0.f, 0.f }, { 60.f, 0.f, 120.f }, 90.f };
    float py = -40.f;
    const Scene s = { [&](double) { return cam; }, nullptr, [&](double) { return py; } };
    const auto spot = [&](const Image& im, float x, float y, float z, int c = 1) {   // linear light of a 5x5 patch, -1 = not in view
        float b[3][3]; Basis(cam.ang, b);
        const float o[3] = { x - cam.org[0], y - cam.org[1], z - cam.org[2] }, tx = tanf(cam.fov * 0.5f * 3.14159265f / 180.f), ty = tx * H / W;
        float v[3]; for (int i = 0; i < 3; ++i) v[i] = b[i][0] * o[0] + b[i][1] * o[1] + b[i][2] * o[2];
        const int px = (int)((0.5f + 0.5f * v[0] / (v[2] * tx)) * W), q = (int)((0.5f - 0.5f * v[1] / (v[2] * ty)) * H);
        if (v[2] <= 0 || px < 2 || q < 2 || px >= W - 2 || q >= H - 2) return -1.0;
        double t = 0; for (int j = -2; j <= 2; ++j) for (int i = -2; i <= 2; ++i) t += pow(im[((size_t)(q + j) * W + px + i) * 3 + c] / 255.0, 2.2);
        return t / 25.0;
    };
    const auto check = [&](const char* what, double got, double lo, double hi) {
        const bool ok = got >= lo && got <= hi; bad += !ok;
        printf("  %-44s %.3f in %.3f..%.3f  %s\n", what, got, lo, hi, ok ? "ok" : "FAIL");
    };
    const auto run = [&](bool queued = false, int n = 8) { return RunFrames(s, Times(n, { 0.02 }), 1.0, queued); };
    s_directCtx = s_lampWorld = true; s_onlyFloor = true;     // open ground first, the hall after it
    s_floorCol = 0xFF707070;                 // room for light over 1
    g_rtsGun = false; g_rtsLight = false; g_rtsContact = false; g_rtsHideStock = false; g_rtsDebug = false; g_rtsSoftness = 2.f;
    g_rtsMapLight = true; g_rtsEnable = false;
    WriteLampBsp(dir, { { 700.f, 0.f, 100.f, 0.8f } }, true, true);   // sun 2 straight down, sky 1 1 1.5, a lamp in the hall
    NewWorld();
    const Image tex = run(false, 2); Save(tex, dir + "/map_textures.png");
    g_rtsEnable = true;
    s_whiteFrames = 0;
    const ULONGLONG t0 = GetTickCount64();
    Image im = run(false, 12); Save(im, dir + "/map_lit.png");
    printf("    bake on one thread + 12 frames: %.1f s, %d of 12 frames white. %s\n", (GetTickCount64() - t0) / 1000.0, s_whiteFrames, MapLight_Status());
    check("white frames, once it is ready", s_whiteFrames, 4, 11);
    const auto gain = [&](const Image& a, float x, float y, float z, int c = 1) { return spot(a, x, y, z, c) / spot(tex, x, y, z, c); };
    const double open_ = gain(im, 150, -100, 0);
    check("open floor: sun 2 + sky 1", open_, 2.6, 3.5);
    check("  its blue: sun 2 + sky 1.5", gain(im, 150, -100, 0, 2), 3.0, 4.2);
    const double under = gain(im, 280, py, 0) , shade = gain(im, 600, -220, 0);
    check("under the board (static prop): no sun", shade / open_, 0.2, 0.6);
    check("player: the game's own light stays", spot(im, 280 - 14, py, 60) / spot(tex, 280 - 14, py, 60), 0.35, 1.03);
    (void)under;

    // he walks out of the picture: the floor beside him does not change
    g_rtsLight = true; g_rtsBounce = 0.f; g_rtsHighlight = 0.f;
    im = run();
    const Cam was = cam;
    struct P { float x, y; } const at[4] = { { 262, py }, { 280, py + 22 }, { 262, py + 18 }, { 250, py + 6 } };
    double in[4]; for (int i = 0; i < 4; ++i) in[i] = gain(im, at[i].x, at[i].y, 0);
    Save(im, dir + "/map_player_in.png");
    cam.ang[0] = 55.f;                       // looks down: his feet at the frame's top, most of him past it
    g_rtsEnable = false; const Image tex2 = run(false, 2); g_rtsEnable = true;
    im = run(); Save(im, dir + "/map_player_out.png");
    for (int i = 0; i < 4; ++i) {
        const double a = spot(im, at[i].x, at[i].y, 0), b = spot(tex2, at[i].x, at[i].y, 0);
        char what[64]; snprintf(what, sizeof(what), "floor by the player, he left the view (%d)", i);
        if (a >= 0) check(what, a / b / in[i], 0.85, 1.15); else printf("    spot %d not in view\n", i);
    }
    cam = was; g_rtsLight = false;

    im = run();
    const Image q = run(true); check("queued vs direct, rms", Rms(im, q), 0.0, s_realMsaa ? 0.005 : 0.0);   // 8 samples: two direct runs differ by as much (0.0015)
    g_rtsSunBright = 0.f; Image d = run();
    check("sun 0: open floor", gain(d, 150, -100, 0), 0.6, 1.5);
    check("sun 0: player follows", spot(d, 280 - 14, py, 60) / spot(im, 280 - 14, py, 60), 0.2, 0.9);
    g_rtsSunBright = 1.f; g_rtsMapBright = 0.5f; d = run();
    check("brightness 0.5: open floor", gain(d, 150, -100, 0) / open_, 0.45, 0.55);
    g_rtsMapBright = 1.f; g_rtsSkyTint[0] = g_rtsSkyTint[1] = 0.f; d = run();
    check("sky tinted blue: green under the board", gain(d, 600, -220, 0) / shade, 0.0, 0.6);
    g_rtsSkyTint[0] = g_rtsSkyTint[1] = 1.f;

    // A prop half faded by distance is drawn after the moment things are relit, so while they are it is made solid. Gone stays gone.
    {
        // A model with one see-through part (train cart) is drawn after that moment too, all of it. Two pass = its solid parts are not.
        const FakeModel cart{ 3, true, false }, solid{ 3, false, false }, brush{ 1, true, false }, sprite{ 2, true, false }, marked{ 3, true, true };
        const auto two = [&](const FakeModel* m) { return s_twoPass ? (s_twoPass(g_modelInfo, m) ? 1.0 : 0.0) : -1.0; };
        const auto fade = [&](uint8_t to) { s_fadeTo = to; if (s_propFade) s_propFade(s_propPad); return (double)((uint8_t*)s_propPad)[0x34]; };
        run(); MapLight_FrameStart();   // nothing changed against the map's light: its fade may stay
        check("half faded prop, light as the map's: the game's own fade", fade(100), 100, 100);
        check("  cart with glass, light as the map's: one pass", two(&cart), 0, 0);
        g_rtsSunBright = 0.5f; run(); MapLight_FrameStart();   // the engine builds its lists right after this
        check("cart with glass, things relit: two passes", two(&cart), 1, 1);
        check("  no glass / a sprite / no model: as the engine says", two(&solid) + two(&sprite) + two(nullptr), 0, 0);
        check("  a door with a window: two passes", two(&brush), 1, 1);
        check("  marked by its maker: stays", two(&marked), 1, 1);
        check("half faded prop, things relit: solid", fade(100), 255, 255);
        check("  faded away: stays away", fade(0), 0, 0);
        check("  the engine's distance factor is back", *(float*)(s_fadeBlob + 0x1A8), 0.75, 0.75);
        g_rtsMapLight = false; run(); MapLight_FrameStart();
        check("  map light off: the game's own fade", fade(100), 100, 100);
        check("  map light off: cart in one pass", two(&cart), 0, 0);
        g_rtsMapLight = true; g_rtsSunBright = 1.f; run(false, 14);
    }

    // Grass and a static prop with glass: written to in the game's own memory, so what was there must come back to the byte
    {
        s_grass.vt[7] = (void*)&LeafData; s_grass.vt[13] = (void*)&LeafGroup;
        s_grass.Fast(0, 150, -100, 1, 255, 255, 255); s_grass.Fast(4, 600, -220, 1, 150, 150, 181);   // open floor / under the board
        for (int i : { 1, 2, 3 }) s_grass.Fast(i, 150, -100, 1, 255, 255, 255);
        *(int*)(s_grass.list + 8) = 5; *(void**)(s_grass.list + 16) = s_grass.x4;
        const float at[3] = { 150, -100, 1 }; const uint8_t lit[4] = { 192, 192, 224, 2 };              // 3 3 3.5
        for (auto& o : s_grass.old) { memcpy(o + 16, at, 12); memcpy(o + 40, lit, 4); }
        s_grass.old[0][44] = 2 | 1 << 2; s_grass.old[1][44] = 2;
        s_grass.Point(s_grass.x4, s_grass.old, 2);
        const FakeGrass own = s_grass;
        const auto same = [&] { return !memcmp(own.x4, s_grass.x4, sizeof(own.x4)) && !memcmp(own.old, s_grass.old, sizeof(own.old)) ? 1.0 : 0.0; };
        Grass_SetSystem(s_grass.sys, &s_grass.leafs);
        const FakeModel cart{ 3, true, false };
        uint8_t* const prop = (uint8_t*)s_propPad; uint8_t keep[0x48]; memcpy(keep, prop, sizeof(keep));
        const auto group = [&](uint8_t to) { s_grass.group = -1; s_fadeTo = to; if (s_propFade) s_propFade(prop); return (double)s_grass.group; };
        *(const void**)(prop + 0x28) = &cart; *(uint16_t*)(prop + 0x40) = 7;
        run(); MapLight_FrameStart();
        check("grass, light as the map's: not touched", same(), 1, 1);
        check("static prop with glass, light as the map's: one pass", group(255), 8, 8);
        g_rtsSunTint[0] = 0.f; run(); MapLight_FrameStart();              // teal
        check("grass in a teal sun: red", s_grass.Color(0)[0], 60, 230);
        check("  its green stays", s_grass.Color(0)[1], 250, 255);
        check("  the older kind: red under green", s_grass.old[0][40] / (double)s_grass.old[0][41], 0.1, 0.6);
        check("  in the shade: red as it was", s_grass.Color(4)[0], 135, 160);
        check("  a detail model: not ours", !memcmp(own.old[1], s_grass.old[1], 56), 1, 1);
        check("  bytes past the tufts: not touched", !memcmp(own.x4[1] + 84, s_grass.x4[1] + 84, 44) && !memcmp(own.x4, s_grass.x4, 80), 1, 1);
        check("static prop with glass, things relit: two passes", group(255), 9, 9);
        g_rtsMapLight = false; run(); MapLight_FrameStart();
        check("grass, map light off: every byte back", same(), 1, 1);
        check("static prop with glass, map light off: one pass", group(255), 8, 8);
        g_rtsMapLight = true; run(false, 14); check("  on again: ours again", same(), 0, 0);
        Grass_Show(false); check("grass on eject: every byte back", same(), 1, 1);
        run(); check("  (ours once more)", same(), 0, 0);
        g_matEpoch.fetch_add(1); memset(s_grass.x4, 0xAB, sizeof(s_grass.x4)); memset(s_grass.old, 0xAB, sizeof(s_grass.old));   // the map is gone, its memory someone else's
        Grass_Show(false);
        int hit = 0; for (uint8_t x : s_grass.x4[0]) hit += x != 0xAB; for (uint8_t x : s_grass.old[0]) hit += x != 0xAB;
        check("grass, the map changed: nothing written", hit, 0, 0);
        s_grass.Point(nullptr, nullptr, 0); memcpy(prop, keep, sizeof(keep));
        g_rtsSunTint[0] = 1.f; run(false, 14);
    }

    // An orange sun made white: the same strength, no colour of its own
    {
        s_mapSunCol[1] = 1.f; s_mapSunCol[2] = 0.4f;
        WriteLampBsp(dir, { { 700.f, 0.f, 100.f, 0.8f } }, true, true); NewWorld(); d = run(false, 14);
        const double r0 = gain(d, 150, -100, 0, 0), g0 = gain(d, 150, -100, 0, 1), b0 = gain(d, 150, -100, 0, 2);
        g_rtsSunWhite = true; d = run(false, 14); Save(d, dir + "/map_white_sun.png");
        const double r1 = gain(d, 150, -100, 0, 0), g1 = gain(d, 150, -100, 0, 1), b1 = gain(d, 150, -100, 0, 2);
        g_rtsSunWhite = false;
        check("orange sun: red over green", r0 / g0, 1.35, 1.65);
        check("  pure white: red over green", r1 / g1, 0.95, 1.05);
        check("  as bright as before", (0.299 * r1 + 0.587 * g1 + 0.114 * b1) / (0.299 * r0 + 0.587 * g0 + 0.114 * b0), 0.9, 1.1);
        s_mapSunCol[1] = s_mapSunCol[2] = 2.f;
        WriteLampBsp(dir, { { 700.f, 0.f, 100.f, 0.8f } }, true, true); NewWorld(); run(false, 14);
    }

    // No sky over a place = no sun in it, whatever else is or is not in the way: vrad's sun ray must end at the sky. The sun's
    // map once held only walls, so a room whose roof was not in it (at the map's rim) was sunlit (2026-12-23). Here the sky
    // ends at x 520 and nothing stands over the floor past it.
    {
        s_skyEndX = 520.f; NewWorld(); d = run(false, 14); Save(d, dir + "/map_no_sky.png");
        check("sky still over it: sun as before", gain(d, 150, -100, 0) / open_, 0.95, 1.05);
        check("no sky over it: no sun", gain(d, 620, 150, 0) / open_, 0.0, 0.6);   // the sun alone is 0.67 of it. Left: the sky seen sideways, past its end
        s_skyEndX = 2500.f; NewWorld(); run(false, 14);
    }

    // A shadow takes the light it stands in and ends at the first wall. The harness's rays know no walls, like a caster whose
    // own rays slip past one: the pixel decides. Sun 45 deg along +y, he at y -40, the wall at y -14 .. -6: his shadow would
    // run to y 54 on the floor behind it, where the wall's own shade lies and only the sky lights.
    {
        const bool casters = g_rtsCasters; const float soft = g_rtsSoftness;
        g_rtsCasters = true; g_rtsSunManual = true; g_rtsSunPitch = 45.f; g_rtsSunYaw = 90.f;
        NewWorld(); im = run(false, 14); Save(im, dir + "/map_caster_open.png");
        check("sun caster: shadow on the sunlit floor", gain(im, 280, 10, 0) / gain(im, 330, 10, 0), 0.25, 0.6);   // sky 1 of sun 1.41 + sky 1
        check("  blue, as only the sky is left", (gain(im, 280, 10, 0, 2) / gain(im, 330, 10, 0, 2)) / (gain(im, 280, 10, 0) / gain(im, 330, 10, 0)), 1.1, 2.0);
        // A thing the game lit (he: a model, like a prop) standing in the sun keeps that light: nothing of ours may lie on its
        // sunlit top, with every shadow kind switched on.
        {
            const auto top = [&](const Image& a) { return spot(a, 280, py, 80) / spot(tex, 280, py, 80); };
            printf("    thing in the sun, top face / as the game lit it: casters only %.3f\n", top(im));
            g_rtsContact = true; g_rtsLight = true;
            const Image all = run(false, 14); Save(all, dir + "/map_thing_sun.png");
            // (the sun stands 45 deg off the map's own overhead one here: his top swaps 2 + sky 1 for 1.41 + 1 = 0.80)
            check("thing under the moved sun: top = ours for the map's, no more", top(all), 0.72, 0.88);
            // neither sun lands on the side turned away: only a caster's own shade side is on it (0.58, as "player: far side")
            check("  the side turned away: its own shade, no more", spot(all, 280, py + 14.f, 50) / spot(tex, 280, py + 14.f, 50), 0.5, 0.75);
            g_rtsContact = false; g_rtsLight = false;
        }
        // The same for a flat dark thing lying on bright sunlit ground (a track's plate, a rail): as the user's game has it set
        {
            const float lo_[3] = { -40, -40, 0 }, hi_[3] = { 40, 40, 5 };
            memcpy(s_plo, lo_, 12); memcpy(s_phi, hi_, 12); s_pcol = 0xFF303034;
            const float cl = g_rtsContactLength, co = g_rtsCorners, bo = g_rtsBounce, st = g_rtsStrength, so = g_rtsSoftness, hl = g_rtsHighlight; const int ra = g_rtsRays;
            g_rtsEnable = false; const Image flatTex = run(false, 2); g_rtsEnable = true;
            const auto top = [&](const Image& a, float x, float y) { return spot(a, 280 + x, py + y, 5) / spot(flatTex, 280 + x, py + y, 5); };
            const auto show = [&](const char* what, const Image& a) { printf("    flat dark thing, top / as the game lit it, %-28s middle %.3f  sun edge %.3f  far edge %.3f  side %.3f\n", what, top(a, 0, 0), top(a, 0, -30), top(a, 0, 30), top(a, -30, 0)); };
            Image f0 = run(false, 14); show("casters only:", f0);
            g_rtsContact = true; g_rtsContactLength = 50.f; f0 = run(false, 14); show("+ contact 50 u:", f0);
            g_rtsLight = true; g_rtsCorners = 0.66f; g_rtsBounce = 0.5f; g_rtsHighlight = 1.f; g_rtsStrength = 0.66f; g_rtsSoftness = 0.f; g_rtsRays = 2;
            f0 = run(false, 14); show("+ light, corner shade 0.66:", f0); Save(f0, dir + "/map_flat_thing.png");
            check("flat dark thing under the moved sun (0.80): darkest spot", (std::min)({ top(f0, 0, 0), top(f0, 0, -30), top(f0, 0, 30), top(f0, -30, 0) }), 0.72, 0.88);
            check("  brightest spot", (std::max)({ top(f0, 0, 0), top(f0, 0, -30), top(f0, 0, 30), top(f0, -30, 0) }), 0.72, 0.88);
            g_rtsCasters = false; f0 = run(false, 14); show("  the same, casters off:", f0); g_rtsCasters = true;
            g_rtsContact = false; f0 = run(false, 14); show("  the same, contact off:", f0);
            // and a pallet of the same colour: boards with gaps, the kind of thing that is all creases
            {
                s_slats = true; g_rtsContact = true; g_rtsLight = true; s_phi[2] = 6.f;
                g_rtsEnable = false; const Image palTex = run(false, 2); g_rtsEnable = true;
                const auto mean = [&](const Image& a) {   // over its boards' tops, against the game's own light
                    double t = 0; int n = 0;
                    for (float y = -36.f; y < 40.f; y += 12.f) for (float x = -30.f; x <= 30.f; x += 10.f) { const double v = spot(a, 280 + x, py + y, 6), w = spot(palTex, 280 + x, py + y, 6); if (v >= 0 && w > 0) { t += v / w; ++n; } }
                    return n ? t / n : -1.0;
                };
                Image p0 = run(false, 14); Save(p0, dir + "/map_pallet.png"); printf("    dark pallet, boards / as the game lit them: all on %.3f", mean(p0));
                const double pal = mean(p0);
                g_rtsCorners = 0.f; p0 = run(false, 14); printf("   corner shade 0: %.3f", mean(p0)); g_rtsCorners = 0.66f;
                g_rtsContact = false; p0 = run(false, 14); printf("   contact off: %.3f", mean(p0)); g_rtsContact = true;
                g_rtsBounce = 0.f; p0 = run(false, 14); printf("   bounce 0: %.3f", mean(p0)); g_rtsBounce = 0.5f;
                g_rtsCasters = false; p0 = run(false, 14); printf("   casters off: %.3f\n", mean(p0)); g_rtsCasters = true;
                check("dark pallet under the moved sun (0.80): its boards", pal, 0.7, 0.88);
                s_slats = false;
            }
            g_rtsContact = g_rtsLight = false; g_rtsContactLength = cl; g_rtsCorners = co; g_rtsBounce = bo; g_rtsStrength = st; g_rtsSoftness = so; g_rtsHighlight = hl; g_rtsRays = ra;
            memcpy(s_plo, k_plo, 12); memcpy(s_phi, k_phi, 12); s_pcol = 0xFFFFFFFF;
        }
        s_wall = true; NewWorld(); im = run(false, 14); Save(im, dir + "/map_caster_wall.png");
        const auto bare = [&] { g_rtsCasters = false; const Image o = run(false, 14); g_rtsCasters = true; return o; };   // the same view, nobody throws a shadow
        Image none = bare();
        check("sun caster: none behind the wall", spot(im, 280, 20, 0) / spot(none, 280, 20, 0), 0.985, 1.015);
        check("  still one before it", gain(im, 280, -20, 0) / gain(im, 250, -20, 0), 0.25, 0.6);
        // the same with a lamp for a sun (2 at 100 u, behind him and above), the sky's light all around: his shadow takes
        // the lamp's share and leaves the sky's, and the floor behind the wall, where that lamp never shone, keeps all it has
        g_rtsSunManual = false; g_rtsIndoor = 1.f; s_noSky = true;
        WriteLampBsp(dir, { { 280.f, py - 100.f, 150.f, 2.f } }, false, true);
        NewWorld(); im = run(false, 14); Save(im, dir + "/map_caster_lamp_wall.png");
        none = bare();
        check("lamp caster: none behind the wall", spot(im, 280, 20, 0) / spot(none, 280, 20, 0), 0.985, 1.015);
        s_wall = false; NewWorld(); im = run(false, 14); Save(im, dir + "/map_caster_lamp.png");
        check("lamp caster: takes the lamp's light only", gain(im, 280, 10, 0) / gain(im, 330, 10, 0), 0.55, 0.93);
        check("  none beside it", gain(im, 240, 10, 0) / gain(im, 330, 10, 0), 0.9, 1.1);
        s_noSky = false; g_rtsIndoor = 0.5f; g_rtsCasters = casters; g_rtsSoftness = soft;
        WriteLampBsp(dir, { { 700.f, 0.f, 100.f, 0.8f } }, true, true);
    }

    // The sun moved by hand: a thing the game lit (a prop, a player) still carries the MAP's sun, baked or from its light
    // cache. It must follow ours like the world around it does. He stands in the open, the map's sun (overhead) on his head;
    // ours comes in low from +y with the wall in its way: his top goes as dark as the shade he now stands in.
    {
        const float soft = g_rtsSoftness;
        g_rtsSunManual = false; s_wall = true; NewWorld();
        const Image base = run(false, 14);
        g_rtsSunManual = true; g_rtsSunPitch = 20.f; g_rtsSunYaw = 270.f;
        NewWorld(); im = run(false, 14); Save(im, dir + "/map_thing_moved_shade.png");
        check("sun moved: thing in our shade, its top (sky 1 of sun 2 + sky 1 = 0.33)", spot(im, 280, py, 80) / spot(base, 280, py, 80), 0.28, 0.40);
        s_wall = false; g_rtsSunManual = false;
        // and in the hall, under a roof the map's sun never got through: ours, low along +x, shines in at the open end onto
        // the side he turns to it. That side brightens.
        const Cam was2 = cam; const float py2 = py;
        s_hall = true; cam = Cam{ { 10.f, 0.f, 0.f }, { 130.f, 0.f, 70.f }, 90.f }; py = 0.f;
        NewWorld(); const Image dim = run(false, 14);
        g_rtsSunManual = true; g_rtsSunPitch = 20.f; g_rtsSunYaw = 0.f;
        NewWorld(); im = run(false, 14); Save(im, dir + "/map_thing_moved_sun.png");
        check("sun moved: thing in our sun, under the map's roof (more than one doubling)", spot(im, 266, 0, 40) / spot(dim, 266, 0, 40), 5.0, 16.5);
        g_rtsSunManual = false; s_hall = false; cam = was2; py = py2; g_rtsSoftness = soft;
    }

    // The same, with the things' own light read off a second draw (what the game's hooks do) instead of worked out. The
    // model's bytes are the "game's light" on it: top face 1.0 (white) or 0.30 (grey 149), the side toward -x 0.262.
    {
        const float soft = g_rtsSoftness; const DWORD col = s_pcol;
        s_thingTwice = true;
        // (1) in the open, the wall between him and our low sun. The volume says "the map's sun lay on his top" (3 = sun 2 +
        // sky 1), his own light says 0.30: baked in some shade the volume knows nothing of. Believe him: nothing to take out.
        g_rtsSunManual = false; s_wall = true; s_pcol = 0xFF959595; NewWorld();
        const Image base = run(false, 14);
        g_rtsSunManual = true; g_rtsSunPitch = 20.f; g_rtsSunYaw = 270.f;
        NewWorld(); s_thingTwiceDrawn = 0; im = run(false, 14); Save(im, dir + "/map_thing_exact_shade.png");
        check("exact: second draws reached the targets", s_thingTwiceDrawn, 8, 14);
        check("exact: baked in shade, ours shade too: untouched (worked out: 0.33)", spot(im, 280, py, 80) / spot(base, 280, py, 80), 0.93, 1.07);
        // (2) the same spot, his top baked bright (1.0, a third of the 3 expected: a little of the sun at most was on it)
        s_pcol = 0xFFFFFFFF; g_rtsSunManual = false; NewWorld(); const Image base2 = run(false, 14);
        g_rtsSunManual = true; NewWorld(); im = run(false, 14);
        check("exact: baked at a third of the map's sun: a tenth of it taken out (0.78)", spot(im, 280, py, 80) / spot(base2, 280, py, 80), 0.70, 0.86);
        // (2b) the sun where the map has it, only a slider off (lamps at half): his top, baked at 0.30 where the sun map says
        // "sunlit", gets no sun laid on that it never had
        s_pcol = 0xFF959595; g_rtsSunManual = false; NewWorld(); const Image base3 = run(false, 14);
        g_rtsLampBright = 0.5f; im = run(false, 14); g_rtsLampBright = 1.f;
        check("exact: a lamp slider alone lays no sun on a thing baked in shade", spot(im, 280, py, 80) / spot(base3, 280, py, 80), 0.9, 1.1);
        // (2c) an old shadow's edge baked across him. The map's sun gone from there, no trace of it may stay: neither on top nor
        // on a side that by its facing never had that sun (a leaf's card: lit by another facing than it shows)
        s_pcol = 0xFFFFFFFF; s_thingAlbedo = 0.1f; s_thingPlain = true;
        for (int side = 0; side < 2; ++side) {
            s_splitSun = side ? 7.5f : 3.f; s_splitShade = side ? 1.7f : 0.9f;        // the side's own bytes are 0.262 of that
            g_rtsSunManual = false; NewWorld(); const Image was_ = run(false, 14);
            g_rtsSunManual = true; NewWorld(); im = run(false, 14); Save(im, dir + (side ? "/map_old_shadow_side.png" : "/map_old_shadow_top.png"));
            const auto edge = [&](const Image& a) { return side ? spot(a, 266, py - 7, 45) / spot(a, 266, py + 7, 45) : spot(a, 280, py - 7, 80) / spot(a, 280, py + 7, 80); };
            check(side ? "  the same on a side turned away from it" : "sun moved: old shadow's edge on a thing, top", edge(im), 0.75, 1.35);
            printf("    as baked: %.2f\n", edge(was_));
        }
        s_splitSun = 0.f; s_thingAlbedo = 0.f; s_thingPlain = false;
        s_wall = false; g_rtsSunManual = false;
        // (3) in the hall, our sun on the side he turns to it: his own 0.262 + our 1.88, not our guess of the hall's dark.
        // The model a dark grey of its own (0.3), or that much light would leave the bytes' range
        const Cam was2 = cam; const float py2 = py;
        s_hall = true; cam = Cam{ { 10.f, 0.f, 0.f }, { 130.f, 0.f, 70.f }, 90.f }; py = 0.f; s_pcol = 0xFFFFFFFF; s_thingAlbedo = 0.3f;
        NewWorld(); const Image dim = run(false, 14);
        g_rtsSunManual = true; g_rtsSunPitch = 20.f; g_rtsSunYaw = 0.f;
        NewWorld(); im = run(false, 14); Save(im, dir + "/map_thing_exact_sun.png");
        check("exact: baked dark, our sun on it: (0.262 + 1.88) / 0.262 = 8.2", spot(im, 266, 0, 40) / spot(dim, 266, 0, 40), 7.3, 9.0);
        // switched off in the menu: worked out again, from our guess of how dark the hall was (far too dark: too much gain)
        g_rtsThingExact = false; NewWorld(); s_thingTwiceDrawn = 0; im = run(false, 14); g_rtsThingExact = true;
        check("exact off: nothing is drawn twice", s_thingTwiceDrawn, 0, 0);
        printf("    exact off, the worked out measure there: %.3f\n", spot(im, 266, 0, 40) / spot(dim, 266, 0, 40));
        s_thingAlbedo = 0.f;
        g_rtsSunManual = false; s_hall = false; cam = was2; py = py2; g_rtsSoftness = soft; s_pcol = col; s_thingTwice = false;
    }

    // A shadow that falls on a thing (a tree's on a rock) must be as soft there as on the ground beside it. One hard look
    // into the sun's map a pixel drew that map's texels on it as blocks. The board in the air (a static prop, 340 u up the
    // sun's way) throws its edge across a flat model: the way from shade to sun must take many steps, not one.
    {
        const Cam was3 = cam; const float py3 = py, soft = g_rtsSoftness;
        const float lo_[3] = { -40, -40, 0 }, hi_[3] = { 40, 40, 5 };
        memcpy(s_plo, lo_, 12); memcpy(s_phi, hi_, 12);
        s_thingTwice = true; s_thingAlbedo = 0.3f; py = -180.f; g_rtsSoftness = 6.f;
        cam = Cam{ { 30.f, 0.f, 0.f }, { 120.f, -180.f, 110.f }, 90.f };
        g_rtsSunManual = true; g_rtsSunPitch = 21.3f; g_rtsSunYaw = 180.f;   // the board's shadow lands on x 240..320, y -260..-180: its edge runs through his middle
        NewWorld(); im = run(false, 20); Save(im, dir + "/map_shadow_on_thing.png");
        g_rtsEnable = false; const Image raw_ = run(false, 2); g_rtsEnable = true;   // the same view as drawn: the pattern on it divides out
        const auto one = [&](float x, float y, float z) {      // one pixel: what the pass made of it, linear light
            float b[3][3]; Basis(cam.ang, b);
            const float o[3] = { x - cam.org[0], y - cam.org[1], z - cam.org[2] }, tx = tanf(cam.fov * 0.5f * 3.14159265f / 180.f), ty = tx * H / W;
            float v[3]; for (int i = 0; i < 3; ++i) v[i] = b[i][0] * o[0] + b[i][1] * o[1] + b[i][2] * o[2];
            const int px = (int)((0.5f + 0.5f * v[0] / (v[2] * tx)) * W), q = (int)((0.5f - 0.5f * v[1] / (v[2] * ty)) * H);
            if (v[2] <= 0 || px < 0 || q < 0 || px >= W || q >= H) return -1.0;
            const size_t i = ((size_t)q * W + px) * 3 + 1;
            return pow((im[i] + 0.5) / (raw_[i] + 0.5), 2.2);
        };
        // along y through an edge of that shadow: its far one on the floor beside him (y -260), the near one on his top (y -180)
        const auto steps = [&](float x, float z, float edge, float way) {
            const double dark = one(x, edge + 26.f * way, z), lit = one(x, edge - 30.f * way, z);
            int mid = 0;
            for (float d = -28.f; d <= 24.f; d += 1.f) { const double t = (one(x, edge + d * way, z) - dark) / (std::max)(lit - dark, 1e-6); mid += t > 0.15 && t < 0.85; }
            printf("    shade %.3f sun %.3f, steps in between: %d\n", dark, lit, mid);
            return lit > dark * 1.2 ? mid : -1;
        };
        const int onFloor = steps(280.f, 0.f, -260.f, 1.f), onThing = steps(280.f, 5.f, -180.f, -1.f);
        check("shadow's edge on the floor: steps from shade to sun", onFloor, 8, 64);
        check("  the same edge on a thing: as soft (one hard look: 1 or 2)", onThing, (std::max)(onFloor * 6 / 10, 6), 64);
        g_rtsSunManual = false; s_thingTwice = false; s_thingAlbedo = 0.f; cam = was3; py = py3; g_rtsSoftness = soft;
        memcpy(s_plo, k_plo, 12); memcpy(s_phi, k_phi, 12);
    }

    // The edges of a thing under a changed light. Its light is laid on by the pixel, the frame is anti aliased by the sample:
    // (a) a pixel on its outline is part thing, part sky. Taken for sky as a whole it got nothing, and the thing's share of
    //     it kept the old light: a rim along every outline, the smoothing gone. Each such pixel must be its own mix of the
    //     two sides as they came out.
    // (b) where two of its faces meet, a normal taken across the edge belongs to neither face: a line of wrong sun along it.
    {
        const Cam was4 = cam; const float py4 = py, soft = g_rtsSoftness;
        s_thingTwice = s_thingPlain = true; s_thingAlbedo = 0.1f; py = -40.f; g_rtsSoftness = 2.f;
        cam = Cam{ { 3.f, 22.2f, 0.f }, { 60.f, -130.f, 60.f }, 90.f };       // low: his upper part stands against the sky, two of his sides in view
        g_rtsSunManual = true; g_rtsSunPitch = 30.f; g_rtsSunYaw = 20.f;      // on both of those sides, by different angles
        NewWorld(); im = run(false, 20); Save(im, dir + "/map_thing_edges.png");
        g_rtsEnable = false; const Image raw_ = run(false, 2); g_rtsEnable = true;
        const auto px = [&](float x, float y, float z, int& ox, int& oy) {
            float b[3][3]; Basis(cam.ang, b);
            const float o[3] = { x - cam.org[0], y - cam.org[1], z - cam.org[2] }, tx = tanf(cam.fov * 0.5f * 3.14159265f / 180.f), ty = tx * H / W;
            float v[3]; for (int i = 0; i < 3; ++i) v[i] = b[i][0] * o[0] + b[i][1] * o[1] + b[i][2] * o[2];
            ox = (int)((0.5f + 0.5f * v[0] / (v[2] * tx)) * W); oy = (int)((0.5f - 0.5f * v[1] / (v[2] * ty)) * H);
        };
        const auto G = [&](const Image& a, int x, int y) { return (double)a[((size_t)y * W + x) * 3 + 1]; };
        // (a) down each column through the top outline of the side toward -x (x 266, y -54 .. -26, top at z 80)
        int x0, y0, x1, y1; px(266.f, -50.f, 80.f, x0, y0); px(266.f, -30.f, 80.f, x1, y1);
        double worst = 0, sumE = 0; int mixed = 0, off = 0;
        for (int x = (std::min)(x0, x1); x <= (std::max)(x0, x1); ++x) {
            const int yt = y0 + (x1 == x0 ? 0 : (y1 - y0) * (x - x0) / (x1 - x0));
            for (int y = yt - 3; y <= yt + 3; ++y) {
                const double S = G(raw_, x, yt - 6), T = G(raw_, x, yt + 6), R = G(raw_, x, y);
                if (fabs(T - S) < 20) continue;
                const double a = (R - S) / (T - S);
                if (a < 0.1 || a > 0.9) continue;                  // all sky or all thing
                const double want = a * G(im, x, yt + 6) + (1 - a) * G(im, x, yt - 6), e = fabs(G(im, x, y) - want);
                ++mixed; sumE += e; worst = (std::max)(worst, e); off += e > 12.0;
            }
        }
        printf("    outline against the sky: %d part-covered pixels, off their mix by %.1f on average, %.1f at most (of 255), %d over 12\n", mixed, mixed ? sumE / mixed : 0.0, worst, off);
        if (s_realMsaa) { check("thing's outline: part-covered pixels found", mixed, 10, 4000); check("  off their own mix by more than 12 of 255", off, 0, mixed / 12); }
        // (b) across the edge where the side toward -x meets the side toward -y (x 266, y -54), at half height
        int lines = 0, rows = 0;
        for (float z = 20.f; z <= 60.f; z += 2.f) {
            int ex, ey; px(266.f, -54.f, z, ex, ey);
            if (ex < 12 || ex >= W - 12 || ey < 0 || ey >= H) continue;
            const auto gain = [&](int x) { return (G(im, x, ey) + 1.0) / (G(raw_, x, ey) + 1.0); };
            const double ga = gain(ex - 7), gb = gain(ex + 7), lo = (std::min)(ga, gb) * 0.93, hi = (std::max)(ga, gb) * 1.07;
            bool bad = false;
            for (int x = ex - 4; x <= ex + 4; ++x) bad |= gain(x) < lo || gain(x) > hi;
            ++rows; lines += bad;
        }
        check("where two of its faces meet: rows with a line of wrong light", lines, 0, rows / 10);
        // (c) a door behind him (neither world nor model): the pixel of it right beside his outline is all door, and must
        // get the door's light, not his: a neighbour standing in for a pixel that holds nothing of him drew a halo round him
        {
            s_door = true; NewWorld(); const Image dr = run(false, 20); Save(dr, dir + "/map_thing_door.png");
            g_rtsEnable = false; const Image draw_ = run(false, 2); g_rtsEnable = true;
            const auto gd = [&](int x, int y) { return (G(dr, x, y) + 1.0) / (G(draw_, x, y) + 1.0); };
            int halo = 0, asked = 0, cx, cy;
            for (float z = 16.f; z <= 70.f; z += 2.f) {
                px(280.f, -40.f, z, cx, cy);
                for (int way = -1; way <= 1; way += 2) {
                    int x = cx;                                // out of him, to the first pixel that is the door's own colour and stays so
                    const double door = G(draw_, cx + way * 70, cy);
                    while (abs(x - cx) < 60 && !(fabs(G(draw_, x, cy) - door) < 1.5 && fabs(G(draw_, x + way, cy) - door) < 1.5)) x += way;
                    if (abs(x - cx) >= 60 || fabs(G(draw_, cx, cy) - door) < 8.0) continue;
                    ++asked; halo += fabs(gd(x, cy) / gd(x + way * 5, cy) - 1.0) > 0.08;
                }
            }
            check("door behind him: outline spots asked", asked, 30, 60);
            check("  door pixels beside his outline lit as he is", halo, 0, 2);
            s_door = false;
        }
        g_rtsSunManual = false; s_thingTwice = s_thingPlain = false; s_thingAlbedo = 0.f; cam = was4; py = py4; g_rtsSoftness = soft;
    }

    // in the hall: a lamp, no sun, no sky
    s_hall = true; NewWorld();
    cam = Cam{ { 10.f, 0.f, 0.f }, { 400.f, 0.f, 70.f }, 90.f }; py = -9500.f;
    g_rtsEnable = false; const Image hallTex = run(false, 2); g_rtsEnable = true;
    im = run(false, 14); Save(im, dir + "/map_hall.png");
    const auto hall = [&](const Image& a, float x) { return spot(a, x, 0, 0) / spot(hallTex, x, 0, 0); };
    check("hall: floor under the lamp (0.8 at 100 u)", hall(im, 700), 0.4, 1.5);
    check("hall: 300 u further", hall(im, 1000), 0.02, 0.35);
    g_rtsLampBright = 0.f; d = run(); check("lamps 0: hall floor", hall(d, 700), 0.0, 0.25);
    g_rtsMapMin = 0.4f; d = run(); check("darkest corner 0.4", hall(d, 700), 0.2, 0.45);
    g_rtsLampBright = 1.f; g_rtsMapMin = 0.f;

    // fog (128 grey, half way at 640 u): the fogged part keeps its colour. The harness draws no fog, so a frame that
    // is all fog must come out as it went in
    s_fogMode = 1; s_fogTo = 1.f; cam = was;
    s_hall = false; NewWorld(); im = run(false, 14);
    check("in full fog grey is left alone", spot(im, 150, -100, 0) / (std::min)(spot(tex, 150, -100, 0), 0.22), 0.9, 1.1 + open_);
    s_fogMode = 0;

    // the gun: the game's own light by default; the sun turned off dims it, nothing turned up makes it glow
    {
        Scene sg = s; sg.gunDeg = [](double) { return 20.f; };
        const auto shot = [&](bool on) { g_rtsEnable = on; const Image r_ = RunFrames(sg, Times(8, { 0.02 }), 1.0, false); g_rtsEnable = true; return r_; };
        g_rtsEnable = false; const Image none = run(false, 2); g_rtsEnable = true;
        const Image plain = shot(false);
        g_rtsGun = true;
        const auto gunLum = [&](const Image& a) {
            double t = 0; size_t n = 0;
            for (size_t i = 0; i < (size_t)W * H; ++i) if (fabsf(plain[i * 3] - none[i * 3]) + fabsf(plain[i * 3 + 1] - none[i * 3 + 1]) + fabsf(plain[i * 3 + 2] - none[i * 3 + 2]) > 30.f) { t += LumAt(a, i); ++n; }
            return n > 5000 ? t / n : -1.0;
        };
        const Image lit = shot(true); Save(lit, dir + "/map_gun.png");
        g_rtsSunBright = 0.2f; const Image dark = shot(true); Save(dark, dir + "/map_gun_dark.png"); g_rtsSunBright = 1.f;
        check("gun, settings at default / no pass", gunLum(lit) / gunLum(plain), 0.7, 1.05);
        check("gun, sun 0.2 / default", gunLum(dark) / gunLum(lit), 0.4, 0.92);
        // The sun moved by hand, low in the +x sky. The game goes on lighting the gun with the map's own (nearly overhead: it
        // meets the roof's height at x -13), the world around it has ours (x 540). A roof over x > 150: the eye stands in OUR
        // shade, the gun dims. A roof over x < 150: shade as the map baked it, but our sun: the gun brightens.
        const auto moved = [&](float side) {
            s_roofSide = side; g_rtsSunManual = true; g_rtsSunPitch = 45.f; g_rtsSunYaw = 180.f;
            const Image r_ = RunFrames(sg, Times(34, { 0.02 }), 1.0, false);   // under 0.7 s: the world's light is not made anew meanwhile
            g_rtsSunManual = false; s_roofSide = 0.f; return r_;
        };
        const Image inShade = moved(1.f), inSun = moved(-1.f); Save(inShade, dir + "/map_gun_our_shade.png"); Save(inSun, dir + "/map_gun_our_sun.png");
        check("gun, our shade where the map has sun", gunLum(inShade) / gunLum(lit), 0.6, 0.85);   // sky 1 of sun 1 + sky 1, in bytes: 0.73
        check("gun, our sun where the map has shade", gunLum(inSun) / gunLum(lit), 1.15, 1.6);   // the other way round: 1.37
        {   // and nothing but the gun: the second go adds light to its pixels only
            double off = 0; size_t n = 0;
            for (size_t i = 0; i < (size_t)W * H; ++i) if (fabsf(plain[i * 3] - none[i * 3]) + fabsf(plain[i * 3 + 1] - none[i * 3 + 1]) + fabsf(plain[i * 3 + 2] - none[i * 3 + 2]) < 1.f) { off += fabs(LumAt(inSun, i) - LumAt(inShade, i)); ++n; }
            check("  the world beside it, our sun / our shade (of 255)", off / (std::max)(n, (size_t)1), 0.0, 0.5);
        }
        // The gun keeps the game's own light, with our changes swapped in where the engine hands it to the studio renderer
        // (visuals.cpp's detours in the game; here the hand-over is played right where the engine draws its viewmodel).
        // The "engine" gives a cube of 0.2 and, where the map's sun reaches the eye, that sun as a light.
        {
            float cube[6][3]; alignas(8) unsigned char raw[4][88]; int after[3] = { -9, -9, -9 }; bool wanted[3] = {}; float sun0[3] = {}, lean[3] = {};
            const auto hand = [&](int k, int most, bool sunAmong) {
                s_gunAsk = [&, k, most, sunAmong] {
                    wanted[k] = SunShadow_GunAdjustWanted();
                    if (!wanted[k]) return;
                    for (auto& f6 : cube) for (float& x : f6) x = 0.2f;
                    memset(raw, 0, sizeof(raw));
                    if (sunAmong) { const int type = 2; const float col[3] = { 2.f, 2.f, 2.f }, dir[3] = { 0.f, 0.f, -1.f }, one = 1.f; memcpy(raw[0], &type, 4); memcpy(raw[0] + 4, col, 12); memcpy(raw[0] + 28, dir, 12); memcpy(raw[0] + 48, &one, 4); }
                    after[k] = SunShadow_GunAdjust(cube, raw, sunAmong ? 1 : 0, most, true);
                    int type = 0; float c = 0.f; memcpy(&type, raw[0], 4); memcpy(&c, raw[0] + 4, 4);
                    sun0[k] = after[k] > 0 && type == 2 ? c : 0.f; lean[k] = cube[0][1] - cube[1][1];
                };
            };
            hand(0, 4, true);  const Image sh = moved(1.f);    // our shade, the map's sun: its light must go
            hand(1, 4, false); const Image su = moved(-1.f);   // our sun, the map's shade: ours comes in as a light
            hand(2, 0, false); moved(-1.f);                    // the same under r_worldlights 0: into the cube, by the angle
            s_gunAsk = nullptr;
            check("gun light: changes asked for under a moved sun", wanted[0] + wanted[1] + wanted[2], 3, 3);
            check("  our shade: the map's sun is out of its lights", sun0[0], 0.0, 0.05);
            check("  our sun: in as a light (2)", after[1] == 1 ? sun0[1] : -1.0, 1.8, 2.05);
            check("  r_worldlights 0: no light handed over", after[2], 0, 0);
            check("  and the sun (2, 45 deg up in +x) lies in the cube: +x face over -x (1.41)", lean[2], 1.3, 1.5);
            check("  the pass adds nothing on top, our shade", gunLum(sh) / gunLum(lit), 0.99, 1.01);
            check("  nor in our sun", gunLum(su) / gunLum(lit), 0.99, 1.01);
            // nothing changed (the sun where the map has it, sliders at rest): nothing to do, the gun is the game's to the number
            bool idle = true;
            s_gunAsk = [&] { idle = idle && !SunShadow_GunAdjustWanted(); };
            RunFrames(sg, Times(8, { 0.02 }), 1.0, false);
            check("gun light: nothing asked while nothing is changed", idle, 1, 1);
            g_rtsGunRelight = false; s_gunAsk = [&] { wanted[0] = SunShadow_GunAdjustWanted(); }; moved(1.f); s_gunAsk = nullptr; g_rtsGunRelight = true;
            check("  nor when switched off in the menu", wanted[0], 0, 0);
        }
        // The gun's highlight is light too: in a hall with its lamps out there is none to give one. (It was a fixed share of
        // the sky's glow, strongest where the gun turns away from the eye: on a gun gone dark, a light rim all round it.)
        {
            const Cam w5 = cam; const float l5 = g_rtsLampBright, h5 = g_rtsHighlight;
            g_rtsLight = true;
            const auto glint = [&] {             // what the highlight slider adds on the gun's pixels, bytes
                g_rtsEnable = false; const Image n_ = run(false, 2); const Image p_ = RunFrames(sg, Times(4, { 0.02 }), 1.0, false); g_rtsEnable = true;
                g_rtsHighlight = 0.f; const Image a_ = RunFrames(sg, Times(40, { 0.02 }), 1.0, false);
                g_rtsHighlight = 1.f; const Image b_ = RunFrames(sg, Times(40, { 0.02 }), 1.0, false);
                double t = 0, top = 0; size_t n = 0;
                for (size_t i = 0; i < (size_t)W * H; ++i) if (fabsf(p_[i * 3] - n_[i * 3]) + fabsf(p_[i * 3 + 1] - n_[i * 3 + 1]) + fabsf(p_[i * 3 + 2] - n_[i * 3 + 2]) > 30.f) { const double d = LumAt(b_, i) - LumAt(a_, i); t += d; top = (std::max)(top, d); ++n; }
                printf("    highlight on the gun: %.2f on average, %.1f at most (of 255), %zu px\n", n ? t / n : 0.0, top, n);
                return n > 5000 ? top : -1.0;
            };
            NewWorld(); run(false, 14);
            const double open = glint();
            s_hall = true; cam = Cam{ { 10.f, 0.f, 0.f }, { 400.f, 0.f, 70.f }, 90.f }; g_rtsLampBright = 0.f;
            s_noSky = true;                      // the harness's rays know no hall: every one of them ends at a roof
            NewWorld(); run(false, 14);
            const double dark = glint();
            s_noSky = false;
            // The gun's outline, by the sample: our gun pass darkens and shades by the PIXEL. A pixel half gun, half wall
            // that was taken for wall got none of it, and the gun's share of it kept its plain colour: a light rim round a
            // gun we made dark. Along every row: each part-covered pixel must be its own mix of gun and wall as they came out.
            {
                g_rtsHighlight = 0.f; g_rtsContact = true; s_noSky = true; g_rtsGunLight = 1.5f;
                g_rtsEnable = false; const Image n_ = run(false, 2); const Image p_ = RunFrames(sg, Times(4, { 0.02 }), 1.0, false); g_rtsEnable = true;
                const Image f_ = RunFrames(sg, Times(40, { 0.02 }), 1.0, false); Save(f_, dir + "/map_gun_outline.png");
                const auto L = [&](const Image& a_, int x, int y) { return LumAt(a_, (size_t)y * W + x); };
                int mixed = 0, off = 0; double sumE = 0, worst = 0, dark_ = 0; int in_ = 0;
                for (int y = 8; y < H - 8; y += 2) for (int x = 8; x < W - 8; ++x) {
                    const bool gl = fabs(L(p_, x - 4, y) - L(n_, x - 4, y)) > 30.0, gr = fabs(L(p_, x + 4, y) - L(n_, x + 4, y)) > 30.0;
                    if (gl && gr) { dark_ += (L(f_, x, y) + 1.0) / (L(p_, x, y) + 1.0); ++in_; }
                    if (gl == gr) continue;                    // not at an outline that runs up and down here
                    const int xi = gl ? x - 4 : x + 4, xo = gl ? x + 4 : x - 4;   // well inside the gun / well outside
                    if (fabs(L(p_, xo, y) - L(n_, xo, y)) > 2.0) continue;
                    const double G0 = L(p_, xi, y), N0 = L(p_, xo, y);
                    if (fabs(G0 - N0) < 25.0) continue;
                    const double a = (L(p_, x, y) - N0) / (G0 - N0);
                    if (a < 0.15 || a > 0.85) continue;
                    const double want = a * L(f_, xi, y) + (1 - a) * L(f_, xo, y), e = fabs(L(f_, x, y) - want);
                    ++mixed; sumE += e; worst = (std::max)(worst, e); off += e > 14.0;
                }
                printf("    gun outline: inside darkened to %.2f; %d part-covered pixels, off their mix by %.1f on average, %.1f at most (of 255), %d over 14\n", in_ ? dark_ / in_ : 0.0, mixed, mixed ? sumE / mixed : 0.0, worst, off);
                if (s_realMsaa) { check("gun outline: part-covered pixels found", mixed, 40, 100000); check("  off their own mix by more than 14 of 255", off, 0, mixed / 12); }
                g_rtsContact = false; s_noSky = false; g_rtsGunLight = 0.8f;
            }
            check("gun highlight under the open sky: there is one", open, 3.0, 120.0);
            check("  in a hall with its lamps out: none to speak of", dark, 0.0, (std::max)(open * 0.2, 1.0));
            s_hall = false; cam = w5; g_rtsLampBright = l5; g_rtsHighlight = h5; g_rtsLight = false;
        }
        g_rtsGun = false;
        NewWorld(); run(false, 14);              // the map's own sun again, its light made anew
    }

    // No rim round a thing in front of a dim world: a smoothed edge pixel lies between what is on its two sides. (Light laid
    // on the smoothed frame left wall-white specks there.)
    {
        const Cam w2 = cam; const float p2 = py;
        cam = Cam{ { 9.f, 3.f, 0.f }, { 60.f, 0.f, 70.f }, 90.f }; py = -10.f; s_figure = true; g_rtsMapBright = 0.08f;
        const Image dim = run(); Save(dim, dir + "/map_edges.png");
        g_rtsEnable = false; const Image bare = run(false, 2); g_rtsEnable = true;
        // everything here is dimmed about alike. How much stays, against the pixels two and three away
        int specks = 0, holes = 0, smooth = 0;
        const auto left = [&](int x, int y) { const size_t i = (size_t)y * W + x; return (LumAt(dim, i) + 1.0) / (LumAt(bare, i) + 1.0); };
        for (int y = H * 41 / 100; y < H * 65 / 100; ++y) for (int x = W * 49 / 100; x < W * 6 / 10; ++x) {   // the figure, under the horizon
            const double c = left(x, y);
            double lo = 9.0, hi = 0.0;
            for (int k : { -3, -2, 2, 3 }) for (int way = 0; way < 2; ++way) { const double v = left(x + (way ? 0 : k), y + (way ? k : 0)); lo = (std::min)(lo, v); hi = (std::max)(hi, v); }
            specks += c > hi + 0.08; holes += c < lo - 0.08;
            const double a = LumAt(bare, (size_t)y * W + x - 2), b = LumAt(bare, (size_t)y * W + x + 2), m = LumAt(bare, (size_t)y * W + x);
            smooth += fabs(a - b) > 40.0 && m > (std::min)(a, b) + 10.0 && m < (std::max)(a, b) - 10.0;
        }
        check("bright specks along edges", specks, 0, 10); check("dark specks along edges", holes, 0, 10);
        if (s_realMsaa) check("  smoothed edges there are", smooth, 60, 1e6);
        cam = w2; py = p2; s_figure = false; g_rtsMapBright = 1.f;
    }
    // a glow drawn over the world keeps its own light, whatever the wall behind it gets
    {
        const Cam w2 = cam; cam.ang[0] = 5.f; g_rtsMapBright = 0.1f;
        const float at[3] = { cam.org[0] + 350.f * cosf(5.f * 0.0174533f), cam.org[1], cam.org[2] - 350.f * sinf(5.f * 0.0174533f) };
        const auto shot = [&](bool relit, bool glow) { g_rtsEnable = relit; s_spriteHook = true; s_drawSprite = glow; return pow(spot(run(false, relit ? 8 : 2), at[0], at[1], at[2]), 1.0 / 2.2); };   // bytes: that is what it is added to
        const double raw = shot(false, true) - shot(false, false), got = shot(true, true) - shot(true, false);
        check("glow over a dimmed world / as drawn", got / raw, 0.85, 1.15);
        s_spriteHook = false; s_drawSprite = true; g_rtsEnable = true; g_rtsMapBright = 1.f; cam = w2;
    }
    // switched off between the white world and its light, Present's clean-up in between: that frame is lit all the same
    {
        const Image was_ = run();
        g_matSystem = &s_mat; s_queue = nullptr;
        dev->BeginScene(); WorldBatch(); DrawWorld(s, 2.0);
        g_rtsEnable = false; ScreenFx_TrimIdle();
        OpaqueMoment(cam); MainHalf(s, 2.0, 0.004); dev->EndScene();
        const Image off = Grab();
        ++g_presentCount; ScreenFx_NewFrame(); g_matSystem = nullptr;
        check("switched off mid frame: still lit, floor", spot(off, 150, -100, 0) / spot(was_, 150, -100, 0), 0.9, 1.1);
        g_matSystem = &s_mat; MapLight_FrameStart(); check("  and the next one is the game's own", MapLight_Page(&s_ctxObj, 3), 3, 3); g_matSystem = nullptr;
        g_rtsEnable = true;
    }

    // nothing of the frame's state may stay changed
    { NewWorld(); run(); WorldBatch(); dev->BeginScene(); DrawWorld(s, 2.0); g_matSystem = &s_mat; Snap a, b; Take(a); OpaqueMoment(cam); MainHalf(s, 2.0, 0.004); Take(b); g_matSystem = nullptr; dev->EndScene(); ++g_presentCount; ScreenFx_NewFrame(); check("state left behind", Leaks(a, b), 0, 0); }

    // a prop draw that moved the viewport: said once, the map goes on without props
    s_propBad = true; NewWorld(); im = run(false, 14); check("bad prop draw: no board shade, still lit", gain(im, 600, -220, 0) / open_, 0.8, 1.1);
    s_propBad = false;
    // another view, a door, the eye outside the map, the feature off: the game's page stays
    g_matSystem = &s_mat;
    MapLight_FrameStart(); viewId = 1; check("3D sky keeps its page", MapLight_Page(&s_ctxObj, 3), 3, 3); viewId = 0;
    g_rtsMapLight = false; MapLight_FrameStart(); check("off keeps its page", MapLight_Page(&s_ctxObj, 3), 3, 3); g_rtsMapLight = true;
    g_matSystem = nullptr;
    cam.org[0] = 9000.f; run(); s_whiteFrames = 0; run(); check("eye outside the map: no white frame", s_whiteFrames, 0, 0);

    s_onlyFloor = s_hall = s_lampWorld = s_directCtx = s_jobPool = false; g_rtsEnable = false;
    return bad;
}

// A real level, lit by the pass, beside the same view under its own baked lightmaps (= what the game shows). By eye, and the
// share of pixels within a third of it. No props, no textures: everything is one grey.  real <out dir> -map <tf dir> <map>
static int Real(const std::string& dir)
{
    int bad = 0, missing = -1;
    const auto raw = MapLumps_Read(s_level.c_str(), missing);
    if (!raw) { printf("no such map (lump %d)\n", missing); return 1; }
    sunsh::SolidLumps l; std::string texd, ents, light;
    MapLumps_Unpack(*raw, l, &texd);
    std::vector<unsigned char> head;
    Fx_ReadGameFile(s_level.c_str(), head, 0, 1036);
    const auto lump = [&](int id, std::string& o) {
        int at[2]; memcpy(at, head.data() + 8 + 16 * id, 8); std::vector<unsigned char> e;
        if (at[1] <= 0 || !Fx_ReadGameFile(s_level.c_str(), e, at[0], at[1])) return false;
        if (!sunsh::Lzma::Unpack(e.data(), e.size(), o)) o.assign(e.begin(), e.end());
        return true;
    };
    lump(0, ents); std::string hdr;
    if (!(lump(53, light) && lump(58, hdr))) lump(8, light);   // the faces are already the right ones in l
    sunsh::MapMesh m; sunsh::LightAtlas a; std::vector<std::array<float, 6>> uv;
    if (!sunsh::BuildMesh(l, texd, ents, { 0, 0, -1 }, m) || !sunsh::PackAtlas(l, light.size(), m, a, uv)) { printf("mesh or lightmaps not understood\n"); return 1; }
    const float grey = 0.18f;                      // room for light over 1
    const auto byte = [&](float x) { return (int)(255.f * powf((std::min)(x * grey, 1.f), 1.f / 2.2f) + 0.5f); };
    dev->CreateTexture(1, 1, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &s_realGrey, nullptr);
    dev->CreateTexture(a.w, a.h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &s_realTex, nullptr);
    D3DLOCKED_RECT r; s_realGrey->LockRect(0, &r, nullptr, 0); *(DWORD*)r.pBits = 0xFF000000 | byte(1.f) * 0x010101; s_realGrey->UnlockRect(0);
    s_realTex->LockRect(0, &r, nullptr, 0);
    for (int y = 0; y < a.h; ++y) memset((char*)r.pBits + y * r.Pitch, 0, a.w * 4);
    for (const auto& f : a.faces) {
        int ofs; memcpy(&ofs, l.faces.data() + (size_t)f.face * 56 + 20, 4);
        for (int y = 0; y < f.h; ++y) for (int x = 0; x < f.w; ++x) {
            const uint8_t* t = (const uint8_t*)light.data() + ofs + ((size_t)y * f.w + x) * 4; const float k = std::ldexp(1.f / 255.f, (int8_t)t[3]);
            ((DWORD*)((char*)r.pBits + (f.y + y) * r.Pitch))[f.x + x] = D3DCOLOR_XRGB(byte(t[0] * k), byte(t[1] * k), byte(t[2] * k));
        }
    }
    s_realTex->UnlockRect(0);
    for (size_t i = 0; i < m.tris.size(); ++i) for (int k = 0; k < 3; ++k) { const sunsh::V q = m.tris[i].p[k]; s_real.push_back({ q.x, q.y, q.z, 0xFFFFFFFF, uv[i][k * 2], uv[i][k * 2 + 1] }); }

    std::vector<Cam> cams;                         // where players stand: every so many spawns, and the points
    for (const char* cls : { "info_player_teamspawn", "team_control_point", "item_ammopack_medium", "item_healthkit_medium" }) {
        std::vector<sunsh::V> p; sunsh::V o; size_t from = 0;
        while (sunsh::FindEntityOrigin(ents, cls, o, from)) p.push_back(o);
        for (size_t i = 0; i < 3 && i < p.size(); ++i) { const sunsh::V q = p[i * p.size() / 3 % p.size()]; cams.push_back({ { 8.f, 40.f + 130.f * i, 0.f }, { q.x, q.y, q.z + 68.f }, 90.f }); }
    }
    static int viewId = 0; MapLight_SetViewId(&viewId);
    s_jobPool = s_directCtx = true; g_rtsMapLight = true; g_rtsSunManual = g_rtsGun = g_rtsLight = g_rtsContact = g_rtsDebug = false;
    int n = 0; double all = 0;
    for (const Cam& c : cams) {
        const Scene s = { [&](double) { return c; }, nullptr, nullptr };
        g_rtsEnable = false; s_realBaked = true;  const Image want = RunFrames(s, Times(1, { 0.02 }), 1.0, false);
        s_realBaked = false; g_rtsEnable = true;  const Image got = RunFrames(s, Times(12, { 0.02 }), 1.0, false);
        size_t good = 0, cnt = 0; double up = 0;
        for (size_t i = 0; i < want.size() / 3; ++i) {
            const double w = pow(LumAt(want, i) / 255.0, 2.2) / grey, g = pow(LumAt(got, i) / 255.0, 2.2) / grey;
            if (fabs(want[i * 3 + 2] - 215) < 2 || fabs(want[i * 3] - 215) < 2) continue;   // sky
            ++cnt; good += (g + 0.03) / (w + 0.03) > 0.66 && (g + 0.03) / (w + 0.03) < 1.5; up += log((g + 0.03) / (w + 0.03));
        }
        if (cnt < want.size() / 30) continue;
        char f[64]; snprintf(f, sizeof(f), "/real_%02d", n++);
        Save(want, dir + f + "_baked.png"); Save(got, dir + f + "_ours.png");
        printf("  view %02d at %.0f %.0f %.0f: %.0f %% within a third, mean x%.2f\n", n - 1, c.org[0], c.org[1], c.org[2], 100.0 * good / cnt, exp(up / cnt)); all += (double)good / cnt;
    }
    printf("  %s\n", MapLight_Status());
    bad += !n || all / n < 0.7;
    printf("  all views: %.0f %% (70 wanted)  %s\n", n ? 100.0 * all / n : 0.0, bad ? "FAIL" : "ok");
    s_real.clear(); s_realTex->Release(); s_realGrey->Release(); s_jobPool = s_directCtx = false;
    return bad;
}
static int SunCost()
{
    Cam cam{ { 12.f, 10.f, 0.f }, { 60.f, 0.f, 80.f }, 90.f };
    const Scene s = { [&](double) { return cam; }, [](double) { return 20.f; }, [](double) { return -40.f; } };
    s_directCtx = true; s_gunReal = true; g_rtsSunManual = true; g_rtsSunYaw = 30.f; g_rtsSunPitch = 50.f;
    printf("sun shadows, gpu cost at %dx%d (fastest tenth of 200 frames: other gpu work left out)\n", W, H);
    for (int on = 0; on < 6; ++on) {
        if (on == 5) { g_rtsMapLight = s_lampWorld = s_jobPool = true; static int view = 0; MapLight_SetViewId(&view); WriteLampBsp("", { { 700.f, 0.f, 100.f, 0.8f } }, true, true); }
        g_rtsEnable = on != 0; g_rtsLight = on >= 2; g_rtsRays = on == 4 ? 2 : on == 3 ? 0 : 1; g_rtsGun = true;
        NewWorld(); RunFrames(s, Times(on == 5 ? 20 : 10, { 0.004 }), 1.0, false);
        const int white0 = s_whiteFrames;
        IDirect3DQuery9* q[4] = {}, *dj = nullptr, *fq = nullptr;
        for (auto& p : q) dev->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &p);
        dev->CreateQuery(D3DQUERYTYPE_TIMESTAMPDISJOINT, &dj); dev->CreateQuery(D3DQUERYTYPE_TIMESTAMPFREQ, &fq);
        std::vector<double> world, gun;
        g_matSystem = &s_mat; s_queue = nullptr;
        for (int k = 0; q[0] && q[3] && dj && fq && k < 200; ++k) {
            if (on == 5) WorldBatch(); dev->BeginScene(); dj->Issue(D3DISSUE_BEGIN); DrawWorld(s, 1.0);
            q[0]->Issue(D3DISSUE_END); if (on == 5) OpaqueMoment(cam); MainHalf(s, 1.0, 0.004); q[1]->Issue(D3DISSUE_END);
            DrawGun(s, 1.0);
            q[2]->Issue(D3DISSUE_END); s_fade(nullptr, nullptr, nullptr); q[3]->Issue(D3DISSUE_END);
            fq->Issue(D3DISSUE_END); dj->Issue(D3DISSUE_END);
            dev->EndScene(); ++g_presentCount; ScreenFx_NewFrame();
            UINT64 t[4] = {}, hz = 0; BOOL bad_ = FALSE;
            for (int i = 0; i < 4; ++i) while (q[i]->GetData(&t[i], 8, D3DGETDATA_FLUSH) == S_FALSE) {}
            while (fq->GetData(&hz, 8, D3DGETDATA_FLUSH) == S_FALSE) {} while (dj->GetData(&bad_, 4, D3DGETDATA_FLUSH) == S_FALSE) {}
            if (!bad_ && hz) { world.push_back(double(t[1] - t[0]) * 1000.0 / hz); gun.push_back(double(t[3] - t[2]) * 1000.0 / hz); }
        }
        g_matSystem = nullptr;
        for (auto* p : q) if (p) p->Release();
        if (dj) dj->Release(); if (fq) fq->Release();
        std::sort(world.begin(), world.end()); std::sort(gun.begin(), gun.end());
        if (!world.empty()) printf("    %-22s world %.3f ms   gun %.3f ms   both %.3f ms\n",
            on == 5 ? (s_whiteFrames > white0 + 100 ? "all + map light" : "MAP LIGHT NOT ON") : on == 4 ? "all, rays high" : on == 3 ? "all, rays low" : on == 2 ? "all, rays medium" : on ? "shadows, no light" : "off",
            world[world.size() / 10], gun[gun.size() / 10], world[world.size() / 10] + gun[gun.size() / 10]);
    }
    g_rtsMapLight = s_lampWorld = s_jobPool = false; s_directCtx = false; s_gunReal = false; g_rtsEnable = g_rtsSunManual = false; g_rtsLight = true; g_rtsRays = 1;
    return 0;
}
static void SkyDraw(const Cam& c)
{
    // cViewProj as the engine has it in vs c8..c11: row i = clip component i
    const D3DXMATRIX vp = ViewM(c) * Proj(c.fov, ZN, ZF);
    float rows[4][4];
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) rows[i][j] = vp.m[j][i];
    dev->SetVertexShaderConstantF(8, rows[0], 4);
    Snap a, b; Take(a);
    McSky_OnSkyBoxDrawn();
    Take(b); s_hookLeaks += Leaks(a, b);
}

// additive 5x5 grid of squares, z test on, z write off: what a spark / muzzle flash does
static void DrawSprite(const Cam& c)
{
    float b[3][3]; Basis(c.ang, b);   // rows: right, up, forward
    const float k = 3.14159265f / 180.f;
    const float fwd[3] = { b[2][0], b[2][1], b[2][2] };
    std::vector<V> v;
    const DWORD col = 0xFF909090;
    for (int gy = 0; gy < 5; ++gy) for (int gx = 0; gx < 5; ++gx) {
        const float cx = (gx - 2) * 20.f, cy = (gy - 2) * 20.f, h = 5.f;
        float p[4][3];
        for (int q = 0; q < 4; ++q) {
            const float sx = (q & 1) ? h : -h, sy = (q & 2) ? h : -h;
            for (int i = 0; i < 3; ++i)
                p[q][i] = c.org[i] + fwd[i] * 350.f + b[0][i] * (cx + sx) + b[1][i] * (cy + sy);
        }
        const int idx[6] = { 0, 1, 2, 1, 3, 2 };
        for (int i : idx) v.push_back({ p[i][0], p[i][1], p[i][2], col, 0.f, 0.f });
    }
    (void)k;
    SceneState(0.f, 1.f);
    dev->SetTexture(0, nullptr);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
    const D3DXMATRIX vw = ViewM(c), pr = Proj(c.fov, ZN, ZF), id = [] { D3DXMATRIX m; D3DXMatrixIdentity(&m); return m; }();
    dev->SetTransform(D3DTS_VIEW, &vw); dev->SetTransform(D3DTS_PROJECTION, &pr); dev->SetTransform(D3DTS_WORLD, &id);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, (UINT)v.size() / 3, v.data(), sizeof(V));
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
}
static void OpaqueDone(const Cam& c)
{
    if (!s_noCapture) {
        Snap a, b; Take(a);
        if (g_rtsMapLight) OpaqueMoment(c); else ScreenFx_OnOpaqueDone();
        Take(b); s_hookLeaks += Leaks(a, b);
    }
    if (s_drawSprite) DrawSprite(c);
}

// sum of |gradient| over the sprite's screen rect, of (with sprite - without) so the backdrop cancels
static double Energy(const Image& withS, const Image& without, const Cam& c)
{
    const D3DXMATRIX vp = ViewM(c) * Proj(c.fov, ZN, ZF);
    float b[3][3]; Basis(c.ang, b);
    D3DXVECTOR3 mid(c.org[0] + b[2][0] * 350.f, c.org[1] + b[2][1] * 350.f, c.org[2] + b[2][2] * 350.f), o;
    D3DXVec3TransformCoord(&o, &mid, &vp);
    const int cx = (int)((o.x * 0.5f + 0.5f) * W), cy = (int)((0.5f - o.y * 0.5f) * H), r = 140;
    const auto lum = [&](const Image& im, int x, int y) {
        const float* p = &im[((size_t)y * W + x) * 3]; return p[0] * 0.3f + p[1] * 0.59f + p[2] * 0.11f;
    };
    double e = 0;
    for (int y = std::max(cy - r, 1); y < std::min(cy + r, H - 1); ++y)
        for (int x = std::max(cx - r, 1); x < std::min(cx + r, W - 1); ++x) {
            const float d  = lum(withS, x, y) - lum(without, x, y);
            const float dx = lum(withS, x + 1, y) - lum(without, x + 1, y), dy = lum(withS, x, y + 1) - lum(without, x, y + 1);
            e += fabs(dx - d) + fabs(dy - d);
        }
    return e;
}

static int Guard(const std::string& dir)
{
    const Scene s = { [](double) { return Look(20.f); } };
    const Cam c = s.cam(1.0);
    const auto run = [&](float guard, bool sprite, bool capture) {
        g_dofParticleGuard = guard; s_spriteHook = true; s_drawSprite = sprite; s_noCapture = !capture;
        ScreenFx_LevelShutdown();
        return RunFrames(s, Times(6, { 0.004 }), 1.0, false);
    };
    g_dofEnable = false;   // reference: the sprite as drawn, no blur at all
    const Image refS = run(0.f, true, true), ref0 = run(0.f, false, true);
    g_dofEnable = true; g_dofDistance = 100.f; g_dofRange = 20.f; g_dofRamp = 150.f; g_dofMaxBlur = 14.f;
    g_dofFocusSpeed = 40.f;   // the focus snaps on the first frame of a run: runs must start equal
    s_hookLeaks = 0;
    const Image offS = run(0.f, true, true),  off0 = run(0.f, false, true);
    const Image onS  = run(1.f, true, true),  on0  = run(1.f, false, true);
    const Image noCopy = run(1.f, true, false);   // guard on but the frame never got its copy: must act like guard 0
    // passes before dof change every pixel: sprite must still stay sharp, the world must still blur
    g_aoEnable = g_afogEnable = true;
    const Image offP = run(0.f, true, true), offP0 = run(0.f, false, true);
    const Image onP  = run(1.f, true, true), onP0  = run(1.f, false, true);
    g_aoEnable = g_afogEnable = false;
    g_dofEnable = false; s_spriteHook = false; s_noCapture = false; s_drawSprite = true;
    g_dofFocusSpeed = 8.f; g_dofRange = 100.f; g_dofRamp = 400.f; g_dofDistance = 400.f;

    const double eRef = Energy(refS, ref0, c), eOff = Energy(offS, off0, c), eOn = Energy(onS, on0, c);
    const double noCopyDiff = Rms(noCopy, offS), onVsOff = Rms(onS, offS);
    printf("guard: sprite edge energy  no blur %.0f   blur, guard 0 %.0f   blur, guard 1 %.0f\n", eRef, eOff, eOn);
    printf("guard: no copy this frame vs guard 0 rms %.3f   guard 1 vs 0 rms %.2f   hook leaks %d\n", noCopyDiff, onVsOff, s_hookLeaks);
    Save(refS, dir + "/guard_ref.png"); Save(offS, dir + "/guard_off.png"); Save(onS, dir + "/guard_on.png");
    const double pOff = Energy(offP, offP0, c), pOn = Energy(onP, onP0, c), pWorld = Rms(onP0, offP0);
    printf("guard under ao + fog: sprite %.0f -> %.0f   world changed by guard %.3f\n", pOff, pOn, pWorld);
    const bool ok = pOn > 1.5 * pOff && pWorld < 0.3 && eOff < 0.7 * eRef && eOn > 1.5 * eOff && eOn > 0.7 * eRef && noCopyDiff < 0.05 && !s_hookLeaks;
    printf("%-18s %s\n", "dof guard", ok ? "ok" : "FAIL");
    return !ok;
}

// kill effect clock: a hit never cuts a run short in its first half, nor a kill's; game time only
static int KillClock()
{
    g_killFxEnable = true; g_killFxDuration = 1.f;
    int bad = 0;
    const auto at = [&](double t, bool want, int line) {
        s_simNow = t;
        if (Looks_Active(dev) != want) { printf("kill clock: t %.2f line %d, want %d\n", t, line, want); ++bad; }
    };
    const auto fire = [](double t, bool kill) { s_simNow = t; Looks_KillFx(kill); };
    g_killFxOnHit = false;
    fire(100.0, false); at(100.0,  false, __LINE__);   // hits off
    g_killFxOnHit = true;
    fire(101.0, false); at(101.0,  true,  __LINE__);
    fire(101.3, false); at(101.3,  true,  __LINE__);   // first half: ignored
                        at(102.05, false, __LINE__);
    fire(103.0, false); at(103.0,  true,  __LINE__);
    fire(103.7, false); at(103.7,  true,  __LINE__);   // second half: restarts
                        at(104.5,  true,  __LINE__);
    fire(104.6, true);  fire(104.6, false); at(104.6, true, __LINE__);   // a kill always restarts, a hit in the same frame does not hide it
    fire(105.3, false); at(105.3,  true,  __LINE__);   // and no hit restarts it
                        at(105.7,  false, __LINE__);
    fire(110.0, true);  at(130.0,  false, __LINE__);   // fired in the main menu, first frame after a map load
    g_killFxEnable = g_killFxOnHit = false; g_killFxDuration = 0.75f;
    printf("%-18s %s\n", "kill clock", bad ? "FAIL" : "ok");
    return bad;
}

// every shader sky: the card takes it, it moves, paints sky only, half size lands on the same pixels
static int ShaderSkies(const std::string& dir)
{
    const Scene s = { [](double) { return Look(20.f); } };
    const Image off = RunFrames(s, Times(6, { 0.004 }), 1.0, false);
    int n = 0, bad = 0;
    const char* const* names = ShaderSky_Names(&n);
    Image prev;
    s_hookLeaks = 0;
    const auto shot = [&](int k, int quality) {
        g_shSkyEnable = true; g_shSkyStyle = k; g_shSkyQuality = quality;
        const Image im = RunFrames(s, Times(4, { 0.05 }), 1.0, false);
        g_shSkyEnable = false;
        return im;
    };
    const auto diff = [&](const Image& a, const Image& b, bool skyPart) {   // mean abs over sky / world pixels
        double d = 0; size_t cnt = 0;
        for (size_t i = 0; i < (size_t)W * H; ++i) {
            const float* o = &off[i * 3];
            if ((fabs(o[0] - 120) < 2 && fabs(o[1] - 165) < 2 && fabs(o[2] - 215) < 2) != skyPart) continue;
            for (int c = 0; c < 3; ++c) d += fabs(a[i * 3 + c] - b[i * 3 + c]);
            cnt += 3;
        }
        return cnt ? d / cnt : 0.0;
    };
    for (int k = 0; k < n; ++k) {
        prev = shot(k, 1);
        const Image later = shot(k, 1);
        g_shSkySpeed = 0.f;   // frozen, so half and full see the same moment
        const Image full = shot(k, 1), half = shot(k, 2);
        g_shSkySpeed = 1.f;
        const double sky = diff(full, off, true), world = diff(full, off, false), move = diff(prev, later, true), low = diff(half, full, true);
        const bool ok = sky > 5.0 && world < 0.3 && low < 9.0;
        printf("sky %-18s sky %5.1f  world %5.3f  moved %5.2f  half vs full %5.2f  %s\n", names[k], sky, world, move, low, ok ? "ok" : "FAIL");
        bad += !ok;
        char f[64]; snprintf(f, sizeof(f), "/shsky_%02d.png", k);
        Save(full, dir + f);
    }
    g_shSkyQuality = 0;
    printf("shader skies: hook leaks %d\n", s_hookLeaks);
    return bad + s_hookLeaks;
}

// The user's own sky, on files ffmpeg makes here. A picture whose red = u and green = v must land where skyfile_math.h says,
// a video the same colours as the picture, half a second of each colour at its time, also the second time round.
static int SkyFile(const std::string& dir)
{
    const auto make = [&](const char* name, const char* args) {
        const std::string f = dir + "/" + name;
        if (GetFileAttributesA(f.c_str()) == INVALID_FILE_ATTRIBUTES) system(("ffmpeg -v error -y " + std::string(args) + " \"" + f + "\"").c_str());
        return GetFileAttributesA(f.c_str()) != INVALID_FILE_ATTRIBUTES;
    };
#define UVPIC(size) "-f lavfi -i nullsrc=s=" size ":r=30,format=gbrp,geq=r='X/W*255':g='Y/H*255':b=128 "
#define TIMES(size) "-f lavfi -i color=red:s=" size ":r=30:d=0.5 -f lavfi -i color=lime:s=" size ":r=30:d=0.5 -f lavfi -i color=blue:s=" size ":r=30:d=0.5 -filter_complex concat=n=3 "
#define X264 "-c:v libx264 -preset ultrafast -qp 4 -pix_fmt yuv420p -vf scale=out_color_matrix=bt709:out_range=tv -colorspace bt709 -color_range tv "
    if (!make("sky_pano.png", UVPIC("2048x1024") "-frames:v 1") || !make("sky_flat.png", UVPIC("1920x1080") "-frames:v 1") ||
        !make("sky_flat.mp4", UVPIC("1920x1080") "-frames:v 3 " X264) || !make("sky_time.mp4", TIMES("1280x640") "-c:v libx264 -preset fast -pix_fmt yuv420p") ||
        !make("sky_time.gif", TIMES("256x128") "-r 20")) { printf("sky file: no ffmpeg, skipped\n"); return 0; }
    int bad = 0;
    const Cam c = Look(20.f);
    const Scene s = { [&](double) { return c; } };
    const Image off = RunFrames(s, Times(4, { 0.004 }), 1.0, false);
    const D3DXMATRIX vp = ViewM(c) * Proj(c.fov, ZN, ZF);
    float rows[4][4], rays[4][3];
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) rows[i][j] = vp.m[j][i];
    n_mc_world::CornerRays(rows, rays);
    const auto isSky = [&](size_t i) { const float* o = &off[i * 3]; return fabs(o[0] - 120) < 2 && fabs(o[1] - 165) < 2 && fabs(o[2] - 215) < 2; };
    const auto open = [&](const std::string& f) {
        strncpy_s(g_skyFilePath, (dir + "/" + f).c_str(), _TRUNCATE);
        g_skyFileEnable = true;
        SkyFile_Service();
        for (int i = 0; i < 500 && (!strcmp(SkyFile_Status(), "Loading") || !SkyFile_Status()[0]); ++i) Sleep(10);
        Sleep(60);
    };
    s_hookLeaks = 0;
    for (const char* f : { "sky_pano.png", "sky_flat.png", "sky_flat.mp4" }) {
        open(f);
        const Image im = RunFrames(s, Times(4, { 0.004 }), 1.0, false);
        Save(im, dir + "/shown_" + f + ".png");
        const int lay = strstr(f, "pano") ? skyfile::Panorama : skyfile::Flat;
        double err = 0, world = 0; size_t n = 0, nw = 0;
        for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
            const size_t i = (size_t)y * W + x;
            if (!isSky(i)) { for (int k = 0; k < 3; ++k) world += fabs(im[i * 3 + k] - off[i * 3 + k]); ++nw; continue; }
            const float u = (x + 0.5f) / W, v = (y + 0.5f) / H;
            float d[3], uv[2], len = 0.f;
            for (int k = 0; k < 3; ++k) { const float a = rays[0][k] + (rays[1][k] - rays[0][k]) * u, b = rays[2][k] + (rays[3][k] - rays[2][k]) * u; d[k] = a + (b - a) * v; len += d[k] * d[k]; }
            for (float& k : d) k /= sqrtf(len);
            skyfile::PlaceUv(d, lay, skyfile::FlatSpan(1920, 1080), uv);
            err += fabs(im[i * 3] - uv[0] * 255.f) + fabs(im[i * 3 + 1] - (std::min)(uv[1], 1.f) * 255.f) + fabs(im[i * 3 + 2] - 128.f); ++n;
        }
        const bool ok = n > 20000 && err / n / 3 < (strstr(f, "mp4") ? 2.5 : 1.0) && world / nw / 3 < 0.3;
        printf("sky file %-14s off its place by %.2f of 255, world changed %.3f, %s  %s\n", f, n ? err / n / 3 : -1.0, world / nw / 3, SkyFile_Status(), ok ? "ok" : "FAIL");
        bad += !ok;
    }
    size_t spot = 0; while (spot < (size_t)W * H && !isSky(spot)) ++spot;
    for (const char* f : { "sky_time.mp4", "sky_time.gif" }) {
        s_simNow = 1000.0; McSky_UpdateView(nullptr);
        open(f);
        std::string got;
        for (int k = 0; k < 72; ++k) {   // 3.6 s = two rounds and a bit, 0.05 at a time
            Sleep(8);                    // the reader keeps up, as it does with a game frame between
            const Image im = RunFrames(s, Times(1, { 0.0001 }), 1.0, false);
            const float* p = &im[spot * 3];
            if (k % 10 == 5) got += p[0] > 180 && p[1] < 90 ? 'r' : p[1] > 180 && p[0] < 90 ? 'g' : p[2] > 180 && p[0] < 90 ? 'b' : '?';
            SkyFile_Tick(0.05f);
        }
        const bool ok = got == "rgbrgbr";
        printf("sky file %-14s colour every half second: %s  %s\n", f, got.c_str(), ok ? "ok" : "FAIL");
        bad += !ok;
    }
    // what a full size one costs: 4096 x 2048 at 30
    if (make("sky_4k.mp4", "-f lavfi -i testsrc2=s=4096x2048:r=30:d=4 -c:v libx264 -preset veryfast -b:v 40M -pix_fmt yuv420p")) {
        open("sky_4k.mp4");
        LARGE_INTEGER t0, t1, fq; QueryPerformanceFrequency(&fq);
        SkyPicture pic{}; int n = 0; double up = 0, worst = 0;
        const ULONGLONG from = GetTickCount64();
        while (GetTickCount64() - from < 4000) {
            SkyFile_Tick(1.f / 30.f);
            QueryPerformanceCounter(&t0); SkyFile_Picture(dev, pic); QueryPerformanceCounter(&t1);
            const double ms = 1000.0 * (t1.QuadPart - t0.QuadPart) / fq.QuadPart;
            up += ms; worst = (std::max)(worst, ms); ++n;
            Sleep(33 > ms ? (DWORD)(33 - ms) : 0);
        }
        printf("sky file 4096x2048: %.2f ms a new frame on the render thread, worst %.2f\n", up / n, worst);
    }
    open("sky_pano.png"); strcpy_s(g_skyFilePath, "Z:\\not there.mp4"); SkyFile_Service();
    for (int i = 0; i < 300 && !strcmp(SkyFile_Status(), "Loading"); ++i) Sleep(10);
    const bool told = strstr(SkyFile_Status(), "can't be read") != nullptr;
    const Image none = RunFrames(s, Times(4, { 0.004 }), 1.0, false);
    printf("sky file missing: %s, game's sky back: rms %.3f  %s\n", told ? "told" : "NOT told", Rms(none, off), told && Rms(none, off) < 0.01 ? "ok" : "FAIL");
    bad += !(told && Rms(none, off) < 0.01);
    open("sky_pano.png"); RunFrames(s, Times(2, { 0.004 }), 1.0, false);
    SkyFile_Stop();   // its textures are left: the device check at the end must find them let go of by ScreenFx_Destroy
    g_skyFileEnable = false; g_skyFilePath[0] = 0;
    printf("sky file: hook leaks %d\n", s_hookLeaks);
    return bad + s_hookLeaks;
}

static int Sky(const std::string& dir)
{
    const Scene s = { [](double) { return Look(20.f); } };
    g_mcSkyEnable = false; s_hookLeaks = 0;
    const Image off = RunFrames(s, Times(6, { 0.004 }), 1.0, false);
    g_mcSkyEnable = true;
    const Image on  = RunFrames(s, Times(6, { 0.004 }), 1.0, false);
    g_mcSkyEnable = false;
    size_t nSky = 0, nSkyChanged = 0, nWorld = 0, nWorldChanged = 0; double skyDiff = 0, bright = 0;
    for (size_t i = 0; i < (size_t)W * H; ++i) {
        const float* a = &off[i * 3]; const float* b = &on[i * 3];
        const bool sky = fabs(a[0] - 120) < 2 && fabs(a[1] - 165) < 2 && fabs(a[2] - 215) < 2;
        const double d = (fabs(a[0] - b[0]) + fabs(a[1] - b[1]) + fabs(a[2] - b[2])) / 3.0;
        if (sky) { ++nSky; skyDiff += d; nSkyChanged += d > 2.0; bright += b[2]; }
        else     { ++nWorld; nWorldChanged += d > 2.0; }
    }
    const double skyFrac = nSky ? (double)nSkyChanged / nSky : 0.0, worldFrac = nWorld ? (double)nWorldChanged / nWorld : 1.0;
    printf("sky: %zu sky px, %.1f%% changed (mean diff %.1f, mean blue %.0f); %zu world px, %.3f%% changed; hook leaks %d\n",
           nSky, 100.0 * skyFrac, nSky ? skyDiff / nSky : 0.0, nSky ? bright / nSky : 0.0, nWorld, 100.0 * worldFrac, s_hookLeaks);
    Save(on, dir + "/sky_on.png"); Save(off, dir + "/sky_off.png");
    const bool ok = nSky > 20000 && skyFrac > 0.9 && worldFrac < 0.005 && !s_hookLeaks;
    printf("%-18s %s\n", "minecraft sky", ok ? "ok" : "FAIL");
    return !ok;
}

static ULONG Refs() { dev->AddRef(); return dev->Release(); }

// Switched-off passes give their D3D objects back at the next Present, without a Reset. 2 = the shared quad.
static int Trim(const Scene& s)
{
    int bad = 0;
    const auto run = [&] { ScreenFx_LevelShutdown(); RunFrames(s, Times(4, { 0.004 }), 1.0, false); };
    ScreenFx_Destroy();
    const ULONG base = Refs() + 2;
    const auto check = [&](const char* what, bool ok, ULONG refs) { printf("trim %-28s refs %lu (idle %lu)  %s\n", what, refs, base, ok ? "ok" : "FAIL"); bad += !ok; };

    g_aoEnable = g_dofEnable = g_afogEnable = g_warpEnable = g_reflEnable = g_fbEnable = true; g_fbObject = 2.f; g_warpEffect = 8;
    run();
    const ULONG all = Refs();
    ScreenFx_TrimIdle();
    check("all on: keeps all", Refs() == all && all > base + 20, Refs());
    g_warpEffect = 0;                      // slit scan left: its history goes, the rest stays
    ScreenFx_TrimIdle();
    check("slit scan left", Refs() < all && Refs() > base, Refs());
    g_dofEnable = g_afogEnable = g_warpEnable = g_reflEnable = g_fbEnable = false;
    ScreenFx_TrimIdle();
    const ULONG aoLeft = Refs();
    check("only ao left", aoLeft < all && aoLeft > base, aoLeft);
    g_aoEnable = false;
    ScreenFx_TrimIdle();
    check("all off", Refs() == base, Refs());
    g_aoEnable = true; run();
    check("ao back on", Refs() == aoLeft, Refs());
    g_aoEnable = false; g_fbObject = 0.f; ScreenFx_TrimIdle();
    check("off again", Refs() == base, Refs());
    return bad;
}

static int Fx(const std::string& dir)
{
    const Scene s = { [](double t) { return Look(20.f + (float)(t * 60.0)); }, [](double t) { return 20.f + (float)((t - 1.0) * 300.0); } };
    const Image base = RunFrames(s, Times(6, { 0.004 }), 1.0, false);
    Save(base, dir + "/00_base.png");

    if (!s_root.empty()) {   // cubes mode: mirrors only, straight down off the map's own cubemap
        g_reflEnable = true;
        Save(RunFrames(s, Times(6, { 0.004 }), 1.0, false), dir + "/cube_near.png");
        const Scene up = { [](double) { return Cam{ { 30.f, 200.f, 0.f }, { 900.f, -700.f, 300.f }, 90.f }; } };
        Save(RunFrames(up, Times(6, { 0.004 }), 1.0, false), dir + "/cube_floor.png");
        g_reflEnable = false;
        return 0;
    }

    struct E { std::string name; std::function<void(bool)> set; };
    std::vector<E> list = {
        { "clipart",       [](bool o) { g_weatherEnabled = o; g_clipSize = o ? 10.f : 3.f; g_clipColorMode = o ? 1 : 0; } },
        { "ao",            [](bool o) { g_aoEnable = o; } },
        { "dof",           [](bool o) { g_dofEnable = o; } },
        { "dof_gun",       [](bool o) { g_dofEnable = o; g_dofViewmodelSharp = !o; } },
        { "dof_near_only", [](bool o) { g_dofEnable = o; g_dofDistance = o ? 1500.f : 400.f; g_dofRamp = o ? 900.f : 400.f; } },
        { "dof_wide",      [](bool o) { g_dofEnable = o; g_dofAspect = o ? 0.8f : 0.f; } },
        { "dof_bleed",     [](bool o) { g_dofEnable = o; g_dofDebugNear = o; g_dofDistance = o ? 1500.f : 400.f; } },
        { "fog",           [](bool o) { g_afogEnable = o; g_afogCurve = o ? 60.f : 1.5f; } },
        { "emphasize",     [](bool o) { g_emphEnable = o; g_emphFocusDepth = o ? 0.02f : 0.f; g_emphFocusRange = o ? 0.03f : 0.f; g_emphSpherical = !o; } },
        { "show_depth",    [](bool o) { g_showDepthEnable = o; g_showDepthType = o ? 2 : 0; } },
        { "depth_shift",   [](bool o) { g_shiftEnable = g_shiftDepth = o; g_shiftRed[0] = o ? 12.f : 3.f; } },
        { "reflections",   [](bool o) { g_reflEnable = o; g_reflIntensity = o ? 1.f : 0.4f; } },
        { "blur",          [](bool o) { g_fbEnable = o; } },
        { "sun_shadows",   [](bool o) { g_rtsEnable = o; g_rtsSunManual = o; g_rtsSunPitch = o ? 35.f : 50.f; g_rtsSunYaw = o ? 60.f : 0.f; } },
        { "mc_sky",        [](bool o) { g_mcSkyEnable = o; } },
        { "dof_guard",     [](bool o) { g_dofEnable = o; g_dofDistance = o ? 100.f : 400.f; g_dofParticleGuard = 1.f; s_spriteHook = o; } },
        { "blur_trail",    [](bool o) { g_fbEnable = o; g_fbObject = o ? 4.f : 0.f; } },
        { "blur_sway_gamma", [](bool o) { g_fbEnable = o; g_fbGamma = o ? 2.2f : 1.f; g_fbVmSway = o ? 2.f : 0.f; } },
        { "sharpen",       [](bool o) { g_sharpenEnable = o; } },
        { "grain",         [](bool o) { g_grainEnable = o; g_grainIntensity = o ? 0.2f : 0.05f; } },
        { "vignette",      [](bool o) { g_vignetteEnable = o; g_vignetteBlur = o ? 12.f : 0.f; } },
        { "invert",        [](bool o) { g_invertEnable = o; } },
        { "posterize",     [](bool o) { g_posterizeEnable = o; } },
        { "deband",        [](bool o) { g_debandEnable = o; } },
        { "shift",         [](bool o) { g_shiftEnable = o; } },
    };
    static const auto look = [](const char* name, bool* on) { return E{ name, [on](bool o) { *on = o; } }; };
    for (const E& e : { look("rays", &g_raysEnable), look("lens_rain", &g_lensRainEnable), look("night_vision", &g_nvgEnable),
                        look("thermal", &g_thermalEnable), look("crt", &g_crtEnable) }) list.push_back(e);
    list.push_back({ "psychedelic", [](bool o) { g_psycheEnable = o; g_psycheMirrors = o ? 6 : 0; g_psycheSwirl = o ? 1.f : 0.f; } });
    for (int k = 0; k < k_nKillFx; ++k)   // fired 0.124 s before the frame that is kept: 41% in
        list.push_back({ std::string("kill_") + k_killFxNames[k], [k](bool o) {
            g_killFxEnable = o; g_killFxStyle = k; g_killFxDuration = o ? 0.3f : 0.75f; g_killFxGrey = o ? 0.5f : 0.f;
            if (o) { s_simNow = 0.9; Looks_KillFxTest(); Looks_Active(dev); } } });
    list.push_back({ "looks_stacked", [](bool o) {   // every look after the first reads a second frame copy
        g_raysEnable = g_lensRainEnable = g_crtEnable = g_grainEnable = o; } });
    static const char* k_warp[10] = { "bulge", "swirl", "splice", "zigzag", "ripple", "wave", "drunk", "planet", "slit", "radial_slit" };
    for (int w = 0; w < 10; ++w)
        list.push_back({ std::string("warp_") + k_warp[w], [w](bool o) { g_warpEnable = o; g_warpEffect = w; g_warpBlend = (o && (w & 1)) ? w * 3 : 0;
                          g_warpAngle = o ? 300.f : 180.f; } });
    list.push_back({ "everything", [&list](bool o) {
        g_rtsEnable = g_aoEnable = g_dofEnable = g_afogEnable = g_warpEnable = g_reflEnable = g_fbEnable = g_grainEnable = g_vignetteEnable = g_sharpenEnable = g_debandEnable = o;
        g_dofViewmodelSharp = !o; g_fbObject = o ? 2.f : 0.f; g_warpEffect = 0; } });

    int bad = 0, n = 1;
    for (auto& e : list) {
        e.set(true);
        ScreenFx_LevelShutdown();
        RunFrames(s, Times(6, { 0.004 }), 1.0, false);

        // one more frame by hand, state compared around each hook
        const double t = 1.0 + 6 * 0.004; s_simDt = 0.004; s_simNow = t;
        Snap a, b; int leaks = 0;
        dev->BeginScene();
        DrawWorld(s, t);
        Take(a); MainHalf(s, t, 0.004); Take(b); leaks += Leaks(a, b);
        DrawGun(s, t); FeedBones(s, t);
        Take(a); s_fade(nullptr, nullptr, nullptr); Take(b); leaks += Leaks(a, b);
        Take(a); Filters_Apply(dev, s_bb); Take(b); leaks += Leaks(a, b);
        dev->EndScene();
        leaks += s_hookLeaks; s_hookLeaks = 0;
        const Image out = Grab();
        ++g_presentCount; ScreenFx_NewFrame();
        e.set(false);

        const Image clean = Sharp(s, t);
        const double diff = Rms(out, clean), mean = Mean(out);
        const bool ok = diff > 0.15 && mean > 8.0 && mean < 250.0 && !leaks;
        printf("%-18s changed %6.2f  mean %6.1f  leaks %d  %s\n", e.name.c_str(), diff, mean, leaks, ok ? "ok" : "FAIL");
        bad += !ok;
        char f[64]; snprintf(f, sizeof(f), "/%02d_%s.png", n++, e.name.c_str());
        Save(out, dir + f);
    }

    // all off again: the pipeline must hand the frame through untouched
    ScreenFx_LevelShutdown();
    const Image off = RunFrames(s, Times(6, { 0.004 }), 1.0, false);
    const double rest = Rms(off, base);
    printf("%-18s changed %6.2f  %s\n", "all off", rest, rest == 0.0 ? "ok" : "FAIL");
    bad += rest != 0.0;

    bad += Trim(s);
    bad += Guard(dir);
    bad += Sky(dir);
    bad += ShaderSkies(dir);
    bad += KillClock();

    // release everything, then Reset must succeed (a live D3DPOOL_DEFAULT object fails it)
    return bad;
}
#endif

int main(int argc, char** argv)
{
    if (argc < 3) { printf("fx_harness blur|fx <out dir> [msaa] [-v]\n"); return 2; }
    const std::string mode = argv[1], dir = argv[2];
    int msaa = 0;
    for (int i = 3; i < argc; ++i) { if (!strcmp(argv[i], "-v")) s_verbose = true;
                                     else if (!strcmp(argv[i], "-nofield")) s_noBrushes = true;
                                     else if (!strcmp(argv[i], "-ownnormals")) s_gunTrue = true;   // cost mode: with the gun's second draw
                                     else if (!strcmp(argv[i], "-size") && i + 1 < argc) { sscanf(argv[++i], "%dx%d", &W, &H); s_vp[2] = W; s_vp[3] = H; }
                                     else if (!strcmp(argv[i], "-map") && i + 2 < argc) { s_root = argv[++i]; s_level = std::string("maps/") + argv[++i] + ".bsp"; }
                                     else msaa = atoi(argv[i]); }
    CreateDirectoryA(dir.c_str(), nullptr);
    g_rtsMapLight = false;   // its own mode: the other checks look at one shadow at a time, and it bakes a volume per level

    WNDCLASSA wc{}; wc.lpfnWndProc = DefWindowProcA; wc.hInstance = GetModuleHandleA(nullptr); wc.lpszClassName = "fxh";
    RegisterClassA(&wc);
    HWND wnd = CreateWindowA("fxh", "fxh", WS_POPUP, 0, 0, W, H, nullptr, nullptr, wc.hInstance, nullptr);
    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
    D3DPRESENT_PARAMETERS pp{};
    pp.BackBufferWidth = W; pp.BackBufferHeight = H; pp.BackBufferFormat = D3DFMT_X8R8G8B8; pp.BackBufferCount = 1;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.hDeviceWindow = wnd; pp.Windowed = TRUE;
    pp.MultiSampleType = (D3DMULTISAMPLE_TYPE)msaa;
    pp.EnableAutoDepthStencil = TRUE; pp.AutoDepthStencilFormat = D3DFMT_D24S8;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    HRESULT hr = d3d ? d3d->CreateDevice(0, D3DDEVTYPE_HAL, wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE | D3DCREATE_MULTITHREADED, &pp, &dev) : E_FAIL;
    if (FAILED(hr)) { printf("no d3d9 device 0x%08lx\n", (unsigned long)hr); return 2; }
    g_d3dDev = dev;
    dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &s_bb);
    dev->GetDepthStencilSurface(&s_ds);
    SeeMsaa(msaa);
    dev->CreateOffscreenPlainSurface(W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &s_sys, nullptr);
    dev->CreateRenderTarget(W, H, D3DFMT_X8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &s_plain, nullptr);
    D3DXCreateTexture(dev, 128, 128, 0, 0, D3DFMT_X8R8G8B8, D3DPOOL_MANAGED, &s_tex);
    D3DLOCKED_RECT lr{}; s_tex->LockRect(0, &lr, nullptr, 0);
    for (int y = 0; y < 128; ++y) for (int x = 0; x < 128; ++x) {
        const int v = (((x >> 5) ^ (y >> 5)) & 1 ? 235 : 130) + ((x * 7919 + y * 104729) % 17);
        ((DWORD*)((char*)lr.pBits + y * lr.Pitch))[x] = D3DCOLOR_XRGB(v, v, v);
    }
    s_tex->UnlockRect(0);
    D3DXFilterTexture(s_tex, nullptr, 0, D3DX_DEFAULT);

    s_eng.slots[26] = (void*)&RetTrue; s_eng.slots[12] = (void*)&RetOne; s_eng.slots[51] = (void*)&RetLevel;
    s_ents.slots[3] = (void*)&RetEntity; s_ents.slots[6] = (void*)&RetHighest;
    memcpy(s_player, &s_entObj.vt, 8); s_entObj.slots[5] = (void*)&EntRenderable;
    s_rend.slots[3] = (void*)&RetTrue; s_rend.slots[8] = (void*)&RendHandle; s_rend.slots[10] = (void*)&RendDraw;
    s_rend.slots[21] = (void*)&RendBounds; s_rend.slots[31] = (void*)&RetOne;
    s_ctxObj.slots[20] = (void*)&CtxMode; s_ctxObj.slots[24] = (void*)&CtxLoad;
    s_ctxObj.slots[38] = (void*)&CtxViewport; s_ctxObj.slots[39] = (void*)&CtxGetViewport;
    s_trace.slots[4] = (void*)&TraceFloor;
    s_fs.slots[0] = (void*)&FsRead; s_fs.slots[2] = (void*)&FsOpen; s_fs.slots[3] = (void*)&FsClose;
    s_fs.slots[4] = (void*)&FsSeek; s_fs.slots[5] = (void*)&FsTell;
    s_mat.slots[98] = (void*)&RetCtx; s_ctx = &s_ctxObj; s_ctxObj.slots[147] = (void*)&RetCq;
    s_cq = &s_cqObj; s_cqObj.slots[0] = (void*)&TakeFunctor;
    g_engine = (IEngineClient*)&s_eng; g_entityList = (IClientEntityList*)&s_ents; g_renderView = &s_rv;
    ScreenFx_InstallViewmodelPass();
    ScreenFx_NewFrame();
    dev->AddRef();
    const ULONG refs0 = dev->Release();   // every live d3d9 object holds one device ref

    if (s_root.empty() && (mode == "sun" || mode == "map" || mode == "look" || mode == "cost")) { s_root = dir; s_sceneBsp = true; }   // the lamp world's bsp is written there
    int rc = 0;
    if (mode == "blur") rc = Blur(dir);
#ifndef FX_OLD
    else if (mode == "sun") { rc = Sun(dir); rc += SunLook(dir); }
    else if (mode == "look") rc = SunLook(dir);
    else if (mode == "skyfile") rc = SkyFile(dir);
    else if (mode == "map") rc = SunMap(dir);
    else if (mode == "real") rc = Real(dir);
    else if (mode == "cost") rc = SunCost();
    else rc = Fx(dir);
#endif

    // every D3DPOOL_DEFAULT object must be gone or the game's Reset fails
    ScreenFx_Destroy();
    dev->AddRef();
    const ULONG refs1 = dev->Release();
    printf("device refs after ScreenFx_Destroy: %lu, at start %lu  %s\n", refs1, refs0, refs1 == refs0 ? "ok" : "FAIL: live objects");
    if (refs1 != refs0) ++rc;
    for (auto** p : { &s_bb, &s_ds, &s_plain }) if (*p) { (*p)->Release(); *p = nullptr; }
    dev->SetRenderTarget(0, nullptr);
    const HRESULT coop = dev->TestCooperativeLevel();   // lost (screen lock, mode change) != leak
    hr = dev->Reset(&pp);
    printf("device Reset after ScreenFx_Destroy: %s (0x%08lx, before 0x%08lx)\n", SUCCEEDED(hr) ? "ok" : hr == D3DERR_DEVICELOST ? "SKIPPED, device lost (screen locked / mode change)" :
           hr == D3DERR_INVALIDCALL ? "FAIL: leaked default pool object" : "FAIL", (unsigned long)hr, (unsigned long)coop);
    if (FAILED(hr) && hr != D3DERR_DEVICELOST) ++rc;
    printf("%s\n", rc ? "FAILED" : "PASSED");
    return rc ? 1 : 0;
}
