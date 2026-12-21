#include "screenfx.h"
#include "features/shaders/fx_ao_prepare.h"
#include "features/shaders/fx_ao_occlusion.h"
#include "features/shaders/fx_ao_composite.h"

// Ambient occlusion off shared INTZ. Ported from coldtires (ambient_occlusion.cpp, after qUINT_mxao).
// Passes: prepare (depth -> view normals, full res) -> occlusion (golden-angle disc, render scale)
// -> composite (bilateral blur + hw multiply onto frame). mxao's extra passes only pay w/ indirect light.
// Fog: forward renderer mixes fog in every material, no post pass lands under it. Fade follows
// only OUR fog override (no fog controller read); distance fade does the rest.

enum AoShader { AO_PREPARE = 0, AO_OCCLUSION, AO_COMPOSITE, AO_SHADER_MAX };

static IDirect3DPixelShader9* s_ps[AO_SHADER_MAX] = {};
static IDirect3DTexture9*     s_normalTex = nullptr;
static IDirect3DSurface9*     s_normalSurf = nullptr;
static IDirect3DTexture9*     s_occTex  = nullptr;
static IDirect3DSurface9*     s_occSurf = nullptr;
static int   s_w = 0, s_h = 0, s_occW = 0, s_occH = 0;
static float s_scale = 0.f;
static bool  s_shaderFailed = false;

void Ssao_Destroy()
{
    if (s_occSurf)    { s_occSurf->Release();    s_occSurf    = nullptr; }
    if (s_occTex)     { s_occTex->Release();     s_occTex     = nullptr; }
    if (s_normalSurf) { s_normalSurf->Release(); s_normalSurf = nullptr; }
    if (s_normalTex)  { s_normalTex->Release();  s_normalTex  = nullptr; }
    for (auto& ps : s_ps) { if (ps) { ps->Release(); ps = nullptr; } }
    s_w = s_h = s_occW = s_occH = 0;
    s_scale = 0.f;
}

static IDirect3DPixelShader9* AoShaderFor(IDirect3DDevice9* dev, AoShader which)
{
    if (s_ps[which]) return s_ps[which];
    if (s_shaderFailed) return nullptr;

    const BYTE* bytes = nullptr;
    size_t size = 0;
    switch (which) {
        case AO_PREPARE:   bytes = k_fxAoPrepareBytes;   size = sizeof(k_fxAoPrepareBytes);   break;
        case AO_OCCLUSION: bytes = k_fxAoOcclusionBytes; size = sizeof(k_fxAoOcclusionBytes); break;
        default:           bytes = k_fxAoCompositeBytes; size = sizeof(k_fxAoCompositeBytes); break;
    }

    std::vector<DWORD> code((size + 3) / 4);
    memcpy(code.data(), bytes, size);

    if (FAILED(dev->CreatePixelShader(code.data(), &s_ps[which])) || !s_ps[which]) {
        s_ps[which] = nullptr;
        s_shaderFailed = true;   // one pass missing = feature off (no ps_3_0)
        DebugLog("ssao: pixel shader %d refused by the card -- ambient occlusion is off", (int)which);
        return nullptr;
    }
    DebugLog("ssao: shader %d built", (int)which);
    return s_ps[which];
}

// targets rebuilt on res/scale change; shaders kept
static bool AoBuild(IDirect3DDevice9* dev, const D3DSURFACE_DESC& desc)
{
    const int   width  = (int)desc.Width;
    const int   height = (int)desc.Height;
    const float scale  = (g_aoScale < 0.25f) ? 0.25f : (g_aoScale > 1.f ? 1.f : g_aoScale);

    if (s_normalTex && s_w == width && s_h == height && s_scale == scale)
        return true;

    if (s_occSurf)    { s_occSurf->Release();    s_occSurf    = nullptr; }
    if (s_occTex)     { s_occTex->Release();     s_occTex     = nullptr; }
    if (s_normalSurf) { s_normalSurf->Release(); s_normalSurf = nullptr; }
    if (s_normalTex)  { s_normalTex->Release();  s_normalTex  = nullptr; }

    // A8R8G8B8 on purpose: unit normal at 8 bit/axis ~0.25 deg, every card renders to it
    if (FAILED(dev->CreateTexture(desc.Width, desc.Height, 1, D3DUSAGE_RENDERTARGET,
                                  D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &s_normalTex, nullptr)) ||
        FAILED(s_normalTex->GetSurfaceLevel(0, &s_normalSurf)))
    {
        DebugLog("ssao: normal target creation failed");
        Ssao_Destroy();
        return false;
    }

    const int occW = (int)(width  * scale) < 16 ? 16 : (int)(width  * scale);
    const int occH = (int)(height * scale) < 16 ? 16 : (int)(height * scale);

    if (FAILED(dev->CreateTexture(occW, occH, 1, D3DUSAGE_RENDERTARGET,
                                  D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &s_occTex, nullptr)) ||
        FAILED(s_occTex->GetSurfaceLevel(0, &s_occSurf)))
    {
        DebugLog("ssao: occlusion target creation failed");
        Ssao_Destroy();
        return false;
    }

    s_w = width; s_h = height; s_occW = occW; s_occH = occH; s_scale = scale;
    DebugLog("ssao: built %dx%d, occlusion %dx%d", width, height, occW, occH);
    return true;
}

// Saved/restored exactly: all 3 passes touch + DrawPrimitiveUP nulls (stream 0 + indices,
// matsys cache thinks still bound).
struct AoSaved
{
    IDirect3DSurface9*           depthStencil;
    IDirect3DPixelShader9*       ps;
    IDirect3DVertexShader9*      vs;
    IDirect3DVertexDeclaration9* decl;
    IDirect3DBaseTexture9*       tex[3];
    IDirect3DVertexBuffer9*      stream;
    IDirect3DIndexBuffer9*       indices;
    UINT  streamOffset, streamStride;
    DWORD fvf;
    D3DVIEWPORT9 vp;
    DWORD rs[16];
    DWORD samp[3][6];
    float psc[4][4];   // c0..c3
};

static const D3DRENDERSTATETYPE k_aoRS[16] = {
    D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE,
    D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_BLENDOP, D3DRS_CULLMODE,
    D3DRS_SCISSORTESTENABLE, D3DRS_SRGBWRITEENABLE, D3DRS_COLORWRITEENABLE,
    D3DRS_STENCILENABLE, D3DRS_CLIPPLANEENABLE, D3DRS_FILLMODE,
    // RESZ resolve writes its trigger here just before this pass
    D3DRS_POINTSIZE, D3DRS_SEPARATEALPHABLENDENABLE,
};
static const D3DSAMPLERSTATETYPE k_aoSamp[6] = {
    D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_MAGFILTER,
    D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER, D3DSAMP_SRGBTEXTURE,
};

static void AoSave(IDirect3DDevice9* dev, AoSaved& s)
{
    if (FAILED(dev->GetDepthStencilSurface(&s.depthStencil))) s.depthStencil = nullptr;
    dev->GetPixelShader(&s.ps);
    dev->GetVertexShader(&s.vs);
    dev->GetVertexDeclaration(&s.decl);
    dev->GetStreamSource(0, &s.stream, &s.streamOffset, &s.streamStride);
    dev->GetIndices(&s.indices);
    dev->GetFVF(&s.fvf);
    dev->GetViewport(&s.vp);
    for (int i = 0; i < 16; ++i) dev->GetRenderState(k_aoRS[i], &s.rs[i]);
    for (int u = 0; u < 3; ++u) {
        dev->GetTexture(u, &s.tex[u]);
        for (int i = 0; i < 6; ++i) dev->GetSamplerState(u, k_aoSamp[i], &s.samp[u][i]);
    }
    dev->GetPixelShaderConstantF(0, s.psc[0], 4);
}

static void AoRestore(IDirect3DDevice9* dev, AoSaved& s)
{
    dev->SetPixelShaderConstantF(0, s.psc[0], 4);
    dev->SetPixelShader(s.ps);
    dev->SetVertexShader(s.vs);

    // FVF FIRST, decl LAST, fvf only if set: SetFVF builds own decl (other order drops game's);
    // SetFVF(0) w/ decl bound leaves none.
    if (s.fvf) dev->SetFVF(s.fvf);
    dev->SetVertexDeclaration(s.decl);

    dev->SetStreamSource(0, s.stream, s.streamOffset, s.streamStride);
    dev->SetIndices(s.indices);

    for (int u = 0; u < 3; ++u) {
        dev->SetTexture(u, s.tex[u]);
        for (int i = 0; i < 6; ++i) dev->SetSamplerState(u, k_aoSamp[i], s.samp[u][i]);
    }
    for (int i = 0; i < 16; ++i) dev->SetRenderState(k_aoRS[i], s.rs[i]);
    dev->SetViewport(&s.vp);
    dev->SetDepthStencilSurface(s.depthStencil);

    if (s.depthStencil) s.depthStencil->Release();
    if (s.decl)         s.decl->Release();
    for (auto* t : s.tex) if (t) t->Release();
    if (s.vs)      s.vs->Release();
    if (s.ps)      s.ps->Release();
    if (s.stream)  s.stream->Release();
    if (s.indices) s.indices->Release();
}

void Ssao_Draw(IDirect3DDevice9* dev, IDirect3DSurface9* target,
               const D3DSURFACE_DESC& desc, IDirect3DTexture9* depth,
               const FxViewSetup& view)
{
    if (!dev || !target || !depth || s_shaderFailed) return;
    if (!ScreenFx_QuadReady(dev)) return;
    if (!AoBuild(dev, desc)) return;

    IDirect3DPixelShader9* prepare   = AoShaderFor(dev, AO_PREPARE);
    IDirect3DPixelShader9* occlusion = AoShaderFor(dev, AO_OCCLUSION);
    IDirect3DPixelShader9* composite = AoShaderFor(dev, AO_COMPOSITE);
    if (!prepare || !occlusion || !composite) return;

    // must be frame sized, else not scene depth
    D3DSURFACE_DESC dd{};
    if (FAILED(depth->GetLevelDesc(0, &dd)) || dd.Width != desc.Width || dd.Height != desc.Height) {
        static bool logged = false;
        if (!logged) { logged = true; DebugLog("ssao: depth target size does not match the frame"); }
        return;
    }

    AoSaved st{};
    AoSave(dev, st);

    const float width  = (float)s_w;
    const float height = (float)s_h;

    const D3DVIEWPORT9 fullVp{ 0, 0, (DWORD)s_w, (DWORD)s_h, 0.f, 1.f };
    const D3DVIEWPORT9 occVp { 0, 0, (DWORD)s_occW, (DWORD)s_occH, 0.f, 1.f };

    dev->SetDepthStencilSurface(nullptr);   // depth read, never tested/written
    ScreenFx_BindQuad(dev);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    dev->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0x0f);

    for (DWORD u = 0; u < 3; ++u) {
        dev->SetSamplerState(u, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(u, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(u, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        dev->SetSamplerState(u, D3DSAMP_SRGBTEXTURE, 0);
        // INTZ not filterable; packed normal must not average across edge
        dev->SetSamplerState(u, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        dev->SetSamplerState(u, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    }

    // setup fov is HORIZONTAL; vertical from frame's own aspect
    const float aspect   = FxAspect(view, width, height);
    const float fovClamp = (view.fov < 1.f) ? 1.f : (view.fov > 170.f ? 170.f : view.fov);
    const float tanX     = tanf(fovClamp * 0.5f * 3.14159265f / 180.f);
    const float tanY     = tanX / aspect;

    const float c0[4] = { view.zNear, view.zFar, tanX, tanY };
    dev->SetPixelShaderConstantF(0, c0, 1);

    const float fadeStart = g_aoFadeStart;
    const float fadeEnd   = (g_aoFadeEnd > fadeStart + 1.f) ? g_aoFadeEnd : fadeStart + 1.f;
    const float vmCutoff  = g_aoViewmodel ? 0.1f : 0.f;   // raw depth range vm is drawn into

    // normals, full res
    {
        const float c1[4] = { 1.f / width, 1.f / height, 0.f, 0.f };
        dev->SetPixelShaderConstantF(1, c1, 1);
        dev->SetRenderTarget(0, s_normalSurf);
        dev->SetViewport(&fullVp);
        dev->SetTexture(0, depth);
        dev->SetPixelShader(prepare);
        ScreenFx_DrawQuad(dev, s_w, s_h);
    }

    // gather, render scale
    {
        const float radius  = (g_aoRadius < 1.f) ? 1.f : g_aoRadius;
        const int   samples = (g_aoSamples < 4) ? 4 : (g_aoSamples > 64 ? 64 : g_aoSamples);
        const float bias    = (g_aoBias < 0.f) ? 0.f : (g_aoBias > 0.8f ? 0.8f : g_aoBias);

        // c1..c3 in one upload
        const float block[3][4] = {
            { aspect, (float)samples, radius, -1.f / (radius * radius) },
            // 0.1 = uv clamp (max screen one pixel scans), 0.0015 = self-occlusion bias / distance
            { bias, vmCutoff, 0.1f, 0.0015f },
            { (float)s_occW, (float)s_occH, fadeEnd, 0.f },
        };
        dev->SetPixelShaderConstantF(1, block[0], 3);
        dev->SetRenderTarget(0, s_occSurf);
        dev->SetViewport(&occVp);
        dev->SetTexture(0, s_normalTex);
        dev->SetTexture(1, depth);
        dev->SetPixelShader(occlusion);
        ScreenFx_DrawQuad(dev, s_occW, s_occH);
    }

    // blur + multiply onto frame
    {
        // only our fog override is readable; density 0 = no-op for maps we don't drive
        const bool  fogKnown = g_enableFog && g_aoFogFade && g_fogEnd > g_fogStart;
        const float fogStart = fogKnown ? g_fogStart : 0.f;
        const float fogInv   = fogKnown ? 1.f / (g_fogEnd - g_fogStart) : 0.f;
        const float fogDens  = fogKnown ? ((g_fogDensity < 0.f) ? 0.f : (g_fogDensity > 1.f ? 1.f : g_fogDensity)) : 0.f;

        const float block[4][4] = {
            { view.zNear, view.zFar, 1.f / (float)s_occW, 1.f / (float)s_occH },
            { (g_aoBlur < 0.f) ? 0.f : g_aoBlur, fadeEnd, tanX, tanY },
            { (g_aoIntensity < 0.f) ? 0.f : g_aoIntensity, fadeStart, 1.f / (fadeEnd - fadeStart), vmCutoff },
            { fogStart, fogInv, fogDens, 0.f },
        };
        dev->SetPixelShaderConstantF(0, block[0], 4);

        dev->SetRenderTarget(0, target);
        dev->SetViewport(&fullVp);
        dev->SetTexture(0, s_occTex);
        dev->SetTexture(1, depth);
        dev->SetTexture(2, s_normalTex);

        // occlusion is smaller than frame: wants filtering
        dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);

        // dest * src = frame * (1 - occ), no readback. Alpha untouched: integer hdr dest-alpha depth.
        if (!g_aoDebug) {
            dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
            dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
            dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ZERO);
            dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
        }
        dev->SetRenderState(D3DRS_COLORWRITEENABLE,
                            D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
        dev->SetPixelShader(composite);
        ScreenFx_DrawQuad(dev, s_w, s_h);
    }

    AoRestore(dev, st);

    static bool s_logged = false;
    if (!s_logged) {
        s_logged = true;
        DebugLog("^FX: ao drew %dx%d occ %dx%d fov=%.1f zn=%.2f zf=%.0f samples=%d radius=%.0f",
                 s_w, s_h, s_occW, s_occH, view.fov, view.zNear, view.zFar, g_aoSamples, g_aoRadius);
    }
}
