// Gate test for the hat changer's engine-free half (src/features/items/hats_pure.h) against the
// real generated table (src/data/hatdata.h).
#include <cstdio>
#include <cstring>
#include "features/items/hats_pure.h"
#include "data/hatdata.h"

static int s_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++s_fail; } } while (0)

static const HatDef* Find(int def)
{
    for (int i = 0; i < k_hatCount; ++i) if (k_hats[i].def == def) return &k_hats[i];
    return nullptr;
}

int main()
{
    char buf[260];

    // decode: basename, demoman -> "demo" (tf_item_schema.cpp:526), every %s replaced
    CHECK(Hat_ModelFor("models/a/%s/b_%s.mdl", 4, buf, sizeof(buf)) && !strcmp(buf, "models/a/demo/b_demo.mdl"));
    CHECK(Hat_ModelFor("models/a/%s.mdl", 9, buf, sizeof(buf)) && !strcmp(buf, "models/a/engineer.mdl"));
    // plain path, any class
    CHECK(Hat_ModelFor("models/x.mdl", 1, buf, sizeof(buf)) && !strcmp(buf, "models/x.mdl"));
    // explicit per class, empty = none
    CHECK(Hat_ModelFor("s|||||||sp|e", 1, buf, sizeof(buf)) && !strcmp(buf, "s"));
    CHECK(!Hat_ModelFor("s|||||||sp|e", 2, buf, sizeof(buf)));
    CHECK(Hat_ModelFor("s|||||||sp|e", 8, buf, sizeof(buf)) && !strcmp(buf, "sp"));
    CHECK(Hat_ModelFor("s|||||||sp|e", 9, buf, sizeof(buf)) && !strcmp(buf, "e"));
    CHECK(!Hat_ModelFor("models/x.mdl", 0, buf, sizeof(buf)));
    CHECK(!Hat_ModelFor("models/%s/long.mdl", 9, buf, 12));   // no overflow, refuses

    // bodygroup digit math (studio.cpp SetBodygroup)
    CHECK(Hat_SetBodygroup(0, 2, 2, 1) == 2);
    CHECK(Hat_SetBodygroup(2, 2, 2, 1) == 2);            // already set
    CHECK(Hat_SetBodygroup(1 + 4, 2, 2, 1) == 1 + 2 + 4);// neighbours untouched
    CHECK(Hat_SetBodygroup(7, 1, 3, 2) == 8);            // 7 = 1*1 +2*3: digit 1 -> 2
    CHECK(Hat_SetBodygroup(5, 2, 2, 2) == 5);            // value out of range: no-op

    CHECK(Hat_ListHas("hat,headphones", "headphones"));
    CHECK(Hat_ListHas("hat,headphones", "HAT"));
    CHECK(!Hat_ListHas("hat,headphones", "head"));
    CHECK(!Hat_ListHas("", "hat"));
    CHECK(Hat_NameMatch("Ghastly Gibus", "gibus") && !Hat_NameMatch("Ghastly Gibus", "fez"));

    // table: sorted (Hats_Find binary-searches it), sane, decodable for every allowed class
    CHECK(k_hatCount > 3000);
    int decoded = 0;
    for (int i = 0; i < k_hatCount; ++i) {
        const HatDef& d = k_hats[i];
        if (i) CHECK(k_hats[i - 1].def < d.def);
        CHECK(d.nStyles >= 1 && d.styles && d.name && d.name[0]);
        CHECK((d.classMask & ~0x3FE) == 0 && d.classMask);
        for (int s = 0; s < d.nStyles; ++s)
            for (int c = 1; c <= 9; ++c)
                if (d.classMask >> c & 1) {
                    const bool ok = Hat_ModelFor(d.styles[s].mdl, c, buf, sizeof(buf));
                    if (s == 0) CHECK(ok);   // style 0 must cover every class the mask allows
                    if (ok) { CHECK(strstr(buf, ".mdl") != nullptr); CHECK(!strstr(buf, "%s")); ++decoded; }
                }
    }
    CHECK(decoded > k_hatCount);

    // known items, from items_game.txt
    const HatDef* gibus = Find(116);   // Ghastlierest Gibus: all class, basename, hides hat+headphones
    CHECK(gibus && gibus->classMask == 0x3FE && gibus->paintable && gibus->nStyles == 4);
    if (gibus) {
        CHECK(Hat_ModelFor(gibus->styles[0].mdl, 4, buf, sizeof(buf)) && !strcmp(buf, "models/player/items/all_class/all_domination_2009_demo.mdl"));
        CHECK(Hat_ListHas(gibus->styles[0].hide, "hat") && Hat_ListHas(gibus->styles[0].hide, "headphones"));
    }
    const HatDef* heph = Find(31000);  // Hephaistos' Handcraft: scout only, model_player
    CHECK(heph && heph->classMask == (1 << 1));
    CHECK(!Find(30));                  // a weapon is not a hat
    const HatDef* weave = Find(1012);  // Wilson Weave: style 1 adds headphones to the hidden list
    CHECK(weave && weave->nStyles >= 2 && !Hat_ListHas(weave->styles[0].hide, "headphones") && Hat_ListHas(weave->styles[1].hide, "headphones"));

    // paints: Team Spirit carries a second (BLU) color
    bool teamSpirit = false;
    for (int i = 0; i < k_hatPaintCount; ++i)
        if (!strcmp(k_hatPaints[i].name, "Team Spirit")) teamSpirit = k_hatPaints[i].rgb == 12073019 && k_hatPaints[i].rgb2 == 5801378;
    CHECK(k_hatPaintCount >= 29 && teamSpirit);

    // loadout screen GC effect messages (base_gcmessages.proto:867/876), wire built by hand
    {
        auto varint = [](uint8_t* o, uint64_t v) { int n = 0; do { o[n] = (uint8_t)(v & 0x7F); v >>= 7; if (v) o[n] |= 0x80; ++n; } while (v); return n; };
        auto msg = [&](uint8_t* o, uint32_t emsg, bool isFloat, float f, uint64_t flag, uint64_t id) {
            const uint32_t e = emsg | 0x80000000u, hl = 3;
            memcpy(o, &e, 4); memcpy(o + 4, &hl, 4);
            o[8] = 0x09; o[9] = 0x01; o[10] = 0x02;                // header: junk the parser must skip by length
            int n = 11;
            o[n++] = 0x08; n += varint(o + n, id);                 // item_id = 1, varint
            if (isFloat) { o[n++] = 0x15; memcpy(o + n, &f, 4); n += 4; }   // offset = 2, fixed32
            else         { o[n++] = 0x10; n += varint(o + n, flag); }       // use_head = 2, varint
            return (uint32_t)n;
        };
        uint8_t b[64]; HatGcMsg m;
        const uint64_t id = (0xFADEDull << 32) | 0x1003;
        uint32_t n = msg(b, 1087, true, -2.5f, 0, id);
        CHECK(Hat_ParseGcEffect(0x8000043Fu, b, n, m) && m.type == 1087 && m.id == id && m.offset == -2.5f);
        CHECK(Hat_ParseGcEffect(1087, b, n, m));                       // type with or without the proto flag
        CHECK(!Hat_ParseGcEffect(1087, b, n - 1, m));                  // truncated float
        CHECK(!Hat_ParseGcEffect(1088, b, n, m));                      // emsg in data must match
        n = msg(b, 1088, false, 0.f, 1, id);
        CHECK(Hat_ParseGcEffect(1088, b, n, m) && m.type == 1088 && m.id == id && m.useHead);
        n = msg(b, 1088, false, 0.f, 0, id);
        CHECK(Hat_ParseGcEffect(1088, b, n, m) && !m.useHead);
        CHECK(!Hat_ParseGcEffect(1086, b, n, m));                      // other messages untouched
        uint32_t bad = 0x80000440u, big = 1000; memcpy(b, &bad, 4); memcpy(b + 4, &big, 4);
        CHECK(!Hat_ParseGcEffect(1088, b, n, m));                      // header len past the end
    }

    std::printf("hats_test: %d hats, %d paints, %d failures\n", k_hatCount, k_hatPaintCount, s_fail);
    return s_fail ? 1 : 0;
}
