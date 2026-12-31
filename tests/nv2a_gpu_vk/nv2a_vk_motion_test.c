/* A row of equal posts beside a road, a camera that drives along it, and a car: each draw has
 * to find its own place in the frame before, also where posts come and go. */
#include <stdio.h>
#include <string.h>

#include "nv2a_vk_motion.h"

enum { SEEN = 12, FRAMES = 60, POST = 1, CAR = 2, SIGN = 3 };

static int s_bad;
static float s_c[NV2A_VK_MOTION_FLOATS];
static uint32_t s_revision;

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); s_bad++; } } while (0)

/* The constants of a mesh at x, z seen from `camera`, as a title sets them: a matrix that
 * holds both, and much that is the same for all. */
static const float *at(float x, float z, float camera)
{
    int i;

    for (i = 0; i < NV2A_VK_MOTION_FLOATS; i++)
        s_c[i] = (float)(i % 7) * 0.25f;
    s_c[0] = 1.3f;
    s_c[3] = 1.3f * x;
    s_c[11] = z - camera;
    s_c[15] = z - camera;
    s_revision++;
    return s_c;
}

int main(void)
{
    Nv2aVkMotionStats st;
    const float *was, *first;
    float step = 0.0f, camera = 0.0f;
    uint32_t post[SEEN], car;
    int f, i;

    for (f = 0; f < FRAMES; f++) {
        float before = camera;
        int from, had = (int)(before / 10.0f);

        step = 0.5f + 0.05f * (float)(f % 9);           /* up to 1 of the 10 between posts */
        camera += f ? step : 0.0f;
        from = (int)(camera / 10.0f);
        /* Every other frame from the far end: the order is no guide. */
        for (i = 0; i < SEEN; i++) {
            int n = from + (f & 1 ? SEEN - 1 - i : i);
            float z = 10.0f * (float)n + 5.0f;

            post[i] = nv2a_vk_motion_draw(POST, at(4.0f, z, camera), s_revision);
        }
        /* The car stays where it is before the camera. */
        car = nv2a_vk_motion_draw(CAR, at(0.0f, camera + 6.0f, camera), s_revision);
        for (i = 0; i < SEEN; i++) {
            int n = from + (f & 1 ? SEEN - 1 - i : i);
            float z = 10.0f * (float)n + 5.0f;

            was = nv2a_vk_motion_was(post[i]);
            if (!f)
                CHECK(!was);
            else if (n >= had + SEEN)
                CHECK(!was);                /* it was not there */
            else if (was)
                CHECK(was[11] == z - before);
            else
                CHECK(z - camera < 1.0f);   /* it may not know of one that passes the camera */
        }
        was = nv2a_vk_motion_was(car);
        CHECK(!was == !f);
        CHECK(!was || (was[11] > 5.99f && was[11] < 6.01f));
        nv2a_vk_motion_end(&st);
        CHECK(st.draws == SEEN + 1);
    }
    /* Never seen, then seen, then everything forgotten. */
    CHECK(!nv2a_vk_motion_was(nv2a_vk_motion_draw(SIGN, at(1.0f, 1.0f, 0.0f), s_revision)));
    nv2a_vk_motion_end(NULL);
    first = nv2a_vk_motion_was(nv2a_vk_motion_draw(SIGN, at(2.0f, 1.0f, 0.0f), s_revision));
    CHECK(first && first[3] == 1.3f);
    CHECK(!nv2a_vk_motion_was(nv2a_vk_motion_draw(SIGN, at(2.0f, 1.0f, 0.0f), s_revision)));    /* one was there */
    nv2a_vk_motion_end(NULL);
    nv2a_vk_motion_forget();
    CHECK(!nv2a_vk_motion_was(nv2a_vk_motion_draw(SIGN, at(2.0f, 1.0f, 0.0f), s_revision)));
    nv2a_vk_motion_free();
    printf(s_bad ? "%d wrong\n" : "every draw found its own\n", s_bad);
    return s_bad != 0;
}
