/* nv2a_vk_motion.h: a draw's constants of a frame ago, found again. No card needed. */
#include "nv2a_vk_motion.h"
#include <stdio.h>
#include <string.h>

static int s_bad;
#define CHECK(c) ((c) ? 0 : (s_bad++, printf("CHECK failed, line %d: %s\n", __LINE__, #c)))

static float s_c[NV2A_VK_MOTION_FLOATS];
static uint32_t s_revision;

/* Its place is constant 4's x; the camera's is in constant 0. */
static uint32_t told(uint64_t key, float place, float camera)
{
    s_c[0] = camera;
    s_c[1] = 1000.0f;
    s_c[16] = place;
    return nv2a_vk_motion_draw(key, s_c, ++s_revision);
}

static const float *draw(uint64_t key, float place, float camera)
{
    return nv2a_vk_motion_was(told(key, place, camera));
}

/* What all draws have in common of a camera: 32 numbers. */
static void turned(float by)
{
    int i;

    for (i = 0; i < 32; i++)
        s_c[400 + i] = by * (float)(1 + i % 3);
}

int main(void)
{
    static uint32_t many[6000];
    Nv2aVkMotionStats st;
    const float *was;
    uint32_t i, n, at[40];

    CHECK(draw(7, 1, 0) == NULL);                   /* nothing before the first */
    draw(8, 2, 0);
    nv2a_vk_motion_end(&st);
    CHECK(st.draws == 2 && st.found == 0);

    was = draw(8, 3, 0.1f);                         /* another order, other constants */
    CHECK(was && was[16] == 2.0f && was[0] == 0.0f && was[1] == 1000.0f);
    was = draw(7, 1.5f, 0.1f);
    CHECK(was && was[16] == 1.0f);
    CHECK(draw(9, 1, 0.1f) == NULL);                /* a new one */
    CHECK(draw(7, 1.5f, 0.1f) == NULL);             /* there was but one */
    nv2a_vk_motion_end(&st);
    CHECK(st.draws == 4 && st.found == 2 && st.among == 1);

    /* The same constants, by revision, for two draws. */
    nv2a_vk_motion_draw(20, s_c, ++s_revision);
    nv2a_vk_motion_draw(21, s_c, s_revision);
    nv2a_vk_motion_end(NULL);
    was = draw(21, 9, 0);
    CHECK(was && was[16] == 1.5f);
    nv2a_vk_motion_end(NULL);

    /* A row of trees; the first two are out of the picture in the next frame. Then a new one
     * comes in before the row, which it must not push along. */
    for (i = 0; i < 40; i++)
        told(50, 10.0f * (float)(i + 1), 5.0f);
    nv2a_vk_motion_end(NULL);
    for (i = 2; i < 40; i++)
        at[i] = told(50, 10.0f * (float)(i + 1) + 0.5f, 5.2f);
    for (i = 2, n = 0; i < 40; i++) {
        was = nv2a_vk_motion_was(at[i]);
        n += was && was[16] == 10.0f * (float)(i + 1);
    }
    CHECK(n == 38);
    nv2a_vk_motion_end(&st);
    CHECK(st.found == 38 && st.among == 38);
    for (i = 1; i < 40; i++)
        at[i] = told(50, 10.0f * (float)(i + 1) + 1.0f, 5.4f);
    CHECK(nv2a_vk_motion_was(at[1]) == NULL);
    for (i = 2, n = 0; i < 40; i++) {
        was = nv2a_vk_motion_was(at[i]);
        n += was && was[16] == 10.0f * (float)(i + 1) + 0.5f;
    }
    CHECK(n == 38);
    nv2a_vk_motion_end(NULL);

    /* Four wheels, near to each other, while the camera turns: far more changes for all of them
     * than lies between two. Told in another order in the next frame. */
    for (i = 0; i < 4; i++) {
        turned(1.0f);
        told(60, 100.0f + (float)i, 5.0f);
    }
    nv2a_vk_motion_end(NULL);
    for (i = 0; i < 4; i++) {
        turned(1.5f);
        at[i] = told(60, 100.1f + (float)(3 - i), 7.0f);
    }
    for (i = 0; i < 4; i++) {
        was = nv2a_vk_motion_was(at[i]);
        CHECK(was && was[16] == 100.0f + (float)(3 - i));
    }
    nv2a_vk_motion_end(&st);
    CHECK(st.found == 4 && st.unsure == 0);
    turned(0.0f);

    draw(1, 1, 1);
    nv2a_vk_motion_forget();
    CHECK(draw(50, 30.5f, 5.2f) == NULL && draw(1, 1, 1) == NULL);
    nv2a_vk_motion_end(NULL);

    /* More than there is room for: some are not found, nothing breaks. */
    for (n = 0; n < 2; n++) {
        uint32_t found = 0;

        for (i = 0; i < 6000; i++)
            many[i] = told(1000 + i, 1, (float)n);
        for (i = 0; i < 6000; i++)
            found += nv2a_vk_motion_was(many[i]) != NULL;
        nv2a_vk_motion_end(NULL);
        CHECK(found == (n ? 4096u : 0u));
    }
    CHECK(nv2a_vk_motion_hash(1, "abcdefghij", 10) != nv2a_vk_motion_hash(1, "abcdefghik", 10));
    CHECK(nv2a_vk_motion_hash(1, "abc", 3) == nv2a_vk_motion_hash(1, "abcd", 3));
    nv2a_vk_motion_free();
    printf("motion: %s\n", s_bad ? "FAILED" : "ok");
    return s_bad != 0;
}
