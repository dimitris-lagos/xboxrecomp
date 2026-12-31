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
 *   RECOMP_SAMPLE_SPIKE_MS=<ms>   spike mode (with RECOMP_SAMPLE_STACK): sample
 *   RECOMP_SAMPLE_LOW_FPS=<fps>   the whole session, keep the last minute, and
 *                                 write <out>-spike-NN.txt around each frame
 *                                 over <ms> or second under <fps>
 *   RECOMP_SAMPLE_SPIKE_FILES=<n> at most this many spike files (40)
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

/* RECOMP_SAMPLE set again while the program runs (the settings menu): turned on,
 * sampling starts at once (no delay) with the other variables as they are now;
 * turned off, it stops and writes what it has. Waits for a sampler that is
 * still writing: not on a thread anything waits for. */
void host_sampler_follow(void);

/* A timestamped event (`tag`) on the timeline while sampling; a load and a
 * branch otherwise. */
void host_sampler_mark(uint32_t tag);

/* The time of the frame that just ended (each flip): in spike mode, a slow
 * one sets off a spike file; otherwise a load and a branch. */
void host_sampler_frame(double ms);

/* The call stacks of the process's threads, one "[STACKS] <tag>" line each
 * on stderr: the thread `focus_tid` only, or every thread but the caller's
 * when `all` is set. Frames are module+offset, innermost first (the
 * executable's linker map names its own). Each thread is stopped only for
 * the moment it takes to copy its registers; the walk runs from that copy.
 * For a watchdog that has seen a thread stop making progress: slow (it
 * enumerates, opens and names the threads), never for a hot path. Does
 * nothing where stacks cannot be walked (not Windows x64 with MSVC). */
void host_stacks_log(const char *tag, unsigned long focus_tid, int all);

#ifdef __cplusplus
}
#endif

#endif /* HOST_SAMPLER_H */
