#pragma once
// Sky from a file: the engine-free half (tests/mcsky_test.cpp). PlaceUv is the CPU twin of the shader in fx_skies_build.py.
#include <algorithm>
#include <cmath>

namespace skyfile {

enum Layout { Auto, Panorama, Flat };                      // number saved in configs
constexpr float k_pi = 3.14159265f;

// A 360 panorama is twice as wide as high. Anything else is an ordinary picture.
inline int Resolve(int layout, int w, int h)
{
    if (layout == Panorama || layout == Flat) return layout;
    const float a = h > 0 ? (float)w / (float)h : 0.f;
    return a > 1.9f && a < 2.1f ? Panorama : Flat;
}

// How much of the sky, straight up to its lower edge, an ordinary picture spans: it goes half way round (then mirrored,
// so there is no seam). In its own shape, but never ending above the horizon.
inline float FlatSpan(int w, int h) { return (std::max)(k_pi * (float)h / (float)(std::max)(w, 1), 95.f / 180.f * k_pi); }

// Direction (z up, x ahead, y left) -> place in the picture
inline void PlaceUv(const float d[3], int layout, float span, float uv[2])
{
    const float round = 0.5f - std::atan2(d[1], d[0]) / (2.f * k_pi), up = std::asin((std::clamp)(d[2], -1.f, 1.f));
    if (layout == Panorama) { uv[0] = round; uv[1] = 0.5f - up / k_pi; return; }
    const float x = round * 2.f - 1.f;
    uv[0] = x > 0.5f ? 1.5f - x : x < -0.5f ? -0.5f - x : 0.5f + x;
    uv[1] = (k_pi * 0.5f - up) / span;
}

// rgb = (y - off) * gain + { rv * v, gu * u + gv * v, bu * u }, u and v less 128 / 255
struct Yuv { float gain = 1.f, off = 0.f, rv = 0.f, gu = 0.f, gv = 0.f, bu = 0.f; };
inline Yuv YuvOf(bool bt601, bool fullRange)
{
    const float kr = bt601 ? 0.299f : 0.2126f, kb = bt601 ? 0.114f : 0.0722f, kg = 1.f - kr - kb, c = fullRange ? 1.f : 255.f / 224.f;
    Yuv y;
    y.gain = fullRange ? 1.f : 255.f / 219.f; y.off = fullRange ? 0.f : 16.f / 255.f;
    y.rv = 2.f * (1.f - kr) * c; y.bu = 2.f * (1.f - kb) * c;
    y.gu = -y.bu * kb / kg; y.gv = -y.rv * kr / kg;
    return y;
}

} // namespace skyfile
