// Gate test + offline D3D9 run for the aspect ratio row and the resolution spoofer.
//   res_spoof_test                    maths + source wiring (gate, no GPU)
//   res_spoof_test gpu <out dir> [4]  the crunch pass on a real hidden device (msaa 0 or 4): crunched look,
//                                     no state leak, alpha kept, Reset ok. PNGs land in <out dir>.
// Build + run: cmake --build build --config Release --target res_spoof_test && build\Release\res_spoof_test.exe
#include "features/postfx/res_spoof.h"
#include "globals.h"

#include <d3dx9.h>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

// ---- what res_spoof.cpp links against
static bool s_verbose = false;
void DebugLog(const char* fmt, ...)
{
    if (!s_verbose) return;
    va_list a; va_start(a, fmt); vprintf(fmt, a); va_end(a); printf("\n");
}
std::atomic<bool> g_eject{ false };

static int s_failed = 0, s_checks = 0;
#define CHECK(cond) do { ++s_checks; if (!(cond)) { std::printf("FAIL line %d: %s\n", __LINE__, #cond); ++s_failed; } } while (0)
static bool Near(double a, double b, double e = 1e-4) { return std::fabs(a - b) <= e; }

static std::string Slurp(const std::string& p)
{
    std::ifstream f(p, std::ios::binary);
    if (!f) { std::printf("FAIL: cannot open %s\n", p.c_str()); ++s_failed; return {}; }
    std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
    return s;
}
static bool Has(const std::string& s, const char* t) { return s.find(t) != std::string::npos; }
static size_t At(const std::string& s, const char* t) { return s.find(t); }

// ==== maths ===================================================================================
static void Maths()
{
    rsp::Vars v; v.spoof = true; v.width = 1024; v.height = 768;
    int w = 0, h = 0;
    rsp::TargetSize(v, 1280, 720, w, h);            CHECK(w == 1024 && h == 720);    // lines clamp to the screen
    rsp::TargetSize(v, 1920, 1080, w, h);           CHECK(w == 1024 && h == 768);
    v.stretch = false;
    rsp::TargetSize(v, 1920, 1080, w, h);           CHECK(w == 1365 && h == 768);    // line count at the screen's shape
    rsp::TargetSize(v, 1280, 720, w, h);            CHECK(w == 1280 && h == 720);    // not smaller: nothing to crunch
    CHECK(!rsp::CrunchesScreen(1280, 720, 1280, 720));
    CHECK(rsp::CrunchesScreen(1365, 768, 1920, 1080));
    CHECK(rsp::CrunchesScreen(1920, 540, 1920, 1080));

    // Crunches: unknown screen = assume yes; eject / off = no
    v = rsp::Vars{}; v.spoof = true;
    CHECK(rsp::Crunches(v));
    v.screenW = 1280; v.screenH = 720; v.width = 1920; v.height = 1080; CHECK(!rsp::Crunches(v));
    v.height = 480; CHECK(rsp::Crunches(v));
    v.eject = true; CHECK(!rsp::Crunches(v) && !rsp::Enabled(v));
    v = rsp::Vars{}; CHECK(!rsp::Enabled(v) && !rsp::Crunches(v));

    // aspect wanted
    float a = 0.f;
    v = rsp::Vars{};                                CHECK(rsp::AspectWanted(v) == 0.f);                       // all off = engine default
    v.aspectEnable = true; v.aspectRatio = 1.5f;    CHECK((a = rsp::AspectWanted(v)) > 0.f && Near(a, 1.5));
    v.aspectRatio = 9.f;                            CHECK((a = rsp::AspectWanted(v)) > 0.f && Near(a, 4.0));         // slider range
    v.aspectRatio = 0.1f;                           CHECK((a = rsp::AspectWanted(v)) > 0.f && Near(a, 0.5));
    v.eject = true;                                 CHECK(rsp::AspectWanted(v) == 0.f);                       // eject = engine default
    v = rsp::Vars{}; v.spoof = true; v.stretch = true; v.width = 1024; v.height = 768; v.aspectEnable = true; v.aspectRatio = 2.f;
    CHECK((a = rsp::AspectWanted(v)) > 0.f && Near(a, 1024.0 / 768.0));                                              // stretched res wins
    v.stretch = false;                              CHECK((a = rsp::AspectWanted(v)) > 0.f && Near(a, 2.0));          // unstretched: aspect row
    v.stretch = true; v.screenW = 800; v.screenH = 600;   // screen not bigger than the res: no crunch, no stretch
    CHECK((a = rsp::AspectWanted(v)) > 0.f && Near(a, 2.0));
    v.aspectEnable = false;                         CHECK(rsp::AspectWanted(v) == 0.f);

    // the view aspect the passes use
    CHECK(Near(rsp::ViewAspect(0.f, 1920, 1080), 1920.0 / 1080.0));
    CHECK(Near(rsp::ViewAspect(1.3333f, 1920, 1080), 1.3333));
    CHECK(Near(rsp::ViewAspect(-1.f, 1280, 720), 1280.0 / 720.0));
    CHECK(Near(rsp::ViewAspect(500.f, 1280, 720), 1280.0 / 720.0));       // offsets wrong -> frame shape
    CHECK(Near(rsp::ViewAspect(0.f, 100, 0), 1.777778, 1e-5));

    // why it matters: engine projection y = Y / (Z * tanX / aspect). Reconstruct a point from NDC + depth.
    const double tanX = std::tan(45.0 * 3.14159265358979 / 180.0), W = 1920, H = 1080, ar = 4.0 / 3.0, Z = 300, X = 120, Y = 80;
    const double ndcX = X / (Z * tanX), ndcY = Y / (Z * tanX / ar);
    const double yOld = ndcY * Z * tanX / (W / H), yNew = ndcY * Z * tanX / rsp::ViewAspect((float)ar, (float)W, (float)H);
    CHECK(Near(yNew, Y, 1e-3));
    CHECK(std::fabs(yOld - Y) > 10.0);                                   // the old w/h reconstruction is far off
    (void)ndcX;

    CHECK(std::size(rsp::k_resolutions) == 20);
    for (const rsp::Res& r : rsp::k_resolutions) CHECK(r.w >= 32 && r.h >= 32);
}

// ==== source wiring ===========================================================================
static void Wiring(const std::string& dir)
{
    const std::string rnd = Slurp(dir + "/core/render.cpp"), vis = Slurp(dir + "/world/visuals.cpp"), sfx = Slurp(dir + "/postfx/screenfx.cpp"),
                      sfh = Slurp(dir + "/postfx/screenfx.h"), cfg = Slurp(dir + "/core/config.cpp");
    // crunch sits after the bloom fallback and before the blur copy + ImGui frame, and is released with the device
    const size_t pf = At(rnd, "SceneFx_PresentFallback(dev);"), rs = At(rnd, "ResSpoof_Frame(dev);"),
                 nf = At(rnd, "ImGui_ImplDX9_NewFrame();");
    CHECK(pf != std::string::npos && rs != std::string::npos && pf < rs);
    CHECK(rs < nf);
    CHECK(Has(rnd, "ResSpoof_Destroy();      // capture + low res target") && Has(rnd, "ScreenFx_Destroy();\n    ResSpoof_Destroy();"));
    // r_aspectratio goes through the cvar hold, user's value back on eject
    CHECK(Has(vis, "const float ar = ResSpoof_Aspect(); s_holdAspect.Apply(ar > 0.f, ar);"));   // value read AFTER the call
    CHECK(Has(vis, "&s_holdHoliday, &s_holdAspect })"));
    // CViewSetup::m_flAspectRatio: +0x6c, read next to the existing offsets and handed to every projection consumer
    CHECK(Has(sfx, "k_vsAspect  = 108") && Has(sfx, "s_viewAspect = asp"));
    CHECK(Has(sfx, "Dof_UpdateFocus(origin, angles, fov, asp)"));
    CHECK(Has(sfh, "float aspect;") && Has(sfh, "FxAspect"));
    CHECK(Has(Slurp(dir + "/postfx/ssao.cpp"), "FxAspect(view, width, height)"));
    CHECK(Has(Slurp(dir + "/postfx/frameblend.cpp"), "FxAspect(view, width, height)"));
    CHECK(Has(Slurp(dir + "/postfx/reflections.cpp"), "FxAspect(view, width, height)"));
    CHECK(!Has(Slurp(dir + "/postfx/ssao.cpp"), ": 1.777778f;") && !Has(Slurp(dir + "/postfx/reflections.cpp"), "width / height : 1.777778f"));
    // settings saved, all off by default
    for (const char* k : { "\"aspectEnable\"", "\"aspectValue\"", "\"resSpoof\"", "\"resSpoofStretch\"", "\"resSpoofW\"", "\"resSpoofH\"" })
        CHECK(Has(cfg, k));
    CHECK(!g_aspectEnable && !g_resSpoof);
}

// ==== D3D9 run ================================================================================
static IDirect3DDevice9* dev = nullptr;
static IDirect3DTexture9* stateTex = nullptr;
static constexpr int W = 1280, H = 720;

struct Img { int w = 0, h = 0; std::vector<unsigned> px; };   // 0xAARRGGBB

static Img Read(IDirect3DSurface9* bb, D3DFORMAT fmt)
{
    Img o; o.w = W; o.h = H; o.px.resize((size_t)W * H);
    IDirect3DSurface9 *plain = nullptr, *sys = nullptr;
    dev->CreateRenderTarget(W, H, fmt, D3DMULTISAMPLE_NONE, 0, FALSE, &plain, nullptr);
    dev->CreateOffscreenPlainSurface(W, H, fmt, D3DPOOL_SYSTEMMEM, &sys, nullptr);
    dev->StretchRect(bb, nullptr, plain, nullptr, D3DTEXF_NONE);
    dev->GetRenderTargetData(plain, sys);
    D3DLOCKED_RECT lr{};
    if (SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
        for (int y = 0; y < H; ++y) memcpy(&o.px[(size_t)y * W], (char*)lr.pBits + (size_t)y * lr.Pitch, W * 4);
        sys->UnlockRect();
    }
    sys->Release(); plain->Release();
    return o;
}

static void SavePng(const Img& im, const std::string& path)
{
    IDirect3DSurface9* sys = nullptr;
    dev->CreateOffscreenPlainSurface(W, H, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr);
    D3DLOCKED_RECT lr{};
    sys->LockRect(&lr, nullptr, 0);
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) ((unsigned*)((char*)lr.pBits + (size_t)y * lr.Pitch))[x] = im.px[(size_t)y * W + x] | 0xFF000000;
    sys->UnlockRect();
    D3DXSaveSurfaceToFileA(path.c_str(), D3DXIFF_PNG, sys, nullptr, nullptr);
    sys->Release();
}

struct Vtx { float x, y, z, rhw; DWORD c; };
static void Quad(float l, float t, float r, float b, DWORD c)
{
    const Vtx q[4] = { { l, t, 0.f, 1.f, c }, { r, t, 0.f, 1.f, c }, { l, b, 0.f, 1.f, c }, { r, b, 0.f, 1.f, c } };
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(Vtx));
}

// a frame with everything the pass has to handle: a smooth gradient, a 1 px checker, 1 px white lines,
// a hard red box, flat colour. Alpha 0x40 everywhere (the backbuffer alpha carries scene depth).
static void Scene()
{
    dev->SetRenderState(D3DRS_ZENABLE, FALSE); dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE); dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0x0f); dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR); dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE); dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetPixelShader(nullptr); dev->SetVertexShader(nullptr); dev->SetTexture(0, nullptr);
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2); dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2); dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    dev->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_ARGB(0x40, 40, 60, 90), 1.f, 0);
    // gradient strip
    {
        const Vtx g[4] = { { 0.f, 0.f, 0.f, 1.f, D3DCOLOR_ARGB(0x40, 0, 0, 0) }, { 640.f, 0.f, 0.f, 1.f, D3DCOLOR_ARGB(0x40, 255, 255, 255) },
                           { 0.f, 120.f, 0.f, 1.f, D3DCOLOR_ARGB(0x40, 0, 0, 0) }, { 640.f, 120.f, 0.f, 1.f, D3DCOLOR_ARGB(0x40, 255, 255, 255) } };
        dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, g, sizeof(Vtx));
    }
    // 1 px checker 640..800 x 200..360 (as quads, one per row of cells)
    for (int y = 200; y < 360; ++y)
        for (int x = 640; x < 800; x += 2)
            Quad((float)(x + (y & 1)), (float)y, (float)(x + (y & 1) + 1), (float)y + 1.f, D3DCOLOR_ARGB(0x40, 255, 255, 255));
    // 1 px lines
    for (int x = 100; x < 400; x += 6) Quad((float)x, 200.f, (float)x + 1.f, 400.f, D3DCOLOR_ARGB(0x40, 255, 255, 255));
    Quad(900.f, 300.f, 1100.f, 500.f, D3DCOLOR_ARGB(0x40, 255, 0, 0));
    Quad(0.f, 600.f, 1280.f, 720.f, D3DCOLOR_ARGB(0x40, 200, 180, 40));
}

static double Lap(const Img& im, int x0, int y0, int x1, int y1)   // high-frequency energy of the luma
{
    auto L = [&](int x, int y) { const unsigned p = im.px[(size_t)y * im.w + x]; return 0.299 * ((p >> 16) & 255) + 0.587 * ((p >> 8) & 255) + 0.114 * (p & 255); };
    double s = 0; int n = 0;
    for (int y = y0 + 1; y < y1 - 1; ++y) for (int x = x0 + 1; x < x1 - 1; ++x) {
        const double d = 4 * L(x, y) - L(x - 1, y) - L(x + 1, y) - L(x, y - 1) - L(x, y + 1); s += d * d; ++n;
    }
    return s / n;
}
static double MeanLuma(const Img& im, int x0, int y0, int x1, int y1)
{
    double s = 0; int n = 0;
    for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) { const unsigned p = im.px[(size_t)y * im.w + x]; s += ((p >> 16) & 255) + ((p >> 8) & 255) + (p & 255); ++n; }
    return s / (3.0 * n);
}
static int MaxDiff(const Img& a, const Img& b, unsigned mask)
{
    int m = 0;
    for (size_t i = 0; i < a.px.size(); ++i)
        for (int s = 0; s < 32; s += 8) if (mask >> s & 255) m = std::max(m, std::abs((int)(a.px[i] >> s & 255) - (int)(b.px[i] >> s & 255)));
    return m;
}

// what a w x h res can hold of `src`, blown up again: area mean down, then area mean of the solid blocks up
static Img Area(const Img& s, int w, int h)
{
    Img o; o.w = w; o.h = h; o.px.resize((size_t)w * h);
    const double fx = (double)s.w / w, fy = (double)s.h / h;
    for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
        const double x0 = x * fx, x1 = x0 + fx, y0 = y * fy, y1 = y0 + fy;
        double c[3]{}, n = 0;
        for (int j = (int)y0; j < y1 && j < s.h; ++j) for (int i = (int)x0; i < x1 && i < s.w; ++i) {
            const double k = (std::min(x1, i + 1.0) - std::max(x0, (double)i)) * (std::min(y1, j + 1.0) - std::max(y0, (double)j));
            const unsigned p = s.px[(size_t)j * s.w + i];
            for (int q = 0; q < 3; ++q) c[q] += k * (p >> (q * 8) & 255);
            n += k;
        }
        unsigned v = 0;
        for (int q = 0; q < 3; ++q) v |= (unsigned)std::lround(c[q] / n) << (q * 8);
        o.px[(size_t)y * w + x] = v;
    }
    return o;
}
static int RefDiff(const Img& base, const Img& got, int w, int h) { return MaxDiff(Area(Area(base, w, h), W, H), got, 0x00FFFFFF); }

static const D3DRENDERSTATETYPE k_probeRs[] = { D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE, D3DRS_CULLMODE, D3DRS_LIGHTING,
    D3DRS_FOGENABLE, D3DRS_SCISSORTESTENABLE, D3DRS_STENCILENABLE, D3DRS_CLIPPING, D3DRS_SRGBWRITEENABLE, D3DRS_COLORWRITEENABLE, D3DRS_CLIPPLANEENABLE,
    D3DRS_FILLMODE, D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_ALPHAFUNC, D3DRS_ALPHAREF, D3DRS_ZFUNC, D3DRS_STENCILFUNC, D3DRS_BLENDOP, D3DRS_SHADEMODE };

struct StateDump
{
    DWORD rs[std::size(k_probeRs)]{}, ss[8]{}, ts[8]{}, fvf = 0; D3DVIEWPORT9 vp{}; RECT sc{};
    IDirect3DSurface9 *rt = nullptr, *ds = nullptr; IDirect3DBaseTexture9* tex = nullptr; IDirect3DVertexShader9* vs = nullptr; IDirect3DPixelShader9* ps = nullptr;
    IDirect3DVertexBuffer9* vb = nullptr; UINT off = 0, stride = 0; float psc[8]{};
    ~StateDump() { for (IUnknown* u : { (IUnknown*)rt, (IUnknown*)ds, (IUnknown*)tex, (IUnknown*)vs, (IUnknown*)ps, (IUnknown*)vb }) if (u) u->Release(); }
};
static void Dump(StateDump& d)
{
    for (size_t i = 0; i < std::size(k_probeRs); ++i) dev->GetRenderState(k_probeRs[i], &d.rs[i]);
    const D3DSAMPLERSTATETYPE ss[] = { D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_MINFILTER, D3DSAMP_MAGFILTER, D3DSAMP_MIPFILTER, D3DSAMP_MAXMIPLEVEL, D3DSAMP_SRGBTEXTURE, D3DSAMP_MIPMAPLODBIAS };
    for (int i = 0; i < 8; ++i) dev->GetSamplerState(0, ss[i], &d.ss[i]);
    const D3DTEXTURESTAGESTATETYPE ts[] = { D3DTSS_COLOROP, D3DTSS_COLORARG1, D3DTSS_COLORARG2, D3DTSS_ALPHAOP, D3DTSS_ALPHAARG1, D3DTSS_ALPHAARG2, D3DTSS_TEXCOORDINDEX, D3DTSS_TEXTURETRANSFORMFLAGS };
    for (int i = 0; i < 8; ++i) dev->GetTextureStageState(0, ts[i], &d.ts[i]);
    dev->GetFVF(&d.fvf); dev->GetViewport(&d.vp); dev->GetScissorRect(&d.sc);
    dev->GetRenderTarget(0, &d.rt); dev->GetDepthStencilSurface(&d.ds); dev->GetTexture(0, &d.tex);
    dev->GetVertexShader(&d.vs); dev->GetPixelShader(&d.ps); dev->GetStreamSource(0, &d.vb, &d.off, &d.stride); dev->GetPixelShaderConstantF(0, d.psc, 2);
}
static int Leaks(const StateDump& a, const StateDump& b)
{
    int n = 0;
    for (size_t i = 0; i < std::size(k_probeRs); ++i) if (a.rs[i] != b.rs[i]) { printf("  leak rs %d: %lu -> %lu\n", (int)k_probeRs[i], a.rs[i], b.rs[i]); ++n; }
    for (int i = 0; i < 8; ++i) if (a.ss[i] != b.ss[i]) { printf("  leak sampler %d\n", i); ++n; }
    for (int i = 0; i < 8; ++i) if (a.ts[i] != b.ts[i]) { printf("  leak stage %d\n", i); ++n; }
    if (memcmp(a.psc, b.psc, sizeof a.psc)) { printf("  leak ps constants\n"); ++n; }
    if (a.fvf != b.fvf) { printf("  leak fvf\n"); ++n; }
    if (memcmp(&a.vp, &b.vp, sizeof a.vp)) { printf("  leak viewport\n"); ++n; }
    if (memcmp(&a.sc, &b.sc, sizeof a.sc)) { printf("  leak scissor\n"); ++n; }
    if (a.rt != b.rt || a.ds != b.ds || a.tex != b.tex || a.vs != b.vs || a.ps != b.ps || a.vb != b.vb) { printf("  leak binding\n"); ++n; }
    return n;
}

static int Gpu(const std::string& outDir, int msaa)
{
    CreateDirectoryA(outDir.c_str(), nullptr);
    WNDCLASSA wc{}; wc.lpfnWndProc = DefWindowProcA; wc.hInstance = GetModuleHandleA(nullptr); wc.lpszClassName = "rsh";
    RegisterClassA(&wc);
    HWND wnd = CreateWindowA("rsh", "rsh", WS_POPUP, 0, 0, W, H, nullptr, nullptr, wc.hInstance, nullptr);
    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
    D3DPRESENT_PARAMETERS pp{};
    pp.BackBufferWidth = W; pp.BackBufferHeight = H; pp.BackBufferFormat = D3DFMT_A8R8G8B8; pp.BackBufferCount = 1;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.hDeviceWindow = wnd; pp.Windowed = TRUE;
    pp.MultiSampleType = (D3DMULTISAMPLE_TYPE)msaa;
    pp.EnableAutoDepthStencil = TRUE; pp.AutoDepthStencilFormat = D3DFMT_D24S8;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    HRESULT hr = d3d ? d3d->CreateDevice(0, D3DDEVTYPE_HAL, wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE | D3DCREATE_MULTITHREADED, &pp, &dev) : E_FAIL;
    if (FAILED(hr)) { printf("no d3d9 device 0x%08lx (msaa %d)\n", (unsigned long)hr, msaa); return 2; }
    printf("device ok, msaa %d\n", msaa);
    const std::string tag = "msaa" + std::to_string(msaa);

    int leaks = 0;
    auto frame = [&](Img& out) {
        IDirect3DSurface9* bb = nullptr; dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
        dev->BeginScene(); Scene(); dev->EndScene();
        // odd state the pass must hand back untouched (set after the scene: it would wreck the picture)
        dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CW); dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
        dev->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE); dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0x0b);
        dev->SetRenderState(D3DRS_SRGBWRITEENABLE, TRUE); dev->SetRenderState(D3DRS_FOGENABLE, TRUE);
        dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT); dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
        dev->SetTexture(0, stateTex);
        { const float c[8] = { 1, 2, 3, 4, 5, 6, 7, 8 }; dev->SetPixelShaderConstantF(0, c, 2); }
        {
            StateDump before, after;
            Dump(before);
            ResSpoof_Frame(dev);
            Dump(after);
            leaks += Leaks(before, after);
        }
        out = Read(bb, D3DFMT_A8R8G8B8);
        bb->Release();
    };
    auto set = [&](bool on, bool stretch, int w, int h) { g_resSpoof = on; g_resSpoofStretch = stretch; g_resSpoofW = w; g_resSpoofH = h; };

    dev->CreateTexture(4, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &stateTex, nullptr);

    Img base, off, crunched;
    set(false, true, 1024, 768);
    frame(off);
    SavePng(off, outDir + "/" + tag + "_off.png");
    base = off;

    // 1. off = bit exact no-op (second frame must equal the first)
    { Img again; frame(again); CHECK(MaxDiff(base, again, 0xFFFFFFFF) == 0); }

    // 2. on, stretch to fill, 1024x768 on 1280x720 (target 1024x720)
    set(true, true, 1024, 768);
    frame(crunched);
    SavePng(crunched, outDir + "/" + tag + "_1024x768_stretch.png");
    CHECK(MaxDiff(base, crunched, 0x00FFFFFF) > 20);                      // the frame changed
    CHECK(MaxDiff(base, crunched, 0xFF000000) == 0);                      // alpha (scene depth) untouched
    const double hfBefore = Lap(base, 640, 200, 800, 360), hfAfter = Lap(crunched, 640, 200, 800, 360);
    printf("  checker hf energy %.0f -> %.0f\n", hfBefore, hfAfter);
    CHECK(hfAfter < hfBefore * 0.5);                                      // 1 px detail crunched away
    const double mb = MeanLuma(base, 640, 200, 800, 360), ma = MeanLuma(crunched, 640, 200, 800, 360);
    CHECK(std::fabs(mb - ma) < 6.0);                                      // brightness kept (box average, no gamma shift)
    CHECK(std::fabs(MeanLuma(base, 0, 0, 1280, 720) - MeanLuma(crunched, 0, 0, 1280, 720)) < 3.0);
    CHECK(MaxDiff(base, crunched, 0x00FFFFFF) < 255);
    // the smooth gradient survives
    CHECK(std::fabs(MeanLuma(base, 300, 20, 340, 100) - MeanLuma(crunched, 300, 20, 340, 100)) < 4.0);
    // 1:1 = every pixel is what that res holds: exact area mean of the frame, shown as solid blocks
    { const int d = RefDiff(base, crunched, 1024, 720); printf("  1024x720 vs exact: max diff %d\n", d); CHECK(d <= 3); }
    set(true, true, 640, 480);
    { Img im; frame(im); const int d = RefDiff(base, im, 640, 480); printf("  640x480 vs exact: max diff %d\n", d); CHECK(d <= 3);
      SavePng(im, outDir + "/" + tag + "_640x480_stretch.png"); }

    // 3. stretch off, 640x480 -> 853x480 at the screen's shape, still full frame (no bars)
    set(true, false, 640, 480);
    { Img im; frame(im); SavePng(im, outDir + "/" + tag + "_640x480_nostretch.png");
      CHECK(MaxDiff(base, im, 0x00FFFFFF) > 20);
      CHECK(Lap(im, 640, 200, 800, 360) < hfBefore * 0.25);
      for (int x : { 0, 1, 2, 640, 1277, 1278, 1279 }) { const unsigned p = im.px[(size_t)360 * W + x]; CHECK((p & 0xFFFFFF) != 0); }   // no black bars
      for (int y : { 0, 1, 2, 359, 717, 718, 719 }) { const unsigned p = im.px[(size_t)y * W + 640]; CHECK((p & 0xFFFFFF) != 0); } }

    // 4. res >= screen: nothing to crunch
    set(true, true, 1920, 1080);
    { Img im; frame(im); CHECK(MaxDiff(base, im, 0xFFFFFFFF) == 0); }

    // 5. eject = off even with the setting on
    set(true, true, 640, 480); g_eject = true;
    { Img im; frame(im); CHECK(MaxDiff(base, im, 0xFFFFFFFF) == 0); }
    g_eject = false;

    // 6. Reset with the pass live: targets freed first, Reset ok, pass runs again
    set(true, true, 800, 600);
    { Img im; frame(im); CHECK(MaxDiff(base, im, 0x00FFFFFF) > 20); }
    ResSpoof_Destroy();
    hr = dev->Reset(&pp);
    printf("  Reset: 0x%08lx\n", (unsigned long)hr);
    CHECK(SUCCEEDED(hr));
    // Reset puts the states back to defaults, so the reference is retaken
    Img base2; set(false, true, 800, 600); frame(base2);
    set(true, true, 800, 600);
    { Img im; frame(im); CHECK(MaxDiff(base2, im, 0x00FFFFFF) > 20); SavePng(im, outDir + "/" + tag + "_800x600_after_reset.png"); }

    // 7. off again frees the targets (Reset would fail with a live DEFAULT pool target otherwise)
    set(false, true, 800, 600);
    { Img im; frame(im); CHECK(MaxDiff(base2, im, 0xFFFFFFFF) == 0); }
    hr = dev->Reset(&pp);
    CHECK(SUCCEEDED(hr));
    printf("  Reset with the pass off: 0x%08lx\n", (unsigned long)hr);

    CHECK(leaks == 0);   // every frame above, pass on and off
    if (stateTex) stateTex->Release();
    ResSpoof_Destroy();
    dev->Release(); d3d->Release();
    return 0;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc >= 3 && !strcmp(argv[1], "gpu")) {
        int msaa = 0;
        for (int i = 3; i < argc; ++i) { if (!strcmp(argv[i], "-v")) s_verbose = true; else msaa = atoi(argv[i]); }
        const int rc = Gpu(argv[2], msaa);
        printf("%d checks, %d failed\n%s\n", s_checks, s_failed, rc ? "NO DEVICE" : (s_failed ? "FAILED" : "PASSED"));
        return rc ? rc : (s_failed ? 1 : 0);
    }
    Maths();
#ifdef RES_SRC_DIR
    Wiring(RES_SRC_DIR);
#endif
    printf("%d checks, %d failed\n%s\n", s_checks, s_failed, s_failed ? "FAILED" : "PASSED");
    return s_failed ? 1 : 0;
}
