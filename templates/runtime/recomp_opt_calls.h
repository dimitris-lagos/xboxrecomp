/* Calls between lifted functions, as recomp_types.h's macros use them. */
#ifndef RECOMP_OPT_CALLS_H
#define RECOMP_OPT_CALLS_H

/* RECOMP_PROFILE: time every call (src/kernel/recomp_profile.c). RECOMP_ABI_CALL
 * is the one place every call between lifted functions passes -- direct
 * calls, guarded indirect arms, and the dispatch of RECOMP_ICALL* and
 * RECOMP_ITAIL -- so timing it here covers them all. The timing is the
 * innermost layer and the ABI check and the call counter of recomp_types.h
 * wrap it, so all three compose: the check still sees the callee's registers,
 * and the profile does not time the check. Without the flag it is the plain call. */
#ifdef RECOMP_PROFILE
uint32_t recomp_profile_enter(uint32_t va);
void recomp_profile_leave(uint32_t token);
#define RECOMP_PROFILED_CALL(va, fn) do { \
    uint32_t _pt = recomp_profile_enter((uint32_t)(va)); \
    (fn)(); \
    recomp_profile_leave(_pt); \
} while(0)
#else
#define RECOMP_PROFILED_CALL(va, fn) (fn)()
#endif

/* RECOMP_BACK_EDGE's test alone: with the registers in locals they are stored
 * before the hand-over, and only then (tools/recomp/reg_cache.py). */
#define RECOMP_BACK_EDGE_PENDING() RECOMP_LOAD_RELAXED32(&g_xbox_guest_cpu_preempt)

#endif /* RECOMP_OPT_CALLS_H */
