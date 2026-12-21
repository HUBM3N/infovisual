#include "looks.h"
#include "screenfx.h"
#include "features/shaders/fx_looks.h"

#include <algorithm>
#include <math.h>

// Draw order. Shader index = LOOK in fx_looks.hlsl, kill effects are 0..7 by style.
enum { S_RAYS = 8, S_PSYCHE, S_RAIN, S_NVG, S_THERMAL, S_CRT, S_COUNT };
static_assert(S_COUNT == sizeof(k_fxLooks) / sizeof(k_fxLooks[0]) && S_RAYS == k_nKillFx, "LOOK numbers");

static IDirect3DPixelShader9* s_ps[S_COUNT]{};
static bool                   s_refused[S_COUNT]{};
static IDirect3DTexture9*     s_tex  = nullptr;   // frame copy for every look after the first
static IDirect3DSurface9*     s_surf = nullptr;

// ---- kill effect clock: game thread bumps, render thread starts the run on its own frame
static std::atomic<int> s_fired{ 0 };
static std::atomic<bool>   s_killIn{ false };       // a kill since the last look, hits after it do not hide it
static std::atomic<double> s_firedAt{ -100.0 };
static int    s_seen  = 0;
static bool   s_run   = false, s_runKill = false;
static double s_start = 0.0;
static float  s_age   = 0.f, s_seed = 0.f;

static void Fire(bool kill) { if (kill) s_killIn = true; s_firedAt = AnimTime(); ++s_fired; }
void Looks_KillFx(bool kill) { if (g_killFxEnable && (kill || g_killFxOnHit)) Fire(kill); }
void Looks_KillFxTest()      { if (g_killFxEnable) Fire(true); }

static void KillFx_Step()
{
    const double now = AnimTime();   // game clock: slow motion and host_framerate recordings match
    const float  dur = std::clamp(g_killFxDuration, 0.1f, 5.f);
    if (s_run) { s_age = (float)(now - s_start); if (s_age < 0.f || s_age >= dur) s_run = false; }
    const int fired = s_fired;
    if (fired == s_seen) return;
    const bool kill = s_killIn.exchange(false);
    if (now - s_firedAt > 0.5) { s_seen = fired; return; }   // fired while nothing drew (main menu, load): too late
    // a flamethrower hits 13 times a second: a hit never restarts a run in its first half, nor a kill's
    if (s_run && !kill && (s_runKill || s_age < dur * 0.5f)) { s_seen = fired; return; }
    s_seen = fired;
    s_run = true; s_runKill = kill; s_start = now; s_age = 0.f;
    s_seed = (float)((unsigned)fired * 2654435761u % 1000u) / 1000.f;   // two kills never look the same
}

// ---- rain: water inertia. Main thread writes, render thread reads; a torn read = one odd frame
static volatile float s_flow = 0.f, s_drift = 0.f, s_smear = 0.f, s_rush = 0.f, s_jolt = 0.f, s_rainTime = 0.f;
static std::atomic<bool> s_viewReset{ true };

void Looks_UpdateView(const void* setup)
{
    static double last = 0.0;
    static float  yaw = 0.f, pitch = 0.f, z = 0.f, fall = 0.f;
    static int    maxW = 0;
    if (!g_lensRainEnable || !setup) { s_viewReset = true; return; }
    float o[3], a[3]; int w;
    __try {   // CViewSetup offsets as in screenfx.cpp
        memcpy(&w, (const char*)setup + 16, sizeof(w));
        memcpy(o, (const char*)setup + 64, sizeof(o));
        memcpy(a, (const char*)setup + 76, sizeof(a));
    } __except (EXCEPTION_EXECUTE_HANDLER) { return; }

    const bool reset = s_viewReset.exchange(false);
    if (reset) maxW = 0;
    if (w < maxW) return;   // reflections, monitors
    maxW = w;
    const double now = AnimTime();
    const float  dt  = (float)(now - last);
    if (!reset && dt < 0.0005f && dt >= 0.f) return;   // paused, or a second view of this frame
    const float  dYaw = remainderf(a[1] - yaw, 360.f), dPitch = remainderf(a[0] - pitch, 360.f), vz = (o[2] - z) / std::max(dt, 0.0005f);
    last = now; yaw = a[1]; pitch = a[0]; z = o[2];
    if (reset || dt < 0.f || dt > 0.25f) return;   // first frame, stall

    // only flicks move drops, plain aiming does not
    const auto past = [](float rate, float stick, float full) {
        return copysignf(std::min(std::max(fabsf(rate) - stick, 0.f) / full, 1.5f), rate);
    };
    const float swing = past(dYaw / dt, 140.f, 450.f), tilt = past(dPitch / dt, 100.f, 350.f);
    // jump / fall / landing off the camera's own height: works for demos and spectating, no entity reads
    float rush = -tilt * (tilt < 0.f ? 1.4f : 0.7f) + fabsf(swing) * 0.6f, impact = 0.f;
    if (fabsf(vz) > 4000.f) fall = 0.f;                       // teleport, respawn
    else if (fabsf(vz) > 120.f) { rush += 0.9f + std::min(fabsf(vz) / 320.f, 1.6f); fall = std::max(fall, -vz); }
    else if (vz > -40.f && fall > 0.f) { impact = std::clamp(fall / 550.f, 0.25f, 1.f); fall = 0.f; }

    const float react = std::clamp(g_lensRainReact, 0.f, 2.f);
    const auto approach = [dt](float v, float target, float up, float down) {
        return v + (target - v) * (1.f - expf(-dt * (fabsf(target) > fabsf(v) ? up : down)));
    };
    s_rush  = approach(s_rush, std::clamp(rush, -0.9f, 4.f) * react, 7.f, 2.2f);
    s_smear = approach(s_smear, swing * react, 12.f, 3.f);
    s_jolt  = std::max((float)s_jolt, std::min(impact * react, 1.f)) * expf(-dt * 3.2f);
    const float boost = s_rush + 3.f * s_jolt;
    // speed is integrated: moving the slider never makes drops jump
    s_flow  = s_flow + dt * (std::clamp(g_lensRainSpeed, 0.f, 2.f) * std::max(1.f + boost, 0.08f) + 0.18f * std::max(boost, 0.f));
    s_drift = s_drift + dt * s_smear * 0.3f;
    s_rainTime = s_rainTime + dt;
}

// ---- which looks draw, in order
static int List(int (&out)[S_COUNT], bool idleKill)
{
    int n = 0;
    if (g_raysEnable && g_raysIntensity > 0.f)         out[n++] = S_RAYS;
    if (g_killFxEnable && (idleKill || s_run))         out[n++] = std::clamp(g_killFxStyle, 0, k_nKillFx - 1);
    if (g_psycheEnable)                                out[n++] = S_PSYCHE;
    if (g_lensRainEnable && g_lensRainIntensity > 0.f) out[n++] = S_RAIN;
    if (g_nvgEnable)                                   out[n++] = S_NVG;
    if (g_thermalEnable)                               out[n++] = S_THERMAL;
    if (g_crtEnable)                                   out[n++] = S_CRT;
    return n;
}

bool Looks_Wanted() { int l[S_COUNT]; return List(l, true) > 0; }

bool Looks_Active(IDirect3DDevice9* dev)
{
    KillFx_Step();
    int l[S_COUNT];
    for (int i = 0, n = List(l, true); i < n; ++i) {
        const int k = l[i];
        if (s_ps[k] || s_refused[k]) continue;
        if (FAILED(dev->CreatePixelShader(k_fxLooks[k], &s_ps[k])) || !s_ps[k]) {
            s_ps[k] = nullptr; s_refused[k] = true;
            DebugLog("looks: the card refused shader %d -- that look is off", k);
        }
    }
    const int n = List(l, false);
    for (int i = 0; i < n; ++i) if (s_ps[l[i]]) return true;
    return false;
}

static void Constants(int k, float (&c)[5][4], const D3DSURFACE_DESC& d)
{
    const float now = (float)fmod(AnimTime(), 3600.0);
    const auto set = [&](int reg, float x, float y = 0.f, float z = 0.f, float w = 0.f) {
        float* v = c[reg - 7]; v[0] = x; v[1] = y; v[2] = z; v[3] = w;
    };
    memset(c, 0, sizeof(c));
    set(7, (float)d.Width, (float)d.Height, 1.f / d.Width, 1.f / d.Height);
    switch (k) {
    case S_RAYS:
        set(8, g_raysIntensity, std::clamp(g_raysLength, 0.f, 1.f), sqrtf(std::clamp(g_raysDecay, 0.f, 1.f)), std::clamp(g_raysThreshold, 0.f, 0.99f));
        set(9, g_raysColor[0], g_raysColor[1], g_raysColor[2]);
        set(10, g_raysX, g_raysY);
        break;
    case S_PSYCHE:
        set(8, g_psycheSplit, g_psycheSplitSpeed, g_psycheSwirl, fmodf(now * g_psycheHueSpeed, 1.f) * 6.2831853f);
        set(9, g_psycheWave, g_psycheWaveCount, g_psycheMirrors >= 2 ? (float)g_psycheMirrors : 0.f, now);
        break;
    case S_RAIN:
        set(8, s_rainTime, g_lensRainIntensity, std::clamp(g_lensRainDensity / 3.f, 0.f, 1.f), s_flow);
        set(9, std::max(g_lensRainSize, 0.25f), g_lensRainFog, s_drift, std::clamp((float)s_smear, -1.5f, 1.5f));
        set(10, std::clamp(s_rush * 0.5f, 0.f, 1.f), std::clamp((float)s_jolt, 0.f, 1.f));
        break;
    case S_NVG:
        set(8, g_nvgColor[0], g_nvgColor[1], g_nvgColor[2], g_nvgTube);
        set(9, g_nvgGrain, g_nvgGlow, g_nvgGain, now);
        break;
    case S_THERMAL:
        set(8, (float)g_thermalPalette, g_thermalBlur, g_thermalGrain, now);
        break;
    case S_CRT:
        set(8, (float)std::max(g_crtPixel, 1), g_crtScanlines, (float)g_crtLines, g_crtCurve);
        set(9, g_crtMask ? 1.f : 0.f, g_crtSplit, g_crtVignette);
        break;
    default:   // kill effects
        set(8, s_age / std::clamp(g_killFxDuration, 0.1f, 5.f), std::clamp(g_killFxStrength, 0.f, 1.f), s_age, s_seed);
        set(9, g_killFxColor[0], g_killFxColor[1], g_killFxColor[2], g_killFxRainbow ? 1.f : 0.f);
        set(10, std::clamp(g_killFxGrey, 0.f, 1.f));
    }
}

void Looks_Draw(IDirect3DDevice9* dev, IDirect3DSurface9* bb, IDirect3DTexture9* scene, bool fresh, const D3DSURFACE_DESC& desc)
{
    int l[S_COUNT];
    for (int i = 0, n = List(l, false); i < n; ++i) {
        const int k = l[i];
        if (!s_ps[k]) continue;
        IDirect3DTexture9* in = scene;
        if (!fresh) {
            if (!s_surf) {   // same size as `scene`: Filters_Destroy drops both when the frame size changes
                if (FAILED(dev->CreateTexture(desc.Width, desc.Height, 1, D3DUSAGE_RENDERTARGET, desc.Format, D3DPOOL_DEFAULT, &s_tex, nullptr)) ||
                    FAILED(s_tex->GetSurfaceLevel(0, &s_surf))) {
                    static bool logged = false;
                    if (!logged) { logged = true; DebugLog("looks: frame copy failed -- only one look at a time"); }
                    if (s_tex) { s_tex->Release(); s_tex = nullptr; }
                    s_surf = nullptr;
                    return;
                }
            }
            if (FAILED(dev->StretchRect(bb, nullptr, s_surf, nullptr, D3DTEXF_NONE))) return;
            in = s_tex;
        }
        fresh = false;
        float c[5][4];
        Constants(k, c, desc);
        dev->SetTexture(0, in);
        dev->SetPixelShaderConstantF(7, c[0], 5);
        dev->SetPixelShader(s_ps[k]);
        ScreenFx_DrawQuad(dev, (int)desc.Width, (int)desc.Height);
    }
}

void Looks_Destroy()
{
    if (s_surf) { s_surf->Release(); s_surf = nullptr; }
    if (s_tex)  { s_tex->Release();  s_tex  = nullptr; }
    for (auto& p : s_ps) if (p) { p->Release(); p = nullptr; }
    s_viewReset = true;
}
