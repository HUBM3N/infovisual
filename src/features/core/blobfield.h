#pragma once
#include <cmath>

// Brightness grid behind DrawBlobGradient: warped gaussian, no corner mask, no ImGui.
// Every sin/cos depends on column only or row only -> 8 trig per column/row, not 8 per point
// (~6600 calls -> ~230 per box per frame). Same float ops in same order, so result is
// bit-identical to the per-point form (tests/perf_test.cpp).
inline constexpr int k_blobCols = 32, k_blobRows = 24;

struct BlobFieldIn { float rx, ry, rw, rh, cx, cy, sigma, t; };

// Triangles of the lit cells over one shared (cols+1)x(rows+1) vertex grid: same two triangles per
// cell, same order, as a quad per cell (4 vertices each, 3072 a box). Returns the index count.
inline int BlobIndices(const float b[k_blobRows + 1][k_blobCols + 1], unsigned short out[k_blobRows * k_blobCols * 6])
{
    int n = 0;
    for (int r = 0; r < k_blobRows; ++r)
        for (int c = 0; c < k_blobCols; ++c) {
            if (b[r][c] < 0.003f && b[r][c + 1] < 0.003f && b[r + 1][c] < 0.003f && b[r + 1][c + 1] < 0.003f) continue;
            const unsigned short ul = (unsigned short)(r * (k_blobCols + 1) + c), bl = (unsigned short)(ul + k_blobCols + 1);
            const unsigned short br = (unsigned short)(bl + 1);
            out[n++] = ul; out[n++] = (unsigned short)(ul + 1); out[n++] = br;
            out[n++] = ul; out[n++] = br; out[n++] = bl;
        }
    return n;
}

inline void BlobField(const BlobFieldIn& in, float out[k_blobRows + 1][k_blobCols + 1])
{
    const float sigma2 = in.sigma * in.sigma * 2.f;
    const float amp1 = in.sigma * 0.45f, amp2 = in.sigma * 0.18f;
    const float big  = in.rw > in.rh ? in.rw : in.rh;
    const float f1 = 2.8f / big, f2 = 5.6f / big;
    const float ts1 = in.t * 0.27f, ts2 = in.t * 0.61f;
    const float stepX = in.rw / k_blobCols, stepY = in.rh / k_blobRows;

    float vx[k_blobCols + 1], xs1[k_blobCols + 1], xs2[k_blobCols + 1], xc1[k_blobCols + 1], xc2[k_blobCols + 1];
    for (int c = 0; c <= k_blobCols; ++c) {
        vx[c]  = in.rx + c * stepX;
        xs1[c] = amp1 * sinf(vx[c] * f1 + ts1);
        xs2[c] = amp2 * sinf(vx[c] * f2 + ts2 + 1.3f);
        xc1[c] = amp1 * cosf(vx[c] * f1 + ts1 * 1.3f);
        xc2[c] = amp2 * cosf(vx[c] * f2 + ts2 * 0.8f + 0.7f);
    }
    for (int r = 0; r <= k_blobRows; ++r) {
        const float vy  = in.ry + r * stepY;
        const float yc1 = cosf(vy * f1 + ts1 * 0.7f);
        const float yc2 = cosf(vy * f2 + ts2 * 1.4f + 2.1f);
        const float ys1 = sinf(vy * f1 + ts1 + 0.9f);
        const float ys2 = sinf(vy * f2 + ts2 + 3.7f);
        for (int c = 0; c <= k_blobCols; ++c) {
            const float wx = xs1[c] * yc1 + xs2[c] * yc2;
            const float wy = xc1[c] * ys1 + xc2[c] * ys2;
            const float dx = vx[c] + wx - in.cx, dy = vy + wy - in.cy;
            out[r][c] = expf(-(dx * dx + dy * dy) / sigma2);
        }
    }
}
