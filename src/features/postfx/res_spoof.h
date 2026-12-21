#pragma once
#include "res_spoof_math.h"
#include <d3d9.h>

// Resolution spoofer (botox res_spoof.cpp): the real res stays, the finished game frame is crunched to
// the spoofed res and scaled back up. Runs in h_Present before the blur + ImGui, so the menu, watermark
// and our own crosshair / killfeed stay crisp. Render thread only.
rsp::Vars ResSpoof_Vars();
void ResSpoof_Frame(IDirect3DDevice9* dev);
void ResSpoof_Destroy();   // DEFAULT-pool targets: h_Reset + eject
// r_aspectratio the aspect row / a stretched res wants; 0 = engine default (visuals.cpp CvarHold)
float ResSpoof_Aspect();
