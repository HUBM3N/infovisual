// Gate test for Remove sun (src/features/world/sun_remove.h): sdk glow_overlay.h / c_sun.h layout rebuilt, MSVC x64.
// Build + run: cmake --build build --config Release --target sunremove_test && build\Release\sunremove_test.exe
#include "../src/features/world/sun_remove.h"
#include <cstdio>

struct Vec { float x, y, z; };
struct CGlowSprite { Vec col; float h, v; void* mat; };
class CGlowOverlay {
public:
    virtual ~CGlowOverlay() {}
    virtual bool Update() { return true; }
    Vec   m_vPos{};
    bool  m_bDirectional = false;
    Vec   m_vDirection{ 9, 9, 9 };          // ctor leaves it unset
    bool  m_bInSky = false;
    float m_skyObstructionScale = 1;
    CGlowSprite m_Sprites[4]{};
    int   m_nSprites = 0;
    float m_flProxyRadius = 2, m_flHDRColorScale = 1, m_flGlowObstructionScale = 0;
    bool  m_bCacheGlowObstruction = false, m_bCacheSkyObstruction = false;
    short m_bActivated = 0;
    unsigned short m_ListIndex = 0xFFFF;
    int   m_queryHandle = 0;
};
class C_SunGlowOverlay : public CGlowOverlay { public: bool m_bModulateByDot = false; };
struct FakeSun {
    char base[0x7C0]{};                     // C_BaseEntity, size from client.dll
    C_SunGlowOverlay core, glow;
    unsigned clrOverlay = 0; int size = 0, overlaySize = 0;
    Vec dir{ .3f, -.5f, .8f };
    bool on = true;
};

static int s_fail = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); ++s_fail; } } while (0)
#define OFF(obj, m) int((char*)&(obj).m - (char*)&(obj))

static void DataChanged(FakeSun& s)        // what C_Sun's ctor + OnDataChanged leave behind
{
    C_SunGlowOverlay* both[] = { &s.core, &s.glow };
    for (C_SunGlowOverlay* o : both) {
        o->m_bDirectional = o->m_bInSky = true;
        o->m_vDirection = s.dir; o->m_nSprites = 1;
        o->m_bActivated = s.on; o->m_ListIndex = 3;
    }
}

int main()
{
    static FakeSun s;
    uint8_t* ent = (uint8_t*)&s;
    const int clr = OFF(s, clrOverlay), dir = OFF(s, dir);

    // sdk layout == the header's numbers == what client.dll's code uses
    CHECK(sizeof(C_SunGlowOverlay) == sunrm::k_ovSize);
    CHECK(OFF(s.core, m_bDirectional) == sunrm::k_ovDirFlag && OFF(s.core, m_vDirection) == sunrm::k_ovDir);
    CHECK(OFF(s.core, m_bInSky) == sunrm::k_ovInSky && OFF(s.core, m_nSprites) == sunrm::k_ovSprites);
    CHECK(OFF(s.core, m_bActivated) == sunrm::k_ovActivated);
    CHECK(OFF(s, core.m_flHDRColorScale) == 0x878 && OFF(s, glow.m_flHDRColorScale) == 0x950);   // HDRColorScale proxy
    CHECK(clr == 0x970 && dir == 0x97c && OFF(s, on) == 0x988);                                  // DT_Sun netvars

    // before the first OnDataChanged: not a sun overlay yet, hands off
    CHECK(!sunrm::SetDrawn(ent, clr, dir, false));

    DataChanged(s);
    CHECK(sunrm::SetDrawn(ent, clr, dir, false) && s.core.m_bActivated == 0 && s.glow.m_bActivated == 0);
    CHECK(sunrm::SetDrawn(ent, clr, dir, false));                      // held: still matches while off
    CHECK(sunrm::SetDrawn(ent, clr, dir, true) && s.core.m_bActivated == 1 && s.glow.m_bActivated == 1);
    CHECK(s.core.m_ListIndex == 3 && s.core.m_queryHandle == 0 && s.glow.m_bModulateByDot == false);   // neighbours untouched

    // one overlay off-layout: neither is written
    s.glow.m_vDirection.z = .81f;
    CHECK(!sunrm::SetDrawn(ent, clr, dir, false) && s.core.m_bActivated == 1 && s.glow.m_bActivated == 1);
    s.glow.m_vDirection = s.dir; s.core.m_nSprites = 2;
    CHECK(!sunrm::SetDrawn(ent, clr, dir, false) && s.glow.m_bActivated == 1);
    s.core.m_nSprites = 1; s.core.m_bActivated = 7;
    CHECK(!sunrm::SetDrawn(ent, clr, dir, false) && s.core.m_bActivated == 7);

    printf(s_fail ? "sunremove_test: %d FAILED\n" : "sunremove_test: all passed\n", s_fail);
    return s_fail ? 1 : 0;
}
