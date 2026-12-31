/* nv2a_vk_projection.c: a projection is found from what objects are drawn with, each
 * through a matrix of its own that lost something to rounding, and nothing is where there
 * is no perspective. */
#include "nv2a_vk_projection.h"
#include "nv2a_vsh_interp.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define MOST 16777215.0

static uint32_t s_regs[0x2000 / 4], s_program[NV2A_VSH_SLOTS][4], s_failed;
static float s_constants[NV2A_VSH_CONSTANTS][4];
static uint32_t s_seed = 1, s_frame = 1;

#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); s_failed++; } } while (0)

static double some(double most)         /* -most .. most */
{
    s_seed = s_seed * 1664525u + 1013904223u;
    return ((double)(s_seed >> 8) / (1 << 23) - 1.0) * most;
}

static void put_reg(uint32_t method, double v)
{
    float f = (float)v;

    memcpy(&s_regs[method / 4], &f, sizeof f);
}

/* One object of a scene: turned as the camera is, somewhere up to `far` away. The depth
 * is a + b / w; `flat`: a + b * w', and a w of 1. */
static void object(double a, double b, double far, int flat)
{
    double turn = 0.7, x = some(far), y = some(far), z = some(far);
    double w[4] = { sin(turn), 0.1, cos(turn), 0 };
    int i;

    w[3] = w[0] * x + w[1] * y + w[2] * z + 5;
    for (i = 0; i < 4; i++) {
        double of_z = flat ? b * w[i] + (i == 3 ? a : 0) : a * w[i] + (i == 3 ? b : 0);
        double of_w = flat ? i == 3 : w[i];

        put_reg(0x06A0 + 4 * i, of_z);
        put_reg(0x06B0 + 4 * i, of_w);
        s_constants[2][i] = (float)of_z;
        s_constants[3][i] = (float)of_w;
    }
}

/* As Direct3D ends a program: DP4s, RCC, MAD with c59. */
static void make_program(void)
{
    static const uint32_t made[4][3] = {
        /* DP4 R12.z, v0, c2 */
        { 7u << 21 | 2u << 13 | 0x1B, 2u << 26 | 0x1Bu << 17 | 3u << 11, 2u << 12 | 1u << 11 },
        /* DP4 R12.w, v0, c3 */
        { 7u << 21 | 3u << 13 | 0x1B, 2u << 26 | 0x1Bu << 17 | 3u << 11, 1u << 12 | 1u << 11 },
        /* RCC R1.x, R12.w */
        { 3u << 25, 0xFFu << 2 | 3, 1u << 28 | 1u << 20 | 8u << 16 },
        /* MAD R12.xyz, R12, R1.x, c59 */
        { 4u << 21 | 59u << 13 | 0x1B, 12u << 28 | 1u << 26 | 1u << 13 | 1u << 11 | 0x1Bu << 2,
          3u << 28 | 14u << 12 | 1u << 11 | 1 } };
    int i;

    for (i = 0; i < 4; i++)
        memcpy(&s_program[i][1], made[i], sizeof made[i]);
}

static const Nv2aVkProjections *frames(const Nv2aRawBatch *b, double a, double off, double far,
                                      int flat)
{
    const Nv2aVkProjections *p = NULL, *first;
    int i, k;

    for (k = 0; k < 5; k++, s_frame++)
        for (i = 0; i < 300; i++) {
            object(a, off, far, flat);
            first = p;
            p = nv2a_vk_projections(b, MOST, s_frame);
            CHECK(i == 0 || p == first);        /* one for all of a frame */
        }
    return p;
}

int main(void)
{
    /* near and far planes: 0.1 and 5000, 4 and none. */
    static const double planes[2][2] = { { 0.1, 5000 }, { 4, 0 } };
    Nv2aRawBatch b;
    int fixed, i;

    memset(&b, 0, sizeof b);
    b.regs = s_regs;
    b.program = (const uint32_t (*)[4])s_program;
    b.constants = (const float (*)[4])s_constants;
    make_program();
    for (fixed = 0; fixed < 2; fixed++)
        for (i = 0; i < 2; i++) {
            double n = planes[i][0], f = planes[i][1];
            double share = f > 0 ? f / (f - n) : 1, a = MOST * share, off = -MOST * share * n;
            const Nv2aVkProjections *p;

            b.transform = fixed ? NV2A_TRANSFORM_FIXED : NV2A_TRANSFORM_PROGRAM;
            s_frame += 200;                     /* long enough to forget the one before */
            p = frames(&b, a, off, 1000, 1);
            CHECK(!p);
            p = frames(&b, a, off, 1000, 0);
            CHECK(p != NULL);
            if (!p)
                continue;
            printf("%s, planes %g %g: %.9g %.9g, not %.9g %.9g\n", fixed ? "fixed" : "program",
                   n, f, p->use[0].less, p->use[0].b, 1 - share, -share * n);
            /* Within a step of the depth at the back of the scene: a itself is rounded in
             * every matrix, the same way in all, which puts nothing out of order. */
            CHECK(fabs((p->use[0].less - (1 - share)) - (p->use[0].b + share * n) / 1000) * MOST < 1);
            CHECK(fabs(p->use[0].b + share * n) < 1e-4 * n + 1e-6);
        }
    puts(s_failed ? "projection: FAILED" : "projection: ok");
    return s_failed != 0;
}
