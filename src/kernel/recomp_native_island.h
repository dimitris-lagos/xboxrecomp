/*
 * recomp_native_island.h - run a title's original x86 code in place
 *
 * A native island is a set of the title's own functions that runs as the
 * original bytes on the host CPU instead of as lifted C. The Xbox CPU is a
 * Pentium III, so on a 32-bit x86 host the original code (x87 + SSE1) runs
 * unchanged, at its own instruction count.
 *
 * Two bridges connect an island to the rest of the program:
 *
 *   lifted -> native: recomp_island_call() takes the guest registers from the
 *   per-thread globals (g_eax..g_edi, g_esp, g_ebp), the x87 control word and
 *   MXCSR, switches esp to the guest stack and jumps to the original entry.
 *   The guest return address the lifted caller pushed is swapped for a return
 *   stub, so the native `ret` (any `ret N`) comes back to the bridge, which
 *   writes the registers, esp after the ret, the x87 values left on the stack
 *   and the control state back.
 *
 *   native -> lifted: recomp_island_route() writes a `jmp` over the entry of
 *   a function that stays lifted (or hand-written). Native code that calls it,
 *   directly or through a pointer, lands in a stub that stores the registers
 *   into the globals, moves any x87 values into the lifted model, switches to
 *   the host stack, calls the C function and returns to the native caller.
 *
 * Lifted code never executes guest bytes, so the patched entries do not
 * change it. Both bridges nest (native -> lifted -> native ...).
 *
 * Requirements, checked by the caller that enables islands:
 *   - 32-bit x86 host, MSVC (the bridges are inline assembly);
 *   - guest addresses equal host addresses for everything the island touches
 *     (code, globals, heap, stack): the original code holds absolute
 *     addresses and pointers. The runtime's fixed-base layout
 *     (RECOMP_FIXED_BASE != 0) does not meet this;
 *   - the code pages executable;
 *   - no island function uses fs: (the host fs is the Windows TEB, not the
 *     guest's KPCR), privileged or port instructions, or rdtsc.
 *
 * Off unless RECOMP_NATIVE_ISLANDS is defined.
 */
#ifndef RECOMP_NATIVE_ISLAND_H
#define RECOMP_NATIVE_ISLAND_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*recomp_island_fn)(void);

/* Once, before any island runs. Returns 1 on success, 0 when this host cannot
 * run islands (not x86-32 MSVC, no TLS slot below 64, no executable memory). */
int recomp_island_init(void);

/* Call the original code at guest address va from lifted code, in place of
 * the lifted function: the caller has stored the guest registers into the
 * globals and pushed the guest return address, as for RECOMP_ABI_CALL.
 * st_in: how many x87 values the callee takes from the guest x87 stack
 * (0 for the MSVC calling convention). */
void recomp_island_call(uint32_t va, int st_in);

/* Make native code that reaches guest address va run fn instead (lifted or
 * hand-written). Writes a 5-byte jmp at va. Returns 1 on success. */
int recomp_island_route(uint32_t va, recomp_island_fn fn);

/* Crossings so far on this thread, for cost accounting: calls into islands
 * and calls out of them. */
void recomp_island_counts(uint64_t *in, uint64_t *out);

#ifdef __cplusplus
}
#endif

#endif /* RECOMP_NATIVE_ISLAND_H */
