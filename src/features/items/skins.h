#pragma once
#include "globals.h"
#include "features/core/config.h"

// Skin_FindSpecificDef declared in menu.h; Skin_FindWeaponRedir in globals.h

using SetSequence_t = void(__fastcall*)(void*, int);
extern SetSequence_t o_CBaseAnimating_SetSequence;
void __fastcall h_CBaseAnimating_SetSequence(void* rcx, int nSequence);

using DoPostSSE_t = bool(__fastcall*)(void*, const void*);
extern DoPostSSE_t o_DoPostSSE;
bool __fastcall h_DoPostSSE(void* rcx, const void* pSetup);

// held reskin has set_turn_to_gold (Saxxy, Golden Wrench, Gold Pan). Attr is server-side ->
// ragdoll hook gilds corpse itself.
bool Skins_HeldWeaponTurnsToGold();
// Own killstreak count. Sheen paces off NETWORKED streak, eye glow needs >= tf_killstreakeyes_minkills (5),
// so no server ks item = both dead whatever attrs written. Stamp count into both client arrays.
// serverKs = event kill_streak_wep > 0. Ret new total (0 = leave event); *outWep = per-weapon count (0 = keep server's).
int  Skins_OnLocalKill(bool serverKs, int* outWep);
// death / spawn / class or team change / round. In demo only death = true ends it (demostreak.h).
void Skins_ResetStreak(const char* why, bool death = false);
using FrameStageNotify_t = void(__fastcall*)(int);
void __fastcall h_FrameStageNotify(int stage);
extern FrameStageNotify_t o_FrameStageNotify;

// Backpack + loadout copy of every enabled weapon (hats_inv.cpp, next to the hats' own copies).
// Built from the same attribute list the weapon in hand gets, so name, quality and description
// match what you hold: "Strange Professional Killstreak Australium Rocket Launcher".
extern bool g_skinsBackpack;
struct SkinAttr { uint16_t def; float value; };   // value = float, or int bits for int attrs
constexpr int kSkinAttrCap = 32;
int  Skins_BuildAttrs(const SkinCfg& c, SkinAttr* out, int cap, bool inv);
int  Skins_ConfigKey(int def);                    // any def -> config key, 0 = none
int  Skins_InvDef(int key, const SkinCfg& c);     // def the backpack copy is
void SkinsInv_Tick(bool want);                    // FSN stage 5; false = take every copy out

// Shared with the hat changer (bottom of skins.cpp).
int         Skins_ModelIndex(const char* path);          // precached or client-side dynamic, 0 = none
bool        Skins_SetAttribute(void* pAttrList, unsigned int index, float value);
const void* Skins_StudioHdr(const void* pModel);         // model_t* -> studiohdr_t* ("IDST" checked)
const void* Skins_ModelPtr(int modelIndex);              // IVModelInfo::GetModel
