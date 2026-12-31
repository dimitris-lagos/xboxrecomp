/*
 * host_thread_cpu.c - CPU time of every thread of the process, on a log line
 *
 * Where a weak machine's processor goes, without a profiler: on a single-core
 * Windows XP PC the sampler itself is starved and thread names do not exist
 * (SetThreadDescription is Windows 10). So each line lists, per thread, the
 * user and kernel milliseconds since the previous line and the thread's start
 * address (an exe offset that the build's map names), busiest first. Kernel
 * time is what exceptions, page protection changes and driver calls cost;
 * the sampler only ever sees it as "in ntdll".
 *
 * RECOMP_THREAD_CPU=1 turns it on; xbox_HostThreadCpuReport() prints one
 * line set (called from the 600-vblank report; the work runs on a thread of
 * its own).
 */
#if defined(_WIN32)
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

#define MAX_TRACKED 128

typedef struct {
    DWORD    tid;
    uint64_t user, kernel;      /* 100 ns units at the previous line */
    int      seen;
} TrackedThread;

static TrackedThread s_threads[MAX_TRACKED];
static unsigned s_count;
static DWORD s_last_wall;       /* GetTickCount at the previous line (XP has no GetTickCount64) */

typedef LONG (WINAPI *NtQueryInformationThreadFn)(HANDLE, int, PVOID, ULONG, PULONG);

static uint64_t ft64(FILETIME f)
{
    return ((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime;
}

static int enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_THREAD_CPU");
        on = e && *e && *e != '0';
    }
    return on;
}

static TrackedThread *slot(DWORD tid)
{
    unsigned i;
    for (i = 0; i < s_count; i++)
        if (s_threads[i].tid == tid)
            return &s_threads[i];
    if (s_count == MAX_TRACKED)
        return NULL;
    s_threads[s_count].tid = tid;
    s_threads[s_count].user = s_threads[s_count].kernel = 0;
    s_threads[s_count].seen = 0;
    return &s_threads[s_count++];
}

typedef struct {
    DWORD tid;
    uintptr_t start;
    uint32_t user_ms, kernel_ms;
} Row;

static int by_busy(const void *a, const void *b)
{
    const Row *x = (const Row *)a, *y = (const Row *)b;
    uint32_t bx = x->user_ms + x->kernel_ms, by = y->user_ms + y->kernel_ms;
    return bx < by ? 1 : bx > by ? -1 : 0;
}

int xbox_HostNextThread(void *prev, void **next, unsigned long *tid)
{
    typedef LONG (WINAPI *NextThreadFn)(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, HANDLE *);
    typedef DWORD (WINAPI *ThreadIdFn)(HANDLE);
    static NextThreadFn next_thread;
    static ThreadIdFn thread_id;
    static int looked_up;
    HANDLE h = NULL;

    if (!looked_up) {
        HMODULE nt = GetModuleHandleW(L"ntdll.dll"), k = GetModuleHandleW(L"kernel32.dll");
        next_thread = nt ? (NextThreadFn)(void (*)(void))GetProcAddress(nt, "NtGetNextThread") : NULL;
        thread_id = k ? (ThreadIdFn)(void (*)(void))GetProcAddress(k, "GetThreadId") : NULL;
        looked_up = 1;
    }
    if (!next_thread || !thread_id)
        return -1;
    if (next_thread(GetCurrentProcess(), (HANDLE)prev, THREAD_QUERY_INFORMATION, 0, 0, &h) < 0)
        return 0;
    *next = h;
    *tid = thread_id(h);
    return 1;
}

static void report_now(void)
{
    static NtQueryInformationThreadFn query;
    static int looked_up;
    Row rows[MAX_TRACKED];
    unsigned n = 0, i;
    DWORD now = GetTickCount(), wall;
    uint32_t tot_user = 0, tot_kernel = 0;
    uintptr_t exe = (uintptr_t)GetModuleHandleW(NULL);
    DWORD pid = GetCurrentProcessId();
    THREADENTRY32 te;
    HANDLE snap = INVALID_HANDLE_VALUE, cur = NULL;
    void *got;
    unsigned long tid;
    int own, more;

    if (!enabled())
        return;
    if (!looked_up) {
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        query = nt ? (NtQueryInformationThreadFn)(void (*)(void))
                     GetProcAddress(nt, "NtQueryInformationThread") : NULL;
        looked_up = 1;
    }
    /* A snapshot lists the threads of every process: 15-30 ms on a desktop. */
    te.dwSize = sizeof te;
    more = xbox_HostNextThread(NULL, &got, &tid);
    own = more >= 0;
    if (!own) {
        snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE)
            return;
        more = Thread32First(snap, &te);
    }
    for (; more > 0; more = own ? xbox_HostNextThread(cur, &got, &tid) : Thread32Next(snap, &te)) {
        HANDLE h;
        FILETIME c, x, k, u;
        TrackedThread *t;
        uintptr_t start = 0;

        if (own) {
            if (cur)
                CloseHandle(cur);
            h = cur = (HANDLE)got;
            te.th32ThreadID = tid;
            if (n == MAX_TRACKED)
                continue;
        } else {
            if (te.th32OwnerProcessID != pid || n == MAX_TRACKED)
                continue;
            h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
            if (!h)
                continue;
        }
        if (GetThreadTimes(h, &c, &x, &k, &u) && (t = slot(te.th32ThreadID)) != NULL) {
            uint64_t uu = ft64(u), kk = ft64(k);
            if (query)
                query(h, 9 /* ThreadQuerySetWin32StartAddress */, &start, sizeof start, NULL);
            rows[n].tid = te.th32ThreadID;
            rows[n].start = start;
            rows[n].user_ms = (uint32_t)((uu - t->user) / 10000u);
            rows[n].kernel_ms = (uint32_t)((kk - t->kernel) / 10000u);
            tot_user += rows[n].user_ms;
            tot_kernel += rows[n].kernel_ms;
            t->user = uu;
            t->kernel = kk;
            n++;
        }
        if (!own)
            CloseHandle(h);
    }
    if (cur)
        CloseHandle(cur);
    if (!own)
        CloseHandle(snap);
    wall = s_last_wall ? now - s_last_wall : 0;
    s_last_wall = now;
    qsort(rows, n, sizeof rows[0], by_busy);
    fprintf(stderr, "  [THREAD-CPU] %llu ms wall: process user %u ms, kernel %u ms;",
            (unsigned long long)wall, tot_user, tot_kernel);
    for (i = 0; i < n && i < 10; i++) {
        if (!rows[i].user_ms && !rows[i].kernel_ms)
            break;
        if (rows[i].start >= exe && rows[i].start - exe < 0x10000000u)
            fprintf(stderr, " %lu@exe+%X u%u k%u", (unsigned long)rows[i].tid,
                    (unsigned)(rows[i].start - exe), rows[i].user_ms, rows[i].kernel_ms);
        else
            fprintf(stderr, " %lu@%p u%u k%u", (unsigned long)rows[i].tid,
                    (void *)rows[i].start, rows[i].user_ms, rows[i].kernel_ms);
    }
    fprintf(stderr, "\n");
    fflush(stderr);
}

/* The snapshot lists every thread of the system and opens each of ours: tens
 * of ms on a busy desktop. Done on the vblank thread it held back the title's
 * vblank (a 30-65 ms frame every 10 s in a race), so the caller only wakes a
 * thread of its own, below normal priority. */
static HANDLE s_wake;

static DWORD WINAPI report_thread(LPVOID unused)
{
    (void)unused;
    for (;;) {
        WaitForSingleObject(s_wake, INFINITE);
        report_now();
    }
}

void xbox_HostThreadCpuReport(void)
{
    static LONG started;
    HANDLE t;

    if (!enabled())
        return;
    if (InterlockedCompareExchange(&started, 1, 0) == 0) {
        s_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
        t = s_wake ? CreateThread(NULL, 64 * 1024, report_thread, NULL, 0, NULL) : NULL;
        if (t) {
            SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
            CloseHandle(t);
        } else if (s_wake) {
            CloseHandle(s_wake);
            s_wake = NULL;
        }
    }
    if (s_wake)
        SetEvent(s_wake);
}
#else
void xbox_HostThreadCpuReport(void) {}
#endif
