// Gate test for the 2026-12 perf pass: faster paths must give the same picture.
//   * blobfield.h  -- split-trig grid == per-point formula, bit for bit
//   * blurregion.h -- region list maths, and on a real D3D9 device: blurred panel pixels from
//     region passes == full-screen passes (+-1 of 255)
//   * econattr.h   -- attribute write skipped only when index AND raw bits match
// No device (headless box) -> device part skipped and said so.
//
// Build + run: cmake --build build --config Release --target perf_test && build\Release\perf_test.exe
//              perf_test.exe bench   also prints timings

#include <windows.h>
#include <d3d9.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "../src/features/core/blobfield.h"
#include "../src/features/core/blurregion.h"
#include "../src/include/blur_shaders.h"
#include "../src/econattr.h"

static int s_failed = 0, s_checks = 0;
#define CHECK(c) do { ++s_checks; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++s_failed; } } while (0)

static double NowUs()
{
    LARGE_INTEGER f, t; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1e6 / (double)f.QuadPart;
}

// ---- blob: old per-point form, kept here as the reference ----
static void BlobOld(const BlobFieldIn& in, float out[k_blobRows + 1][k_blobCols + 1])
{
    const float sigma2 = in.sigma * in.sigma * 2.f;
    const float a1 = in.sigma * 0.45f, a2 = in.sigma * 0.18f;
    const float big = in.rw > in.rh ? in.rw : in.rh;
    const float f1 = 2.8f / big, f2 = 5.6f / big, ts1 = in.t * 0.27f, ts2 = in.t * 0.61f;
    const float sx = in.rw / k_blobCols, sy = in.rh / k_blobRows;
    for (int r = 0; r <= k_blobRows; r++) {
        float vy = in.ry + r * sy;
        for (int c = 0; c <= k_blobCols; c++) {
            float vx = in.rx + c * sx;
            float wx = a1 * sinf(vx*f1 + ts1) * cosf(vy*f1 + ts1*0.7f)
                     + a2 * sinf(vx*f2 + ts2 + 1.3f) * cosf(vy*f2 + ts2*1.4f + 2.1f);
            float wy = a1 * cosf(vx*f1 + ts1*1.3f) * sinf(vy*f1 + ts1 + 0.9f)
                     + a2 * cosf(vx*f2 + ts2*0.8f+0.7f) * sinf(vy*f2 + ts2 + 3.7f);
            float dx = vx + wx - in.cx, dy = vy + wy - in.cy;
            out[r][c] = expf(-(dx*dx + dy*dy) / sigma2);
        }
    }
}

static void TestBlob(bool bench)
{
    static float a[k_blobRows + 1][k_blobCols + 1], b[k_blobRows + 1][k_blobCols + 1];
    int diff = 0;
    for (int i = 0; i < 400; ++i) {
        const float t = i * 1.37f;
        const BlobFieldIn in = { 14.f + i, 14.f + i * 0.5f, 180.f + (i % 7) * 40.f, 22.f + (i % 5) * 30.f,
                                 100.f + i, 30.f + i * 0.5f, 12.f + (i % 9) * 8.f, t };
        BlobOld(in, a); BlobField(in, b);
        if (std::memcmp(a, b, sizeof(a)) != 0) ++diff;
    }
    CHECK(diff == 0);
    if (!bench) return;
    // shared-vertex mesh == one quad per lit cell (UL UR BR, UL BR BL), same order
    {
        static float g[k_blobRows + 1][k_blobCols + 1];
        static unsigned short ix[k_blobRows * k_blobCols * 6];
        int lit = 0;
        for (int k = 0; k < 40; ++k) {
            BlobField({ 14.f, 14.f, 180.f + k * 9.f, 22.f + k, 60.f + k * 5.f, 25.f, 2.f + k, k * 0.7f }, g);
            const int n = BlobIndices(g, ix);
            int at = 0; bool same = true;
            for (int r = 0; r < k_blobRows; ++r) for (int c = 0; c < k_blobCols; ++c) {
                if (g[r][c] < 0.003f && g[r][c + 1] < 0.003f && g[r + 1][c] < 0.003f && g[r + 1][c + 1] < 0.003f) continue;
                const int want[6][2] = { { r, c }, { r, c + 1 }, { r + 1, c + 1 }, { r, c }, { r + 1, c + 1 }, { r + 1, c } };
                for (auto& w : want) { same = same && at < n && ix[at] / (k_blobCols + 1) == w[0] && ix[at] % (k_blobCols + 1) == w[1]; ++at; }
                ++lit;
            }
            CHECK(same && at == n);
        }
        CHECK(lit > 0 && lit < 40 * k_blobRows * k_blobCols);   // both kinds of cell were seen
    }

    BlobFieldIn in = { 14, 14, 220, 22, 100, 25, 15, 3 };
    volatile float sink = 0;
    double best[2] = { 1e9, 1e9 };
    for (int rep = 0; rep < 20; ++rep) {
        double t0 = NowUs();
        for (int i = 0; i < 200; ++i) { in.t = i * 0.01f; BlobOld(in, a);   sink = sink + a[3][3]; }
        double t1 = NowUs();
        for (int i = 0; i < 200; ++i) { in.t = i * 0.01f; BlobField(in, b); sink = sink + b[3][3]; }
        double t2 = NowUs();
        if (t1 - t0 < best[0]) best[0] = t1 - t0;
        if (t2 - t1 < best[1]) best[1] = t2 - t1;
    }
    std::printf("bench blob field: old %.1f us, new %.1f us per box\n", best[0] / 200, best[1] / 200);
}

static void TestRegions()
{
    BlurRect out[k_blurMaxRects];
    CHECK(BlurPasses(0.f) == 1 && BlurPasses(8.f) == 2 && BlurPasses(20.f) == 4 && BlurPasses(999.f) == 8);
    CHECK(BlurReach(1, false) >= 5);
    CHECK(BlurReach(4, true) > BlurReach(4, false));

    CHECK(BlurRegions(nullptr, 0, 10, 1600, 900, out) == 0);               // nobody samples = no passes
    const BlurRect wm = { 14, 14, 234, 36 };
    CHECK(BlurRegions(&wm, 1, 10, 1600, 900, out) == 1);
    CHECK(out[0].x0 == 0 && out[0].y0 == 0 && out[0].x1 == 276 && out[0].y1 == 78);
    const BlurRect off = { -500, 10, -300, 40 };
    CHECK(BlurRegions(&off, 1, 10, 1600, 900, out) == 0);
    const BlurRect big[2] = { { 0, 0, 1500, 880 }, { 100, 100, 900, 800 } };
    CHECK(BlurRegions(big, 2, 10, 1600, 900, out) == 1 && out[0].x1 == 1600 && out[0].y1 == 900);

    g_blurSeenN = 0;
    for (int i = 0; i < k_blurMaxRects + 3; ++i) BlurNote(10.f, 10.f, 20.5f, 20.5f);
    CHECK(g_blurSeenN == k_blurMaxRects + 3);                              // counted, not written past the end
    CHECK(g_blurSeen[0].x1 == 21);
    CHECK(BlurRegions(g_blurSeen, g_blurSeenN, 5, 1600, 900, out) == 1 && out[0].x1 == 1600);
    g_blurSeenN = 0;
    BlurNote(5.f, 5.f, 5.f, 9.f);                                          // empty panel
    CHECK(g_blurSeenN == 0);
}

// ---- attribute skip ----
static void TestAttr()
{
    CEconItemAttribute a[2] = {};
    a[0] = CEconItemAttribute(725, 0.2f);
    const uint32_t kit = 0xFFC00001u;                                      // int stored as float bits = NaN
    a[1].m_iAttributeDefinitionIndex = 834; std::memcpy(&a[1].m_flValue, &kit, 4);
    a[1].pad16 = 0xBEEF;                                                   // engine never clears the padding
    float kitF; std::memcpy(&kitF, &kit, 4);
    CHECK( EconAttr_Has(a, 2, 725, 0.2f));
    CHECK(!EconAttr_Has(a, 2, 725, 0.3f));
    CHECK(!EconAttr_Has(a, 2, 731, 0.2f));
    CHECK( EconAttr_Has(a, 2, 834, kitF));                                 // == would say no forever
    CHECK(!EconAttr_Has(nullptr, 2, 725, 0.2f));
    CHECK(!EconAttr_Has(a, -1, 725, 0.2f));
}

// ---- device compare ----
struct Gpu
{
    IDirect3DDevice9* dev = nullptr;
    IDirect3DTexture9 *src = nullptr, *ta = nullptr, *tb = nullptr;
    IDirect3DSurface9 *ss = nullptr, *sa = nullptr, *sb = nullptr, *sys = nullptr;
    IDirect3DPixelShader9 *px = nullptr, *py = nullptr;
    IDirect3DQuery9* ev = nullptr;
};
static const int W = 1600, H = 900;

static void Passes(Gpu& g, int passes, bool widen, const BlurRect* reg, int n)
{
    g.dev->StretchRect(g.ss, nullptr, g.sa, nullptr, D3DTEXF_NONE);
    g.dev->BeginScene();
    for (int i = 0; i < passes; ++i)
        for (int axis = 0; axis < 2; ++axis) {
            const float c[4] = { BlurStep(i, widen) / (axis ? H : W), 0, 0, 0 };
            g.dev->SetRenderTarget(0, axis ? g.sa : g.sb);
            g.dev->SetTexture(0, axis ? g.tb : g.ta);
            g.dev->SetPixelShader(axis ? g.py : g.px);
            g.dev->SetPixelShaderConstantF(0, c, 1);
            for (int r = 0; r < n; ++r) {
                BlurVert q[4]; BlurQuad(reg[r], W, H, q);
                g.dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(BlurVert));
            }
        }
    g.dev->EndScene();
}

static std::vector<uint32_t> Read(Gpu& g)
{
    std::vector<uint32_t> v(W * H);
    if (FAILED(g.dev->GetRenderTargetData(g.sa, g.sys))) { CHECK(!"readback"); return v; }
    D3DLOCKED_RECT lr{};
    if (FAILED(g.sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) { CHECK(!"lock"); return v; }
    for (int y = 0; y < H; ++y) std::memcpy(&v[y * W], (char*)lr.pBits + y * lr.Pitch, W * 4);
    g.sys->UnlockRect();
    return v;
}

static void Flush(Gpu& g)
{
    g.ev->Issue(D3DISSUE_END);
    while (g.ev->GetData(nullptr, 0, D3DGETDATA_FLUSH) == S_FALSE) {}
}

static int MaxDiff(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b, const BlurRect& r)
{
    int m = 0;
    for (int y = r.y0; y < r.y1; ++y)
        for (int x = r.x0; x < r.x1; ++x)
            for (int s = 0; s < 24; s += 8) {
                const int d = abs((int)((a[y * W + x] >> s) & 255) - (int)((b[y * W + x] >> s) & 255));
                if (d > m) m = d;
            }
    return m;
}

static void TestDevice(bool bench)
{
    Gpu g;
    HWND wnd = CreateWindowA("STATIC", "perf_test", WS_POPUP, 0, 0, 64, 64, nullptr, nullptr, nullptr, nullptr);
    IDirect3D9Ex* d3d = nullptr;
    IDirect3DDevice9Ex* devEx = nullptr;
    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.hDeviceWindow = wnd;
    pp.BackBufferFormat = D3DFMT_A8R8G8B8; pp.BackBufferWidth = 64; pp.BackBufferHeight = 64;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    if (FAILED(Direct3DCreate9Ex(D3D_SDK_VERSION, &d3d)) ||
        FAILED(d3d->CreateDeviceEx(0, D3DDEVTYPE_HAL, wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, nullptr, &devEx))) {
        std::printf("SKIP device part: no D3D9Ex device\n");
        return;
    }
    g.dev = devEx;
    auto rt = [&](IDirect3DTexture9** t, IDirect3DSurface9** s) {
        return SUCCEEDED(g.dev->CreateTexture(W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, t, nullptr))
            && SUCCEEDED((*t)->GetSurfaceLevel(0, s));
    };
    unsigned char bx[800], by[800];
    const bool ok = rt(&g.src, &g.ss) && rt(&g.ta, &g.sa) && rt(&g.tb, &g.sb)
        && SUCCEEDED(g.dev->CreateOffscreenPlainSurface(W, H, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &g.sys, nullptr))
        && BlurDecodeShader(k_blurX85, sizeof(k_blurX85) - 1, bx, sizeof(bx)) > 0
        && BlurDecodeShader(k_blurY85, sizeof(k_blurY85) - 1, by, sizeof(by)) > 0
        && SUCCEEDED(g.dev->CreatePixelShader((DWORD*)bx, &g.px))
        && SUCCEEDED(g.dev->CreatePixelShader((DWORD*)by, &g.py))
        && SUCCEEDED(g.dev->CreateQuery(D3DQUERYTYPE_EVENT, &g.ev));
    CHECK(ok);
    if (!ok) return;

    // noise frame: worst case, every stale or missed pixel shows
    D3DLOCKED_RECT lr{};
    g.sys->LockRect(&lr, nullptr, 0);
    srand(7);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            ((uint32_t*)((char*)lr.pBits + y * lr.Pitch))[x] = 0xFF000000u | ((rand() & 255) << 16) | ((rand() & 255) << 8) | (rand() & 255);
    g.sys->UnlockRect();
    g.dev->UpdateSurface(g.sys, nullptr, g.ss, nullptr);

    g.dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    g.dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    g.dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    g.dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    g.dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    g.dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    g.dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    g.dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);

    const BlurRect full = { 0, 0, W, H };
    const BlurRect panels[3] = { { 14, 14, 234, 36 }, { 1300, 780, 1586, 886 }, { 600, 200, 1000, 460 } };
    struct { float sigma; bool widen; } cfg[] = { { 8, false }, { 20, false }, { 40, false }, { 20, true }, { 40, true } };
    for (auto& c : cfg) {
        const int passes = BlurPasses(c.sigma), reach = BlurReach(passes, c.widen);
        Passes(g, passes, c.widen, &full, 1);
        const auto want = Read(g);

        BlurRect reg[k_blurMaxRects];
        const int n = BlurRegions(panels, 3, reach, W, H, reg);
        CHECK(n == 3);
        g.dev->ColorFill(g.sb, nullptr, 0xFFFF00FF);     // loud stale pixels: leak = big diff
        Passes(g, passes, c.widen, reg, n);
        const auto got = Read(g);
        // panel may have moved by k_blurSlack since it was noted: that margin must be right too
        for (const BlurRect& p : panels) {
            BlurRect m = { p.x0 - k_blurSlack, p.y0 - k_blurSlack, p.x1 + k_blurSlack, p.y1 + k_blurSlack };
            if (m.x0 < 0) m.x0 = 0; if (m.y0 < 0) m.y0 = 0; if (m.x1 > W) m.x1 = W; if (m.y1 > H) m.y1 = H;
            const int d = MaxDiff(want, got, m);
            CHECK(d <= 1);
            if (d > 1) std::printf("  sigma=%.0f widen=%d panel %d,%d diff=%d\n", c.sigma, c.widen, p.x0, p.y0, d);
        }
    }

    if (bench) {
        auto run = [&](const char* name, int passes, bool widen, const BlurRect* r, int n) {
            double best = 1e9;
            for (int rep = 0; rep < 12; ++rep) {
                Flush(g);
                const double t0 = NowUs();
                for (int i = 0; i < 50; ++i) Passes(g, passes, widen, r, n);
                Flush(g);
                const double t = (NowUs() - t0) / 50;
                if (t < best) best = t;
            }
            std::printf("bench blur %-28s %8.1f us/frame\n", name, best);
        };
        BlurRect reg[k_blurMaxRects];
        run("watermark sigma 20, full", 4, false, &full, 1);
        int n = BlurRegions(panels, 1, BlurReach(4, false), W, H, reg);
        run("watermark sigma 20, region", 4, false, reg, n);
        const BlurRect menu = { 424, 140, 1176, 760 };
        run("menu sigma 20, full", 4, true, &full, 1);
        n = BlurRegions(&menu, 1, BlurReach(4, true), W, H, reg);
        run("menu sigma 20, region", 4, true, reg, n);

        // state block per frame (imgui_impl_dx9): create each time vs keep one
        IDirect3DStateBlock9* keep = nullptr;
        g.dev->CreateStateBlock(D3DSBT_ALL, &keep);
        double best[2] = { 1e9, 1e9 };
        for (int rep = 0; rep < 20; ++rep) {
            double t0 = NowUs();
            for (int i = 0; i < 200; ++i) {
                IDirect3DStateBlock9* s = nullptr;
                g.dev->CreateStateBlock(D3DSBT_ALL, &s); s->Capture(); s->Apply(); s->Release();
            }
            double t1 = NowUs();
            for (int i = 0; i < 200; ++i) { keep->Capture(); keep->Apply(); }
            double t2 = NowUs();
            if (t1 - t0 < best[0]) best[0] = t1 - t0;
            if (t2 - t1 < best[1]) best[1] = t2 - t1;
        }
        std::printf("bench state block: create %.1f us, reuse %.1f us per frame\n", best[0] / 200, best[1] / 200);
        keep->Release();
    }
}

int main(int argc, char** argv)
{
    const bool bench = argc > 1 && !std::strcmp(argv[1], "bench");
    TestBlob(bench);
    TestRegions();
    TestAttr();
    TestDevice(bench);
    std::printf("perf_test: %d checks, %d failed\n", s_checks, s_failed);
    return s_failed ? 1 : 0;
}
