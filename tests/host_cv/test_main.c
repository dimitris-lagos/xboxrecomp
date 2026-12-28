/* host_cv.h: no wake is lost, a timeout is told from a wake, and nobody hangs
 * when a timed wait ends while its waker is off the processor.
 * host_cv_test [seconds of the race, default 4] */
#include "host_cv.h"

#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>

#define POLLERS 16
#define WORKERS 4

static CRITICAL_SECTION s_lock;
static HostCv s_poll, s_work;
static int s_items, s_taken, s_stop;
static volatile LONG s_polls, s_timeouts, s_wakes;
static int failures;

static void check(int ok, const char *what)
{
    printf("  %-58s %s\n", what, ok ? "PASS" : "FAIL");
    fflush(stdout);
    if (!ok) failures++;
}

/* Timed waits whose end falls on the wakes'. Above the waker, as a title's
 * audio thread is above its main thread: one that times out runs at once, with
 * the waker stopped wherever it was. */
static DWORD WINAPI poller(LPVOID arg)
{
    DWORD ms = 1 + (DWORD)(ULONG_PTR)arg % 2;

    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    EnterCriticalSection(&s_lock);
    while (!s_stop) {
        if (!host_cv_sleep(&s_poll, &s_lock, ms))
            InterlockedIncrement(&s_timeouts);
        InterlockedIncrement(&s_polls);
    }
    LeaveCriticalSection(&s_lock);
    return 0;
}

/* Waits without a timeout: a lost wake leaves an item behind. */
static DWORD WINAPI worker(LPVOID arg)
{
    (void)arg;
    EnterCriticalSection(&s_lock);
    for (;;) {
        while (!s_items && !s_stop)
            host_cv_sleep(&s_work, &s_lock, INFINITE);
        if (!s_items)
            break;
        s_items--;
        s_taken++;
    }
    LeaveCriticalSection(&s_lock);
    return 0;
}

static DWORD WINAPI waker(LPVOID arg)
{
    unsigned seed = 1;
    LARGE_INTEGER f, t0, t;

    (void)arg;
    QueryPerformanceFrequency(&f);
    for (;;) {
        EnterCriticalSection(&s_lock);
        if (s_stop) {
            LeaveCriticalSection(&s_lock);
            return 0;
        }
        host_cv_wake_all(&s_poll);
        s_items++;
        host_cv_wake_one(&s_work);
        LeaveCriticalSection(&s_lock);
        InterlockedIncrement(&s_wakes);
        /* 0 to 2 ms, so that a wake also comes as the waits run out. */
        seed = seed * 1103515245u + 12345u;
        QueryPerformanceCounter(&t0);
        do {
            QueryPerformanceCounter(&t);
        } while ((t.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart
                 < (LONGLONG)((seed >> 16) % 2000));
    }
}

/* Keeps the waker, not the pollers, off the one processor. */
static DWORD WINAPI hog(LPVOID arg)
{
    (void)arg;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    while (!s_stop) {
        DWORD t0 = GetTickCount();
        while (GetTickCount() - t0 < 10)
            YieldProcessor();
        Sleep(5);
    }
    return 0;
}

static void single(void)
{
    LARGE_INTEGER f, a, b;
    char line[96];
    int woken, ms;

    EnterCriticalSection(&s_lock);
    host_cv_wake_all(&s_poll);          /* nobody there: not kept for later */
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    woken = host_cv_sleep(&s_poll, &s_lock, 50);
    QueryPerformanceCounter(&b);
    LeaveCriticalSection(&s_lock);
    ms = (int)((b.QuadPart - a.QuadPart) * 1000 / f.QuadPart);
    snprintf(line, sizeof line, "a wait nobody wakes times out (50 ms: %d, woken %d)", ms, woken);
    check(!woken && ms >= 30, line);
}

static void race(int seconds)
{
    HANDLE t[POLLERS + WORKERS + 2];
    LONG before;
    int i, n = 0, hung = 0;
    char line[96];

    timeBeginPeriod(1);                 /* not before single(): a wait right after it is short */
    /* This thread sees to the end of it whatever the others do. */
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    for (i = 0; i < POLLERS; i++)
        t[n++] = CreateThread(NULL, 0, poller, (LPVOID)(ULONG_PTR)i, 0, NULL);
    for (i = 0; i < WORKERS; i++)
        t[n++] = CreateThread(NULL, 0, worker, NULL, 0, NULL);
    t[n++] = CreateThread(NULL, 0, waker, NULL, 0, NULL);
    t[n++] = CreateThread(NULL, 0, hog, NULL, 0, NULL);
    for (i = 0; i < seconds && !hung; i++) {
        before = s_wakes;
        Sleep(1000);
        if (s_wakes == before) {
            Sleep(3000);                /* a slow second, or for good? */
            hung = s_wakes == before;
        }
    }
    snprintf(line, sizeof line, "the waker never stops (%ld wakes, %ld of %ld timed out)",
             s_wakes, s_timeouts, s_polls);
    check(!hung, line);
    if (hung) {
        printf("host_cv: hung after %d s\n", i);
        fflush(stdout);
        ExitProcess(1);                 /* it holds the lock */
    }
    EnterCriticalSection(&s_lock);
    s_stop = 1;
    host_cv_wake_all(&s_poll);
    host_cv_wake_all(&s_work);
    LeaveCriticalSection(&s_lock);
    check(WaitForMultipleObjects((DWORD)n, t, TRUE, 10000) != WAIT_TIMEOUT,
          "every thread ends");
    check(s_timeouts > 0 && s_polls > s_timeouts, "timed waits ended both ways");
    check(!s_items && s_taken == s_wakes, "every item was taken");
}

int main(int argc, char **argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 4;

    SetProcessAffinityMask(GetCurrentProcess(), 1);
    InitializeCriticalSection(&s_lock);
    host_cv_init(&s_poll);
    host_cv_init(&s_work);
    single();
    if (seconds)
        race(seconds);
    host_cv_destroy(&s_poll);
    host_cv_destroy(&s_work);
    printf("host_cv: %s\n", failures ? "FAILED" : "ok");
    return failures != 0;
}
