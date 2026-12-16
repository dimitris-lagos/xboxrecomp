/*
 * frame_times.h - RECOMP_FRAME_TIMES=<file> (benchmarks): every flip interval
 * in ms, one per line, for percentiles (99th, 1 % low) that per-second
 * averages cannot give. Shared by the GPU back ends.
 */
#ifndef XBOX_FRAME_TIMES_H
#define XBOX_FRAME_TIMES_H

/* Once per flip, on the thread that presents. */
void frame_times_flip(void);

#endif
