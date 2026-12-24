/*
 * host_time.h - a monotonic nanosecond clock and a sleep that honours it.
 *
 * The kernel's vblank schedule and its timer thread need sub-millisecond
 * time.
 * Sleep() is whole milliseconds and, on native Windows without
 * timeBeginPeriod, rounds to the 15.6 ms system tick; a schedule run on it
 * fires vblanks milliseconds off their edges.
 *
 * xbox_HostNowNs reads the same performance counter on Windows that the
 * kernel's millisecond clock reads, so ms and ns deadlines compare on one
 * clock. xbox_HostSleepNs may return early or late (signals, Wine's timer
 * server): callers re-read the clock against their absolute deadline rather
 * than trusting it.
 */
#ifndef XBOX_HOST_TIME_H
#define XBOX_HOST_TIME_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Nanoseconds on a monotonic clock with an arbitrary epoch. */
uint64_t xbox_HostNowNs(void);

/* Whether the clock uses the calibrated single-processor tick interpolation.
 * A hot-path caller can choose it over a raw QPC read when it is cheaper. */
int xbox_HostClockUsesTick(void);

/* Sleep about `ns` nanoseconds; 0 returns at once. */
void xbox_HostSleepNs(uint64_t ns);

/* For a thread that keeps a clock with xbox_HostSleepNs (the kernel's timer
 * thread): ask the host to wake it on time. macOS wakes an ordinary thread's
 * nanosleep 3.7 ms late on average (8 ms at worst) even on an idle machine,
 * at any QoS class, which put the 600-vblank windows at 13.4-20.0 ms; a
 * time-constraint (real-time) thread wakes within ~20 us. Nothing elsewhere.
 * Call on the thread itself. */
void xbox_HostTimerThreadInit(void);

/* The timer thread's sleep: the same deadline as xbox_HostSleepNs, but
 * xbox_HostTimerWake from any thread ends it early. A wake that lands
 * between two sleeps is kept for the next one, so a DPC queued then is not
 * waited out. One sleeper (the timer thread); any number of wakers. The
 * caller re-reads its clock afterwards, as with xbox_HostSleepNs. */
void xbox_HostTimerSleepNs(uint64_t ns);
void xbox_HostTimerWake(void);

/* Windows only: have the system tick come every millisecond, which is what
 * Sleep and a wait's timeout are rounded up to; by default it comes every
 * 15.6 ms. It changes how long every short sleep in the process lasts. Once
 * is enough; later calls do nothing, also when Windows refused. */
#ifdef _WIN32
void xbox_HostTickOneMs(void);

/* Wait for the event handle `event`, at most about `ns` nanoseconds; 1 when
 * the event ended the wait. WaitForSingleObject's timeout ends on the system
 * tick, so 1 ms can last 15.6 ms. With a processor free this ends within
 * about a millisecond of `ns`, and it leaves the process's other sleeps
 * alone, except where Windows has no high-resolution timer (before Windows 10
 * 1803): there it asks for the 1 ms tick. */
int xbox_HostWaitEventNs(void *event, uint64_t ns);
#endif

/* Whether a thread may spin (pause in a loop) for an event that another
 * thread of ours is about to cause. Only with at least four logical
 * processors for this process: with one, the thread that would end the wait
 * cannot run while the spinner holds the core, so every spin runs to its
 * limit; with two (one core and Hyper-Threading) the spinner takes the
 * sibling's execution resources. Callers that may not spin yield the core
 * instead. RECOMP_HOST_SPIN=1 or 0 overrides (default auto). Decided once. */
int xbox_HostSpinAllowed(void);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_HOST_TIME_H */
