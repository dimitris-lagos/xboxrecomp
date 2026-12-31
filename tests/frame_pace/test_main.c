/*
 * The frame pacer's rule (frame_pace.h), driven with made-up times: even
 * frames, a long frame with a short one after it, a slower and a faster
 * stretch, a stall, and a clock that goes back.
 */
#include "frame_pace.h"

#include <stdio.h>

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-62s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

int main(void)
{
    FramePace p = {0};
    double t = 1000.0, last = 0.0, to, longest = 0.0, raw = 0.0, hold = 0.0, first, begin;
    int i, early = 0, over = 0;

    p.limit = 10.0;
    check(frame_pace_ready(&p, t) == t, "the first frame does not wait");

    for (i = 0; i < 100; i++) {
        t += 33.0;
        if (frame_pace_ready(&p, t) != t) early++;
    }
    check(early == 0, "even frames do not wait");

    /* 25, 43, 25, 43: the same work, delivered unevenly */
    first = last = p.shown;
    begin = t;
    for (i = 0; i < 200; i++) {
        const double d = i & 1 ? 43.0 : 25.0;
        t += d;
        to = frame_pace_ready(&p, t);
        if (to < t) early++;
        if (to > t + p.limit) over++;
        if (i >= 40) {
            if (to - last > longest) longest = to - last;
            if (d > raw) raw = d;
        }
        last = to;
    }
    check(early == 0, "no frame is shown before it is ready");
    check(over == 0, "none waits longer than the limit");
    check(longest < raw - 5.0, "the longest distance shrinks by more than 5 ms");
    check((last - first) - (t - begin) <= p.limit, "the rate stays: the delay does not add up");

    /* after the uneven stretch the delay goes away again */
    for (i = 0; i < 100; i++) {
        t += 34.0;
        hold = frame_pace_ready(&p, t) - t;
    }
    check(hold < 1.0, "the delay goes back to nothing when frames are even");

    /* a frame every 20 ms after 34: held for some frames, not for good */
    for (i = 0; i < 100; i++) {
        t += 20.0;
        hold = frame_pace_ready(&p, t) - t;
    }
    check(hold < 1.0, "a faster stretch is followed");

    t += 900.0;
    check(frame_pace_ready(&p, t) == t && p.n == 0, "a stall starts the average anew");
    t += 5.0;
    check(frame_pace_ready(&p, t) - t < 1.0, "the first distance after it is the average");
    check(frame_pace_ready(&p, t - 50.0) == t - 50.0, "a clock that goes back does not wait");

    p.shown += 4.0;                     /* the caller overslept */
    t = p.ready + 30.0;
    to = frame_pace_ready(&p, t);
    check(to >= t && to <= t + p.limit, "a caller that overslept stays within the limit");

    printf(failures ? "FAILED: %d\n" : "all passed\n", failures);
    return failures != 0;
}
