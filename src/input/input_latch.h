/*
 * input_latch.h -- no press lost, none counted twice, however rarely a title
 * looks at the pad.
 *
 * A title compares the pad with its state at the last frame. At 12 frames a
 * second a short press begins and ends between two looks and never happens,
 * and two presses look like one. So the presses are counted where they happen
 * (a key event, the pad reader's poll) and each is shown to the title for at
 * least one look, with a look at "released" before the next.
 */
#ifndef INPUT_LATCH_H
#define INPUT_LATCH_H

#include <stdint.h>
#include "xinput_xbox.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The buttons as bits: 0-7 the digital ones, 8-13 the analog ones. The
 * triggers are left as they are. */
typedef struct {
    uint16_t level;         /* held now */
    uint16_t shown;         /* what the title saw last */
    uint8_t  pending[14];   /* presses it has not seen yet */
} InputLatch;

/* The pad is now as `g` says. */
void xbox_InputLatch_Feed(InputLatch *l, const XBOX_GAMEPAD *g);
/* The title looks: the buttons of `g` (the pad as it is now) become the ones
 * it is to see. Sticks, and how hard a held button is pressed, stay. */
void xbox_InputLatch_Show(InputLatch *l, XBOX_GAMEPAD *g);

/* Port 0 of the host, for a title's own read of the pad. Start is called by
 * the first read; Event by whoever changed a key or the pad. */
void xbox_InputLatchEvent(void);
/* 0: nothing to say (no pad and no keyboard, or a script drives the pad). */
int  xbox_InputLatchRead(XBOX_GAMEPAD *g);

#ifdef __cplusplus
}
#endif
#endif
