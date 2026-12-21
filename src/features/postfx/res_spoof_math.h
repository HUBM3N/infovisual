#pragma once
// Resolution spoofer + aspect ratio maths, pure (tests/res_spoof_test.cpp). From botox-tf2
// hacks/screen/res_spoof_math.h + aspect_stretch_math.h, minus the hud / crosshair / net graph gates.
#include <algorithm>
#include <cmath>

namespace rsp {

struct Vars
{
    bool  spoof = false, stretch = true;   // "resolution spoofer", "stretch to fill"
    int   width = 1024, height = 768;      // the spoofed res
    bool  aspectEnable = false;            // "aspect ratio"
    float aspectRatio = 1.777778f;
    bool  eject = false;
    int   screenW = 0, screenH = 0;        // back buffer seen by the last pass, 0 = not known yet
};

inline bool Enabled(const Vars& v) { return v.spoof && !v.eject; }

// the res's line count; stretch off = that line count at the screen's own shape (square pixels)
inline void TargetSize(const Vars& v, int screenW, int screenH, int& w, int& h)
{
    h = std::clamp(v.height, 32, std::max(screenH, 32));
    const int wanted = v.stretch || screenH <= 0 ? v.width
                                                 : (int)std::lround((double)h * screenW / screenH);
    w = std::clamp(wanted, 32, std::max(screenW, 32));
}

// a target not smaller than the screen = nothing to crunch
inline bool CrunchesScreen(int w, int h, int screenW, int screenH) { return !(w >= screenW && h >= screenH); }

// the pass will crunch this screen (unknown screen = assume it will)
inline bool Crunches(const Vars& v)
{
    if (!Enabled(v)) return false;
    if (v.screenW <= 0 || v.screenH <= 0) return true;
    int w = 0, h = 0;
    TargetSize(v, v.screenW, v.screenH, w, h);
    return CrunchesScreen(w, h, v.screenW, v.screenH);
}

inline bool StretchRes(const Vars& v) { return Enabled(v) && v.stretch && Crunches(v); }

// r_aspectratio wanted: a stretched res takes the res shape (a 4:3 res fills a 16:9 screen like a real
// stretched monitor), else the aspect row. 0 = leave the engine's own. Returned, never an out param: the old
// Apply(Wanted(ar), ar) read ar before the call filled it, so the cvar was held at 0 and nothing moved.
inline float AspectWanted(const Vars& v)
{
    if (StretchRes(v)) return std::clamp(float(std::max(v.width, 32)) / float(std::max(v.height, 32)), 0.5f, 4.f);
    if (v.aspectEnable && !v.eject) return std::clamp(v.aspectRatio, 0.5f, 4.f);   // the slider range
    return 0.f;
}

// CViewSetup::m_flAspectRatio as the passes use it: the engine's own value when sane (> 0 means
// r_aspectratio or its screen shape), else the frame's width / height
inline float ViewAspect(float viewAspect, float width, float height)
{
    if (viewAspect > 0.2f && viewAspect < 8.f) return viewAspect;
    return height > 0.f ? width / height : 1.777778f;
}

struct Res { int w, h; const char* aspect; };
inline constexpr Res k_resolutions[] = {
    { 1920, 1440, "4:3" },  { 1920, 1080, "16:9" }, { 1680, 1050, "16:10" }, { 1600, 1200, "4:3" },
    { 1600, 900, "16:9" },  { 1440, 1080, "4:3" },  { 1440, 900, "16:10" },  { 1366, 768, "16:9" },
    { 1280, 1024, "5:4" },  { 1280, 960, "4:3" },   { 1280, 800, "16:10" },  { 1280, 720, "16:9" },
    { 1200, 900, "4:3" },   { 1152, 864, "4:3" },   { 1024, 768, "4:3" },    { 1024, 576, "16:9" },
    { 960, 720, "4:3" },    { 960, 540, "16:9" },   { 800, 600, "4:3" },     { 640, 480, "4:3" },
};

} // namespace rsp
