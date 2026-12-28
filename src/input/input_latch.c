/* input_latch.c -- see input_latch.h. */
#include "input_latch.h"
#include <string.h>

/* Triggers are not buttons: a tap of one shown as a full press would be a jolt. */
#define LATCH_COUNT 14
#define UP_DOWN    0x0003u
#define LEFT_RIGHT 0x000Cu
#define TOGETHER_MS 40      /* presses this close are one: they are shown in one look */

static uint16_t buttons_of(const XBOX_GAMEPAD *g)
{
    uint16_t b = (uint16_t)(g->wButtons & 0xFF);
    int i;
    for (i = 0; i < LATCH_COUNT - 8; i++)
        if (g->bAnalogButtons[i] > XBOX_ANALOG_BUTTON_THRESHOLD)
            b |= (uint16_t)(0x100u << i);
    return b;
}

void xbox_InputLatch_Feed(InputLatch *l, const XBOX_GAMEPAD *g, uint32_t ms)
{
    uint16_t now = buttons_of(g), pressed = (uint16_t)(now & ~l->level);
    int i, k, waiting;
    for (i = 0; i < LATCH_COUNT; i++) {
        if (!(pressed >> i & 1))
            continue;
        for (k = waiting = 0; k < l->count; k++)
            waiting += l->queue[k].bit == i;
        /* Two steps through a list are two; a second A while the first has had
         * no answer is the same wish again, and would land on the next screen. */
        if (waiting >= (i < 4 ? 2 : 1) || l->count == INPUT_LATCH_QUEUE)
            continue;
        l->queue[l->count].bit = (uint8_t)i;
        l->queue[l->count++].ms = ms;
    }
    l->level = now;
}

void xbox_InputLatch_Show(InputLatch *l, XBOX_GAMEPAD *g, uint32_t ms)
{
    uint16_t fresh = 0, waiting = 0, down;
    int i, taken = 0;

    xbox_InputLatch_Feed(l, g, ms);
    for (; taken < l->count; taken++) {
        const uint16_t bit = (uint16_t)(1u << l->queue[taken].bit);
        if (l->queue[taken].ms - l->queue[0].ms > TOGETHER_MS)
            break;                              /* a later press: the next look */
        if ((l->shown | fresh) & bit)
            break;                              /* released first */
        if (bit & UP_DOWN && fresh & UP_DOWN)
            break;                              /* no pad has both */
        if (bit & LEFT_RIGHT && fresh & LEFT_RIGHT)
            break;
        if (l->one_axis && bit & (UP_DOWN | LEFT_RIGHT) && fresh & (UP_DOWN | LEFT_RIGHT))
            break;
        fresh |= bit;
    }
    l->count = (uint8_t)(l->count - taken);
    memmove(l->queue, l->queue + taken, l->count * sizeof l->queue[0]);
    for (i = 0; i < l->count; i++)
        waiting |= (uint16_t)(1u << l->queue[i].bit);

    /* Held stays shown; what is not shown needs a new press. */
    down = (uint16_t)(fresh | (l->shown & l->level & ~waiting));
    if (l->one_axis && fresh & UP_DOWN)
        down &= (uint16_t)~LEFT_RIGHT;
    if (l->one_axis && fresh & LEFT_RIGHT)
        down &= (uint16_t)~UP_DOWN;
    l->shown = down;

    g->wButtons = (WORD)((g->wButtons & ~0xFF) | (down & 0xFF));
    for (i = 8; i < LATCH_COUNT; i++) {
        const int is = down >> i & 1;
        if (is != (l->level >> i & 1))
            g->bAnalogButtons[i - 8] = is ? 255 : 0;
    }
}
