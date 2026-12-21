#pragma once
#include "globals.h"

// Screen looks ported from amphs: light rays, kill effects, psychedelic, rain on the lens, night vision,
// thermal, crt (fx_looks.hlsl). Drawn by Filters_Apply after the filters: gun in, hud not.
bool Looks_Wanted();                             // any of them switched on, even if idle this frame
bool Looks_Active(IDirect3DDevice9* dev);        // render thread: one draws this frame. Also builds shaders ahead of the first kill
// Render thread, inside Filters_Apply's saved state (quad bound, s0 linear clamp, c7..c18 saved).
// scene = frame copy; fresh = it still matches bb.
void Looks_Draw(IDirect3DDevice9* dev, IDirect3DSurface9* bb, IDirect3DTexture9* scene, bool fresh, const D3DSURFACE_DESC& desc);
void Looks_Destroy();                            // from Filters_Destroy
void Looks_UpdateView(const void* viewSetup);    // main thread, post slot: rain reacts to flicks, jumps, landings
void Looks_KillFx(bool kill);                    // game thread: you killed (true) / hit (false) somebody
void Looks_KillFxTest();                         // menu button

inline const char* const k_killFxNames[] = { "Pulse", "Shockwave", "Ripple", "Electric", "Glitch", "Heartbeat", "Neon", "Flames" };
inline constexpr int k_nKillFx = 8;
