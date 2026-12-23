#pragma once
#include "globals.h"
#include "res_spoof_math.h"

// Screen effects: shared depth source (own INTZ via RESZ amd/intel or NvAPI StretchRectEx nvidia,
// msaa ok) + passes reading it. Ported from dih (SimpleVisual) <- coldtires.
// Draws at DoPostScreenSpaceEffects (hooked in skins.cpp): 3D done, no viewmodel/hud yet.
// Multicore -> queued to render thread at same pos. Health probe keeps passes off till real depth.

void ScreenFx_OnPostScreenSpaceEffects(const void* setup);   // from h_DoPostSSE

void ScreenFx_NewFrame();   // h_Present: frame latch + learns render thread

// mat_queue_mode fallback (only when call queue refused), 100ms tick
void ScreenFx_Tick();
void ScreenFx_RestoreQueueMode();   // eject
void ScreenFx_LevelShutdown();      // map change: release mat_queue_mode before load

const char* ScreenFx_Status();      // menu line, "" when all off

void ScreenFx_TrimIdle();           // Present: passes switched off give their targets back
void ScreenFx_Destroy();            // all D3DPOOL_DEFAULT: h_Reset + eject

IDirect3DTexture9* ScreenFx_DepthTexture();   // null when no route

// View setup from game post pass. False = never delivered / implausible: no pass may run.
struct FxViewSetup {
    float fov;      // horizontal, degrees
    float zNear;
    float zFar;
    int   width;
    int   height;
    float zNearVm;  // gun's own z range (own projection)
    float zFarVm;
    float aspect;   // CViewSetup::m_flAspectRatio (r_aspectratio), 0 = width / height
};
// the aspect every pass must build its projection with (vertical tan = horizontal tan / aspect)
inline float FxAspect(const FxViewSetup& v, float w, float h) { return rsp::ViewAspect(v.aspect, w, h); }
bool ScreenFx_View(FxViewSetup& out);

struct FxVec3 {
    float x = 0.f, y = 0.f, z = 0.f;
    FxVec3() {}
    FxVec3(float X, float Y, float Z) : x(X), y(Y), z(Z) {}
    FxVec3 operator+(const FxVec3& v) const { return { x + v.x, y + v.y, z + v.z }; }
    FxVec3 operator-(const FxVec3& v) const { return { x - v.x, y - v.y, z - v.z }; }
    FxVec3 operator*(float f)         const { return { x * f, y * f, z * f }; }
};

// Fullscreen quad: ps_3_0 won't pair w/ fixed-function VP -> one passthrough vs_3_0 + decl.
// Clip-space pos; target size does half-texel shift.
struct FxQuadVert { float x, y, z, w, u, v; };

bool ScreenFx_QuadReady(IDirect3DDevice9* dev);
void ScreenFx_BindQuad(IDirect3DDevice9* dev);
void ScreenFx_DrawQuad(IDirect3DDevice9* dev, int targetW, int targetH, float z = 0.f);   // z: its depth, for a caller that tests against the frame's

// ssao.cpp
void Ssao_Draw(IDirect3DDevice9* dev, IDirect3DSurface9* target,
               const D3DSURFACE_DESC& desc, IDirect3DTexture9* depth,
               const FxViewSetup& view);
void Ssao_Destroy();

// dof.cpp. Focus trace = main thread, same post slot; draw half only reads its result.
void Dof_UpdateFocus(const FxVec3& origin, const FxVec3& angles, float fov, float aspect);   // fov horizontal
struct FxTraceHit { float fraction; bool startsolid; unsigned short surfFlags; float endpos[3], normal[3]; };
bool Dof_TraceWorld(const float from[3], const float to[3], unsigned mask, bool worldOnly, FxTraceHit* out);   // clipart's rays, main thread

// Queue a faked CFunctor (vfptr first, slot 3 = operator()) onto the render thread, ahead of anything queued after
// it this frame; no call queue = run `direct` at once, only on the presenting thread. Main thread.
void ScreenFx_Dispatch(void* functor, void (*direct)(void*));

void Dof_Draw(IDirect3DDevice9* dev, IDirect3DSurface9* target,
              const D3DSURFACE_DESC& desc, IDirect3DTexture9* depth,
              const FxViewSetup& view, bool viewmodelPass = false);   // true: only the gun's 0..0.1 depth slice
void Dof_Destroy();
void Dof_CapturePre(IDirect3DDevice9* dev);   // render thread: frame copy when opaques finish (particle guard)
void Dof_CaptureNow(IDirect3DDevice9* dev, IDirect3DSurface9* target, const D3DSURFACE_DESC& desc);   // before the first pass
void Dof_PreFrameEnd();                       // Present

// depthfx.cpp: emphasize / show depth, adaptive fog, depth distort + depth channel shift
bool DepthFx_FogWanted();
bool DepthFx_WarpWanted();
void DepthFx_View(IDirect3DDevice9* dev, IDirect3DSurface9* target, const D3DSURFACE_DESC& desc,
                  IDirect3DTexture9* depth, const FxViewSetup& view);
void DepthFx_Fog (IDirect3DDevice9* dev, IDirect3DSurface9* target, const D3DSURFACE_DESC& desc,
                  IDirect3DTexture9* depth, const FxViewSetup& view);
void DepthFx_Warp(IDirect3DDevice9* dev, IDirect3DSurface9* target, const D3DSURFACE_DESC& desc,
                  IDirect3DTexture9* depth, const FxViewSetup& view);
void DepthFx_Trim();      // free what no enabled effect reads
void DepthFx_Destroy();

// reflections.cpp: screen-space reflections over the map's cubemaps
void Reflections_UpdateView(const float origin[3], const float angles[3]);   // main thread, post slot
void Reflections_Draw(IDirect3DDevice9* dev, IDirect3DSurface9* target, const D3DSURFACE_DESC& desc,
                      IDirect3DTexture9* depth, const FxViewSetup& view);
void Reflections_DropCubes();   // main thread, feature off: cpu copies of cubemaps
void Reflections_Destroy();
bool Fx_ReadGameFile(const char* path, std::vector<unsigned char>& out, unsigned offset, unsigned length);   // GAME path, length 0 = to the end
const char* Fx_LevelName();                                                   // "maps/x.bsp"

// sunshadow.cpp: soft shadows off the map's sun. Main half runs before the depth passes are queued.
void SunShadow_Frame(const float origin[3], const float angles[3], float fov, float fovVm, float aspect, float zNear, float zFar, int w, int h, bool opaque = false);   // opaque: called between solid and see-through things, the world is white
void SunShadow_LightWorld(IDirect3DDevice9* dev, IDirect3DTexture9* (*depthNow)(IDirect3DDevice9*));   // render thread, the same moment. depthNow: the depth as it is right then
void SunShadow_SealGun();           // main thread, ViewDrawFade
// main thread, while the engine draws the main view's solid things: the model draws between the two go to the targets
// that hold what the game lit them with (maplight.cpp). False = not now, do not draw.
bool SunShadow_ThingLightBegin();
void SunShadow_ThingLightEnd();
// main thread, inside DrawViewModels: the viewmodel keeps the game's own light, with what we changed swapped in it
// (visuals.cpp catches the engine handing it to the studio renderer). Wanted = there is something to change this frame.
bool SunShadow_GunAdjustWanted();
int  SunShadow_GunAdjust(float cube[6][3], unsigned char lights[4][88], int n, int maxLights, bool known);   // in place; returns the number of lights after
bool SunShadow_GunNormalsBegin();   // main thread, inside DrawViewModels: the next model draw goes to the gun's normal target. False = do not draw
void SunShadow_GunNormalsEnd();
void SunShadow_NormalCube(float cube[6][3]);   // the ambient cube that draw is lit with: a world normal comes out as a colour
void SunShadow_Draw(IDirect3DDevice9* dev, IDirect3DSurface9* target, const D3DSURFACE_DESC& desc,
                    IDirect3DTexture9* depth, const FxViewSetup& view);
void SunShadow_DrawGun(IDirect3DDevice9* dev, IDirect3DSurface9* target, const D3DSURFACE_DESC& desc,
                       IDirect3DTexture9* depth, const FxViewSetup& view);
void SunShadow_Destroy();
void Grass_Show(bool ours);         // grasslight.cpp, main thread: false = the game's own grass colours back (eject)
void MapLight_FrameStart();         // maplight.cpp, main thread, FSN render start: may this frame's world be drawn white
const char* MapLight_Status();      // menu line
bool SunShadow_HidesStock();        // hold r_shadows 0 now?
extern bool g_sunShadowPass;        // main thread: a caster is being drawn into its tile
bool ScreenFx_DepthLive();          // depth proven real, so queued functors run too

// filters.cpp: sharpen / grain / vignette / ... after color correction. Returns pre-pass frame or null.
bool Filters_Wanted();
IDirect3DTexture9* Filters_Apply(IDirect3DDevice9* dev, IDirect3DSurface9* bb);
void Filters_Destroy();

// frameblend.cpp: motion blur (velocity buffer, tile chain, gather). Runs TWICE a frame:
//   gunPass false  post slot: world + players, no gun yet
//   gunPass true   ViewDrawFade (gun drawn, no hud): gun only, velocity from BONES
void FrameBlend_Draw(IDirect3DDevice9* dev, IDirect3DSurface9* target,
                     const D3DSURFACE_DESC& desc, IDirect3DTexture9* depth,
                     const FxViewSetup& view, int slot, bool gunPass = false);

// Slot of the frame main just prepared, queued along with its draw. -1 = nothing to draw.
inline constexpr int k_fbSlots = 4;
int  FrameBlend_FrameSlot();
int  FrameBlend_SealGun();    // ViewDrawFade: this frame's gun bones into the same slot

// Main thread, post slot: camera history, reprojection, player boxes. Draw half only reads.
void FrameBlend_UpdateView(const float origin[3], const float angles[3],
                           float fov, float fovVm, float zNearVm, float zFarVm);

// Draw thread, DrawModelExecute detour, one vm part per call. `weapon` splits the 16 bone slots
// between c_ weapon and arms, else hands take them all.
void FrameBlend_CollectBones(const void* pState, const void* pInfo, const void* pBones, bool weapon);

void FrameBlend_Reset();      // map change
void FrameBlend_Destroy();

// ViewDrawFade hook (gun window: after DrawViewModels, before hud); also arms ScreenFx_OnPush2DView.
// Installed from PollThread.
void ScreenFx_InstallViewmodelPass();

// Helpers for passes that draw at an engine position (mcsky.cpp, the dof guard copy). Same call queue
// as the depth passes: queued onto the render thread under mat_queue_mode 2, false = nothing queued.
DWORD ScreenFx_PresentTid();                 // render thread, 0 before the first Present
bool  ScreenFx_QueueFunctor(void* fn);       // fn = fake CFunctor, never freed (see FxFunctor)
bool  ScreenFx_FlushRenderContext();         // IMatRenderContext::Flush(false), queued too
void  ScreenFx_InstallPreCopy(HMODULE client);   // UpdateFullScreenDepthTexture hook, PollThread
void  ScreenFx_OnOpaqueDone();               // main thread, right after that function ran

// From flipworld.cpp's Push2DView hook, before original: bloom + cc under hud. Only first push
// after a ViewDrawFade draws (escape menu's later push doesn't).
void ScreenFx_OnPush2DView();
