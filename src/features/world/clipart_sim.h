#pragma once
// Clipart precipitation sim, engine free: traces come in through a callback (clipart.cpp = engine, tests = fake
// world). Main thread only. Ported from botox-tf2 killeffects_world.cpp PrecipClipart_*: sky column spawn, path +
// landing traced once per flake, area sheared along the wind, sway settles before landing. Time is a caller dt
// (game clock), so every position is a function of age and frame rate drops out.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>
#include <vector>
#include "clipart_shapes.h"

namespace clipsim
{
    inline constexpr float kTop = 512.f, kSky = 16384.f, kDepth = 2048.f, kFadeIn = 0.4f, kSettle = 0.5f, kTau = 6.2831853f;
    // CONTENTS_SOLID | WINDOW | GRATE | MOVEABLE (= MASK_SOLID_BRUSHONLY), + MONSTER | WATER for the landing
    inline constexpr unsigned kMaskSky = 0x1 | 0x2 | 0x8 | 0x4000, kMaskLand = kMaskSky | 0x2000000 | 0x20;

    struct V3
    {
        float x = 0.f, y = 0.f, z = 0.f;
        V3() {}
        V3(float X, float Y, float Z) : x(X), y(Y), z(Z) {}
        V3 operator+(const V3& o) const { return { x + o.x, y + o.y, z + o.z }; }
        V3 operator-(const V3& o) const { return { x - o.x, y - o.y, z - o.z }; }
        V3 operator*(float f) const { return { x * f, y * f, z * f }; }
    };

    struct Hit { float fraction = 1.f; bool startsolid = false, sky = false; V3 endpos, normal{ 0.f, 0.f, 1.f }; };
    // worldOnly: brushes only (sky column). else every entity refused, static props still block. false = no trace
    using TraceFn = bool (*)(void* ctx, const V3& from, const V3& to, unsigned mask, bool worldOnly, Hit* out);

    struct Cfg { V3 wind; float speed, radius, size, sway, lift, groundTime, spin; int target; bool planar; };

    struct Flake
    {
        V3    from, vel;
        float fall = -1.f;   // s to landing, < 0 = falls past kDepth
        float life = 0.f, age = 0.f, shown = 0.f;
        float size = 1.f, spin = 0.f, spinRate = 1.f, phase = 0.f, hue = 0.f;
        V3    axis{ 0.f, 0.f, 1.f }, u0{ 1.f, 0.f, 0.f }, v0{ 0.f, 1.f, 0.f }, normal{ 0.f, 0.f, 1.f };
    };

    // what the draw half gets: world position, fade, size, spin 0..1, hue, 3d plane (planar only)
    struct Drawn { V3 at; float alpha, size, spin, hue; V3 u, v; };

    // botox area centre: upwind above the eye, downwind below
    inline V3 Centre(const V3& eye, const Cfg& c, float z)
    {
        const float lead = (z - eye.z) / c.speed;
        return { eye.x - c.wind.x * lead, eye.y - c.wind.y * lead, z };
    }

    inline float Dist2(const V3& eye, const Cfg& c, const V3& at)
    {
        const V3 ce = Centre(eye, c, at.z);
        return (at.x - ce.x) * (at.x - ce.x) + (at.y - ce.y) * (at.y - ce.y);
    }

    // paint position at the flake's age: sway fades out before the landing (settle 1 falling .. 0 landed), glyph
    // bottom on the floor; 3d rotation lies flat 0.3 u off the surface and tumbles clear of it
    inline V3 At(const Flake& f, const Cfg& c, bool& landed, float* settleOut = nullptr)
    {
        landed = f.fall >= 0.f && f.age >= f.fall;
        const float t      = landed ? f.fall : f.age;
        const float settle = f.fall >= 0.f ? std::clamp((f.fall - t) / kSettle, 0.f, 1.f) : 1.f;
        const float wobble = c.sway * settle;
        const float s      = f.size * c.size;
        if (settleOut) *settleOut = settle;
        const V3 path(f.from.x + f.vel.x * t + std::sin(t * 1.7f + f.phase) * wobble,
                      f.from.y + f.vel.y * t + std::cos(t * 1.1f + f.phase * 1.7f) * wobble,
                      f.from.z + f.vel.z * t);
        return c.planar ? path + f.normal * (0.3f + s * c.lift * settle) : path + V3(0.f, 0.f, s * c.lift);
    }

    struct Sim
    {
        std::vector<Flake> flakes;
        V3   eye;
        int  warm = 0;       // spawn attempts that start mid life (first fill, refill after leaving the area)
        bool fresh = true;
        int  fails = 0;      // failed spawns in a row: indoors every attempt dies on the roof, back off to a trickle
        int  traces = 0;     // this Step, the budget readout
        std::mt19937 rng{ 0x5eedu };

        float Rand(float lo, float hi) { return std::uniform_real_distribution<float>(lo, hi)(rng); }

        void Clear(const V3& at)
        {
            flakes.clear();
            eye = at; warm = 0; fresh = true; fails = 0;
        }

        V3 RandUnit()
        {
            const float z = Rand(-1.f, 1.f), a = Rand(0.f, kTau), r = std::sqrt(std::max(0.f, 1.f - z * z));
            return { r * std::cos(a), r * std::sin(a), z };
        }

        bool Spawn(Flake& f, const V3& e, const Cfg& c, bool warmStart, TraceFn tr, void* ctx)
        {
            const float angle = Rand(0.f, kTau), dist = c.radius * std::sqrt(Rand(0.f, 1.f));
            const V3 top = Centre(e, c, e.z + kTop);
            const V3 base(top.x + std::cos(angle) * dist, top.y + std::sin(angle) * dist, e.z);

            // up must end on the sky
            Hit up;
            ++traces;
            if (!tr(ctx, base, base + V3(0.f, 0.f, kSky), kMaskSky, true, &up) || up.startsolid || up.fraction >= 1.f || !up.sky)
                return false;

            f.from = V3(base.x, base.y, std::min(up.endpos.z - 4.f, e.z + kTop));
            f.vel  = V3(c.wind.x, c.wind.y, -c.speed * Rand(0.8f, 1.2f));

            const float span = (f.from.z - (e.z - kDepth)) / -f.vel.z;
            Hit down;
            ++traces;
            const bool hit = tr(ctx, f.from, f.from + f.vel * span, kMaskLand, false, &down) && down.fraction < 1.f && !down.startsolid;
            f.fall     = hit ? span * down.fraction : -1.f;
            f.life     = hit ? f.fall + c.groundTime : span;
            f.size     = Rand(0.75f, 1.25f);
            f.spin     = Rand(0.f, 1.f);
            f.spinRate = Rand(0.5f, 1.5f) * (Rand(0.f, 1.f) < 0.5f ? -1.f : 1.f);
            f.phase    = Rand(0.f, kTau);
            f.hue      = Rand(0.f, 1.f);
            f.normal   = hit ? down.normal : V3(0.f, 0.f, 1.f);
            f.axis     = RandUnit();
            f.u0       = RandUnit();
            for (int tries = 0; tries < 8; ++tries) {
                const V3 r = RandUnit();
                const float d = f.u0.x * r.x + f.u0.y * r.y + f.u0.z * r.z;
                f.v0 = r - f.u0 * d;
                if (f.v0.x * f.v0.x + f.v0.y * f.v0.y + f.v0.z * f.v0.z > 0.01f) break;
            }
            clipshape::unit3(&f.v0.x);
            f.age   = warmStart ? Rand(0.f, f.life) : 0.f;
            f.shown = 0.f;
            return true;
        }

        // one frame: age by dt, drop the dead + the ones left behind by the area, refill within the trace budget
        void Step(const V3& e, const Cfg& c, float dt, TraceFn tr, void* ctx)
        {
            traces = 0;
            const V3 jump = e - eye;
            if (jump.x * jump.x + jump.y * jump.y > 8192.f * 8192.f) Clear(e);   // map change, spectator switch
            eye = e;
            if (fresh) { warm = c.target * 3; fresh = false; }

            size_t live = 0;
            for (size_t i = 0; i < flakes.size(); ++i) {
                Flake f = flakes[i];
                f.age += dt;
                f.shown += dt;
                if (f.age >= f.life) continue;
                bool landed;
                if (Dist2(e, c, At(f, c, landed)) > c.radius * c.radius) { warm += 3; continue; }
                flakes[live++] = f;
            }
            flakes.resize(live);
            warm = std::min(warm, c.target * 3);

            // fixed attempt cap like botox; 256 misses in a row (indoors, every column hits a roof) = 4 a frame
            int attempts = std::min(c.target - (int)flakes.size(), warm > 0 ? 64 : 32);
            if (fails >= 256) attempts = std::min(attempts, 4);
            for (int i = 0; i < attempts; ++i) {
                const bool w = warm > 0;
                if (w) --warm;
                Flake f;
                if (Spawn(f, e, c, w, tr, ctx)) { flakes.push_back(f); fails = 0; }
                else fails = std::min(fails + 1, 1 << 20);
            }
        }

        // the frame's draw list: botox's render half, minus projection
        void Collect(const Cfg& c, std::vector<Drawn>& out) const
        {
            out.clear();
            for (const Flake& f : flakes) {
                if (f.age >= f.life) continue;
                bool landed;
                float settle;
                const V3 at = At(f, c, landed, &settle);
                const float dist = std::sqrt(Dist2(eye, c, at));
                float alpha = std::min(f.shown / kFadeIn, 1.f) * std::clamp((c.radius - dist) / (c.radius * 0.15f), 0.f, 1.f);
                if (landed) alpha *= 1.f - (f.age - f.fall) / (f.life - f.fall);
                if (alpha <= 0.01f) continue;

                const float t = landed ? f.fall : f.age;
                float spin = f.spin + f.spinRate * c.spin * t;
                V3 u(1.f, 0.f, 0.f), v(0.f, 1.f, 0.f);
                if (c.planar)   // spin = tumble speed
                    clipshape::tumble_frame(&f.axis.x, &f.u0.x, &f.v0.x, spin * kTau,
                                            (f.spin + f.spinRate * c.spin * f.fall) * kTau, &f.normal.x, settle, &u.x, &v.x);
                spin -= std::floor(spin);
                out.push_back({ at, alpha, f.size * c.size, spin, f.hue, u, v });
            }
        }
    };
}
