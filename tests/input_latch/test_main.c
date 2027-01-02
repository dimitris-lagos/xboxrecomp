/* Presses against a title that looks at the pad now and then. */
#include "input_latch.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_fail;
static uint32_t s_ms;        /* the clock; every look is 16 ms on */
#define CHECK(c, what) do { if (!(c)) { printf("FAIL: %s\n", what); s_fail = 1; } } while (0)

static XBOX_GAMEPAD pad(int dpad, int a)
{
    XBOX_GAMEPAD g;
    memset(&g, 0, sizeof g);
    g.wButtons = (WORD)(dpad ? XBOX_GAMEPAD_DPAD_DOWN : 0);
    g.bAnalogButtons[XBOX_BUTTON_A] = (BYTE)a;
    return g;
}

static int look(InputLatch *l, XBOX_GAMEPAD g, int analog)
{
    xbox_InputLatch_Show(l, &g, s_ms += 16);
    return analog ? g.bAnalogButtons[XBOX_BUTTON_A] : g.wButtons & XBOX_GAMEPAD_DPAD_DOWN ? 1 : 0;
}

/* One tap `after` ms after the last one. */
static void tap(InputLatch *l, int digital, int analog, int after)
{
    XBOX_GAMEPAD g;
    memset(&g, 0, sizeof g);
    g.wButtons = (WORD)digital;
    if (analog >= 0)
        g.bAnalogButtons[analog] = 255;
    xbox_InputLatch_Feed(l, &g, s_ms += (uint32_t)after);
    memset(&g, 0, sizeof g);
    xbox_InputLatch_Feed(l, &g, s_ms);
}

/* What the title sees with these digital buttons held: those, and A as 0x100. */
static int seen_with(InputLatch *l, int digital)
{
    XBOX_GAMEPAD g;
    memset(&g, 0, sizeof g);
    g.wButtons = (WORD)digital;
    xbox_InputLatch_Show(l, &g, s_ms += 16);
    return g.wButtons | (g.bAnalogButtons[XBOX_BUTTON_A] ? 0x100 : 0);
}

int main(void)
{
    InputLatch l;
    XBOX_GAMEPAD up = pad(0, 0), down = pad(1, 200);

    memset(&l, 0, sizeof l);
    xbox_InputLatch_Feed(&l, &down, s_ms);            /* a tap between two looks */
    xbox_InputLatch_Feed(&l, &up, s_ms);
    CHECK(look(&l, up, 0) == 1, "a short press is seen");
    CHECK(look(&l, up, 0) == 0, "for one look only");

    memset(&l, 0, sizeof l);
    xbox_InputLatch_Feed(&l, &down, s_ms);
    xbox_InputLatch_Feed(&l, &up, s_ms);
    CHECK(look(&l, up, 1) == 255, "a short press of an analog button is a full one");
    CHECK(look(&l, up, 1) == 0, "and ends");

    memset(&l, 0, sizeof l);                    /* held: as it is */
    CHECK(look(&l, down, 1) == 200 && look(&l, down, 1) == 200 && look(&l, up, 1) == 0,
          "a held button keeps its pressure");

    memset(&l, 0, sizeof l);                    /* released and pressed again between looks */
    CHECK(look(&l, down, 0) == 1, "pressed");
    xbox_InputLatch_Feed(&l, &up, s_ms);
    xbox_InputLatch_Feed(&l, &down, s_ms);
    CHECK(look(&l, down, 0) == 0, "two presses have a release between them");
    CHECK(look(&l, down, 0) == 1 && look(&l, up, 0) == 0, "then the second one");

    memset(&l, 0, sizeof l);                    /* down, then A, while the title hung */
    tap(&l, XBOX_GAMEPAD_DPAD_DOWN, -1, 100);
    tap(&l, 0, XBOX_BUTTON_A, 100);
    CHECK(seen_with(&l, 0) == XBOX_GAMEPAD_DPAD_DOWN, "the first press alone");
    CHECK(seen_with(&l, 0) == 0x100, "the later one at the next look");
    CHECK(seen_with(&l, 0) == 0, "and no more");

    memset(&l, 0, sizeof l);                    /* two buttons at once stay together */
    tap(&l, XBOX_GAMEPAD_DPAD_DOWN, XBOX_BUTTON_A, 100);
    CHECK(seen_with(&l, 0) == (XBOX_GAMEPAD_DPAD_DOWN | 0x100), "pressed as one, shown as one");

    memset(&l, 0, sizeof l);                    /* A again and again while the title hung */
    tap(&l, 0, XBOX_BUTTON_A, 100);
    tap(&l, 0, XBOX_BUTTON_A, 200);
    tap(&l, 0, XBOX_BUTTON_A, 200);
    CHECK(seen_with(&l, 0) == 0x100 && seen_with(&l, 0) == 0 && seen_with(&l, 0) == 0,
          "an A without an answer counts once");

    memset(&l, 0, sizeof l);                    /* down, down, up, all in the same moment */
    tap(&l, XBOX_GAMEPAD_DPAD_DOWN, -1, 100);
    tap(&l, XBOX_GAMEPAD_DPAD_DOWN, -1, 0);
    tap(&l, XBOX_GAMEPAD_DPAD_UP, -1, 0);
    CHECK(seen_with(&l, 0) == XBOX_GAMEPAD_DPAD_DOWN && seen_with(&l, 0) == 0
          && seen_with(&l, 0) == XBOX_GAMEPAD_DPAD_DOWN && seen_with(&l, 0) == XBOX_GAMEPAD_DPAD_UP
          && seen_with(&l, 0) == 0, "each of them, in order");

    memset(&l, 0, sizeof l);                    /* two directions in one moment */
    l.one_axis = 1;
    tap(&l, XBOX_GAMEPAD_DPAD_DOWN | XBOX_GAMEPAD_DPAD_RIGHT, -1, 100);
    CHECK(seen_with(&l, 0) == XBOX_GAMEPAD_DPAD_DOWN && seen_with(&l, 0) == XBOX_GAMEPAD_DPAD_RIGHT,
          "one axis at a look");

    memset(&l, 0, sizeof l);                    /* right before down is let go */
    l.one_axis = 1;
    CHECK(seen_with(&l, XBOX_GAMEPAD_DPAD_DOWN) == XBOX_GAMEPAD_DPAD_DOWN, "down");
    CHECK(seen_with(&l, XBOX_GAMEPAD_DPAD_DOWN | XBOX_GAMEPAD_DPAD_RIGHT) == XBOX_GAMEPAD_DPAD_RIGHT
          && seen_with(&l, XBOX_GAMEPAD_DPAD_DOWN | XBOX_GAMEPAD_DPAD_RIGHT) == XBOX_GAMEPAD_DPAD_RIGHT,
          "the new direction ends the old one");
    memset(&l, 0, sizeof l);
    CHECK(seen_with(&l, XBOX_GAMEPAD_DPAD_DOWN) && seen_with(&l, XBOX_GAMEPAD_DPAD_DOWN | XBOX_GAMEPAD_DPAD_RIGHT)
          == (XBOX_GAMEPAD_DPAD_DOWN | XBOX_GAMEPAD_DPAD_RIGHT), "unless the title takes diagonals");

    {   /* steering: the thumb holds left and slips onto up for a moment */
        const int left = XBOX_GAMEPAD_DPAD_LEFT, up_left = left | XBOX_GAMEPAD_DPAD_UP;
        int i, seen = 0;
        memset(&l, 0, sizeof l);
        l.one_axis = 1;                         /* held since a menu */
        seen_with(&l, left);
        l.one_axis = 0;
        for (i = 0; i < 30; i++)
            seen += !!(seen_with(&l, i / 10 == 1 ? up_left : left) & left);
        CHECK(seen == 30, "a direction held stays while another comes and goes");
    }

    {   /* any pattern of at most one press a look: as many presses seen as made */
        int i, made = 0, seen = 0, level = 0, last = 0;
        memset(&l, 0, sizeof l);
        srand(7);
        for (i = 0; i < 100000; i++) {
            int now, k;
            if (!(i % 3))                       /* one tap, or a hold begun or ended */
                for (k = rand() % 3; k > 0; k--) {
                    XBOX_GAMEPAD g;
                    level = !level;
                    made += level;
                    g = pad(level, 0);
                    xbox_InputLatch_Feed(&l, &g, s_ms);
                }
            now = look(&l, pad(level, 0), 0);
            seen += now && !last;
            last = now;
        }
        CHECK(seen >= made - 1 && seen <= made, "every press once");
        printf("%d presses made, %d seen\n", made, seen);
    }
    printf(s_fail ? "FAILED\n" : "PASS\n");
    return s_fail;
}
