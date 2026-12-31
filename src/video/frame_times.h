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

/* RECOMP_FPS_CAP=<n>: at most n frames a second. The back ends call it before
 * they show a frame.
 * RECOMP_FPS_CAP_AFTER=<s>: only from that many seconds after the first frame
 * (a fast computer made as slow as a weak one, for a profile at its rate). */
void frame_cap_wait(void);

/* The same limit held on the title's own thread, for a title that moves its
 * world by the time it measures: call frame_cap_title() right before it reads
 * its clock. Held at the present instead, the title runs ahead until the
 * queue is full and then stops for several frames at once: the pictures come
 * evenly, but the world in them moves by 96, 8, 3 and 25 ms instead of four
 * times 33. While the title calls it, frame_cap_wait() does not wait.
 * frame_cap_on(): whether there is a limit. */
int  frame_cap_on(void);
void frame_cap_title(void);

/* A frame that is early waits up to 10 ms, so that frames come evenly
 * (frame_pace.h). RECOMP_FRAME_PACE=<ms>: another limit; 0: none waits. */
void frame_pace_wait(void);

#endif
