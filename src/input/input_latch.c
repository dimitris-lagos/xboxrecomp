/* input_latch.c -- see input_latch.h. */
#include "input_latch.h"
#include <string.h>

/* Triggers are not buttons: a tap of one shown as a full press would be a jolt. */
#define LATCH_COUNT 14
#define LATCH_PENDING 2     /* more than this is a title that was not looking */

static uint16_t buttons_of(const XBOX_GAMEPAD *g)
{
    uint16_t b = (uint16_t)(g->wButtons & 0xFF);
    int i;
    for (i = 0; i < LATCH_COUNT - 8; i++)
        if (g->bAnalogButtons[i] > XBOX_ANALOG_BUTTON_THRESHOLD)
            b |= (uint16_t)(0x100u << i);
    return b;
}

void xbox_InputLatch_Feed(InputLatch *l, const XBOX_GAMEPAD *g)
{
    uint16_t now = buttons_of(g), pressed = (uint16_t)(now & ~l->level);
    int i;
    for (i = 0; i < LATCH_COUNT; i++)
        if ((pressed >> i & 1) && l->pending[i] < LATCH_PENDING)
            l->pending[i]++;
    l->level = now;
}

void xbox_InputLatch_Show(InputLatch *l, XBOX_GAMEPAD *g)
{
    int i;
    xbox_InputLatch_Feed(l, g);
    for (i = 0; i < LATCH_COUNT; i++) {
        const uint16_t bit = (uint16_t)(1u << i);
        int down;
        if (l->shown & bit)
            down = !l->pending[i] && (l->level & bit);  /* a new press: released first */
        else
            down = l->pending[i] > 0;
        if (down && !(l->shown & bit))
            l->pending[i]--;
        l->shown = (uint16_t)(down ? l->shown | bit : l->shown & ~bit);
        if (i < 8)
            g->wButtons = (WORD)(down ? g->wButtons | bit : g->wButtons & ~bit);
        else if (down && !(l->level & bit))
            g->bAnalogButtons[i - 8] = 255;
        else if (!down && (l->level & bit))
            g->bAnalogButtons[i - 8] = 0;
    }
}
