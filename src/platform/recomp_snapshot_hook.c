/*
 * recomp_snapshot_hook.c - frame progress and snapshot requests
 * (recomp_snapshot_hook.h).
 */
#include "recomp_snapshot_hook.h"

#include <stddef.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

static volatile unsigned long s_frames;
static recomp_snapshot_request_fn volatile s_hook;

/* The extra handlers (recomp_snapshot_hook_add), claimed as in
 * recomp_exit_hook.c: an atomic increment picks the slot, then it is filled. */
#define EXTRA_HOOKS 4
static recomp_snapshot_request_fn volatile s_extra[EXTRA_HOOKS];
static volatile long s_extra_used;

void recomp_snapshot_note_frame(void)
{
#if defined(_MSC_VER)
    _InterlockedIncrement((volatile long *)&s_frames);
#else
    __atomic_add_fetch(&s_frames, 1, __ATOMIC_RELAXED);
#endif
}

unsigned long recomp_snapshot_frames(void)
{
    return s_frames;
}

void recomp_snapshot_hook_set(recomp_snapshot_request_fn fn)
{
    s_hook = fn;
}

int recomp_snapshot_hook_add(recomp_snapshot_request_fn fn)
{
    long slot;
    int i;

    for (i = 0; i < EXTRA_HOOKS; i++)
        if (s_extra[i] == fn)
            return 1;
#if defined(_MSC_VER)
    slot = _InterlockedIncrement(&s_extra_used) - 1;
#else
    slot = __sync_add_and_fetch(&s_extra_used, 1) - 1;
#endif
    if (slot >= EXTRA_HOOKS)
        return 0;
    s_extra[slot] = fn;
    return 1;
}

void recomp_snapshot_request(const char *why)
{
    recomp_snapshot_request_fn fn = s_hook;
    int i;

    if (fn != NULL)
        fn(why);
    for (i = 0; i < EXTRA_HOOKS; i++) {
        recomp_snapshot_request_fn extra = s_extra[i];
        if (extra != NULL)
            extra(why);
    }
}
