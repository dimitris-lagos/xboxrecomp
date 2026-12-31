/*
 * host_cv.h -- a condition variable whose timed waits are safe on Windows XP.
 *
 * XP has no CONDITION_VARIABLE. The XP build gets one from its thunk object
 * (YY-Thunks), built on XP's keyed events, and there a wait with a timeout can
 * hang the thread that wakes it. A wake takes the waiter off the list and then
 * releases the keyed event, a call that returns only once somebody waits on
 * the same key. A waiter that times out in between waits for that release 5 ms
 * more and leaves; when the waker was kept off the processor for longer, it
 * waits for good, with every lock it holds. On one processor, with waits of
 * 2 ms (kernel_guest_cpu.c), a title stood still at its title screen.
 *
 * With HOST_CV_EVENTS (the default of an XP build, see XBOXRECOMP_HOST_CV_EVENTS
 * in src/platform/CMakeLists.txt) each wait has an auto-reset event of its own.
 * An event stays set until it is waited for, so a waker never waits. Elsewhere
 * these are the host's own condition variables.
 *
 * As with those, a wait may return without a wake: test the condition again.
 */
#ifndef HOST_CV_H
#define HOST_CV_H

#include "xbox_winnt.h"

#ifndef HOST_CV_EVENTS

typedef CONDITION_VARIABLE HostCv;

static inline void host_cv_init(HostCv *cv) { InitializeConditionVariable(cv); }
static inline void host_cv_destroy(HostCv *cv) { (void)cv; }
static inline void host_cv_wake_one(HostCv *cv) { WakeConditionVariable(cv); }
static inline void host_cv_wake_all(HostCv *cv) { WakeAllConditionVariable(cv); }

/* cs is held, let go of for the wait and held again on return. 0 on timeout. */
static inline int host_cv_sleep(HostCv *cv, CRITICAL_SECTION *cs, DWORD ms)
{
    return SleepConditionVariableCS(cv, cs, ms) != 0;
}

#else

#include <stdlib.h>

typedef struct HostCvWaiter {
    struct HostCvWaiter *next;
    HANDLE woken;
    int queued;                         /* on the list: no waker has taken it */
} HostCvWaiter;

typedef struct HostCv {
    CRITICAL_SECTION lock;              /* of the two lists; held for a few instructions */
    HostCvWaiter *volatile first;       /* asleep, the longest first */
    HostCvWaiter *idle;                 /* for the next waits */
} HostCv;

static inline void host_cv_init(HostCv *cv)
{
    InitializeCriticalSection(&cv->lock);
    cv->first = NULL;
    cv->idle = NULL;
}

/* Nobody waits on it any more. */
static inline void host_cv_destroy(HostCv *cv)
{
    while (cv->idle) {
        HostCvWaiter *w = cv->idle;
        cv->idle = w->next;
        CloseHandle(w->woken);
        free(w);
    }
    DeleteCriticalSection(&cv->lock);
}

/* Under cv->lock. */
static inline HostCvWaiter *host_cv_waiter(HostCv *cv)
{
    HostCvWaiter *w = cv->idle;

    if (w) {
        cv->idle = w->next;
        return w;
    }
    w = (HostCvWaiter *)malloc(sizeof *w);
    if (w && !(w->woken = CreateEventA(NULL, FALSE, FALSE, NULL))) {
        free(w);
        w = NULL;
    }
    return w;
}

/* cs is held, let go of for the wait and held again on return. 0 on timeout. */
static inline int host_cv_sleep(HostCv *cv, CRITICAL_SECTION *cs, DWORD ms)
{
    HostCvWaiter *w, *volatile *at;
    int woken = 1;

    EnterCriticalSection(&cv->lock);
    w = host_cv_waiter(cv);
    if (w) {
        for (at = &cv->first; *at; at = (HostCvWaiter *volatile *)&(*at)->next)
            ;
        w->next = NULL;
        w->queued = 1;
        *at = w;
    }
    LeaveCriticalSection(&cv->lock);
    LeaveCriticalSection(cs);
    if (!w) {                           /* no event to be had: the caller looks again */
        Sleep(1);
        EnterCriticalSection(cs);
        return 1;
    }

    if (WaitForSingleObject(w->woken, ms) != WAIT_OBJECT_0) {
        EnterCriticalSection(&cv->lock);
        if (w->queued) {
            for (at = &cv->first; *at != w; at = (HostCvWaiter *volatile *)&(*at)->next)
                ;
            *at = w->next;
            w->queued = 0;
            woken = 0;
        }
        LeaveCriticalSection(&cv->lock);
        /* Taken off by a waker, which sets the event next, however late: the
         * waiter is not reused before that. */
        if (woken)
            WaitForSingleObject(w->woken, INFINITE);
    }
    EnterCriticalSection(&cv->lock);
    w->next = cv->idle;
    cv->idle = w;
    LeaveCriticalSection(&cv->lock);
    EnterCriticalSection(cs);
    return woken;
}

static inline void host_cv_wake(HostCv *cv, int all)
{
    HostCvWaiter *w, *next;

    /* A waiter is on the list before it lets go of the caller's lock. */
    if (!cv->first)
        return;
    EnterCriticalSection(&cv->lock);
    w = cv->first;
    if (all) {
        cv->first = NULL;
    } else if (w) {
        cv->first = w->next;
        w->next = NULL;
    }
    for (next = w; next; next = next->next)
        next->queued = 0;
    LeaveCriticalSection(&cv->lock);
    /* Outside the lock, or a woken thread would run into it at once. */
    for (; w; w = next) {
        next = w->next;                 /* the waiter is its thread's again once set */
        SetEvent(w->woken);
    }
}

static inline void host_cv_wake_one(HostCv *cv) { host_cv_wake(cv, 0); }
static inline void host_cv_wake_all(HostCv *cv) { host_cv_wake(cv, 1); }

#endif

#endif /* HOST_CV_H */
