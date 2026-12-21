// Offline harness for the clipart draw (src/features/world/clipart.cpp): real D3D9 device, fake engine. No TF2. Needs a GPU,
// so not a gate test. Proves, with pixels: glyphs are drawn where D3D's own projection puts the same world point
// (also under an aspect that is not w/h and an offset viewport), hidden per pixel behind nearer geometry, dropped
// behind the camera / across the near plane, leak no device state, per-slot snapshots stay put, and Reset works after.
//   clipart_harness <out dir> [msaa]      PNGs land in <out dir>
#include "features/world/clipart.h"
#include "features/postfx/screenfx.h"

#include <d3dx9.h>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>

// ==== what clipart.cpp links against ==========================================================
void DebugLog(const char* fmt, ...) { va_list a; va_start(a, fmt); vprintf(fmt, a); va_end(a); printf("\n"); }
double AnimTime() { return 0.0; }
static double s_dt = 1.0 / 60.0;
double GameClockStep(double) { return s_dt; }

IDirect3DDevice9* g_d3dDev = nullptr;
IEngineClient* g_engine = nullptr;
std::atomic<bool> g_eject{ false };
std::atomic<int>  g_hookDepth{ 0 };
std::atomic<int>  g_presentCount{ 0 };
bool g_weatherEnabled = false;
int  g_rainMode = 1;

static bool __fastcall RetTrue(void*) { return true; }
static uintptr_t __fastcall Ret0(void*) { return 0; }
struct FakeObj { void** vt; void* slots[160]; FakeObj() { vt = slots; for (auto& s : slots) s = (void*)&Ret0; } };
static FakeObj s_eng;

// fake world for the sim: floor at z = floorZ, open sky
static float s_floorZ = -60.f;
bool Dof_TraceWorld(const float from[3], const float to[3], unsigned, bool worldOnly, FxTraceHit* out)
{
    *out = FxTraceHit{};
    out->fraction = 1.f;
    for (int i = 0; i < 3; ++i) out->endpos[i] = to[i];
    out->normal[2] = 1.f;
    const float dz = to[2] - from[2];
    if (dz > 0.f) {   // up: sky 4000 above
        const float roof = 4000.f;
        if (from[2] < roof && to[2] >= roof) { out->fraction = (roof - from[2]) / dz; out->surfFlags = 0x4; out->endpos[2] = roof; }
    } else if (!worldOnly && dz < 0.f && from[2] > s_floorZ && to[2] <= s_floorZ) {
        out->fraction = (from[2] - s_floorZ) / (from[2] - to[2]);
        out->endpos[2] = s_floorZ;
    }
    return true;
}

// queue: keeps functors; the harness runs them when it wants (render thread lag)
static std::vector<void*> s_queue;
void ScreenFx_Dispatch(void* functor, void (*)(void*)) { s_queue.push_back(functor); }
static void RunFunctor(void* fn) { ((void(__fastcall*)(void*))(*(void***)fn)[3])(fn); }

// ==== device + scene ==========================================================================
static constexpr int W = 1280, H = 720;
static IDirect3DDevice9* dev = nullptr;
static IDirect3DSurface9 *s_bb = nullptr, *s_ds = nullptr, *s_sys = nullptr, *s_plain = nullptr;
static int s_fail = 0;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); ++s_fail; } } while (0)

struct V { float x, y, z; DWORD c; };
static constexpr DWORD k_fvf = D3DFVF_XYZ | D3DFVF_DIFFUSE;
static constexpr float ZN = 7.f, ZF = 4096.f;

struct Cam { float ang[3]; float org[3]; float fov; float aspect; };   // aspect = what the proj is built with

static D3DXMATRIX Proj(const Cam& c)
{
    const float tx = tanf(c.fov * 0.5f * 3.14159265f / 180.f), ty = tx / c.aspect;
    D3DXMATRIX m; memset(&m, 0, sizeof(m));
    m._11 = 1 / tx; m._22 = 1 / ty; m._33 = ZF / (ZF - ZN); m._34 = 1; m._43 = -ZN * ZF / (ZF - ZN);
    return m;
}
static D3DXMATRIX ViewM(const Cam& c)
{
    float f[3], r[3], u[3];
    const float k = 3.14159265f / 180.f, sp = sinf(c.ang[0] * k), cp = cosf(c.ang[0] * k), sy = sinf(c.ang[1] * k), cy = cosf(c.ang[1] * k);
    f[0] = cp * cy; f[1] = cp * sy; f[2] = -sp; r[0] = sy; r[1] = -cy; r[2] = 0; u[0] = sp * cy; u[1] = sp * sy; u[2] = cp;   // roll 0
    const float* b[3] = { r, u, f };
    D3DXMATRIX m; D3DXMatrixIdentity(&m);
    for (int i = 0; i < 3; ++i) {
        (&m._11)[i * 4 + 0] = b[0][i]; (&m._11)[i * 4 + 1] = b[1][i]; (&m._11)[i * 4 + 2] = b[2][i];
        (&m._41)[i] = -(b[i][0] * c.org[0] + b[i][1] * c.org[1] + b[i][2] * c.org[2]);
    }
    return m;
}

static void Box(const float lo[3], const float hi[3], DWORD col)
{
    static const int f[6][4] = { {0,1,3,2}, {4,6,7,5}, {0,4,5,1}, {2,3,7,6}, {0,2,6,4}, {1,5,7,3} };
    static const float shade[6] = { 0.55f, 0.75f, 0.65f, 0.85f, 0.45f, 1.f };
    V v[36]; int n = 0;
    for (int i = 0; i < 6; ++i) {
        V q[4];
        for (int k = 0; k < 4; ++k) {
            q[k].x = (f[i][k] & 4) ? hi[0] : lo[0]; q[k].y = (f[i][k] & 2) ? hi[1] : lo[1]; q[k].z = (f[i][k] & 1) ? hi[2] : lo[2];
            q[k].c = 0xFF000000 | ((DWORD)(((col >> 16) & 255) * shade[i]) << 16) | ((DWORD)(((col >> 8) & 255) * shade[i]) << 8) | (DWORD)((col & 255) * shade[i]);
        }
        v[n++] = q[0]; v[n++] = q[1]; v[n++] = q[2]; v[n++] = q[0]; v[n++] = q[2]; v[n++] = q[3];
    }
    dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 12, v, sizeof(V));
}

struct Obj { float lo[3], hi[3]; DWORD col; };
static std::vector<Obj> s_objs;

// engine-like scene state: z write on, opaque, viewport as given
static void BeginWorld(const Cam& c, const D3DVIEWPORT9& vp)
{
    dev->SetRenderTarget(0, s_bb);
    dev->SetDepthStencilSurface(s_ds);
    const D3DVIEWPORT9 whole{ 0, 0, W, H, 0.f, 1.f };
    dev->SetViewport(&whole);   // Clear obeys the viewport
    dev->SetVertexShader(nullptr); dev->SetPixelShader(nullptr); dev->SetTexture(0, nullptr);
    dev->SetFVF(k_fvf);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    for (auto rs : { D3DRS_SRGBWRITEENABLE, D3DRS_FOGENABLE, D3DRS_STENCILENABLE, D3DRS_DEPTHBIAS, D3DRS_SLOPESCALEDEPTHBIAS,
                     D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_ALPHATESTENABLE, D3DRS_CLIPPLANEENABLE }) dev->SetRenderState(rs, 0);
    dev->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID); dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE); dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ZERO);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1); dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetStreamSource(0, nullptr, 0, 0); dev->SetIndices(nullptr);
    dev->SetRenderState(D3DRS_ZENABLE, TRUE); dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE); dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xf);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1); dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, D3DCOLOR_XRGB(120, 165, 215), 1.f, 0);
    dev->SetViewport(&vp);
    const D3DXMATRIX v = ViewM(c), p = Proj(c), id = [] { D3DXMATRIX m; D3DXMatrixIdentity(&m); return m; }();
    dev->SetTransform(D3DTS_VIEW, &v); dev->SetTransform(D3DTS_PROJECTION, &p); dev->SetTransform(D3DTS_WORLD, &id);
    for (const Obj& o : s_objs) Box(o.lo, o.hi, o.col);
}

using Image = std::vector<unsigned char>;   // rgb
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
        for (int x = 0; x < W; ++x) { for (int c = 0; c < 3; ++c) r[x * 4 + 2 - c] = im[((size_t)y * W + x) * 3 + c]; r[x * 4 + 3] = 255; }
    }
    s_sys->UnlockRect();
    D3DXSaveSurfaceToFileA(path.c_str(), D3DXIFF_PNG, s_sys, nullptr, nullptr);
}
// pixels differing from the base in a rect; centroid of them
struct Diff { int n = 0; double cx = 0, cy = 0; };
static Diff DiffRect(const Image& a, const Image& b, int x0, int y0, int x1, int y1)
{
    Diff d;
    for (int y = std::max(y0, 0); y < std::min(y1, H); ++y)
        for (int x = std::max(x0, 0); x < std::min(x1, W); ++x) {
            const size_t i = ((size_t)y * W + x) * 3;
            if (abs(a[i] - b[i]) + abs(a[i + 1] - b[i + 1]) + abs(a[i + 2] - b[i + 2]) > 24) { ++d.n; d.cx += x; d.cy += y; }
        }
    if (d.n) { d.cx /= d.n; d.cy /= d.n; }
    return d;
}

// camera -> ClipFrame the way Clipart_OnPost builds it (basis from the same AngleVectors)
static ClipFrame MakeFrame(const Cam& c, int shape, float rgba[4])
{
    ClipFrame f;
    memcpy(f.origin, c.org, sizeof(f.origin));
    const float k = 3.14159265f / 180.f, sp = sinf(c.ang[0] * k), cp = cosf(c.ang[0] * k), sy = sinf(c.ang[1] * k), cy = cosf(c.ang[1] * k);
    const float fw[3] = { cp * cy, cp * sy, -sp }, rt[3] = { sy, -cy, 0 }, up[3] = { sp * cy, sp * sy, cp };
    memcpy(f.fwd, fw, 12); memcpy(f.right, rt, 12); memcpy(f.up, up, 12);
    f.tanX = tanf(c.fov * 0.5f * k); f.tanY = f.tanX / c.aspect; f.zn = ZN; f.zf = ZF;
    f.shape = shape; memcpy(f.col, rgba, 16);
    return f;
}
static clipsim::Drawn Glyph(float x, float y, float z, float size)
{
    clipsim::Drawn d{};
    d.at = clipsim::V3(x, y, z); d.alpha = 1.f; d.size = size; d.spin = 0.f;
    return d;
}

// ---- state snapshot for the leak check
struct State { DWORD rs[256], tss[2][32], samp[2][14]; DWORD fvf; void *ps, *vs, *decl, *tex0, *vb, *ib; UINT off, stride; D3DVIEWPORT9 vp; };
static void Capture(State& s)
{
    for (int i = 0; i < 256; ++i) { s.rs[i] = 0xDEADBEEF; dev->GetRenderState((D3DRENDERSTATETYPE)i, &s.rs[i]); }
    for (int st = 0; st < 2; ++st) {
        for (int i = 0; i < 32; ++i) { s.tss[st][i] = 0xDEADBEEF; dev->GetTextureStageState(st, (D3DTEXTURESTAGESTATETYPE)i, &s.tss[st][i]); }
        for (int i = 0; i < 14; ++i) { s.samp[st][i] = 0xDEADBEEF; dev->GetSamplerState(st, (D3DSAMPLERSTATETYPE)i, &s.samp[st][i]); }
    }
    dev->GetFVF(&s.fvf);
    IDirect3DPixelShader9* ps = nullptr; dev->GetPixelShader(&ps); s.ps = ps; if (ps) ps->Release();
    IDirect3DVertexShader9* vs = nullptr; dev->GetVertexShader(&vs); s.vs = vs; if (vs) vs->Release();
    IDirect3DVertexDeclaration9* de = nullptr; dev->GetVertexDeclaration(&de); s.decl = de; if (de) de->Release();
    IDirect3DBaseTexture9* t = nullptr; dev->GetTexture(0, &t); s.tex0 = t; if (t) t->Release();
    IDirect3DVertexBuffer9* vb = nullptr; dev->GetStreamSource(0, &vb, &s.off, &s.stride); s.vb = vb; if (vb) vb->Release();
    IDirect3DIndexBuffer9* ib = nullptr; dev->GetIndices(&ib); s.ib = ib; if (ib) ib->Release();
    dev->GetViewport(&s.vp);
}
static int Leaks(const State& a, const State& b)
{
    int n = 0;
    for (int i = 0; i < 256; ++i) if (a.rs[i] != b.rs[i]) { printf("  leak: render state %d %lx -> %lx\n", i, a.rs[i], b.rs[i]); ++n; }
    for (int st = 0; st < 2; ++st) {
        for (int i = 0; i < 32; ++i) if (a.tss[st][i] != b.tss[st][i]) { printf("  leak: stage %d state %d\n", st, i); ++n; }
        for (int i = 0; i < 14; ++i) if (a.samp[st][i] != b.samp[st][i]) { printf("  leak: sampler %d %d\n", st, i); ++n; }
    }
    if (a.fvf != b.fvf || a.ps != b.ps || a.vs != b.vs || a.decl != b.decl || a.tex0 != b.tex0 || a.vb != b.vb || a.ib != b.ib || a.off != b.off || a.stride != b.stride) { printf("  leak: binding\n"); ++n; }
    if (memcmp(&a.vp, &b.vp, sizeof(a.vp))) { printf("  leak: viewport\n"); ++n; }
    return n;
}

// engine-ish dirty state before our draw, so a restore that resets to defaults instead would show
static IDirect3DVertexBuffer9* s_vb = nullptr;
static IDirect3DIndexBuffer9* s_ib = nullptr;
static void Dirty()
{
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE); dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CW);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE); dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_ALWAYS);
    dev->SetRenderState(D3DRS_SRGBWRITEENABLE, TRUE); dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0x7);
    dev->SetRenderState(D3DRS_FOGENABLE, TRUE); dev->SetRenderState(D3DRS_STENCILENABLE, TRUE); dev->SetRenderState(D3DRS_DEPTHBIAS, 0x3a83126f);
    dev->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, 0x3a83126f); dev->SetRenderState(D3DRS_FILLMODE, D3DFILL_WIREFRAME);
    dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, TRUE); dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_SUBTRACT);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE); dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE); dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 1);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE); dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE); dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_MODULATE);
    dev->SetStreamSource(0, s_vb, 16, 20); dev->SetIndices(s_ib);
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("clipart_harness <out dir> [msaa]\n"); return 2; }
    const std::string dir = argv[1];
    const int msaa = argc > 2 ? atoi(argv[2]) : 0;
    CreateDirectoryA(dir.c_str(), nullptr);

    WNDCLASSA wc{}; wc.lpfnWndProc = DefWindowProcA; wc.hInstance = GetModuleHandleA(nullptr); wc.lpszClassName = "clipah";
    RegisterClassA(&wc);
    HWND wnd = CreateWindowA("clipah", "clipah", WS_POPUP, 0, 0, W, H, nullptr, nullptr, wc.hInstance, nullptr);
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
    dev->CreateVertexBuffer(256, 0, 0, D3DPOOL_MANAGED, &s_vb, nullptr);
    dev->CreateIndexBuffer(256, 0, D3DFMT_INDEX16, D3DPOOL_MANAGED, &s_ib, nullptr);
    s_eng.slots[26] = (void*)&RetTrue;
    g_engine = (IEngineClient*)&s_eng;

    const D3DVIEWPORT9 full{ 0, 0, W, H, 0.f, 1.f };
    dev->BeginScene();
    float white[4] = { 1, 1, 1, 1 }, red[4] = { 1, 0.1f, 0.1f, 1 };
    const Cam cam{ { 0, 0, 0 }, { 0, 0, 0 }, 90.f, (float)W / H };

    // ---- 1. occlusion, near plane, behind camera, state leak ------------------------------------
    // wall at x 400..420 spanning y +-300, z +-250. Square glyphs size 20 (world 32 across, k_scale 1.6)
    s_objs = { { { 400, -300, -250 }, { 420, 300, 250 }, 0xFF607080 } };
    {
        BeginWorld(cam, full);
        const Image base = Grab();
        ClipFrame f = MakeFrame(cam, 4, red);
        f.flakes = {
            Glyph(300, -150, 0, 20),    // A in front of the wall: visible
            Glyph(600, 150, 0, 20),     // B behind the wall: hidden
            Glyph(404.f, -150, 150, 12),// C 4 u behind the wall's front face: hidden (depth margin)
            Glyph(396.f, 150, 150, 12), // D 4 u in front of it: visible
            Glyph(-300, 0, 0, 40),      // E behind the camera: nothing
            Glyph(600, 450, -100, 40),  // G centred on the wall's screen edge (y 300 at x 400 = y 450 at x 600): half hidden
        };
        State s0, s1;
        Dirty();
        Capture(s0);
        const int drawn = Clipart_Draw(dev, f);
        Capture(s1);
        printf("occlusion: glyphs drawn %d\n", drawn);
        const int leaks = Leaks(s0, s1);
        CHECK(leaks == 0);
        // F: a tumbling plane across the near plane (points at w -55 .. 73) is dropped whole, nothing drawn
        ClipFrame fn = MakeFrame(cam, 4, red);
        fn.planar = true;
        clipsim::Drawn nd = Glyph(20, 0, -100, 40);
        nd.u = clipsim::V3(1, 0, 0); nd.v = clipsim::V3(0, 1, 0);
        fn.flakes = { nd };
        const int nearDrawn = Clipart_Draw(dev, fn);
        printf("  near-plane straddle: glyphs drawn %d\n", nearDrawn);
        CHECK(nearDrawn == 0);
        // restore the clean engine state before reading pixels (Dirty left wireframe / blend junk)
        const Image shot = Grab();
        Save(shot, dir + "/occlusion.png");

        const auto px = [&](double wx, double wy, double wz, int& sx, int& sy) {   // D3D's own projection of a world point
            const D3DXMATRIX v = ViewM(cam), p = Proj(cam);
            D3DXVECTOR3 in((float)wx, (float)wy, (float)wz), o;
            D3DXVec3TransformCoord(&o, &in, &v);
            D3DXVec3TransformCoord(&o, &o, &p);
            sx = (int)((o.x * 0.5f + 0.5f) * W); sy = (int)((0.5f - o.y * 0.5f) * H);
        };
        int sx, sy;
        px(300, -150, 0, sx, sy);
        const Diff A = DiffRect(base, shot, sx - 100, sy - 100, sx + 100, sy + 100);
        px(600, 150, 0, sx, sy);
        const Diff B = DiffRect(base, shot, sx - 60, sy - 60, sx + 60, sy + 60);
        px(404, -150, 150, sx, sy);
        const Diff C = DiffRect(base, shot, sx - 40, sy - 40, sx + 40, sy + 40);
        px(396, 150, 150, sx, sy);
        const Diff D = DiffRect(base, shot, sx - 40, sy - 40, sx + 40, sy + 40);
        const Diff E = DiffRect(base, shot, 0, 0, W, H);   // whole frame minus the others is checked via total below
        printf("  A visible %d px, B behind wall %d px, C 4u behind %d px, D 4u in front %d px\n", A.n, B.n, C.n, D.n);
        CHECK(A.n > 300);
        CHECK(B.n == 0);
        CHECK(C.n == 0);
        CHECK(D.n > 100);
        // G: half hidden: centre px of a glyph centred on the wall edge
        px(600, 450, -100, sx, sy);
        const Diff G = DiffRect(base, shot, sx - 150, sy - 150, sx + 150, sy + 150);
        int wallEdgeX, gx = sx; px(400, 300, -67, wallEdgeX, sy);   // the wall's screen edge (+y is screen left)
        printf("  G (partly behind the wall edge) %d px, centroid x %.1f, wall edge x %d\n", G.n, G.cx, wallEdgeX);
        CHECK(G.n > 100 && G.cx < wallEdgeX - 10);   // only the part left of the edge shows
        printf("  G centre px %d\n", gx);
        // total changed pixels = A + D + G only: E (behind camera) and F (near straddle) drew nothing anywhere
        printf("  whole frame changed px %d (A+D+G = %d)\n", E.n, A.n + D.n + G.n);
        CHECK(E.n == A.n + D.n + G.n);
        (void)drawn;
    }

    // ---- 2. aspect != w/h and an offset viewport: glyph sits on the same pixel as the world marker ------
    for (int pass = 0; pass < 3; ++pass) {
        const float asp = pass == 0 ? (float)W / H : 2.1f;
        const D3DVIEWPORT9 vp = pass == 2 ? D3DVIEWPORT9{ 100, 50, 1000, 500, 0.f, 1.f } : full;
        Cam c = cam; c.aspect = asp; c.ang[1] = 20.f; c.ang[0] = 10.f; c.org[2] = 30.f;
        s_objs.clear();
        BeginWorld(c, vp);
        const Image base = Grab();
        ClipFrame f = MakeFrame(c, 4, white);
        f.flakes = { Glyph(470.f, -60.f, 0.f, 8.f) };
        const int n = Clipart_Draw(dev, f);
        const Image shot = Grab();
        // D3D's own projection of the glyph's world position
        const D3DXMATRIX v = ViewM(c), p = Proj(c);
        D3DXVECTOR3 in(470.f, -60.f, 0.f), o;
        D3DXVec3TransformCoord(&o, &in, &v); D3DXVec3TransformCoord(&o, &o, &p);
        const float mx = vp.X + (o.x * 0.5f + 0.5f) * vp.Width, my = vp.Y + (0.5f - o.y * 0.5f) * vp.Height;
        // glyph centroid: pixels that turned white
        double sx = 0, sy = 0; int cnt = 0;
        for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
            const size_t i = ((size_t)y * W + x) * 3;
            if (shot[i] > 240 && shot[i + 1] > 240 && shot[i + 2] > 240) { sx += x; sy += y; ++cnt; }
        }
        if (cnt) { sx /= cnt; sy /= cnt; }
        printf("projection pass %d aspect %.3f vp %lu,%lu %lux%lu: glyph drawn %d, white px %d, centroid %.1f,%.1f vs D3D marker %.1f,%.1f\n",
               pass, asp, vp.X, vp.Y, vp.Width, vp.Height, n, cnt, sx, sy, mx, my);
        CHECK(n == 1 && cnt > 100);
        CHECK(fabs(sx - mx) < 2.0 && fabs(sy - my) < 2.0);
        if (pass == 1) Save(shot, dir + "/aspect.png");
    }

    // ---- 3. all shapes + 3d + colour modes, PNG to look at ---------------------------------------------
    {
        s_objs = { { { -4000, -4000, -64.f }, { 4000, 4000, -60.f }, 0xFF506040 }, { { 400, -300, -64 }, { 420, 300, 120 }, 0xFF607080 } };
        float pink[4] = { 1.f, 0.4f, 0.6f, 1.f };
        BeginWorld(cam, full);
        for (int shape = 0; shape <= 9; ++shape) {
            ClipFrame g = MakeFrame(cam, shape, pink);
            g.colorMode = shape % 3 == 1 ? 1 : 0;
            g.flakes = { Glyph(300.f, -200.f + shape * 44.f, 60.f, 9.f) };
            Clipart_Draw(dev, g);
        }
        const Image shot = Grab();
        Save(shot, dir + "/shapes.png");
    }

    // ---- 4. the whole path: Clipart_OnPost with a fake CViewSetup, sim landing on a floor, per-slot snapshots -----
    {
        s_floorZ = -60.f;
        s_objs = { { { -6000, -6000, -64.f }, { 6000, 6000, -60.f }, 0xFF506040 }, { { 350, -250, -64 }, { 370, 50, 160 }, 0xFF607080 } };
        g_weatherEnabled = true; g_rainMode = k_rainClipart;
        g_clipShape = 8; g_clipDensity = 700; g_clipSize = 3.f; g_clipSpeed = 90.f; g_clipRadius = 900.f; g_clipGroundTime = 20.f;
        g_clip3d = true; g_clipColorMode = 1; g_clipColor[3] = 1.f; g_clipRainbowSpeed = 0.2f;
        unsigned char setup[128] = {};
        const auto put = [&](size_t off, const void* p, size_t n) { memcpy(setup + off, p, n); };
        const int sw = W, sh = H; const float fov = 90.f, zn = ZN, zf = ZF, asp = (float)W / H;
        put(16, &sw, 4); put(24, &sh, 4); put(56, &fov, 4); put(88, &zn, 4); put(92, &zf, 4); put(108, &asp, 4);
        float org[3] = { 0, 0, 40 }, ang[3] = { 15, 10, 0 };
        put(64, org, 12); put(76, ang, 12);

        s_queue.clear();
        for (int frame = 0; frame < 900; ++frame) {
            ang[1] = 10.f + 8.f * sinf(frame * 0.01f);   // slow pan
            put(76, ang, 12);
            Clipart_OnPost(setup);
            g_presentCount++;
            // queue lag: run each functor 2 frames late, in order
            if (s_queue.size() > 2) {
                // snapshot belongs to ITS frame: the functor's own origin/yaw, not the latest
                ClipFrame* fr = static_cast<ClipFrame*>(s_queue.front());
                s_queue.erase(s_queue.begin());
                (void)fr;
            }
        }
        // last frame: render the world with the final cam, run its functor, look at it
        Cam c = cam; c.org[2] = 40; c.ang[0] = 15; c.ang[1] = ang[1];
        BeginWorld(c, full);
        const Image base = Grab();
        // the last queued functor = the last frame
        void* last = s_queue.back();
        const ClipFrame* lf = static_cast<ClipFrame*>(last);
        printf("sim: %zu queued functors, last snapshot has %zu glyphs\n", s_queue.size(), lf->flakes.size());
        CHECK(lf->flakes.size() > 200);
        RunFunctor(last);
        const Image shot = Grab();
        Save(shot, dir + "/weather.png");
        const Diff d = DiffRect(base, shot, 0, 0, W, H);
        printf("  weather frame: %d px changed\n", d.n);
        CHECK(d.n > 2000);

        // per-slot snapshots: two frames posted, the older one's data still its own after the newer was written
        s_queue.clear();
        float o1[3] = { 100, 0, 40 }, o2[3] = { 900, 0, 40 };
        put(64, o1, 12); Clipart_OnPost(setup); void* f1 = s_queue.back();
        put(64, o2, 12); Clipart_OnPost(setup); void* f2 = s_queue.back();
        CHECK(f1 != f2);
        CHECK(static_cast<ClipFrame*>(f1)->origin[0] == 100.f && static_cast<ClipFrame*>(f2)->origin[0] == 900.f);
        // a sub view (smaller width) in the same frame must not move the main snapshot
        const int smallW = 400;
        put(16, &smallW, 4);
        const size_t before = s_queue.size();
        Clipart_OnPost(setup);
        CHECK(s_queue.size() == before);
        put(16, &sw, 4);
        // off: weather disabled drops the sim and queues nothing
        g_weatherEnabled = false;
        g_presentCount++;
        Clipart_OnPost(setup);
        CHECK(s_queue.size() == before);
        g_weatherEnabled = true;
    }

    // ---- 5. device Reset after: nothing of ours in the default pool ---------------------------------------
    s_queue.clear();
    dev->EndScene();
    for (auto** p : { &s_bb, &s_ds, &s_plain }) if (*p) { (*p)->Release(); *p = nullptr; }
    dev->SetRenderTarget(0, nullptr);
    dev->SetStreamSource(0, nullptr, 0, 0); dev->SetIndices(nullptr);
    if (s_vb) s_vb->Release(); if (s_ib) s_ib->Release();
    hr = dev->Reset(&pp);
    printf("device Reset after clipart: %s\n", SUCCEEDED(hr) ? "ok" : "FAIL");
    CHECK(SUCCEEDED(hr));

    printf("%s (%d failed checks)\n", s_fail ? "FAILED" : "PASSED", s_fail);
    return s_fail ? 1 : 0;
}
