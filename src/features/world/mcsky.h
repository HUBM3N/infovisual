#pragma once
#include "globals.h"

// Minecraft sky + clouds (botox-tf2 mc_world), one pass behind the engine's 2D sky draw. Off by default.
// Same draw point: the shader skies from amphs (skies/*.hlsl, fx_skies_build.py), which win when both are on,
// and the user's own file (skyfile.cpp), which wins over either.
void McSky_UpdateView(const void* viewSetup);   // main thread, post slot: cloud drift off the view origin
void McSky_OnSkyBoxDrawn();                     // from the R_DrawSkyBox hook: draw now or queue onto the render thread
void McSky_Install(HMODULE engine);             // R_DrawSkyBox hook, PollThread
const char* const* ShaderSky_Names(int* n);      // menu
void McSky_Destroy();                           // device reset / eject, from ScreenFx_Destroy
