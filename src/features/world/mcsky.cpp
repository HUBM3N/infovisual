#include "globals.h"
#include "common.h"      // PatternScan
#include "mcsky_math.h"
#include "features/shaders/fx_mcsky.h"       // k_fxMcSkyBytes, compiled from fx_mcsky.hlsl by fxc
#include "features/postfx/screenfx.h"       // shared quad vs/decl, queue + flush helpers
#include "mcsky.h"
#include "skyfile.h"
#include "features/shaders/fx_skies.h"       // k_skies, k_sky_copy (fx_skies_build.py)
#include <vector>

// Minecraft sky/clouds. See mcsky_math.h for the pure math, fx_mcsky.hlsl for the pixel side.
//
// WHERE IT DRAWS. Right behind the engine's R_DrawSkyBox (hooked below; the engine only calls it for a
// view with DRAWWORLDLISTS_DRAW_SKYBOX). The quad sits at the depth clear value, so it lands on sky
// pixels only; world, particles, gun and hud draw on top. The sv_skyname override (visuals.cpp,
// g_enableSkybox) is a cvar write, not a hook, so it coexists: this pass just covers the sky it picks.

// main thread writes, render thread reads; torn read = one frame of a slightly wrong drift, never a crash
static volatile float s_offX = 0.f, s_offZ = 0.f;
static volatile float s_skyTime = 0.f;   // shader sky clock: speed integrated, so the slider never jumps the sky
static constexpr int  k_nSkies = (int)(sizeof(k_skies) / sizeof(k_skies[0]));
static_assert(k_nSkies == 22, "shSkyStyle max in config.cpp");
static bool FileWanted() { return g_skyFileEnable && g_skyFilePath[0]; }
static bool SkyWanted() { return g_mcSkyEnable || g_shSkyEnable || FileWanted(); }

const char* const* ShaderSky_Names(int* n)
{
    static const char* names[k_nSkies];
    for (int i = 0; i < k_nSkies; ++i) names[i] = k_skies[i].name;
    *n = k_nSkies;
    return names;
}

void McSky_UpdateView(const void* setup)
{
    static double last = 0.0;
    const double now = AnimTime(), dt = now - last;   // 0 for a second view of the same frame
    last = now;
    if (g_shSkyEnable && dt > 0.0 && dt < 1.0) s_skyTime = s_skyTime + (float)dt * g_shSkySpeed;
    if (FileWanted() && dt > 0.0 && dt < 1.0) SkyFile_Tick((float)dt * g_shSkySpeed);
    if (!g_mcSkyEnable || !setup) return;
    float o[3];
    __try { memcpy(o, (const char*)setup + 64, sizeof(o)); }   // CViewSetup::origin, same offset as screenfx.cpp
    __except (EXCEPTION_EXECUTE_HANDLER) { return; }
    float off[2];
    n_mc_world::CloudOffset(AnimTime(), o[0], o[1], off);
    s_offX = off[0];
    s_offZ = off[1];
}

// ---- render thread ---------------------------------------------------------------------
static IDirect3DPixelShader9* s_ps    = nullptr;
static IDirect3DTexture9*     s_cells = nullptr;
static IDirect3DTexture9*     s_sun   = nullptr;
static bool  s_failed = false;
static float s_sky[3], s_fog[3], s_sunSin = 0.f, s_sunCos = 1.f;
static bool  s_constsReady = false;

static IDirect3DPixelShader9* s_skyPs   = nullptr;   // the picked shader sky
static IDirect3DPixelShader9* s_copyPs  = nullptr;
static IDirect3DPixelShader9* s_filePs  = nullptr;   // the user's own picture
static int                    s_skyPsOf = -1;        // which one s_skyPs is, tried and refused included
static IDirect3DTexture9*     s_low     = nullptr;   // half size sky, stretched into place by s_copyPs
static IDirect3DSurface9*     s_lowSurf = nullptr;
static UINT                   s_lowW = 0, s_lowH = 0;
static void Low_Destroy()
{
    if (s_lowSurf) { s_lowSurf->Release(); s_lowSurf = nullptr; }
    if (s_low)     { s_low->Release();     s_low     = nullptr; }
    s_lowW = s_lowH = 0;
}

void McSky_Destroy()
{
    if (s_cells) { s_cells->Release(); s_cells = nullptr; }
    if (s_sun)   { s_sun->Release();   s_sun   = nullptr; }
    if (s_ps)    { s_ps->Release();    s_ps    = nullptr; }
    if (s_skyPs)  { s_skyPs->Release();  s_skyPs  = nullptr; }
    if (s_copyPs) { s_copyPs->Release(); s_copyPs = nullptr; }
    if (s_filePs) { s_filePs->Release(); s_filePs = nullptr; }
    s_skyPsOf = -1;
    SkyFile_ReleaseTextures();
    Low_Destroy();
}

// MANAGED first; a d3d9ex device refuses it, then DEFAULT + DYNAMIC (released before Reset by
// ScreenFx_Destroy). Same fallback as botox build_cells.
static IDirect3DTexture9* McTexture(IDirect3DDevice9* dev, UINT size, void (*fill)(uint32_t*, int))
{
    IDirect3DTexture9* tex = nullptr;
    if (FAILED(dev->CreateTexture(size, size, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, nullptr)) &&
        FAILED(dev->CreateTexture(size, size, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, nullptr)))
        return nullptr;
    D3DLOCKED_RECT lr{};
    if (!tex || FAILED(tex->LockRect(0, &lr, nullptr, 0))) { if (tex) tex->Release(); return nullptr; }
    fill(static_cast<uint32_t*>(lr.pBits), lr.Pitch / 4);
    tex->UnlockRect(0);
    return tex;
}

static void FillCells(uint32_t* p, int pitch) { n_mc_world::CellsArgb(p, pitch); }
static void FillSun(uint32_t* p, int pitch)
{
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x) p[y * pitch + x] = n_mc_sky::k_sun[y * 32 + x];
}

static bool McEnsure(IDirect3DDevice9* dev)
{
    if (s_ps && s_cells && s_sun) return true;
    if (s_failed) return false;

    if (!s_constsReady) {
        n_mc_world::SkyColor(s_sky);
        n_mc_world::FogColor(s_fog);
        const float a = n_mc_world::SunAngle();
        s_sunSin = sinf(a);
        s_sunCos = cosf(a);
        s_constsReady = true;
    }

    if (!s_ps) {
        std::vector<DWORD> code((sizeof(k_fxMcSkyBytes) + 3) / 4);
        memcpy(code.data(), k_fxMcSkyBytes, sizeof(k_fxMcSkyBytes));
        if (FAILED(dev->CreatePixelShader(code.data(), &s_ps)) || !s_ps) {
            s_ps = nullptr;
            s_failed = true;
            DebugLog("mcsky: the card refused the sky shader -- feature is off");
            return false;
        }
        DebugLog("mcsky: shader built");
    }
    if (!s_cells) s_cells = McTexture(dev, 256, FillCells);
    if (!s_sun)   s_sun   = McTexture(dev, 32, FillSun);
    if (!s_cells || !s_sun) {
        DebugLog("mcsky: cloud/sun texture creation failed -- feature is off");
        McSky_Destroy();
        s_failed = true;
        return false;
    }
    return true;
}

static bool ShEnsure(IDirect3DDevice9* dev)
{
    const int want = std::clamp(g_shSkyStyle, 0, k_nSkies - 1);
    if (s_skyPsOf != want) {
        if (s_skyPs) { s_skyPs->Release(); s_skyPs = nullptr; }
        s_skyPsOf = want;
        const HRESULT hr = dev->CreatePixelShader(k_skies[want].code, &s_skyPs);
        if (FAILED(hr)) s_skyPs = nullptr;
        DebugLog("shader sky: %s %s (0x%08lx)", k_skies[want].name, s_skyPs ? "built" : "REFUSED by the card", (unsigned long)hr);
    }
    if (!s_copyPs && FAILED(dev->CreatePixelShader(k_sky_copy, &s_copyPs))) s_copyPs = nullptr;
    return s_skyPs != nullptr;
}

// Half size target for a view of this size. Small views (water reflection) after a big one draw direct.
static bool LowReady(IDirect3DDevice9* dev, const D3DVIEWPORT9& vp)
{
    const UINT w = (vp.Width + 1) / 2, h = (vp.Height + 1) / 2;
    if (!s_copyPs) return false;
    if (s_low && s_lowW == w && s_lowH == h) return true;
    if (s_low && w <= s_lowW) return false;
    Low_Destroy();
    if (FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &s_low, nullptr)) ||
        FAILED(s_low->GetSurfaceLevel(0, &s_lowSurf))) { Low_Destroy(); return false; }
    s_lowW = w; s_lowH = h;
    return true;
}

static void SkyQuad(IDirect3DDevice9* dev, UINT w, UINT h, float z)
{
    // ScreenFx_DrawQuad's corners and half-texel shift, at the depth clear value instead of 0
    const float dx = 1.f / (float)w, dy = 1.f / (float)h;
    const FxQuadVert quad[4] = {
        { -1.f - dx,  1.f + dy, z, 1.f, 0.f, 0.f },
        {  1.f - dx,  1.f + dy, z, 1.f, 1.f, 0.f },
        { -1.f - dx, -1.f + dy, z, 1.f, 0.f, 1.f },
        {  1.f - dx, -1.f + dy, z, 1.f, 1.f, 1.f },
    };
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(FxQuadVert));
}

static void McDraw(IDirect3DDevice9* dev)
{
    if (!dev || g_eject || !SkyWanted() || !ScreenFx_QuadReady(dev)) return;
    SkyPicture pic{};
    const bool fil = FileWanted() && (s_filePs || SUCCEEDED(dev->CreatePixelShader(k_sky_file, &s_filePs))) && SkyFile_Picture(dev, pic);
    const bool shd = !fil && g_shSkyEnable && ShEnsure(dev);   // refused shader: the minecraft one may still draw
    if (!fil && !shd && (!g_mcSkyEnable || !McEnsure(dev))) return;

    // This view's own camera, exactly as the engine just drew its sky with it: vs c8..c11 =
    // cViewProj (common_vs_fxc.h:83), ps c30.w = gamma light scale (common_ps_fxc.h:49).
    float rows[4][4]{}, light[4]{}, rays[4][3]{};
    D3DVIEWPORT9 vp{};
    if (FAILED(dev->GetVertexShaderConstantF(8, rows[0], 4)) || FAILED(dev->GetViewport(&vp)) ||
        !vp.Width || !vp.Height || !n_mc_world::CornerRays(rows, rays)) {
        static bool logged = false;
        if (!logged) { logged = true; DebugLog("mcsky: no usable cViewProj at the sky draw -- sky skipped"); }
        return;
    }
    if (FAILED(dev->GetPixelShaderConstantF(30, light, 1))) light[3] = 1.f;

    DWORD zFunc = D3DCMP_LESSEQUAL;
    dev->GetRenderState(D3DRS_ZFUNC, &zFunc);
    const bool reversed = zFunc == D3DCMP_GREATER || zFunc == D3DCMP_GREATEREQUAL;

    static const D3DRENDERSTATETYPE k_rs[] = {
        D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ZFUNC, D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE,
        D3DRS_CULLMODE, D3DRS_SRGBWRITEENABLE, D3DRS_COLORWRITEENABLE, D3DRS_STENCILENABLE,
        D3DRS_CLIPPLANEENABLE, D3DRS_FILLMODE, D3DRS_FOGENABLE, D3DRS_SCISSORTESTENABLE,
    };
    const DWORD k_rsVal[] = {
        D3DZB_TRUE, FALSE, (DWORD)(reversed ? D3DCMP_GREATEREQUAL : D3DCMP_LESSEQUAL), FALSE, FALSE,
        D3DCULL_NONE, FALSE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE, FALSE,
        0, D3DFILL_SOLID, FALSE, FALSE,
    };
    constexpr int kRs = (int)(sizeof(k_rs) / sizeof(k_rs[0]));
    static_assert(sizeof(k_rsVal) / sizeof(k_rsVal[0]) == sizeof(k_rs) / sizeof(k_rs[0]), "state list");
    static const D3DSAMPLERSTATETYPE k_samp[] = {
        D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_MINFILTER, D3DSAMP_MAGFILTER, D3DSAMP_MIPFILTER, D3DSAMP_SRGBTEXTURE,
    };
    // s0 cells wrap (the grid tiles), s1 sun clamp
    const DWORD k_sampLow[6] = { D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP, D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTEXF_NONE, 0 };
    const DWORD k_sampFile[6] = { D3DTADDRESS_WRAP, D3DTADDRESS_CLAMP, D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTEXF_NONE, 0 };   // a panorama meets itself behind the eye
    const DWORD k_sampVal[2][6] = {
        { D3DTADDRESS_WRAP,  D3DTADDRESS_WRAP,  D3DTEXF_POINT, D3DTEXF_POINT, D3DTEXF_NONE, 0 },
        { D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP, D3DTEXF_POINT, D3DTEXF_POINT, D3DTEXF_NONE, 0 },
    };

    // ---- save. The shaderapi caches every one of these, ps constants included: a constant
    // left changed mid-scene would shade the next world surface with our numbers.
    DWORD oldRs[kRs]{}, oldSamp[2][6]{}, oldFvf = 0;
    float oldC[8][4]{};
    IDirect3DPixelShader9* oldPs = nullptr;
    IDirect3DVertexShader9* oldVs = nullptr;
    IDirect3DVertexDeclaration9* oldDecl = nullptr;
    IDirect3DBaseTexture9* oldTex[2]{};
    IDirect3DVertexBuffer9* oldStream = nullptr;
    IDirect3DIndexBuffer9* oldIdx = nullptr;
    UINT oldOff = 0, oldStride = 0;

    for (int i = 0; i < kRs; ++i) dev->GetRenderState(k_rs[i], &oldRs[i]);
    for (int u = 0; u < 2; ++u) {
        dev->GetTexture(u, &oldTex[u]);
        for (int i = 0; i < 6; ++i) dev->GetSamplerState(u, k_samp[i], &oldSamp[u][i]);
    }
    dev->GetPixelShader(&oldPs);
    dev->GetVertexShader(&oldVs);
    dev->GetVertexDeclaration(&oldDecl);
    dev->GetFVF(&oldFvf);
    dev->GetStreamSource(0, &oldStream, &oldOff, &oldStride);
    dev->GetIndices(&oldIdx);
    dev->GetPixelShaderConstantF(0, oldC[0], 8);

    // ---- draw
    for (int i = 0; i < kRs; ++i) dev->SetRenderState(k_rs[i], k_rsVal[i]);
    for (int u = 0; u < 2; ++u)
        for (int i = 0; i < 6; ++i) dev->SetSamplerState(u, k_samp[i], fil ? k_sampFile[i] : shd ? k_sampLow[i] : k_sampVal[u][i]);

    if (shd || fil) n_mc_world::TurnRays(g_shSkyYaw, g_shSkyTilt, rays);
    float c[8][4] = {
        { s_offX, s_offZ, n_mc_world::GammaScale(light[3]), 0.f },
        { s_sky[0], s_sky[1], s_sky[2], 0.f },
        { s_fog[0], s_fog[1], s_fog[2], 0.f },
        { s_sunSin, s_sunCos, 0.f, 0.f },
        { rays[0][0], rays[0][1], rays[0][2], 0.f },
        { rays[1][0], rays[1][1], rays[1][2], 0.f },
        { rays[2][0], rays[2][1], rays[2][2], 0.f },
        { rays[3][0], rays[3][1], rays[3][2], 0.f },
    };
    if (shd || fil) { c[0][0] = s_skyTime; c[0][1] = g_shSkyBrightness; }
    if (fil) { memcpy(c[1], pic.c1, sizeof(pic.c1)); memcpy(c[2], pic.c2, sizeof(pic.c2)); }
    dev->SetPixelShaderConstantF(0, c[0], 8);
    dev->SetTexture(0, fil ? pic.tex[0] : shd ? nullptr : s_cells);
    dev->SetTexture(1, fil ? pic.tex[1] : shd ? nullptr : s_sun);
    dev->SetPixelShader(fil ? s_filePs : shd ? s_skyPs : s_ps);
    ScreenFx_BindQuad(dev);

    const bool half = shd && (g_shSkyQuality == 2 || (g_shSkyQuality == 0 && k_skies[s_skyPsOf].heavy));
    if (half && LowReady(dev, vp)) {
        IDirect3DSurface9 *oldRt = nullptr, *oldDs = nullptr;
        if (SUCCEEDED(dev->GetRenderTarget(0, &oldRt)) && oldRt) {
            if (FAILED(dev->GetDepthStencilSurface(&oldDs))) oldDs = nullptr;
            dev->SetDepthStencilSurface(nullptr);       // depth can be multisampled, the target is not
            dev->SetRenderTarget(0, s_lowSurf);         // viewport = whole target
            SkyQuad(dev, s_lowW, s_lowH, 0.f);
            dev->SetRenderTarget(0, oldRt);
            dev->SetDepthStencilSurface(oldDs);
            dev->SetViewport(&vp);
            dev->SetTexture(0, s_low);
            dev->SetPixelShader(s_copyPs);
            oldRt->Release();
            if (oldDs) oldDs->Release();
        }
    }
    SkyQuad(dev, vp.Width, vp.Height, reversed ? 0.f : 1.f);

    // ---- restore
    dev->SetPixelShaderConstantF(0, oldC[0], 8);
    dev->SetPixelShader(oldPs);
    dev->SetVertexShader(oldVs);
    if (oldDecl) dev->SetVertexDeclaration(oldDecl); else dev->SetFVF(oldFvf);
    dev->SetStreamSource(0, oldStream, oldOff, oldStride);
    dev->SetIndices(oldIdx);
    for (int u = 0; u < 2; ++u) {
        dev->SetTexture(u, oldTex[u]);
        for (int i = 0; i < 6; ++i) dev->SetSamplerState(u, k_samp[i], oldSamp[u][i]);
    }
    for (int i = 0; i < kRs; ++i) dev->SetRenderState(k_rs[i], oldRs[i]);

    for (IUnknown* held : { (IUnknown*)oldPs, (IUnknown*)oldVs, (IUnknown*)oldDecl, (IUnknown*)oldTex[0],
                            (IUnknown*)oldTex[1], (IUnknown*)oldStream, (IUnknown*)oldIdx })
        if (held) held->Release();

    static bool logged = false;
    if (!logged) {
        logged = true;
        DebugLog("%s: sky drew %ux%u at the skybox draw (gamma %.2f, %s z)", fil ? "sky file" : shd ? "shader sky" : "mcsky", (unsigned)vp.Width,
                 (unsigned)vp.Height, n_mc_world::GammaScale(light[3]), reversed ? "reversed" : "normal");
    }
}

// ---- the call queue ----------------------------------------------------------------------
// Faked CFunctor, same shape as screenfx.cpp's FxFunctor: AddRef, Release, dtor, operator().
// File-static, never freed. Runs on the render thread at the position it was queued from.
struct McFunctor { void** vfptr; };
static int   __fastcall McFn_AddRef (void*)             { return 1; }
static int   __fastcall McFn_Release(void*)             { return 1; }
static void* __fastcall McFn_Dtor   (void* p, unsigned) { return p; }
static void  __fastcall McFn_Call   (void*)
{
    ++g_hookDepth;   // eject drains on it before tearing anything down
    struct Dec { ~Dec() { --g_hookDepth; } } _dec;
    McDraw(g_d3dDev);
}
static void* s_mcFnVt[4] = { (void*)&McFn_AddRef, (void*)&McFn_Release, (void*)&McFn_Dtor, (void*)&McFn_Call };
static McFunctor s_mcFunctor = { s_mcFnVt };

void McSky_OnSkyBoxDrawn()
{
    if (!SkyWanted() || g_eject || (s_failed && !g_shSkyEnable && !FileWanted())) return;
    const DWORD present = ScreenFx_PresentTid();
    if (!present) return;

    // The sky faces go out through a dynamic mesh the shaderapi may still be holding (buffered
    // primitives flush on the next engine state change). Unflushed, the last face would reach d3d
    // AFTER our quad and, being $ignorez, paint straight over it. Flush first, either mode.
    if (!ScreenFx_FlushRenderContext()) {
        static bool logged = false;
        if (!logged) { logged = true; DebugLog("mcsky: render context flush failed -- a sky face may cover the pass"); }
    }

    // Queue first, never "am I the presenting thread": a map load presents from main, so the present tid is
    // stale in a map's first frames. Multicore: sky was recorded, ours queues behind it.
    if (!ScreenFx_QueueFunctor(&s_mcFunctor)) {
        // no queue = single threaded, the sky was just issued
        if (GetCurrentThreadId() == present) { McDraw(g_d3dDev); return; }
        static bool logged = false;
        if (!logged) {
            logged = true;
            DebugLog("mcsky: call queue refused at the sky draw (thread %lu, render thread %lu) -- "
                     "minecraft sky off under multicore, mat_queue_mode 0 brings it back",
                     GetCurrentThreadId(), present);
        }
    }
}

// ---- R_DrawSkyBox(float zFar, int flags), engine.dll, gl_warp.cpp. Disassembled: xmm0 -> zFar, edx -> flags,
// then r_drawskybox / mat_loadtextures GetInt, sv_skyname compare. tools/check_sigs.py pins the hit.
using R_DrawSkyBox_t = void(__fastcall*)(float, int);
static R_DrawSkyBox_t o_R_DrawSkyBox = nullptr;

static void __fastcall h_R_DrawSkyBox(float zFar, int flags)
{
    ++g_miscHookDepth;
    struct Dec { ~Dec() { --g_miscHookDepth; } } _dec;
    o_R_DrawSkyBox(zFar, flags);
    if (!g_eject && SkyWanted()) McSky_OnSkyBoxDrawn();
}

void McSky_Install(HMODULE engine)
{
    if (o_R_DrawSkyBox || !engine) return;
    uint8_t* fn = PatternScan(engine, "48 8B C4 55 53 41 54 41 55 48 8D A8 ? ? ? ? 48 81 EC ? ? ? ? 33 DB");
    if (fn && MH_CreateHook(fn, (LPVOID)h_R_DrawSkyBox, (LPVOID*)&o_R_DrawSkyBox) == MH_OK) {
        MH_EnableHook(fn);
        DebugLog("mcsky: R_DrawSkyBox hook installed at %p", (void*)fn);
    } else {
        o_R_DrawSkyBox = nullptr;
        DebugLog("mcsky: R_DrawSkyBox sig missed or hook failed -- minecraft sky off");
    }
}
