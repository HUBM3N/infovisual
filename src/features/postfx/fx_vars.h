#pragma once
// Screen / depth effect settings ported from botox-tf2 (same defaults). Included by globals.h.
// Saved by k_cfgTable (config.cpp), edited in menu.cpp, read by the pass named in each header.

// depth of field extras (dof.cpp)
inline float g_dofFocusX     = 0.5f;    // auto focus aim point, 0..1 of the screen
inline float g_dofFocusY     = 0.5f;
inline bool  g_dofSeeThrough = true;    // focus trace ignores glass / grates / debris
inline int   g_dofQuality    = 2;       // tap ceiling 16 << n
inline float g_dofTapDensity = 1.25f;   // taps per px of radius
inline float g_dofAspect     = 0.f;     // + = wide, - = tall
inline bool  g_dofDebugNear  = false;   // draw the near bleed field
inline float g_dofParticleGuard = 1.f;  // keep sparks / trails / flashes sharp (needs the pre-translucent copy)

// engine sun sprite (env_sun) off (visuals.cpp Sun_Tick)
inline bool  g_skyNoSun      = false;

// minecraft sky + clouds behind the engine's 2D sky (mcsky.cpp)
inline bool  g_mcSkyEnable   = false;

// shader skies from amphs, same draw point, win over the minecraft one (mcsky.cpp, skies/*.hlsl)
inline bool  g_shSkyEnable     = false;
inline int   g_shSkyStyle      = 0;     // k_skies order, append only
inline float g_shSkyBrightness = 1.f;
inline float g_shSkySpeed      = 1.f;
inline float g_shSkyYaw        = 0.f;   // deg
inline float g_shSkyTilt       = 0.f;
inline int   g_shSkyQuality    = 0;     // 0 auto (heavy ones at half size), 1 full, 2 half

// the user's own video / GIF / picture as the sky (skyfile.cpp), same draw point. Brightness, speed, turn, tilt: the shader skies'
inline bool  g_skyFileEnable = false;
inline char  g_skyFilePath[260] = {};
inline int   g_skyFileLayout = 0;       // skyfile::Layout: auto, 360 panorama, flat picture

// motion blur extras (frameblend.cpp)
inline float g_fbObject = 0.f;          // player trail: history blend, x shutter
inline float g_fbVmSway = 0.f;          // gun's lag behind a turn
inline float g_fbGamma  = 1.f;          // 1 = plain frame average, 2.2 = linear light

inline float g_bloomAspect = 0.f;       // + = wide, - = tall

// sharpen / grain / vignette / invert / posterize / deband / channel shift (filters.cpp)
inline bool  g_sharpenEnable    = false;
inline float g_sharpenStrength  = 0.65f;
inline float g_sharpenThreshold = 0.f;
inline bool  g_grainEnable      = false;
inline float g_grainIntensity   = 0.05f;
inline float g_grainSize        = 1.6f;
inline float g_grainRespPos     = 0.5f;   // luma with least grain
inline float g_grainRespRange   = 0.5f;
inline float g_grainRespMin     = 0.f;
inline bool  g_vignetteEnable   = false;
inline float g_vignetteColor[4] = { 0.f, 0.f, 0.f, 1.f };
inline float g_vignetteRadius   = 0.45f;
inline float g_vignetteFeather  = 0.5f;
inline float g_vignetteAspect   = 1.f;
inline float g_vignetteBlur     = 0.f;
inline bool  g_vignetteInvert   = false;
inline bool  g_invertEnable     = false;
inline int   g_invertMode       = 0;      // 0 colour, 1 brightness
inline float g_invertStrength   = 1.f;
inline bool  g_posterizeEnable  = false;
inline int   g_posterizeLevels  = 6;
inline float g_posterizeDither  = 0.f;
inline float g_posterizeStrength= 1.f;
inline bool  g_debandEnable     = false;
inline int   g_debandQuality    = 2;
inline float g_debandStrength   = 10.f;
inline float g_debandRadius     = 14.f;
inline float g_debandDither     = 16.f;
inline bool  g_shiftEnable      = false;
inline float g_shiftRed[2]      = {  3.f, 0.f };   // px
inline float g_shiftGreen[2]    = {  0.f, 0.f };
inline float g_shiftBlue[2]     = { -3.f, 0.f };
inline bool  g_shiftDepth       = false;  // drawn by the depth distort pass, world only
inline int   g_shiftDepthMode   = 0;      // 0 background, 1 foreground, 2 both
inline float g_shiftDepthDist   = 200.f;
inline float g_shiftDepthRange  = 0.f;
inline float g_shiftDepthRamp   = 600.f;

// screen looks from amphs (looks.cpp), same defaults
inline bool  g_killFxEnable     = false;
inline bool  g_killFxOnHit      = false;  // hits too, not just kills
inline int   g_killFxStyle      = 1;      // k_killFxNames
inline float g_killFxColor[3]   = { 1.f, 0.45f, 0.15f };
inline bool  g_killFxRainbow    = false;
inline float g_killFxDuration   = 0.75f;
inline float g_killFxStrength   = 0.6f;
inline float g_killFxGrey       = 0.f;    // world goes grey for a moment
inline bool  g_raysEnable       = false;
inline float g_raysColor[3]     = { 1.f, 0.957f, 0.863f };
inline float g_raysIntensity    = 1.f;
inline float g_raysLength       = 0.65f;
inline float g_raysDecay        = 0.96f;
inline float g_raysThreshold    = 0.65f;
inline float g_raysX            = 0.5f;   // source on screen, y < 0 = above it
inline float g_raysY            = -0.15f;
inline bool  g_lensRainEnable   = false;
inline float g_lensRainIntensity= 1.f;
inline float g_lensRainDensity  = 1.f;
inline float g_lensRainSpeed    = 0.35f;
inline float g_lensRainSize     = 1.f;
inline float g_lensRainFog      = 0.35f;
inline float g_lensRainReact    = 1.f;
inline bool  g_psycheEnable     = false;
inline float g_psycheSplit      = 1.5f;
inline float g_psycheSplitSpeed = 1.f;
inline float g_psycheHueSpeed   = 0.15f;  // turns / s
inline float g_psycheSwirl      = 0.f;
inline float g_psycheWave       = 0.01f;
inline float g_psycheWaveCount  = 10.f;
inline int   g_psycheMirrors    = 0;      // kaleidoscope, under 2 = off
inline bool  g_nvgEnable        = false;
inline float g_nvgColor[3]      = { 0.47f, 1.f, 0.55f };
inline float g_nvgGain          = 1.4f;
inline float g_nvgTube          = 0.7f;
inline float g_nvgGrain         = 0.35f;
inline float g_nvgGlow          = 0.6f;
inline bool  g_thermalEnable    = false;
inline int   g_thermalPalette   = 2;      // 0 white hot, 1 black hot, 2 ironbow
inline float g_thermalBlur      = 0.6f;
inline float g_thermalGrain     = 0.15f;
inline bool  g_crtEnable        = false;
inline int   g_crtPixel         = 3;
inline float g_crtScanlines     = 0.45f;
inline int   g_crtLines         = 240;
inline float g_crtCurve         = 0.12f;
inline bool  g_crtMask          = true;
inline float g_crtSplit         = 0.4f;
inline float g_crtVignette      = 0.35f;

// adaptive fog (depthfx.cpp, reshade OtisFX AdaptiveFog)
inline bool  g_afogEnable         = false;
inline float g_afogColor[3]       = { 0.9f, 0.9f, 0.9f };
inline float g_afogMax            = 0.8f;
inline float g_afogCurve          = 1.5f;
inline float g_afogStart          = 0.05f;
inline float g_afogBloomThreshold = 10.25f;
inline float g_afogBloomPower     = 10.f;
inline float g_afogBloomWidth     = 0.2f;

// emphasize + show depth (depthfx.cpp, reshade Emphasize / DisplayDepth)
inline bool  g_emphEnable      = false;
inline float g_emphFocusDepth  = 0.f;
inline float g_emphFocusRange  = 0.f;
inline float g_emphFocusEdge   = 0.001f;
inline bool  g_emphSpherical   = true;
inline int   g_emphSphereFov   = 180;
inline float g_emphSphereX     = 0.537f;
inline float g_emphSphereY     = 0.5f;
inline float g_emphColor[3]    = { 0.f, 0.f, 0.f };
inline float g_emphBlendFactor = 0.2f;
inline float g_emphAmount      = 1.f;
inline bool  g_showDepthEnable = false;
inline int   g_showDepthType   = 0;       // 0 depth, 1 normals, 2 both
inline bool  g_showDepthBlend  = false;

// depth distort (depthfx.cpp, reshade Warp-FX gated on depth)
inline bool  g_warpEnable          = false;
inline int   g_warpEffect          = 1;
inline int   g_warpAnimate         = 0;
inline float g_warpAnimSpeed       = 1.f;
inline float g_warpCenter[2]       = { 0.5f, 0.5f };
inline bool  g_warpUseOffset       = false;
inline float g_warpOffset[2]       = { 0.5f, 0.5f };
inline float g_warpRadius          = 0.5f;
inline float g_warpTension         = 1.f;
inline float g_warpMagnitude       = -0.5f;
inline float g_warpAngle           = 180.f;
inline bool  g_warpInverse         = false;
inline float g_warpInnerRadius     = 0.f;
inline int   g_warpSplices         = 10;
inline float g_warpAmplitude       = 1.f;
inline float g_warpPeriod          = 0.25f;
inline float g_warpPhase           = 0.f;
inline int   g_warpWaveType        = 1;
inline float g_warpWaveAngle       = 0.f;
inline float g_warpWavePeriod      = 3.f;
inline float g_warpWaveAmplitude   = 0.075f;
inline float g_warpDrunkStrength[2]= { 25.f, 25.f };
inline float g_warpDrunkSpeed      = 2.f;
inline float g_warpDrunkAngle      = 180.f;
inline float g_warpDrunkAngleSpeed = 1.f;
inline float g_warpPlanetRot[3]    = { 0.5f, 0.5f, 0.5f };
inline float g_warpPlanetScale     = 10.f;
inline float g_warpPlanetOffset[2] = { 0.f, 0.f };
inline float g_warpPlanetSeam      = 0.5f;
inline float g_warpSlitPos         = 0.5f;
inline float g_warpSlitSpeed       = 1.f;
inline int   g_warpSlitDir         = 0;
inline float g_warpBorderColor[4]  = { 1.f, 0.f, 0.f, 1.f };
inline float g_warpAspect          = 0.f;
inline float g_warpAspectAngle     = 0.f;
inline int   g_warpBlend           = 0;
inline float g_warpOpacity         = 1.f;
inline int   g_warpDepthMode       = 0;
inline float g_warpDepthDist       = 200.f;
inline float g_warpDepthRange      = 0.f;
inline float g_warpDepthRamp       = 600.f;
inline bool  g_warpDepthProtect    = true;
inline bool  g_warpFade            = false;

// screen-space reflections + map cubemaps (reflections.cpp)
inline bool  g_reflEnable        = false;
inline float g_reflIntensity     = 0.4f;    // botox 1 = every surface a full mirror
inline float g_reflDistance      = 0.8f;
inline float g_reflBlur          = 0.5f;
inline float g_reflFalloff       = 0.f;
inline float g_reflScale         = 1.f;
inline int   g_reflQuality       = 2;
inline bool  g_reflSmoothNormals = true;

// "Fake raytracing" in the menu (was Sun shadows): soft caster shadows from sun-view depth tiles + contact rays + bounce light (sunshadow.cpp)
inline bool  g_rtsEnable           = false;
inline float g_rtsStrength         = 0.65f;
inline float g_rtsColor[3]         = { 0.10f, 0.12f, 0.18f };   // what full shade multiplies the frame by
inline bool  g_rtsMapShade         = true;    // shadow colour off the map's own sun + sky light, not g_rtsColor
inline float g_rtsSoftness         = 3.f;     // sun's size in degrees: penumbra per unit of distance
inline bool  g_rtsCasters          = true;    // players, buildings, props
inline int   g_rtsMaxCasters       = 12;
inline int   g_rtsMapSize          = 1;       // tile 256 << n
inline float g_rtsDistance         = 2000.f;
inline float g_rtsLength           = 1000.f;  // furthest throw past the caster
inline bool  g_rtsHideStock        = true;    // hold r_shadows 0 while ours draw
inline float g_rtsIndoor           = 0.5f;    // no sun on the caster: weak wide shadow from overhead
inline bool  g_rtsContact          = true;
inline float g_rtsContactLength    = 24.f;
inline float g_rtsBody             = 0.7f;    // shade a caster leaves on what stands next to it, in view or not
// the map's own light replaced (maplight.cpp). 1 everywhere = as the map was lit
inline bool  g_rtsMapLight         = true;
inline float g_rtsMapBright        = 1.f;     // all of it
inline float g_rtsSunBright        = 1.f;
inline float g_rtsSunTint[3]       = { 1.f, 1.f, 1.f };   // times the map's own colour, all three
inline bool  g_rtsSunWhite         = false;   // the sun without the map's own colour: white, or just the tint
inline float g_rtsSkyBright        = 1.f;
inline float g_rtsSkyTint[3]       = { 1.f, 1.f, 1.f };
inline float g_rtsLampBright       = 1.f;
inline float g_rtsLampTint[3]      = { 1.f, 1.f, 1.f };
inline float g_rtsMapBounce        = 1.f;
inline float g_rtsMapMin           = 0.f;     // light in the darkest corner
inline int   g_rtsMapSunSize       = 1;       // sun depth map 2048 << n
inline bool  g_rtsGun              = true;    // viewmodel: shades itself, catches caster shadows
inline bool  g_rtsSunManual        = false;   // off = light_environment of the map
inline float g_rtsSunPitch         = 50.f;    // height over the horizon
inline float g_rtsSunYaw           = 0.f;     // where the light travels
inline bool  g_rtsDebug            = false;
inline int   g_rtsRays             = 1;       // 0 low, 1 medium, 2 high: rays per pixel
inline bool  g_rtsLight            = true;    // the light half: highlights, bounce, corner shade, light on the viewmodel
inline float g_rtsHighlight        = 0.6f;
inline float g_rtsBounce           = 0.6f;
inline float g_rtsCorners          = 0.5f;    // shade where little light gets in
inline float g_rtsGunLight         = 0.8f;    // viewmodel takes on the light of the place around it
// menu: Fine tuning (saved under new key names, old configs hold odd values)
inline float g_rtsContactThickness = 8.f;     // how deep a surface counts as solid behind its front
inline float g_rtsBright           = 0.7f;    // contact only where the frame is bright: baked shade has no sun
inline float g_rtsGunLength        = 8.f;     // reach of the gun's own shadows
inline float g_rtsScale            = 1.f;     // mask size against the frame
inline float g_rtsBlur             = 1.f;     // mask denoise width
inline float g_rtsBounceLength     = 128.f;
inline bool  g_rtsThingExact       = true;    // props and players under changed light: drawn a second time to read off the game's own light on them (exact), not worked out
inline bool  g_rtsGunRelight       = true;    // the viewmodel lit by us (sun where OUR sun reaches, room light of the replaced map light), not by the game's light cache
inline bool  g_rtsGunTrue          = true;    // viewmodel light off the model's own smooth normals (a second draw of it), not off the depth buffer
inline float g_rtsEdge             = 0.25f;   // world light rays go on this far past the frame's rim (share of the frame), 0 = end there

// clipart precipitation, g_rainMode 4 (clipart.cpp). Same defaults as botox-tf2
inline int   g_clipShape        = 1;       // clipshape::k_names
inline int   g_clipColorMode    = 0;       // 0 single / 1 multicolor / 2 rainbow
inline float g_clipColor[4]     = { 1.f, 1.f, 1.f, 1.f };
inline float g_clipSaturation   = 0.7f;
inline float g_clipRainbowSpeed = 0.2f;
inline int   g_clipDensity      = 600;
inline float g_clipSpeed        = 70.f;    // u/s
inline float g_clipSize         = 3.f;     // world units
inline float g_clipSpin         = 0.25f;   // rev/s, tumble speed with 3d
inline bool  g_clip3d           = false;   // flat planes tumbling in 3d, settling flat on the ground
inline float g_clipSway         = 8.f;
inline float g_clipWind         = 0.f;
inline float g_clipWindYaw      = 0.f;
inline float g_clipRadius       = 900.f;
inline float g_clipGroundTime   = 3.f;     // s on the ground
// aspect ratio (r_aspectratio) + resolution spoofer (res_spoof.cpp)
inline bool  g_aspectEnable   = false;
inline float g_aspectValue    = 1.777778f;
inline bool  g_resSpoof       = false;
inline bool  g_resSpoofStretch = true;    // "stretch to fill": world takes the res's shape
inline int   g_resSpoofW      = 1024;
inline int   g_resSpoofH      = 768;
