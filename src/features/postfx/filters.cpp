#include "screenfx.h"
#include "features/shaders/fx_filters.h"
#include "looks.h"

#include <algorithm>
#include <math.h>
#include <string.h>
#include <vector>

// Sharpen / grain / vignette / invert / posterize / deband / channel shift, one ps_3_0 pass over a copy
// of the finished frame (fx_filters.hlsl, maths from botox-tf2 colorcorrect.cpp). Render thread, from
// SceneFx_Draw right after color correction: gun in, hud not.

static IDirect3DPixelShader9* s_ps        = nullptr;
static IDirect3DTexture9*     s_sceneTex  = nullptr;
static IDirect3DSurface9*     s_sceneSurf = nullptr;
static int      s_w = 0, s_h = 0;
static bool     s_failed = false;
static unsigned s_grainFrame = 0;

enum { F_SHARPEN = 6, F_GRAIN, F_VIGNETTE, F_INVERT, F_POSTERIZE, F_DEBAND, F_COUNT };   // bool registers

static bool ShiftOn()
{
    return g_shiftEnable && !g_shiftDepth &&   // depth based: DepthFx_Warp draws it
           (g_shiftRed[0] != 0.f || g_shiftRed[1] != 0.f || g_shiftGreen[0] != 0.f ||
            g_shiftGreen[1] != 0.f || g_shiftBlue[0] != 0.f || g_shiftBlue[1] != 0.f);
}

static bool Stages(BOOL (&on)[F_COUNT])
{
    memset(on, 0, sizeof(on));
    on[F_SHARPEN]   = g_sharpenEnable   && g_sharpenStrength > 0.f;
    on[F_GRAIN]     = g_grainEnable     && g_grainIntensity > 0.f;
    on[F_VIGNETTE]  = g_vignetteEnable  && (g_vignetteColor[3] > 0.f || g_vignetteBlur > 0.f);
    on[F_INVERT]    = g_invertEnable    && g_invertStrength > 0.f;
    on[F_POSTERIZE] = g_posterizeEnable && g_posterizeStrength > 0.f;
    on[F_DEBAND]    = g_debandEnable;
    for (BOOL b : on) if (b) return true;
    return ShiftOn();
}

bool Filters_Wanted() { BOOL on[F_COUNT]; return !s_failed && (Stages(on) || Looks_Wanted()); }

void Filters_Destroy()
{
    Looks_Destroy();
    if (s_sceneSurf) { s_sceneSurf->Release(); s_sceneSurf = nullptr; }
    if (s_sceneTex)  { s_sceneTex->Release();  s_sceneTex  = nullptr; }
    if (s_ps)        { s_ps->Release();        s_ps        = nullptr; }
    s_w = s_h = 0;
}

static bool Ensure(IDirect3DDevice9* dev, const D3DSURFACE_DESC& desc)
{
    if (s_ps && s_sceneTex && s_w == (int)desc.Width && s_h == (int)desc.Height) return true;
    Filters_Destroy();

    std::vector<DWORD> code((sizeof(k_fxFiltersBytes) + 3) / 4);
    memcpy(code.data(), k_fxFiltersBytes, sizeof(k_fxFiltersBytes));
    if (FAILED(dev->CreatePixelShader(code.data(), &s_ps)) || !s_ps) {
        s_ps = nullptr;
        s_failed = true;
        DebugLog("filters: the card refused the shader -- sharpen / grain / vignette / filters are off");
        return false;
    }

    HRESULT hr = dev->CreateTexture(desc.Width, desc.Height, 1, D3DUSAGE_RENDERTARGET, desc.Format,
                                    D3DPOOL_DEFAULT, &s_sceneTex, nullptr);
    if (FAILED(hr) || FAILED(s_sceneTex->GetSurfaceLevel(0, &s_sceneSurf))) {
        static bool logged = false;
        if (!logged) { logged = true; DebugLog("filters: frame copy failed 0x%08lx", (unsigned long)hr); }
        Filters_Destroy();
        return false;
    }
    s_w = (int)desc.Width; s_h = (int)desc.Height;
    DebugLog("filters: built %dx%d", s_w, s_h);
    return true;
}

static const D3DRENDERSTATETYPE k_rs[] = {
    D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_SEPARATEALPHABLENDENABLE,
    D3DRS_ALPHATESTENABLE, D3DRS_CULLMODE, D3DRS_SCISSORTESTENABLE, D3DRS_SRGBWRITEENABLE,
    D3DRS_COLORWRITEENABLE, D3DRS_STENCILENABLE, D3DRS_FOGENABLE, D3DRS_CLIPPLANEENABLE, D3DRS_FILLMODE,
};
static const DWORD k_rsVal[] = {
    FALSE, FALSE, FALSE, FALSE,
    FALSE, D3DCULL_NONE, FALSE, FALSE,
    // alpha = engine's dest-alpha depth, left alone
    D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE, FALSE, FALSE, 0, D3DFILL_SOLID,
};
static const D3DSAMPLERSTATETYPE k_samp[] = {
    D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER, D3DSAMP_SRGBTEXTURE,
};
static const DWORD k_sampVal[] = {
    D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP, D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTEXF_NONE, 0,
};
static constexpr int k_nRs = (int)(sizeof(k_rs) / sizeof(k_rs[0]));
static constexpr int k_nSamp = (int)(sizeof(k_samp) / sizeof(k_samp[0]));
static_assert(sizeof(k_rsVal) / sizeof(k_rsVal[0]) == k_nRs && sizeof(k_sampVal) / sizeof(k_sampVal[0]) == k_nSamp, "state lists");

static constexpr int k_first = 7, k_nConst = 12;   // c7..c18

static void FillConstants(float (&c)[k_nConst][4], const BOOL (&on)[F_COUNT])
{
    const float w = (float)s_w, h = (float)s_h;
    const auto set = [&](int reg, float x, float y, float z, float q) {
        float* v = c[reg - k_first]; v[0] = x; v[1] = y; v[2] = z; v[3] = q;
    };

    const float vigBlur = on[F_VIGNETTE] ? std::max(g_vignetteBlur, 0.f) : 0.f;
    set(7, g_vignetteRadius, g_vignetteRadius + std::max(g_vignetteFeather, 0.001f),
        (w / h) / std::max(g_vignetteAspect, 0.1f), g_vignetteInvert ? 1.f : 0.f);
    set(8, g_vignetteColor[0], g_vignetteColor[1], g_vignetteColor[2], g_vignetteColor[3]);

    // deband: 12 taps from 1 px, r = max(r + 1, r * q), q bisected so tap 12 lands on 5 x radius
    const float radius = std::clamp(g_debandRadius, 4.f, 48.f);
    const int   rays   = std::clamp(g_debandQuality, 1, 4) * 4;
    float lo = 1.f, hi = 4.f;
    for (int i = 0; i < 32; ++i) {
        const float q = (lo + hi) * 0.5f;
        float reach = 1.f;
        for (int t = 1; t < 12; ++t) reach = std::max(reach + 1.f, reach * q);
        (reach < 5.f * radius ? lo : hi) = q;
    }
    const float growth = (lo + hi) * 0.5f;
    float weight = 0.f, reach = 1.f, last = 0.f;   // same walk as the shader, summed once here
    for (int t = 0; t < 12; ++t) {
        weight += sqrtf(reach) * exp2f(-reach * 1.4426950f / radius) * (reach - last);
        last  = reach;
        reach = std::max(reach + 1.f, reach * growth);
    }
    const float turn = 6.28318531f / (float)rays;
    set(9, vigBlur, vigBlur > 0.f ? 1.f : 0.f, cosf(turn), sinf(turn));

    const float k = ShiftOn() ? 1.f : 0.f;   // off = zero offsets, shader reads the same texel 3x
    set(10, k * g_shiftRed[0] / w,  k * g_shiftRed[1] / h, k * g_shiftGreen[0] / w, k * g_shiftGreen[1] / h);
    set(11, k * g_shiftBlue[0] / w, k * g_shiftBlue[1] / h, w, h);

    set(12, g_grainRespPos, 1.f / std::max(g_grainRespRange, 0.01f), g_grainRespMin, 0.f);
    set(13, 1.f / w, 1.f / h, g_sharpenStrength, g_sharpenThreshold);

    const unsigned n     = s_grainFrame++;
    const float    angle = fmodf((float)(n % 4096u) * 2.39996323f, 6.28318531f);
    const float    size  = std::max(g_grainSize, 0.5f);
    set(14, cosf(angle), sinf(angle), (float)(n % 256u) / 256.f + 0.5f / 256.f, g_grainIntensity);
    set(15, w / size, h / size, w / h, 0.f);

    set(16, std::clamp(g_debandStrength, 1.f, 50.f) * 0.001f, 1.4426950f / radius,
        g_debandDither / (16.f * 255.f), (float)(n % 64u) * 5.588238f);
    set(17, (float)rays, (float)(std::clamp(g_posterizeLevels, 2, 64) - 1), g_posterizeDither, g_posterizeStrength);
    set(18, g_invertStrength, g_invertMode == 1 ? 1.f : 0.f, growth, 1.f / ((float)rays * weight));
}

// bb = bound backbuffer. Returns the frame as it was before this pass, or null if nothing drew.
IDirect3DTexture9* Filters_Apply(IDirect3DDevice9* dev, IDirect3DSurface9* bb)
{
    BOOL on[F_COUNT];
    D3DSURFACE_DESC desc{};
    if (!dev || !bb || !Filters_Wanted() || FAILED(bb->GetDesc(&desc))) return nullptr;
    if (!ScreenFx_QuadReady(dev) || !Ensure(dev, desc)) return nullptr;
    const bool stages = Stages(on), looks = Looks_Active(dev);
    if (!stages && !looks) return nullptr;   // kill effect waiting for a kill
    if (FAILED(dev->StretchRect(bb, nullptr, s_sceneSurf, nullptr, D3DTEXF_NONE))) return nullptr;

    float c[k_nConst][4];
    FillConstants(c, on);

    // ---- save
    IDirect3DSurface9 *oldRt = nullptr, *oldDs = nullptr;
    IDirect3DPixelShader9* oldPs = nullptr;
    IDirect3DVertexShader9* oldVs = nullptr;
    IDirect3DVertexDeclaration9* oldDecl = nullptr;
    IDirect3DBaseTexture9* oldTex = nullptr;
    IDirect3DVertexBuffer9* oldStream = nullptr;
    IDirect3DIndexBuffer9* oldIdx = nullptr;
    UINT  oldOff = 0, oldStride = 0;
    DWORD oldFvf = 0, oldRs[k_nRs]{}, oldSamp[k_nSamp]{};
    float oldC[k_nConst][4]{};
    BOOL  oldB[F_COUNT]{};
    D3DVIEWPORT9 oldVp{};

    dev->GetRenderTarget(0, &oldRt);
    if (FAILED(dev->GetDepthStencilSurface(&oldDs))) oldDs = nullptr;
    dev->GetPixelShader(&oldPs);
    dev->GetVertexShader(&oldVs);
    dev->GetVertexDeclaration(&oldDecl);
    dev->GetFVF(&oldFvf);
    dev->GetTexture(0, &oldTex);
    dev->GetStreamSource(0, &oldStream, &oldOff, &oldStride);
    dev->GetIndices(&oldIdx);
    dev->GetViewport(&oldVp);
    for (int i = 0; i < k_nRs; ++i)   dev->GetRenderState(k_rs[i], &oldRs[i]);
    for (int i = 0; i < k_nSamp; ++i) dev->GetSamplerState(0, k_samp[i], &oldSamp[i]);
    dev->GetPixelShaderConstantF(k_first, oldC[0], k_nConst);
    dev->GetPixelShaderConstantB(0, oldB, F_COUNT);

    // ---- draw
    dev->SetDepthStencilSurface(nullptr);
    dev->SetRenderTarget(0, bb);
    const D3DVIEWPORT9 vp{ 0, 0, (DWORD)s_w, (DWORD)s_h, 0.f, 1.f };
    dev->SetViewport(&vp);
    for (int i = 0; i < k_nRs; ++i)   dev->SetRenderState(k_rs[i], k_rsVal[i]);
    for (int i = 0; i < k_nSamp; ++i) dev->SetSamplerState(0, k_samp[i], k_sampVal[i]);
    ScreenFx_BindQuad(dev);
    if (stages) {
        dev->SetTexture(0, s_sceneTex);
        dev->SetPixelShaderConstantF(k_first, c[0], k_nConst);
        dev->SetPixelShaderConstantB(0, on, F_COUNT);
        dev->SetPixelShader(s_ps);
        ScreenFx_DrawQuad(dev, s_w, s_h);
    }
    if (looks) Looks_Draw(dev, bb, s_sceneTex, !stages, desc);

    // ---- restore (constants before shader: its defs win their own registers back)
    dev->SetPixelShaderConstantF(k_first, oldC[0], k_nConst);
    dev->SetPixelShaderConstantB(0, oldB, F_COUNT);
    dev->SetPixelShader(oldPs);
    dev->SetVertexShader(oldVs);
    if (oldDecl) dev->SetVertexDeclaration(oldDecl); else dev->SetFVF(oldFvf);
    dev->SetStreamSource(0, oldStream, oldOff, oldStride);
    dev->SetIndices(oldIdx);
    dev->SetTexture(0, oldTex);
    for (int i = 0; i < k_nSamp; ++i) dev->SetSamplerState(0, k_samp[i], oldSamp[i]);
    for (int i = 0; i < k_nRs; ++i)   dev->SetRenderState(k_rs[i], oldRs[i]);
    if (oldRt) dev->SetRenderTarget(0, oldRt);
    dev->SetViewport(&oldVp);
    dev->SetDepthStencilSurface(oldDs);

    for (IUnknown* held : { (IUnknown*)oldRt, (IUnknown*)oldDs, (IUnknown*)oldPs, (IUnknown*)oldVs, (IUnknown*)oldDecl,
                            (IUnknown*)oldTex, (IUnknown*)oldStream, (IUnknown*)oldIdx })
        if (held) held->Release();

    static bool logged = false;
    if (!logged) { logged = true; DebugLog("^FX: filters drew %dx%d", s_w, s_h); }
    return s_sceneTex;
}
