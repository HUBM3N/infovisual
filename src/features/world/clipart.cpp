#include "clipart.h"
#include "features/postfx/screenfx.h"     // Dof_TraceWorld, ScreenFx_Dispatch
#include "features/postfx/fbmath.h"       // AngleVectors
#include <cstring>

namespace {

using namespace clipsim;

// ---- main thread ------------------------------------------------------------------------------
Sim g_sim;
std::vector<Drawn> g_drawn;
ClipFrame g_ring[4];
unsigned  g_next = 0;
int       g_maxW = 0, g_lastPresent = -1;
LARGE_INTEGER g_lastQpc{};

bool ClipOn() { return g_weatherEnabled && g_rainMode == k_rainClipart && !g_eject; }

bool TraceEngine(void*, const V3& a, const V3& b, unsigned mask, bool worldOnly, Hit* out)
{
    const float from[3] = { a.x, a.y, a.z }, to[3] = { b.x, b.y, b.z };
    FxTraceHit h;
    if (!Dof_TraceWorld(from, to, mask, worldOnly, &h)) return false;
    out->fraction = h.fraction;
    out->startsolid = h.startsolid;
    out->sky = (h.surfFlags & 0x4) != 0;   // SURF_SKY
    out->endpos = V3(h.endpos[0], h.endpos[1], h.endpos[2]);
    out->normal = V3(h.normal[0], h.normal[1], h.normal[2]);
    return true;
}

// CViewSetup (public/view_shared.h, x64 = the 32 bit SDK layout, same offsets screenfx.cpp reads, +108 aspect)
struct View { float fov, zn, zf, aspect, origin[3], angles[3]; int w, h; };

bool ReadSetup(const void* setup, View& v)
{
    const uintptr_t p = reinterpret_cast<uintptr_t>(setup);
    __try {
        v.fov = *reinterpret_cast<const float*>(p + 56);
        v.zn  = *reinterpret_cast<const float*>(p + 88);
        v.zf  = *reinterpret_cast<const float*>(p + 92);
        v.w   = *reinterpret_cast<const int*>(p + 16);
        v.h   = *reinterpret_cast<const int*>(p + 24);
        v.aspect = *reinterpret_cast<const float*>(p + 108);
        memcpy(v.origin, reinterpret_cast<const void*>(p + 64), sizeof(v.origin));
        memcpy(v.angles, reinterpret_cast<const void*>(p + 76), sizeof(v.angles));
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return v.fov > 1.f && v.fov < 179.f && v.zn > 0.f && v.zn < 64.f && v.zf > v.zn && v.zf < 1.0e6f && v.w > 0 && v.h > 0 &&
           std::isfinite(v.origin[0] + v.origin[1] + v.origin[2] + v.angles[0] + v.angles[1] + v.angles[2]);
}

Cfg ReadCfg()
{
    Cfg c;
    const float yaw = g_clipWindYaw * (kTau / 360.f);
    c.wind       = V3(std::cos(yaw) * g_clipWind, std::sin(yaw) * g_clipWind, 0.f);
    c.speed      = std::clamp(g_clipSpeed, 1.f, 2000.f);
    c.radius     = std::clamp(g_clipRadius, 100.f, 4000.f);
    c.size       = std::clamp(g_clipSize, 0.1f, 32.f);
    c.sway       = g_clipSway;
    c.lift       = std::clamp(g_clipShape, 0, clipshape::k_last) ? clipshape::k_scale : 1.f;
    c.groundTime = std::max(g_clipGroundTime, 0.f);
    c.spin       = g_clipSpin;
    c.target     = std::clamp(g_clipDensity, 10, 3000);
    c.planar     = g_clip3d;
    return c;
}

// ---- render thread -----------------------------------------------------------------------------
int __fastcall Fn_AddRef(void*) { return 1; }
int __fastcall Fn_Release(void*) { return 1; }
void* __fastcall Fn_Dtor(void* p, unsigned) { return p; }

void Run(void* self)
{
    ++g_hookDepth;   // eject drains on it before teardown
    struct Dec { ~Dec() { --g_hookDepth; } } dec;
    ClipFrame& f = *static_cast<ClipFrame*>(self);
    if (g_eject || !g_d3dDev) return;
    AcquireSRWLockShared(&f.lock);
    static unsigned s_calls = 0, s_drew = 0;
    static DWORD s_logAt = 0;
    s_drew += Clipart_Draw(g_d3dDev, f) > 0;
    ++s_calls;
    if (GetTickCount() - s_logAt > 60000) {
        s_logAt = GetTickCount();
        DebugLog("clipart: draws=%u with glyphs=%u last=%zu flakes", s_calls, s_drew, f.flakes.size());
        s_calls = s_drew = 0;
    }
    ReleaseSRWLockShared(&f.lock);
}
void __fastcall Fn_Call(void* self) { Run(self); }
void* g_vt[4] = { (void*)&Fn_AddRef, (void*)&Fn_Release, (void*)&Fn_Dtor, (void*)&Fn_Call };

struct RingInit { RingInit() { for (ClipFrame& f : g_ring) f.vfptr = g_vt; } } g_ringInit;

void Hsb(float hue, float sat, float out[3])   // brightness 1
{
    const float h = (hue - std::floor(hue)) * 6.f;
    const int i = std::min((int)h, 5);
    const float f = h - (float)i, p = 1.f - sat, q = 1.f - sat * f, t = 1.f - sat * (1.f - f);
    const float rgb[6][3] = { { 1, t, p }, { q, 1, p }, { p, 1, t }, { p, q, 1 }, { t, p, 1 }, { 1, p, q } };
    out[0] = rgb[i][0]; out[1] = rgb[i][1]; out[2] = rgb[i][2];
}

uint32_t Argb(const float rgb[3], float a)
{
    const auto b = [](float x) { return (uint32_t)(std::clamp(x, 0.f, 1.f) * 255.f + 0.5f); };
    return (b(a) << 24) | (b(rgb[0]) << 16) | (b(rgb[1]) << 8) | b(rgb[2]);
}

const D3DRENDERSTATETYPE k_rs[] = {
    D3DRS_ZENABLE, D3DRS_ZFUNC, D3DRS_ZWRITEENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_BLENDOP,
    D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_ALPHATESTENABLE, D3DRS_CULLMODE, D3DRS_SCISSORTESTENABLE, D3DRS_SRGBWRITEENABLE,
    D3DRS_COLORWRITEENABLE, D3DRS_STENCILENABLE, D3DRS_FOGENABLE, D3DRS_CLIPPLANEENABLE, D3DRS_LIGHTING, D3DRS_DEPTHBIAS,
    D3DRS_SLOPESCALEDEPTHBIAS, D3DRS_FILLMODE, D3DRS_SHADEMODE };
constexpr int k_nrs = (int)(sizeof(k_rs) / sizeof(k_rs[0]));
const DWORD k_rsSet[k_nrs] = {
    TRUE, D3DCMP_LESSEQUAL, FALSE, TRUE, D3DBLEND_SRCALPHA, D3DBLEND_INVSRCALPHA, D3DBLENDOP_ADD,
    FALSE, FALSE, D3DCULL_NONE, FALSE, FALSE,
    D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE, FALSE, FALSE, 0, FALSE, 0,
    0, D3DFILL_SOLID, D3DSHADE_GOURAUD };
const D3DTEXTURESTAGESTATETYPE k_tss[] = { D3DTSS_COLOROP, D3DTSS_COLORARG1, D3DTSS_ALPHAOP, D3DTSS_ALPHAARG1 };
const DWORD k_tssSet[] = { D3DTOP_SELECTARG1, D3DTA_DIFFUSE, D3DTOP_SELECTARG1, D3DTA_DIFFUSE };

}   // namespace

// DrawIndexedPrimitiveUP nulls stream 0 + indices and matsys caches both: put everything back.
int Clipart_Draw(IDirect3DDevice9* dev, const ClipFrame& f)
{
    if (!dev || f.flakes.empty()) return 0;

    // the world's colour + z: back buffer is the target at the post slot (same gate as the depth passes)
    IDirect3DSurface9 *rt = nullptr, *bb = nullptr;
    const bool onBB = SUCCEEDED(dev->GetRenderTarget(0, &rt)) && rt && SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb == rt;
    if (rt) rt->Release();
    if (bb) bb->Release();
    if (!onBB) return 0;

    D3DVIEWPORT9 vp{};
    dev->GetViewport(&vp);
    if (!vp.Width || !vp.Height) return 0;
    const float W = (float)vp.Width, H = (float)vp.Height;

    // ---- save
    IDirect3DPixelShader9* ps = nullptr; IDirect3DVertexShader9* vs = nullptr; IDirect3DVertexDeclaration9* decl = nullptr;
    IDirect3DBaseTexture9* tex0 = nullptr; IDirect3DVertexBuffer9* stream = nullptr; IDirect3DIndexBuffer9* ib = nullptr;
    UINT sOff = 0, sStride = 0; DWORD fvf = 0, rs[k_nrs] = {}, tss[4] = {}, tss1 = 0;
    dev->GetPixelShader(&ps); dev->GetVertexShader(&vs); dev->GetVertexDeclaration(&decl); dev->GetTexture(0, &tex0);
    dev->GetStreamSource(0, &stream, &sOff, &sStride); dev->GetIndices(&ib); dev->GetFVF(&fvf);
    for (int i = 0; i < k_nrs; ++i) dev->GetRenderState(k_rs[i], &rs[i]);
    for (int i = 0; i < 4; ++i) dev->GetTextureStageState(0, k_tss[i], &tss[i]);
    dev->GetTextureStageState(1, D3DTSS_COLOROP, &tss1);

    // ---- set
    dev->SetPixelShader(nullptr); dev->SetVertexShader(nullptr); dev->SetTexture(0, nullptr);
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    for (int i = 0; i < k_nrs; ++i) dev->SetRenderState(k_rs[i], k_rsSet[i]);
    for (int i = 0; i < 4; ++i) dev->SetTextureStageState(0, k_tss[i], k_tssSet[i]);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);

    using namespace clipshape;
    static_assert(sizeof(Vert) == 20, "D3DFVF_XYZRHW | D3DFVF_DIFFUSE");
    static Mesh mesh;   // render thread only
    mesh.v.clear(); mesh.i.clear();
    int drawn = 0;
    const auto flush = [&]() {
        if (!mesh.i.empty()) {
            dev->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, (UINT)mesh.v.size(), (UINT)(mesh.i.size() / 3), mesh.i.data(),
                                        D3DFMT_INDEX16, mesh.v.data(), sizeof(Vert)); }
        mesh.v.clear(); mesh.i.clear();
    };

    // world -> pixel + z buffer value (MatrixBuildPerspectiveZRange: zf / (zf - zn) * (1 - zn / w)). false = behind the near plane
    const auto project = [&](const V3& p, P2& s, float& z) {
        const float rx = p.x - f.origin[0], ry = p.y - f.origin[1], rz = p.z - f.origin[2];
        const float w = rx * f.fwd[0] + ry * f.fwd[1] + rz * f.fwd[2];
        if (w < f.zn || w > f.zf) return false;
        const float x = (rx * f.right[0] + ry * f.right[1] + rz * f.right[2]) / (w * f.tanX);
        const float y = (rx * f.up[0] + ry * f.up[1] + rz * f.up[2]) / (w * f.tanY);
        s = { (float)vp.X + (x * 0.5f + 0.5f) * W, (float)vp.Y + (0.5f - y * 0.5f) * H };
        z = std::clamp(f.zf / (f.zf - f.zn) * (1.f - f.zn / w), 0.f, 1.f);
        return true;
    };

    const V3 R(f.right[0], f.right[1], f.right[2]), U(f.up[0], f.up[1], f.up[2]);
    float unit[k_max_points][2];
    const int n = outline(f.shape, unit);
    for (const Drawn& d : f.flakes) {
        P2 c; float zc;
        if (!project(d.at, c, zc)) continue;
        const float world = f.shape ? d.size * k_scale : d.size;
        // pixels per world unit at this depth, widest axis
        const float rx = d.at.x - f.origin[0], ry = d.at.y - f.origin[1], rz = d.at.z - f.origin[2];
        const float w = rx * f.fwd[0] + ry * f.fwd[1] + rz * f.fwd[2];
        const float ppu = std::max(0.5f * W / (f.tanX * w), 0.5f * H / (f.tanY * w));
        const float tip = world * ppu;
        if (c.x < vp.X - tip * 1.5f || c.y < vp.Y - tip * 1.5f || c.x > vp.X + W + tip * 1.5f || c.y > vp.Y + H + tip * 1.5f) continue;

        float rgb[3] = { f.col[0], f.col[1], f.col[2] };
        if (f.colorMode) Hsb(d.hue * (f.colorMode == 2 ? 0.15f : 1.f) + f.hueShift, f.sat, rgb);
        const uint32_t col = Argb(rgb, f.col[3] * d.alpha);

        if (mesh.v.size() > 60000) flush();
        if (tip < 1.25f) {   // under ~2.5 px every shape reads as a dot: 4 verts instead of 2n + 1 with fringe
            const float h = std::max(tip, 0.75f);
            const unsigned b = (unsigned)mesh.v.size();
            mesh.v.push_back({ c.x - h, c.y - h, zc, 1.f, col }); mesh.v.push_back({ c.x + h, c.y - h, zc, 1.f, col });
            mesh.v.push_back({ c.x + h, c.y + h, zc, 1.f, col }); mesh.v.push_back({ c.x - h, c.y + h, zc, 1.f, col });
            for (unsigned k : { 0u, 1u, 2u, 0u, 2u, 3u }) mesh.i.push_back((uint16_t)(b + k));
            ++drawn;
            continue;
        }

        // glyph plane: tumbling (3d) or facing the view, spun
        V3 u = d.u, v = d.v;
        if (!f.planar) {
            const float sn = std::sin(d.spin * kTau), cs = std::cos(d.spin * kTau);
            u = R * cs + U * sn;
            v = U * cs - R * sn;
        }
        P2 pts[k_max_points];
        float pz[k_max_points];
        bool ok = n >= 3;
        for (int i = 0; i < n && ok; ++i)   // behind the near plane = the glyph is dropped whole
            ok = project(d.at + (u * unit[i][0] + v * unit[i][1]) * world, pts[i], pz[i]);
        if (ok && fill(mesh, c, zc, pts, pz, n, col, f.shape)) ++drawn;
    }
    flush();

    // ---- restore
    for (int i = 0; i < 4; ++i) dev->SetTextureStageState(0, k_tss[i], tss[i]);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, tss1);
    for (int i = 0; i < k_nrs; ++i) dev->SetRenderState(k_rs[i], rs[i]);
    dev->SetTexture(0, tex0);
    dev->SetPixelShader(ps);
    dev->SetVertexShader(vs);
    if (decl) dev->SetVertexDeclaration(decl); else dev->SetFVF(fvf);
    dev->SetStreamSource(0, stream, sOff, sStride);
    dev->SetIndices(ib);
    if (tex0) tex0->Release();
    if (ps) ps->Release();
    if (vs) vs->Release();
    if (decl) decl->Release();
    if (stream) stream->Release();
    if (ib) ib->Release();
    return drawn;
}

void Clipart_Reset()
{
    g_sim.Clear(V3());
}

void Clipart_OnPost(const void* setup)
{
    if (!ClipOn() || !IsInGame() || !setup) {
        if (!g_sim.flakes.empty() || !g_sim.fresh) g_sim.Clear(V3());
        return;
    }
    View v;
    if (!ReadSetup(setup, v)) return;

    // sub views (water, RT cameras) hit this slot smaller: the biggest view of the frame is the main one
    // (kept across frames: a sub view may come first). Nothing that wide for 8 frames = resolution went down
    const int present = g_presentCount.load();
    if (present - g_lastPresent > 8) g_maxW = 0;
    if (v.w < g_maxW) return;
    g_maxW = v.w;
    g_lastPresent = present;

    // game clock (host_framerate, demo timescale, pause), not wall time
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    const double real = (g_lastQpc.QuadPart && freq.QuadPart) ? double(now.QuadPart - g_lastQpc.QuadPart) / double(freq.QuadPart) : 0.0;
    g_lastQpc = now;
    const float dt = (float)std::min(GameClockStep(real), 0.1);

    const Cfg c = ReadCfg();
    g_sim.Step(V3(v.origin[0], v.origin[1], v.origin[2]), c, dt, &TraceEngine, nullptr);
    g_sim.Collect(c, g_drawn);

    ClipFrame& f = g_ring[g_next & 3];
    if (!TryAcquireSRWLockExclusive(&f.lock)) return;   // its draw still runs: skip a frame, never wait
    ++g_next;
    memcpy(f.origin, v.origin, sizeof(f.origin));
    fbm::AngleVectors(v.angles, f.fwd, f.right, f.up);
    // setup aspect = what the engine built its projection with (aspect ratio spoof makes it differ from w / h)
    const float aspect = (v.aspect > 0.5f && v.aspect < 4.f) ? v.aspect : (float)v.w / (float)v.h;
    f.tanX = std::tan(v.fov * 0.5f * 3.14159265f / 180.f);
    f.tanY = f.tanX / aspect;
    f.zn = v.zn;
    f.zf = v.zf;
    f.shape = std::clamp(g_clipShape, 0, clipshape::k_last);
    f.colorMode = std::clamp(g_clipColorMode, 0, 2);
    f.planar = c.planar;
    memcpy(f.col, g_clipColor, sizeof(f.col));
    f.sat = std::clamp(g_clipSaturation, 0.f, 1.f);
    f.hueShift = f.colorMode == 2 ? g_clipRainbowSpeed * (float)AnimTime() : 0.f;
    f.flakes.swap(g_drawn);   // Collect clears it: old buffer reused, no 150 KB copy
    const size_t drawn = f.flakes.size();
    ReleaseSRWLockExclusive(&f.lock);

    static DWORD s_logAt = 0;
    if (GetTickCount() - s_logAt > 60000) {
        s_logAt = GetTickCount();
        DebugLog("clipart: flakes=%zu drawn=%zu traces/frame=%d fails=%d aspect=%.3f", g_sim.flakes.size(), drawn, g_sim.traces,
                 g_sim.fails, aspect);
    }
    ScreenFx_Dispatch(&f, &Run);
}
