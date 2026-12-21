#pragma once
#include "globals.h"
#include "features/core/drawutils.h"
#include "features/core/config.h"
#include "features/hud/watermark.h"
#include "features/hud/crosshair.h"
#include "features/misc/misc.h"

int  Skin_FindSpecificDef(int weaponRedir, int pkId);
void SetupImGuiStyle();

void RenderMenu();
float Menu_Alpha();     // 0..1 open/close fade
bool  Menu_Visible();   // open, or still fading out
void  Menu_RenderDrawData(ImDrawData* dd);   // ImGui_ImplDX9_RenderDrawData + menu fade layer
void  Menu_ReleaseLayer();                   // D3DPOOL_DEFAULT: call on reset and eject
