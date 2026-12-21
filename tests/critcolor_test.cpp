// Gate test for the crit particle recolor (src/features/world/critcolor.h): fake crit_text definition, real MSVC RTTI.
// Build + run: cmake --build build --config Release --target critcolor_test && build\Release\critcolor_test.exe
#include "../src/features/world/critcolor.h"
#include <cstddef>
#include <cstdio>

// same names + `class` tag as client.dll = same RTTI strings
class CParticleOperatorInstance { public: virtual ~CParticleOperatorInstance() {} char pad[0x30]{}; };
class C_INIT_RandomColor : public CParticleOperatorInstance { public: float mn[3]{ 0, 1, .118f }, mx[3]{ 0, 1, .118f }; };
class C_INIT_RandomColorOther : public C_INIT_RandomColor {};
class C_OP_ColorInterpolate : public CParticleOperatorInstance { public: unsigned col = 0; float fade[3]{ 1, 0, 0 }; };

static int s_fail = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); ++s_fail; } } while (0)
static bool Is(const float* f, float r, float g, float b) { return f[0] == r && f[1] == g && f[2] == b; }
template <class T> static void Put(uint8_t* p, int off, T v) { memcpy(p + off, &v, sizeof v); }

int main()
{
    CParticleOperatorInstance plain; C_INIT_RandomColorOther other; C_INIT_RandomColor init; C_OP_ColorInterpolate fade;
    void* inits[] = { &plain, nullptr, &other, &init };
    void* ops[]   = { &plain, &fade };
    alignas(16) static uint8_t def[0x400], def2[0x400], eff[0x100];
    Put(def, critcol::k_defInits, &inits[0]); Put(def, critcol::k_defInits + 0x10, 4);
    Put(def, critcol::k_defOps, &ops[0]);     Put(def, critcol::k_defOps + 0x10, 2);
    Put(eff, critcol::k_effCollection + critcol::k_colDef, &def[0]);
    CHECK((char*)init.mn - (char*)&init == critcol::k_initColors && (char*)fade.fade - (char*)&fade == critcol::k_fadeColor);

    critcol::Def d;
    const float blue[3] = { .1f, .2f, 1.f }, pink[3] = { 1.f, .4f, .8f };
    d.Set(blue);                                   // nothing held yet: no-op
    CHECK(d.Capture(eff));
    d.Set(blue);
    CHECK(Is(init.mn, .1f, .2f, 1.f) && Is(init.mx, .1f, .2f, 1.f) && Is(fade.fade, .1f, .2f, 1.f));   // colour = ours, not green * ours
    CHECK(Is(other.mn, 0, 1, .118f));              // only the exact class
    CHECK(d.Capture(eff));                         // same def again must not save OUR colour as the game's
    d.Set(pink);
    CHECK(Is(init.mx, 1.f, .4f, .8f));
    d.Restore();
    CHECK(Is(init.mn, 0, 1, .118f) && Is(init.mx, 0, 1, .118f) && Is(fade.fade, 1, 0, 0) && !d.def);

    Put(def, critcol::k_defOps + 0x10, 1);         // no fade op
    CHECK(d.Capture(eff)); d.Set(blue); CHECK(Is(init.mn, .1f, .2f, 1.f) && Is(fade.fade, 1, 0, 0)); d.Restore();
    Put(eff, critcol::k_effCollection + critcol::k_colDef, &def2[0]);
    CHECK(!d.Capture(eff) && !d.def);              // empty def
    Put(eff, critcol::k_effCollection + critcol::k_colDef, (void*)nullptr);
    CHECK(!d.Capture(eff));
    printf("%s\n", s_fail ? "FAILED" : "PASSED");
    return s_fail;
}
