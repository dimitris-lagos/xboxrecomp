/* The renderer's marks of which step made a frame late. This runtime has its own
 * (src/video/slow_frame.h), so they do nothing. */
#ifndef NV2A_LATE_H
#define NV2A_LATE_H

#include <stdint.h>

static inline void nv2a_late_window(uint32_t frame, double ms, double acquire, uint32_t compiling)
{
    (void)frame; (void)ms; (void)acquire; (void)compiling;
}
static inline int nv2a_late_mark(void) { return 0; }

#endif
