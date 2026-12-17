/*
 * RECOMP_SAMPLE=ran on one processor that is never free: the thread that keeps
 * it busy is counted, a waiting thread is not, and work done inside a system
 * module names the function of the program that asked for it.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host_sampler.h"

static volatile LONG g_stop;
static volatile unsigned g_sink;

static DWORD WINAPI busy(LPVOID arg)
{
    (void)arg;
    while (!g_stop)
        g_sink = g_sink * 33 + 1;
    return 0;
}

static __declspec(noinline) DWORD WINAPI asks_the_system(LPVOID arg)
{
    WCHAR out[512];
    (void)arg;
    while (!g_stop)
        g_sink += (unsigned)LCMapStringW(LOCALE_INVARIANT, LCMAP_LOWERCASE,
                                         L"SOME TEXT THAT IS MADE LOWER CASE OVER AND OVER AGAIN", -1, out, 512);
    return 0;
}

static DWORD WINAPI waits(LPVOID arg)
{
    WaitForSingleObject((HANDLE)arg, INFINITE);
    return 0;
}

/* Woken by the clock tick the sampler wakes at, with next to nothing to do. */
static DWORD WINAPI naps(LPVOID arg)
{
    (void)arg;
    while (!g_stop)
        Sleep(1);
    return 0;
}

int main(void)
{
    const char *path = "host_sampler_test.txt";
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL), th[4];
    DWORD tid[4];
    ULONG64 cyc[2], end[2];
    /* The two take turns of equal length, so their counts come out near each other. */
    unsigned idx[4] = { 0 }, n[4] = { 0 }, named = 0, calls = 0;
    char line[1024];
    FILE *f;
    int i, fails = 0;

    SetProcessAffinityMask(GetCurrentProcess(), 1);
    _putenv("RECOMP_SAMPLE=ran");
    _putenv("RECOMP_SAMPLE_SECS=3");
    _putenv("RECOMP_SAMPLE_PERIOD_MS=3");
    _putenv("RECOMP_SAMPLE_OUT=host_sampler_test.txt");
    remove(path);
    th[0] = CreateThread(NULL, 0, busy, NULL, 0, &tid[0]);
    th[1] = CreateThread(NULL, 0, asks_the_system, NULL, 0, &tid[1]);
    th[2] = CreateThread(NULL, 0, waits, ev, 0, &tid[2]);
    th[3] = CreateThread(NULL, 0, naps, NULL, 0, &tid[3]);
    SetThreadPriority(th[3], THREAD_PRIORITY_TIME_CRITICAL);
    for (i = 0; i < 2; i++)
        SetThreadPriority(th[i], THREAD_PRIORITY_HIGHEST);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    for (i = 0; i < 2; i++)
        QueryThreadCycleTime(th[i], &cyc[i]);
    host_sampler_start_from_env();
    Sleep(3000);
    for (i = 0; i < 2; i++)
        QueryThreadCycleTime(th[i], &end[i]);
    Sleep(3000);
    g_stop = 1;
    SetEvent(ev);
    WaitForMultipleObjects(4, th, TRUE, 5000);

    f = fopen(path, "r");
    if (!f) {
        printf("FAIL: no samples written\n");
        return 1;
    }
    while (fgets(line, sizeof line, f)) {
        unsigned t, c;
        unsigned long id;
        unsigned long long a;
        if (sscanf(line, "thread %u %lu %u", &t, &id, &c) == 3) {
            for (i = 0; i < 4; i++)
                if (id == tid[i]) { idx[i] = t; n[i] = c; named |= 1u << i; }
        } else if (sscanf(line, "caller %u %llx %u", &t, &a, &c) == 3 && (named & 2) && t == idx[1]) {
            unsigned long long at = (unsigned long long)(uintptr_t)asks_the_system;
            if (a >= at && a < at + 0x400)      /* inside the function */
                calls += c;
        }
    }
    fclose(f);
    printf("real shares %.2f %.2f Gcycles\n", (end[0] - cyc[0]) / 1e9, (end[1] - cyc[1]) / 1e9);
    printf("busy %u, in the system %u (named by its caller %u), waiting %u, napping %u\n", n[0], n[1], calls, n[2], n[3]);
    if (n[0] + n[1] < 300) { printf("FAIL: too few samples of the busy threads\n"); fails++; }
    if (n[0] * 5 < n[0] + n[1] || n[1] * 5 < n[0] + n[1]) {     /* they share it evenly */
        printf("FAIL: one busy thread hides the other\n"); fails++;
    }
    if (n[2] > 2) { printf("FAIL: a waiting thread was counted\n"); fails++; }
    if (n[3] * 20 > n[0] + n[1]) { printf("FAIL: a thread that was only woken was counted\n"); fails++; }
    if (calls * 2 < n[1]) { printf("FAIL: the caller of system code is not named\n"); fails++; }
    printf(fails ? "FAILED\n" : "PASSED\n");
    return fails != 0;
}
