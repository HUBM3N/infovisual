#include "res_spoof.h"
#include "features/shaders/fx_res.h"
#include "globals.h"
#include <atomic>
#include <iterator>

// botox res_spoof.cpp on_present, trimmed: no overlay pass (our ImGui draws after this, at full res),
// no net graph scaling. Resize = fx_res.hlsl: exact area mean down, solid pixel blocks up.

namespace {

// exactly what the quad touches, saved and put back by hand (never a state block under the engine's cache)
constexpr D3DRENDERSTATETYPE k_rs[] = { D3DRS_ZENABLE,           D3DRS_ZWRITEENABLE,      D3DRS_ALPHABLENDENABLE,
                                        D3DRS_ALPHATESTENABLE,   D3DRS_CULLMODE,          D3DRS_LIGHTING,
                                        D3DRS_FOGENABLE,         D3DRS_SCISSORTESTENABLE, D3DRS_STENCILENABLE,
                                        D3DRS_CLIPPING,          D3DRS_SRGBWRITEENABLE,   D3DRS_COLORWRITEENABLE,
                                        D3DRS_CLIPPLANEENABLE,   D3DRS_FILLMODE };
constexpr DWORD k_rsVal[] = { FALSE, FALSE, FALSE, FALSE, D3DCULL_NONE, FALSE, FALSE, FALSE, FALSE, FALSE, FALSE, 0x0f, 0, D3DFILL_SOLID };
constexpr int   k_rsColorWrite = 11;   // index of D3DRS_COLORWRITEENABLE above

struct StageState { DWORD stage; D3DTEXTURESTAGESTATETYPE type; DWORD value; };
constexpr StageState k_ts[] = {
    { 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1 },   { 0, D3DTSS_COLORARG1, D3DTA_TEXTURE },
    { 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1 },   { 0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE },
    { 0, D3DTSS_TEXCOORDINDEX, 0 },             { 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE },
    { 1, D3DTSS_COLOROP, D3DTOP_DISABLE },      { 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE },
};

constexpr D3DSAMPLERSTATETYPE k_ss[] = { D3DSAMP_ADDRESSU,  D3DSAMP_ADDRESSV,    D3DSAMP_MINFILTER,   D3DSAMP_MAGFILTER,
                                         D3DSAMP_MIPFILTER, D3DSAMP_MAXMIPLEVEL, D3DSAMP_SRGBTEXTURE, D3DSAMP_MIPMAPLODBIAS };
constexpr DWORD k_ssVal[] = { D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP, D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTEXF_NONE, 0, FALSE, 0 };

static_assert(std::size(k_rs) == std::size(k_rsVal));
static_assert(std::size(k_ss) == std::size(k_ssVal));
static_assert(k_rs[k_rsColorWrite] == D3DRS_COLORWRITEENABLE);

struct Saved
{
    IDirect3DVertexShader9*      vs = nullptr;
    IDirect3DPixelShader9*       ps = nullptr;
    IDirect3DVertexDeclaration9* decl = nullptr;
    IDirect3DBaseTexture9*       tex = nullptr;
    IDirect3DSurface9*           rt = nullptr;
    IDirect3DSurface9*           ds = nullptr;
    IDirect3DVertexBuffer9*      stream = nullptr;
    IDirect3DIndexBuffer9*       indices = nullptr;
    UINT  streamOffset = 0, streamStride = 0;
    DWORD fvf = 0;
    D3DVIEWPORT9 vp{};
    RECT  scissor{};
    bool  scissorOk = false;
    float psc[8]{};   // c0, c1: source caches pixel shader constants
    DWORD rs[std::size(k_rs)]{};
    DWORD ts[std::size(k_ts)]{};
    DWORD ss[std::size(k_ss)]{};
};

void Save(IDirect3DDevice9* dev, Saved& s)
{
    dev->GetVertexShader(&s.vs);
    dev->GetPixelShader(&s.ps);
    dev->GetPixelShaderConstantF(0, s.psc, 2);
    dev->GetVertexDeclaration(&s.decl);
    dev->GetFVF(&s.fvf);
    dev->GetTexture(0, &s.tex);
    dev->GetViewport(&s.vp);
    s.scissorOk = SUCCEEDED(dev->GetScissorRect(&s.scissor));   // SetRenderTarget resets it too
    if (FAILED(dev->GetRenderTarget(0, &s.rt))) s.rt = nullptr;
    if (FAILED(dev->GetDepthStencilSurface(&s.ds))) s.ds = nullptr;
    dev->GetStreamSource(0, &s.stream, &s.streamOffset, &s.streamStride);
    dev->GetIndices(&s.indices);
    for (size_t i = 0; i < std::size(k_rs); ++i) dev->GetRenderState(k_rs[i], &s.rs[i]);
    for (size_t i = 0; i < std::size(k_ts); ++i) dev->GetTextureStageState(k_ts[i].stage, k_ts[i].type, &s.ts[i]);
    for (size_t i = 0; i < std::size(k_ss); ++i) dev->GetSamplerState(0, k_ss[i], &s.ss[i]);
}

void SetQuadState(IDirect3DDevice9* dev)
{
    for (size_t i = 0; i < std::size(k_rs); ++i) dev->SetRenderState(k_rs[i], k_rsVal[i]);
    for (size_t i = 0; i < std::size(k_ts); ++i) dev->SetTextureStageState(k_ts[i].stage, k_ts[i].type, k_ts[i].value);
    for (size_t i = 0; i < std::size(k_ss); ++i) dev->SetSamplerState(0, k_ss[i], k_ssVal[i]);
    dev->SetVertexShader(nullptr);
    dev->SetVertexDeclaration(nullptr);
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
}

// DrawPrimitiveUP nulls stream 0 + indices, and source skips the re-bind when its cache matches:
// they go back with everything else. SetFVF / SetVertexDeclaration write the same slot, so only the
// one that was in force is restored.
void Restore(IDirect3DDevice9* dev, Saved& s)
{
    if (s.rt) dev->SetRenderTarget(0, s.rt);   // resets viewport + scissor: the saved ones go back after
    if (s.scissorOk) dev->SetScissorRect(&s.scissor);
    dev->SetDepthStencilSurface(s.ds);
    dev->SetStreamSource(0, s.stream, s.streamOffset, s.streamStride);
    dev->SetIndices(s.indices);
    dev->SetVertexShader(s.vs);
    dev->SetPixelShader(s.ps);
    dev->SetPixelShaderConstantF(0, s.psc, 2);
    if (s.decl) dev->SetVertexDeclaration(s.decl); else dev->SetFVF(s.fvf);
    dev->SetTexture(0, s.tex);
    dev->SetViewport(&s.vp);
    for (size_t i = 0; i < std::size(k_rs); ++i) dev->SetRenderState(k_rs[i], s.rs[i]);
    for (size_t i = 0; i < std::size(k_ts); ++i) dev->SetTextureStageState(k_ts[i].stage, k_ts[i].type, s.ts[i]);
    for (size_t i = 0; i < std::size(k_ss); ++i) dev->SetSamplerState(0, k_ss[i], s.ss[i]);
    for (IUnknown* held : { (IUnknown*)s.vs, (IUnknown*)s.ps, (IUnknown*)s.decl, (IUnknown*)s.tex, (IUnknown*)s.rt,
                            (IUnknown*)s.ds, (IUnknown*)s.stream, (IUnknown*)s.indices })
        if (held) held->Release();
    s = Saved{};
}

// the whole sw x sh texture onto a w x h target, texel centres on pixel centres. ps null = plain bilinear.
bool DrawQuad(IDirect3DDevice9* dev, IDirect3DTexture9* tex, int sw, int sh, int w, int h, IDirect3DPixelShader9* ps, D3DTEXTUREFILTERTYPE filter)
{
    struct Vtx { float x, y, z, rhw, u, v; };
    const float l = -0.5f, t = -0.5f, r = (float)w - 0.5f, b = (float)h - 0.5f;
    const Vtx q[4] = { { l, t, 0.f, 1.f, 0.f, 0.f }, { r, t, 0.f, 1.f, 1.f, 0.f },
                       { l, b, 0.f, 1.f, 0.f, 1.f }, { r, b, 0.f, 1.f, 1.f, 1.f } };
    const float c[8] = { (float)sw, (float)sh, 1.f / sw, 1.f / sh, (float)sw / w, (float)sh / h, 0.f, 0.f };
    dev->SetTexture(0, tex);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, filter);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, filter);
    dev->SetPixelShader(ps);
    dev->SetPixelShaderConstantF(0, c, 2);
    return SUCCEEDED(dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(Vtx)));
}

IDirect3DTexture9* s_capture = nullptr;       // full-res copy of the frame
IDirect3DSurface9* s_captureSurf = nullptr;
IDirect3DTexture9* s_target = nullptr;        // the spoofed res
IDirect3DSurface9* s_targetSurf = nullptr;
int s_w = 0, s_h = 0, s_builtW = 0, s_builtH = 0;
D3DFORMAT s_fmt = D3DFMT_UNKNOWN;
IDirect3DPixelShader9 *s_psDown = nullptr, *s_psUp = nullptr;
std::atomic<int> s_screenW{ 0 }, s_screenH{ 0 };

template <class T> void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }

void Release()
{
    Drop(s_targetSurf);
    Drop(s_target);
    Drop(s_captureSurf);
    Drop(s_capture);
    s_w = s_h = s_builtW = s_builtH = 0;
    s_fmt = D3DFMT_UNKNOWN;
}

// a failed build is not retried every frame, only once the size / format asked for changes
struct BuildKey { int sw, sh, w, h; D3DFORMAT fmt; };
BuildKey s_failedKey{ 0, 0, 0, 0, D3DFMT_UNKNOWN };

bool Build(IDirect3DDevice9* dev, int sw, int sh, int w, int h, D3DFORMAT fmt)
{
    Release();
    if (s_failedKey.sw == sw && s_failedKey.sh == sh && s_failedKey.w == w && s_failedKey.h == h && s_failedKey.fmt == fmt)
        return false;
    if (!s_psDown || !s_psUp)
    {
        Drop(s_psDown); Drop(s_psUp);
        if (FAILED(dev->CreatePixelShader((const DWORD*)k_fxResDown, &s_psDown)) ||
            FAILED(dev->CreatePixelShader((const DWORD*)k_fxResUp, &s_psUp)))
        {
            Drop(s_psDown); Drop(s_psUp);
            DebugLog("resolution spoofer: ps_2_b refused, plain bilinear (soft picture)");
        }
    }
    bool ok = SUCCEEDED(dev->CreateTexture(sw, sh, 1, D3DUSAGE_RENDERTARGET, fmt, D3DPOOL_DEFAULT, &s_capture, nullptr));
    ok = ok && SUCCEEDED(s_capture->GetSurfaceLevel(0, &s_captureSurf)) &&
         SUCCEEDED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, fmt, D3DPOOL_DEFAULT, &s_target, nullptr)) &&
         SUCCEEDED(s_target->GetSurfaceLevel(0, &s_targetSurf));
    if (!ok)
    {
        Release();
        s_failedKey = { sw, sh, w, h, fmt };
        DebugLog("resolution spoofer: CreateTexture failed for %dx%d on %dx%d -- off until the res changes", w, h, sw, sh);
        return false;
    }
    s_failedKey = { 0, 0, 0, 0, D3DFMT_UNKNOWN };
    s_w = w; s_h = h; s_fmt = fmt; s_builtW = sw; s_builtH = sh;
    DebugLog("resolution spoofer: %dx%d -> %dx%d, exact %d", w, h, sw, sh, s_psDown ? 1 : 0);
    return true;
}

// the pass itself, scene already open (or the runtime does not care, as for ImGui at Present)
bool Crunch(IDirect3DDevice9* dev, IDirect3DSurface9* bb, const D3DSURFACE_DESC& desc, int w, int h)
{
    if (FAILED(dev->StretchRect(bb, nullptr, s_captureSurf, nullptr, D3DTEXF_NONE))) return false;

    Saved st;
    Save(dev, st);
    SetQuadState(dev);
    dev->SetDepthStencilSurface(nullptr);

    const int sw = (int)desc.Width, sh = (int)desc.Height;
    bool drawn = SUCCEEDED(dev->SetRenderTarget(0, s_targetSurf)) &&
                 DrawQuad(dev, s_capture, sw, sh, w, h, s_psDown, s_psDown ? D3DTEXF_POINT : D3DTEXF_LINEAR);
    if (drawn && SUCCEEDED(dev->SetRenderTarget(0, bb)))
    {
        const D3DVIEWPORT9 full{ 0, 0, desc.Width, desc.Height, 0.f, 1.f };
        dev->SetViewport(&full);
        // rgb only: the backbuffer alpha holds scene depth and must stay put
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
        drawn = DrawQuad(dev, s_target, w, h, sw, sh, s_psUp, D3DTEXF_LINEAR);
    }
    else drawn = false;

    Restore(dev, st);
    return drawn;
}

} // namespace

rsp::Vars ResSpoof_Vars()
{
    rsp::Vars v;
    v.spoof        = g_resSpoof;
    v.stretch      = g_resSpoofStretch;
    v.width        = g_resSpoofW;
    v.height       = g_resSpoofH;
    v.aspectEnable = g_aspectEnable;
    v.aspectRatio  = g_aspectValue;
    v.eject        = g_eject;
    v.screenW      = s_screenW.load(std::memory_order_relaxed);
    v.screenH      = s_screenH.load(std::memory_order_relaxed);
    return v;
}

float ResSpoof_Aspect() { return rsp::AspectWanted(ResSpoof_Vars()); }

void ResSpoof_Destroy()
{
    Release();
    Drop(s_psDown); Drop(s_psUp);
    s_failedKey = { 0, 0, 0, 0, D3DFMT_UNKNOWN };   // a reset / new device may well build it
}

void ResSpoof_Frame(IDirect3DDevice9* dev)
{
    if (!dev) return;
    const rsp::Vars v = ResSpoof_Vars();
    if (!rsp::Enabled(v)) { if (s_target) Release(); return; }

    // only the swap chain's backbuffer (the frame the player sees)
    IDirect3DSurface9* bb = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return;
    D3DSURFACE_DESC desc{};
    if (FAILED(bb->GetDesc(&desc))) { bb->Release(); return; }
    const int sw = (int)desc.Width, sh = (int)desc.Height;
    s_screenW.store(sw);
    s_screenH.store(sh);

    int w = 0, h = 0;
    rsp::TargetSize(v, sw, sh, w, h);
    if (!rsp::CrunchesScreen(w, h, sw, sh)) { Release(); bb->Release(); return; }

    if (!s_targetSurf || s_w != w || s_h != h || s_fmt != desc.Format || s_builtW != sw || s_builtH != sh)
        if (!Build(dev, sw, sh, w, h, desc.Format)) { bb->Release(); return; }

    // Present is outside the game's scene; if one is somehow open BeginScene fails and we draw in it
    const bool began = SUCCEEDED(dev->BeginScene());
    if (!Crunch(dev, bb, desc, w, h))
    {
        static bool warned = false;
        if (!warned) { warned = true; DebugLog("resolution spoofer: a pass step failed"); }
    }
    if (began) dev->EndScene();
    bb->Release();
}
