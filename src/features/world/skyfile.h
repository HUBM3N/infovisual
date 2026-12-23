#pragma once
#include "globals.h"

// The user's own sky: a video, a GIF or a picture, read on a thread of its own, laid round the view by mcsky.cpp.
struct SkyPicture {
    IDirect3DTexture9* tex[2];     // the picture, or a video's brightness and colour halves
    float c1[4], c2[4];            // the shader's (fx_skies_build.py FILE)
};
void SkyFile_Tick(float dt);                                     // main thread: the sky's clock, speed in it
bool SkyFile_Picture(IDirect3DDevice9* dev, SkyPicture& out);    // render thread: the frame due now, uploaded. false = none yet
void SkyFile_Service();                                          // every Present: starts, changes, stops the reader by the settings
void SkyFile_Stop();                                             // eject: waits for the thread
void SkyFile_ReleaseTextures();                                  // device reset / eject
const char* SkyFile_Status();                                    // menu line
