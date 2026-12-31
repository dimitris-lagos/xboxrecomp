/*
 * recomp_exit_hook.c - the hook a window runs before ExitProcess
 * (recomp_exit_hook.h).
 */
#include "recomp_exit_hook.h"

#include <stddef.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

/* Set by whichever thread notes the first miss, read by the window thread:
 * an aligned pointer store, so the reader sees the old or the new hook. */
static recomp_exit_hook_fn volatile s_hook;

/* The extra hooks (recomp_exit_hook_add). A slot is claimed by an atomic
 * increment and then filled, so two registrations racing each get their own,
 * and a run that races a registration sees NULL or the hook. */
#define EXTRA_HOOKS 4
static recomp_exit_hook_fn volatile s_extra[EXTRA_HOOKS];
static volatile long s_extra_used;

void recomp_exit_hook_set(recomp_exit_hook_fn fn)
{
    s_hook = fn;
}

int recomp_exit_hook_add(recomp_exit_hook_fn fn)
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

void recomp_exit_hook_run(const char *why)
{
    recomp_exit_hook_fn fn = s_hook;
    int i;

    if (fn != NULL)
        fn(why);
    for (i = 0; i < EXTRA_HOOKS; i++) {
        recomp_exit_hook_fn extra = s_extra[i];
        if (extra != NULL)
            extra(why);
    }
}
