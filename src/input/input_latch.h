/*
 * input_latch.h -- no press lost, none counted twice, however rarely a title
 * looks at the pad.
 *
 * A title compares the pad with its state at the last frame. At 12 frames a
 * second a short press begins and ends between two looks and never happens,
 * and two presses look like one. So the presses are counted where they happen
 * (a key event, the pad reader's poll) and each is shown to the title for at
 * least one look, with a look at "released" before the next.
 *
 * The presses come out in the order they were made. A title that hung for a
 * moment and then saw "down" and "A" at once would take the A on the line it
 * was still on; and one that wants the D-pad in one direction only (Forza
 * Motorsport's menus) drops both of two that arrive together.
 */
#ifndef INPUT_LATCH_H
#define INPUT_LATCH_H

#include <stdint.h>
#include "xinput_xbox.h"

#ifdef __cplusplus
extern "C" {
#endif

#define INPUT_LATCH_QUEUE 16

/* The buttons as bits: 0-7 the digital ones (0-3 the D-pad: up, down, left,
 * right), 8-13 the analog ones. The triggers are left as they are. All zero
 * is a latch that has seen nothing. */
typedef struct {
    uint16_t level;         /* held now */
    uint16_t shown;         /* what the title saw last */
    uint8_t  one_axis;      /* a new D-pad direction ends one on the other axis */
    uint8_t  count;         /* presses it has not seen yet, the oldest first */
    struct { uint32_t ms; uint8_t bit; } queue[INPUT_LATCH_QUEUE];
} InputLatch;

/* The pad is now as `g` says; `ms` is any millisecond clock. */
void xbox_InputLatch_Feed(InputLatch *l, const XBOX_GAMEPAD *g, uint32_t ms);
/* The title looks: the buttons of `g` (the pad as it is now) become the ones
 * it is to see. Sticks, and how hard a held button is pressed, stay. */
void xbox_InputLatch_Show(InputLatch *l, XBOX_GAMEPAD *g, uint32_t ms);

/* Port 0 of the host, for a title's own read of the pad. Start is called by
 * the first read; Event by whoever changed a key or the pad. */
void xbox_InputLatchEvent(void);
/* 0: nothing to say (no pad and no keyboard, or a script drives the pad). */
int  xbox_InputLatchRead(XBOX_GAMEPAD *g);
/* For the next `ms` the D-pad is no cursor: two directions at once are both
 * shown. A title that steers a car with it says so at each step it drives;
 * else a thumb that slips from left to up and left ends the left for good. */
void xbox_InputLatchDiagonals(uint32_t ms);

#ifdef __cplusplus
}
#endif
#endif
