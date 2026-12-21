#pragma once
// Skinchanger pieces with no engine in them -- tests/skins_test.cpp runs these.
#include <cstring>
#include "data/skindata.h"   // SkinCfg

// Bounded copy into a name tag buffer; null = "". Cuts at a byte, never past the 0.
inline void SkinPure_CopyName(char (&out)[kNameTagLen], const char* in)
{
    int i = 0;
    if (in) for (; i + 1 < kNameTagLen && in[i]; ++i) out[i] = in[i];
    out[i] = 0;
}

// What a config edit costs to show. Skin_Apply re-stamps every attribute every frame, so a value
// the game reads per bind (sheen row, kill effect, stat clock count, spell flags) shows on the
// next frame by itself. Anything the client only reads when it BUILDS the weapon -- def index,
// paint composite, material override, particles, attachment models -- needs the weapon rebuilt,
// i.e. a cl_fullupdate. So does taking an attribute away: SetRuntimeAttributeValue can only add
// or overwrite, the list keeps the old value until the server resends it.
enum SkinChange : unsigned {
    SC_None    = 0,
    SC_Rebuild = 1u << 0,   // cl_fullupdate
    SC_Typed   = 1u << 1,   // a typed / dragged field: wait for the edit to settle first
    SC_Fest    = 1u << 2,   // festivizer switched on: one attachment rebuild, no full update
};

// The sheen row Skin_Apply writes (attr 2014): custom color with no sheen picked uses row 1.
inline int SkinPure_SheenIdx(const SkinCfg& c)
{
    if (c.ksTier < 2) return 0;
    if (c.ksSheen > 0) return c.ksSheen;
    return c.ksCustomColor ? 1 : 0;
}

// Quality of the backpack copy (econ_item_constants.h: 5 unusual, 6 unique, 11 strange, 15
// decorated weapon). TF2's own rules: every australium is strange, a stat clock makes a strange,
// unusual outranks both (the name then reads "Strange Unusual", econ_item_description.cpp:809),
// a painted weapon with none of those is a Decorated Weapon.
inline int SkinPure_InvQuality(const SkinCfg& c)
{
    if (c.unusual > 0)                           return 5;
    if (c.statClock || c.strange || c.australium) return 11;
    if (c.paintKitId > 0 || c.weaponSkinDef > 0) return 15;
    return 6;
}

// Quality a REAL item shows once our config is laid over it: it keeps its own (a strange stays
// strange, a genuine stays genuine) unless ours outranks a plain one. Unusual over a strange
// with kills reads "Strange Unusual".
inline int SkinPure_MergeQuality(int real, int ours)
{
    if (ours == 5) return 5;
    if (ours == 11 && (real == 6 || real == 15)) return 11;
    if (ours == 15 && real == 6) return 15;
    return real;
}

// ---- patching a real item's attribute rows -------------------------------------------------
// CEconItemCustomData::m_vecAttributes rows: 16 bytes, def u16 @0, value @8 (float or int bits
// for every def we write; pointer-valued rows are the item's own and are never touched).
struct AttrRows { uint8_t* rows; int* count; int cap; };
inline int      Rows_Find(const AttrRows& a, uint16_t def)
{
    for (int i = 0; i < *a.count; ++i) if (*reinterpret_cast<uint16_t*>(a.rows + i * 16) == def) return i;
    return -1;
}
inline uint32_t Rows_Get(const AttrRows& a, int i)             { return *reinterpret_cast<uint32_t*>(a.rows + i * 16 + 8); }
inline void     Rows_Set(const AttrRows& a, int i, uint32_t v) { *reinterpret_cast<uint32_t*>(a.rows + i * 16 + 8) = v; }

// One row we own or overrode. had = the item had this def before us (saved = its value);
// wrote = what we last put there. A value that is no longer `wrote` was written by the GC
// (CEconItem::operator= overwrites per def), and the GC's value wins from then on.
struct PatchRow   { uint16_t def; bool had; uint32_t saved, wrote; };
struct PatchState { PatchRow r[32]; int n = 0; };

// Undo one row. Returns true if the rows changed.
inline bool SkinPure_PatchUndoRow(const AttrRows& a, const PatchRow& t)
{
    const int i = Rows_Find(a, t.def);
    if (i < 0 || Rows_Get(a, i) != t.wrote) return false;   // gone, or the GC's now: leave it
    if (t.had) { Rows_Set(a, i, t.saved); return t.saved != t.wrote; }
    memmove(a.rows + i * 16, a.rows + (i + 1) * 16, (size_t)(*a.count - i - 1) * 16);
    --*a.count;
    return true;
}

// Rows the item still lacks out of `want` (what Apply would append).
inline int SkinPure_PatchNeed(const AttrRows& a, const uint16_t* defs, int nWant)
{
    int need = 0;
    for (int k = 0; k < nWant; ++k) if (Rows_Find(a, defs[k]) < 0) ++need;
    return need;
}

// Lay `want` over the item's rows: overwrite or append, undo rows we no longer want. The caller
// guarantees room (cap >= count + SkinPure_PatchNeed). Returns rows changed.
inline int SkinPure_PatchApply(const AttrRows& a, PatchState& st, const uint16_t* defs, const uint32_t* vals, int nWant)
{
    int changed = 0;
    for (int j = 0; j < st.n; ) {   // dropped from the config: give the row back
        bool keep = false;
        for (int k = 0; k < nWant && !keep; ++k) keep = (defs[k] == st.r[j].def);
        if (keep) { ++j; continue; }
        changed += SkinPure_PatchUndoRow(a, st.r[j]) ? 1 : 0;
        st.r[j] = st.r[--st.n];
    }
    for (int k = 0; k < nWant; ++k) {
        PatchRow* t = nullptr;
        for (int j = 0; j < st.n; ++j) if (st.r[j].def == defs[k]) t = &st.r[j];
        int i = Rows_Find(a, defs[k]);
        if (!t) {
            if (st.n >= 32) continue;
            t = &st.r[st.n++];
            *t = { defs[k], i >= 0, i >= 0 ? Rows_Get(a, i) : 0u, 0u };
        } else if (i >= 0 && Rows_Get(a, i) != t->wrote) {
            t->had = true; t->saved = Rows_Get(a, i);         // the GC wrote it since
        }
        if (i < 0) {
            if (*a.count >= a.cap) continue;
            i = (*a.count)++;
            memset(a.rows + i * 16, 0, 16);
            *reinterpret_cast<uint16_t*>(a.rows + i * 16) = defs[k];
            t->had = false;   // row gone (data rebuilt): it is ours again
            ++changed;
        } else if (Rows_Get(a, i) != vals[k]) ++changed;
        Rows_Set(a, i, vals[k]);
        t->wrote = vals[k];
    }
    return changed;
}

// Undo every row. Returns rows changed.
inline int SkinPure_PatchRestore(const AttrRows& a, PatchState& st)
{
    int changed = 0;
    for (int j = 0; j < st.n; ++j) changed += SkinPure_PatchUndoRow(a, st.r[j]) ? 1 : 0;
    st.n = 0;
    return changed;
}

// ---- name tags: item id -> name (hats_inv.cpp, CEconItem::GetCustomName hook) ----------------
// Set: "" removes the row. true = the name that id shows changed, so the caller re-announces
// the item (SOUpdated) and its panels rebuild the name line. Full table = no tag (real name).
template <int N>
struct NameTagTable {
    struct Row { uint64_t id; char name[kNameTagLen]; };
    Row rows[N] = {};
    int n = 0;

    const char* Find(uint64_t id) const
    {
        for (int i = 0; i < n; ++i) if (rows[i].id == id) return rows[i].name;
        return nullptr;
    }
    bool Set(uint64_t id, const char* name)
    {
        char v[kNameTagLen];
        SkinPure_CopyName(v, name);
        int i = 0;
        while (i < n && rows[i].id != id) ++i;
        if (!v[0]) {
            if (i == n) return false;
            rows[i] = rows[--n];
            return true;
        }
        if (i < n) {
            if (strcmp(rows[i].name, v) == 0) return false;
            memcpy(rows[i].name, v, sizeof(v));
            return true;
        }
        if (n == N) return false;
        rows[n].id = id;
        memcpy(rows[n].name, v, sizeof(v));
        ++n;
        return true;
    }
};

inline unsigned SkinPure_Classify(const SkinCfg& was, const SkinCfg& now)
{
    if (was.enabled != now.enabled) return SC_Rebuild;
    if (!now.enabled) return SC_None;   // edits to a disabled weapon show nothing

    unsigned r = SC_None;
    // Read once, when the weapon is built.
    if (was.weaponSkinDef != now.weaponSkinDef || was.reskinDef != now.reskinDef
        || was.reskinStyle != now.reskinStyle  || was.festive    != now.festive
        || was.australium  != now.australium   || was.statClock  != now.statClock
        || was.unusual     != now.unusual      || was.strange    != now.strange)
        r |= SC_Rebuild;
    // Same, but typed or dragged: one per keystroke / drag frame would be a full update each.
    if (was.paintKitId != now.paintKitId || was.pattern != now.pattern || was.wear != now.wear)
        r |= SC_Rebuild | SC_Typed;

    // Killstreak: live while the attribute stays on, rebuild when it goes away.
    if (was.ksTier != now.ksTier && now.ksTier == 0) r |= SC_Rebuild;
    {
        const int s0 = SkinPure_SheenIdx(was), s1 = SkinPure_SheenIdx(now);
        if (s0 != s1 && s1 == 0) r |= SC_Rebuild;
    }
    {
        const int e0 = (was.ksTier == 3) ? was.ksEffect : 0;
        const int e1 = (now.ksTier == 3) ? now.ksEffect : 0;
        if (e0 != e1 && e1 == 0) r |= SC_Rebuild;
    }
    // A spell bit cleared.
    if (was.spellFlags & ~now.spellFlags) r |= SC_Rebuild;
    // Festivizer: on = the lights' own rebuild, off = the attribute has to come off the list.
    if (was.festivized != now.festivized) r |= now.festivized ? SC_Fest : SC_Rebuild;
    return r;
}
