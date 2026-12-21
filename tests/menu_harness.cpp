// Offline run of the real menu: the DLL's own objects, a real D3D9 device, no TF2. Needs a GPU; not a gate test.
//   menu_harness <out dir>   PNG of every page (off = defaults, on = features enabled), then checks:
//                            mouse on tabs / subtabs / dropdown, search (also for hidden options),
//                            overlay images: 20 through save + load, old 8-slot config, remove, picker id.
//   menu_harness <out dir> fonts   RAM kept by the real font atlas, re-upload after a device reset
// Look at the PNGs after any menu change. Build + run:
//   cmake --build build --config Release --target menu_harness && build\Release\menu_harness.exe out
#include "features/menu/menu.h"
#include "features/core/render.h"
#include <psapi.h>
#include "features/items/hats.h"
#include "features/hud/weaponhud.h"
#include "features/postfx/screenfx.h"
#include "features/web/websurface.h"
#include "imgui/imgui_internal.h"
#include <d3dx9.h>
#include <functional>

extern int  g_menuTab;
extern int  g_menuPage[16];
extern char g_menuSearch[64];
void RenderOverlayImages();
void Logo_CreateTexture(IDirect3DDevice9* dev);

static const int W = 1280, H = 800;
static IDirect3DDevice9Ex* s_dev = nullptr;
static std::string s_dir;
static int s_fail = 0;
#define CHECK(x) do { if (!(x)) { ++s_fail; printf("  FAIL line %d: %s\n", __LINE__, #x); } } while (0)

static void Frame(int n = 1)
{
    while (n-- > 0) {
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2((float)W, (float)H);
        io.DeltaTime = 1.f / 60.f;
        s_dev->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_XRGB(78, 88, 96), 1.f, 0);
        s_dev->BeginScene();
        ImGui_ImplDX9_NewFrame();
        ImGui::NewFrame();
        RenderOverlayImages();
        RenderMenu();
        ImGui::Render();
        Menu_RenderDrawData(ImGui::GetDrawData());
        s_dev->EndScene();
    }
}
static void Shot(const std::string& name)
{
    IDirect3DSurface9* bb = nullptr;
    s_dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
    const RECT rc = { 170, 40, 1110, 760 };
    CHECK(SUCCEEDED(D3DXSaveSurfaceToFileA((s_dir + "/" + name + ".png").c_str(), D3DXIFF_PNG, bb, nullptr, &rc)));
    bb->Release();
}
static void Click(float x, float y)
{
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(x, y); Frame(2);
    io.AddMouseButtonEvent(0, true); Frame(2);
    io.AddMouseButtonEvent(0, false); Frame(12);
}
static void Pages(const char* tag)
{
    for (int t = 0; t < 9; ++t)
        for (int p = 0; p < 8; ++p) {
            g_menuTab = t; g_menuPage[t] = p;
            Frame(14);
            if (g_menuPage[t] != p) break;   // clamped: no such page
            char n[48]; snprintf(n, sizeof(n), "%s_%d_%d", tag, t, p);
            Shot(n);
        }
}
static bool MenuWindowHas(const char* box)   // is this box on screen this frame
{
    for (ImGuiWindow* w : GImGui->Windows) if (w->WasActive && strstr(w->Name, box)) return true;
    return false;
}
static void Search(const char* q) { strcpy_s(g_menuSearch, q); Frame(4); }

int main(int argc, char** argv)
{
    s_dir = argc > 1 ? argv[1] : "out";
    CreateDirectoryA(s_dir.c_str(), nullptr);
    // DebugLog truncates the real log on first use. Held like this its open fails, the game's log stays.
    if (GetFileAttributesA("C:\\infovisual\\debug.log") != INVALID_FILE_ATTRIBUTES &&
        CreateFileA("C:\\infovisual\\debug.log", GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr) == INVALID_HANDLE_VALUE) {
        printf("debug.log is in use (TF2 running with the overlay?), not running\n");
        return 2;
    }
    HWND wnd = CreateWindowA("STATIC", "menu_harness", WS_POPUP, 0, 0, W, H, nullptr, nullptr, nullptr, nullptr);
    IDirect3D9Ex* d3d = nullptr;
    if (FAILED(Direct3DCreate9Ex(D3D_SDK_VERSION, &d3d))) { printf("no d3d9ex\n"); return 2; }
    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.hDeviceWindow = wnd;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8; pp.BackBufferWidth = W; pp.BackBufferHeight = H;
    if (FAILED(d3d->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, wnd,
            D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &pp, nullptr, &s_dev))) { printf("no device\n"); return 2; }
    g_d3dDev = s_dev;

    SkinCfgs_Init();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    ImFontConfig fc; fc.OversampleH = 3; fc.OversampleV = 1; fc.PixelSnapH = true; fc.RasterizerMultiply = 1.15f;
    if (!io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\SegUIVar.ttf", 16.f, &fc))
        io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 16.f, &fc);
    SetupImGuiStyle();
    ImGui_ImplDX9_Init(s_dev);
    Logo_CreateTexture(s_dev);
    g_showMenu = true;

    // "menu_harness out fonts": RAM the real font atlas keeps, and same picture after a device reset re-uploads it
    if (argc > 2 && !strcmp(argv[2], "fonts")) {
        const auto priv = [] { PROCESS_MEMORY_COUNTERS_EX m{ sizeof(m) };
            GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&m, sizeof(m)); return m.PrivateUsage / 1048576.0; };
        g_imguiInit = true;
        Frame(60);
        const double before = priv();
        const DWORD t0 = GetTickCount();
        RebuildWatermarkFont();   // no Jobs pool here: builds inline
        const DWORD ms = GetTickCount() - t0;
        PROCESS_MEMORY_COUNTERS peak{ sizeof(peak) }; GetProcessMemoryInfo(GetCurrentProcess(), &peak, sizeof(peak));
        Font_Pump();
        io.MouseDrawCursor = true; io.AddMousePosEvent(400.f, 300.f);   // as in game: cursor shapes live in the atlas too
        Frame(60);
        printf("fonts: build %lu ms, private MB before %.0f, after %.0f, peak commit %.0f, atlas %dx%d, glyphs %d\n", ms, before, priv(),
               peak.PeakPagefileUsage / 1048576.0, io.Fonts->TexWidth, io.Fonts->TexHeight, g_wmFont ? g_wmFont->Glyphs.Size : 0);
        const auto file = [](const char* n) { std::ifstream f(s_dir + "/" + n + ".png", std::ios::binary); return std::string(std::istreambuf_iterator<char>(f), {}); };
        Shot("fonts_a");
        ImGui_ImplDX9_InvalidateDeviceObjects();
        ImGui_ImplDX9_CreateDeviceObjects();
        Frame(1);
        Shot("fonts_b");
        const bool same = file("fonts_a").size() > 1000 && file("fonts_a") == file("fonts_b");
        printf("fonts: picture after re-upload %s\n", same ? "same" : "DIFFERENT");
        return same ? 0 : 1;
    }

    Frame(20);
    Pages("off");

    // everything that opens more rows
    for (bool* b : { &g_enableOverlay, &g_enableSheen, &g_enableSheenAnim, &g_enableFog, &g_enableSkybox, &g_enableModulate,
                     &g_enableMapTextures, &g_weatherEnabled, &g_aoEnable, &g_dofEnable, &g_fbEnable, &g_bloomEnable, &g_reflEnable, &g_rtsEnable,
                     &g_colorCorrEnable, &g_shSkyEnable, &g_killFxEnable, &g_raysEnable, &g_lensRainEnable, &g_nvgEnable, &g_thermalEnable, &g_crtEnable, &g_psycheEnable, &g_aspectEnable, &g_resSpoof, &g_enableCrosshair, &g_chOutline, &g_chDot, &g_chCsgoEnable,
                     &g_scCsgo, &g_chDynamic, &g_selfKillfeedOnly, &g_customKillfeedEnable, &g_enableMediaPlayer, &g_enableWeaponHud,
                     &g_wpnHudShowNum, &g_enableWpnHudName, &g_speedoEnable, &g_speedoGraph, &g_enableSkins, &g_hatsEnable,
                     &g_enableImageOverlay, &g_enableViewmodelSway, &g_vmCsBob, &g_enableViewmodelOffset, &g_enableVmWeaponGlow,
                     &g_enableVmWeaponChams, &g_ragdollEffectEnabled, &g_enableDLight, &g_mpShowLyrics, &g_useCustomUsername })
        *b = true;
    g_mpCopyWmStyle = false;
    g_rainMode = 4;
    Pages("on");

    // ---- mouse: tab 3 (Visuals), its 2nd subtab, then a dropdown ------------------------------
    g_menuTab = 0; g_menuPage[0] = 0; Frame(20);
    const ImVec2 w = ImGui::FindWindowByName("infovisual##main")->Pos;
    const float tabs = w.y + 68.f + 8.f + ImGui::GetFrameHeight() + 8.f;   // first tab row, see RenderMenuBody
    const int open0 = 2;                                                    // Watermark shows 2 subtabs above
    Click(w.x + 60, tabs + open0 * 23.f + 4.f + 3 * 29.f + 13.f);
    CHECK(g_menuTab == 3);
    Click(w.x + 60, tabs + 4 * 29.f + 23.f + 11.f);
    CHECK(g_menuTab == 3 && g_menuPage[3] == 1);
    Click(w.x + 60, tabs + 13.f);
    CHECK(g_menuTab == 0);
    // Watermark > Main, right column, first box, first row = Position dropdown
    g_watermarkPos = 0; Frame(10);
    Click(w.x + 162 + 12 + 344 + 12 + 260, w.y + 12 + 10 + 16 + 6 + 1 + 6 + 13);
    Shot("click_dropdown");
    CHECK(ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));
    {
        ImGuiWindow* pop = GImGui->OpenPopupStack.empty() ? nullptr : GImGui->OpenPopupStack[0].Window;
        if (pop) Click(pop->Pos.x + 30, pop->Pos.y + pop->Size.y - 14);
    }
    CHECK(g_watermarkPos == 5);   // last entry = Bottom right

    // ---- search -------------------------------------------------------------------------------
    Search("sway");    Frame(10); Shot("search_sway");
    Search("dof");     Frame(10); Shot("search_dof");
    CHECK(!MenuWindowHas("Box_WmStyle") && MenuWindowHas("Box_DepthOfField"));   // "instead of" is no "dof"
    Search("sv_pure"); Frame(10); CHECK(MenuWindowHas("Box_System"));
    Search("up/down"); Frame(10); CHECK(MenuWindowHas("Box_CsgoScope"));
    Search("maptex");  Frame(10); CHECK(MenuWindowHas("Box_MapTextures"));
    Search("  Depth OF "); Frame(10); CHECK(MenuWindowHas("Box_DepthOfField"));
    g_enableFog = false;
    Search("density"); Frame(10); Shot("search_hidden");
    g_enableCrosshair = false;
    Search("taper");   Frame(10); Shot("search_gated");
    g_enableCrosshair = true;
    Search("zzzz");    Frame(10); Shot("search_none");
    for (const char* q : { "a", "en", "##", "%s%n", "color", "e" }) { Search(q); Frame(6); }
    Click(w.x + 60, tabs + 13.f);
    CHECK(g_menuSearch[0] == 0 && g_menuTab == 0);

    // ---- images -------------------------------------------------------------------------------
    const std::string png = s_dir + "/off_0_0.png", cfg = s_dir + "/img.cfg";
    char full[MAX_PATH]; GetFullPathNameA(png.c_str(), MAX_PATH, full, nullptr);
    for (int i = 0; i < 20; ++i) {
        g_imgSlots.emplace_back();
        OverlayImageSlot& sl = g_imgSlots.back();
        strcpy_s(sl.path, full); sl.needsLoad = true; sl.enabled = true; sl.scale = 0.05f; sl.posX = 10.f * i; sl.posY = 5.f;
    }
    SaveConfig(cfg);
    g_imgSlots.clear();
    LoadConfig(cfg);
    g_showMenu = true;
    Frame(25);
    CHECK(g_imgSlots.size() == 20);
    for (int i = 0; i < (int)g_imgSlots.size(); ++i) CHECK(g_imgSlots[i].loaded && g_imgSlots[i].posX == 10.f * i);
    g_menuTab = 7; g_imgSelectedSlot = 3; Frame(5); Shot("images_20");
    const int keep = g_imgSlots[4].id;
    g_imgDragSlot = g_imgSlots[3].id;
    g_imgSlots[3].remove = true; Frame(1);
    CHECK(g_imgDragSlot == -1);
    CHECK(g_imgSlots.size() == 19 && g_imgSlots[3].id == keep);
    g_imgSlots[0].path[0] = 0; g_imgSlots[0].needsLoad = true; Frame(2);
    CHECK(!g_imgSlots[0].loaded && g_imgSlots[0].frames.empty());
    // the old format: always 8 slots, most of them empty, no imgCount
    { std::ofstream f(cfg); for (int i = 0; i < 8; ++i) f << "img" << i << "_enabled=1\nimg" << i << "_path=" << (i == 1 || i == 6 ? full : "") << "\nimg" << i << "_posX=" << i << "\n"; }
    LoadConfig(cfg); Frame(4);
    CHECK(g_imgSlots.size() == 2 && g_imgSlots[1].posX == 6.f && g_imgSlots[1].loaded);
    // keys that are not a list must not allocate one or lose the current one
    { std::ofstream f(cfg); f << "menuSnow=0\n"; }
    LoadConfig(cfg); Frame(2); CHECK(g_imgSlots.size() == 2);
    { std::ofstream f(cfg); f << "img99999999_path=x\nimgCount=0\n"; }
    LoadConfig(cfg); Frame(2); CHECK(g_imgSlots.empty());
    // boot: the config thread hands a list over while frames are running
    std::atomic<bool> stop{ false };
    std::thread th([&] { while (!stop) { Img_SetList(std::vector<OverlayImageSlot>(30)); Sleep(0); } });
    Frame(200); stop = true; th.join(); Frame(1);
    CHECK(g_imgSlots.size() == 30);

    printf("%s (%d failed)\n", s_fail ? "FAILED" : "PASSED", s_fail);
    return s_fail ? 1 : 0;
}
