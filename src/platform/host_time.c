/*
 * host_time.c - see host_time.h.
 *
 * Windows (and Wine): QueryPerformanceCounter, and a high-resolution
 * waitable timer per thread (Windows 10 1803+; Wine has it too), which waits
 * to the 100 ns unit where Sleep rounds to the system tick. Without one,
 * Sleep in whole milliseconds, rounded up.
 * POSIX: CLOCK_MONOTONIC and nanosleep.
 */
#include "host_time.h"

#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>
/* Not xbox_winnt.h's XBOX_THREAD_LOCAL: that header is the POSIX build's
 * Win32 vocabulary and is not included on Windows here. */
#if defined(_MSC_VER)
#define HOST_THREAD_LOCAL __declspec(thread)
#else
#define HOST_THREAD_LOCAL _Thread_local
#endif
#else
#include <time.h>
#include <pthread.h>
#include <unistd.h>
#ifdef __APPLE__
#include <stdio.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#endif
#endif

#if defined(_WIN32) && defined(_MSC_VER) && (defined(_M_IX86) || defined(_M_X64))
#define HOST_TICK_CLOCK 1
#include <intrin.h>
/*
 * QueryPerformanceCounter on an old single-processor PC reads a timer in the
 * chipset: a system call and a port, about a microsecond, where a title's
 * kernel calls ask for the time thousands of times a frame. There the
 * processor's own counter measures from the last clock interrupt, and the
 * first question after each interrupt asks QueryPerformanceCounter again. So
 * an error never lasts longer than a tick, also when the counter stands still
 * or slows down while the processor sleeps: only an interrupt wakes it.
 * The scale is kept 1/8192 low, so that time steps forward at a tick; what the
 * measuring of the scale was off by is held back, so it never steps back.
 * Used with one processor; RECOMP_HOST_CLOCK=qpc or tick chooses.
 */
typedef struct { uint32_t tick; uint32_t tsc; uint64_t ns, last; } host_clock_anchor;
static HOST_THREAD_LOCAL host_clock_anchor t_anchor;
static volatile long s_clock_mode;      /* 0 not decided, 1 QueryPerformanceCounter, 2 the tick clock */
static uint32_t s_ns_per_cycle;         /* 4.28 fixed point */

/* The interrupt time's low word in the page Windows shares with every process
 * (KUSER_SHARED_DATA, at the same address since NT): changes at each tick. */
static __forceinline uint32_t host_tick(void)
{
    return *(volatile const uint32_t *)(uintptr_t)0x7FFE0008u;
}

static uint64_t host_qpc_ns(void);

static void host_clock_choose(void)
{
    const char *e = getenv("RECOMP_HOST_CLOCK");
    SYSTEM_INFO si;
    uint64_t n0, n1, c0, c1, scale;
    int i, want;

    GetSystemInfo(&si);
    want = e && *e ? *e == 't' : si.dwNumberOfProcessors == 1;
    n0 = host_qpc_ns(), c0 = __rdtsc();
    for (i = 0; i < 100; i++)
        host_qpc_ns();
    n1 = host_qpc_ns();
    fprintf(stderr, "[CLOCK] QueryPerformanceCounter takes %u ns; %s\n", (unsigned)((n1 - n0) / 101),
            want ? "the processor's counter is read between clock ticks" : "used for every reading");
    if (want) {
        while ((n1 = host_qpc_ns()) - n0 < 5000000u)
            ;
        c1 = __rdtsc();
        scale = ((n1 - n0) << 28) / (c1 - c0 ? c1 - c0 : 1);
        scale -= scale >> 13;
        want = scale && scale < 0xFFFFFFFFu;
        s_ns_per_cycle = (uint32_t)scale;
    }
    _InterlockedExchange(&s_clock_mode, want ? 2 : 1);
}

uint64_t xbox_HostNowNs(void)
{
    if (s_clock_mode == 2) {
        host_clock_anchor *a = &t_anchor;
        const uint32_t tick = host_tick(), tsc = (uint32_t)__rdtsc();
        if (tick == a->tick && a->ns) {
            a->last = a->ns + (__emulu(tsc - a->tsc, s_ns_per_cycle) >> 28);
            return a->last;
        }
        a->tick = tick;
        a->ns = host_qpc_ns();
        if (a->ns < a->last)
            a->ns = a->last;
        a->tsc = (uint32_t)__rdtsc();
        return a->last = a->ns;
    }
    if (!s_clock_mode)
        host_clock_choose();
    return host_qpc_ns();
}

static uint64_t host_qpc_ns(void)
#else
uint64_t xbox_HostNowNs(void)
#endif
{
#ifdef _WIN32
    static LARGE_INTEGER freq;
    LARGE_INTEGER t;

    if (!freq.QuadPart)
        QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t);
    /* Split so the product never overflows: QPC runs at 10 MHz under Wine
     * and on most hosts, and t * 1e9 would wrap after 29 minutes. */
    return (uint64_t)(t.QuadPart / freq.QuadPart) * 1000000000ull
           + (uint64_t)(t.QuadPart % freq.QuadPart) * 1000000000ull
             / (uint64_t)freq.QuadPart;
#else
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

int xbox_HostClockUsesTick(void)
{
#ifdef HOST_TICK_CLOCK
    if (!s_clock_mode)
        host_clock_choose();
    return s_clock_mode == 2;
#else
    return 0;
#endif
}

#ifdef _WIN32
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

/* The calling thread's high-resolution timer, set to go off in `ns`; NULL
 * where Windows has none. */
static HANDLE host_timer_set(uint64_t ns)
{
    static HOST_THREAD_LOCAL HANDLE timer;
    static HOST_THREAD_LOCAL int timer_failed;
    LARGE_INTEGER due;

    if (!timer && !timer_failed) {
        timer = CreateWaitableTimerExW(NULL, NULL,
                                       CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                       TIMER_ALL_ACCESS);
        timer_failed = !timer;
    }
    due.QuadPart = -(LONGLONG)((ns + 99u) / 100u);   /* relative, 100 ns */
    if (!timer || !SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE))
        return NULL;
    return timer;
}

/* Whether Windows itself has CreateWaitableTimerEx (Vista and later). The XP
 * build links a stand-in (XBOXRECOMP_XP_TARGET) that answers the call above
 * with an ordinary timer, and that one ends on the system tick. */
static int host_has_timer_ex(void)
{
    static volatile LONG has;           /* 0 not asked, 1 yes, 2 no */

    if (!has) {
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        has = k32 && GetProcAddress(k32, "CreateWaitableTimerExW") ? 1 : 2;
    }
    return has == 1;
}

static DWORD host_ms_up(uint64_t ns)
{
    return (DWORD)((ns + 999999u) / 1000000u);
}

static volatile LONG s_tick_one_ms;

void xbox_HostTickOneMs(void)
{
    typedef unsigned (WINAPI *begin_period_fn)(unsigned);
    static volatile LONG asked;
    HMODULE winmm;
    begin_period_fn begin_period;

    if (InterlockedExchange(&asked, 1))
        return;
    winmm = LoadLibraryA("winmm.dll");
    begin_period = winmm ? (begin_period_fn)(void *)GetProcAddress(winmm,
                                                            "timeBeginPeriod")
                         : NULL;
    if (begin_period && begin_period(1) == 0)
        s_tick_one_ms = 1;
}

int xbox_HostWaitEventNs(void *event, uint64_t ns)
{
    HANDLE hs[2];

    /* With the 1 ms tick the plain wait is on time and one system call. */
    if (!s_tick_one_ms) {
        hs[0] = event;
        hs[1] = host_has_timer_ex() ? host_timer_set(ns) : NULL;
        if (hs[1])
            return WaitForMultipleObjects(2, hs, FALSE, INFINITE) == WAIT_OBJECT_0;
        xbox_HostTickOneMs();
    }
    return WaitForSingleObject(event, host_ms_up(ns)) == WAIT_OBJECT_0;
}
#endif

void xbox_HostSleepNs(uint64_t ns)
{
    if (!ns)
        return;
#ifdef _WIN32
    {
        HANDLE timer = host_timer_set(ns);

        if (timer && WaitForSingleObject(timer, INFINITE) == WAIT_OBJECT_0)
            return;
        Sleep(host_ms_up(ns));
    }
#else
    {
        struct timespec ts = { (time_t)(ns / 1000000000u),
                               (long)(ns % 1000000000u) };
        nanosleep(&ts, NULL);
    }
#endif
}

/* The timer thread's wakeable sleep. The deadline is the instant the
 * nanosleep would have ended at (the same clock, the same slop on both
 * hosts), so the vblank schedule keeps its edges; what changes is that
 * KeInsertQueueDpc can end it early. On Windows the high-resolution waitable
 * timer stays, with an auto-reset event beside it: an event signalled before
 * the wait stays signalled, which is the latch. POSIX latches it in a flag
 * under the condition variable's mutex. A wait that returns early for any
 * other reason (a spurious wake-up) costs the caller one pass, which it
 * handles anyway. */
#ifdef _WIN32
static HANDLE s_timer_wake;             /* auto-reset */
static INIT_ONCE s_timer_wake_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK timer_wake_init(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once; (void)param; (void)ctx;
    s_timer_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    return TRUE;
}

void xbox_HostTimerSleepNs(uint64_t ns)
{
    HANDLE hs[2];

    InitOnceExecuteOnce(&s_timer_wake_once, timer_wake_init, NULL, NULL);
    if (!ns || !s_timer_wake) {
        xbox_HostSleepNs(ns);
        return;
    }
    hs[0] = s_timer_wake;
    hs[1] = host_timer_set(ns);
    if (hs[1])
        WaitForMultipleObjects(2, hs, FALSE, INFINITE);
    else
        WaitForSingleObject(s_timer_wake, host_ms_up(ns));
}

void xbox_HostTimerWake(void)
{
    InitOnceExecuteOnce(&s_timer_wake_once, timer_wake_init, NULL, NULL);
    if (s_timer_wake)
        SetEvent(s_timer_wake);
}
#else
static pthread_mutex_t s_timer_wake_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_timer_wake_cv;
static pthread_once_t s_timer_wake_once = PTHREAD_ONCE_INIT;
static int s_timer_wake_pending;

static void timer_wake_init(void)
{
#ifdef __APPLE__
    /* No pthread_condattr_setclock: the relative wait below is on the
     * monotonic clock already. */
    pthread_cond_init(&s_timer_wake_cv, NULL);
#else
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&s_timer_wake_cv, &a);
    pthread_condattr_destroy(&a);
#endif
}

void xbox_HostTimerSleepNs(uint64_t ns)
{
    pthread_once(&s_timer_wake_once, timer_wake_init);
    pthread_mutex_lock(&s_timer_wake_lock);
    if (ns && !s_timer_wake_pending) {
#ifdef __APPLE__
        struct timespec rel = { (time_t)(ns / 1000000000u),
                                (long)(ns % 1000000000u) };
        pthread_cond_timedwait_relative_np(&s_timer_wake_cv,
                                           &s_timer_wake_lock, &rel);
#else
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_sec += (time_t)(ns / 1000000000u);
        ts.tv_nsec += (long)(ns % 1000000000u);
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&s_timer_wake_cv, &s_timer_wake_lock, &ts);
#endif
    }
    s_timer_wake_pending = 0;
    pthread_mutex_unlock(&s_timer_wake_lock);
}

void xbox_HostTimerWake(void)
{
    pthread_once(&s_timer_wake_once, timer_wake_init);
    pthread_mutex_lock(&s_timer_wake_lock);
    s_timer_wake_pending = 1;
    pthread_cond_signal(&s_timer_wake_cv);
    pthread_mutex_unlock(&s_timer_wake_lock);
}
#endif

void xbox_HostTimerThreadInit(void)
{
#ifdef __APPLE__
    /* A 60 Hz period. The computation budget is generous because the timer
     * thread runs guest ISRs and DPCs between sleeps, and it is preemptible.
     * XNU demotes a real-time thread only after seconds of continuous work
     * past its budget, so a guest routine that spins on this thread can hold
     * a core for that long before the scheduler steps in. Refused (a
     * sandbox, a future macOS), the thread stays a normal one: the vblank
     * grid keeps its rate and only the wake-up jitter is the old one. */
    mach_timebase_info_data_t tb;
    thread_time_constraint_policy_data_t p;
    double per_ms;

    if (mach_timebase_info(&tb) != KERN_SUCCESS || !tb.numer)
        return;
    per_ms = 1e6 * (double)tb.denom / (double)tb.numer;
    p.period = (uint32_t)(per_ms * 1000.0 / 60.0);
    p.computation = (uint32_t)(per_ms * 2.0);
    p.constraint = (uint32_t)(per_ms * 8.0);
    p.preemptible = 1;
    {
        kern_return_t kr = thread_policy_set(
            pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
            (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
        if (kr != KERN_SUCCESS)
            fprintf(stderr, "[KERNEL] timer thread: time-constraint policy refused"
                    " (%d); vblank wake-ups may run late by a few ms\n", (int)kr);
    }
#endif
}

int xbox_HostSpinAllowed(void)
{
    static volatile int allowed = -1;
    if (allowed < 0) {
        const char *e = getenv("RECOMP_HOST_SPIN");
        int cpus = 1;
        if (e && (e[0] == '0' || e[0] == '1')) {
            allowed = e[0] == '1';
            fprintf(stderr, "[HOST] spin waits %s (RECOMP_HOST_SPIN)\n", allowed ? "allowed" : "off");
            return allowed;
        }
#ifdef _WIN32
        {
            DWORD_PTR proc = 0, sys = 0;
            if (GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys) && proc) {
                cpus = 0;
                for (; proc; proc &= proc - 1)
                    cpus++;
            } else {
                SYSTEM_INFO si;
                GetSystemInfo(&si);
                cpus = (int)si.dwNumberOfProcessors;
            }
        }
#else
        {
            long n = sysconf(_SC_NPROCESSORS_ONLN);
            cpus = n > 0 ? (int)n : 1;
        }
#endif
        allowed = cpus >= 4;
        fprintf(stderr, "[HOST] %d logical processors for this process: %s\n", cpus,
                allowed ? "short spin waits allowed" : "no spin waits (yield instead)");
    }
    return allowed;
}

