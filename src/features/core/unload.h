#pragma once
// Eject's last gate: is any other thread still inside our code? Used right before FreeLibrary (thread.cpp).
#include <windows.h>
#include <tlhelp32.h>
#include <cstdint>
#include <initializer_list>

namespace unload {

struct Range { uintptr_t lo = 0, hi = 0; };

inline Range CodeOf(HMODULE mod)
{
    auto* base = reinterpret_cast<uint8_t*>(mod);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto* s = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i)
        if (memcmp(s[i].Name, ".text", 6) == 0)
            return { (uintptr_t)base + s[i].VirtualAddress, (uintptr_t)base + s[i].VirtualAddress + s[i].Misc.VirtualSize };
    return {};
}

// p follows a call instruction = a real return address, not a stray pointer into our code
inline bool AfterCall(uintptr_t p, Range r)
{
    if (p < r.lo + 7 || p >= r.hi) return false;
    const auto* c = reinterpret_cast<const uint8_t*>(p);
    if (c[-5] == 0xE8) return true;                                    // call rel32
    for (int n : { 2, 3, 4, 6, 7 })                                    // call r/m64
        if (c[-n] == 0xFF && ((c[1 - n] >> 3) & 7) == 2) return true;
    return false;
}

// First other thread of this process whose RIP or stack is in `r`; 0 = none, -1 = could not tell.
// Raw stack scan, not an unwind: no lock is taken while the thread is suspended. A stale slot can only
// report a thread that already left -- the caller retries, then stays loaded: errs to the safe side.
inline int ThreadInside(Range r)
{
    using Query_t = LONG(WINAPI*)(HANDLE, int, void*, ULONG, ULONG*);
    static const auto query = (Query_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (!query || !r.lo || snap == INVALID_HANDLE_VALUE) { if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap); return -1; }
    int found = 0;
    THREADENTRY32 te{ sizeof(te) };
    for (BOOL ok = Thread32First(snap, &te); ok && !found; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
        HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (!t) { if (GetLastError() != ERROR_INVALID_PARAMETER) found = -1; continue; }   // invalid = already gone
        struct { LONG status; void* teb; void* rest[4]; } info{};
        alignas(16) CONTEXT cx{};
        cx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        const bool haveTeb = query(t, 0, &info, sizeof(info), nullptr) >= 0 && info.teb;
        if (SuspendThread(t) != (DWORD)-1) {
            if (WaitForSingleObject(t, 0) == WAIT_OBJECT_0) {}         // exited under us
            else if (!haveTeb || !GetThreadContext(t, &cx)) found = -1;
            else {
                const uintptr_t top = (uintptr_t)static_cast<NT_TIB*>(info.teb)->StackBase;
                bool in = (cx.Rip >= r.lo && cx.Rip < r.hi) || (cx.Rcx >= r.lo && cx.Rcx < r.hi);   // Rcx: thread not started yet
                for (uintptr_t sp = cx.Rsp & ~(uintptr_t)7; !in && sp < top; sp += 8)
                    in = AfterCall(*reinterpret_cast<uintptr_t*>(sp), r);
                if (in) found = (int)te.th32ThreadID;
            }
            ResumeThread(t);
        }
        CloseHandle(t);
    }
    CloseHandle(snap);
    return found;
}

} // namespace unload
