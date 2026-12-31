/*
 * recomp_snapshot: state snapshots (src/kernel/recomp_snapshot.c)
 *
 * Two registered guest threads, the way the kernel bridge registers them: a
 * worker that enters a kernel call and then blocks inside a function of its
 * own, and the main thread, which runs guest code inside the kernel call that
 * started it, as a title's main thread runs inside PsCreateSystemThreadEx --
 * so it is "running guest code", not "in PsCreateSystemThreadEx". The watcher must notice, without being asked,
 * that every guest thread sits in a kernel call with no frame coming
 * ("blocked"); that frames which were coming have stopped for longer than
 * the stall threshold ("stall", then "stall-later" a second on); and it must
 * answer xbox_StateSnapshot(). Each file has to name the worker's kernel call
 * and carry a host call stack that runs through the function it blocks in --
 * the frame that makes a snapshot worth reading.
 *
 * Windows x64: suspension and the unwind are Win32.
 */

#include "kernel.h"
#include "platform/recomp_snapshot_hook.h"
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

#define DIR "recomp_snapshot_out"

static int g_failures;
static HANDLE g_release;
static volatile LONG g_worker_ready;
static DWORD g_worker_tid;

static void check(int ok, const char *what)
{
    printf("  %-62s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok)
        g_failures++;
}

/* Where the worker blocks; a snapshot's host stack must pass through it.
 * The store after the wait keeps the call a call: as a tail call, the
 * function's frame would be gone from the stack. */
static volatile LONG g_waits_done;

__declspec(noinline) static void worker_waits_here(void)
{
    WaitForSingleObject(g_release, INFINITE);
    InterlockedIncrement(&g_waits_done);
}

static DWORD WINAPI worker_main(LPVOID p)
{
    (void)p;
    g_worker_tid = GetCurrentThreadId();
    xbox_SnapshotRegisterThread("test-worker");
    xbox_SnapshotKernelEnter(159);      /* KeWaitForSingleObject */
    InterlockedExchange(&g_worker_ready, 1);
    worker_waits_here();
    xbox_SnapshotKernelLeave();
    return 0;
}

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    long n;
    char *buf;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = (char *)malloc((size_t)n + 1);
    if (buf) {
        n = (long)fread(buf, 1, (size_t)n, f);
        buf[n] = 0;
    }
    fclose(f);
    return buf;
}

/* Waits up to ms for the snapshot file with this sequence and reason. */
static char *wait_for(int seq, const char *reason, int ms)
{
    char path[256];
    int waited;

    snprintf(path, sizeof path, DIR "/snapshot-%03d-%s.json", seq, reason);
    for (waited = 0; waited <= ms; waited += 50) {
        char *text = read_file(path);
        if (text && strstr(text, "\n}"))
            return text;            /* complete: the closing brace is written last */
        free(text);
        Sleep(50);
    }
    return NULL;
}

/* The worker's entry in a snapshot: from its tid to the next thread. */
static const char *worker_entry(const char *text)
{
    char key[48];
    snprintf(key, sizeof key, "\"tid\": %lu,", (unsigned long)g_worker_tid);
    return strstr(text, key);
}

/* Whether the entry's host frames pass through worker_waits_here. */
static int frames_pass_through_wait(const char *entry)
{
    const char *p = strstr(entry, "\"host_frames\": [");
    uintptr_t lo = (uintptr_t)worker_waits_here, hi = lo + 0x100;

    if (!p)
        return 0;
    p += strlen("\"host_frames\": [");
    while (*p && *p != ']') {
        const char *q = strstr(p, "\"0x");
        unsigned long long v;
        if (!q || q > strchr(p, ']'))
            break;
        v = strtoull(q + 3, NULL, 16);
        if (v > lo && v < hi)
            return 1;
        p = q + 3;
    }
    return 0;
}

static void check_worker(const char *text, const char *label)
{
    const char *w = text ? worker_entry(text) : NULL;
    char what[96];

    snprintf(what, sizeof what, "%s: the worker is in it", label);
    check(w != NULL, what);
    snprintf(what, sizeof what, "%s:   inside ordinal 159", label);
    check(w && strstr(w, "\"ordinal\": 159") != NULL, what);
    snprintf(what, sizeof what, "%s:   its host stack runs through the wait", label);
    check(w && frames_pass_through_wait(w), what);
}

int main(void)
{
    HANDLE worker;
    char *text;
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    _putenv_s("RECOMP_SNAPSHOT", DIR);
    _putenv_s("RECOMP_SNAPSHOT_STALL_MS", "300");
    /* Leftovers of an earlier run would answer for this one. */
    for (i = 1; i <= 6; i++) {
        static const char *const r[] = { "blocked", "stall", "stall-later", "api" };
        int k;
        for (k = 0; k < 4; k++) {
            char path[256];
            snprintf(path, sizeof path, DIR "/snapshot-%03d-%s.json", i, r[k]);
            DeleteFileA(path);
        }
    }

    puts("recomp_snapshot:");
    g_release = CreateEventA(NULL, TRUE, FALSE, NULL);
    xbox_SnapshotRegisterThread("test-main");
    check(xbox_SnapshotOn(), "RECOMP_SNAPSHOT turns snapshots on");
    xbox_SnapshotKernelEnter(255);      /* PsCreateSystemThreadEx ... */
    xbox_SnapshotGuestEnter();          /* ... runs the title's main thread */

    worker = CreateThread(NULL, 0, worker_main, NULL, 0, NULL);
    while (!g_worker_ready)
        Sleep(5);

    /* Both threads in a kernel call, no frame: blocked, within about 1 s. */
    xbox_SnapshotKernelEnter(99);       /* KeDelayExecutionThread */
    text = wait_for(1, "blocked", 4000);
    xbox_SnapshotKernelLeave();
    check(text != NULL, "every thread in the kernel and no frame: a 'blocked' snapshot");
    check_worker(text, "blocked");
    check(text && strstr(text, "\"ordinal\": 99") != NULL, "blocked: the main thread's call is in it too");
    free(text);

    /* Frames for half a second, then none: a stall, and a second one later. */
    for (i = 0; i < 50; i++) {
        recomp_snapshot_note_frame();
        Sleep(10);
    }
    text = wait_for(2, "stall", 3000);
    check(text != NULL, "frames that stop: a 'stall' snapshot");
    check(text && strstr(text, "\"frames\": 50,") != NULL, "stall: it counts the frames seen");
    check_worker(text, "stall");
    {
        char key[48];
        const char *m;
        snprintf(key, sizeof key, "\"tid\": %lu,", (unsigned long)GetCurrentThreadId());
        m = text ? strstr(text, key) : NULL;
        check(m && strstr(m, "\"nesting\": [{\"ordinal\": 255, ") != NULL
                && strstr(m, "{\"ordinal\": 0, ") != NULL,
              "stall: the main thread's nesting is 255 > guest");
        check(m && strstr(m, "\"kernel_call\": null") != NULL
                && strstr(m, "\"kernel_call\": null") < strstr(m, "\"host_frames\""),
              "stall:   so it runs guest code, in no kernel call");
    }
    free(text);
    text = wait_for(3, "stall-later", 3000);
    check(text != NULL, "  and a 'stall-later' one a second on");
    free(text);

    /* On request. */
    xbox_StateSnapshot("api");
    text = wait_for(4, "api", 2000);
    check(text != NULL, "xbox_StateSnapshot(): a snapshot on request");
    check_worker(text, "api");
    free(text);

    xbox_SnapshotGuestLeave();
    xbox_SnapshotKernelLeave();
    SetEvent(g_release);
    WaitForSingleObject(worker, 5000);
    CloseHandle(worker);

    printf("RESULT: %s (%d failure(s))\n", g_failures ? "FAIL" : "PASS", g_failures);
    return g_failures ? 1 : 0;
}
