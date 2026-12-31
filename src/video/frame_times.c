/*
 * frame_times.c - the flip interval log (see frame_times.h).
 *
 * The flip only stores the interval in a ring; a thread of its own writes the
 * file five times a second. Writing it on the presenting thread put the disk
 * in the frame: on a busy hard disk the flush every 32 flips took 30-45 ms.
 * A killed process loses at most the last 200 ms.
 */
#include "frame_times.h"
#include "frame_pace.h"
#include "slow_frame.h"

#include "../platform/host_sampler.h"
#include "../platform/host_thread_name.h"
#include "../platform/recomp_settings.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

/* RECOMP_FRAME_TIMES: the flip intervals, from the submit thread (one
 * producer) to ft_writer (one consumer). 64 K entries are six minutes at
 * 180 fps; the writer empties the ring every 200 ms. */
#define FT_RING (1u << 16)
static FILE *s_ft_file;
static float s_ft_ring[FT_RING];
static volatile LONG s_ft_w, s_ft_r, s_ft_lost;

static void ft_put(float ms)
{
    LONG w = s_ft_w;
    if ((ULONG)(w - InterlockedCompareExchange(&s_ft_r, 0, 0)) >= FT_RING) {
        InterlockedIncrement(&s_ft_lost);   /* the writer is far behind */
        return;
    }
    s_ft_ring[(ULONG)w & (FT_RING - 1)] = ms;
    InterlockedExchange(&s_ft_w, w + 1);
}

static DWORD WINAPI ft_writer(LPVOID unused)
{
    LONG r = 0, lost = 0;
    (void)unused;
    host_thread_name(GetCurrentThread(), L"frame-times");
    for (;;) {
        LONG w, l;
        Sleep(200);
        w = InterlockedCompareExchange(&s_ft_w, 0, 0);
        for (; r != w; r++)
            fprintf(s_ft_file, "%.3f\n", s_ft_ring[(ULONG)r & (FT_RING - 1)]);
        InterlockedExchange(&s_ft_r, r);
        l = InterlockedCompareExchange(&s_ft_lost, 0, 0);
        if (l != lost) {
            fprintf(stderr, "  RECOMP_FRAME_TIMES: %ld flip intervals not written"
                            " (the file's writer fell behind)\n", (long)(l - lost));
            lost = l;
        }
        fflush(s_ft_file);
    }
}

static void ft_start(const char *path)
{
    HANDLE t;
    s_ft_file = fopen(path, "w");
    if (!s_ft_file)
        return;
    fprintf(s_ft_file, "# flip interval ms\n");
    t = CreateThread(NULL, 0, ft_writer, NULL, 0, NULL);
    if (!t) {
        fclose(s_ft_file);
        s_ft_file = NULL;
        return;
    }
    CloseHandle(t);
}

static int ft_asked(const char *name)
{
    const char *e = getenv(name);
    return e && *e && *e != '0';
}

int frame_times_flip(void)
{
    int slow = 0;
    static int init, timed;
    static unsigned frames;
    static LARGE_INTEGER freq, prev;
    LARGE_INTEGER now;
    double ms;

    host_sampler_mark(1);              /* RECOMP_SAMPLE's timeline: a flip */
    if (!init) {
        const char *e = getenv("RECOMP_FRAME_TIMES");
        init = 1;
        QueryPerformanceFrequency(&freq);
        if (e && *e)
            ft_start(e);
        timed = s_ft_file || ft_asked("RECOMP_SAMPLE") || ft_asked("RECOMP_THREAD_CPU");
    }
    if (!timed)
        return 0;                      /* nobody asks how long a frame took */
    QueryPerformanceCounter(&now);
    if (prev.QuadPart) {
        ms = (double)(now.QuadPart - prev.QuadPart) * 1000.0 / (double)freq.QuadPart;
        if (++frames > 30)
            host_sampler_frame(ms);    /* RECOMP_SAMPLE's spike mode */
        if (s_ft_file)
            ft_put((float)ms);
        slow = slow_frame_flip(ms);
    }
    prev = now;
    return slow;
}

/* RECOMP_FPS_CAP: one limit, two places that may hold it (the title's thread
 * or the presenting one), each with a clock and a timer of its own. */
typedef struct {
    double next;                           /* ms; 0: not started */
    HANDLE timer;
    int    timer_asked;
} CapClock;
static volatile double s_cap_period;       /* ms; 0: no limit */
static double s_cap_from, s_cap_per_ms;    /* ms, ticks */
static volatile LONG s_cap_seen;           /* the settings it was read from (recomp_settings.h); 0: none yet */
static volatile LONG s_cap_reading;
static volatile LONG s_cap_title_at;       /* tick count of the title's last wait */
static volatile LONG s_cap_title;          /* the title holds the limit itself */

/* Asked by two threads: one reads the variable, the other goes on with the
 * limit there was, or the first time waits. */
int frame_cap_on(void)
{
    const LONG now = (LONG)g_recomp_settings_number;

    while (s_cap_seen != now) {
        if (InterlockedCompareExchange(&s_cap_reading, 1, 0) == 0) {
            const char *e = getenv("RECOMP_FPS_CAP");
            const int n = e ? atoi(e) : 0;
            const double period = n > 0 ? 1000.0 / n : 0.0;
            if (!s_cap_seen) {
                const char *a = getenv("RECOMP_FPS_CAP_AFTER");
                LARGE_INTEGER q;
                QueryPerformanceFrequency(&q);
                s_cap_per_ms = (double)q.QuadPart / 1000.0;
                QueryPerformanceCounter(&q);
                s_cap_from = (double)q.QuadPart / s_cap_per_ms + (a ? atof(a) * 1000.0 : 0.0);
                if (n > 0)
                    fprintf(stderr, "  [FPS-CAP] %d frames a second, %s s after the first\n", n, a ? a : "0");
            } else if (period != s_cap_period) {
                fprintf(stderr, n > 0 ? "  [FPS-CAP] now %d frames a second\n" : "  [FPS-CAP] no limit now\n", n);
            }
            s_cap_period = period;
            InterlockedExchange(&s_cap_seen, now);
            InterlockedExchange(&s_cap_reading, 0);
            break;
        }
        if (s_cap_seen)
            break;
        Sleep(0);
    }
    return s_cap_period > 0.0;
}

static double cap_now(void)
{
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return (double)q.QuadPart / s_cap_per_ms;
}

/* Sleeps to about 1 ms before the frame is due, then spins. A frame that is
 * more than one period late starts the clock again: the next do not hurry. */
static void cap_wait(CapClock *c)
{
    const double period = s_cap_period;     /* the other thread may read a new one */
    double now = cap_now();

    if (now < s_cap_from)
        return;
    if (!c->timer_asked) {
        /* a high-resolution timer (Windows 10); looked up, as XP has none */
        typedef HANDLE (WINAPI *CreateTimerEx)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
        const HMODULE k = GetModuleHandleW(L"kernel32.dll");
        const CreateTimerEx make = k ? (CreateTimerEx)(void *)GetProcAddress(k, "CreateWaitableTimerExW") : NULL;
        c->timer_asked = 1;
        if (make)
            c->timer = make(NULL, NULL, 0x00000002 /* HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    }
    if (c->next <= 0.0 || now - c->next > period || c->next - now > 2.0 * period)
        c->next = now;
    if (c->timer && c->next - now > 1.5) {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)((c->next - now - 1.0) * 10000.0);
        if (SetWaitableTimer(c->timer, &due, 0, NULL, NULL, FALSE))
            WaitForSingleObject(c->timer, 100);
        now = cap_now();
    }
    while (now < c->next) {
        if (c->timer)
            YieldProcessor();
        else
            Sleep(c->next - now > 2.0 ? (DWORD)(c->next - now - 1.0) : 0);
        now = cap_now();
    }
    c->next += period;
}

void frame_cap_title(void)
{
    static CapClock clock;

    if (!frame_cap_on())
        return;
    cap_wait(&clock);
    InterlockedExchange(&s_cap_title_at, (LONG)GetTickCount());
    InterlockedExchange(&s_cap_title, 1);
}

void frame_cap_wait(void)
{
    static CapClock clock;

    if (!frame_cap_on())
        return;
    /* a title that stopped calling (a film, a loading screen) is held here */
    if (s_cap_title && GetTickCount() - (DWORD)s_cap_title_at < 500) {
        clock.next = 0.0;
        return;
    }
    cap_wait(&clock);
}

void frame_pace_wait(void)
{
    static int init;
    static FramePace pace;
    static double per_ms, held;
    static unsigned frames, waits;
    LARGE_INTEGER q;
    double now, ready, to;

    if (!init) {
        const char *e = getenv("RECOMP_FRAME_PACE");
        init = 1;
        pace.limit = e && *e ? atof(e) : 10.0;
        if (pace.limit > 0.0) {
            QueryPerformanceFrequency(&q);
            per_ms = (double)q.QuadPart / 1000.0;
            fprintf(stderr, "  [FRAME-PACE] an early frame waits up to %.1f ms\n", pace.limit);
        }
    }
    if (pace.limit <= 0.0)
        return;
    QueryPerformanceCounter(&q);
    ready = now = (double)q.QuadPart / per_ms;
    to = frame_pace_ready(&pace, now);
    /* Sleep(1) may take two: under 1 ms early is on time */
    while (to - now >= 1.0) {
        Sleep(to - now > 3.0 ? (DWORD)(to - now - 1.0) : 1);
        QueryPerformanceCounter(&q);
        now = (double)q.QuadPart / per_ms;
    }
    pace.shown = now;
    held += now - ready;
    waits += now > ready;
    if (++frames == 600) {
        fprintf(stderr, "  [FRAME-PACE] 600 frames: %u waited, %.2f ms a frame\n", waits, held / 600.0);
        frames = waits = 0;
        held = 0.0;
    }
}
