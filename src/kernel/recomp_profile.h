/*
 * recomp_profile.h - the per-function timing profiler (recomp_profile.c).
 *
 * Built only with -DRECOMP_PROFILE (CMake option RECOMP_PROFILE). Generated
 * code reaches the profiler through RECOMP_ABI_CALL in recomp_types.h, which
 * declares recomp_profile_enter/leave itself so the generated-code header
 * needs nothing from here. This header is the host side: the dump, the fiber
 * hand-over and a query API for tests and tools. Every entry point a host
 * might call unconditionally is also a macro that compiles away when the
 * profiler is off, as RECOMP_ICALL_FEEDBACK_DUMP does: instrumentation that
 * has to be bracketed in #ifdef at every call site rots.
 */
#ifndef RECOMP_PROFILE_H
#define RECOMP_PROFILE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef RECOMP_PROFILE

/* The call hooks (also declared in recomp_types.h). enter returns a token
 * for the matching leave; 0 means "not recorded" and leave ignores it. */
uint32_t recomp_profile_enter(uint32_t va);
void recomp_profile_leave(uint32_t token);

/* Writes the merged tables to RECOMP_PROFILE_OUT/profile.json (temp file,
 * then rename). why: what asked ("exit", "key", "periodic", ...). Any thread;
 * concurrent dumps are serialised. Returns 1 when the file was written. */
int recomp_profile_dump(const char *why);

/* A host fiber switch (recomp_fiber.c). leave detaches the running shadow
 * stack and returns it for the context being suspended; enter attaches the
 * one of the context being resumed, or a new one for a context that has
 * none (NULL). free releases one whose context is gone. */
void *recomp_profile_fiber_leave(void);
void recomp_profile_fiber_enter(void *stack);
void recomp_profile_fiber_free(void *stack);

/* Merged view across threads, for tests and tools. Times in ticks of the
 * profiler's clock; recomp_profile_tick_hz converts. Returns 0 for a VA
 * that has no entry. */
typedef struct recomp_profile_func_stats {
    uint64_t calls;         /* entries */
    uint64_t completed;     /* returns seen; the time fields cover these */
    uint64_t incl_min, incl_max;
    uint64_t incl_total;    /* outermost activations only: never above wall time */
    uint64_t self_total;
} recomp_profile_func_stats;

int recomp_profile_func(uint32_t va, recomp_profile_func_stats *out);
uint64_t recomp_profile_edge(uint32_t caller, uint32_t callee);
double recomp_profile_tick_hz(void);

/* Events that did not make it into the tables, summed over threads. */
typedef struct recomp_profile_counters {
    uint64_t dropped_funcs;     /* calls of a function the table had no room for */
    uint64_t dropped_edges;     /* edge counts the table had no room for */
    uint64_t dropped_threads;   /* threads past the registry's capacity */
    uint64_t too_deep;          /* calls past the shadow stack's depth */
    uint64_t unwound;           /* frames left without a return (longjmp, ...) */
    uint64_t mismatched;        /* returns that matched no open frame */
} recomp_profile_counters;

void recomp_profile_get_counters(recomp_profile_counters *out);

#define RECOMP_PROFILE_DUMP(why)            ((void)recomp_profile_dump(why))
#define RECOMP_PROFILE_FIBER_LEAVE(slot)    ((slot) = recomp_profile_fiber_leave())
#define RECOMP_PROFILE_FIBER_ENTER(stack)   recomp_profile_fiber_enter(stack)
#define RECOMP_PROFILE_FIBER_FREE(stack)    recomp_profile_fiber_free(stack)

#else  /* !RECOMP_PROFILE */

#define RECOMP_PROFILE_DUMP(why)            ((void)0)
#define RECOMP_PROFILE_FIBER_LEAVE(slot)    ((void)0)
#define RECOMP_PROFILE_FIBER_ENTER(stack)   ((void)0)
#define RECOMP_PROFILE_FIBER_FREE(stack)    ((void)0)

#endif

#ifdef __cplusplus
}
#endif

#endif /* RECOMP_PROFILE_H */
