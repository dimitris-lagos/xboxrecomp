/* Frame capture is not part of this runtime: it is always off. */
#ifndef NV2A_CAPTURE_H
#define NV2A_CAPTURE_H

static inline int  nv2a_capture_on(void) { return 0; }
static inline void nv2a_capture_request(void) { }
static inline void nv2a_capture_span(int frames, int every) { (void)frames; (void)every; }
static inline int  nv2a_capture_frames(void) { return 1; }
static inline int  nv2a_capture_every(void) { return 1; }

#endif
