/*
 * slow_frame.c - who had the processor during a slow frame
 *
 * A frame that takes twice as long as its neighbours on a weak machine has one
 * of four causes: a thread of ours did more work, another process ran, the
 * system was busy with interrupts, or nobody ran and everyone waited. The
 * averages of [THREAD-CPU] cannot tell them apart, and a sampler disturbs a
 * single core. So the CPU times of the process' threads and of the system are
 * read at every flip (one short call each), and a slow frame prints the
 * difference on one [SLOW-FRAME] line. Windows advances these times at the
 * clock interrupt, every 10-16 ms: good enough for a frame that lost 50 ms.
 *
 * Every minute one [OTHER-CPU] line names the busiest other processes.
 *
 * On with RECOMP_THREAD_CPU=1.
 */
#include "slow_frame.h"

#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_THREADS 64
#define MAX_PROCS   128

typedef LONG (WINAPI *QuerySystemFn)(int, PVOID, ULONG, PULONG);
typedef LONG (WINAPI *QueryThreadFn)(HANDLE, int, PVOID, ULONG, PULONG);

typedef struct {
    HANDLE h;
    DWORD tid;
    uintptr_t start;
    uint64_t cpu, d;            /* 100 ns: last flip's total, this frame's share */
} Thr;

typedef struct { LARGE_INTEGER idle, kernel, user, dpc, interrupt; ULONG count; } CpuTimes;

static Thr s_thr[MAX_THREADS];
static volatile LONG s_nthr;    /* grows only; entries below it are complete */
static QuerySystemFn s_query_system;
static QueryThreadFn s_query_thread;
static int s_cpus = 1;

static uint64_t ft64(FILETIME f)
{
    return ((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime;
}

extern int xbox_HostNextThread(void *prev, void **next, unsigned long *tid);

/* Threads started since the last look get a handle. */
static int known_thread(DWORD tid)
{
    LONG i, n = s_nthr;
    for (i = 0; i < n; i++)
        if (s_thr[i].tid == tid)
            return 1;
    return 0;
}

static void keep_thread(HANDLE h, DWORD tid)
{
    LONG n = s_nthr;
    Thr *t = &s_thr[n];
    FILETIME c, x, k, u;

    t->h = h;
    t->tid = tid;
    t->start = 0;
    if (s_query_thread)
        s_query_thread(h, 9 /* ThreadQuerySetWin32StartAddress */, &t->start, sizeof t->start, NULL);
    t->cpu = GetThreadTimes(h, &c, &x, &k, &u) ? ft64(k) + ft64(u) : 0;
    InterlockedExchange(&s_nthr, n + 1);
}

static void find_threads(void)
{
    THREADENTRY32 te;
    DWORD pid = GetCurrentProcessId();
    HANDLE snap, prev = NULL;
    void *h;
    unsigned long tid;
    int more = xbox_HostNextThread(NULL, &h, &tid);

    if (more >= 0) {
        while (more > 0) {
            const int keep = s_nthr < MAX_THREADS && !known_thread(tid);
            if (keep)
                keep_thread((HANDLE)h, tid);
            prev = (HANDLE)h;
            more = xbox_HostNextThread(prev, &h, &tid);
            if (!keep)
                CloseHandle(prev);
        }
        return;
    }
    snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return;
    te.dwSize = sizeof te;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        HANDLE t;
        if (te.th32OwnerProcessID != pid || s_nthr == MAX_THREADS || known_thread(te.th32ThreadID))
            continue;
        t = OpenThread(THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (t)
            keep_thread(t, te.th32ThreadID);
    }
    CloseHandle(snap);
}

/* The busiest other processes since the last call. */
static void other_processes(void)
{
    static struct { uintptr_t pid; uint64_t cpu; } old[MAX_PROCS];
    static int nold;
    static uint64_t last;
    static ULONG cap = 256 * 1024;
    struct { uintptr_t pid; uint64_t cpu, d; char name[24]; } now[MAX_PROCS], best;
    /* SYSTEM_PROCESS_INFORMATION, the part that has not changed since NT 5:
     * next, threads, 48 bytes, user, kernel, name, priority, pid. */
    typedef struct {
        ULONG next, threads;
        BYTE skip[32];
        LARGE_INTEGER user, kernel;
        USHORT len, max;
        WCHAR *name;
        LONG priority;
        HANDLE pid;
    } Info;
    BYTE *buf, *p;
    FILETIME ft;
    uint64_t wall;
    int n = 0, i, j, shown = 0;

    buf = s_query_system ? (BYTE *)malloc(cap) : NULL;
    if (!buf)
        return;
    if (s_query_system(5 /* SystemProcessInformation */, buf, cap, NULL) < 0) {
        free(buf);
        if (cap < 4u * 1024 * 1024)
            cap *= 2;
        return;
    }
    GetSystemTimeAsFileTime(&ft);
    wall = ft64(ft) - last;
    for (p = buf; n < MAX_PROCS; p += ((Info *)p)->next) {
        const Info *q = (const Info *)p;
        now[n].pid = (uintptr_t)q->pid;
        now[n].cpu = (uint64_t)(q->user.QuadPart + q->kernel.QuadPart);
        now[n].d = 0;
        for (i = 0; i < (int)sizeof now[n].name - 1 && q->name && i < q->len / 2; i++)
            now[n].name[i] = q->name[i] < 127 ? (char)q->name[i] : '?';
        now[n].name[i] = 0;
        for (j = 0; j < nold; j++)
            if (old[j].pid == now[n].pid && now[n].cpu >= old[j].cpu)
                now[n].d = now[n].cpu - old[j].cpu;
        n++;
        if (!q->next)
            break;
    }
    free(buf);
    if (last) {
        fprintf(stderr, "  [OTHER-CPU] %u ms wall, other processes (ms):",
                (unsigned)(wall / 10000));
        for (i = 0; i < n; i++) {       /* by time, the idle process (0) and ours left out */
            for (j = i + 1; j < n; j++)
                if (now[j].d > now[i].d) {
                    best = now[i]; now[i] = now[j]; now[j] = best;
                }
            if (!now[i].d || shown == 6)
                break;
            if (now[i].pid == 0 || now[i].pid == GetCurrentProcessId())
                continue;
            fprintf(stderr, " %s %u", now[i].name[0] ? now[i].name : "?",
                    (unsigned)(now[i].d / 10000));
            shown++;
        }
        fprintf(stderr, "\n");
    }
    for (i = 0; i < n; i++) {
        old[i].pid = now[i].pid;
        old[i].cpu = now[i].cpu;
    }
    nold = n;
    last = ft64(ft);
}

static DWORD WINAPI keeper(LPVOID unused)
{
    (void)unused;
    /* The second walks every process of the machine, ~15 ms on a desktop: a
     * slow frame each time on one processor, so once a minute. */
    for (unsigned i = 0;; i++) {
        find_threads();
        if (i % 6 == 0)
            other_processes();
        Sleep(10000);
    }
}

static int start(void)
{
    const char *e = getenv("RECOMP_THREAD_CPU");
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    SYSTEM_INFO si;
    HANDLE t;

    if (!e || !*e || *e == '0' || !nt)
        return 0;
    s_query_system = (QuerySystemFn)(void (*)(void))GetProcAddress(nt, "NtQuerySystemInformation");
    s_query_thread = (QueryThreadFn)(void (*)(void))GetProcAddress(nt, "NtQueryInformationThread");
    GetSystemInfo(&si);
    s_cpus = si.dwNumberOfProcessors < 1 ? 1 : si.dwNumberOfProcessors > 64 ? 64
                                             : (int)si.dwNumberOfProcessors;
    t = CreateThread(NULL, 128 * 1024, keeper, NULL, 0, NULL);
    if (!t)
        return 0;
    SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
    CloseHandle(t);
    return 1;
}

int slow_frame_flip(double ms)
{
    int told = 0;
    static int on = -1, frames;
    static double avg;
    static uint64_t idle0, busy0, dpc0;
    static CpuTimes c[64];
    uint64_t idle = 0, busy = 0, dpc = 0, ours = 0;
    uintptr_t exe = (uintptr_t)GetModuleHandleW(NULL);
    DWORD_PTR mask = ~(DWORD_PTR)0, all;
    static DWORD_PTR mask0;
    LONG i, n;
    int k;

    if (on < 0)
        on = start();
    if (!on)
        return 0;
    GetProcessAffinityMask(GetCurrentProcess(), &mask, &all);
    if (s_query_system
        && s_query_system(8 /* SystemProcessorPerformanceInformation */, c,
                          (ULONG)(s_cpus * sizeof c[0]), NULL) >= 0)
        for (k = 0; k < s_cpus; k++) {      /* kernel time includes the idle time */
            if (k < (int)(8 * sizeof mask) && !(mask >> k & 1))
                continue;                   /* a processor we may not use */
            idle += (uint64_t)c[k].idle.QuadPart;
            busy += (uint64_t)(c[k].kernel.QuadPart + c[k].user.QuadPart - c[k].idle.QuadPart);
            dpc += (uint64_t)(c[k].dpc.QuadPart + c[k].interrupt.QuadPart);
        }
    n = s_nthr;
    for (i = 0; i < n; i++) {
        FILETIME cr, x, kt, u;
        s_thr[i].d = 0;
        if (GetThreadTimes(s_thr[i].h, &cr, &x, &kt, &u)) {
            uint64_t t = ft64(kt) + ft64(u);
            s_thr[i].d = t - s_thr[i].cpu;
            s_thr[i].cpu = t;
            ours += s_thr[i].d;
        }
    }
    if (mask == mask0 && ++frames > 60 && ms > 25.0 && ms > avg * 1.6 && ms < 3000.0) {
        fprintf(stderr, "  [SLOW-FRAME] %.0f ms (usual %.0f): idle %.0f, interrupts %.0f,"
                " outside the process %.0f, ours %.0f:", ms, avg, (idle - idle0) / 1e4,
                (dpc - dpc0) / 1e4, ((double)(busy - busy0) - (double)ours) / 1e4, ours / 1e4);
        for (k = 0; k < 4; k++) {
            LONG b = -1;
            for (i = 0; i < n; i++)
                if (s_thr[i].d && (b < 0 || s_thr[i].d > s_thr[b].d))
                    b = i;
            if (b < 0)
                break;
            fprintf(stderr, " %lu@exe+%X %.0f", (unsigned long)s_thr[b].tid,
                    (unsigned)(s_thr[b].start - exe), s_thr[b].d / 1e4);
            s_thr[b].d = 0;
        }
        fprintf(stderr, "\n");
        told = 1;
    }
    avg += (ms - avg) * (ms > avg * 1.6 && frames > 60 ? 0.005 : 0.05);
    idle0 = idle;
    busy0 = busy;
    dpc0 = dpc;
    mask0 = mask;
    return told;
}
#else
int slow_frame_flip(double ms) { (void)ms; return 0; }
#endif
