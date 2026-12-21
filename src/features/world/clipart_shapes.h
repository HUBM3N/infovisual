#pragma once
// Clipart glyphs: outlines + screen mesh builder + 3d tumble, engine free (clipart.cpp draws, tests/clipart_test.cpp
// checks). Outlines / tumble ported from botox-tf2 hacks/misc/particle_shapes.h; the mesh builder writes our own
// pretransformed verts (z per vertex) instead of an ImDrawList.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace clipshape
{
    inline constexpr const char* k_names = "circle\0" "4 star\0" "5 star\0" "triangle\0" "square\0" "cross\0" "butterfly\0" "snowflake\0" "heart\0" "flower\0";
    inline constexpr int   k_last       = 9;
    inline constexpr float k_scale      = 1.6f;   // glyph tip radius per size unit
    inline constexpr int   k_max_points = 66;
    inline constexpr int   k_circle_pts = 16;

    struct P2 { float x, y; };
    // D3DFVF_XYZRHW | D3DFVF_DIFFUSE layout, rhw = 1
    struct Vert { float x, y, z, rhw; uint32_t col; };
    struct Mesh { std::vector<Vert> v; std::vector<uint16_t> i; };

    inline constexpr float k_bfly[26][2] = {
        { 0.0000f, -0.4267f }, { 0.0145f, -0.5783f }, { 0.0548f, -0.7177f }, { 0.1164f, -0.8324f }, { 0.1944f, -0.9103f }, { 0.2843f, -0.9390f },
        { 0.3950f, -0.9165f }, { 0.4854f, -0.8552f }, { 0.5463f, -0.7643f }, { 0.5686f, -0.6530f }, { 0.5431f, -0.5356f }, { 0.4747f, -0.4412f },
        { 0.6261f, -0.3698f }, { 0.7462f, -0.2555f }, { 0.8253f, -0.1079f }, { 0.8538f, 0.0634f }, { 0.8538f, 0.4450f }, { 0.8215f, 0.5652f },
        { 0.7364f, 0.6507f }, { 0.6164f, 0.6832f }, { 0.5839f, 0.6801f }, { 0.4987f, 0.6585f }, { 0.3793f, 0.5997f }, { 0.2441f, 0.4854f },
        { 0.1115f, 0.2968f }, { 0.0000f, 0.0155f } };
    inline constexpr float k_snow[6][2] = {
        { 0.0993f, 0.9931f }, { 0.0936f, 0.7641f }, { 0.3016f, 0.9275f }, { 0.3936f, 0.8104f }, { 0.0887f, 0.5708f }, { 0.0779f, 0.1348f } };
    inline constexpr float k_heart[15][2] = {
        { 0.0000f, -0.9980f }, { 0.1370f, -0.8733f }, { 0.4078f, -0.6248f }, { 0.6314f, -0.4019f }, { 0.8004f, -0.1943f }, { 0.9073f, 0.0082f },
        { 0.9446f, 0.2158f }, { 0.9185f, 0.3820f }, { 0.8455f, 0.5248f }, { 0.7336f, 0.6366f }, { 0.5908f, 0.7094f }, { 0.4251f, 0.7354f },
        { 0.2647f, 0.7111f }, { 0.1194f, 0.6432f }, { 0.0000f, 0.5389f } };
    inline constexpr float k_flower[24][2] = {
        { 0.0000f, -0.6081f }, { 0.0774f, -0.7493f }, { 0.2033f, -0.8443f }, { 0.3603f, -0.8799f }, { 0.5180f, -0.8471f }, { 0.6456f, -0.7544f },
        { 0.7256f, -0.6146f }, { 0.7402f, -0.4542f }, { 0.6888f, -0.3051f }, { 0.5784f, -0.1879f }, { 0.7366f, -0.1580f }, { 0.8658f, -0.0676f },
        { 0.9482f, 0.0708f }, { 0.9658f, 0.2308f }, { 0.9171f, 0.3808f }, { 0.8088f, 0.5000f }, { 0.6608f, 0.5636f }, { 0.5031f, 0.5607f },
        { 0.3575f, 0.4919f }, { 0.3779f, 0.6517f }, { 0.3319f, 0.8025f }, { 0.2257f, 0.9236f }, { 0.1175f, 0.9795f }, { 0.0000f, 0.9981f } };

    // round hole at 0, 0 (unit radius, 0 = none): the mesh is a ring instead of a centre fan
    inline float hole(int shape) { return shape == 9 ? 0.2495f : 0.f; }

    // snowflake branch tips fan from the point before them (convex branch quad)
    inline bool ear(int shape, int i)
    {
        const int k = i % 11;
        return shape == 7 && (k == 1 || k == 2 || k == 7 || k == 8);
    }

    // unit outline, tips at r 1, +y up, clockwise, star shaped from 0, 0 but for ear points. shape 0 = circle ring
    inline int outline(int shape, float (&out)[k_max_points][2])
    {
        int n = 0;
        const auto put = [&](float x, float y) { out[n][0] = x; out[n][1] = y; ++n; };

        if (shape == 0) {
            for (; n < k_circle_pts;) {
                const float a = 6.2831853f * (float)n / (float)k_circle_pts;
                put(std::sin(a), std::cos(a));
            }
        } else if (shape >= 1 && shape <= 4) {
            constexpr int   k_tips[4]  = { 4, 5, 3, 4 };
            constexpr float k_notch[4] = { 0.431f, 0.454f, 0.5f, 0.7071068f };
            const int tips = k_tips[shape - 1];
            for (int k = 0; k < tips * 2; ++k) {
                const float a = 3.14159265f * (float)k / (float)tips;
                const float r = k & 1 ? k_notch[shape - 1] : 1.f;
                put(r * std::sin(a), r * std::cos(a));
            }
        } else if (shape == 5) {
            constexpr float w = 0.23f, l = 0.973f;
            constexpr float c[12][2] = { { -w, l }, { w, l }, { w, w }, { l, w }, { l, -w }, { w, -w }, { w, -l }, { -w, -l }, { -w, -w }, { -l, -w }, { -l, w }, { -w, w } };
            for (const auto& p : c) put(p[0], p[1]);
        } else if (shape == 6) {
            for (int i = 25; i >= 0; --i) put(k_bfly[i][0], k_bfly[i][1]);
            for (int i = 1; i <= 24; ++i) put(-k_bfly[i][0], k_bfly[i][1]);
        } else if (shape == 7) {
            for (int arm = 0; arm < 6; ++arm) {
                const float sn = std::sin(1.0471976f * (float)arm), cs = std::cos(1.0471976f * (float)arm);
                const auto rot = [&](float x, float y) { put(x * cs + y * sn, y * cs - x * sn); };
                for (int i = 4; i >= 0; --i) rot(-k_snow[i][0], k_snow[i][1]);
                for (int i = 0; i <= 5; ++i) rot(k_snow[i][0], k_snow[i][1]);
            }
        } else if (shape == 8) {
            for (int i = 14; i >= 0; --i) put(k_heart[i][0], k_heart[i][1]);
            for (int i = 1; i <= 13; ++i) put(-k_heart[i][0], k_heart[i][1]);
        } else if (shape == 9) {
            for (int i = 23; i >= 0; --i) put(k_flower[i][0], k_flower[i][1]);
            for (int i = 1; i <= 22; ++i) put(-k_flower[i][0], k_flower[i][1]);
        }
        return n;
    }

    // outward miter per point (edge normals averaged, 1 / cos keeps fringe width at corners, capped 10x); any winding
    inline void miters(const P2* pts, int n, P2* out)
    {
        float area = 0.f;
        for (int i = 0; i < n; ++i)
            area += pts[i].x * pts[(i + 1) % n].y - pts[(i + 1) % n].x * pts[i].y;
        const float side = area < 0.f ? -1.f : 1.f;

        P2 nrm[k_max_points];
        for (int i = 0; i < n; ++i) {
            const P2& a = pts[i];
            const P2& b = pts[(i + 1) % n];
            const float len = std::sqrt((b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y));
            nrm[i] = len > 0.f ? P2{ side * (b.y - a.y) / len, side * (a.x - b.x) / len } : P2{ 0.f, 0.f };
        }
        for (int i0 = n - 1, i1 = 0; i1 < n; i0 = i1++) {
            float mx = (nrm[i0].x + nrm[i1].x) * 0.5f, my = (nrm[i0].y + nrm[i1].y) * 0.5f;
            if (const float d2 = mx * mx + my * my; d2 > 1e-6f) {
                const float inv = (std::min)(1.f / d2, 100.f);
                mx *= inv; my *= inv;
            }
            out[i1] = { mx, my };
        }
    }

    // Glyph mesh over screen points, 1 px fringe (alpha 0 outer edge). pts / pz = outline points + their z buffer
    // value, centre / zc the fan hub. verts 2i / 2i + 1 = point i inner / outer, then the hub (ring shapes: hole
    // points 2n + 2i, no hub). Caller keeps the mesh under 65000 verts per flush.
    inline bool fill(Mesh& m, P2 centre, float zc, const P2* pts, const float* pz, int n, uint32_t col, int shape)
    {
        if (n < 3 || n > k_max_points || m.v.size() + 2 * (size_t)n + 1 + 2 * (size_t)n > 65000) return false;
        const float half  = 0.5f;
        const uint32_t clear = col & 0x00FFFFFFu;
        const float rh = hole(shape);
        float unit[k_max_points][2];
        if (rh > 0.f && outline(shape, unit) != n) return false;

        P2 mo[k_max_points];
        miters(pts, n, mo);
        const auto idx = [&](unsigned a, unsigned b, unsigned c) {
            m.i.push_back((uint16_t)a); m.i.push_back((uint16_t)b); m.i.push_back((uint16_t)c);
        };
        const auto put = [&](float x, float y, float z, uint32_t c) { m.v.push_back({ x, y, z, 1.f, c }); };
        const unsigned base = (unsigned)m.v.size();

        if (rh > 0.f) {
            P2 in[k_max_points], mi[k_max_points];
            float iz[k_max_points];
            for (int i = 0; i < n; ++i) {
                const float t = rh / std::sqrt(unit[i][0] * unit[i][0] + unit[i][1] * unit[i][1]);
                in[i] = { centre.x + (pts[i].x - centre.x) * t, centre.y + (pts[i].y - centre.y) * t };
                iz[i] = zc + (pz[i] - zc) * t;
            }
            miters(in, n, mi);
            for (int i = 0; i < n; ++i) {
                put(pts[i].x - mo[i].x * half, pts[i].y - mo[i].y * half, pz[i], col);
                put(pts[i].x + mo[i].x * half, pts[i].y + mo[i].y * half, pz[i], clear);
            }
            for (int i = 0; i < n; ++i) {   // hole fringe fades toward the centre
                put(in[i].x + mi[i].x * half, in[i].y + mi[i].y * half, iz[i], col);
                put(in[i].x - mi[i].x * half, in[i].y - mi[i].y * half, iz[i], clear);
            }
            const unsigned ring = base + (unsigned)n * 2u;
            for (int i0 = n - 1, i1 = 0; i1 < n; i0 = i1++) {
                const unsigned o0 = base + (unsigned)i0 * 2u, o1 = base + (unsigned)i1 * 2u;
                const unsigned h0 = ring + (unsigned)i0 * 2u, h1 = ring + (unsigned)i1 * 2u;
                idx(o0, o1, h1); idx(h1, h0, o0);
                idx(o1, o0, o0 + 1u); idx(o0 + 1u, o1 + 1u, o1);
                idx(h1, h0, h0 + 1u); idx(h0 + 1u, h1 + 1u, h1);
            }
            return true;
        }

        const unsigned mid = base + (unsigned)n * 2u;
        unsigned hub = base + (unsigned)(n - 1) * 2u;
        for (int i = 0; i < n; ++i) {
            put(pts[i].x - mo[i].x * half, pts[i].y - mo[i].y * half, pz[i], col);
            put(pts[i].x + mo[i].x * half, pts[i].y + mo[i].y * half, pz[i], clear);
        }
        put(centre.x, centre.y, zc, col);
        for (int i0 = n - 1, i1 = 0; i1 < n; i0 = i1++) {
            const unsigned in0 = base + (unsigned)i0 * 2u, in1 = base + (unsigned)i1 * 2u;
            if (ear(shape, i0)) idx(hub, in0, in1);
            if (!ear(shape, i1)) { idx(mid, hub, in1); hub = in1; }
            idx(in1, in0, in0 + 1u); idx(in0 + 1u, in1 + 1u, in1);
        }
        return true;
    }

    // ---- 3d tumble (botox tumble_frame): rodrigues about unit axis k from the unit frame u0 / v0; w 1 = tumbling,
    // 0 = flat on unit landing normal n with the in-plane turn the tumble had at angle_land, no pop over the settle
    inline void rotate3(const float* p, const float* k, float c, float s, float* out)
    {
        const float kp = k[0] * p[0] + k[1] * p[1] + k[2] * p[2];
        const float x[3] = { k[1] * p[2] - k[2] * p[1], k[2] * p[0] - k[0] * p[2], k[0] * p[1] - k[1] * p[0] };
        for (int i = 0; i < 3; ++i) out[i] = p[i] * c + x[i] * s + k[i] * kp * (1.f - c);
    }

    inline bool unit3(float* v)
    {
        const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (len < 1e-4f) return false;
        for (int i = 0; i < 3; ++i) v[i] /= len;
        return true;
    }

    inline void frame_quat(const float* u, const float* v, float* q)
    {
        const float m00 = u[0], m10 = u[1], m20 = u[2], m01 = v[0], m11 = v[1], m21 = v[2];
        const float m02 = u[1] * v[2] - u[2] * v[1], m12 = u[2] * v[0] - u[0] * v[2], m22 = u[0] * v[1] - u[1] * v[0];
        const float trace = m00 + m11 + m22;
        if (trace > 0.f) {
            const float s = std::sqrt(trace + 1.f) * 2.f;
            q[3] = 0.25f * s; q[0] = (m21 - m12) / s; q[1] = (m02 - m20) / s; q[2] = (m10 - m01) / s;
        } else if (m00 > m11 && m00 > m22) {
            const float s = std::sqrt(1.f + m00 - m11 - m22) * 2.f;
            q[3] = (m21 - m12) / s; q[0] = 0.25f * s; q[1] = (m01 + m10) / s; q[2] = (m02 + m20) / s;
        } else if (m11 > m22) {
            const float s = std::sqrt(1.f + m11 - m00 - m22) * 2.f;
            q[3] = (m02 - m20) / s; q[0] = (m01 + m10) / s; q[1] = 0.25f * s; q[2] = (m12 + m21) / s;
        } else {
            const float s = std::sqrt(1.f + m22 - m00 - m11) * 2.f;
            q[3] = (m10 - m01) / s; q[0] = (m02 + m20) / s; q[1] = (m12 + m21) / s; q[2] = 0.25f * s;
        }
    }

    inline void tumble_frame(const float* k, const float* u0, const float* v0, float angle, float angle_land, const float* n, float w,
                             float* u, float* v)
    {
        rotate3(u0, k, std::cos(angle), std::sin(angle), u);
        rotate3(v0, k, std::cos(angle), std::sin(angle), v);
        w = std::clamp(w, 0.f, 1.f);
        if (w >= 1.f) return;

        float ul[3], vl[3];
        rotate3(u0, k, std::cos(angle_land), std::sin(angle_land), ul);
        rotate3(v0, k, std::cos(angle_land), std::sin(angle_land), vl);

        float uf[3], vf[3];
        for (int pass = 0; pass < 3; ++pass) {
            const float axis[3] = { 1.f, 0.f, 0.f };
            const float* src = pass == 0 ? ul : pass == 1 ? vl : axis;
            const float d = n[0] * src[0] + n[1] * src[1] + n[2] * src[2];
            for (int i = 0; i < 3; ++i) uf[i] = src[i] - n[i] * d;
            if (unit3(uf)) break;
            if (pass == 2) { uf[0] = 0.f; uf[1] = 1.f; uf[2] = 0.f; }
        }
        vf[0] = n[1] * uf[2] - n[2] * uf[1]; vf[1] = n[2] * uf[0] - n[0] * uf[2]; vf[2] = n[0] * uf[1] - n[1] * uf[0];
        if (vf[0] * vl[0] + vf[1] * vl[1] + vf[2] * vl[2] < 0.f)
            for (float& x : vf) x = -x;

        // correction c = flat * land^-1 is fixed per flake; apply (1 - w) of it on top of the live tumble
        float ql[4], qf[4], qt[4], c[4], p[4], q[4];
        frame_quat(ul, vl, ql);
        frame_quat(uf, vf, qf);
        frame_quat(u, v, qt);
        const auto mul = [](const float* a, const float* b, float* o) {
            o[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
            o[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
            o[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
            o[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
        };
        const float land_inv[4] = { -ql[0], -ql[1], -ql[2], ql[3] };
        mul(qf, land_inv, c);
        if (c[3] < 0.f) for (float& x : c) x = -x;
        const float s = 1.f - w;
        float len = 0.f;
        for (int i = 0; i < 4; ++i) {
            p[i] = c[i] * s + (i == 3 ? 1.f - s : 0.f);
            len += p[i] * p[i];
        }
        len = std::sqrt(len);
        for (float& x : p) x /= len;
        mul(p, qt, q);
        const float x = q[0], y = q[1], z = q[2], r = q[3];
        u[0] = 1.f - 2.f * (y * y + z * z); u[1] = 2.f * (x * y + r * z); u[2] = 2.f * (x * z - r * y);
        v[0] = 2.f * (x * y - r * z); v[1] = 1.f - 2.f * (x * x + z * z); v[2] = 2.f * (y * z + r * x);
    }
}
