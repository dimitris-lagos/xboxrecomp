/* xbox_HostWaitEventNs: a bounded wait keeps its bound without the 1 ms
 * system tick, and an event ends it early. */
#include "host_time.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

#define MS 1000000ull
#define SAMPLES 51

static int failures;

static void check(int ok, const char *what, double ms)
{
    printf("  %-58s %s (%.2f ms)\n", what, ok ? "PASS" : "FAIL", ms);
    if (!ok) failures++;
}

static int by_value(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

typedef int (*wait_fn)(HANDLE event);
static int bounded_wait(HANDLE event) { return xbox_HostWaitEventNs(event, 1 * MS); }
static int plain_wait(HANDLE event)   { return WaitForSingleObject(event, 1) == WAIT_OBJECT_0; }

/* What a quarter of the waits stayed under: a busy machine only makes a wait
 * longer, and one that ends on the system tick is never short. With no
 * processor free most of the time these checks still fail. */
static double quarter_ms(wait_fn wait, HANDLE event)
{
    double ms[SAMPLES];
    int i;

    for (i = 0; i < SAMPLES; i++) {
        uint64_t t0 = xbox_HostNowNs();
        wait(event);
        ms[i] = (double)(xbox_HostNowNs() - t0) / 1e6;
    }
    qsort(ms, SAMPLES, sizeof ms[0], by_value);
    return ms[SAMPLES / 4];
}

static DWORD WINAPI set_after_20_ms(LPVOID event)
{
    Sleep(20);
    SetEvent((HANDLE)event);
    return 0;
}

int main(void)
{
    HANDLE never = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL), thread;
    uint64_t t0;
    double ms;
    int woken;

    setvbuf(stdout, NULL, _IONBF, 0);
    printf("  a plain 1 ms wait lasts %.2f ms here\n", quarter_ms(plain_wait, never));

    ms = quarter_ms(bounded_wait, never);
    check(ms >= 0.5 && ms < 5.0, "a 1 ms bound holds with the default tick", ms);

    check(xbox_HostWaitEventNs(never, 1 * MS) == 0, "a wait its bound ended returns 0", 0.0);

    SetEvent(event);
    check(xbox_HostWaitEventNs(event, 1 * MS) == 1, "an event already set returns 1", 0.0);

    thread = CreateThread(NULL, 0, set_after_20_ms, event, 0, NULL);
    t0 = xbox_HostNowNs();
    woken = xbox_HostWaitEventNs(event, 5000 * MS);
    ms = (double)(xbox_HostNowNs() - t0) / 1e6;
    check(woken == 1 && ms < 2500.0, "another thread's event ends a 5 s wait", ms);
    WaitForSingleObject(thread, INFINITE);

    xbox_HostTickOneMs();
    ms = quarter_ms(bounded_wait, never);
    check(ms >= 0.5 && ms < 5.0, "the bound holds with the 1 ms tick", ms);
    ms = quarter_ms(plain_wait, never);
    check(ms < 5.0, "xbox_HostTickOneMs shortens a plain wait too", ms);

    printf("host_wait: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
