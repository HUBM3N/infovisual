// Gate test for the eject gate (src/features/core/unload.h) and for a real unload: this exe loads unload_testdll.dll,
// parks threads in it, and checks ThreadInside sees them, clears, and that the file is writable once freed.
// Build + run: cmake --build build --config Release --target unload_test && build\Release\unload_test.exe
//   unload_test overlay <infovisual.dll> <stub.dll> [seconds]   the real overlay in a fake game (d3d9 loop + the
//   stub loaded as engine.dll): inject, eject with F11, module must be gone, twice. Not a gate: needs a GPU,
//   resets C:\\infovisual\\debug.log. Do not run it while TF2 runs.
#include "../src/features/core/unload.h"
#include <d3d9.h>
#include <cstdio>
#include <cstdlib>
#include <string>

static int s_fail = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); ++s_fail; } } while (0)

static int Overlay(const char* dll, const char* stub, int seconds)
{
    if (!LoadLibraryA(stub)) { printf("no stub\n"); return 1; }
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"fakegame";
    RegisterClassW(&wc);
    HWND w = CreateWindowW(L"fakegame", L"fakegame", WS_POPUP, 0, 0, 1280, 720, nullptr, nullptr, wc.hInstance, nullptr);
    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
    D3DPRESENT_PARAMETERS pp{}; pp.BackBufferWidth = 1280; pp.BackBufferHeight = 720; pp.BackBufferFormat = D3DFMT_A8R8G8B8;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.hDeviceWindow = w; pp.Windowed = TRUE; pp.PresentationInterval = D3DPRESENT_INTERVAL_ONE;
    pp.EnableAutoDepthStencil = TRUE; pp.AutoDepthStencilFormat = D3DFMT_D24S8;
    IDirect3DDevice9* dev = nullptr;
    if (!d3d || FAILED(d3d->CreateDevice(0, D3DDEVTYPE_HAL, w, D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &pp, &dev))) return 2;
    auto run = [&](DWORD ms, bool untilGone) {
        for (const DWORD t0 = GetTickCount(); GetTickCount() - t0 < ms;) {
            MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
            dev->BeginScene(); dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF304050, 1.f, 0); dev->EndScene();
            dev->Present(nullptr, nullptr, nullptr, nullptr);
            if (untilGone && !GetModuleHandleA(dll)) { printf("  gone after %lu ms\n", GetTickCount() - t0); return true; }
        }
        return false;
    };
    for (int round = 0; round < 2; ++round) {
        const WNDPROC before = (WNDPROC)GetWindowLongPtrW(w, GWLP_WNDPROC);
        CHECK(LoadLibraryA(dll));
        run(seconds * 1000, false);
        CHECK((WNDPROC)GetWindowLongPtrW(w, GWLP_WNDPROC) != before);   // it really hooked in
        SendMessageW(w, WM_KEYDOWN, VK_F11, 0);
        CHECK(run(40000, true));
        CHECK((WNDPROC)GetWindowLongPtrW(w, GWLP_WNDPROC) == before);
        run(1500, false);                                               // game goes on without it
    }
    printf("%s\n", s_fail ? "FAILED" : "PASSED");
    return s_fail;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc >= 4 && !strcmp(argv[1], "overlay")) return Overlay(argv[2], argv[3], argc > 4 ? atoi(argv[4]) : 8);
    char exe[MAX_PATH]; GetModuleFileNameA(nullptr, exe, MAX_PATH);
    const std::string dll = std::string(exe).substr(0, std::string(exe).rfind('\\') + 1) + "unload_testdll.dll";
    auto locked = [&] { HANDLE h = CreateFileA(dll.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
                        if (h == INVALID_HANDLE_VALUE) return true; CloseHandle(h); return false; };
    HMODULE m = LoadLibraryA(dll.c_str());
    if (!m) { printf("no %s\n", dll.c_str()); return 1; }
    const unload::Range r = unload::CodeOf(m);
    CHECK(r.lo && r.hi > r.lo);
    CHECK(unload::ThreadInside(r) == 0);
    CHECK(locked());                                        // the user's bug: linker cannot write the file

    HANDLE go = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    for (const char* fn : { "Park", "ParkInCallback" }) {   // blocked in a wait; blocked under a user32 callback
        ResetEvent(go);
        DWORD tid = 0;
        HANDLE t = CreateThread(nullptr, 0, (LPTHREAD_START_ROUTINE)GetProcAddress(m, fn), go, 0, &tid);
        Sleep(100);
        CHECK(unload::ThreadInside(r) == (int)tid);
        SetEvent(go); WaitForSingleObject(t, 5000); CloseHandle(t);
        CHECK(unload::ThreadInside(r) == 0);
    }
    HANDLE t = CreateThread(nullptr, 0, (LPTHREAD_START_ROUTINE)GetProcAddress(m, "FreeSelf"), nullptr, 0, nullptr);
    WaitForSingleObject(t, 5000); CloseHandle(t);
    CHECK(!GetModuleHandleA("unload_testdll.dll"));
    CHECK(!locked());
    printf("%s\n", s_fail ? "FAILED" : "PASSED");
    return s_fail;
}
