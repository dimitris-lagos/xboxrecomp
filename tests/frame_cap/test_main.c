/*
 * RECOMP_FPS_CAP (frame_times.h): a title's thread that asks for the wait
 * gets even steps whatever its own work takes, the presenting thread does not
 * wait a second time meanwhile, and holds the limit itself when the title has
 * stopped asking. Bounds are wide: a busy machine must not fail it.
 */
#include "frame_times.h"
#include "platform/recomp_settings.h"

#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/* What frame_times.c reports to; not part of this test. */
void host_sampler_mark(uint32_t tag) { (void)tag; }
void host_sampler_frame(double ms) { (void)ms; }
int  slow_frame_flip(double ms) { (void)ms; return 0; }

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-62s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static double now_ms(void)
{
    LARGE_INTEGER f, q;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&q);
    return (double)q.QuadPart * 1000.0 / (double)f.QuadPart;
}

int main(void)
{
    double begin, last, t, held = 0.0;
    int i, even = 0;

    _putenv("RECOMP_FPS_CAP=50");
    check(frame_cap_on(), "a limit is set");

    frame_cap_wait();
    begin = now_ms();
    for (i = 0; i < 10; i++)
        frame_cap_wait();
    t = now_ms() - begin;
    check(t > 180.0 && t < 400.0, "alone, the presenting thread holds 50 a second");

    frame_cap_title();
    begin = last = now_ms();
    for (i = 0; i < 40; i++) {
        double p;
        Sleep(i % 3 ? 1 : 12);             /* the title's work, uneven */
        frame_cap_title();
        t = now_ms();
        even += t - last > 17.0 && t - last < 23.0;
        last = t;
        p = now_ms();
        frame_cap_wait();
        held += now_ms() - p;
    }
    t = last - begin;
    check(t > 780.0 && t < 1100.0, "the title's thread holds 50 a second");
    check(even >= 32, "its steps are even, whatever its work took");
    check(held < 20.0, "the presenting thread does not wait as well");

    Sleep(600);
    frame_cap_wait();
    begin = now_ms();
    for (i = 0; i < 10; i++)
        frame_cap_wait();
    t = now_ms() - begin;
    check(t > 180.0 && t < 400.0, "a title that stopped asking is held at the present");

    _putenv("RECOMP_FPS_CAP=200");
    recomp_settings_changed();
    frame_cap_wait();
    begin = now_ms();
    for (i = 0; i < 40; i++)
        frame_cap_wait();
    t = now_ms() - begin;
    check(t > 180.0 && t < 400.0, "a new limit while it runs: 200 a second");
    _putenv("RECOMP_FPS_CAP=0");
    recomp_settings_changed();
    check(!frame_cap_on(), "no limit any more");
    begin = now_ms();
    for (i = 0; i < 40; i++) {
        frame_cap_title();
        frame_cap_wait();
    }
    check(now_ms() - begin < 50.0, "nothing waits then");
    _putenv("RECOMP_FPS_CAP=10");
    recomp_settings_changed();
    frame_cap_wait();
    _putenv("RECOMP_FPS_CAP=100");
    recomp_settings_changed();
    begin = now_ms();
    for (i = 0; i < 20; i++)
        frame_cap_wait();
    t = now_ms() - begin;
    check(t > 180.0 && t < 400.0, "a shorter step does not wait out the longer one");

    printf("%s\n", failures ? "FAILED" : "all passed");
    return failures != 0;
}
