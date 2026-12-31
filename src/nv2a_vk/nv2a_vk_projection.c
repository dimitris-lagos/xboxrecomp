/* See nv2a_vk_projection.h. */
#include "nv2a_vk_projection.h"
#include "nv2a_vsh_interp.h"

#include <math.h>
#include <string.h>

#define KNOWN 16u               /* projections remembered */
#define LOOKS 16u               /* draws looked at, a frame */
#define FORGOTTEN 120u          /* frames without a draw of it */
#define SETTLED 4096u           /* draws that count before the older ones count less */

static struct Known {
    double less, b;             /* as the frame's */
    double sum_less, sum_b, sum_weight;
    double origin_w;            /* of the one it was found with, until the next frame */
    double sum;                 /* the most of added_up(), forgotten slowly */
    uint32_t last, draws;       /* draws 0: free */
} s_known[KNOWN];

static struct {
    uint32_t started, frame, seen, seen_before, looked;
    Nv2aVkProjections with;
} s_frame;

static double as_float(uint32_t bits)
{
    float f;

    memcpy(&f, &bits, sizeof f);
    return f;
}

/* ---- the title's transform, of one made-up point ---------------------------- */

typedef struct { double x[4]; } Vec;

static Vec operand(uint32_t from, uint32_t temporary, Vec in, Vec constant, const Vec *r,
                   uint32_t swizzle, uint32_t negate)
{
    Vec v = from == 1 ? r[temporary <= 12 ? temporary : 0] : from == 2 ? in : constant, o;
    int i;

    for (i = 0; i < 4; i++) {
        o.x[i] = v.x[swizzle >> (6 - 2 * i) & 3];
        if (negate)
            o.x[i] = -o.x[i];
    }
    return o;
}

static Vec mac(uint32_t op, Vec a, Vec b, Vec c)
{
    double dot = a.x[0] * b.x[0] + a.x[1] * b.x[1] + a.x[2] * b.x[2];
    Vec o = a;
    int i;

    for (i = 0; i < 4; i++)
        switch (op) {
        case 2:  o.x[i] = a.x[i] * b.x[i]; break;
        case 3:  o.x[i] = a.x[i] + c.x[i]; break;
        case 4:  o.x[i] = a.x[i] * b.x[i] + c.x[i]; break;
        case 5:  o.x[i] = dot; break;
        case 6:  o.x[i] = dot + b.x[3]; break;
        case 7:  o.x[i] = dot + a.x[3] * b.x[3]; break;
        case 8:  o.x[i] = i == 0 ? 1 : i == 1 ? a.x[1] * b.x[1] : i == 2 ? a.x[2] : b.x[3]; break;
        case 9:  o.x[i] = a.x[i] < b.x[i] ? a.x[i] : b.x[i]; break;
        case 10: o.x[i] = a.x[i] >= b.x[i] ? a.x[i] : b.x[i]; break;
        case 11: o.x[i] = a.x[i] < b.x[i]; break;
        case 12: o.x[i] = a.x[i] >= b.x[i]; break;
        default: break;
        }
    return o;
}

/* EXP, LOG and LIT are no part of a position: a program that uses one for it is found to
 * be no projection. */
static Vec ilu(uint32_t op, Vec c)
{
    double x = c.x[0], v = 0;
    Vec o = c;
    int i;

    if (op == 1)
        return o;
    if (op == 2 || op == 3)
        v = x != 0 ? 1 / x : 0;
    else if (op == 4)
        v = x != 0 ? 1 / sqrt(fabs(x)) : 0;
    for (i = 0; i < 4; i++)
        o.x[i] = v;
    return o;
}

static void write_to(Vec *to, Vec v, uint32_t mask)
{
    int i;

    for (i = 0; i < 4; i++)
        if (mask >> (3 - i) & 1)
            to->x[i] = v.x[i];
}

/* The program in double (its fields: the top of nv2a_vsh_interp.c), `others` in every
 * attribute but the position. */
static Vec program(const Nv2aRawBatch *b, Vec position, Vec others)
{
    Vec r[13] = { 0 };
    int a0 = 0, i;
    uint32_t at;

    r[12].x[3] = 1;
    for (at = b->program_start; at < NV2A_VSH_SLOTS; at++) {
        const uint32_t *w = b->program[at];
        uint32_t mop = w[1] >> 21 & 15, iop = w[1] >> 25 & 7, to = w[3] >> 20 & 15;
        int from = (int)(w[1] >> 13 & 255) + (w[3] & 2 ? a0 : 0);
        Vec in = (w[1] >> 9 & 15) == 0 ? position : others, constant = { { 0 } }, x, y, z, m, s;

        if (from >= 0 && from < NV2A_VSH_CONSTANTS)
            for (i = 0; i < 4; i++)
                constant.x[i] = b->constants[from][i];
        x = operand(w[2] >> 26 & 3, w[2] >> 28, in, constant, r, w[1] & 255, w[1] >> 8 & 1);
        y = operand(w[2] >> 11 & 3, w[2] >> 13 & 15, in, constant, r, w[2] >> 17 & 255,
                    w[2] >> 25 & 1);
        z = operand(w[3] >> 28 & 3, (w[2] & 3) << 2 | w[3] >> 30, in, constant, r,
                    w[2] >> 2 & 255, w[2] >> 10 & 1);
        m = mac(mop, x, y, z);
        s = ilu(iop, z);
        if (mop == 13)
            a0 = fabs(x.x[0]) < 1e6 ? (int)floor(x.x[0] + 0.001) : 0;
        else if (mop && to <= 12)
            write_to(&r[to], m, w[3] >> 24);
        if (iop && (mop || to <= 12))
            write_to(&r[mop ? 1 : to], s, w[3] >> 16);
        if ((w[3] & 0x800) && !(w[3] >> 3 & 255))
            write_to(&r[12], w[3] & 4 ? s : m, w[3] >> 12);
        if (w[3] & 1)
            break;
    }
    return r[12];
}

/* Its depth and w, and x and y times w; 0: the first two are no numbers. */
static int transform(const Nv2aRawBatch *b, Vec position, Vec others, double *z, double *w,
                     double xy[2])
{
    if (b->transform == NV2A_TRANSFORM_FIXED) {
        int i;

        *z = *w = xy[0] = xy[1] = 0;
        for (i = 0; i < 4; i++) {
            xy[0] += position.x[i] * as_float(b->regs[(0x0680 + 4 * i) / 4]);
            xy[1] += position.x[i] * as_float(b->regs[(0x0690 + 4 * i) / 4]);
            *z += position.x[i] * as_float(b->regs[(0x06A0 + 4 * i) / 4]);
            *w += position.x[i] * as_float(b->regs[(0x06B0 + 4 * i) / 4]);
        }
        *z = *z / *w + b->constants[59][2];
    } else {
        Vec o = program(b, position, others);

        *z = o.x[2];
        *w = o.x[3];
        xy[0] = o.x[0] * *w;
        xy[1] = o.x[1] * *w;
    }
    return isfinite(*z) && isfinite(*w);
}

/* ---- the projection --------------------------------------------------------- */

/* What the title adds up to a w near the eye, all of it as if positive: that is what it
 * rounds. The eye is where x, y and w are all 0. `to`: what each grows by along each axis,
 * `from`: what they are at the origin. */
static double added_up(const double to[3][3], const double from[3])
{
    double c[3][3], whole, sum = 0;
    int i, k;

    for (i = 0; i < 3; i++)
        for (k = 0; k < 3; k++)
            c[i][k] = to[(i + 1) % 3][(k + 1) % 3] * to[(i + 2) % 3][(k + 2) % 3]
                    - to[(i + 1) % 3][(k + 2) % 3] * to[(i + 2) % 3][(k + 1) % 3];
    whole = to[0][0] * c[0][0] + to[0][1] * c[0][1] + to[0][2] * c[0][2];
    for (k = 0; k < 3; k++) {
        double e = (from[0] * c[0][k] + from[1] * c[1][k] + from[2] * c[2][k]) / whole;

        sum += fabs(e * to[2][k]);
    }
    return isfinite(sum) ? sum : 0;
}

/* From three points at a w of 1, 10,000 and 30, the last to tell whether the depth is
 * a + b / w at all. `origin_w`: the object's origin's. `sum`: as
 * added_up(). */
static int find(const Nv2aRawBatch *b, double most, Vec others, double *less, double *off,
                double *origin_w, double *sum)
{
    static const double at[3] = { 1, 1e4, 30 };
    double along[3], length = 0, z[3], w[3], to_b, to_a, from[3], to[3][3], xy[2];
    Vec p = { { 0, 0, 0, 1 } };
    int i, k;

    if (!transform(b, p, others, &z[0], origin_w, from))
        return 0;
    from[2] = *origin_w;
    for (i = 0; i < 3; i++) {
        Vec q = p;

        q.x[i] = 1;
        if (!transform(b, q, others, &z[0], &w[0], xy))
            return 0;
        to[0][i] = xy[0] - from[0];
        to[1][i] = xy[1] - from[1];
        to[2][i] = along[i] = w[0] - *origin_w;
        length += along[i] * along[i];
    }
    if (length < 1e-20)
        return 0;
    for (k = 0; k < 3; k++) {
        for (i = 0; i < 3; i++)
            p.x[i] = along[i] * (at[k] - *origin_w) / length;
        if (!transform(b, p, others, &z[k], &w[k], xy) || fabs(w[k] / at[k] - 1) > 1e-6)
            return 0;
    }
    to_b = (z[0] - z[1]) / (1 / w[0] - 1 / w[1]);
    to_a = z[1] - to_b / w[1];
    if (to_b == 0 || fabs(to_a + to_b / w[2] - z[2]) > 2 + 1e-3 * fabs(to_b / w[2]))
        return 0;
    *less = 1 - to_a / most;
    *off = to_b / most;
    *sum = added_up(to, from);
    return 1;
}

static void look_at(const Nv2aRawBatch *b, double most)
{
    /* What a program takes from other attributes (the weights of its matrices): one. */
    static const Vec others[2] = { { { 0, 0, 0, 1 } }, { { 1, 0, 0, 0 } } };
    struct Known *k = NULL, *oldest = s_known;
    double less, off, origin_w, sum, weight;
    uint32_t i;

    if (!find(b, most, others[0], &less, &off, &origin_w, &sum)
        && (b->transform == NV2A_TRANSFORM_FIXED
            || !find(b, most, others[1], &less, &off, &origin_w, &sum)))
        return;
    /* The same one, but for what each object's matrix lost to rounding. */
    for (i = 0; i < KNOWN && !k; i++) {
        struct Known *c = &s_known[i];

        if (c->draws && fabs(c->less - less) < 1e-6
            && fabs(c->b - off) < 5e-3 * fabs(off)
                                  + 3e-7 * (fabs(origin_w) + fabs(c->origin_w) + 1))
            k = c;
        else if (!c->draws || (oldest->draws && c->last < oldest->last))
            oldest = c;
    }
    if (!k) {
        k = oldest;
        memset(k, 0, sizeof *k);
        k->less = less;
        k->b = off;
        k->origin_w = origin_w;
    }
    /* The nearer the eye the object, the less was lost. */
    weight = 1 / (1 + origin_w * origin_w);
    k->sum_less += weight * less;
    k->sum_b += weight * off;
    k->sum_weight += weight;
    k->sum = fmax(k->sum, sum);
    k->draws++;
    k->last = s_frame.frame;
}

static void next_frame(uint32_t frame)
{
    uint32_t i, n, taken = 0;

    s_frame.started = 1;
    s_frame.frame = frame;
    s_frame.seen_before = s_frame.seen;
    s_frame.seen = s_frame.looked = 0;
    for (i = 0; i < KNOWN; i++) {
        struct Known *c = &s_known[i];

        if (!c->draws)
            continue;
        if (frame - c->last > FORGOTTEN) {
            c->draws = 0;
            continue;
        }
        c->less = c->sum_less / c->sum_weight;
        c->b = c->sum_b / c->sum_weight;
        c->origin_w = 0;
        c->sum *= 0.95;
        if (c->draws > SETTLED) {
            c->sum_less /= 2;
            c->sum_b /= 2;
            c->sum_weight /= 2;
            c->draws /= 2;
        }
    }
    for (n = 0; n < NV2A_VK_PROJECTIONS; n++) {     /* the most drawn with */
        uint32_t best = KNOWN;

        for (i = 0; i < KNOWN; i++)
            if (s_known[i].draws && !(taken >> i & 1)
                && (best == KNOWN || s_known[i].draws > s_known[best].draws))
                best = i;
        if (best == KNOWN) {        /* no more: the first again */
            s_frame.with.use[n] = n ? s_frame.with.use[0] : (Nv2aVkProjection){ 0, 0 };
            continue;
        }
        taken |= 1u << best;
        if (n == 0)
            s_frame.with.sum = (float)s_known[best].sum;
        s_frame.with.use[n].less = (float)s_known[best].less;
        s_frame.with.use[n].b = (float)s_known[best].b;
    }
}

const Nv2aVkProjections *nv2a_vk_projections(const Nv2aRawBatch *b, double most, uint32_t frame)
{
    if (!s_frame.started || s_frame.frame != frame)
        next_frame(frame);
    /* Spread over the frame, others each time. */
    if (s_frame.looked < LOOKS
        && (s_frame.seen + frame * 7) % (s_frame.seen_before / LOOKS + 1) == 0) {
        s_frame.looked++;
        look_at(b, most);
    }
    s_frame.seen++;
    return s_frame.with.use[0].b != 0 ? &s_frame.with : NULL;
}
