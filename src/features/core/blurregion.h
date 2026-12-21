#pragma once
#include <cmath>

// Background blur, only where a panel samples it. Passes used to cover the whole screen for a
// 200x22 watermark box.
//
// DrawBgBlurRect notes each panel it draws; next frame's BlurFrame_Run blurs those rects only,
// grown by k_blurSlack (panel moved since) + BlurReach (stale pixels outside a region creep in by
// one tap radius per pass, so the panel's own pixels must sit that far inside).
// Outside a region the texture holds the plain frame copy: a panel on its first frame shows the
// scene unblurred for that one frame, never garbage.

struct BlurRect { int x0, y0, x1, y1; };

inline constexpr int k_blurMaxRects = 8;    // watermark, player, lyrics, menu, web panel + room
inline constexpr int k_blurSlack    = 32;

// Render thread only. Count may pass k_blurMaxRects = overflow, then whole screen is blurred.
inline BlurRect g_blurSeen[k_blurMaxRects];
inline int      g_blurSeenN = 0;

inline void BlurNote(float x0, float y0, float x1, float y1)
{
    if (!(x1 > x0 && y1 > y0)) return;
    if (g_blurSeenN < k_blurMaxRects)
        g_blurSeen[g_blurSeenN] = { (int)floorf(x0), (int)floorf(y0), (int)ceilf(x1), (int)ceilf(y1) };
    ++g_blurSeenN;
}

inline int BlurPasses(float sigma)
{
    const int n = (int)roundf(sigma / 5.f);
    return n < 1 ? 1 : n > 8 ? 8 : n;
}

// widen: pass i steps i+1 texels (Kawase-style), else 1
inline float BlurStep(int pass, bool widen) { return widen ? (float)(pass + 1) : 1.f; }

// Farthest pixel a blurred pixel depends on. Outer tap = 3.2307692 * step (blur_shaders.h c2.x),
// linear filter touches one texel past it.
inline int BlurReach(int passes, bool widen)
{
    int r = 0;
    for (int i = 0; i < passes; ++i) r += (int)ceilf(3.2307692f * BlurStep(i, widen)) + 1;
    return r;
}

// Regions to blur. Clamped to screen, off-screen ones dropped; one full-screen region when that
// is cheaper or the list overflowed. 0 = nobody samples the blur.
inline int BlurRegions(const BlurRect* seen, int n, int reach, int W, int H, BlurRect out[k_blurMaxRects])
{
    const BlurRect full = { 0, 0, W, H };
    if (n > k_blurMaxRects) { out[0] = full; return 1; }
    const int grow = reach + k_blurSlack;
    int cnt = 0;
    long long area = 0;
    for (int i = 0; i < n; ++i) {
        BlurRect r = { seen[i].x0 - grow, seen[i].y0 - grow, seen[i].x1 + grow, seen[i].y1 + grow };
        if (r.x0 < 0) r.x0 = 0;
        if (r.y0 < 0) r.y0 = 0;
        if (r.x1 > W) r.x1 = W;
        if (r.y1 > H) r.y1 = H;
        if (r.x1 <= r.x0 || r.y1 <= r.y0) continue;
        area += (long long)(r.x1 - r.x0) * (r.y1 - r.y0);
        out[cnt++] = r;
    }
    if (area >= (long long)W * H) { out[0] = full; return 1; }
    return cnt;
}

// XYZRHW + TEX1 strip, D3D9 half-texel offset. Same u(x), v(y) as the full-screen quad.
struct BlurVert { float x, y, z, rhw, u, v; };

inline void BlurQuad(const BlurRect& r, int W, int H, BlurVert q[4])
{
    const float x0 = r.x0 - 0.5f, y0 = r.y0 - 0.5f, x1 = r.x1 - 0.5f, y1 = r.y1 - 0.5f;
    const float u0 = (float)r.x0 / W, v0 = (float)r.y0 / H, u1 = (float)r.x1 / W, v1 = (float)r.y1 / H;
    q[0] = { x0, y0, 0.f, 1.f, u0, v0 };
    q[1] = { x1, y0, 0.f, 1.f, u1, v0 };
    q[2] = { x0, y1, 0.f, 1.f, u0, v1 };
    q[3] = { x1, y1, 0.f, 1.f, u1, v1 };
}
