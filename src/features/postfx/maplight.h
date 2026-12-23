#pragma once
// "Replace the map's lighting": the world is drawn under a white lightmap and lit by us (maplight.cpp).
// Only sunshadow.cpp talks to this, plus the two install / frame-start hooks.
#include "screenfx.h"
#include "maplight_math.h"

// One frame's view of it, made on the main thread, read by the render thread
struct MapLightFrame {
    bool  white;                 // this frame's world was drawn under a white lightmap: it must be lit
    bool  on;                    // resources wanted
    int   ver;                   // which bake
    int   frameNo;               // the caller's count of frames: whose second draw of things the targets must hold
    int   sunKey, sunSize;       // which sun depth map
    bool  things;                // the settings differ from the map's own light: models, doors, water change too
    bool  sunMoved;              // the sun was set off the map's own: what the game lit must swap one for the other
    float mapSunTo[3], sunGame[3];   // to the map's own sun (world) / the sun the game lights things with (0 = the map has none)
    float clip[4][4], eye[3];    // place -> clip of the frame
    float sunClip[4][4];         // place -> clip of the sun map
    float sunRows[3][4], sunPlace[3][4];   // view / place -> sun map u, v, depth units
    float sunRange, uvPerUnit, readOff;
    float vol[3][4], volPlace[3][4];       // view / place -> volume
    float sunTo[3];              // to the sun, world
    float sunWas[3], sunNow[3], skyWas[3], skyNow[3], lamps[3], bounce[3], all[3], lampBounce;
    float gun[3];                // what the gun's own (game) light is multiplied by, in the frame's bytes: 0 .. 2
    sunsh::GunDelta gunDelta;    // what to change in the game's own light on the viewmodel (main thread reads it). any = false: nothing
    float fogStart, fogInv, fogMax, fogColor[3];   // the game's fog, linear colour
};

// ---- main thread
struct RawLumps;                                                              // the level's geometry lumps as they lie in the file
std::shared_ptr<RawLumps> MapLumps_Read(const char* level, int& missing);     // null: lump `missing` not readable
void MapLumps_Unpack(const RawLumps& raw, sunsh::SolidLumps& l, std::string* texdata, std::string* props = nullptr);   // any thread

void MapLight_Level(const char* level, const std::string& ents, const std::string& lightLump, int lightVersion,
                    const std::vector<sunsh::MapLight>& lamps, const sunsh::MapLight& sun, const sunsh::MapLight& sky);
void MapLight_OpaqueSeen();                                                   // the moment between solid and see-through things came by: no white world without it
// ---- grass (grasslight.cpp), main thread
void  Grass_Frame(const sunsh::LightVol& v, int bakeVer, int leaves, sunsh::V eye, sunsh::V sunDir, const sunsh::TuftLight& set);   // this frame's world is ours: so are the tufts
void  Grass_Show(bool ours);                                                  // false: the game's own colours back
void* Grass_LeafSystem();                                                     // client.dll's CClientLeafSystem, null = not found
void  Grass_SetSystem(void* sys, void* leafSys);                              // fx_harness: no client.dll to find them in

bool MapLight_White();                                                        // this frame's world was drawn white
bool MapLight_Owed();                                                         // any thread: a white frame may still be on its way to the light passes, whatever was switched off since
void MapLight_FrameStart();                                                   // FSN render start: may this frame's world be white
void MapLight_Frame(const sunsh::Cam& cam, sunsh::V sunDir, float eyeSun, float eyeSunWas, float dt, float zNear, float zFar, MapLightFrame& f);   // eyeSun: our sun at the eye, eyeSunWas: the map's own, as the game lights the gun
struct MapSunView { sunsh::Tile tile; int size; };
int  MapLight_NextProps(void** out, int cap, MapSunView& v);                  // static props to draw into the sun map this frame

int  MapLight_Page(void* rc, int page);                                       // the page a world batch gets instead
void MapLight_SetViewId(int* p);                                              // fx_harness: no client.dll to find it in

// ---- things in the light the game gave them: visuals.cpp draws them a second time under a grey material, into targets
// of ours (colour = that light, depth = whose it is). Main thread asks, the two functors around a draw switch the target.
bool MapLight_ThingsOpen();                                                   // main thread: this is the main view's solid part of a frame whose things will be asked for
void MapLight_ThingsBegin(IDirect3DDevice9* dev, int frameNo);                // render thread
void MapLight_ThingsEnd(IDirect3DDevice9* dev);

// ---- render thread
void MapLight_PropsBegin(IDirect3DDevice9* dev);                              // the engine draws between these land in the sun map
void MapLight_PropsEnd(IDirect3DDevice9* dev);
void MapLight_Failed(const char* what);                                       // lighting broke after Ready said yes
bool MapLight_Ready(IDirect3DDevice9* dev, const MapLightFrame& f, int w, int h);   // makes what is missing, a step a frame. State: the caller's guard
struct MapCaster {                                                            // one player / prop, its tile seen from its light
    IDirect3DTexture9* tile;
    float rows[3][4], light[3];                                               // place -> tile u, v, depth; to its light, world
    float range, cap, strength, texel, uvPerUnit, bias, soft;
    RECT  rect;                                                               // the part of the frame it can reach
    int   kind;                                                               // whose shadow: 0 the lamps', 1 the sun's, 2 the room's light as a whole (overcast sky, no lamp data)
};
// The world's light, onto the frame as it is bound (MSAA target + its depth), right after the last solid thing. State: the caller's guard,
// this one keeps what that does not know (depth, stencil, bias).
struct MapWorldPass {
    const MapLightFrame* f; const MapCaster* casters; int count; float soft, strength, fadeStart, fadeInv;
    IDirect3DTexture9* depth;                                                 // for the things among it, null: they keep the game's light
    const float (*cam)[3]; float proj[4], sunTo[3];                           // view space
};
void MapLight_World(IDirect3DDevice9* dev, const MapWorldPass& p);
// The shade on models, doors, water: on the screen, after everything. mask = players' own shade and contact, blurred
void MapLight_Shade(IDirect3DDevice9* dev, const MapLightFrame& f, IDirect3DTexture9* depth, IDirect3DTexture9* mask, IDirect3DSurface9* target, const float proj[4], const float shade[3], float alpha);
void MapLight_Destroy();
const char* MapLight_Status();                                                // menu line
