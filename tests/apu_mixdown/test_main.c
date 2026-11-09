/* mcpx_apu_dsp_frame must mix down every speaker bin the guest routed to,
 * not the first two. See README.md for the measurement that found this.
 *
 * Run with: ctest --test-dir <build>   (two arms; see CMakeLists.txt) */
#include "apu_state.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The runtime links against the title's dispatch; nothing here calls it. */
void *recomp_lookup(unsigned long address) { (void)address; abort(); }
void *recomp_lookup_manual(unsigned long address) { (void)address; abort(); }

/* The bins a title's 3D positional voices actually land in, from JSRF's own
 * V0BIN..V3BIN. 6 and 8 are even (left), 7 and 9 odd (right), so a mixdown
 * that preserves the guest's stereo pairing puts signal on both channels. */
#define EFFECT_BIN_LO 6
#define EFFECT_BIN_HI 10

/* One frame with `value` on bins lo..hi and nothing elsewhere; returns the
 * first output sample of each channel. */
static void run_frame(MCPXAPUState *d, int lo, int hi, float value,
                      int *left, int *right)
{
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    int i, b;

    memset(mixbins, 0, sizeof mixbins);
    for (b = lo; b <= hi; ++b)
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; ++i)
            mixbins[b][i] = value;
    mcpx_apu_dsp_frame(d, mixbins);
    *left = d->monitor.frame_buf[0][0];
    *right = d->monitor.frame_buf[0][1];
}

/* The default: speaker feeds only. The 3D bins reach both channels equally,
 * the centre is shared, and the I3DL2 reverb input (bin 10) and the effect
 * sends, heard dry before, add nothing. */
static int test_speakers(MCPXAPUState *d)
{
    int l, r;

    run_frame(d, 6, 7, 0.25f, &l, &r);
    if (!l || l != r) {
        fprintf(stderr, "FAIL: XTLK front bins 6/7 gave left=%d right=%d\n", l, r);
        return 1;
    }
    run_frame(d, 2, 2, 0.25f, &l, &r);
    if (!l || l != r) {
        fprintf(stderr, "FAIL: centre bin 2 gave left=%d right=%d\n", l, r);
        return 1;
    }
    run_frame(d, 10, NUM_MIXBINS - 1, 0.25f, &l, &r);
    if (l || r) {
        fprintf(stderr, "FAIL: effect sends 10..31 heard dry (left=%d right=%d)\n", l, r);
        return 1;
    }
    run_frame(d, 6, 10, 0.25f, &l, &r);
    if (l != r) {
        fprintf(stderr, "FAIL: 3D voice plus reverb send unbalanced (left=%d right=%d)\n", l, r);
        return 1;
    }
    puts("PASS: speaker and 3D bins heard balanced, effect sends not heard dry.");
    return 0;
}

int main(void)
{
    const char *expect_env = getenv("RECOMP_TEST_MIXDOWN_EXPECT");
    const int expect_heard = expect_env ? atoi(expect_env) : 1;

    /* Zeroed is deliberately enough: ram_ptr NULL makes dsp_ack_frame return
     * before it touches guest memory, and monitor.point 0 is MON_AC97, which
     * is not MON_VP, so the mixdown runs. */
    MCPXAPUState *d = (MCPXAPUState *)calloc(1, sizeof(*d));
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    int i, b, nonzero_left = 0, nonzero_right = 0;

    if (!d) { fprintf(stderr, "out of memory\n"); return 2; }

    /* Signal ONLY above bin 1. Bins 0 and 1 stay silent, so anything that
     * arrives can only have come from the wider mixdown. */
    for (b = EFFECT_BIN_LO; b <= EFFECT_BIN_HI; ++b)
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; ++i)
            mixbins[b][i] = 0.5f;

    mcpx_apu_dsp_frame(d, mixbins);

    for (i = 0; i < NUM_SAMPLES_PER_FRAME; ++i) {
        if (d->monitor.frame_buf[i][0]) nonzero_left = 1;
        if (d->monitor.frame_buf[i][1]) nonzero_right = 1;
    }

    if (expect_heard) {
        if (!nonzero_left || !nonzero_right) {
            fprintf(stderr,
                    "FAIL: signal in bins %d..%d did not reach the frame "
                    "buffer (left=%d right=%d). Every 3D voice a title plays "
                    "is being discarded.\n",
                    EFFECT_BIN_LO, EFFECT_BIN_HI, nonzero_left, nonzero_right);
            free(d);
            return 1;
        }
        puts("PASS: bins above 1 reach the output on both channels.");
    } else {
        /* The negative control. Without it, a mixdown that ignored its own
         * switch would pass the arm above and silently reintroduce nothing. */
        if (nonzero_left || nonzero_right) {
            fprintf(stderr,
                    "FAIL: RECOMP_APU_MIXDOWN_ALL=0 still mixed bins above 1 "
                    "(left=%d right=%d), so the on arm proves nothing.\n",
                    nonzero_left, nonzero_right);
            free(d);
            return 1;
        }
        puts("PASS: with the switch off the same signal is discarded, "
             "which is the behaviour this change replaces.");
    }

    free(d);
    return 0;
}
