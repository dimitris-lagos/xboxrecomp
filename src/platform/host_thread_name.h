/*
 * host_thread_name.h - name a host thread for debuggers and profilers
 *
 * The runtime runs a dozen host threads beside the title's own (the
 * pushbuffer executor, the kickoff ack, the timer, the APU frame, the
 * present thread...). Named, a profiler or a per-thread CPU sample shows
 * which one is busy without symbol lookups. SetThreadDescription exists from
 * Windows 10 1607 on, so it is looked up at run time; elsewhere this does
 * nothing.
 */

#ifndef HOST_THREAD_NAME_H
#define HOST_THREAD_NAME_H

#if defined(_WIN32)
#include <windows.h>

static inline void host_thread_name(HANDLE thread, const wchar_t *name)
{
    typedef HRESULT (WINAPI *set_desc_fn)(HANDLE, PCWSTR);
    static set_desc_fn set_desc;
    static int looked_up;

    if (!looked_up) {
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        if (k32)
            set_desc = (set_desc_fn)(void (*)(void))
                       GetProcAddress(k32, "SetThreadDescription");
        looked_up = 1;
    }
    if (set_desc && thread)
        set_desc(thread, name);
}
#else
#define host_thread_name(thread, name) ((void)(thread), (void)(name))
#endif

#endif /* HOST_THREAD_NAME_H */
