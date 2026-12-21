#pragma once
#include <atomic>
#include <math.h>
#include <stdint.h>
#include <string.h>

// Gun animation as velocity (depth reproj only sees camera + entity pose, not bones).
// Ported from coldtires (viewmodel_bones.h). PreviousBoneMatrices-style: no velocity-target shader
// in TF2, so bone transforms go up as CONSTANTS, gun pixel blends nearest (fx_fb_velocity.hlsl).
// Picks fixed ONCE per model (farthest point sampling): re-picking per frame = jitter.
// Weapon + arms drawn separately: weapon 10 slots, arms 6, else hand eats them all.
// Ride (bob/lag/kick) removed HERE vs the pose these bones were built from; later on another thread
// pairs frame N bones w/ N+1 ride -> gun smears on every mouse move.
// Proxy = pose one SHUTTER ago vs now, read off a ring of ride-local poses (csgo botox v20): the path
// the animation really took. One frame's step x shutter/frametime popped with every frametime swing.
namespace FbBones
{
    struct Proxy {
        float center[3]     = { 0.f, 0.f, 0.f };   // world pos THIS frame

        // pos at shutter open, stored not rebuilt: world-coord multiply rounds to pixels of streak
        float centerThen[3] = { 0.f, 0.f, 0.f };

        // world now -> world then, ride removed (pure rider = identity exactly)
        float rot[3][3]     = {};
    };

    // 16 = 4 const regs each, pass one unrolls all
    inline constexpr int kMaxProxies    = 16;
    inline constexpr int kWeaponProxies = 10;
    inline constexpr int kOtherProxies  = kMaxProxies - kWeaponProxies;

    struct Set {
        int   count  = 0;
        int   frame  = -1;
        int   weapon = 0;    // how many are WEAPON's, rest arms
        float span   = 0.f;  // seconds the gun's window really covered (log: should be ~= shutter)
        Proxy proxy[kMaxProxies] = {};
    };

    // ModelRenderInfo_t, x64 (public/ivmodelrender.h): origin 0x00, angles 0x0C,
    // pRenderable 0x18, pModel 0x20, pModelToWorld 0x28, flags 0x40, entity_index 0x44.
    // DrawModelState_t opens with studiohdr_t* (ivmodelrender.h:38), and studiohdr_t::numbones
    // is at 0x9C (public/studio.h: id/version/checksum/name[64]/length/6 Vectors/flags).
    inline constexpr size_t kMriOrigin       = 0x00;
    inline constexpr size_t kMriAngles       = 0x0C;
    inline constexpr size_t kMriModel        = 0x20;
    inline constexpr size_t kMriModelToWorld = 0x28;
    inline constexpr size_t kStudioNumBones  = 0x9C;

    inline constexpr int kMaxBones = 192;
    inline constexpr int kMaxSlots = 6;
    inline constexpr int kHistory  = 64;    // poses per part: 64 ms at 1000 fps, past the 60 ms shutter max

    // matrix3x4_t, row major, translation in [row][3]
    struct Mat34 { float m[3][4]; };

    namespace detail
    {
        struct Slot {
            const void* model = nullptr;

            int  frame = -1;
            int  bones = 0;
            bool weapon = false;

            int picks = 0;               // chosen once, never touched again
            int pick[kMaxProxies] = {};

            // ride-local poses of the picks, newest at head
            int    head = 0, filled = 0;
            double time[kHistory] = {};
            Mat34  pose[kHistory][kMaxProxies] = {};
        };

        struct State {
            Slot slot[kMaxSlots] = {};

            float distance[kMaxBones] = {};   // FPS scratch: dist to nearest picked

            // kept apart so arms never eat gun's share
            Proxy weaponProxy[kWeaponProxies] = {};
            Proxy otherProxy[kOtherProxies]   = {};

            int weaponCount = 0;
            int otherCount  = 0;
            int frame       = -1;
            float span      = 0.f;

            Set published[2] = {};   // draws write one, screen pass reads other
            std::atomic<int> ready{ -1 };

            // open = DrawViewModels running. Starts open: missing hook = old behaviour, not a boneless gun
            std::atomic<bool> window{ true };
        };

        inline State& S() { static State s; return s; }

        inline float SquaredBones(const Mat34& a, const Mat34& b)
        {
            const float d[3] = { a.m[0][3] - b.m[0][3], a.m[1][3] - b.m[1][3], a.m[2][3] - b.m[2][3] };
            return d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
        }

        // Farthest point sampling on positions, root seeded: spreads proxies over whole part.
        // Runs once on whatever pose; SET stability matters, not which pose chose it.
        inline void Choose(Slot& slot, const Mat34* bones, int boneCount)
        {
            State& s = S();

            int quota = slot.weapon ? kWeaponProxies : kOtherProxies;
            if (quota > boneCount) quota = boneCount;

            slot.pick[0] = 0;
            slot.picks   = 1;

            for (int b = 0; b < boneCount; ++b)
                s.distance[b] = SquaredBones(bones[b], bones[0]);

            while (slot.picks < quota) {
                int best = 0;
                for (int b = 1; b < boneCount; ++b)
                    if (s.distance[b] > s.distance[best]) best = b;

                // rest sit on picked bones: duplicates buy nothing
                if (s.distance[best] < 0.25f) break;

                slot.pick[slot.picks++] = best;

                for (int b = 0; b < boneCount; ++b) {
                    const float d = SquaredBones(bones[b], bones[best]);
                    if (d < s.distance[b]) s.distance[b] = d;
                }
            }
        }

        // anim reset / swap / teleport: > 45 deg or > 24u in one frame. History before it never blends in.
        inline bool Popped(const Slot& slot, const Mat34* local)
        {
            for (int i = 0; i < slot.picks; ++i) {
                const Mat34& old = slot.pose[slot.head][i];
                if (SquaredBones(local[i], old) > 24.f * 24.f) return true;

                float trace = 0.f;
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 3; ++c) trace += local[i].m[r][c] * old.m[r][c];
                if ((trace - 1.f) * 0.5f < 0.7071f) return true;
            }
            return false;
        }

        // lerp + gram-schmidt on the axes (columns). No cross product: a mirrored skeleton would flip
        inline void BlendPose(const Mat34& a, const Mat34& b, float t, Mat34& out)
        {
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 4; ++c) out.m[r][c] = a.m[r][c] + (b.m[r][c] - a.m[r][c]) * t;

            for (int c = 0; c < 3; ++c) {
                for (int p = 0; p < c; ++p) {
                    const float along = out.m[0][c] * out.m[0][p] + out.m[1][c] * out.m[1][p] + out.m[2][c] * out.m[2][p];
                    for (int r = 0; r < 3; ++r) out.m[r][c] -= along * out.m[r][p];
                }
                const float len = sqrtf(out.m[0][c] * out.m[0][c] + out.m[1][c] * out.m[1][c] + out.m[2][c] * out.m[2][c]);
                for (int r = 0; r < 3; ++r) out.m[r][c] = (len < 1e-6f) ? a.m[r][c] : out.m[r][c] / len;
            }
        }

        // Pick's pose at shutter open vs now, both on THIS frame's ride (pure rider = identity)
        inline void Emit(const Slot& slot, const Mat34* bones, const float ride[3][3], double shutter)
        {
            State& s = S();

            const double target = slot.time[slot.head] - shutter;
            int   newer = slot.head, older = slot.head;
            float blend = 0.f;

            for (int back = 1; back < slot.filled; ++back) {
                const int at = (slot.head - back + kHistory) % kHistory;
                older = at;
                if (slot.time[at] > target) { newer = at; continue; }

                const double gap = slot.time[newer] - slot.time[at];
                double f = (gap > 1e-9) ? (slot.time[newer] - target) / gap : 1.0;
                blend = (float)((f < 0.0) ? 0.0 : (f > 1.0 ? 1.0 : f));
                break;
            }

            if (slot.weapon)
                s.span = (float)(slot.time[slot.head] - slot.time[newer] +
                                 (slot.time[newer] - slot.time[older]) * blend);

            for (int i = 0; i < slot.picks; ++i) {
                Proxy* out = nullptr;
                if (slot.weapon) {
                    if (s.weaponCount < kWeaponProxies) out = &s.weaponProxy[s.weaponCount++];
                } else if (s.otherCount < kOtherProxies) {
                    out = &s.otherProxy[s.otherCount++];
                }
                if (!out) return;

                const Mat34& world = bones[slot.pick[i]];
                const Mat34& now   = slot.pose[slot.head][i];

                Mat34 then;
                if (blend <= 0.f || older == newer) then = slot.pose[newer][i];
                else BlendPose(slot.pose[newer][i], slot.pose[older][i], blend, then);

                // ride * (then * now^T) * ride^T
                float local[3][3] = {}, turned[3][3] = {};
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 3; ++c)
                        local[r][c] = then.m[r][0] * now.m[c][0] + then.m[r][1] * now.m[c][1] + then.m[r][2] * now.m[c][2];
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 3; ++c)
                        turned[r][c] = ride[r][0] * local[0][c] + ride[r][1] * local[1][c] + ride[r][2] * local[2][c];
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 3; ++c)
                        out->rot[r][c] = turned[r][0] * ride[c][0] + turned[r][1] * ride[c][1] + turned[r][2] * ride[c][2];

                // step in ride-local units: world coords never enter the difference
                const float step[3] = { then.m[0][3] - now.m[0][3], then.m[1][3] - now.m[1][3], then.m[2][3] - now.m[2][3] };
                for (int a = 0; a < 3; ++a) {
                    out->center[a]     = world.m[a][3];
                    out->centerThen[a] = world.m[a][3] + ride[a][0] * step[0] + ride[a][1] * step[1] + ride[a][2] * step[2];
                }
            }
        }

        // weapon first: overflow never costs gun a slot
        inline void Publish(int frame)
        {
            State& s = S();

            const int ready = s.ready.load(std::memory_order_relaxed);
            const int next  = (ready == 0) ? 1 : 0;

            Set& out = s.published[next];

            int count = 0;
            for (int i = 0; i < s.weaponCount && count < kMaxProxies; ++i) out.proxy[count++] = s.weaponProxy[i];
            for (int i = 0; i < s.otherCount  && count < kMaxProxies; ++i) out.proxy[count++] = s.otherProxy[i];

            out.count  = count;
            out.frame  = frame;
            out.weapon = (s.weaponCount < count) ? s.weaponCount : count;
            out.span   = s.span;

            s.ready.store(next, std::memory_order_release);
        }

        // AngleMatrix (mathlib): cols fwd/left/up; only compared to itself, convention cancels
        inline void AngleMatrix(const float ang[3], float out[3][3])
        {
            const float k = 3.14159265f / 180.f;
            const float sp = sinf(ang[0] * k), cp = cosf(ang[0] * k);
            const float sy = sinf(ang[1] * k), cy = cosf(ang[1] * k);
            const float sr = sinf(ang[2] * k), cr = cosf(ang[2] * k);

            out[0][0] = cp * cy;                 out[1][0] = cp * sy;                 out[2][0] = -sp;
            out[0][1] = sr * sp * cy - cr * sy;  out[1][1] = sr * sp * sy + cr * cy;  out[2][1] = sr * cp;
            out[0][2] = cr * sp * cy + sr * sy;  out[1][2] = cr * sp * sy - sr * cy;  out[2][2] = cr * cp;
        }

        // game memory reads isolated: __try can't share frame w/ destructors (C2712)
        __declspec(noinline) inline bool ReadDraw(const void* pState, const void* pInfo,
                                                  int& boneCount, const void*& model,
                                                  float ride[3][3], float rideOrigin[3])
        {
            __try {
                const void* hdr = *reinterpret_cast<const void* const*>(pState);
                if (reinterpret_cast<uintptr_t>(hdr) < 0x10000) return false;

                boneCount = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(hdr) + kStudioNumBones);
                if (boneCount <= 0 || boneCount > kMaxBones) return false;

                const uint8_t* info = reinterpret_cast<const uint8_t*>(pInfo);

                model = *reinterpret_cast<const void* const*>(info + kMriModel);
                if (reinterpret_cast<uintptr_t>(model) < 0x10000) return false;

                // pose these bones were built from, here only. pModelToWorld preferred (renderer's
                // own), origin/angles fallback.
                const float* m2w = *reinterpret_cast<const float* const*>(info + kMriModelToWorld);

                if (reinterpret_cast<uintptr_t>(m2w) >= 0x10000) {
                    for (int r = 0; r < 3; ++r) {
                        for (int c = 0; c < 3; ++c) ride[r][c] = m2w[r * 4 + c];
                        rideOrigin[r] = m2w[r * 4 + 3];
                    }
                } else {
                    const float* o = reinterpret_cast<const float*>(info + kMriOrigin);
                    const float* a = reinterpret_cast<const float*>(info + kMriAngles);
                    const float angles[3] = { a[0], a[1], a[2] };
                    AngleMatrix(angles, ride);
                    rideOrigin[0] = o[0]; rideOrigin[1] = o[1]; rideOrigin[2] = o[2];
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
            return true;
        }

        __declspec(noinline) inline bool CopyBones(const void* pBones, Mat34* out, int boneCount)
        {
            __try {
                memcpy(out, pBones, sizeof(Mat34) * (size_t)boneCount);
            } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
            return true;
        }
    } // namespace detail

    // Gun draws only between post slot (viewrender.cpp:2157) and ViewDrawFade (2185). Anything else w/ a
    // weapon path at entity -1 (ragdoll weapon, client prop, model panel) would eat the gun's ten slots.
    inline void SetViewmodelPass(bool open) { detail::S().window.store(open, std::memory_order_relaxed); }

    // DME detour, once per first-person part per frame. weapon = c_ attachment (entity_index -1)
    // vs v_models/_arms stack. time = game clock of this frame, shutter = seconds.
    inline void Collect(const void* pState, const void* pInfo, const void* pBones,
                        bool weapon, int frame, double time, double shutter)
    {
        if (!pState || !pInfo || !pBones) return;

        detail::State& s = detail::S();
        if (!s.window.load(std::memory_order_relaxed)) return;

        int         boneCount = 0;
        const void* model     = nullptr;
        float       ride[3][3] = {};
        float       rideOrigin[3] = {};

        if (!detail::ReadDraw(pState, pInfo, boneCount, model, ride, rideOrigin)) return;

        // new frame: last list already published
        if (frame != s.frame) {
            s.frame       = frame;
            s.weaponCount = 0;
            s.otherCount  = 0;
            s.span        = 0.f;
        }

        detail::Slot* slot = nullptr;
        for (auto& e : s.slot) {
            if (e.model == model) { slot = &e; break; }
        }

        if (!slot) {
            slot = &s.slot[0];
            for (auto& e : s.slot)
                if (e.frame < slot->frame) slot = &e;

            slot->model    = model;
            slot->frame    = -1;
            slot->bones    = 0;
            slot->picks    = 0;
            slot->filled   = 0;
            slot->weapon   = weapon;
        }

        // same part twice in a frame: one measurement, else frame vs itself
        if (slot->frame == frame) return;

        static Mat34 s_now[kMaxBones];   // draw thread only; 36KB off the stack
        if (!detail::CopyBones(pBones, s_now, boneCount)) return;

        // new skeleton (first sight / lod change): pick once
        if (slot->picks <= 0 || slot->bones != boneCount) {
            detail::Choose(*slot, s_now, boneCount);
            slot->filled = 0;
        }
        // missed frame: pose path unknown in between
        if (slot->frame != frame - 1) slot->filled = 0;

        // ride^T * bone, translation relative to gun origin (world size never reaches the rounding)
        Mat34 local[kMaxProxies];
        for (int i = 0; i < slot->picks; ++i) {
            const Mat34& b = s_now[slot->pick[i]];
            const float away[3] = { b.m[0][3] - rideOrigin[0], b.m[1][3] - rideOrigin[1], b.m[2][3] - rideOrigin[2] };
            for (int r = 0; r < 3; ++r) {
                for (int c = 0; c < 3; ++c)
                    local[i].m[r][c] = ride[0][r] * b.m[0][c] + ride[1][r] * b.m[1][c] + ride[2][r] * b.m[2][c];
                local[i].m[r][3] = ride[0][r] * away[0] + ride[1][r] * away[1] + ride[2][r] * away[2];
            }
        }
        if (slot->filled > 0 && detail::Popped(*slot, local)) slot->filled = 0;

        slot->head = (slot->head + 1) % kHistory;
        memcpy(slot->pose[slot->head], local, sizeof(Mat34) * (size_t)slot->picks);
        slot->time[slot->head] = time;
        if (slot->filled < kHistory) ++slot->filled;

        // filled 1 = identity proxies: list keeps its shape, gun just sharp
        detail::Emit(*slot, s_now, ride, shutter);

        slot->bones = boneCount;
        slot->frame = frame;

        // publish after EVERY part (no end-of-frame callback); all parts draw before gun pass
        if (s.weaponCount > 0 || s.otherCount > 0) detail::Publish(frame);
    }

    // copy: draws run on matsys thread when queued
    inline Set Read()
    {
        detail::State& s = detail::S();
        const int ready = s.ready.load(std::memory_order_acquire);
        if (ready < 0) return Set{};
        return s.published[ready];
    }

    // map change recycles model_t addresses: forget slots or stale pose pairs w/ new skeleton
    inline void Flush()
    {
        detail::State& s = detail::S();
        for (auto& e : s.slot) { e.model = nullptr; e.frame = -1; e.picks = 0; e.filled = 0; }
        s.weaponCount = 0;
        s.otherCount  = 0;
        s.frame       = -1;
        s.ready.store(-1, std::memory_order_release);
    }
} // namespace FbBones
