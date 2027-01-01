/*
 * Which pages of the contiguous window were written since a moment: the
 * interface the renderer asks for, over this runtime's own tracking
 * (src/kernel/guest_dirty.h; host/guest_writes.c). The executor's thread.
 */
#ifndef GUEST_WRITES_H
#define GUEST_WRITES_H

#include <stdint.h>

/* 0: writes are not tracked (RECOMP_GUEST_DIRTY=0). */
int  guest_writes_start(void);
void guest_writes_stop(void);

/* From here on, writes to [va, va + bytes) are noted. Take it before looking at
 * the memory. 0: they cannot be. */
uint32_t guest_writes_mark(uint32_t va, uint32_t bytes);
/* Whether any of its pages may have been written to since `mark`. */
int guest_writes_since(uint32_t va, uint32_t bytes, uint32_t mark);

/* Whether each of the pages [va, va + bytes) covers was surely written by the title
 * since `mark`, also with the bytes that were there. guest_writes_own(): what the
 * renderer is about to write there itself is not the title's; take a mark after it,
 * or later writes are not seen. guest_writes_alone(): it has to be told of each page. */
int guest_writes_certain(uint32_t va, uint32_t bytes, uint32_t mark);
void guest_writes_own(uint32_t va, uint32_t bytes);
void guest_writes_alone(uint32_t va, uint32_t bytes);

/* Once a frame. */
void guest_writes_frame(void);
/* Pages opened by a write since the start. */
#include "../../../kernel/guest_dirty.h"
#define g_guest_writes_faults ((long)guest_dirty_faults())

#endif
