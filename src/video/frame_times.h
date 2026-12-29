/*
 * frame_times.h - RECOMP_FRAME_TIMES=<file> (benchmarks): every flip interval
 * in ms, one per line, for percentiles (99th, 1 % low) that per-second
 * averages cannot give. Shared by the GPU back ends.
 */
#ifndef XBOX_FRAME_TIMES_H
#define XBOX_FRAME_TIMES_H

/* Once per flip, on the thread that presents. Returns whether the frame got a
 * [SLOW-FRAME] line. */
int frame_times_flip(void);

/* RECOMP_FPS_CAP=<n> for the OpenGL back end: at most n frames a second.
 * RECOMP_FPS_CAP_AFTER=<s>: only from that many seconds after the first frame
 * (a fast computer made as slow as a weak one, for a profile at its rate). */
void frame_cap_wait(void);

/* A frame that is early waits up to 10 ms, so that frames come evenly
 * (frame_pace.h). RECOMP_FRAME_PACE=<ms>: another limit; 0: none waits. */
void frame_pace_wait(void);

#endif
