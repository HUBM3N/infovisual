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
//   fx_harness look <out dir>   only that second half.     fx_harness cost <out dir> [-size 1600x900]   gpu ms, world + gun
//   fx_harness cubes <out dir> -map <root> <name>   reflections with a real map's cubemaps: <root>/maps/<name>.bsp +
//                               <root>/materials/maps/<name>/c*.vtf unpacked from its pak lump. Look at the PNGs.
// FX_OLD = built against a tree from before fx_vars.h (scores the previous blur with the same scenes).
#include "features/postfx/screenfx.h"
#include "features/world/mcsky.h"
#include "features/postfx/looks.h"
#include "common.h"
#include "features/core/jobs.h"
#include "sunshadow_boxes.h"

#include <d3dx9.h>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <functional>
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
extern "C" MH_STATUS WINAPI MH_CreateHook(LPVOID, LPVOID detour, LPVOID* original)
{
    s_fade = (ViewDrawFade_t)detour;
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
void* GetInterface(const char* module, const char* name)
{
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

static void Box(const float lo[3], const float hi[3], DWORD col, const D3DXMATRIX& world, float uvScale)
{
    static const int f[6][4] = { {0,1,3,2}, {4,6,7,5}, {0,4,5,1}, {2,3,7,6}, {0,2,6,4}, {1,5,7,3} };
    static const float shade[6] = { 0.55f, 0.75f, 0.65f, 0.85f, 0.45f, 1.f };
    V v[36]; int n = 0;
    for (int i = 0; i < 6; ++i) {
        const auto at = [&](int k) {
            V o{};
            o.x = (f[i][k] & 4) ? hi[0] : lo[0]; o.y = (f[i][k] & 2) ? hi[1] : lo[1]; o.z = (f[i][k] & 1) ? hi[2] : lo[2];
            const DWORD r = (DWORD)(((col >> 16) & 255) * shade[i]), g = (DWORD)(((col >> 8) & 255) * shade[i]), b = (DWORD)((col & 255) * shade[i]);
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
static void __fastcall CtxMode(void*, int m) { s_mode = m; }
static void __fastcall CtxLoad(void*, const float* m) { memcpy(s_mtx[s_mode], m, 64); }
static void __fastcall CtxViewport(void*, int x, int y, int w, int h) { s_vp[0] = x; s_vp[1] = y; s_vp[2] = w; s_vp[3] = h; }
static void __fastcall CtxGetViewport(void*, int& x, int& y, int& w, int& h) { x = s_vp[0]; y = s_vp[1]; w = s_vp[2]; h = s_vp[3]; }
static uint16_t s_leaf = 1;
static bool s_figure = false;   // the player is a low poly figure (legs, body, arms, head), not a box: something with a near and a far side
static void Figure(const D3DXMATRIX& at);
static void* __fastcall RendHandle(void*) { return &s_leaf; }
static void __fastcall RendBounds(void*, float* lo, float* hi) { for (int i = 0; i < 3; ++i) { lo[i] = s_playerAt[i] + k_plo[i]; hi[i] = s_playerAt[i] + k_phi[i]; } }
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
        if (s_figure) Figure(at); else Box(k_plo, k_phi, 0xFFFFFFFF, at, 1.f / 16.f);
        sb->Apply(); sb->Release();
    });
    return 1;
}
static FakeObj s_entObj, s_rend;
static void* __fastcall EntRenderable(void*) { return &s_rend; }

// The scene's fixed boxes: DrawWorld draws them, NewWorld writes the same ones into the level file as brushes.
static const float k_ground[2][3] = { { -2500, -2500, -8 }, { 2500, 2500, 0 } };
static const float k_hallBox[3][2][3] = { { { 100, -68, 0 }, { 1200, -60, 144 } }, { { 100, 60, 0 }, { 1200, 68, 144 } }, { { 100, -68, 144 }, { 1200, 68, 152 } } };
static void RingBox(int i, float lo[3], float hi[3])
{
    const float a = i * 0.2416f, r = 260.f + (i * 97 % 7) * 130.f;
    const float x = r * cosf(a), y = r * sinf(a), h = 70.f + (i * 53 % 5) * 45.f, w = 26.f + (i * 31 % 4) * 14.f;
    lo[0] = x - w; lo[1] = y - w; lo[2] = 0; hi[0] = x + w; hi[1] = y + w; hi[2] = h;
}

static void DrawWorld(const Scene& s, double t)
{
    const Cam c = s.cam(t);
    SceneState(0.f, 1.f);
    dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, D3DCOLOR_XRGB(120, 165, 215), 1.f, 0);
#ifndef FX_OLD
    if (g_mcSkyEnable || g_shSkyEnable) SkyDraw(c);   // the engine draws its 2D sky first thing, depth still at the clear value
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
    const float py = s.playerY ? s.playerY(t) : -1e5f;
    if (py > -9000.f) {
        const float lo[3] = { -14, -14, 2 }, hi[3] = { 14, 14, 80 };   // local: the pattern rides on him
        D3DXMATRIX at; D3DXMatrixTranslation(&at, 280.f, py, 0.f);
        if (s_figure) Figure(at); else Box(lo, hi, 0xFFFFFFFF, at, 1.f / 16.f);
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

static void DrawGun(const Scene& s, double t)
{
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

static Image RunFrames(const Scene& s, const std::vector<double>& times, double wallScale, bool queued, std::vector<Image>* each = nullptr)
{
    std::vector<void*> q[2]; size_t post[2] = {};   // post = how many the post slot queued
    for (size_t i = 0; i < times.size(); ++i) {
        const double t = times[i], dt = i ? t - times[i - 1] : 0.004;
        s_simDt = dt; s_simNow = t;
        dev->BeginScene();
        if (!queued) {
            g_matSystem = s_directCtx ? &s_mat : nullptr; s_queue = nullptr;
            DrawWorld(s, t);
            MainHalf(s, t, dt * wallScale);
            DrawGun(s, t); FeedBones(s, t);
            s_fade(nullptr, nullptr, nullptr);
        } else {
            // main thread one frame ahead of playback, as under mat_queue_mode 2
            g_matSystem = &s_mat;
            s_queue = &q[i & 1]; q[i & 1].clear();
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
namespace Jobs { void Submit(std::function<void()> fn) { fn(); } int WorkerCount() { return 1; } }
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
    sunsh::SolidLumps l;
    BoxLumps(boxes, l);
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
        const float col[3] = { 2.f, 2.f, 2.f }, down[3] = { 0.f, 0.f, -1.f };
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
static int SunCost()
{
    Cam cam{ { 12.f, 10.f, 0.f }, { 60.f, 0.f, 80.f }, 90.f };
    const Scene s = { [&](double) { return cam; }, [](double) { return 20.f; }, [](double) { return -40.f; } };
    s_directCtx = true; s_gunReal = true; g_rtsSunManual = true; g_rtsSunYaw = 30.f; g_rtsSunPitch = 50.f;
    printf("sun shadows, gpu cost at %dx%d (fastest tenth of 200 frames: other gpu work left out)\n", W, H);
    for (int on = 0; on < 5; ++on) {
        g_rtsEnable = on != 0; g_rtsLight = on >= 2; g_rtsRays = on == 4 ? 2 : on == 3 ? 0 : 1; g_rtsGun = true;
        NewWorld(); RunFrames(s, Times(10, { 0.004 }), 1.0, false);
        IDirect3DQuery9* q[4] = {}, *dj = nullptr, *fq = nullptr;
        for (auto& p : q) dev->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &p);
        dev->CreateQuery(D3DQUERYTYPE_TIMESTAMPDISJOINT, &dj); dev->CreateQuery(D3DQUERYTYPE_TIMESTAMPFREQ, &fq);
        std::vector<double> world, gun;
        g_matSystem = &s_mat; s_queue = nullptr;
        for (int k = 0; q[0] && q[3] && dj && fq && k < 200; ++k) {
            dev->BeginScene(); dj->Issue(D3DISSUE_BEGIN); DrawWorld(s, 1.0);
            q[0]->Issue(D3DISSUE_END); MainHalf(s, 1.0, 0.004); q[1]->Issue(D3DISSUE_END);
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
            on == 4 ? "all, rays high" : on == 3 ? "all, rays low" : on == 2 ? "all, rays medium" : on ? "shadows, no light" : "off",
            world[world.size() / 10], gun[gun.size() / 10], world[world.size() / 10] + gun[gun.size() / 10]);
    }
    s_directCtx = false; s_gunReal = false; g_rtsEnable = g_rtsSunManual = false; g_rtsLight = true; g_rtsRays = 1;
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
        ScreenFx_OnOpaqueDone();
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

    if (s_root.empty() && (mode == "sun" || mode == "look" || mode == "cost")) { s_root = dir; s_sceneBsp = true; }   // the lamp world's bsp is written there
    int rc = 0;
    if (mode == "blur") rc = Blur(dir);
#ifndef FX_OLD
    else if (mode == "sun") { rc = Sun(dir); rc += SunLook(dir); }
    else if (mode == "look") rc = SunLook(dir);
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
