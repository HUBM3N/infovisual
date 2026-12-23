#pragma once
// "Remove sun": env_sun = C_Sun, holds two CGlowOverlay (core + glow). m_bActivated 0 on both = the overlay
// list skips them (sdk glow_overlay.cpp DrawOverlays). Engine-free (tests/sunremove_test.cpp).
// Layout = sdk glow_overlay.h, checked in client.dll 27429267: HDRColorScale proxy writes ent+0x878 / +0x950,
// m_clrOverlay netvar 0x970 -> overlays at 0x7C0 / 0x898, 0xD8 each.
#include <cstdint>
#include <cstring>

namespace sunrm {

inline constexpr int k_ovSize      = 0xD8;   // sizeof(C_SunGlowOverlay); the two end at netvar m_clrOverlay
inline constexpr int k_ovDirFlag   = 0x14;   // bool  m_bDirectional
inline constexpr int k_ovDir       = 0x18;   // float m_vDirection[3]
inline constexpr int k_ovInSky     = 0x24;   // bool  m_bInSky
inline constexpr int k_ovSprites   = 0xB0;   // int   m_nSprites
inline constexpr int k_ovActivated = 0xC2;   // short m_bActivated

// Sun overlay after OnDataChanged: directional, in sky, 1 sprite, direction = the networked one.
// Layout moved by a TF2 update = no match = no write.
inline bool OverlayOk(const uint8_t* ov, const uint8_t* dir)
{
    int16_t act; int32_t n;
    memcpy(&act, ov + k_ovActivated, 2);
    memcpy(&n, ov + k_ovSprites, 4);
    return ov[k_ovDirFlag] == 1 && ov[k_ovInSky] == 1 && n == 1 && (act == 0 || act == 1)
        && memcmp(ov + k_ovDir, dir, 12) == 0;
}

// ent = C_Sun; offClr / offDir = netvar offsets of m_clrOverlay / m_vDirection. False = nothing written.
inline bool SetDrawn(uint8_t* ent, int offClr, int offDir, bool drawn)
{
    uint8_t* core = ent + offClr - 2 * k_ovSize;
    uint8_t* glow = ent + offClr - k_ovSize;
    if (!OverlayOk(core, ent + offDir) || !OverlayOk(glow, ent + offDir)) return false;
    const int16_t v = drawn ? 1 : 0;
    memcpy(core + k_ovActivated, &v, 2);
    memcpy(glow + k_ovActivated, &v, 2);
    return true;
}

} // namespace sunrm
