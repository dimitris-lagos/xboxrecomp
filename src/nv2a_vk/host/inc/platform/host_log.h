/* The renderer's log lines. This runtime's log (src/platform/recomp_log.h) has
 * its switches, and a queue and a thread of its own in front of the file. */
#ifndef XBOX_HOST_LOG_H
#define XBOX_HOST_LOG_H

#include <stdio.h>

#define xbox_HostLog(...) ((void)fprintf(stderr, __VA_ARGS__))
static inline void xbox_HostLogFlush(void) { fflush(stderr); }

#endif
