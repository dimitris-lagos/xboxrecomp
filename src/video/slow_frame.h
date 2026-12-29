#ifndef SLOW_FRAME_H
#define SLOW_FRAME_H

/* Called at every flip with the time since the last one. RECOMP_THREAD_CPU=1:
 * a line for each slow frame that tells who had the processor (slow_frame.c).
 * Returns whether it wrote one, for a back end that has more to tell. */
int slow_frame_flip(double ms);

#endif
