/*
 * nv2a_vk_scale.h: at whole scales what it always was, and at every other no gap and no
 * overlap between what the title puts side by side.
 */
#include <stdio.h>
#include "nv2a_vk_scale.h"

static int s_fail;
#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); s_fail = 1; } } while (0)

static void whole_scales(void)
{
    uint32_t times, n;

    for (times = 1; times <= 5; times++) {
        const uint32_t k = times * NV2A_VK_SCALE_ONE;
        int same = 1;

        for (n = 0; n <= 4096; n++)
            same &= nv2a_vk_scaled(n, k) == n * times && nv2a_vk_scaled_from(n, k) == n / times;
        CHECK(same);
        CHECK(nv2a_vk_scaled_run(3, 17, k) == 14);
    }
}

/* The title's pixel under a drawn one is the one whose edges it lies between. */
static void every_pixel_has_its_own(void)
{
    uint32_t k, n, p;

    for (k = NV2A_VK_SCALE_ONE; k <= 80; k++) {
        int right = 1;

        for (n = 0; n < 2048; n++) {
            right &= nv2a_vk_scaled(n + 1, k) > nv2a_vk_scaled(n, k);
            for (p = nv2a_vk_scaled(n, k); p < nv2a_vk_scaled(n + 1, k); p++)
                right &= nv2a_vk_scaled_from(p, k) == n;
        }
        CHECK(right);
        CHECK(nv2a_vk_scaled(640, k) == 40 * k && nv2a_vk_scaled(480, k) == 30 * k);
    }
}

/* A blit samples evenly from its first edge to its last: each run's pixels, taken so, are
 * the ones the edges say, and the runs follow one another to the end. */
static void runs_keep_the_edges(void)
{
    uint32_t k, at, end, n, p;

    for (k = NV2A_VK_SCALE_ONE; k <= 80; k++) {
        int right = 1;

        for (at = 0; at < 20; at++)
            for (end = at + 1; end < 40; end++) {
                uint32_t x = at;

                while (x < end) {
                    const uint32_t a = nv2a_vk_scaled(x, k);

                    n = nv2a_vk_scaled_run(x, end, k);
                    if (!n || x + n > end) {
                        right = 0;
                        break;
                    }
                    for (p = a; p < nv2a_vk_scaled(x + n, k); p++)
                        right &= x + (2 * (p - a) + 1) * n / (2 * (nv2a_vk_scaled(x + n, k) - a))
                                 == nv2a_vk_scaled_from(p, k);
                    x += n;
                }
            }
        CHECK(right);
    }
}

static void percentages(void)
{
    static const struct { uint32_t lines, rows, percent, k; } of[] = {
        { 1440, 480, 33, 16 }, { 1440, 480, 50, 24 }, { 1440, 480, 59, 28 }, { 1440, 480, 67, 32 },
        { 1080, 480, 33, 16 }, { 1080, 480, 50, 18 }, { 1080, 480, 59, 21 }, { 1080, 480, 67, 24 },
        { 2160, 480, 33, 24 }, { 2160, 480, 50, 36 }, { 2160, 480, 59, 42 }, { 2160, 480, 67, 48 },
        { 1440, 450, 50, 26 }, { 480, 480, 67, 16 }, { 8640, 480, 67, 80 },
    };
    uint32_t i;

    for (i = 0; i < sizeof of / sizeof of[0]; i++)
        CHECK(nv2a_vk_scale_percent(of[i].lines, of[i].rows, of[i].percent, 80) == of[i].k);
    CHECK(nv2a_vk_scale_percent(2160, 480, 67, 32) == 32);
}

int main(void)
{
    whole_scales();
    every_pixel_has_its_own();
    runs_keep_the_edges();
    percentages();
    if (!s_fail)
        printf("the drawing scale: ok\n");
    return s_fail;
}
