/*
 * frame_pace.h - even delivery of finished frames.
 *
 * A title that runs ahead of its presenting thread finishes frames unevenly:
 * a long one is followed by a short one, though the work of both is the same.
 * The pacer shows a frame that is early at the average distance from the last
 * one instead of at once, and never holds it longer than a limit. A late frame
 * is shown at once, so the average rate stays as it is as long as the title
 * does not wait for the presenting thread.
 *
 * Pure arithmetic on times in ms, no clock and no sleep: the caller has both.
 */
#ifndef XBOX_FRAME_PACE_H
#define XBOX_FRAME_PACE_H

#define FRAME_PACE_FRAMES 20            /* the average is over so many frames */
#define FRAME_PACE_GAP    250.0         /* ms: a stall or a load, start anew */

typedef struct {
    double limit;                       /* ms a frame is held at the most */
    double ready, shown;                /* the last frame */
    double ms[FRAME_PACE_FRAMES], sum;
    int n, at;                          /* of ms: filled, the next to replace */
    int begun;
} FramePace;

/* A frame is ready at `now`: when to show it, now or up to `limit` later. */
static inline double frame_pace_ready(FramePace *p, double now)
{
    const double d = now - p->ready;
    double to = now;

    if (!p->begun || d > FRAME_PACE_GAP || d < 0.0) {
        p->begun = 1;
        p->n = p->at = 0;
        p->sum = 0.0;
    } else {
        if (p->n == FRAME_PACE_FRAMES)
            p->sum -= p->ms[p->at];
        else
            p->n++;
        p->ms[p->at] = d;
        p->sum += d;
        p->at = (p->at + 1) % FRAME_PACE_FRAMES;
        /* a little under the average, or the delay would never shrink again */
        to = p->shown + 0.97 * p->sum / p->n;
        if (to < now)
            to = now;
        if (to > now + p->limit)
            to = now + p->limit;
    }
    p->ready = now;
    p->shown = to;
    return to;
}

#endif
