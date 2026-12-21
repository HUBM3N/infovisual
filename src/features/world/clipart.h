#pragma once
#include "globals.h"
#include "clipart_sim.h"

// Clipart precipitation (g_rainMode 4): glyph weather that lands on the ground and hides behind walls.
// Main thread: post slot (ScreenFx_OnPostScreenSpaceEffects) sims + traces and hands a snapshot to one of 4
// frame slots; render thread draws THAT slot's snapshot (queued functor, up to 2 frames later), z tested against
// the world's z buffer, queued ahead of dof / motion blur. Own D3D9 draw, no ImGui.
inline constexpr int k_rainClipart = 4;

void Clipart_OnPost(const void* setup);   // main thread, post slot, once per view
void Clipart_Reset();                     // main thread: map change / disconnect

// One frame's draw data. Test seam: tests/clipart_harness.cpp fills one and calls Clipart_Draw.
struct ClipFrame
{
    void** vfptr = nullptr;              // faked CFunctor, must stay first
    SRWLOCK lock = SRWLOCK_INIT;
    float origin[3] = {}, fwd[3] = {}, right[3] = {}, up[3] = {};
    float tanX = 1.f, tanY = 1.f, zn = 7.f, zf = 20000.f;
    int   shape = 1, colorMode = 0;
    bool  planar = false;
    float col[4] = { 1.f, 1.f, 1.f, 1.f }, sat = 0.7f, hueShift = 0.f;
    std::vector<clipsim::Drawn> flakes;
};

// Render thread. Needs the render target = back buffer with the world's depth bound; saves + restores every state it
// touches. Returns glyphs drawn.
int Clipart_Draw(IDirect3DDevice9* dev, const ClipFrame& f);
