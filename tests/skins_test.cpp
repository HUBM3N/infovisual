// Gate test for the skinchanger's edit classifier (src/features/items/skins_pure.h): which menu
// edits need a cl_fullupdate, which wait for typing to settle, and which show live.
#include <cstdio>
#include "features/items/skins_pure.h"

static int s_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++s_fail; } } while (0)

static SkinCfg On() { SkinCfg c; c.enabled = true; return c; }

int main()
{
    SkinCfg a = On(), b = On();
    CHECK(SkinPure_Classify(a, b) == SC_None);

    // enable toggle always rebuilds; edits on a disabled weapon cost nothing
    b.enabled = false;                     CHECK(SkinPure_Classify(a, b) == SC_Rebuild);
    a.enabled = false; b.reskinDef = 1071; CHECK(SkinPure_Classify(a, b) == SC_None);

    // build-time fields: rebuild at once
    a = On(); b = On(); b.reskinDef = 1071;   CHECK(SkinPure_Classify(a, b) == SC_Rebuild);
    b = On(); b.weaponSkinDef = 15000;        CHECK(SkinPure_Classify(a, b) == SC_Rebuild);
    b = On(); b.unusual = 701;                CHECK(SkinPure_Classify(a, b) == SC_Rebuild);
    b = On(); b.statClock = true;             CHECK(SkinPure_Classify(a, b) == SC_Rebuild);
    b = On(); b.australium = true;            CHECK(SkinPure_Classify(a, b) == SC_Rebuild);

    // typed / dragged: rebuild, settled
    b = On(); b.wear = 0.5f;                  CHECK(SkinPure_Classify(a, b) == (SC_Rebuild | SC_Typed));
    b = On(); b.pattern = 123;                CHECK(SkinPure_Classify(a, b) == (SC_Rebuild | SC_Typed));
    b = On(); b.paintKitId = 200;             CHECK(SkinPure_Classify(a, b) == (SC_Rebuild | SC_Typed));

    // killstreak: adding / changing is live, removing rebuilds
    a = On(); b = On(); b.ksTier = 2; b.ksSheen = 3;  CHECK(SkinPure_Classify(a, b) == SC_None);
    a = b; b.ksSheen = 5;                             CHECK(SkinPure_Classify(a, b) == SC_None);
    a = b; b.ksSheen = 0;                             CHECK(SkinPure_Classify(a, b) == SC_Rebuild);
    a.ksSheen = 0; a.ksCustomColor = false; b = a; b.ksCustomColor = true;
                                                      CHECK(SkinPure_Classify(a, b) == SC_None);   // row 1 appears
    CHECK(SkinPure_Classify(b, a) == SC_Rebuild);                                                  // row 1 goes
    a = On(); a.ksTier = 2; a.ksSheen = 3; b = a; b.ksTier = 1;
                                                      CHECK(SkinPure_Classify(a, b) == SC_Rebuild); // sheen needs tier 2
    a = On(); a.ksTier = 3; a.ksEffect = 2; b = a; b.ksEffect = 4;
                                                      CHECK(SkinPure_Classify(a, b) == SC_None);
    b.ksEffect = 0;                                   CHECK(SkinPure_Classify(a, b) == SC_Rebuild);
    b = a; b.ksTier = 2;                              CHECK(SkinPure_Classify(a, b) == SC_Rebuild); // effect needs tier 3
    b = a; b.ksTier = 0;                              CHECK(SkinPure_Classify(a, b) == SC_Rebuild);
    b = a; b.ksColor[0] = 0.1f;                       CHECK(SkinPure_Classify(a, b) == SC_None);
    b = a; b.statKills = 77;                          CHECK(SkinPure_Classify(a, b) == SC_None);

    // spells: on live, off rebuild
    a = On(); b = On(); b.spellFlags = 3;             CHECK(SkinPure_Classify(a, b) == SC_None);
    CHECK(SkinPure_Classify(b, a) == SC_Rebuild);
    a.spellFlags = 1; b.spellFlags = 2;               CHECK(SkinPure_Classify(a, b) == SC_Rebuild); // 1 dropped

    // festivizer: on = attachment refresh only, off = rebuild
    a = On(); b = On(); b.festivized = true;          CHECK(SkinPure_Classify(a, b) == SC_Fest);
    CHECK(SkinPure_Classify(b, a) == SC_Rebuild);

    // sheen index mirrors KsSheenIndexFor
    SkinCfg s = On();
    s.ksTier = 1; s.ksSheen = 4;          CHECK(SkinPure_SheenIdx(s) == 0);
    s.ksTier = 2;                         CHECK(SkinPure_SheenIdx(s) == 4);
    s.ksSheen = 0;                        CHECK(SkinPure_SheenIdx(s) == 0);
    s.ksCustomColor = true;               CHECK(SkinPure_SheenIdx(s) == 1);

    // backpack copy quality (5 unusual, 6 unique, 11 strange, 15 decorated)
    SkinCfg q = On();                     CHECK(SkinPure_InvQuality(q) == 6);
    q.paintKitId = 100;                   CHECK(SkinPure_InvQuality(q) == 15);
    q.statClock = true;                   CHECK(SkinPure_InvQuality(q) == 11);
    q = On(); q.australium = true;        CHECK(SkinPure_InvQuality(q) == 11);
    q.unusual = 0;                        CHECK(SkinPure_InvQuality(q) == 11);  // 0 = no effect
    q.unusual = 701;                      CHECK(SkinPure_InvQuality(q) == 5);
    q = On(); q.weaponSkinDef = 15013;    CHECK(SkinPure_InvQuality(q) == 15);
    q.ksTier = 3;                         CHECK(SkinPure_InvQuality(q) == 15);  // killstreak alone keeps it

    // SkinCfg_Same: every field counts, including the live ones Classify ignores
    SkinCfg x = On(), y = On();           CHECK(SkinCfg_Same(x, y));
    y.statKills = 5;                      CHECK(!SkinCfg_Same(x, y));
    y = On(); y.ksSheen = 3;              CHECK(!SkinCfg_Same(x, y));
    y = On(); y.enabled = false;          CHECK(!SkinCfg_Same(x, y));

    // real item keeps its quality unless ours outranks a plain one
    CHECK(SkinPure_MergeQuality(11, 6)  == 11);   // strange + nothing
    CHECK(SkinPure_MergeQuality(11, 15) == 11);   // strange + war paint stays strange
    CHECK(SkinPure_MergeQuality(11, 5)  == 5);    // strange + unusual -> Strange Unusual
    CHECK(SkinPure_MergeQuality(6, 11)  == 11);   // unique + stat clock
    CHECK(SkinPure_MergeQuality(6, 15)  == 15);
    CHECK(SkinPure_MergeQuality(1, 11)  == 1);    // genuine stays genuine
    CHECK(SkinPure_MergeQuality(15, 11) == 11);

    // patching a real item's rows: strange kunai = 214 kills + 500 custom name (pointer row)
    {
        alignas(8) uint8_t mem[16 * 8] = {};
        int count = 0;
        AttrRows a{ mem, &count, 8 };
        auto add = [&](uint16_t d, uint32_t v) { *reinterpret_cast<uint16_t*>(mem + count * 16) = d; Rows_Set(a, count++, v); };
        add(214, 523); add(500, 0xDEAD);
        uint8_t before[16 * 8]; memcpy(before, mem, sizeof(mem));

        PatchState st;
        const uint16_t d1[] = { 2025, 2014, 214 };
        const uint32_t v1[] = { 3, 4, 7 };
        CHECK(SkinPure_PatchNeed(a, d1, 3) == 2);
        CHECK(SkinPure_PatchApply(a, st, d1, v1, 3) == 3);
        CHECK(count == 4);
        CHECK(Rows_Get(a, Rows_Find(a, 2025)) == 3 && Rows_Get(a, Rows_Find(a, 214)) == 7);
        CHECK(Rows_Get(a, Rows_Find(a, 500)) == 0xDEAD);          // name row untouched
        CHECK(SkinPure_PatchApply(a, st, d1, v1, 3) == 0);        // idempotent

        // stat clock off (214 dropped from the config): only that row goes back
        CHECK(SkinPure_PatchApply(a, st, d1, v1, 2) == 1);
        CHECK(Rows_Get(a, Rows_Find(a, 214)) == 523);            // real kill count back
        CHECK(count == 4);

        // GC kill update overwrites 214 while ours lays over it
        CHECK(SkinPure_PatchApply(a, st, d1, v1, 3) == 1);
        Rows_Set(a, Rows_Find(a, 214), 524);                      // GC: one more kill
        CHECK(SkinPure_PatchApply(a, st, d1, v1, 3) == 1);        // ours again on top
        CHECK(SkinPure_PatchRestore(a, st) >= 3);
        CHECK(count == 2);
        CHECK(Rows_Get(a, Rows_Find(a, 214)) == 524);            // the GC's value, not the stale 523
        CHECK(st.n == 0);

        // GC rewrote an appended row of ours: it is real now, undo leaves it
        CHECK(SkinPure_PatchApply(a, st, d1, v1, 1) == 1);        // 2025 appended
        Rows_Set(a, Rows_Find(a, 2025), 2);                       // GC: real killstreak kit applied
        SkinPure_PatchRestore(a, st);
        CHECK(Rows_Find(a, 2025) >= 0 && Rows_Get(a, Rows_Find(a, 2025)) == 2);

        // rows rebuilt under us (same memory): a tracked row that vanished is ours again
        count = 0; memcpy(mem, before, sizeof(mem)); count = 2;
        PatchState s2;
        SkinPure_PatchApply(a, s2, d1, v1, 1);                    // append 2025
        count = 2;                                                // rebuilt: 2025 gone
        SkinPure_PatchApply(a, s2, d1, v1, 1);                    // appended again
        SkinPure_PatchRestore(a, s2);
        CHECK(count == 2 && Rows_Find(a, 2025) < 0);
        CHECK(memcmp(mem, before, 32) == 0);
    }

    // ---- name tags -------------------------------------------------------------------------
    {
        SkinCfg c = On();
        char longName[200]; memset(longName, 'x', sizeof(longName)); longName[199] = 0;
        SkinPure_CopyName(c.nameTag, longName);
        CHECK(strlen(c.nameTag) == kNameTagLen - 1);                   // cut, still terminated
        CHECK(!SkinCfgIsDefault(c));
        SkinCfg named; SkinPure_CopyName(named.nameTag, "x");
        CHECK(SkinCfgIsDefault(SkinCfg{}) && !SkinCfgIsDefault(named)); // a name alone is saved

        // no copy rebuild on a rename: Same ignores it
        SkinCfg a = On(), b = On();
        SkinPure_CopyName(b.nameTag, "renamed");
        CHECK(SkinCfg_Same(a, b));
        CHECK(SkinPure_Classify(a, b) == SC_None);
        char none[kNameTagLen] = { 'q' };
        SkinPure_CopyName(none, nullptr);
        CHECK(none[0] == 0);

        NameTagTable<3> t;
        CHECK(!t.Find(1));
        CHECK(t.Set(1, "one"));                 // new row = changed
        CHECK(!t.Set(1, "one"));                // same text = nothing to re-announce
        CHECK(t.Set(1, "uno") && strcmp(t.Find(1), "uno") == 0);
        CHECK(!t.Set(2, ""));                   // removing what is not there
        CHECK(!t.Set(2, nullptr));
        CHECK(t.Set(2, "two") && t.Set(3, "three"));
        CHECK(!t.Set(4, "four") && !t.Find(4)); // full: no tag, the real name shows
        CHECK(t.Set(1, "") && !t.Find(1));      // removed = changed
        CHECK(t.n == 2 && strcmp(t.Find(2), "two") == 0 && strcmp(t.Find(3), "three") == 0);
        CHECK(t.Set(4, "four") && strcmp(t.Find(4), "four") == 0);   // freed row reused
        CHECK(!t.Set(0xFADED00001000ull, "x") && !t.Find(0xFADED00001000ull));   // full again: refused
        CHECK(t.Set(4, longName) && strlen(t.Find(4)) == kNameTagLen - 1);       // cut in the table too
    }

    // ---- strangify: toggle rebuilds (clock on a war paint), counter edits are live ------------
    {
        SkinCfg a = On(), b = On();
        b.strange = true;                          CHECK(SkinPure_Classify(a, b) == SC_Rebuild);
        a = b; b.strangeType = 64;                 CHECK(SkinPure_Classify(a, b) == SC_None);
        b.partType[1] = 10; b.partCount[1] = 9;    CHECK(SkinPure_Classify(a, b) == SC_None);
        CHECK(!SkinCfg_Same(a, b));               // backpack copy rebuilds on a part change

        SkinCfg q = On(); q.strange = true;        CHECK(SkinPure_InvQuality(q) == 11);
        q.unusual = 5;                             CHECK(SkinPure_InvQuality(q) == 5);

    }

    if (s_fail) { std::printf("%d failure(s)\n", s_fail); return 1; }
    std::printf("skins_test: all passed\n");
    return 0;
}
