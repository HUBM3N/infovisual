cmake_minimum_required(VERSION 3.16)
project(tf2overlay)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Source files
set(IMGUI_DIR  ${CMAKE_SOURCE_DIR}/src/imgui)
set(MH_DIR     ${CMAKE_SOURCE_DIR}/src/minhook)
set(GIFLIB_DIR ${CMAKE_SOURCE_DIR}/src/giflib-6.1.3)
set(FREETYPE_STATIC_DIR "C:/vcpkg/installed/x64-windows-static")
# Edge WebView2 SDK (NuGet Microsoft.Web.WebView2, see third_party/webview2/VERSION.txt).
# Static loader: nothing extra to ship next to the DLL.
set(WEBVIEW2_DIR ${CMAKE_SOURCE_DIR}/third_party/webview2)

# The WebView2 engine builds on its own: the DLL's include path puts the June 2010 DirectX SDK
# ahead of the Windows SDK, and this file needs the current d3d11.h / WinRT capture interop.
add_library(wv2host STATIC src/features/web/webview2host.cpp)
target_include_directories(wv2host PUBLIC ${WEBVIEW2_DIR}/include)
target_compile_definitions(wv2host PRIVATE _WIN32_WINNT=0x0A00 NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(wv2host PUBLIC ${WEBVIEW2_DIR}/lib/x64/WebView2LoaderStatic.lib d3d11 windowsapp ole32 user32)
set_target_properties(wv2host PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(tf2overlay SHARED
    src/dllmain.cpp
    src/features/core/config.cpp
    src/features/core/drawutils.cpp
    src/features/hud/watermark.cpp
    src/features/hud/crosshair.cpp
    src/features/menu/menu.cpp
    src/features/world/visuals.cpp
    src/features/items/sheen.cpp
    src/features/core/netvars.cpp
    src/features/core/crashhandler.cpp
    src/features/misc/misc.cpp
    src/features/hud/names.cpp
    src/features/items/skins.cpp
    src/features/items/hats.cpp
    src/features/items/hats_inv.cpp
    src/features/core/render.cpp
    src/features/postfx/bloom.cpp
    src/features/postfx/screenfx.cpp
    src/features/world/mcsky.cpp
    src/features/world/skyfile.cpp
    src/features/postfx/ssao.cpp
    src/features/postfx/dof.cpp
    src/features/world/clipart.cpp
    src/features/postfx/depthfx.cpp
    src/features/postfx/reflections.cpp
    src/features/postfx/sunshadow.cpp
    src/features/postfx/maplight.cpp
    src/features/postfx/grasslight.cpp
    src/features/postfx/filters.cpp
    src/features/postfx/looks.cpp
    src/features/postfx/frameblend.cpp
    src/features/postfx/res_spoof.cpp
    src/features/hud/killfeed.cpp
    src/features/hud/weaponhud.cpp
    src/features/core/thread.cpp
    src/features/hud/playerlist.cpp
    src/features/world/vmglow.cpp
    src/features/world/flipworld.cpp
    src/features/hud/scoreboard_hook.cpp
    src/features/hud/netgraph.cpp
    src/features/core/jobs.cpp
    src/features/web/websurface.cpp
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/imgui_impl_dx9.cpp
    ${IMGUI_DIR}/imgui_impl_win32.cpp
    ${IMGUI_DIR}/misc/freetype/imgui_freetype.cpp
    ${MH_DIR}/hde/hde64.c
    ${MH_DIR}/buffer.c
    ${MH_DIR}/hook.c
    ${MH_DIR}/trampoline.c
    ${GIFLIB_DIR}/dgif_lib.c
    ${GIFLIB_DIR}/gif_err.c
    ${GIFLIB_DIR}/gifalloc.c
    ${GIFLIB_DIR}/openbsd-reallocarray.c
)

# Include directories
target_include_directories(tf2overlay PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/include
    ${IMGUI_DIR}
    ${MH_DIR}
    ${GIFLIB_DIR}
    "C:/Program Files (x86)/Microsoft DirectX SDK (June 2010)/Include"
    "${FREETYPE_STATIC_DIR}/include"
)

target_link_directories(tf2overlay PRIVATE
    "C:/Program Files (x86)/Microsoft DirectX SDK (June 2010)/Lib/x64"
    "${FREETYPE_STATIC_DIR}/lib"
    "$<$<CONFIG:Debug>:${FREETYPE_STATIC_DIR}/debug/lib>"
)

target_link_libraries(tf2overlay PRIVATE
    d3d9
    d3dx9
    windowsapp      # WinRT / SMTC media player API
    ole32           # WASAPI loopback (CoCreateInstance, CoInitializeEx)
    winhttp         # HTTPS lyrics fetch (LRCLib)
    mfuuid          # Media Foundation ids (skyfile.cpp; its DLLs are loaded by name)
    windowscodecs
    user32
    gdi32
    psapi
    wv2host         # Edge WebView2 engine (src/features/web/webview2host.cpp)
    optimized freetype debug freetyped
    optimized brotlidec debug brotlidec
    optimized brotlicommon debug brotlicommon
    optimized bz2 debug bz2
    optimized libpng16 debug libpng16d
    optimized zlib debug zlibd
)

# Compile definitions
target_compile_definitions(tf2overlay PRIVATE
    _WIN32_WINNT=0x0A00
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    IMGUI_ENABLE_FREETYPE
    # Font atlases build on a Jobs worker (render.cpp Font_Build). With debug tools on,
    # ImGui::MemAlloc writes alloc stats into the live context from that thread.
    IMGUI_DISABLE_DEBUG_TOOLS
    # Gamepad nav is off (no NavEnableGamepad), yet the backend loaded xinput and polled it each frame.
    IMGUI_IMPL_WIN32_DISABLE_GAMEPAD
)

# Runtime library (static MT/MTd)
set_target_properties(tf2overlay PROPERTIES
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    OUTPUT_NAME "infovisual"
    PREFIX ""
    SUFFIX ".dll"
)

# PDB for Release so crash.log RVAs resolve to functions. Explicit /OPT keeps
# code identical to a no-PDB build (/DEBUG alone flips REF/ICF off).
target_compile_options(tf2overlay PRIVATE /MP $<$<CONFIG:Release>:/Zi>)   # /MP: files in parallel
target_link_options(tf2overlay PRIVATE $<$<CONFIG:Release>:/DEBUG /OPT:REF /OPT:ICF /INCREMENTAL:NO>)

# Optional: Set x64 platform explicitly
set(CMAKE_GENERATOR_PLATFORM x64 CACHE STRING "" FORCE)

# Gate test for the config value parser (header-only, no game needed).
add_executable(cfgparse_test tests/cfgparse_test.cpp)

# Gate test for Flip World's engine-free math + cl_flipviewmodels hold (header-only).
add_executable(flipworld_test tests/flipworld_test.cpp)

# Gate test for the color correction tone curve (spline, editing, config, LUT bake; header-only).
add_executable(cccurve_test tests/cccurve_test.cpp)

# Gate test for the overlay animation clock (host_framerate / host_timescale, header-only).
add_executable(animclock_test tests/animclock_test.cpp)

# Gate test for the GIF frame compositor (header + giflib's decoder, no device needed).
add_executable(gif_test tests/gif_test.cpp
    ${GIFLIB_DIR}/dgif_lib.c
    ${GIFLIB_DIR}/gif_err.c
    ${GIFLIB_DIR}/gifalloc.c
    ${GIFLIB_DIR}/openbsd-reallocarray.c)
target_include_directories(gif_test PRIVATE ${GIFLIB_DIR} ${CMAKE_SOURCE_DIR}/src)

# Gate test for the CS:GO viewmodel bob/lower/dip port (src/features/csgo/vm_csgo.h, shared w/ SimpleVisual).
# Build + run: cmake --build build --config Release --target vmcsgo_test && build\Release\vmcsgo_test.exe
add_executable(vmcsgo_test tests/vmcsgo_test.cpp)

# Gate test for the CS:GO sniper scope port (src/features/csgo/scope_csgo.h, shared w/ SimpleVisual).
# Build + run: cmake --build build --config Release --target scopecsgo_test && build\Release\scopecsgo_test.exe
add_executable(scopecsgo_test tests/scopecsgo_test.cpp)

# Gate test for the hat changer (src/features/items/hats_pure.h + data/hatdata.h): model path per class,
# bodygroup math, GC effect messages, table sorted + decodable.
add_executable(hats_test tests/hats_test.cpp)
target_include_directories(hats_test PRIVATE ${CMAKE_SOURCE_DIR}/src)

# Gate test for the skinchanger's engine-free half (src/features/items/skins_pure.h): which edits need a
# full update, backpack quality, patching a real item's rows and giving them back, name tags.
add_executable(skins_test tests/skins_test.cpp)
target_include_directories(skins_test PRIVATE ${CMAKE_SOURCE_DIR}/src)

# Gate test for the crit particle recolor (src/features/world/critcolor.h, header-only).
add_executable(critcolor_test tests/critcolor_test.cpp)

# Gate test for Remove sun (src/features/world/sun_remove.h, header-only).
add_executable(sunremove_test tests/sunremove_test.cpp)

# Gate test for the eject gate (src/features/core/unload.h): threads inside a DLL are seen, a freed DLL is writable.
add_library(unload_testdll SHARED tests/unload_testdll.cpp)
target_link_libraries(unload_testdll PRIVATE user32)
add_executable(unload_test tests/unload_test.cpp)
target_link_libraries(unload_test PRIVATE d3d9 user32)
add_dependencies(unload_test unload_testdll)

# Gate test for minesweeper rules (src/features/misc/minesweeper.h, header-only).
# Build + run: cmake --build build --config Release --target minesweeper_test && build\Release\minesweeper_test.exe
add_executable(minesweeper_test tests/minesweeper_test.cpp)

# Gate test for the web surface's quad basis / hit test / wrap grid (src/features/web/websurf_math.h).
# Build + run: cmake --build build --config Release --target websurf_test && build\Release\websurf_test.exe
add_executable(websurf_test tests/websurf_test.cpp)

# Integration harness for the WebView2 engine (src/features/web/webview2host.cpp), outside TF2.
# Needs the WebView2 runtime + network; not a gate test. See the file header for modes.
# Build + run: cmake --build build --config Release --target wv2_harness
#              build\Release\wv2_harness.exe play https://www.twitch.tv/ 20 twitch.bmp
add_executable(wv2_harness tests/wv2_harness.cpp)
target_include_directories(wv2_harness PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(wv2_harness PRIVATE _WIN32_WINNT=0x0A00 NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(wv2_harness PRIVATE wv2host)
set_target_properties(wv2_harness PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Gate test for the 2026-12 perf pass (blurregion.h, blobfield.h, econattr.h): faster paths give
# the same picture. Uses a hidden D3D9Ex device when there is one. "perf_test.exe bench" = timings.
# Build + run: cmake --build build --config Release --target perf_test && build\Release\perf_test.exe
add_executable(perf_test tests/perf_test.cpp)
target_link_libraries(perf_test PRIVATE d3d9 user32)

# Gate test for bloom's numbers (src/features/shaders/fx_bloom_*.hlsl and the fxc output beside them):
# gaussian weights, the knee, the radius -> pass count map, and whether the compiled headers
# still match the shaders (nothing at build time compiles hlsl, so a stale .h ships silently).
# Same file as dih's, because the shaders are the same shaders.
# Build + run: cmake --build build --config Release --target bloom_test && build\Release\bloom_test.exe
add_executable(bloom_test tests/bloom_test.cpp)
target_compile_definitions(bloom_test PRIVATE BLOOM_SRC_DIR="${CMAKE_CURRENT_SOURCE_DIR}/src/features")

# Gate test for frame blending's maths (src/features/postfx/fbmath.h): the reprojection identities a
# wall and a running player have to satisfy, the bone conversion, and the shutter raised as a
# screw motion. Also catches an fx_fb_*.hlsl edited without rerunning fxc, and a shader rebuilt
# with different constant registers than frameblend.cpp uploads to.
# Build + run: cmake --build build --config Release --target fbmath_test && build\Release\fbmath_test.exe
add_executable(fbmath_test tests/fbmath_test.cpp)
target_compile_definitions(fbmath_test PRIVATE FB_SRC_DIR="${CMAKE_CURRENT_SOURCE_DIR}/src/features/shaders")

# Gate test for the killstreak carry-over across demos (src/features/items/demostreak.h): demo load
# events keep the streak, a rewind does not count the replayed kills twice, a death still ends it,
# live play unchanged. Same file as dih's.
# Build + run: cmake --build build --config Release --target demostreak_test && build\Release\demostreak_test.exe
add_executable(demostreak_test tests/demostreak_test.cpp)

# Gate test for the minecraft sky/clouds math (src/features/world/mcsky_math.h): view rays, cloud cells, constants, drift.
# Build + run: cmake --build build --config Release --target mcsky_test && build\Release\mcsky_test.exe
add_executable(mcsky_test tests/mcsky_test.cpp)
# Gate test for the sun shadows' engine-free half (src/features/postfx/sunshadow_math.h): lzma, map sun, tile framing, stale shader.
# `sunshadow_test maps <tf/maps dir>` also prints every map's sun.
# Build + run: cmake --build build --config Release --target sunshadow_test && build\Release\sunshadow_test.exe
add_executable(sunshadow_test tests/sunshadow_test.cpp)
target_compile_definitions(sunshadow_test PRIVATE SUN_SRC_DIR="${CMAKE_CURRENT_SOURCE_DIR}/src/features")

# Gate test for clipart precipitation maths (clipart_sim.h / clipart_shapes.h), header-only.
# Build + run: cmake --build build --config Release --target clipart_test && build\Release\clipart_test.exe
add_executable(clipart_test tests/clipart_test.cpp)

# Offline D3D9 run of the clipart draw (z test, near clip, state leak, Reset). Needs a GPU; not a gate test.
# Build + run: cmake --build build --config Release --target clipart_harness && build\Release\clipart_harness.exe out
add_executable(clipart_harness tests/clipart_harness.cpp ${CMAKE_SOURCE_DIR}/src/features/world/clipart.cpp)
target_include_directories(clipart_harness PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/include ${IMGUI_DIR} ${MH_DIR}
    "C:/Program Files (x86)/Microsoft DirectX SDK (June 2010)/Include")
target_link_directories(clipart_harness PRIVATE "C:/Program Files (x86)/Microsoft DirectX SDK (June 2010)/Lib/x64")
target_link_libraries(clipart_harness PRIVATE d3d9 d3dx9 user32)
target_compile_definitions(clipart_harness PRIVATE _WIN32_WINNT=0x0A00 NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
# Gate test + offline D3D9 run for the aspect ratio row and resolution spoofer (src/features/postfx/res_spoof*.{h,cpp}):
# the maths and the source wiring, or `res_spoof_test gpu <out dir> [4]` on a real hidden device (msaa 0 / 4).
# Build + run: cmake --build build --config Release --target res_spoof_test && build\Release\res_spoof_test.exe
add_executable(res_spoof_test tests/res_spoof_test.cpp src/features/postfx/res_spoof.cpp)
target_compile_definitions(res_spoof_test PRIVATE RES_SRC_DIR="${CMAKE_CURRENT_SOURCE_DIR}/src/features"
    _WIN32_WINNT=0x0A00 NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_include_directories(res_spoof_test PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/include ${IMGUI_DIR} ${MH_DIR}
    "C:/Program Files (x86)/Microsoft DirectX SDK (June 2010)/Include")
target_link_directories(res_spoof_test PRIVATE "C:/Program Files (x86)/Microsoft DirectX SDK (June 2010)/Lib/x64")
target_link_libraries(res_spoof_test PRIVATE d3d9 d3dx9 user32)

# Offline harness for the depth / screen passes: real D3D9 device + shaders, no TF2. Needs a GPU; not a gate test.
# Run after any fx_*.hlsl / frameblend / dof / depthfx / reflections / filters change (modes in the file header).
# Build + run: cmake --build build --config Release --target fx_harness && build\Release\fx_harness.exe fx out
add_executable(fx_harness tests/fx_harness.cpp
    ${CMAKE_SOURCE_DIR}/src/features/postfx/screenfx.cpp ${CMAKE_SOURCE_DIR}/src/features/postfx/ssao.cpp ${CMAKE_SOURCE_DIR}/src/features/postfx/dof.cpp
    ${CMAKE_SOURCE_DIR}/src/features/postfx/frameblend.cpp ${CMAKE_SOURCE_DIR}/src/features/postfx/depthfx.cpp ${CMAKE_SOURCE_DIR}/src/features/postfx/reflections.cpp
    ${CMAKE_SOURCE_DIR}/src/features/postfx/filters.cpp ${CMAKE_SOURCE_DIR}/src/features/postfx/looks.cpp ${CMAKE_SOURCE_DIR}/src/features/world/mcsky.cpp ${CMAKE_SOURCE_DIR}/src/features/world/clipart.cpp
    ${CMAKE_SOURCE_DIR}/src/features/world/skyfile.cpp ${GIFLIB_DIR}/dgif_lib.c ${GIFLIB_DIR}/gif_err.c ${GIFLIB_DIR}/gifalloc.c ${GIFLIB_DIR}/openbsd-reallocarray.c
    ${CMAKE_SOURCE_DIR}/src/features/postfx/sunshadow.cpp ${CMAKE_SOURCE_DIR}/src/features/postfx/maplight.cpp ${CMAKE_SOURCE_DIR}/src/features/postfx/grasslight.cpp)
target_include_directories(fx_harness PRIVATE ${GIFLIB_DIR} ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/include ${IMGUI_DIR} ${MH_DIR}
    "C:/Program Files (x86)/Microsoft DirectX SDK (June 2010)/Include")
target_link_directories(fx_harness PRIVATE "C:/Program Files (x86)/Microsoft DirectX SDK (June 2010)/Lib/x64")
target_link_libraries(fx_harness PRIVATE d3d9 d3dx9 user32 ole32 mfuuid windowscodecs)
target_compile_definitions(fx_harness PRIVATE _WIN32_WINNT=0x0A00 NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)

# Offline run of the whole menu (src/features/menu/menu.cpp) on the DLL's own objects: a PNG of every page, real clicks,
# search, overlay image list. Needs a GPU; not a gate test. Look at the PNGs after any menu change.
# Build + run: cmake --build build --config Release --target menu_harness && build\Release\menu_harness.exe out
add_executable(menu_harness tests/menu_harness.cpp $<TARGET_OBJECTS:tf2overlay>)
target_include_directories(menu_harness PRIVATE $<TARGET_PROPERTY:tf2overlay,INCLUDE_DIRECTORIES>)
target_compile_definitions(menu_harness PRIVATE $<TARGET_PROPERTY:tf2overlay,COMPILE_DEFINITIONS>)
target_link_directories(menu_harness PRIVATE $<TARGET_PROPERTY:tf2overlay,LINK_DIRECTORIES>)
get_target_property(OVERLAY_LIBS tf2overlay LINK_LIBRARIES)
target_link_libraries(menu_harness PRIVATE ${OVERLAY_LIBS})
set_target_properties(menu_harness PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
