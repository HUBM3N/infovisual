#pragma once
// "CRITICAL HIT!" recolor: writes the colour into crit_text's own particle definition (crit.pcf: spawns green,
// fades to red). The old way modulated material effects/crit, which only multiplies onto that green / red.
// Engine-free (tests/critcolor_test.cpp). Offsets read off client.dll, tools/check_vtables.py pins them.
#include <cstdint>
#include <cstring>

namespace critcol {

inline constexpr int k_effCollection = 0x20;    // CNewParticleEffect -> CParticleCollection (ctor)
inline constexpr int k_colDef        = 0x58;    // CParticleCollection::m_pDef (GetName)
inline constexpr int k_defOps        = 0x248;   // CParticleSystemDefinition::m_Operators, count +0x10
inline constexpr int k_defInits      = 0x288;   // m_Initializers
inline constexpr int k_initColors    = 0x38;    // C_INIT_RandomColor: float min[3], max[3] (0..1)
inline constexpr int k_fadeColor     = 0x3c;    // C_OP_ColorInterpolate: float fade[3]

// MSVC x64 RTTI: is obj's class exactly this one. Layout moved by a TF2 update = no match = no write.
inline bool IsClass(const void* obj, const char* mangled)
{
    const uintptr_t col = (*reinterpret_cast<const uintptr_t* const*>(obj))[-1];
    const auto* c = reinterpret_cast<const uint32_t*>(col);   // sig, offset, cdOffset, type rva, class rva, self rva
    return c[0] == 1 && strcmp(reinterpret_cast<const char*>(col - c[5] + c[3] + 0x10), mangled) == 0;
}

struct Def
{
    uint8_t* def = nullptr;
    float *init = nullptr, *fade = nullptr;   // inside the two operators
    float saved[9]{};                         // the game's own: init min, init max, fade

    static uint8_t* Find(uint8_t* def, int vec, const char* mangled)
    {
        uint8_t** mem = *reinterpret_cast<uint8_t***>(def + vec);
        const int n = *reinterpret_cast<int*>(def + vec + 0x10);
        for (int i = 0; mem && i < n && n <= 64; ++i)
            if (mem[i] && IsClass(mem[i], mangled)) return mem[i];
        return nullptr;
    }
    // effect = a live crit_text. True = this definition is held (new or already).
    bool Capture(uint8_t* effect)
    {
        uint8_t* d = *reinterpret_cast<uint8_t**>(effect + k_effCollection + k_colDef);
        if (!d) return false;
        if (d == def) return true;
        uint8_t* i = Find(d, k_defInits, ".?AVC_INIT_RandomColor@@");
        uint8_t* o = Find(d, k_defOps, ".?AVC_OP_ColorInterpolate@@");
        if (!i) return false;   // fade can be missing (custom pcf), spawn colour cannot
        def = d;
        init = reinterpret_cast<float*>(i + k_initColors);
        fade = o ? reinterpret_cast<float*>(o + k_fadeColor) : nullptr;
        memcpy(saved, init, 24);
        if (fade) memcpy(saved + 6, fade, 12);
        return true;
    }
    void Set(const float* c)
    {
        if (!def) return;
        memcpy(init, c, 12);
        memcpy(init + 3, c, 12);
        if (fade) memcpy(fade, c, 12);
    }
    void Restore()   // the game's colours back, then forget the pointers
    {
        if (!def) return;
        memcpy(init, saved, 24);
        if (fade) memcpy(fade, saved + 6, 12);
        *this = Def{};
    }
};

} // namespace critcol
