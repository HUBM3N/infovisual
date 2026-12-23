#pragma once
// A world of boxes as bsp lumps (sunshadow_math.h SolidLumps): what sunshadow_test checks the brush reader with and
// what fx_harness writes into its level file, so the pass finds the same walls in the "map" as on the screen.
#include "../src/features/postfx/sunshadow_math.h"

struct BoxBrush { float lo[3], hi[3]; int contents = 1, surf = 0; bool world = true; };   // CONTENTS_SOLID, texinfo flags, part of model 0

// sky: a room of sky faces around it all (lo, hi), seen from inside. No faces of the boxes themselves without it.
inline void BoxLumps(const std::vector<BoxBrush>& boxes, sunsh::SolidLumps& l, int leafSize = 32, const BoxBrush* sky = nullptr)
{
    l = {};
    l.leafVersion = leafSize == 56 ? 0 : 1;
    const auto put = [](std::string& s, const void* p, size_t n) { s.append((const char*)p, n); };
    std::vector<uint16_t> inWorld;
    for (size_t b = 0; b < boxes.size(); ++b) {
        const BoxBrush& x = boxes[b];
        for (int k = 0; k < 6; ++k) {            // +x -x +y -y +z -z, facing out
            float n[3] = {}; n[k / 2] = k & 1 ? -1.f : 1.f;
            const float dist = k & 1 ? -x.lo[k / 2] : x.hi[k / 2];
            const int type = k / 2;
            put(l.planes, n, 12); put(l.planes, &dist, 4); put(l.planes, &type, 4);
            const int16_t side[4] = { (int16_t)(b * 6 + k), (int16_t)b, -1, 0 };   // plane, texinfo, dispinfo, bevel
            put(l.sides, side, 8);
        }
        char tex[72] = {}; memcpy(tex + 64, &x.surf, 4);
        put(l.texinfo, tex, 72);
        const int brush[3] = { (int)b * 6, 6, x.contents };
        put(l.brushes, brush, 12);
        if (x.world) inWorld.push_back((uint16_t)b);
    }
    int faces = 0;
    if (sky) {
        const auto box = [&](const BoxBrush& x, int firstPlane, int texinfo, bool inward) {
            const int firstPoint = (int)l.points.size() / 12;
            for (int i = 0; i < 8; ++i) { const float p[3] = { i & 4 ? x.hi[0] : x.lo[0], i & 2 ? x.hi[1] : x.lo[1], i & 1 ? x.hi[2] : x.lo[2] }; put(l.points, p, 12); }
            static const int loop[6][4] = { { 4, 6, 7, 5 }, { 0, 1, 3, 2 }, { 2, 3, 7, 6 }, { 0, 4, 5, 1 }, { 1, 5, 7, 3 }, { 0, 2, 6, 4 } };   // +x -x +y -y +z -z
            for (int k = 0; k < 6; ++k) {
                char f[56] = {}; const uint16_t plane = (uint16_t)(firstPlane + k); const int first = (int)l.surfEdges.size() / 4; const int16_t s[3] = { 4, (int16_t)texinfo, -1 };
                for (int e = 0; e < 4; ++e) {
                    const uint16_t v[2] = { (uint16_t)(firstPoint + loop[k][e]), (uint16_t)(firstPoint + loop[k][(e + 1) & 3]) }; const int at = (int)l.edges.size() / 4;
                    put(l.edges, v, 4); put(l.surfEdges, &at, 4);
                }
                memcpy(f, &plane, 2); f[2] = (k & 1) != inward;   // as vbsp writes it: 1 = the second of a plane pair, NOT "turn the normal"
                 memcpy(f + 4, &first, 4); memcpy(f + 8, s, 6);
                put(l.faces, f, 56); ++faces;
            }
        };
        for (size_t b = 0; b < boxes.size(); ++b) if (boxes[b].world) box(boxes[b], (int)b * 6, (int)b, false);
        const int first = (int)l.planes.size() / 20, tex = (int)l.texinfo.size() / 72;
        for (int k = 0; k < 6; ++k) { float n[3] = {}; n[k / 2] = k & 1 ? 1.f : -1.f; const float dist = k & 1 ? sky->lo[k / 2] : -sky->hi[k / 2]; const int type = k / 2; put(l.planes, n, 12); put(l.planes, &dist, 4); put(l.planes, &type, 4); }
        char t[72] = {}; const int flag = 0x4; memcpy(t + 64, &flag, 4); put(l.texinfo, t, 72);
        box(*sky, first, tex, true);
    }
    char model[48] = {};                          // head node 0
    memcpy(model + 44, &faces, 4);
    put(l.models, model, 48);
    char node[32] = {}; const int kids[2] = { -1, -2 }; memcpy(node + 4, kids, 8);   // leaf 0 (empty), leaf 1 (every brush)
    put(l.nodes, node, 32);
    std::string leaf((size_t)leafSize * 2, '\0');
    const uint16_t span[2] = { 0, (uint16_t)inWorld.size() };
    memcpy(leaf.data() + leafSize + 24, span, 4);
    l.leafs = leaf;
    put(l.leafBrushes, inWorld.data(), inWorld.size() * 2);
}

// The lumps as a level file: header (ident, version, 64 x { offset, length, version, fourCC }), then the data.
// base = a file to add them to (its own lumps stay), empty = a new one.
inline std::vector<unsigned char> BoxBsp(const sunsh::SolidLumps& l, std::vector<unsigned char> base = {})
{
    if (base.size() < 1036) { base.assign(1036, 0); const int ver = 20; memcpy(base.data(), "VBSP", 4); memcpy(base.data() + 4, &ver, 4); }
    const std::pair<int, const std::string*> lumps[12] = { { 7, &l.faces }, { 13, &l.surfEdges }, { 12, &l.edges }, { 3, &l.points },
                                                          { 1, &l.planes }, { 18, &l.brushes }, { 19, &l.sides }, { 6, &l.texinfo },
                                                          { 14, &l.models }, { 5, &l.nodes }, { 10, &l.leafs }, { 17, &l.leafBrushes } };
    for (const auto& [id, s] : lumps) {
        if (s->empty()) continue;
        const int e[4] = { (int)base.size(), (int)s->size(), id == 10 ? l.leafVersion : 0, 0 };
        memcpy(base.data() + 8 + 16 * id, e, 16);
        base.insert(base.end(), s->begin(), s->end());
    }
    return base;
}
