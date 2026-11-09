/*
 * kernel_trace.h - the cap on per-event diagnostic lines
 *
 * The lines a title produces by the thousand: one per file read, path
 * translation, open or event it creates. Each costs a write to stderr, and
 * stderr is flushed so a crash report is complete, so on a slow disk the log
 * became the main thread's busiest call -- a sampling profile of one title put
 * 48% of it in WriteFile.
 *
 * So each kind prints its first XBOX_TRACE_FREE lines, enough to see what a
 * title opens and reads first, then says once that it has gone quiet.
 * RECOMP_IO_TRACE=1 prints every one; "0" is off, as for the other switches.
 * Failures and warnings do not go through this: they print as they always did.
 *
 * Header-only on purpose. kernel_path.c is also built on its own, with a stub
 * xbox_log, by tests/kernel_directory_posix, so a helper in another source
 * file would be an unresolved symbol there. Each translation unit reads the
 * environment for itself; they all see the same value.
 */
#ifndef KERNEL_TRACE_H
#define KERNEL_TRACE_H

#include "kernel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define XBOX_TRACE_FREE  16

/* 1 under RECOMP_IO_TRACE: every per-event line prints. For a site that limits
 * itself some other way (the DVD IOCTLs print once per distinct code). */
static inline int xbox_io_trace(void)
{
    /* Read and set without a lock: every thread computes the same value from
     * the same environment, so a racing first read only repeats the work. */
    static volatile int on = -1;

    if (on < 0) {
        const char *v = getenv("RECOMP_IO_TRACE");
        on = v && *v && strcmp(v, "0") != 0;
    }
    return on;
}

/* Whether one more line of a kind should print. seen is the kind's counter,
 * static at the call site; kind names the line in the one-time notice. */
static inline int xbox_trace_line(volatile LONG *seen, const char *kind)
{
    LONG n;

    if (xbox_io_trace())
        return 1;
    /* Once past the free lines the counter stops: a title that reads a file
     * per frame would otherwise carry it through 2^31, where a signed counter
     * wraps and the test below turns true again (kernel_bridge.c's call
     * counter did exactly that). The cost left is one load. */
    if (*seen > XBOX_TRACE_FREE)
        return 0;
    n = InterlockedIncrement(seen);
    if (n <= XBOX_TRACE_FREE)
        return 1;
    if (n == XBOX_TRACE_FREE + 1) {
        /* One thread sees exactly this value, so the notice prints once. */
        fprintf(stderr, "  [IO] %s: the first %d lines are shown, the rest are "
                "not printed (RECOMP_IO_TRACE=1 prints every one)\n",
                kind, XBOX_TRACE_FREE);
        fflush(stderr);
    }
    return 0;
}

#endif /* KERNEL_TRACE_H */
