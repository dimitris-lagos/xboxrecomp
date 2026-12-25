/*
 * NV2A register combiners -> Direct3D 9 ps_2_x shader tokens. See
 * nv2a_d3d9_ps2x.h. The combiner semantics are the CPU evaluator's
 * (src/kernel/nv2a_combiner.c); the token format is the documented D3D9
 * shader bytecode.
 *
 * NV2A register numbers (an input or output byte's low nibble): 0 zero, 1 c0,
 * 2 c1, 3 fog, 4 v0, 5 v1, 8-11 t0-t3, 12 r0, 13 r1, 14 the v1 + r0 sum and
 * 15 E * F (both in the final combiner only).
 */
#include "nv2a_d3d9_ps2x.h"
#include "nv2a_gl_rcfp.h"       /* NV2A_RCFP_*: stage kinds, constant layout */

#include <string.h>

#define TOK_PS_2_X  0xFFFF0201u
#define TOK_END     0x0000FFFFu

enum { OP_MOV = 1, OP_ADD = 2, OP_MAD = 4, OP_MUL = 5, OP_DP3 = 8, OP_MIN = 10, OP_MAX = 11,
       OP_EXP = 14, OP_FRC = 19, OP_DCL = 31, OP_ABS = 35, OP_TEXLD = 66, OP_DEF = 81,
       OP_CMP = 88 };
#define TEXLD_PROJECT (1u << 16)
enum { RT_TEMP = 0, RT_INPUT = 1, RT_CONST = 2, RT_TEXTURE = 3, RT_COLOROUT = 8, RT_SAMPLER = 10 };

#define M_X   1u
#define M_RGB 7u
#define M_A   8u
#define M_ALL 15u
#define SAT   0x100u                    /* with a write mask: clamp to [0, 1] */

typedef struct { uint8_t type, num, swz, neg; } Reg;

/* Temporaries every shader has; the title's registers follow. */
enum { T_A, T_B, T_C, T_D, T_X, T_M, T_P, T_Q, T_S, T_FIRST };

/* The literals: c[KC] = (0, 0.5, 1, 2), c[KD] = (255, 0.25, 1.5, 16),
 * c[KE] = (-32, 0, 0, 0). */
enum { KC = NV2A_RCFP_LOCALS, KD, KE };

typedef struct {
    uint32_t     *tok;
    uint32_t      cap, n, instr, ntemp;
    int           full;
    Reg           reg[16];              /* where each NV2A register is read */
    uint32_t      temp;                 /* bit r: register r is a temporary */
} Ctx;

static void put(Ctx *c, uint32_t t)
{
    if (c->n < c->cap)
        c->tok[c->n++] = t;
    else
        c->full = 1;
}

static uint32_t regtype(uint32_t t)
{
    return ((t << 28) & 0x70000000u) | ((t << 8) & 0x00001800u);
}

static Reg mk(uint32_t type, uint32_t num)
{
    Reg r;
    r.type = (uint8_t)type; r.num = (uint8_t)num; r.swz = 0xE4; r.neg = 0;
    return r;
}

static Reg T(uint32_t num) { return mk(RT_TEMP, num); }
static Reg K(uint32_t num) { return mk(RT_CONST, num); }

/* One component of a register, everywhere. */
static Reg rep(Reg r, uint32_t comp)
{
    r.swz = (uint8_t)(((r.swz >> (2 * comp)) & 3) * 0x55u);
    return r;
}

static Reg neg(Reg r)
{
    r.neg ^= 1;
    return r;
}

#define ZERO rep(K(KC), 0)
#define HALF rep(K(KC), 1)
#define ONE  rep(K(KC), 2)
#define TWO  rep(K(KC), 3)

static uint32_t tok_dst(Reg d, uint32_t mask)
{
    return 0x80000000u | regtype(d.type) | ((mask & 15u) << 16) | (mask & SAT ? 1u << 20 : 0u) | d.num;
}

static void emit(Ctx *c, uint32_t op, Reg d, uint32_t mask, const Reg *s, uint32_t ns)
{
    uint32_t i;
    put(c, op | ((ns + 1) << 24));
    put(c, tok_dst(d, mask));
    for (i = 0; i < ns; i++)
        put(c, 0x80000000u | regtype(s[i].type) | s[i].num | ((uint32_t)s[i].swz << 16)
               | (s[i].neg ? 1u << 24 : 0u));
    c->instr++;
}

static void op1(Ctx *c, uint32_t op, Reg d, uint32_t mask, Reg a)
{
    emit(c, op, d, mask, &a, 1);
}

static void op2(Ctx *c, uint32_t op, Reg d, uint32_t mask, Reg a, Reg b)
{
    Reg s[2];
    s[0] = a; s[1] = b;
    emit(c, op, d, mask, s, 2);
}

static void op3(Ctx *c, uint32_t op, Reg d, uint32_t mask, Reg a, Reg b, Reg e)
{
    Reg s[3];
    s[0] = a; s[1] = b; s[2] = e;
    emit(c, op, d, mask, s, 3);
}

/* An input byte (reg | alpha << 4 | mapping << 5) into d: the RGB portion
 * into .xyz (the alpha bit replicates .a), the alpha portion into .w (.a or
 * .b). */
static void read_in(Ctx *c, uint32_t dst, uint32_t byte, int alpha)
{
    Reg d = T(dst), x = T(T_X), s = c->reg[byte & 0xF];
    uint32_t mask = alpha ? M_A : M_RGB, map = (byte >> 5) & 7;

    if (byte & 0x10)
        s = rep(s, 3);
    else if (alpha)
        s = rep(s, 2);
    if (s.type == RT_CONST && s.num == KC) {                /* zero, mapped */
        switch (map) {
        case 1: case 3: s = ONE; break;
        case 2:         s = neg(ONE); break;
        case 4:         s = neg(HALF); break;
        case 5:         s = HALF; break;
        default:        s = ZERO; break;
        }
        op1(c, OP_MOV, d, mask, s);
        return;
    }
    if (s.type == RT_CONST && map != 1 && map < 6) {
        /* an instruction reads one constant register at most, and the
         * mappings below read the literals */
        op1(c, OP_MOV, x, mask, s);
        s = x;
    }
    switch (map) {
    case 0:                                                 /* max(x, 0) */
        op2(c, OP_MAX, d, mask, s, ZERO);
        break;
    case 1:                                                 /* 1 - sat(x) */
        op1(c, OP_MOV, x, mask | SAT, s);
        op2(c, OP_ADD, d, mask, ONE, neg(x));
        break;
    case 2:                                                 /* 2 max(x, 0) - 1 */
        op2(c, OP_MAX, x, mask, s, ZERO);
        op3(c, OP_MAD, d, mask, x, TWO, neg(ONE));
        break;
    case 3:
        op2(c, OP_MAX, x, mask, s, ZERO);
        op3(c, OP_MAD, d, mask, x, neg(TWO), ONE);
        break;
    case 4:                                                 /* max(x, 0) - 0.5 */
        op2(c, OP_MAX, x, mask, s, ZERO);
        op2(c, OP_ADD, d, mask, x, neg(HALF));
        break;
    case 5:
        op2(c, OP_MAX, x, mask, s, ZERO);
        op2(c, OP_ADD, d, mask, HALF, neg(x));
        break;
    case 6:
        op1(c, OP_MOV, d, mask, s);
        break;
    default:
        op1(c, OP_MOV, d, mask, neg(s));
        break;
    }
}

/* Output scale and bias (the output word's bits 15-17 as fl & 0x38). */
static void scale_out(Ctx *c, uint32_t reg, uint32_t mask, uint32_t map)
{
    Reg v = T(reg);
    switch (map) {
    case 0x08: op2(c, OP_ADD, v, mask, v, neg(HALF)); break;
    case 0x10: op2(c, OP_ADD, v, mask, v, v); break;
    case 0x18: op3(c, OP_MAD, v, mask, v, TWO, neg(ONE)); break;
    case 0x20: op2(c, OP_ADD, v, mask, v, v); op2(c, OP_ADD, v, mask, v, v); break;
    case 0x30: op2(c, OP_MUL, v, mask, v, HALF); break;
    default:   break;
    }
}

/* Scale one of a stage's results in both portions, then clamp to [-1, 1]. */
static void map_out(Ctx *c, uint32_t reg, uint32_t rgb, uint32_t a, uint32_t map, uint32_t amap)
{
    Reg v = T(reg);
    if (rgb && a && map == amap) {
        scale_out(c, reg, M_ALL, map);
    } else {
        if (rgb) scale_out(c, reg, M_RGB, map);
        if (a) scale_out(c, reg, M_A, amap);
    }
    op2(c, OP_MAX, v, rgb | a, v, neg(ONE));
    op2(c, OP_MIN, v, rgb | a, v, ONE);
}

/* A product register's RGB (a dot product or not) and alpha. */
static void product(Ctx *c, uint32_t d, uint32_t a, uint32_t b, uint32_t rgb, uint32_t alpha, int dot)
{
    if (rgb && dot) {
        op2(c, OP_DP3, T(d), rgb, T(a), T(b));
        rgb = 0;
    }
    if (rgb | alpha)
        op2(c, OP_MUL, T(d), rgb | alpha, T(a), T(b));
}

/* A result into an NV2A register; writes to one that cannot be written (zero,
 * the constants) are dropped. */
static void write_out(Ctx *c, uint32_t r, uint32_t mask, Reg v)
{
    if (c->temp & (1u << r))
        op1(c, OP_MOV, c->reg[r], mask, v);
}

static void stage(Ctx *c, const Nv2aCombiner *rc, uint32_t s)
{
    uint32_t icw = rc->color_icw[s], ocw = rc->color_ocw[s];
    uint32_t aicw = rc->alpha_icw[s], aocw = rc->alpha_ocw[s];
    uint32_t fl = ocw >> 12, afl = aocw >> 12;
    uint32_t ab = (ocw >> 4) & 0xF, cd = ocw & 0xF, sum = (ocw >> 8) & 0xF;
    uint32_t aab = (aocw >> 4) & 0xF, acd = aocw & 0xF, asum = (aocw >> 8) & 0xF;
    uint32_t p, q, r, ap, aq, ar;           /* the results' masks, 0 when nobody takes them */

    r = sum ? M_RGB : 0;   p = ab || r ? M_RGB : 0;   q = cd || r ? M_RGB : 0;
    ar = asum ? M_A : 0;   ap = aab || ar ? M_A : 0;  aq = acd || ar ? M_A : 0;
    if (!(p | q | ap | aq))
        return;
    c->reg[1] = K(s);
    c->reg[2] = K(8 + s);
    if ((r && (fl & 4)) || (ar && (afl & 4))) {
        Reg m = T(T_M), x = T(T_X), a = rep(c->reg[12], 3);
        if ((rc->control >> 8) & 1) {                       /* MSB: r0.a >= 0.5 */
            op2(c, OP_ADD, m, M_ALL, a, neg(HALF));
        } else {                                            /* LSB of r0.a * 255 */
            op2(c, OP_MUL, x, M_X, a, rep(K(KD), 0));
            op2(c, OP_ADD, x, M_X, rep(x, 0), HALF);
            op1(c, OP_FRC, m, M_X, rep(x, 0));
            op2(c, OP_ADD, x, M_X, rep(x, 0), neg(rep(m, 0)));
            op2(c, OP_MUL, x, M_X, rep(x, 0), HALF);
            op1(c, OP_FRC, x, M_X, rep(x, 0));
            op2(c, OP_ADD, m, M_ALL, rep(x, 0), neg(rep(K(KD), 1)));
        }
    }
    if (p)  { read_in(c, T_A, icw >> 24, 0);  read_in(c, T_B, icw >> 16, 0); }
    if (q)  { read_in(c, T_C, icw >> 8, 0);   read_in(c, T_D, icw, 0); }
    if (ap) { read_in(c, T_A, aicw >> 24, 1); read_in(c, T_B, aicw >> 16, 1); }
    if (aq) { read_in(c, T_C, aicw >> 8, 1);  read_in(c, T_D, aicw, 1); }
    if (p | ap) product(c, T_P, T_A, T_B, p, ap, fl & 2);
    if (q | aq) product(c, T_Q, T_C, T_D, q, aq, fl & 1);
    {
        uint32_t mux = (fl & 4 ? r : 0) | (afl & 4 ? ar : 0), add = (r | ar) & ~mux;
        if (mux)                                            /* the mux picks CD at >= 0 */
            op3(c, OP_CMP, T(T_S), mux, T(T_M), T(T_Q), T(T_P));
        if (add)
            op2(c, OP_ADD, T(T_S), add, T(T_P), T(T_Q));
    }
    if (ab | aab) map_out(c, T_P, ab ? M_RGB : 0, aab ? M_A : 0, fl & 0x38, afl & 0x38);
    if (cd | acd) map_out(c, T_Q, cd ? M_RGB : 0, acd ? M_A : 0, fl & 0x38, afl & 0x38);
    if (r | ar)   map_out(c, T_S, r, ar, fl & 0x38, afl & 0x38);

    write_out(c, ab, M_RGB, T(T_P));
    if (fl & 0x80) write_out(c, ab, M_A, rep(T(T_P), 2));   /* blue to alpha */
    write_out(c, cd, M_RGB, T(T_Q));
    if (fl & 0x40) write_out(c, cd, M_A, rep(T(T_Q), 2));
    write_out(c, sum, M_RGB, T(T_S));
    write_out(c, aab, M_A, T(T_P));
    write_out(c, acd, M_A, T(T_Q));
    write_out(c, asum, M_A, T(T_S));
}

/* D + mix(C, B, A), alpha from G, into T_P. */
static void final_combiner(Ctx *c, const Nv2aCombiner *rc, uint32_t reads)
{
    uint32_t f0 = rc->final0, f1 = rc->final1, ff = f1 & 0xFF;
    Reg s = T(T_S), q = T(T_Q), p = T(T_P), x = T(T_X);

    c->reg[1] = K(16);
    c->reg[2] = K(17);
    if (reads & (1u << 14)) {
        /* v1 + r0, with optional complements and clamp */
        if (ff & 0x40) op2(c, OP_ADD, T(T_A), M_RGB, ONE, neg(c->reg[5]));
        else           op1(c, OP_MOV, T(T_A), M_RGB, c->reg[5]);
        if (ff & 0x20) op2(c, OP_ADD, T(T_B), M_RGB, ONE, neg(c->reg[12]));
        else           op1(c, OP_MOV, T(T_B), M_RGB, c->reg[12]);
        op2(c, OP_ADD, s, M_RGB | (ff & 0x80 ? SAT : 0), T(T_A), T(T_B));
        op1(c, OP_MOV, s, M_A, ZERO);
        c->reg[14] = s;
    }
    if (reads & (1u << 15)) {
        read_in(c, T_A, f1 >> 24, 0);
        read_in(c, T_B, f1 >> 16, 0);
        op2(c, OP_MUL, q, M_RGB, T(T_A), T(T_B));
        op1(c, OP_MOV, q, M_A, ZERO);
        c->reg[15] = q;
    }
    read_in(c, T_A, f0 >> 24, 0);
    read_in(c, T_B, f0 >> 16, 0);
    read_in(c, T_C, f0 >> 8, 0);
    read_in(c, T_D, f0, 0);
    read_in(c, T_P, f1 >> 8, 1);
    op2(c, OP_ADD, x, M_RGB, T(T_B), neg(T(T_C)));
    op3(c, OP_MAD, x, M_RGB, T(T_A), x, T(T_C));
    op2(c, OP_ADD, p, M_RGB, x, T(T_D));
}

/* The fog factor into the fog register's alpha, as the NV2A computes it from
 * the fog distance. */
static void fog_factor(Ctx *c, uint32_t fog)
{
    Reg x = T(T_X), xx = rep(T(T_X), 0), d = rep(mk(RT_TEXTURE, 4), 0);
    Reg p0 = rep(K(25), 0), p1 = rep(K(25), 1);
    uint32_t m = fog & 0xFFFF;

    if (fog & NV2A_PS2X_FOG_FACTOR) {
        op1(c, OP_MOV, x, M_X, d);
    } else if (m == 0x800 || m == 0x802) {                  /* p0 + 2^(16 d p1) - 1.5 */
        op2(c, OP_MUL, x, M_X, d, p1);
        op2(c, OP_MUL, x, M_X, xx, rep(K(KD), 3));
        op1(c, OP_EXP, x, M_X, xx);
        op2(c, OP_ADD, x, M_X, xx, p0);
        op2(c, OP_ADD, x, M_X, xx, neg(rep(K(KD), 2)));
    } else if (m == 0x801 || m == 0x803) {                  /* p0 + 2^(-32 (d p1)^2) - 1.5 */
        op2(c, OP_MUL, x, M_X, d, p1);
        op2(c, OP_MUL, x, M_X, xx, xx);
        op2(c, OP_MUL, x, M_X, xx, rep(K(KE), 0));
        op1(c, OP_EXP, x, M_X, xx);
        op2(c, OP_ADD, x, M_X, xx, p0);
        op2(c, OP_ADD, x, M_X, xx, neg(rep(K(KD), 2)));
    } else {                                                /* p0 + d p1 - 1 */
        op3(c, OP_MAD, x, M_X, d, p1, p0);
        op2(c, OP_ADD, x, M_X, xx, neg(ONE));
    }
    if (!(fog & NV2A_PS2X_FOG_FACTOR) && (m == 0x802 || m == 0x803 || m == 0x804))
        op1(c, OP_ABS, x, M_X, xx);
    op1(c, OP_MOV, c->reg[3], M_A | SAT, xx);
}

static void dcl(Ctx *c, uint32_t usage, Reg r)
{
    put(c, OP_DCL | (2u << 24));
    put(c, 0x80000000u | usage);
    put(c, tok_dst(r, M_ALL));
}

static void def(Ctx *c, uint32_t num, float x, float y, float z, float w)
{
    float v[4];
    uint32_t i, t;
    v[0] = x; v[1] = y; v[2] = z; v[3] = w;
    put(c, OP_DEF | (5u << 24));
    put(c, tok_dst(K(num), M_ALL));
    for (i = 0; i < 4; i++) {
        memcpy(&t, &v[i], 4);
        put(c, t);
    }
}

/* The registers the program reads (bits 0-15) and writes (bits 16-31). */
static uint32_t registers(const Nv2aCombiner *rc, uint32_t stages)
{
    uint32_t rd = 0, wr = 0, s, i;
    for (s = 0; s < stages; s++) {
        for (i = 0; i < 32; i += 8)
            rd |= 1u << ((rc->color_icw[s] >> i) & 0xF) | 1u << ((rc->alpha_icw[s] >> i) & 0xF);
        for (i = 0; i < 12; i += 4)
            wr |= 1u << ((rc->color_ocw[s] >> i) & 0xF) | 1u << ((rc->alpha_ocw[s] >> i) & 0xF);
    }
    if (rc->final0 || rc->final1) {
        rd &= ~(3u << 14);                      /* only the final combiner has these */
        for (i = 0; i < 32; i += 8)
            rd |= 1u << ((rc->final0 >> i) & 0xF);
        rd |= 1u << ((rc->final1 >> 8) & 0xF);
        if (rd & (1u << 15))
            rd |= 1u << ((rc->final1 >> 24) & 0xF) | 1u << ((rc->final1 >> 16) & 0xF);
        if (rd & (1u << 14))
            rd |= 1u << 5;
    }
    return rd | wr << 16;
}

uint32_t nv2a_ps2x_translate(const Nv2aCombiner *rc, const Nv2aPs2xKey *key,
                             uint32_t max_temps, uint32_t max_instr,
                             uint32_t *tok, uint32_t cap, Nv2aPs2xInfo *info)
{
    static const uint32_t sampler[] = { 0, 2u << 27, 2u << 27, 4u << 27, 3u << 27 };
    Ctx c;
    uint32_t stages = rc->control & 0xFF, i, use, rd, wr;
    int fin = rc->final0 || rc->final1;

    memset(info, 0, sizeof *info);
    memset(&c, 0, sizeof c);
    c.tok = tok; c.cap = cap;
    if (stages > 8)
        stages = 8;
    use = registers(rc, stages);
    rd = use & 0xFFFF;
    wr = use >> 16;

    /* Registers: the constants and unwritten colours are read where they
     * are; the rest gets temporaries. */
    for (i = 0; i < 16; i++)
        c.reg[i] = ZERO;
    c.temp = 1u << 12;
    if (rd & (1u << 13)) c.temp |= 1u << 13;
    if (rd & (1u << 3))  c.temp |= 1u << 3;
    c.temp |= wr & rd & 0x0F30u;
    for (i = 0; i < 4; i++) {
        if (key->kind[i] == NV2A_RCFP_TEXCOORD) info->texcoords |= 1u << i;
        else if (key->kind[i] != NV2A_RCFP_NONE) info->textures |= 1u << i;
    }
    /* r0.a starts as texture 0's */
    if (rc->stage_program & 0x1F)
        rd |= 1u << 8;
    c.temp |= ((info->textures | info->texcoords) << 8) & rd;
    c.ntemp = T_FIRST;
    for (i = 0; i < 16; i++)
        if (c.temp & (1u << i))
            c.reg[i] = T(c.ntemp++);
    if (c.ntemp > max_temps) {
        info->fail = "more temporaries than the device has";
        return 0;
    }

    put(&c, TOK_PS_2_X);
    def(&c, KC, 0.0f, 0.5f, 1.0f, 2.0f);
    def(&c, KD, 255.0f, 0.25f, 1.5f, 16.0f);
    def(&c, KE, -32.0f, 0.0f, 0.0f, 0.0f);
    if (rd & (1u << 4))
        dcl(&c, 0, mk(RT_INPUT, 0));
    if ((rd & (1u << 5)) && key->has_v1)
        dcl(&c, 0, mk(RT_INPUT, 1));
    for (i = 0; i < 4; i++)
        if (rd & (info->textures | info->texcoords) << 8 & (1u << (8 + i))) {
            dcl(&c, 0, mk(RT_TEXTURE, i));
            if (info->textures & (1u << i))
                dcl(&c, sampler[key->kind[i]], mk(RT_SAMPLER, i));
        }
    if ((rd & (1u << 3)) && key->fog)
        dcl(&c, 0, mk(RT_TEXTURE, 4));

    for (i = 0; i < 4; i++) {
        uint32_t r = 8 + i;
        if (!(c.temp & (1u << r)))
            continue;
        if (info->textures & (1u << i)) {
            /* PROJECT2D / PROJECT3D (modes 1, 2) divide by q; a cube map
             * looks up its direction as it is */
            uint32_t mode = (rc->stage_program >> (5 * i)) & 0x1F, op = OP_TEXLD;
            Reg at = mk(RT_TEXTURE, i);
            if ((mode == 1 || mode == 2) && key->kind[i] != NV2A_RCFP_CUBE)
                op |= TEXLD_PROJECT;
            if (key->scaled & (1u << i)) {
                op2(&c, OP_MUL, T(T_X), M_ALL, at, K(19 + i));
                at = T(T_X);
            }
            op2(&c, op, c.reg[r], M_ALL, at, mk(RT_SAMPLER, i));
        } else if (info->texcoords & (1u << i)) {
            op1(&c, OP_MOV, c.reg[r], M_ALL | SAT, mk(RT_TEXTURE, i));
        } else {
            op1(&c, OP_MOV, c.reg[r], M_ALL, ZERO);
        }
    }
    if (c.temp & (1u << 3)) {
        op1(&c, OP_MOV, c.reg[3], M_ALL, K(24));
        if (key->fog)
            fog_factor(&c, key->fog);
        else
            op1(&c, OP_MOV, c.reg[3], M_A, ONE);            /* fog off: factor 1 */
    }
    for (i = 0; i < 2; i++) {
        Reg v = i && !key->has_v1 ? ZERO : mk(RT_INPUT, i);
        if (c.temp & (1u << (4 + i)))
            op1(&c, OP_MOV, c.reg[4 + i], M_ALL, v);
        else
            c.reg[4 + i] = v;
    }
    op1(&c, OP_MOV, c.reg[12], M_RGB, ZERO);
    op1(&c, OP_MOV, c.reg[12], M_A, rc->stage_program & 0x1F ? rep(c.reg[8], 3) : ONE);
    if (c.temp & (1u << 13))
        op1(&c, OP_MOV, c.reg[13], M_ALL, ZERO);

    for (i = 0; i < stages; i++)
        stage(&c, rc, i);
    if (fin)
        final_combiner(&c, rc, rd);
    op1(&c, OP_MOV, T(T_P), M_ALL | SAT, fin ? T(T_P) : c.reg[12]);
    op1(&c, OP_MOV, mk(RT_COLOROUT, 0), M_ALL, T(T_P));
    put(&c, TOK_END);

    info->temps = c.ntemp;
    info->instructions = c.instr;
    if (c.full)
        info->fail = "token buffer";
    else if (c.instr > max_instr)
        info->fail = "more instructions than the device takes";
    if (info->fail)
        return 0;
    info->ntok = c.n;
    return c.n;
}
