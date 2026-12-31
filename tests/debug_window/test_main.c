/*
 * debug_window: the live debug window's text (src/kernel/recomp_debug_view.c)
 *
 * The window is a thin shell over three things a test can check without
 * looking at it: the linker map that names host frames, the guest names
 * file, and the formatter. The map part runs on a small map written here
 * and on this test's own /MAP output; the formatter part on a live capture
 * of a registered worker that blocks inside a fake kernel call, in a
 * function of its own called from a "lifted" one (sub_00012345), so the
 * text has to show the call, its nesting, and both frames by name.
 *
 * RECOMP_DEBUG_WINDOW=1 is set and RECOMP_SNAPSHOT is not: the thread
 * registry has to come on for the window alone. The window itself opens
 * during the run; whether it did is reported, not required (a headless
 * session may have no desktop).
 *
 * Windows x64: suspension and the unwind are Win32.
 */

#include "kernel.h"
#include "recomp_debug_view.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

/* The runtime links against a title's dispatch; this test has none. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static int g_failures;

static void check(int ok, const char *what)
{
    printf("  %-62s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok)
        g_failures++;
}

/* ---- a map written by hand ------------------------------------------------ */

static const char k_map[] =
    " debug_window_fake\r\n"
    "\r\n"
    " Preferred load address is 0000000140000000\r\n"
    "\r\n"
    "  Address         Publics by Value              Rva+Base               Lib:Object\r\n"
    "\r\n"
    " 0000:00000000       __guard_flags              0000000000000000     <absolute>\r\n"
    " 0001:00000000       sub_00011000               0000000140001000 f   recomp_0.obj\r\n"
    " 0001:00000100       sub_00011200_gen           0000000140001100 f   recomp_0.obj\r\n"
    " 0001:00000200       xbox_KeWaitForSingleObject 0000000140001200 f   xbox_kernel:kernel_sync.obj\r\n"
    " 0002:00000000       g_some_table               0000000140005000     recomp_0.obj\r\n"
    "\r\n"
    " Static symbols\r\n"
    "\r\n"
    " 0001:00000300       local_helper               0000000140001300 f   recomp_0.obj\r\n";

static const char k_names[] =
    "{\n"
    "  \"0x00011000\": \"MainLoop\",\n"
    "  \"0x00011200\" : \"Render\\\"Pass\\\"\",\n"
    "  \"0x00013000\": \"sub_00013000\",\n"         /* generic: ignored */
    "  \"0x00012345\": \"TestBlockingCaller\"\n"
    "}\n";

static void test_map_text(void)
{
    const uint64_t base = 0x7FF612340000ull;
    recomp_symbols *s = recomp_symbols_new();
    char buf[160];
    int guest = 0;

    puts("map and names:");
    check(recomp_symbols_load_map_text(s, k_map, sizeof k_map - 1) == 4,
          "the map's four functions are read, the data symbol is not");
    recomp_symbols_set_module(s, base, 0x10000);
    check(recomp_symbols_lookup(s, base + 0x1050) &&
          !strcmp(recomp_symbols_lookup(s, base + 0x1050), "sub_00011000"),
          "an address inside sub_00011000 maps to it");
    check(recomp_symbols_lookup(s, base + 0x1301) &&
          !strcmp(recomp_symbols_lookup(s, base + 0x1301), "local_helper"),
          "static symbols count too");
    check(recomp_symbols_lookup(s, base - 0x10) == NULL,
          "an address outside the module maps to nothing");

    check(recomp_symbols_load_names_text(s, k_names, sizeof k_names - 1) == 3,
          "names: three read, the generic one skipped");
    check(recomp_symbols_guest_name(s, 0x00011200) &&
          !strcmp(recomp_symbols_guest_name(s, 0x00011200), "Render\"Pass\""),
          "names: escapes are decoded");
    {
        static const char bad[] = "{\"0x1\": \"A\" \"0x2\": \"B\"}";
        check(recomp_symbols_load_names_text(s, bad, sizeof bad - 1) == -1,
              "names: a missing comma is a syntax error");
    }

    recomp_symbols_describe(s, base + 0x1050, &guest, buf, sizeof buf);
    check(guest && !strcmp(buf, "sub_00011000 MainLoop"), "describe: a lifted function, with its name");
    recomp_symbols_describe(s, base + 0x1110, &guest, buf, sizeof buf);
    check(guest && !strcmp(buf, "sub_00011200 Render\"Pass\""), "describe: a _gen function is the same guest function");
    recomp_symbols_describe(s, base + 0x1100, &guest, buf, sizeof buf);
    check(guest && !strncmp(buf, "sub_00011000", 12),
          "describe: a return address at a function's end names its caller");
    recomp_symbols_describe(s, base + 0x1250, &guest, buf, sizeof buf);
    check(!guest && !strcmp(buf, "xbox_KeWaitForSingleObject"), "describe: a runtime function");

    check(recomp_kernel_ordinal_name(159) && !strcmp(recomp_kernel_ordinal_name(159), "KeWaitForSingleObject"),
          "ordinal 159 is KeWaitForSingleObject (from kernel_bridge.c)");
    check(recomp_kernel_ordinal_name(255) && !strcmp(recomp_kernel_ordinal_name(255), "PsCreateSystemThreadEx"),
          "ordinal 255 is PsCreateSystemThreadEx");
    check(recomp_kernel_ordinal_name(9999) == NULL, "an unknown ordinal has no name");
    recomp_symbols_free(s);
}

/* ---- a live capture ---------------------------------------------------------- */

static HANDLE g_release;
static volatile LONG g_worker_ready;
static DWORD g_worker_tid;
static volatile LONG g_waits_done;

void debugwin_worker_waits_here(void);
void sub_00012345(void);

/* Where the worker blocks. The store after the wait keeps the call a call:
 * as a tail call, the function's frame would be gone from the stack. */
__declspec(noinline) void debugwin_worker_waits_here(void)
{
    WaitForSingleObject(g_release, INFINITE);
    InterlockedIncrement(&g_waits_done);
}

/* Named as a lifted function is, so the map calls it guest code. */
__declspec(noinline) void sub_00012345(void)
{
    debugwin_worker_waits_here();
    InterlockedIncrement(&g_waits_done);
}

static DWORD WINAPI worker_main(LPVOID p)
{
    (void)p;
    g_worker_tid = GetCurrentThreadId();
    xbox_SnapshotRegisterThread("test-worker");
    xbox_SnapshotKernelEnter(255);      /* PsCreateSystemThreadEx ... */
    xbox_SnapshotGuestEnter();          /* ... runs guest code ... */
    xbox_SnapshotKernelEnter(159);      /* ... which waits */
    InterlockedExchange(&g_worker_ready, 1);
    sub_00012345();
    xbox_SnapshotKernelLeave();
    xbox_SnapshotGuestLeave();
    xbox_SnapshotKernelLeave();
    return 0;
}

static char g_text[256 * 1024];
static XBOX_THREAD_VIEW g_views[32];

static void test_live(void)
{
    char path[MAX_PATH + 8], *dot;
    recomp_symbols *s = recomp_symbols_new();
    HMODULE exe = GetModuleHandleA(NULL);
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)((const char *)exe +
                                  ((const IMAGE_DOS_HEADER *)exe)->e_lfanew);
    const XBOX_THREAD_VIEW *v = NULL;
    RECOMP_DEBUG_STATUS st;
    XBOX_FIBER_VIEW fib;
    HANDLE worker;
    const char *sym;
    int n, i, tries;

    puts("live capture:");
    GetModuleFileNameA(NULL, path, MAX_PATH);
    dot = strrchr(path, '.');
    strcpy(dot ? dot : path + strlen(path), ".map");
    n = recomp_symbols_load_map(s, path);
    check(n > 100, "this test's own map (/MAP) is read");
    recomp_symbols_set_module(s, (uint64_t)(uintptr_t)exe, nt->OptionalHeader.SizeOfImage);
    sym = recomp_symbols_lookup(s, (uint64_t)(uintptr_t)debugwin_worker_waits_here + 4);
    check(sym && !strcmp(sym, "debugwin_worker_waits_here"), "a known function's address maps to its name");
    check(recomp_symbols_load_names_text(s, k_names, sizeof k_names - 1) == 3, "the names load beside it");

    g_release = CreateEventA(NULL, TRUE, FALSE, NULL);
    worker = CreateThread(NULL, 0, worker_main, NULL, 0, NULL);
    while (!g_worker_ready)
        Sleep(5);
    check(xbox_SnapshotOn(), "RECOMP_DEBUG_WINDOW alone turns the thread registry on");
    Sleep(150);                          /* a measurable time in the call */

    n = xbox_SnapshotThreads(g_views, 32);
    for (i = 0; i < n; i++)
        if (g_views[i].tid == g_worker_tid)
            v = &g_views[i];
    check(v != NULL, "xbox_SnapshotThreads() captures the worker");
    check(v && v->alive && v->suspended, "  alive, and it was suspended for the capture");
    check(v && v->in_kernel && v->ordinal == 159 && v->ms >= 100, "  in ordinal 159, for the time it waited");
    check(v && v->nest == 3 && v->nest_ordinal[0] == 255 && v->nest_ordinal[1] == 0,
          "  nested 255 > guest > 159");

    memset(&st, 0, sizeof st);
    st.uptime_ms = 12345;
    st.frames = 77;
    st.fps = 59.9;
    st.frame_seen = 1;
    st.ms_since_frame = 16;
    st.cpu_owner_tid = 4242;
    st.fibers_total = 1;
    memset(&fib, 0, sizeof fib);
    fib.esp = 0x0012FF00;
    fib.owner_tid = 4242;
    fib.frames = 1;
    fib.frame[0] = (uint64_t)(uintptr_t)sub_00012345 + 8;
    recomp_debug_format(g_text, sizeof g_text, s, &st, v, v ? 1 : 0, &fib, 1);
    {
        char key[64];
        snprintf(key, sizeof key, "thread %lu \"test-worker\"  alive", (unsigned long)g_worker_tid);
        check(strstr(g_text, key) != NULL, "text: the worker's line");
    }
    check(strstr(g_text, "frames 77   59.9 fps   last frame 16 ms ago") != NULL, "text: frames, fps, last frame");
    check(strstr(g_text, "guest CPU held by tid 4242") != NULL, "text: the guest CPU's owner");
    check(strstr(g_text, "  in KeWaitForSingleObject (159) for ") != NULL, "text: the kernel call it is in");
    check(strstr(g_text, "  via PsCreateSystemThreadEx (255) ") != NULL &&
          strstr(g_text, " > [guest] ") != NULL && strstr(g_text, " > KeWaitForSingleObject (159) ") != NULL,
          "text: the nesting chain");
    check(strstr(g_text, "debugwin_worker_waits_here") != NULL, "text: the host stack names the wait");
    check(strstr(g_text, "\r\n    sub_00012345 TestBlockingCaller\r\n") != NULL,
          "text: the lifted caller on its own line, with its guest name");
    check(strstr(g_text, "fiber esp 0x0012FF00  last on tid 4242") != NULL, "text: the fiber");
    {
        const char *f = strstr(g_text, "fiber esp");
        check(f && strstr(f, "    sub_00012345 TestBlockingCaller") != NULL, "text: the fiber's frame by name");
    }

    {
        char small[300];
        size_t len = recomp_debug_format(small, sizeof small, s, &st, v, v ? 1 : 0, &fib, 1);
        check(len < sizeof small && strstr(small, "... (truncated)") != NULL,
              "text: a small buffer ends in a truncation line");
    }

    /* The window opens on its own thread; it must not be needed for the above. */
    for (tries = 0; tries < 40 && !FindWindowA("xboxrecomp_debug_window", NULL); tries++)
        Sleep(50);
    printf("  INFO: the debug window %s\n",
           FindWindowA("xboxrecomp_debug_window", NULL) ? "opened" : "did not open (no desktop?)");

    SetEvent(g_release);
    WaitForSingleObject(worker, 5000);
    CloseHandle(worker);
    recomp_symbols_free(s);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    _putenv_s("RECOMP_SNAPSHOT", "");
    _putenv_s("RECOMP_DEBUG_WINDOW", "1");
    puts("debug_window:");
    test_map_text();
    test_live();
    if (argc > 1 && !strcmp(argv[1], "--dump"))
        fputs(g_text, stdout);
    printf("RESULT: %s (%d failure(s))\n", g_failures ? "FAIL" : "PASS", g_failures);
    return g_failures ? 1 : 0;
}
