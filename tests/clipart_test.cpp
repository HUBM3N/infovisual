// Gate test for clipart precipitation maths (src/features/world/clipart_sim.h, clipart_shapes.h), engine free.
// Build + run:  cmake --build build --config Release --target clipart_test && build\Release\clipart_test.exe
#include "../src/features/world/clipart_sim.h"
#include <cstdio>

using namespace clipsim;

static int s_failed = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL line %d: %s\n", __LINE__, #cond); ++s_failed; } } while (0)

// fake world: floor z = 0, sky roof z = 3000, optional solid roof over x > 1000 (indoors) at z = 600
struct World { bool roofRight = false; int calls = 0; };

static bool Trace(void* ctx, const V3& a, const V3& b, unsigned, bool worldOnly, Hit* out)
{
    World& w = *static_cast<World*>(ctx);
    ++w.calls;
    *out = Hit{};
    out->endpos = b;
    const float dz = b.z - a.z;
    if (dz > 0.f) {   // up: sky roof, or a solid roof indoors
        const float roof = (w.roofRight && a.x > 1000.f) ? 600.f : 3000.f;
        if (a.z < roof && b.z >= roof) { out->fraction = (roof - a.z) / dz; out->sky = !(w.roofRight && a.x > 1000.f); out->endpos = V3(a.x, a.y, roof); }
        return true;
    }
    if (!worldOnly && dz < 0.f && a.z > 0.f && b.z <= 0.f) {   // down: floor at 0
        out->fraction = a.z / (a.z - b.z);
        out->endpos = V3(a.x, a.y, 0.f);
        out->normal = V3(0.f, 0.f, 1.f);
    }
    return true;
}

static Cfg Config()
{
    Cfg c;
    c.wind = V3(); c.speed = 70.f; c.radius = 900.f; c.size = 3.f; c.sway = 8.f; c.lift = 1.6f; c.groundTime = 3.f;
    c.spin = 0.25f; c.target = 600; c.planar = false;
    return c;
}

static void Run(Sim& s, const Cfg& c, double seconds, double fps, World& w)
{
    const float dt = (float)(1.0 / fps);
    const int frames = (int)(seconds * fps);
    for (int i = 0; i < frames; ++i) s.Step(V3(0.f, 0.f, 100.f), c, dt, &Trace, &w);
}

int main()
{
    const Cfg c = Config();

    // fills to the target, every flake inside the area, born under the sky and above the floor
    {
        Sim s; World w;
        Run(s, c, 20.0, 60.0, w);
        CHECK((int)s.flakes.size() >= c.target - 5 && (int)s.flakes.size() <= c.target);
        for (const Flake& f : s.flakes) {
            bool landed;
            const V3 at = At(f, c, landed);
            CHECK(Dist2(V3(0.f, 0.f, 100.f), c, at) <= c.radius * c.radius + 1.f);
            CHECK(f.from.z <= 100.f + kTop + 0.01f && f.from.z > 0.f);
            CHECK(f.fall > 0.f);   // the floor is everywhere
        }
    }

    // landing: sits on the floor (glyph bottom, size * lift) from `fall` on, never goes below, then dies after groundTime
    {
        Sim s; World w;
        Run(s, c, 5.0, 60.0, w);
        Flake f = s.flakes.front();
        f.age = 0.f;
        bool landed;
        V3 p = At(f, c, landed);
        CHECK(!landed);
        f.age = f.fall + 0.01f;
        p = At(f, c, landed);
        CHECK(landed);
        CHECK(std::fabs(p.z - f.size * c.size * c.lift) < 0.05f);
        f.age = f.fall + 2.f;
        const V3 q = At(f, c, landed);
        CHECK(std::fabs(q.z - p.z) < 1e-3f && std::fabs(q.x - p.x) < 1e-3f);   // parked, sway settled
        CHECK(std::fabs(f.life - (f.fall + c.groundTime)) < 1e-4f);

        // 3d: lies flat 0.3 u off the surface once landed
        Cfg c3 = c; c3.planar = true;
        f.age = f.fall + 1.f;
        const V3 p3 = At(f, c3, landed);
        CHECK(std::fabs(p3.z - 0.3f) < 0.01f);
    }

    // roof: under a solid roof the sky trace fails, so nothing spawns there (the wall hides it, the sim never starts it)
    {
        Sim s; World w; w.roofRight = true;
        const Cfg cr = c;
        // eye far under the roof: every column hits it
        for (int i = 0; i < 200; ++i) s.Step(V3(2000.f, 0.f, 100.f), cr, 1.f / 60.f, &Trace, &w);
        CHECK(s.flakes.empty());
        CHECK(s.fails >= 256);
        const int before = w.calls;
        s.Step(V3(2000.f, 0.f, 100.f), cr, 1.f / 60.f, &Trace, &w);
        CHECK(w.calls - before <= 8);   // backed off to a trickle: 4 attempts x 1 trace
    }

    // trace budget: warm fill <= 64 attempts x 2 traces, steady state <= 32 x 2
    {
        Sim s; World w;
        s.Step(V3(0.f, 0.f, 100.f), c, 1.f / 60.f, &Trace, &w);
        CHECK(s.traces <= 128);
        Run(s, c, 20.0, 60.0, w);
        s.Step(V3(0.f, 0.f, 100.f), c, 1.f / 60.f, &Trace, &w);
        CHECK(s.traces <= 64);
    }

    // wrap: walk the eye 3000 u away, flakes refill around it and none stay behind the area
    {
        Sim s; World w;
        Run(s, c, 10.0, 60.0, w);
        V3 e(0.f, 0.f, 100.f);
        for (int i = 0; i < 600; ++i) { e.x += 5.f; s.Step(e, c, 1.f / 60.f, &Trace, &w); }
        CHECK((int)s.flakes.size() >= c.target - 5);
        for (const Flake& f : s.flakes) { bool l; CHECK(Dist2(e, c, At(f, c, l)) <= c.radius * c.radius + 1.f); }
        // a teleport past 8192 starts over
        s.Step(V3(20000.f, 0.f, 100.f), c, 1.f / 60.f, &Trace, &w);
        CHECK(s.flakes.size() <= 64 + 1);
    }

    // frame rate independence: a flake's position is a function of its age, and the settled population does not
    // depend on how the seconds were cut
    {
        Sim a, b; World w;
        Run(a, c, 20.0, 30.0, w);
        Run(b, c, 20.0, 240.0, w);
        CHECK(std::abs((int)a.flakes.size() - (int)b.flakes.size()) <= 10);
        auto landedFrac = [&](const Sim& s) { int n = 0; for (const Flake& f : s.flakes) { bool l; At(f, c, l); n += l; } return (double)n / std::max<size_t>(1, s.flakes.size()); };
        // landed share = groundTime / (groundTime + fall time), fall time mean ~ 612 / 70 s: same either way
        CHECK(std::fabs(landedFrac(a) - landedFrac(b)) < 0.12);

        Flake f = a.flakes.front();
        f.age = 0.f;
        Flake g = f;
        for (int i = 0; i < 30; ++i) f.age += 1.f / 30.f;     // one second as 30 steps
        for (int i = 0; i < 240; ++i) g.age += 1.f / 240.f;   // as 240
        bool l;
        const V3 p = At(f, c, l), q = At(g, c, l);
        CHECK(std::fabs(p.x - q.x) < 1e-2f && std::fabs(p.y - q.y) < 1e-2f && std::fabs(p.z - q.z) < 1e-2f);

        // dt = 0 (pause): nothing ages, nothing moves, nothing spawns past the fill
        Sim p0; World w0;
        Run(p0, c, 5.0, 60.0, w0);
        std::vector<Drawn> d0, d1;
        p0.Collect(c, d0);
        for (int i = 0; i < 60; ++i) p0.Step(V3(0.f, 0.f, 100.f), c, 0.f, &Trace, &w0);
        p0.Collect(c, d1);
        bool same = d0.size() == d1.size();
        for (size_t i = 0; same && i < d0.size(); ++i) same = d0[i].at.z == d1[i].at.z && d0[i].alpha == d1[i].alpha;
        CHECK(same);
    }

    // collect: fade in, area edge fade, landed fade out
    {
        Sim s; World w;
        Run(s, c, 12.0, 60.0, w);
        std::vector<Drawn> d;
        s.Collect(c, d);
        CHECK(!d.empty());
        for (const Drawn& x : d) CHECK(x.alpha > 0.01f && x.alpha <= 1.f && x.spin >= 0.f && x.spin < 1.f);
    }

    // shapes: every outline has points, tips inside the unit circle, the mesh stays under 16 bit indices
    {
        for (int shape = 0; shape <= clipshape::k_last; ++shape) {
            float unit[clipshape::k_max_points][2];
            const int n = clipshape::outline(shape, unit);
            CHECK(n >= 3 && n <= clipshape::k_max_points);
            clipshape::P2 pts[clipshape::k_max_points];
            float pz[clipshape::k_max_points];
            for (int i = 0; i < n; ++i) {
                CHECK(unit[i][0] * unit[i][0] + unit[i][1] * unit[i][1] <= 1.05f);
                pts[i] = { 100.f + unit[i][0] * 40.f, 100.f - unit[i][1] * 40.f };
                pz[i] = 0.5f;
            }
            clipshape::Mesh m;
            CHECK(clipshape::fill(m, { 100.f, 100.f }, 0.5f, pts, pz, n, 0xFFFFFFFFu, shape));
            CHECK(m.i.size() % 3 == 0 && !m.i.empty());
            for (uint16_t ix : m.i) CHECK(ix < m.v.size());
        }
        // tumble frame stays orthonormal and flat on the surface at settle 0
        float k[3] = { 0.f, 0.f, 1.f }, u0[3] = { 1.f, 0.f, 0.f }, v0[3] = { 0.f, 1.f, 0.f }, n[3] = { 0.f, 0.6f, 0.8f }, u[3], v[3];
        clipshape::tumble_frame(k, u0, v0, 1.3f, 0.4f, n, 0.f, u, v);
        CHECK(std::fabs(u[0] * u[0] + u[1] * u[1] + u[2] * u[2] - 1.f) < 1e-4f);
        CHECK(std::fabs(u[0] * v[0] + u[1] * v[1] + u[2] * v[2]) < 1e-4f);
        CHECK(std::fabs(u[0] * n[0] + u[1] * n[1] + u[2] * n[2]) < 1e-4f);
        CHECK(std::fabs(v[0] * n[0] + v[1] * n[1] + v[2] * n[2]) < 1e-4f);
    }

    std::printf(s_failed ? "clipart_test: %d FAILED\n" : "clipart_test: all passed\n", s_failed);
    return s_failed ? 1 : 0;
}
