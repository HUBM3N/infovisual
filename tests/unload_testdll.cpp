// helper DLL for unload_test.cpp
#include <windows.h>
static HMODULE s_self;
extern "C" __declspec(dllexport) DWORD WINAPI Park(LPVOID ev) { const DWORD r = WaitForSingleObject(ev, INFINITE); return r + 1; }
static BOOL CALLBACK Cb(HMONITOR, HDC, LPRECT, LPARAM ev) { const DWORD r = WaitForSingleObject((HANDLE)ev, INFINITE); return r == 99; }
extern "C" __declspec(dllexport) DWORD WINAPI ParkInCallback(LPVOID ev) { const BOOL b = EnumDisplayMonitors(nullptr, nullptr, Cb, (LPARAM)ev); return b + 1; }
extern "C" __declspec(dllexport) DWORD WINAPI FreeSelf(LPVOID) { FreeLibraryAndExitThread(s_self, 0); }
BOOL APIENTRY DllMain(HMODULE h, DWORD why, LPVOID) { if (why == DLL_PROCESS_ATTACH) s_self = h; return TRUE; }
