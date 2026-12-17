/* Presses against a title that looks at the pad now and then. */
#include "input_latch.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_fail;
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
    xbox_InputLatch_Show(l, &g);
    return analog ? g.bAnalogButtons[XBOX_BUTTON_A] : g.wButtons & XBOX_GAMEPAD_DPAD_DOWN ? 1 : 0;
}

int main(void)
{
    InputLatch l;
    XBOX_GAMEPAD up = pad(0, 0), down = pad(1, 200);

    memset(&l, 0, sizeof l);
    xbox_InputLatch_Feed(&l, &down);            /* a tap between two looks */
    xbox_InputLatch_Feed(&l, &up);
    CHECK(look(&l, up, 0) == 1, "a short press is seen");
    CHECK(look(&l, up, 0) == 0, "for one look only");

    memset(&l, 0, sizeof l);
    xbox_InputLatch_Feed(&l, &down);
    xbox_InputLatch_Feed(&l, &up);
    CHECK(look(&l, up, 1) == 255, "a short press of an analog button is a full one");
    CHECK(look(&l, up, 1) == 0, "and ends");

    memset(&l, 0, sizeof l);                    /* held: as it is */
    CHECK(look(&l, down, 1) == 200 && look(&l, down, 1) == 200 && look(&l, up, 1) == 0,
          "a held button keeps its pressure");

    memset(&l, 0, sizeof l);                    /* released and pressed again between looks */
    CHECK(look(&l, down, 0) == 1, "pressed");
    xbox_InputLatch_Feed(&l, &up);
    xbox_InputLatch_Feed(&l, &down);
    CHECK(look(&l, down, 0) == 0, "two presses have a release between them");
    CHECK(look(&l, down, 0) == 1 && look(&l, up, 0) == 0, "then the second one");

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
                    xbox_InputLatch_Feed(&l, &g);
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
