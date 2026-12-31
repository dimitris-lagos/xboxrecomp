/*
 * NV2A register combiners -> Direct3D 9 ps_1_1 .. ps_1_3 shader tokens. See
 * nv2a_d3d9_ps11.h. The combiner semantics are the CPU evaluator's
 * (src/kernel/nv2a_combiner.c); the token format is the documented D3D9
 * shader bytecode.
 */
#include "nv2a_d3d9_ps11.h"

#include <string.h>

typedef Nv2aPs11Arg Arg;
typedef Nv2aPs11Node Node;
typedef Nv2aPs11Graph Graph;

enum { K_CONST = 1, K_LEAF, K_OP };
/* The operations, as the D3D9 opcodes that do them. */
enum { OP_MOV = 1, OP_ADD = 2, OP_MAD = 4, OP_MUL = 5, OP_DP3 = 8, OP_LRP = 18,
       OP_TEXCOORD = 64, OP_TEX = 66, OP_CND = 80 };
/* Source modifiers, with the values the tokens have. */
enum { MOD_NONE = 0, MOD_NEG = 1, MOD_BIAS = 2, MOD_BIASNEG = 3, MOD_SIGN = 4,
       MOD_SIGNNEG = 5, MOD_COMP = 6 };
enum { R_FOG = 3, R_V0 = 4, R_V1 = 5, R_T0 = 8, R_R0 = 12, R_R1 = 13 };

/* ---- values ------------------------------------------------------------ */

static const Arg NOTHING = { 0, 0, 0 };         /* node 0 is no value */

static float clamp1(float x)
{
    return x < -1.0f ? -1.0f : x > 1.0f ? 1.0f : x;
}

/* An input mapping applied to a known value (the evaluator's map_in). */
static float map_value(float x, uint32_t map)
{
    float p = x < 0.0f ? 0.0f : x;
    switch (map & 7) {
    case 0:  return p;
    case 1:  return 1.0f - (p > 1.0f ? 1.0f : p);
    case 2:  return 2.0f * p - 1.0f;
    case 3:  return -2.0f * p + 1.0f;
    case 4:  return p - 0.5f;
    case 5:  return -p + 0.5f;
    case 6:  return x;
    default: return -x;
    }
}

static int same(Arg a, Arg b)
{
    return a.node == b.node && a.blue == b.blue && a.mod == b.mod;
}

static Arg of(uint32_t node)
{
    Arg a;
    a.node = (uint8_t)node; a.blue = 0; a.mod = MOD_NONE;
    return a;
}

/* A node, or the equal one there is already. */
static uint32_t add_node(Graph *g, const Node *n)
{
    uint32_t i, k;
    for (i = 1; i < g->n; i++) {
        const Node *m = &g->node[i];
        if (m->kind != n->kind || m->scalar != n->scalar)
            continue;
        if (n->kind == K_CONST) {
            if (m->v[0] == n->v[0] && (n->scalar || (m->v[1] == n->v[1] && m->v[2] == n->v[2])))
                return i;
        } else if (n->kind == K_LEAF) {
            if (m->reg == n->reg)
                return i;
        } else if (m->op == n->op && m->shift == n->shift && m->sat == n->sat && m->na == n->na) {
            for (k = 0; k < n->na && same(m->a[k], n->a[k]); k++)
                ;
            if (k == n->na)
                return i;
        }
    }
    if (g->n >= NV2A_PS11_NODES) {
        g->fail = "too many values";
        return 0;
    }
    g->node[g->n] = *n;
    return g->n++;
}

static Arg constant(Graph *g, float r, float gr, float b, int scalar)
{
    Node n;
    memset(&n, 0, sizeof n);
    n.kind = K_CONST;
    n.scalar = (uint8_t)scalar;
    n.v[0] = clamp1(r);
    n.v[1] = scalar ? n.v[0] : clamp1(gr);
    n.v[2] = scalar ? n.v[0] : clamp1(b);
    n.neg = n.v[0] < 0.0f || n.v[1] < 0.0f || n.v[2] < 0.0f;
    n.lo = n.neg ? -1.0f : 0.0f;
    n.hi = 1.0f;
    return of(add_node(g, &n));
}

static Arg leaf(Graph *g, uint32_t reg, int scalar)
{
    Node n;
    memset(&n, 0, sizeof n);
    n.kind = K_LEAF;
    n.scalar = (uint8_t)scalar;
    n.reg = (uint8_t)reg;
    n.hi = 1.0f;
    return of(add_node(g, &n));
}

static int is_const(const Graph *g, Arg a)
{
    return g->node[a.node].kind == K_CONST;
}

static int is_value(const Graph *g, Arg a, float v)
{
    const Node *n = &g->node[a.node];
    return n->kind == K_CONST && n->v[0] == v && n->v[1] == v && n->v[2] == v;
}

static void range(const Graph *g, Arg a, float *lo, float *hi)
{
    float l = g->node[a.node].lo, h = g->node[a.node].hi, t;
    switch (a.mod) {
    case MOD_NEG:     t = l; l = -h; h = -t; break;
    case MOD_BIAS:    l -= 0.5f; h -= 0.5f; break;
    case MOD_BIASNEG: t = l; l = 0.5f - h; h = 0.5f - t; break;
    case MOD_SIGN:    l = 2 * l - 1; h = 2 * h - 1; break;
    case MOD_SIGNNEG: t = l; l = 1 - 2 * h; h = 1 - 2 * t; break;
    case MOD_COMP:    t = l; l = 1 - h; h = 1 - t; break;
    default: break;
    }
    *lo = l; *hi = h;
}

static float arg_lo(const Graph *g, Arg a)
{
    float lo, hi;
    range(g, a, &lo, &hi);
    return lo;
}

/* An operation on up to three values; scalar ones make alpha. */
static Arg op(Graph *g, uint32_t code, int scalar, uint32_t shift, int sat, uint32_t na,
              Arg a, Arg b, Arg c)
{
    static const float scale[4] = { 1.0f, 2.0f, 4.0f, 0.5f };
    float l[3] = { 0, 0, 0 }, h[3] = { 0, 0, 0 }, lo, hi, pl = 0, ph = 0;
    uint32_t i;
    Node n;

    memset(&n, 0, sizeof n);
    n.kind = K_OP;
    n.op = (uint8_t)code; n.scalar = (uint8_t)scalar; n.shift = (uint8_t)shift; n.na = (uint8_t)na;
    n.a[0] = a; n.a[1] = b; n.a[2] = c;
    for (i = 0; i < na; i++)
        range(g, n.a[i], &l[i], &h[i]);
    if (na >= 2) {
        float p[4];
        p[0] = l[0] * l[1]; p[1] = l[0] * h[1]; p[2] = h[0] * l[1]; p[3] = h[0] * h[1];
        pl = ph = p[0];
        for (i = 1; i < 4; i++) {
            if (p[i] < pl) pl = p[i];
            if (p[i] > ph) ph = p[i];
        }
    }
    switch (code) {
    case OP_MOV: lo = l[0]; hi = h[0]; break;
    case OP_ADD: lo = l[0] + l[1]; hi = h[0] + h[1]; break;
    case OP_MUL: lo = pl; hi = ph; break;
    case OP_DP3: lo = 3 * pl; hi = 3 * ph; n.gray = 1; break;
    case OP_MAD: lo = pl + l[2]; hi = ph + h[2]; break;
    default:                                    /* lrp, cnd: one of the last two */
        lo = l[1] < l[2] ? l[1] : l[2];
        hi = h[1] > h[2] ? h[1] : h[2];
        break;
    }
    lo *= scale[shift]; hi *= scale[shift];
    n.sat = (uint8_t)(sat || (lo >= 0.0f && hi > 1.0f));
    if (n.sat && lo < 0.0f) lo = 0.0f;
    n.lo = clamp1(lo); n.hi = clamp1(hi);
    return of(add_node(g, &n));
}

static Arg mov(Graph *g, Arg a, int scalar, uint32_t shift, int sat)
{
    return op(g, OP_MOV, scalar, shift, sat, 1, a, NOTHING, NOTHING);
}

/* What a plain copy copies, where reading that instead is the same. */
static Arg through(const Graph *g, Arg a)
{
    const Node *n = &g->node[a.node];
    if (a.mod == MOD_NONE && !a.blue && n->kind == K_OP && n->op == OP_MOV && !n->shift && !n->sat)
        return n->a[0];
    return a;
}

static Arg negate(Graph *g, Arg a, int scalar)
{
    static const uint8_t to[7] = { MOD_NEG, MOD_NONE, MOD_BIASNEG, MOD_BIAS, MOD_SIGNNEG,
                                   MOD_SIGN, 0xFF };
    const Node *n = &g->node[a.node];
    if (n->kind == K_CONST)
        return constant(g, -n->v[0], -n->v[1], -n->v[2], n->scalar);
    if (to[a.mod] == 0xFF)
        a = mov(g, a, scalar, 0, 0);
    a.mod = to[a.mod];
    return a;
}

/* An input mapping on a value. */
static Arg mapped(Graph *g, Arg a, uint32_t map, int scalar)
{
    static const uint8_t mods[6] = { MOD_NONE, MOD_COMP, MOD_SIGN, MOD_SIGNNEG, MOD_BIAS, MOD_BIASNEG };
    const Node *n = &g->node[a.node];

    if (n->kind == K_CONST) {
        Arg r = constant(g, map_value(n->v[0], map), map_value(n->v[1], map),
                         map_value(n->v[2], map), n->scalar);
        if (map == 1 && r.node != a.node) {
            g->node[r.node].inv_of = a.node;
            g->node[a.node].inv_of = r.node;
        }
        return r;
    }
    a = through(g, a);
    if (map == 6)
        return a;
    if (map == 7)
        return negate(g, a, scalar);
    if (arg_lo(g, a) < 0.0f)
        a = mov(g, a, scalar, 0, 1);            /* only the positive part counts */
    if (map == 0)
        return a;
    if (map == 1 && a.mod == MOD_COMP) {
        a.mod = MOD_NONE;
        return a;
    }
    if (a.mod != MOD_NONE)
        a = mov(g, a, scalar, 0, 0);
    a.mod = mods[map];
    return a;
}

typedef struct { Arg rgb, a; } Reg;

/* An input byte (reg | alpha << 4 | mapping << 5). */
static Arg input(Graph *g, const Reg *rf, uint32_t byte, int alpha)
{
    const Reg *r = &rf[byte & 0xF];
    uint32_t map = (byte >> 5) & 7;
    Arg a;

    if (byte & 0x10) {
        a = r->a;
        if (a.blue && !alpha) {
            /* RGB cannot replicate .b */
            if (g->node[a.node].gray)
                a.blue = 0;
            else
                a = op(g, OP_MOV, 1, 0, 0, 1, a, NOTHING, NOTHING);
        }
    } else {
        a = r->rgb;
        if (alpha && !g->node[a.node].scalar) {
            const Node *n = &g->node[a.node];
            if (n->kind == K_CONST)
                a = constant(g, n->v[2], 0, 0, 1);
            else
                a.blue = 1;
        }
    }
    return mapped(g, a, map, alpha || g->node[a.node].scalar);
}

/* ---- sums of products -------------------------------------------------- */

/* A product: nothing (n 0), one value, or two. */
typedef struct { uint32_t n; Arg a, b; } Term;

static Term one(Arg a)
{
    Term t;
    t.n = 1; t.a = a; t.b = NOTHING;
    return t;
}

static Term product(Graph *g, Arg a, Arg b, int scalar)
{
    Term t;
    t.n = 0; t.a = t.b = NOTHING;
    if (is_value(g, a, 0.0f) || is_value(g, b, 0.0f))
        return t;
    if (is_const(g, a) && is_const(g, b)) {
        const Node *x = &g->node[a.node], *y = &g->node[b.node];
        return one(constant(g, x->v[0] * y->v[0], x->v[1] * y->v[1], x->v[2] * y->v[2],
                            x->scalar && y->scalar));
    }
    if (is_value(g, a, 1.0f)) return one(b);
    if (is_value(g, b, 1.0f)) return one(a);
    if (is_value(g, a, -1.0f)) return one(negate(g, b, scalar || g->node[b.node].scalar));
    if (is_value(g, b, -1.0f)) return one(negate(g, a, scalar || g->node[a.node].scalar));
    t.n = 2; t.a = a; t.b = b;
    return t;
}

static int complements(const Graph *g, Arg a, Arg b)
{
    if (is_const(g, a) && is_const(g, b))
        return g->node[a.node].inv_of == b.node;
    return a.node == b.node && a.blue == b.blue
           && ((a.mod == MOD_NONE && b.mod == MOD_COMP) || (a.mod == MOD_COMP && b.mod == MOD_NONE));
}

/* A term by itself, as a value of the lane. */
static Arg term_value(Graph *g, Term t, int scalar, uint32_t shift)
{
    static const float scale[4] = { 1.0f, 2.0f, 4.0f, 0.5f };
    if (!t.n)
        return constant(g, 0, 0, 0, scalar);
    if (t.n == 2)
        return op(g, OP_MUL, scalar, shift, 0, 2, t.a, t.b, NOTHING);
    if (is_const(g, t.a)) {
        const Node *n = &g->node[t.a.node];
        float s = scale[shift];
        return constant(g, n->v[0] * s, n->v[1] * s, n->v[2] * s, n->scalar);
    }
    if (shift)
        return mov(g, t.a, scalar, shift, 0);
    return t.a;
}

/* shift * (t + u) */
static Arg sum(Graph *g, Term t, Term u, int scalar, uint32_t shift)
{
    if (!t.n) return term_value(g, u, scalar, shift);
    if (!u.n) return term_value(g, t, scalar, shift);
    if (t.n == 1 && u.n == 1) {
        if (is_const(g, t.a) && is_const(g, u.a)) {
            const Node *x = &g->node[t.a.node], *y = &g->node[u.a.node];
            static const float scale[4] = { 1.0f, 2.0f, 4.0f, 0.5f };
            float s = scale[shift];
            return constant(g, (x->v[0] + y->v[0]) * s, (x->v[1] + y->v[1]) * s,
                            (x->v[2] + y->v[2]) * s, x->scalar && y->scalar);
        }
        return op(g, OP_ADD, scalar, shift, 0, 2, t.a, u.a, NOTHING);
    }
    if (t.n == 1) return op(g, OP_MAD, scalar, shift, 0, 3, u.a, u.b, t.a);
    if (u.n == 1) return op(g, OP_MAD, scalar, shift, 0, 3, t.a, t.b, u.a);
    {
        /* x * y + (1 - x) * z */
        Arg p[2], q[2];
        uint32_t i, j;
        p[0] = t.a; p[1] = t.b; q[0] = u.a; q[1] = u.b;
        for (i = 0; i < 2; i++)
            for (j = 0; j < 2; j++)
                if (complements(g, p[i], q[j]) && arg_lo(g, p[i]) >= 0.0f) {
                    if (p[i].mod == MOD_COMP)
                        return op(g, OP_LRP, scalar, shift, 0, 3, q[j], q[!j], p[!i]);
                    return op(g, OP_LRP, scalar, shift, 0, 3, p[i], p[!i], q[!j]);
                }
    }
    return op(g, OP_MAD, scalar, shift, 0, 3, u.a, u.b,
              op(g, OP_MUL, scalar, 0, 0, 2, t.a, t.b, NOTHING));
}

/* ---- the stages -------------------------------------------------------- */

static int shift_of(Graph *g, uint32_t map, uint32_t *shift, int *bias)
{
    *bias = 0;
    switch (map) {
    case 0x00: *shift = 0; return 1;
    case 0x08: *shift = 0; *bias = 1; return 1;
    case 0x10: *shift = 1; return 1;
    case 0x18: *shift = 1; *bias = 1; return 1;
    case 0x20: *shift = 2; return 1;
    case 0x30: *shift = 3; return 1;
    default:   *shift = 0; return 1;            /* the evaluator: as it is */
    }
    (void)g;
}

static Arg scaled_sum(Graph *g, Term t, Term u, int scalar, uint32_t shift, int bias)
{
    if (bias) {
        Arg v = sum(g, t, u, scalar, 0);
        return sum(g, one(v), one(constant(g, -0.5f, -0.5f, -0.5f, 1)), scalar, shift);
    }
    return sum(g, t, u, scalar, shift);
}

/* The value the mux looks at: alpha, in r0 (ps_1_x's cnd takes only r0.a). */
static Arg mux_input(Graph *g, Arg a)
{
    if (a.mod != MOD_NONE || a.blue || g->node[a.node].kind != K_OP)
        return op(g, OP_MOV, 1, 0, 0, 1, a, NOTHING, NOTHING);
    return a;
}

typedef struct { Arg ab, cd, sum; } Results;

/* The dot product of two constants, scaled before anything limits it. */
static Term const_dot(Graph *g, Arg a, Arg b, uint32_t shift)
{
    static const float scale[4] = { 1.0f, 2.0f, 4.0f, 0.5f };
    const float *x = g->node[a.node].v, *y = g->node[b.node].v;
    float d = (x[0] * y[0] + x[1] * y[1] + x[2] * y[2]) * scale[shift];
    return one(constant(g, d, d, d, 1));
}

static int portion(Graph *g, const Reg *rf, uint32_t icw, uint32_t ocw, int alpha, int msb,
                   Results *r)
{
    uint32_t fl = ocw >> 12, shift;
    int bias, dab = !alpha && (fl & 2), dcd = !alpha && (fl & 1), want_sum = (ocw & 0xF00) != 0;
    Term ab = { 0 }, cd = { 0 }, none = { 0 };
    Arg A, B, C, D;

    r->ab = r->cd = r->sum = NOTHING;
    if (!(ocw & 0xFFF))
        return 1;
    shift_of(g, fl & 0x38, &shift, &bias);
    A = input(g, rf, icw >> 24, alpha); B = input(g, rf, icw >> 16, alpha);
    C = input(g, rf, icw >> 8, alpha);  D = input(g, rf, icw, alpha);
    if (dab && (ocw & 0xFF0)) {
        if (is_value(g, A, 0.0f) || is_value(g, B, 0.0f)) ab = none;
        else if (is_const(g, A) && is_const(g, B))
            ab = const_dot(g, A, B, want_sum || bias ? 0 : shift);
        else
            ab = one(op(g, OP_DP3, 0, want_sum || bias ? 0 : shift, 0, 2, A, B, NOTHING));
    } else {
        ab = product(g, A, B, alpha);
    }
    if (dcd && (ocw & 0xF0F)) {
        if (is_value(g, C, 0.0f) || is_value(g, D, 0.0f)) cd = none;
        else if (is_const(g, C) && is_const(g, D))
            cd = const_dot(g, C, D, want_sum || bias ? 0 : shift);
        else
            cd = one(op(g, OP_DP3, 0, want_sum || bias ? 0 : shift, 0, 2, C, D, NOTHING));
    } else {
        cd = product(g, C, D, alpha);
    }
    if ((ocw >> 4) & 0xF) {
        int done = dab && !want_sum && !bias && ab.n;
        r->ab = done ? ab.a : scaled_sum(g, ab, none, alpha, shift, bias);
    }
    if (ocw & 0xF) {
        int done = dcd && !want_sum && !bias && cd.n;
        r->cd = done ? cd.a : scaled_sum(g, cd, none, alpha, shift, bias);
    }
    if (want_sum) {
        if (fl & 4) {
            Arg m = rf[R_R0].a, x = scaled_sum(g, ab, none, alpha, shift, bias);
            Arg y = scaled_sum(g, cd, none, alpha, shift, bias);
            if (same(x, y)) {
                r->sum = x;
            } else if (is_const(g, m)) {
                if (!msb) return 0;
                r->sum = g->node[m.node].v[0] >= 0.5f ? y : x;
            } else {
                if (!msb) return 0;             /* ps_1_x compares with 0.5 only */
                r->sum = op(g, OP_CND, alpha, 0, 0, 3, mux_input(g, m), y, x);
            }
        } else {
            r->sum = scaled_sum(g, ab, cd, alpha, shift, bias);
        }
    }
    return 1;
}

static Arg blue_of(Graph *g, Arg a)
{
    const Node *n = &g->node[a.node];
    if (n->scalar)
        return a;
    if (n->kind == K_CONST)
        return constant(g, n->v[2], 0, 0, 1);
    a.blue = 1;
    return a;
}

static void write_rgb(Reg *rf, uint32_t r, Arg v)
{
    if (r) rf[r].rgb = v;
}

static void write_a(Reg *rf, uint32_t r, Arg v)
{
    if (r) rf[r].a = v;
}

static int stage(Graph *g, const Nv2aCombiner *rc, uint32_t s, Reg *rf)
{
    uint32_t flags = rc->control >> 8, ocw = rc->color_ocw[s], aocw = rc->alpha_ocw[s];
    uint32_t c0 = rc->factor0[(flags & 0x010) ? s : 0], c1 = rc->factor1[(flags & 0x100) ? s : 0];
    uint32_t fl = ocw >> 12;
    float f[4];
    Results x, y;

    nv2a_rc_unpack(c0, f);
    rf[1].rgb = constant(g, f[0], f[1], f[2], 0); rf[1].a = constant(g, f[3], 0, 0, 1);
    nv2a_rc_unpack(c1, f);
    rf[2].rgb = constant(g, f[0], f[1], f[2], 0); rf[2].a = constant(g, f[3], 0, 0, 1);
    if (!portion(g, rf, rc->color_icw[s], ocw, 0, flags & 1, &x)
        || !portion(g, rf, rc->alpha_icw[s], aocw, 1, flags & 1, &y)) {
        g->fail = "a mux on the lowest bit";
        return 0;
    }
    write_rgb(rf, (ocw >> 4) & 0xF, x.ab);
    if (fl & 0x80) write_a(rf, (ocw >> 4) & 0xF, blue_of(g, x.ab));
    write_rgb(rf, ocw & 0xF, x.cd);
    if (fl & 0x40) write_a(rf, ocw & 0xF, blue_of(g, x.cd));
    write_rgb(rf, (ocw >> 8) & 0xF, x.sum);
    write_a(rf, (aocw >> 4) & 0xF, y.ab);
    write_a(rf, aocw & 0xF, y.cd);
    write_a(rf, (aocw >> 8) & 0xF, y.sum);
    return !g->fail;
}

static int is_fog(const Graph *g, Arg a, int scalar)
{
    const Node *n = &g->node[a.node];
    return n->kind == K_LEAF && n->reg == R_FOG && n->scalar == (uint8_t)scalar;
}

static int add_term(Arg *list, uint32_t *n, const Graph *g, Arg a)
{
    if (is_value(g, a, 0.0f))
        return 1;
    if (*n >= 4)
        return 0;
    list[(*n)++] = a;
    return 1;
}

/* D + A * B + (1 - A) * C, alpha from G. */
static int final_combiner(Graph *g, const Nv2aCombiner *rc, Reg *rf)
{
    uint32_t f0 = rc->final0, f1 = rc->final1, ff = f1 & 0xFF, k;
    const Arg zero = constant(g, 0, 0, 0, 1);
    Arg A, B, C, D, E = zero, F = zero, V = zero, R = zero, result;
    int sum_c = 0, sum_d = 0, ef_c = 0, ef_d = 0, reads_sum = 0, reads_ef = 0;
    float f[4];

    nv2a_rc_unpack(rc->final_c0, f);
    rf[1].rgb = constant(g, f[0], f[1], f[2], 0); rf[1].a = constant(g, f[3], 0, 0, 1);
    nv2a_rc_unpack(rc->final_c1, f);
    rf[2].rgb = constant(g, f[0], f[1], f[2], 0); rf[2].a = constant(g, f[3], 0, 0, 1);
    for (k = 0; k < 32; k += 8) {
        if (((f0 >> k) & 0xF) == 14) reads_sum = 1;
        if (((f0 >> k) & 0xF) == 15) reads_ef = 1;
    }
    if (((f1 >> 8) & 0xF) == 14) reads_sum = 1;
    if (((f1 >> 8) & 0xF) == 15) reads_ef = 1;
    rf[14].a = rf[15].a = zero;
    if (reads_sum) {
        V = (ff & 0x40) ? mapped(g, rf[R_V1].rgb, 1, 0) : rf[R_V1].rgb;
        R = (ff & 0x20) ? mapped(g, rf[R_R0].rgb, 1, 0) : rf[R_R0].rgb;
        rf[14].rgb = zero;
    }
    if (reads_ef) {
        E = input(g, rf, f1 >> 24, 0);
        F = input(g, rf, f1 >> 16, 0);
        rf[15].rgb = zero;
    }
    /* The specials as terms of their own where they stand alone (C or D,
     * unmapped), so that no instruction adds what a pass can. */
    sum_c = (f0 >> 8 & 0xFF) == 0x0E; sum_d = (f0 & 0xFF) == 0x0E;
    ef_c = (f0 >> 8 & 0xFF) == 0x0F;  ef_d = (f0 & 0xFF) == 0x0F;
    if (reads_sum)
        rf[14].rgb = sum(g, one(V), one(R), 0, 0);
    if (reads_ef && !(is_fog(g, E, 1) || is_fog(g, F, 1)))
        rf[15].rgb = term_value(g, product(g, E, F, 0), 0, 0);
    A = input(g, rf, f0 >> 24, 0);
    B = input(g, rf, f0 >> 16, 0);
    C = input(g, rf, f0 >> 8, 0);
    D = input(g, rf, f0, 0);
    g->alpha = input(g, rf, f1 >> 8, 1);

    if (is_fog(g, A, 1) && (A.mod == MOD_NONE || A.mod == MOD_COMP)) {
        /* fog.a * x + (1 - fog.a) * y, one of them the fog colour */
        int res_is_c = is_fog(g, B, 0) && B.mod == MOD_NONE;
        if (!res_is_c && !(is_fog(g, C, 0) && C.mod == MOD_NONE)) {
            g->fail = "the fog factor mixes other than with the fog colour";
            return 0;
        }
        result = res_is_c ? C : B;
        /* the result's weight is (1 - A) when it is C */
        g->fog_mixed = 1;
        g->fog_inverse = res_is_c == (A.mod == MOD_NONE);
        if (res_is_c && sum_c) {
            /* as they are: one can be negative and take from the other */
            add_term(g->in, &g->nin, g, V);
            add_term(g->in, &g->nin, g, R);
        } else if (res_is_c && ef_c) {
            add_term(g->in, &g->nin, g, rf[15].rgb);
        } else {
            add_term(g->in, &g->nin, g, result);
        }
        if (ef_d && (is_fog(g, E, 1) || is_fog(g, F, 1))) {
            /* E * F carries the result's weight itself: it belongs inside */
            Arg w = is_fog(g, E, 1) ? E : F, x = is_fog(g, E, 1) ? F : E;
            if ((w.mod == MOD_COMP) != g->fog_inverse || (w.mod != MOD_COMP && w.mod != MOD_NONE)) {
                g->fail = "the fog factor in E * F";
                return 0;
            }
            add_term(g->in, &g->nin, g, x);
        } else if (sum_d) {
            add_term(g->out, &g->nout, g, V);
            add_term(g->out, &g->nout, g, R);
        } else {
            add_term(g->out, &g->nout, g, D);
        }
    } else {
        Term t = product(g, A, B, 0), u = product(g, mapped(g, A, 1, 0), C, 0);
        if (reads_ef && (is_fog(g, E, 1) || is_fog(g, F, 1))) {
            g->fail = "the fog factor in E * F";
            return 0;
        }
        result = sum(g, t, u, 0, 0);
        add_term(g->out, &g->nout, g, result);
        if (sum_d && (!g->nout || (arg_lo(g, V) >= 0.0f && arg_lo(g, R) >= 0.0f))) {
            /* beside something else only what cannot take from it */
            add_term(g->out, &g->nout, g, V);
            add_term(g->out, &g->nout, g, R);
        } else {
            add_term(g->out, &g->nout, g, D);
        }
    }
    return !g->fail;
}

/* A fog register left in the graph: nothing hands it to a ps_1_x shader. */
static int reads_fog(const Graph *g, Arg a, uint8_t *seen)
{
    const Node *n = &g->node[a.node];
    uint32_t i;
    if (seen[a.node])
        return 0;
    seen[a.node] = 1;
    if (n->kind == K_LEAF)
        return n->reg == R_FOG;
    for (i = 0; n->kind == K_OP && i < n->na; i++)
        if (reads_fog(g, n->a[i], seen))
            return 1;
    return 0;
}

static void join_paint(Graph *g, Arg *list, uint32_t *n);

static uint64_t mix(uint64_t h, uint32_t v)
{
    return (h ^ v) * 1099511628211ull;
}

int nv2a_ps11_build(const Nv2aCombiner *rc, uint32_t flags, uint32_t fog_color,
                    Nv2aPs11Graph *g)
{
    uint32_t i, k, s, stages = rc->control & 0xFF;
    uint8_t seen[NV2A_PS11_NODES];
    Reg rf[16];
    Arg zero;

    memset(g, 0, sizeof *g);
    g->n = 1;
    g->flags = flags;
    zero = constant(g, 0, 0, 0, 1);
    for (i = 0; i < 16; i++)
        rf[i].rgb = rf[i].a = zero;
    for (i = R_V0; i <= R_V1; i++) {
        rf[i].rgb = leaf(g, i, 0);
        rf[i].a = leaf(g, i, 1);
    }
    for (i = 0; i < 4; i++) {
        uint32_t mode = (rc->stage_program >> (5 * i)) & 0x1F;
        if (mode == 0 || mode == 5)
            continue;
        if (mode == 4)
            g->texcoords |= 1u << i;
        else
            g->textures |= 1u << i;
        rf[R_T0 + i].rgb = leaf(g, R_T0 + i, 0);
        rf[R_T0 + i].a = leaf(g, R_T0 + i, 1);
    }
    if (flags & NV2A_PS11_FOG) {
        rf[R_FOG].rgb = leaf(g, R_FOG, 0);
        rf[R_FOG].a = leaf(g, R_FOG, 1);
    } else {
        rf[R_FOG].rgb = constant(g, (float)(fog_color & 0xFF) / 255.0f,
                                 (float)((fog_color >> 8) & 0xFF) / 255.0f,
                                 (float)((fog_color >> 16) & 0xFF) / 255.0f, 0);
        rf[R_FOG].a = constant(g, 1, 0, 0, 1);
    }
    rf[R_R0].a = (rc->stage_program & 0x1F) ? rf[R_T0].a : constant(g, 1, 0, 0, 1);
    if (stages > 8)
        stages = 8;
    for (s = 0; s < stages; s++)
        if (!stage(g, rc, s, rf))
            return 0;
    if (rc->final0 || rc->final1) {
        if (!final_combiner(g, rc, rf))
            return 0;
    } else {
        add_term(g->out, &g->nout, g, mapped(g, rf[R_R0].rgb, 0, 0));
        g->alpha = mapped(g, rf[R_R0].a, 0, 1);
    }
    if (g->fail)
        return 0;
    join_paint(g, g->in, &g->nin);
    join_paint(g, g->out, &g->nout);
    memset(seen, 0, sizeof seen);
    for (i = 0; i < g->nin; i++)
        if (reads_fog(g, g->in[i], seen)) g->fail = "the fog register in the stages";
    for (i = 0; i < g->nout; i++)
        if (reads_fog(g, g->out[i], seen)) g->fail = "the fog register in the stages";
    if (flags & (NV2A_PS11_ALPHA | NV2A_PS11_ALPHA_ADD))
        if (reads_fog(g, g->alpha, seen)) g->fail = "the fog register in alpha";
    if (g->fail)
        return 0;

    g->hash = mix(mix(14695981039346656037ull, flags), g->textures | g->texcoords << 4 | (uint32_t)g->fog_inverse << 8
                                               | (uint32_t)g->fog_mixed << 9);
#define HASH_ARG(x) (g->hash = mix(g->hash, (uint32_t)(x).node | (uint32_t)(x).blue << 8 | (uint32_t)(x).mod << 16))
    for (i = 1; i < g->n; i++) {
        const Node *n = &g->node[i];
        g->hash = mix(g->hash, n->kind | (uint32_t)n->scalar << 4 | (uint32_t)n->op << 8
                               | (uint32_t)n->shift << 16 | (uint32_t)n->sat << 20
                               | (uint32_t)n->reg << 24);
        g->hash = mix(g->hash, n->neg | (uint32_t)n->inv_of << 8
                               | (uint32_t)(n->kind == K_CONST && n->v[0] == 0 && n->v[1] == 0
                                            && n->v[2] == 0) << 16);
        for (k = 0; k < n->na; k++)
            HASH_ARG(n->a[k]);
    }
    for (i = 0; i < g->nin; i++) HASH_ARG(g->in[i]);
    g->hash = mix(g->hash, 0x5555u);
    for (i = 0; i < g->nout; i++) HASH_ARG(g->out[i]);
    HASH_ARG(g->alpha);
    return 1;
}

/* ---- from the graph to one shader --------------------------------------- */

typedef struct { Arg a, b; uint32_t n; uint32_t depth; int fogged; } Product;

#define MAX_TERMS 12
#define SLOTS 8

/* Which nodes the roots reach, and how often each is read. */
static void count_uses(const Graph *g, const Arg *root, uint32_t nroot, uint8_t *uses)
{
    uint32_t i, k;
    memset(uses, 0, NV2A_PS11_NODES);
    for (i = 0; i < nroot; i++)
        if (uses[root[i].node] < 255) uses[root[i].node]++;
    for (i = g->n; i-- > 1; )
        if (uses[i] && g->node[i].kind == K_OP)
            for (k = 0; k < g->node[i].na; k++)
                if (uses[g->node[i].a[k].node] < 255) uses[g->node[i].a[k].node]++;
}

static uint32_t depth_of(const Graph *g, uint32_t node)
{
    uint8_t d[NV2A_PS11_NODES];
    uint32_t i, k;
    for (i = 0; i <= node; i++) {
        d[i] = 0;
        if (i && g->node[i].kind == K_OP) {
            for (k = 0; k < g->node[i].na; k++)
                if (d[g->node[i].a[k].node] >= d[i]) d[i] = d[g->node[i].a[k].node];
            d[i]++;
        }
    }
    return d[node];
}

static int put_product(const Graph *g, Product *t, uint32_t *n, Arg a, Arg b, uint32_t count, int fogged)
{
    if (*n >= MAX_TERMS)
        return 0;
    t[*n].a = a; t[*n].b = b; t[*n].n = count; t[*n].fogged = fogged;
    t[*n].depth = depth_of(g, a.node);
    if (count == 2 && depth_of(g, b.node) > t[*n].depth)
        t[*n].depth = depth_of(g, b.node);
    (*n)++;
    return 1;
}

/* The products a value is the sum of, as far as nobody else reads the parts.
 * lrp: also the two halves of a mix. alone: nothing is added to the value, so
 * that the target's own limits do for its _sat; elsewhere that has to stay. */
static int flatten(const Graph *g, const uint8_t *uses, Arg a, Product *t, uint32_t *n, int fogged,
                   int lrp, int alone)
{
    const Node *x = &g->node[a.node];
    float lo = -1.0f, hi = 1.0f;
    if (x->kind == K_OP && x->op == OP_MOV)
        range(g, x->a[0], &lo, &hi);
    if (a.mod == MOD_NONE && !a.blue && x->kind == K_OP && !x->scalar && uses[a.node] == 1
        && !x->shift && (!x->sat || alone || lo >= 0.0f)) {
        if (x->op == OP_MUL)
            return put_product(g, t, n, x->a[0], x->a[1], 2, fogged);
        if (x->op == OP_MAD)
            return flatten(g, uses, x->a[2], t, n, fogged, lrp, 0)
                   && put_product(g, t, n, x->a[0], x->a[1], 2, fogged);
        if (x->op == OP_ADD)
            return flatten(g, uses, x->a[0], t, n, fogged, lrp, 0)
                   && flatten(g, uses, x->a[1], t, n, fogged, lrp, 0);
        if (x->op == OP_LRP && lrp && x->a[0].mod == MOD_NONE) {
            Arg c = x->a[0];
            if (g->node[c.node].kind == K_CONST) {
                if (!g->node[c.node].inv_of)
                    return put_product(g, t, n, a, NOTHING, 1, fogged);
                c.node = g->node[c.node].inv_of;
            } else {
                c.mod = MOD_COMP;
            }
            return put_product(g, t, n, x->a[0], x->a[1], 2, fogged)
                   && put_product(g, t, n, c, x->a[2], 2, fogged);
        }
        if (x->op == OP_MOV)
            return flatten(g, uses, x->a[0], t, n, fogged, lrp, 0);
    }
    return put_product(g, t, n, a, NOTHING, 1, fogged);
}

/* z * y - x * y + x * (c * y) as (z + x * (c - 1)) * y: a texture z whose own
 * colour shows outside the mask x and is painted c under it, all lit by y. As
 * three products they fit no shader together with what else a car's paint has;
 * drawn in parts, -y and the paint end below zero, and the next part adds the
 * texture alone: white cars. Made when the graph is, since c - 1 is a constant
 * of its own, which each paint has to have its value for. */
static void join_paint(Graph *g, Arg *list, uint32_t *n)
{
    uint8_t uses[NV2A_PS11_NODES];
    Arg root[9];
    Product t[MAX_TERMS];
    uint32_t i, j, k, m, nroot = 0, nt = 0;

    if (g->n + MAX_TERMS + 3 > NV2A_PS11_NODES)
        return;
    for (i = 0; i < g->nin; i++) root[nroot++] = g->in[i];
    for (i = 0; i < g->nout; i++) root[nroot++] = g->out[i];
    root[nroot++] = g->alpha;
    count_uses(g, root, nroot, uses);
    for (i = 0; i < *n; i++)
        if (!flatten(g, uses, list[i], t, &nt, 0, 0, 0))
            return;
    for (j = 0; j < nt; j++)                    /* x * -y */
        for (m = 0; m < 2 && t[j].n == 2; m++) {
            const Arg x = m ? t[j].b : t[j].a, ny = m ? t[j].a : t[j].b;
            Arg y = ny, c = NOTHING, z = NOTHING, acc;
            uint32_t paint = MAX_TERMS, own = MAX_TERMS;
            if (ny.mod != MOD_NEG || ny.blue)
                continue;
            y.mod = MOD_NONE;
            for (i = 0; i < nt; i++)
                for (k = 0; k < 2 && i != j && t[i].n == 2; k++) {
                    const Arg p = k ? t[i].b : t[i].a, q = k ? t[i].a : t[i].b;
                    const Node *o = &g->node[q.node];
                    if (same(p, y)) {
                        own = i;
                        z = q;
                    } else if (same(p, x) && q.mod == MOD_NONE && !q.blue && o->kind == K_OP
                               && o->op == OP_MUL && !o->shift) {
                        const int at = is_const(g, o->a[0]) ? 0 : 1;
                        if (is_const(g, o->a[at]) && !g->node[o->a[at].node].neg
                            && same(o->a[!at], y)) {
                            paint = i;
                            c = o->a[at];
                        }
                    }
                }
            if (paint == MAX_TERMS || own == MAX_TERMS)
                continue;
            {
                const Node *v = &g->node[c.node];
                c = constant(g, v->v[0] - 1.0f, v->v[1] - 1.0f, v->v[2] - 1.0f, v->scalar);
            }
            acc = op(g, OP_MAD, 0, 0, 0, 3, x, c, z);
            acc = op(g, OP_MUL, 0, 0, 0, 2, acc, y, NOTHING);
            for (i = 0; i < nt; i++) {
                if (i == j || i == paint || i == own)
                    continue;
                acc = t[i].n == 2 ? op(g, OP_MAD, 0, 0, 0, 3, t[i].a, t[i].b, acc)
                                  : op(g, OP_ADD, 0, 0, 0, 2, acc, t[i].a, NOTHING);
            }
            list[0] = acc;
            *n = 1;
            return;
        }
}

/* The sum of the products in `set`, as a chain of multiply-adds with the
 * operands that take longest last (or first); `shift` on the whole. */
static Arg chain(Graph *g, const Product *t, uint32_t n, uint32_t set, uint32_t shift, int backwards)
{
    uint32_t order[MAX_TERMS], m = 0, i, j;
    Arg acc = NOTHING;
    int pass;

    for (pass = 0; pass < 2; pass++)            /* one single value first: a MAD takes it */
        for (i = 0; i < n; i++) {
            if (!(set & (1u << i)) || (t[i].n == 1) != (pass == 0))
                continue;
            if (pass == 0 && m >= 1) continue;
            order[m++] = i;
        }
    for (i = 0; i < n; i++) {                   /* the other single values */
        for (j = 0; j < m && order[j] != i; j++)
            ;
        if ((set & (1u << i)) && j == m)
            order[m++] = i;
    }
    j = m && t[order[0]].n == 1 ? 1 : 0;
    for (i = j; i < m; i++) {
        uint32_t k = i, v = order[i];
        while (k > j && (backwards ? t[order[k - 1]].depth < t[v].depth
                                   : t[order[k - 1]].depth > t[v].depth)) {
            order[k] = order[k - 1];
            k--;
        }
        order[k] = v;
    }
    if (!m)
        return op(g, OP_MOV, 0, 0, 0, 1, of(1), NOTHING, NOTHING);
    for (i = 0; i < m; i++) {
        const Product *p = &t[order[i]];
        uint32_t sh = i + 1 == m ? shift : 0;
        if (!i) {
            if (p->n == 2)
                acc = op(g, OP_MUL, 0, sh, 0, 2, p->a, p->b, NOTHING);
            else if (m == 1 && (sh || p->a.mod || g->node[p->a.node].kind != K_OP
                                || g->node[p->a.node].scalar))
                acc = mov(g, p->a, 0, sh, 0);
            else
                acc = p->a;
        } else if (p->n == 2) {
            acc = op(g, OP_MAD, 0, sh, 0, 3, p->a, p->b, acc);
        } else {
            acc = op(g, OP_ADD, 0, sh, 0, 2, acc, p->a, NOTHING);
        }
    }
    return acc;
}

static int plain_mul(const Graph *g, const uint8_t *uses, Arg a)
{
    const Node *n = &g->node[a.node];
    return a.mod == MOD_NONE && !a.blue && n->kind == K_OP && n->op == OP_MUL && !n->shift
           && uses[a.node] == 1;
}

/* A copy of the graph with what the roots need, cheaper where an operation
 * read once can do two things. factor: x * s + x * t with scalars s and t as
 * x * (s + t), which moves an RGB operation to alpha. */
static int optimise(const Graph *g, Arg *root, uint32_t nroot, int factor, Graph *w)
{
    static uint8_t uses[NV2A_PS11_NODES];
    uint8_t to[NV2A_PS11_NODES];
    uint32_t i, k;

    count_uses(g, root, nroot, uses);
    w->n = 1;
    w->fail = NULL;
    w->flags = g->flags;
    to[0] = 0;
    for (i = 1; i < g->n; i++) {
        Node n = g->node[i];
        Arg r;
        to[i] = 0;
        if (!uses[i])
            continue;
        if (n.kind != K_OP) {
            w->node[w->n] = n;
            to[i] = (uint8_t)w->n++;
            continue;
        }
        if (n.op == OP_MOV && n.a[0].mod == MOD_NONE && !n.a[0].blue) {
            const Node *s = &g->node[n.a[0].node];
            if (s->kind == K_OP && uses[n.a[0].node] == 1 && s->scalar == n.scalar
                && (!n.shift || (!s->shift && !s->sat && s->hi <= 1.0f && s->lo >= -1.0f))) {
                uint32_t shift = n.shift | s->shift, sat = n.sat | s->sat;
                n = *s;
                n.shift = (uint8_t)shift; n.sat = (uint8_t)sat;
            }
        }
        if (n.op == OP_ADD) {
            for (k = 0; k < 2; k++)
                if (plain_mul(g, uses, n.a[k])) {
                    const Node *s = &g->node[n.a[k].node];
                    n.a[2] = n.a[!k];
                    n.a[0] = s->a[0]; n.a[1] = s->a[1];
                    n.op = OP_MAD; n.na = 3;
                    break;
                }
        }
        if (factor && n.op == OP_MAD && !n.scalar && n.shift < 2 && plain_mul(g, uses, n.a[2])) {
            const Node *s = &g->node[n.a[2].node];
            uint32_t p, q;
            for (p = 0; p < 2; p++)
                for (q = 0; q < 2 && n.op == OP_MAD; q++)
                    if (same(n.a[p], s->a[q]) && g->node[n.a[!p].node].scalar
                        && g->node[s->a[!q].node].scalar && arg_lo(g, n.a[!p]) >= 0.0f
                        && arg_lo(g, s->a[!q]) >= 0.0f) {
                        Arg x = n.a[p], y = n.a[!p], z = s->a[!q];
                        uint32_t code = OP_ADD, na = 2;
                        Arg c0 = y, c1 = z, c2 = NOTHING;
                        if (plain_mul(g, uses, y)) {
                            c0 = g->node[y.node].a[0]; c1 = g->node[y.node].a[1]; c2 = z;
                            code = OP_MAD; na = 3;
                        } else if (plain_mul(g, uses, z)) {
                            c0 = g->node[z.node].a[0]; c1 = g->node[z.node].a[1]; c2 = y;
                            code = OP_MAD; na = 3;
                        }
                        c0.node = to[c0.node]; c1.node = to[c1.node]; c2.node = to[c2.node];
                        r = op(w, code, 1, 3, 0, na, c0, c1, c2);
                        x.node = to[x.node];
                        n.op = OP_MUL; n.na = 2; n.shift = (uint8_t)(n.shift + 1);
                        r = op(w, OP_MUL, 0, n.shift, n.sat, 2, x, r, NOTHING);
                        to[i] = r.node;
                    }
            if (to[i])
                continue;
        }
        for (k = 0; k < n.na; k++)
            n.a[k].node = to[n.a[k].node];
        /* only an alpha instruction reads the .b of a register */
        for (k = 0; k < n.na && !n.scalar; k++) {
            Arg src = n.a[k];
            if (!src.blue)
                continue;
            n.a[k].blue = 0;
            if (!w->node[src.node].gray) {
                src.mod = MOD_NONE;
                r = op(w, OP_MOV, 1, 0, 0, 1, src, NOTHING, NOTHING);
                n.a[k].node = r.node;
            }
        }
        /* An instruction reads one colour register, and two texture registers
         * before ps_1_2: a copy for what is beyond that. */
        {
            uint32_t reg_v = 0, reg_t = 0, nt = 0, tmax = (g->flags & NV2A_PS11_1_3) ? 3 : 2;
            for (k = 0; k < n.na; k++) {
                const Node *s = &w->node[n.a[k].node];
                if (s->kind != K_LEAF)
                    continue;
                if (s->reg >= R_T0) {
                    if (reg_t & (1u << (s->reg - R_T0))) continue;
                    if (nt++ < tmax) { reg_t |= 1u << (s->reg - R_T0); continue; }
                } else {
                    if (!reg_v || reg_v == s->reg) { reg_v = s->reg; continue; }
                }
                r = op(w, OP_MOV, s->scalar, 0, 0, 1, of(n.a[k].node), NOTHING, NOTHING);
                if (!n.a[k].blue)
                    n.a[k].node = r.node;
            }
        }
        r = op(w, n.op, n.scalar, n.shift, n.sat, n.na, n.a[0], n.a[1], n.a[2]);
        to[i] = r.node;
        if (w->fail)
            return 0;
    }
    for (i = 0; i < nroot; i++)
        root[i].node = to[root[i].node];
    return !w->fail;
}

typedef struct { uint8_t type, num; } Loc;
enum { RT_TEMP = 0, RT_INPUT = 1, RT_CONST = 2, RT_TEXTURE = 3 };

/* An instruction pair: ops as indices into Sched.op + 1, 0 none. */
typedef struct { uint8_t rgb, a, drgb, da; Loc srgb[3], sa[3]; } Pair;

typedef struct {
    const Graph *g;
    uint8_t op[32];                     /* nodes */
    uint32_t nop, all;
    uint32_t reads[32];                 /* bit k: op i reads what op k makes */
    uint32_t readers[NV2A_PS11_NODES];  /* ops that read a node */
    uint8_t height[32];
    uint8_t root, aroot;                /* nodes that end in r0.rgb and r0.a */
    uint8_t cond[32];                   /* op i has to write r0.a */
    uint32_t tmax, slots, budget;
    Pair pair[SLOTS];
    uint64_t seen[4096];
} Sched;

typedef struct { uint8_t rgb[6], a[6]; } Regs;  /* r0, r1, t0-t3: the node each half holds */

static int locate(const Sched *s, const Regs *r, Arg a, Loc *l)
{
    const Node *n = &s->g->node[a.node];
    uint32_t i;
    if (n->kind == K_CONST) {
        l->type = RT_CONST; l->num = a.node;
        return 1;
    }
    if (n->kind == K_LEAF && n->reg < R_T0) {
        l->type = RT_INPUT; l->num = (uint8_t)(n->reg - R_V0);
        return 1;
    }
    for (i = 0; i < 6; i++)
        if ((n->scalar ? r->a[i] : r->rgb[i]) == a.node) {
            l->type = i < 2 ? RT_TEMP : RT_TEXTURE;
            l->num = (uint8_t)(i < 2 ? i : i - 2);
            return 1;
        }
    return 0;
}

/* The sources of an op, within the read ports of an instruction. */
static int sources(const Sched *s, const Regs *r, uint32_t k, Loc l[3])
{
    const Node *n = &s->g->node[s->op[k]];
    uint32_t i, j, count[4] = { 0, 0, 0, 0 };
    for (i = 0; i < n->na; i++) {
        if (!locate(s, r, n->a[i], &l[i]))
            return 0;
        for (j = 0; j < i; j++)
            if (l[j].type == l[i].type && l[j].num == l[i].num)
                break;
        if (j == i)
            count[l[i].type]++;
    }
    return count[RT_TEMP] <= 2 && count[RT_INPUT] <= 1 && count[RT_CONST] <= 2
           && count[RT_TEXTURE] <= s->tmax;
}

/* A pair reads at most three registers of one kind. */
static int together(const Sched *s, uint32_t kx, uint32_t ky, const Loc *lx, const Loc *ly)
{
    uint32_t nx = s->g->node[s->op[kx]].na, n = nx + s->g->node[s->op[ky]].na, i, j;
    uint32_t count[4] = { 0, 0, 0, 0 };
    for (i = 0; i < n; i++) {
        const Loc *a = i < nx ? &lx[i] : &ly[i - nx];
        for (j = 0; j < i; j++) {
            const Loc *b = j < nx ? &lx[j] : &ly[j - nx];
            if (b->type == a->type && b->num == a->num)
                break;
        }
        if (j == i && ++count[a->type] > 3)
            return 0;
    }
    return 1;
}

static int needed(const Sched *s, uint32_t node, uint32_t done)
{
    return node && (node == s->root || node == s->aroot || (s->readers[node] & ~done));
}

/* Registers for a result: r0 where it has to be, else what is free. */
static uint32_t choices(const Sched *s, const uint8_t *half, uint32_t node, int must0, uint32_t done,
                        uint8_t out[4])
{
    uint32_t n = 0, i, t = 0;
    if (!needed(s, half[0], done) || half[0] == node) {
        if (must0) {
            out[0] = 0;
            return 1;
        }
    } else if (must0) {
        return 0;
    }
    for (i = 6; i-- > 0; ) {
        if (needed(s, half[i], done))
            continue;
        if (i >= 2 && t++ >= 2)
            continue;
        out[n++] = (uint8_t)i;
    }
    return n;
}

static int place(Sched *s, uint32_t slot, uint32_t done, const Regs *r)
{
    uint32_t left = s->slots - slot, i, j, x, y, nrgb = 0, na = 0, rgb[17], al[17];

    if (done == s->all)
        return r->rgb[0] == s->root && (!s->aroot || r->a[0] == s->aroot) ? (int)slot : -1;
    if (!left || !s->budget)
        return -1;
    s->budget--;
    {
        uint32_t cr = 0, ca = 0;
        for (i = 0; i < s->nop; i++) {
            if (done & (1u << i))
                continue;
            if (s->height[i] > left)
                return -1;
            if (s->g->node[s->op[i]].scalar) ca++; else cr++;
            if ((s->reads[i] & ~done) == 0) {
                if (s->g->node[s->op[i]].scalar) al[na++] = i; else rgb[nrgb++] = i;
            }
        }
        if (cr > left || ca > left + 1)
            return -1;
    }
    {
        uint64_t h = 14695981039346656037ull;
        const uint8_t *b = (const uint8_t *)r;
        uint32_t k;
        h = (h ^ done) * 1099511628211ull;
        h = (h ^ slot) * 1099511628211ull;
        for (i = 0; i < sizeof *r; i++)
            h = (h ^ (needed(s, b[i], done) ? b[i] : 0u)) * 1099511628211ull;
        k = (uint32_t)(h >> 40) & 4095u;
        if (s->seen[k] == h)
            return -1;
        s->seen[k] = h;
    }
    for (i = 1; i < nrgb; i++)                  /* the longest way to go first */
        for (j = i; j && s->height[rgb[j]] > s->height[rgb[j - 1]]; j--) {
            uint32_t t = rgb[j]; rgb[j] = rgb[j - 1]; rgb[j - 1] = t;
        }
    for (i = 1; i < na; i++)
        for (j = i; j && s->height[al[j]] > s->height[al[j - 1]]; j--) {
            uint32_t t = al[j]; al[j] = al[j - 1]; al[j - 1] = t;
        }
    for (x = 0; x <= nrgb; x++)
        for (y = 0; y <= na; y++) {
            uint32_t kx = x < nrgb ? rgb[x] : 32, ky = y < na ? al[y] : 32, gx = 32, d, cx, cy, p, q;
            uint8_t ox[6], oy[6];
            Pair *u = &s->pair[slot];
            if (kx == 32 && ky == 32)
                continue;
            memset(u, 0, sizeof *u);
            if (kx != 32 && !sources(s, r, kx, u->srgb)) continue;
            if (ky != 32 && !sources(s, r, ky, u->sa)) continue;
            if (kx != 32 && ky != 32 && !together(s, kx, ky, u->srgb, u->sa)) continue;
            d = done | (kx != 32 ? 1u << kx : 0u) | (ky != 32 ? 1u << ky : 0u);
            if (kx != 32 && ky == 32 && s->g->node[s->op[kx]].gray) {
                /* a dot product also into alpha, where a copy of it is wanted */
                for (i = 0; i < s->nop; i++) {
                    const Node *m = &s->g->node[s->op[i]];
                    if (!(done & (1u << i)) && m->op == OP_MOV && m->a[0].node == s->op[kx]
                        && m->a[0].blue && !m->a[0].mod && !m->shift && !m->sat)
                        gx = i;
                }
                if (gx != 32)
                    d |= 1u << gx;
            }
again:
            cx = kx != 32 ? choices(s, r->rgb, s->op[kx], s->op[kx] == s->root, d, ox) : 1;
            cy = ky != 32 ? choices(s, r->a, s->op[ky], s->op[ky] == s->aroot || s->cond[ky], d, oy)
               : gx != 32 ? choices(s, r->a, s->op[gx], s->op[gx] == s->aroot || s->cond[gx], d, oy) : 1;
            for (p = 0; p < cx; p++)
                for (q = 0; q < cy; q++) {
                    Regs n = *r;
                    int res;
                    if (gx != 32 && ox[p] != oy[q])
                        continue;
                    if (kx != 32) n.rgb[ox[p]] = s->op[kx];
                    if (ky != 32) n.a[oy[q]] = s->op[ky];
                    if (gx != 32) n.a[oy[q]] = s->op[gx];
                    res = place(s, slot + 1, d, &n);
                    if (res >= 0) {
                        u = &s->pair[slot];
                        memset(u, 0, sizeof *u);
                        if (kx != 32) {
                            u->rgb = (uint8_t)(kx + 1); u->drgb = ox[p];
                            sources(s, r, kx, u->srgb);
                        }
                        if (ky != 32) {
                            u->a = (uint8_t)(ky + 1); u->da = oy[q];
                            sources(s, r, ky, u->sa);
                        }
                        if (gx != 32)
                            u->a = 0xFF;
                        return res;
                    }
                }
            if (gx != 32) {                     /* and without that */
                d &= ~(1u << gx);
                gx = 32;
                goto again;
            }
        }
    return -1;
}

static uint32_t regtype(uint32_t t)
{
    return ((t << 28) & 0x70000000u) | ((t << 8) & 0x00001800u);
}

typedef struct { Nv2aPs11Pass *p; const uint8_t *from; } Out;

static void put(Out *o, uint32_t t)
{
    if (o->p->ntok < NV2A_PS11_MAX_TOKENS)
        o->p->tok[o->p->ntok++] = t;
}

/* The register of a constant: c[i].rgb for a colour, c[i].a for a scalar. */
static uint32_t const_reg(Out *o, const Graph *w, uint32_t node)
{
    uint8_t *half = w->node[node].scalar ? o->p->c_a : o->p->c_rgb;
    uint32_t i;
    for (i = 0; i < 8; i++) {
        if (half[i] == 0)
            half[i] = o->from[node];
        if (half[i] == o->from[node]) {
            if (i >= o->p->nconst) o->p->nconst = i + 1;
            return i;
        }
    }
    return 8;
}

#define M_RGB 7u
#define M_A   8u
#define COISSUE 0x40000000u

static int put_op(Out *o, const Graph *w, uint32_t node, uint32_t dst, uint32_t mask, uint32_t co,
                  const Loc *l)
{
    static const uint32_t shift[4] = { 0, 1, 2, 0xF };
    const Node *n = &w->node[node];
    uint32_t i;
    put(o, n->op | co);
    put(o, 0x80000000u | regtype(dst < 2 ? RT_TEMP : RT_TEXTURE) | (dst < 2 ? dst : dst - 2)
           | mask << 16 | shift[n->shift] << 24 | (n->sat ? 1u << 20 : 0u));
    for (i = 0; i < n->na; i++) {
        const Node *s = &w->node[n->a[i].node];
        uint32_t num = l[i].num, swz = n->a[i].blue ? 0xAAu : s->scalar ? 0xFFu : 0xE4u;
        if (l[i].type == RT_CONST) {
            num = const_reg(o, w, l[i].num);
            if (num > 7)
                return 0;
        }
        put(o, 0x80000000u | regtype(l[i].type) | num | swz << 16 | (uint32_t)n->a[i].mod << 24);
    }
    return 1;
}

/* One shader for the value `rgb` of g, and `alpha` with want_alpha. */
static int shader(const Graph *g, Arg rgb, Arg alpha, int want_alpha, int factor, uint32_t slots,
                  Nv2aPs11Pass *p, const char **why)
{
    static Graph base, w;
    static Sched s;
    uint8_t from[NV2A_PS11_NODES];
    Arg root[2];
    Regs r;
    uint32_t i, k, nr = 0, na = 0, crit = 0, samples = 0;
    int res = -1, r0a = 0;
    Out o;

    base = *g;
    root[0] = rgb;
    root[1] = alpha;
    if (want_alpha && (alpha.mod || alpha.blue || g->node[alpha.node].kind != K_OP))
        root[1] = mov(&base, alpha, 1, 0, 0);
    if (base.fail) { *why = base.fail; return 0; }
    if (!optimise(&base, root, want_alpha ? 2u : 1u, factor, &w)) { *why = w.fail; return 0; }
    /* where w's constants come from in g: the same order, dead ones left out */
    memset(from, 0, sizeof from);
    for (i = 1; i < w.n; i++)
        if (w.node[i].kind == K_CONST)
            for (k = 1; k < g->n; k++)
                if (g->node[k].kind == K_CONST && g->node[k].scalar == w.node[i].scalar
                    && !memcmp(g->node[k].v, w.node[i].v, sizeof g->node[k].v))
                    from[i] = (uint8_t)k;
    {
        uint8_t uses[NV2A_PS11_NODES];
        int32_t at[NV2A_PS11_NODES];
        count_uses(&w, root, want_alpha ? 2u : 1u, uses);
        memset(&s, 0, sizeof s);
        s.g = &w;
        s.tmax = (g->flags & NV2A_PS11_1_3) ? 3 : 2;
        s.root = root[0].node;
        s.aroot = want_alpha ? root[1].node : 0;
        for (i = 1; i < w.n; i++) {
            at[i] = -1;
            if (!uses[i] || w.node[i].kind != K_OP)
                continue;
            if (s.nop >= 24) { *why = "more than 8 instructions"; return 0; }
            at[i] = (int32_t)s.nop;
            if (w.node[i].scalar) na++; else nr++;
            s.op[s.nop++] = (uint8_t)i;
        }
        if (nr > 8 || na > 9) { *why = "more than 8 instructions"; return 0; }
        s.all = (1u << s.nop) - 1u;
        for (i = 0; i < s.nop; i++) {
            const Node *n = &w.node[s.op[i]];
            for (k = 0; k < n->na; k++) {
                s.readers[n->a[k].node] |= 1u << i;
                if (at[n->a[k].node] >= 0 && w.node[n->a[k].node].kind == K_OP)
                    s.reads[i] |= 1u << at[n->a[k].node];
            }
            if (n->op == OP_CND)
                s.cond[at[n->a[0].node]] = 1;
        }
        for (i = s.nop; i-- > 0; ) {
            s.height[i] = 1;
            for (k = i + 1; k < s.nop; k++)
                if ((s.reads[k] & (1u << i)) && s.height[k] >= s.height[i]) {
                    const Node *m = &w.node[s.op[k]];
                    /* a dot product's copy into alpha comes with it */
                    int free_copy = w.node[s.op[i]].gray && m->op == OP_MOV && m->a[0].blue;
                    s.height[i] = (uint8_t)(s.height[k] + !free_copy);
                }
            if (s.height[i] > crit) crit = s.height[i];
        }
    }
    if (crit > 8) { *why = "more than 8 steps one after another"; return 0; }
    memset(&r, 0, sizeof r);
    for (i = 1; i < w.n; i++)
        if (w.node[i].kind == K_LEAF && w.node[i].reg >= R_T0) {
            (w.node[i].scalar ? r.a : r.rgb)[2 + w.node[i].reg - R_T0] = (uint8_t)i;
            samples |= 1u << (w.node[i].reg - R_T0);
        }
    k = crit > nr ? crit : nr;
    for (s.slots = k ? k : 1; s.slots <= slots && res < 0; s.slots++) {
        s.budget = 6000;
        memset(s.seen, 0, sizeof s.seen);
        res = place(&s, 0, 0, &r);
    }
    if (res < 0) { *why = "no order and registers for 8 instructions"; return 0; }

    memset(p, 0, sizeof *p);
    o.p = p; o.from = from;
    put(&o, (g->flags & NV2A_PS11_1_3) ? 0xFFFF0103u : 0xFFFF0101u);
    for (i = 0; i < 4; i++)
        if (samples & (1u << i)) {
            put(&o, (g->texcoords & (1u << i)) ? OP_TEXCOORD : OP_TEX);
            put(&o, 0x80000000u | regtype(RT_TEXTURE) | i | 15u << 16);
        }
    for (i = 0; i < (uint32_t)res; i++) {
        const Pair *u = &s.pair[i];
        uint32_t whole = u->a == 0xFF;
        if (whole || (u->a && !u->da)) r0a = 1;
        if (u->rgb && !put_op(&o, &w, s.op[u->rgb - 1], u->drgb, whole ? 15u : M_RGB, 0, u->srgb))
            goto constants;
        if (u->a && !whole && !put_op(&o, &w, s.op[u->a - 1], u->da, M_A, u->rgb ? COISSUE : 0, u->sa))
            goto constants;
        if (i + 1 == (uint32_t)res && !r0a) {
            /* r0.a has to be written: with v0.a, or the v# read beside it */
            uint32_t v = 0;
            for (k = 0; k < 3; k++)
                if (u->srgb[k].type == RT_INPUT) v = u->srgb[k].num;
            put(&o, OP_MOV | COISSUE);
            put(&o, 0x80000000u | M_A << 16);
            put(&o, 0x80000000u | regtype(RT_INPUT) | v | 0xFFu << 16);
        }
    }
    put(&o, 0x0000FFFFu);
    p->instructions = (uint32_t)res;
    return 1;
constants:
    *why = "more than 8 constants";
    return 0;
}

/* ---- passes ------------------------------------------------------------- */

static int never_negative(const Graph *g, const Product *t)
{
    float al, ah, bl = 1, bh = 1;
    range(g, t->a, &al, &ah);
    if (t->n == 2) range(g, t->b, &bl, &bh);
    return al >= 0.0f && bl >= 0.0f;
}

/* The products in `set` as one shader, in the layouts there are. */
static int try_set(const Graph *g, const Product *t, uint32_t n, uint32_t set, uint32_t shift,
                   int want_alpha, Nv2aPs11Pass *p, const char **why)
{
    static Graph c;
    int v;
    for (v = 0; v < 4; v++) {
        Arg root;
        c = *g;
        root = chain(&c, t, n, set, shift, v & 1);
        if (c.fail) { *why = c.fail; return 0; }
        if (shader(&c, root, g->alpha, want_alpha, v >> 1, SLOTS, p, why))
            return 1;
    }
    return 0;
}

static int opposite(Arg a, Arg b)
{
    return a.node == b.node && a.blue == b.blue && (a.mod ^ b.mod) == 1 && a.mod < MOD_COMP;
}

/* x * y and -x * y in one sum are nothing. */
static void cancel(Product *t, uint32_t *n)
{
    uint32_t i, j;
    for (i = 0; i < *n; i++)
        for (j = i + 1; j < *n; j++) {
            const Product *a = &t[i], *b = &t[j];
            if (a->n != b->n || a->fogged != b->fogged)
                continue;
            if (a->n == 1 ? !opposite(a->a, b->a)
                          : !((opposite(a->a, b->a) && same(a->b, b->b))
                              || (opposite(a->b, b->b) && same(a->a, b->a))
                              || (opposite(a->a, b->b) && same(a->b, b->a))
                              || (opposite(a->b, b->a) && same(a->a, b->b))))
                continue;
            t[j] = t[--*n];
            t[i] = t[--*n];
            i = (uint32_t)-1;
            break;
        }
}

int nv2a_ps11_compile(const Nv2aPs11Graph *g, Nv2aPs11Program *p)
{
    static uint8_t uses[NV2A_PS11_NODES];
    Arg all[9];
    uint32_t i, k, nall = 0, lrp;
    const int a0 = (g->flags & NV2A_PS11_ALPHA) != 0, a1 = (g->flags & NV2A_PS11_ALPHA_ADD) != 0;

    memset(p, 0, sizeof *p);
    for (i = 0; i < g->nin; i++) all[nall++] = g->in[i];
    for (i = 0; i < g->nout; i++) all[nall++] = g->out[i];
    if (a0 || a1) all[nall++] = g->alpha;
    count_uses(g, all, nall, uses);
    for (lrp = 0; lrp < 2; lrp++) {
        Product t[MAX_TERMS];
        uint32_t n = 0, shift = 0, in = 0, out = 0, rest, first = 1;
        int ok = 1;

        /* a single result that is scaled: the scale goes on every pass */
        if (g->nin + g->nout == 1 && lrp) {
            Arg a = g->nin ? g->in[0] : g->out[0];
            const Node *x = &g->node[a.node];
            if (a.mod == MOD_NONE && !a.blue && x->kind == K_OP && x->shift && !x->scalar
                && uses[a.node] == 1 && (x->op == OP_MUL || x->op == OP_MAD || x->op == OP_ADD
                                         || x->op == OP_LRP)) {
                static Graph c;
                shift = x->shift;
                c = *g;
                c.node[a.node].shift = 0;
                ok = flatten(&c, uses, a, t, &n, g->nin != 0, 1, 1);
            } else {
                ok = flatten(g, uses, a, t, &n, g->nin != 0, 1, 1);
            }
        } else {
            for (i = 0; i < g->nin; i++) ok &= flatten(g, uses, g->in[i], t, &n, 1, (int)lrp, g->nin + g->nout == 1);
            for (i = 0; i < g->nout; i++) ok &= flatten(g, uses, g->out[i], t, &n, 0, (int)lrp, g->nin + g->nout == 1);
        }
        if (!ok) { p->fail = "too many terms"; continue; }
        cancel(t, &n);
        for (i = 0; i < n; i++)
            *(t[i].fogged ? &in : &out) |= 1u << i;
        p->passes = 0;
        rest = (1u << n) - 1u;
        /* The fogged part is drawn even when it is black: the fog colour is
         * added by it. */
        while (first || rest) {
            uint32_t group = (first && g->fog_mixed) ? in : (rest & in) ? rest & in : rest & out;
            uint32_t best = 0, s, bits_best = 0;
            const int fogged = (first && g->fog_mixed) || (rest & in);
            const int want = p->passes ? a1 : a0;
            Nv2aPs11Pass one_pass;

            if (p->passes == NV2A_PS11_MAX_PASSES || (p->passes && (g->flags & NV2A_PS11_ONE_PASS))) {
                p->fail = p->fail ? p->fail : "more passes than the draw can take";
                p->passes = 0;
                break;
            }
            if (try_set(g, t, n, group, shift, want, &one_pass, &p->fail)) {
                p->pass[p->passes] = one_pass;
                best = group;
            } else {
                /* The largest part that fits. What can be negative goes with
                 * all the rest it can: a pass adds nothing below zero. */
                uint32_t neg = 0, count = 0, budget = 40;
                for (i = 0; i < n; i++) {
                    if (group & (1u << i)) count++;
                    if ((group & (1u << i)) && !never_negative(g, &t[i])) neg |= 1u << i;
                }
                for (k = count; k-- > 1 && !best; )
                    for (s = (group - 1) & group; s && budget; s = (s - 1) & group) {
                        uint32_t b = 0;
                        for (i = 0; i < n; i++) b += (s >> i) & 1u;
                        if (b != k || (neg && (s & neg) != neg && (s & neg)))
                            continue;
                        if (neg && !(s & neg) && !(group & ~s & ~neg))
                            continue;           /* leaves only what can be negative */
                        budget--;
                        if (try_set(g, t, n, s, shift, want, &one_pass, &p->fail)) {
                            p->pass[p->passes] = one_pass;
                            best = s;
                            bits_best = b;
                            break;
                        }
                    }
                (void)bits_best;
                if (!best) {
                    p->passes = 0;
                    break;
                }
            }
            p->pass[p->passes].fogged = fogged;
            p->passes++;
            rest &= ~best;
            first = 0;
        }
        if (p->passes) {
            p->fail = NULL;
            return 1;
        }
    }
    if (!p->fail) p->fail = "?";
    return 0;
}

void nv2a_ps11_constants(const Nv2aPs11Graph *g, const Nv2aPs11Pass *p, float c[8][4])
{
    uint32_t i;
    for (i = 0; i < p->nconst; i++) {
        const float *v = g->node[p->c_rgb[i]].v;    /* node 0: zeroes */
        c[i][0] = v[0]; c[i][1] = v[1]; c[i][2] = v[2];
        c[i][3] = g->node[p->c_a[i]].v[0];
    }
}
