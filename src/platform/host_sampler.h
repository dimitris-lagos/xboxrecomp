/*
 * host_sampler.h - sampling profile of every host thread (RECOMP_SAMPLE)
 *
 * The timing profile (recomp_profile.c) covers the lifted code and needs a
 * rebuild; this one needs neither. A thread wakes every few milliseconds,
 * stops each of the process's threads for the moment it takes to read its
 * instruction pointer, and counts the addresses per thread. The counts go
 * to a text file that a report turns into functions (the executable's
 * linker map names the runtime and the lifted code alike) and modules.
 *
 *   RECOMP_SAMPLE=1               on (off by default)
 *   RECOMP_SAMPLE_OUT=<file>      where the counts go (host_samples.txt)
 *   RECOMP_SAMPLE_DELAY_S=<s>     start this long after launch (0)
 *   RECOMP_SAMPLE_SECS=<s>        sample this long, then write (60)
 *   RECOMP_SAMPLE_PERIOD_MS=<ms>  between samples (2)
 *   RECOMP_SAMPLE_STACK=<text>[,<text>...]
 *                                 also a timeline of short call stacks of the
 *                                 threads whose name contains a <text>, beside
 *                                 the marks (host_sampler_mark: each flip),
 *                                 to see what a thread did during a long frame
 *
 * Nothing allocates while a thread is stopped: the tables are reserved up
 * front, so a thread stopped inside the heap's lock cannot stall the
 * sampler. Off, this costs nothing.
 */

#ifndef HOST_SAMPLER_H
#define HOST_SAMPLER_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/* Starts the sampler when RECOMP_SAMPLE is set; does nothing otherwise. */
void host_sampler_start_from_env(void);

/* A timestamped event (`tag`) on the timeline while sampling; a load and a
 * branch otherwise. */
void host_sampler_mark(uint32_t tag);

#ifdef __cplusplus
}
#endif

#endif /* HOST_SAMPLER_H */
