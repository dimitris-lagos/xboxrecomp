/*
 * NV2A register combiners -> Direct3D 9 ps_1_1 shader tokens. See
 * nv2a_d3d9_ps11.h. The combiner semantics are the CPU evaluator's
 * (src/kernel/nv2a_combiner.c); the token format is the documented D3D9
 * shader bytecode.
 */
#include "nv2a_d3d9_ps11.h"

#include <string.h>

#define TOK_PS_1_1  0xFFFF0101u
#define TOK_END     0x0000FFFFu
#define COISSUE     0x40000000u

enum { OP_MOV = 1, OP_ADD = 2, OP_MAD = 4, OP_MUL = 5, OP_DP3 = 8, OP_LRP = 18,
       OP_TEXCOORD = 64, OP_TEX = 66, OP_CND = 80 };
enum { RT_TEMP = 0, RT_INPUT = 1, RT_CONST = 2, RT_TEXTURE = 3 };
enum { MOD_NONE = 0, MOD_NEG = 1, MOD_BIAS = 2, MOD_BIASNEG = 3, MOD_SIGN = 4,
       MOD_SIGNNEG = 5, MOD_COMP = 6 };
#define SWZ_RGBA 0xE4u
#define SWZ_AAAA 0xFFu
#define SWZ_BBBB 0xAAu
#define M_RGB 7u
#define M_A   8u
#define M_ALL 15u

typedef struct { uint32_t type, num, swz, mod; } Src;
typedef struct { uint32_t type, num, mask, shift, sat; } Dst;
typedef struct {
    uint32_t op, ns, coissue;
    Dst d;
    Src s[3];
} Ins;

typedef struct {
    const Nv2aCombiner *rc;
    Nv2aPs11Info *info;
    Ins ins[40];
    uint32_t n;
    uint32_t written;      /* bit 0: r0 rgb, 1: r0 a, 2: r1 rgb, 3: r1 a */
    int need_r0_init, need_r1_init;
    int final;             /* translating the final combiner */
    uint32_t stage;
    int vmap[2];           /* v0/v1 once written: the t# that holds them, else -1 */
    int b2a;               /* the stage's RGB portion wrote .a through blue-to-alpha */
} Ctx;

static uint32_t regtype(uint32_t t)
{
    return ((t << 28) & 0x70000000u) | ((t << 8) & 0x00001800u);
}

static int fail(Ctx *c, const char *why)
{
    if (!c->info->fail)
        c->info->fail = why;
    return 0;
}

static int add_const(Ctx *c, float r, float g, float b, float a)
{
    uint32_t i;
    for (i = 0; i < c->info->nconst; i++)
        if (c->info->c[i][0] == r && c->info->c[i][1] == g && c->info->c[i][2] == b
            && c->info->c[i][3] == a)
            return (int)i;
    if (c->info->nconst >= 8)
        return fail(c, "more than 8 constants") - 1;
    i = c->info->nconst++;
    c->info->c[i][0] = r; c->info->c[i][1] = g; c->info->c[i][2] = b; c->info->c[i][3] = a;
    return (int)i;
}

static int argb_const(Ctx *c, uint32_t v)
{
    return add_const(c, (float)((v >> 16) & 0xFF) / 255.0f, (float)((v >> 8) & 0xFF) / 255.0f,
                     (float)(v & 0xFF) / 255.0f, (float)(v >> 24) / 255.0f);
}

/* An input byte (reg | alpha<<4 | mapping<<5) as a ps source. alpha_part:
 * reading for the alpha portion (the alpha bit picks .a over .b). */
/* An input mapping applied to a known value (the evaluator's map_in). */
static float map_value(float x, uint32_t map)
{
    float p = x < 0.0f ? 0.0f : x;
    switch (map & 7) {
    case 0:  return p;
    case 1:  return 1.0f - (x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x));
    case 2:  return 2.0f * p - 1.0f;
    case 3:  return -2.0f * p + 1.0f;
    case 4:  return p - 0.5f;
    case 5:  return -p + 0.5f;
    case 6:  return x;
    default: return -x;
    }
}

static int src_of(Ctx *c, uint32_t byte, int alpha_part, Src *s)
{
    uint32_t reg = byte & 0xF, map = (byte >> 5) & 7;
    int k;
    static const uint32_t mods[8] = {
        MOD_NONE, MOD_COMP, MOD_SIGN, MOD_SIGNNEG, MOD_BIAS, MOD_BIASNEG, MOD_NONE, MOD_NEG
    };

    if (c->final && map > 1)
        return fail(c, "final combiner input mapping");
    s->mod = mods[map];
    s->swz = alpha_part ? ((byte & 0x10) ? SWZ_AAAA : SWZ_BBBB)
                        : ((byte & 0x10) ? SWZ_AAAA : SWZ_RGBA);
    switch (reg) {
    case 0: case 1: case 2: case 3: {
        /* ps_1_x takes no source modifier on a constant: the mapping and
         * the component select are applied to the value instead. */
        uint32_t flags = c->rc->control >> 8, v = 0;
        float in[4], out[4];
        int i;
        if (reg == 1 || reg == 2) {
            if (c->final)
                v = reg == 1 ? c->rc->final_c0 : c->rc->final_c1;
            else if (reg == 1)
                v = c->rc->factor0[(flags & 0x010) ? c->stage : 0];
            else
                v = c->rc->factor1[(flags & 0x100) ? c->stage : 0];
        } else if (reg == 3) {
            v = 0xFF000000u;                    /* fog: none yet -- factor (.a) 1, no fog */
        }
        in[0] = (float)((v >> 16) & 0xFF) / 255.0f;
        in[1] = (float)((v >> 8) & 0xFF) / 255.0f;
        in[2] = (float)(v & 0xFF) / 255.0f;
        in[3] = (float)(v >> 24) / 255.0f;
        for (i = 0; i < 4; i++) {
            float x = alpha_part ? ((byte & 0x10) ? in[3] : in[2])
                                 : ((byte & 0x10) ? in[3] : (i < 3 ? in[i] : in[3]));
            out[i] = map_value(x, map);
        }
        k = add_const(c, out[0], out[1], out[2], out[3]);
        s->type = RT_CONST; s->num = (uint32_t)k;
        s->mod = MOD_NONE;
        s->swz = alpha_part ? SWZ_AAAA : SWZ_RGBA;
        return k >= 0;
    }
    case 4: case 5:
        if (c->vmap[reg - 4] >= 0) {            /* written earlier: its t# */
            s->type = RT_TEXTURE; s->num = (uint32_t)c->vmap[reg - 4];
        } else {
            s->type = RT_INPUT; s->num = reg - 4;
        }
        return 1;
    case 8: case 9: case 10: case 11:
        if (!((c->info->textures | c->info->texcoords) & (1u << (reg - 8))))
            return fail(c, "reads a texture stage that is off");
        s->type = RT_TEXTURE; s->num = reg - 8;
        return 1;
    case 12: case 13: {
        uint32_t r = reg - 12;
        uint32_t bit = (s->swz == SWZ_AAAA) ? (r * 2 + 1) : (r * 2);
        if (!(c->written & (1u << bit))) {
            if (r == 0) c->need_r0_init = 1; else c->need_r1_init = 1;
        }
        s->type = RT_TEMP; s->num = r;
        return 1;
    }
    case 14: case 15:
        if (!c->final)
            return fail(c, "sum/EF register outside the final combiner");
        s->type = RT_TEMP; s->num = 1;          /* computed into r1 */
        return 1;
    default:
        return fail(c, "unknown input register");
    }
}

static Ins *emit(Ctx *c, uint32_t op, const Dst *d, const Src *s, uint32_t ns);

static int dst_of(Ctx *c, uint32_t reg, uint32_t mask, uint32_t shift, Dst *d)
{
    d->mask = mask; d->shift = shift; d->sat = 0;
    if (reg >= 8 && reg <= 11) {
        d->type = RT_TEXTURE; d->num = reg - 8;
    } else if (reg == 12 || reg == 13) {
        d->type = RT_TEMP; d->num = reg - 12;
        c->written |= (mask & M_RGB ? 1u : 0u) << ((reg - 12) * 2);
        c->written |= (mask & M_A ? 1u : 0u) << ((reg - 12) * 2 + 1);
    } else if (reg == 4 || reg == 5) {
        uint32_t r = reg - 4, i, used = c->info->textures | c->info->texcoords;
        if (c->vmap[r] < 0) {
            for (i = 0; i < 4; i++)
                if (!(used & (1u << i)) && c->vmap[r ^ 1] != (int)i)
                    break;
            if (i == 4)
                return fail(c, "writes v0/v1 with no free texture register");
            c->vmap[r] = (int)i;
            if (mask != M_ALL) {
                Dst t;
                Src v;
                t.type = RT_TEXTURE; t.num = i; t.mask = M_ALL; t.shift = 0; t.sat = 0;
                v.type = RT_INPUT; v.num = r; v.swz = SWZ_RGBA; v.mod = MOD_NONE;
                if (!emit(c, OP_MOV, &t, &v, 1))
                    return 0;
            }
        }
        d->type = RT_TEXTURE; d->num = (uint32_t)c->vmap[r];
    } else {
        return fail(c, "writes a register ps_1_1 cannot");
    }
    return 1;
}

static Ins *emit(Ctx *c, uint32_t op, const Dst *d, const Src *s, uint32_t ns)
{
    Ins *i;
    if (c->n >= sizeof c->ins / sizeof c->ins[0]) {
        fail(c, "too many instructions");
        return NULL;
    }
    i = &c->ins[c->n++];
    i->op = op; i->ns = ns; i->coissue = 0; i->d = *d;
    if (ns) memcpy(i->s, s, ns * sizeof *s);
    return i;
}

static int same_reg(const Dst *d, const Src *s)
{
    return d->type == s->type && d->num == s->num;
}

/* One portion (RGB or alpha) of a general stage. */
static int portion(Ctx *c, uint32_t icw, uint32_t ocw, int alpha, uint32_t *first, uint32_t *count)
{
    uint32_t fl = ocw >> 12, map = fl & 0x38, shift;
    uint32_t dab = (ocw >> 4) & 0xF, dcd = ocw & 0xF, ds = (ocw >> 8) & 0xF;
    uint32_t mask = alpha ? M_A : M_RGB;
    int dot_ab = !alpha && (fl & 2), dot_cd = !alpha && (fl & 1), mux = fl & 4;
    Src A, B, C, D, s3[3];
    Dst dAB = { 0 }, dCD = { 0 }, dS = { 0 };
    uint32_t start = c->n;

    *first = c->n;
    *count = 0;
    if (!dab && !dcd && !ds)
        return 1;
    switch (map) {
    case 0x00: shift = 0; break;
    case 0x10: shift = 1; break;
    case 0x20: shift = 2; break;
    case 0x30: shift = 0xF; break;              /* _d2 */
    default: return fail(c, "output bias");
    }
    if (!src_of(c, icw >> 24, alpha, &A) || !src_of(c, icw >> 16, alpha, &B)
        || !src_of(c, icw >> 8, alpha, &C) || !src_of(c, icw, alpha, &D))
        return 0;
    if (dab && dab == dcd) {
        if (ds)
            return fail(c, "AB and CD into one register with a sum");
        dab = 0;                                /* CD is written last and wins */
    }
    if (dab && !dst_of(c, dab, mask, shift, &dAB)) return 0;
    if (dcd && !dst_of(c, dcd, mask, shift, &dCD)) return 0;
    if (ds && !dst_of(c, ds, mask, shift, &dS)) return 0;

    if (ds && mux) {
        if (!((c->rc->control >> 8) & 1))
            return fail(c, "LSB mux");
        if (!dab || !dcd)
            return fail(c, "mux without both products in registers");
    }

    /* Products first (in an order where neither clobbers the other's
     * sources), then the sum. */
    {
        int ab_first = 1;
        if (dab && dcd) {
            int ab_hits_cd = same_reg(&dAB, &C) || same_reg(&dAB, &D);
            int cd_hits_ab = same_reg(&dCD, &A) || same_reg(&dCD, &B);
            if (ab_hits_cd && cd_hits_ab)
                return fail(c, "products clobber each other's sources");
            ab_first = !ab_hits_cd;
        }
        if (ds && (dab || dcd)) {
            /* the sum reads the products from their registers, and in the
             * single-product case the other pair's sources */
            if (dab && !dcd && (same_reg(&dAB, &C) || same_reg(&dAB, &D)))
                return fail(c, "AB clobbers C/D before the sum");
            if (dcd && !dab && (same_reg(&dCD, &A) || same_reg(&dCD, &B)))
                return fail(c, "CD clobbers A/B before the sum");
        }
        if (ab_first) {
            if (dab) { s3[0] = A; s3[1] = B; if (!emit(c, dot_ab ? OP_DP3 : OP_MUL, &dAB, s3, 2)) return 0; }
            if (dcd) { s3[0] = C; s3[1] = D; if (!emit(c, dot_cd ? OP_DP3 : OP_MUL, &dCD, s3, 2)) return 0; }
        } else {
            if (dcd) { s3[0] = C; s3[1] = D; if (!emit(c, dot_cd ? OP_DP3 : OP_MUL, &dCD, s3, 2)) return 0; }
            if (dab) { s3[0] = A; s3[1] = B; if (!emit(c, dot_ab ? OP_DP3 : OP_MUL, &dAB, s3, 2)) return 0; }
        }
    }
    if (ds) {
        Src pab = { 0 }, pcd = { 0 };
        if (dab) { pab.type = dAB.type; pab.num = dAB.num; pab.swz = alpha ? SWZ_AAAA : SWZ_RGBA; pab.mod = 0; }
        if (dcd) { pcd.type = dCD.type; pcd.num = dCD.num; pcd.swz = alpha ? SWZ_AAAA : SWZ_RGBA; pcd.mod = 0; }
        if (dab || dcd)
            dS.shift = 0;                       /* the products are scaled already */
        if (shift && !mux && (dab != 0) != (dcd != 0))
            return fail(c, "scaled sum with one product in a register");
        if (mux) {
            s3[0].type = RT_TEMP; s3[0].num = 0; s3[0].swz = SWZ_AAAA; s3[0].mod = 0;
            s3[1] = pcd; s3[2] = pab;
            if (!(c->written & 2u)) c->need_r0_init = 1;
            if (!emit(c, OP_CND, &dS, s3, 3)) return 0;
        } else if (dab && dcd) {
            s3[0] = pab; s3[1] = pcd;
            if (!emit(c, OP_ADD, &dS, s3, 2)) return 0;
        } else if (dab) {
            if (dot_cd) return fail(c, "CD dot product in a sum");
            s3[0] = C; s3[1] = D; s3[2] = pab;
            if (!emit(c, OP_MAD, &dS, s3, 3)) return 0;
        } else if (dcd) {
            if (dot_ab) return fail(c, "AB dot product in a sum");
            s3[0] = A; s3[1] = B; s3[2] = pcd;
            if (!emit(c, OP_MAD, &dS, s3, 3)) return 0;
        } else {
            Dst t = dS;
            Src prev;
            int cd_first;
            if (dot_ab || dot_cd) return fail(c, "dot product in a sum");
            cd_first = same_reg(&dS, &C) || same_reg(&dS, &D);
            if (cd_first && (same_reg(&dS, &A) || same_reg(&dS, &B)))
                return fail(c, "sum clobbers its sources");
            t.shift = 0;
            s3[0] = cd_first ? C : A; s3[1] = cd_first ? D : B;
            if (!emit(c, OP_MUL, &t, s3, 2)) return 0;
            prev.type = dS.type; prev.num = dS.num; prev.swz = alpha ? SWZ_AAAA : SWZ_RGBA; prev.mod = 0;
            s3[0] = cd_first ? A : C; s3[1] = cd_first ? B : D; s3[2] = prev;
            if (!emit(c, OP_MAD, &dS, s3, 3)) return 0;
        }
    }
    if (!alpha && (fl & 0xC0)) {
        /* blue-to-alpha: the product's blue also goes to the register's .a
         * (the alpha portion's own writes still come after) */
        Src b;
        Dst a;
        if ((fl & 0x80) && dab) {
            b.type = dAB.type; b.num = dAB.num; b.swz = SWZ_BBBB; b.mod = 0;
            a = dAB; a.mask = M_A; a.shift = 0;
            if (!emit(c, OP_MOV, &a, &b, 1)) return 0;
            c->b2a = 1;
        }
        if ((fl & 0x40) && dcd) {
            b.type = dCD.type; b.num = dCD.num; b.swz = SWZ_BBBB; b.mod = 0;
            a = dCD; a.mask = M_A; a.shift = 0;
            if (!emit(c, OP_MOV, &a, &b, 1)) return 0;
            c->b2a = 1;
        }
    }
    *count = c->n - start;
    return 1;
}

/* Does any instruction in [a, a+na) write a register (component group
 * `mask`) that an instruction in [b, b+nb) reads with component sel? */
static int clobbers(const Ctx *c, uint32_t a, uint32_t na, uint32_t b, uint32_t nb, int reads_alpha_of_rgb)
{
    uint32_t i, j, k;
    for (i = a; i < a + na; i++)
        for (j = b; j < b + nb; j++)
            for (k = 0; k < c->ins[j].ns; k++) {
                const Src *s = &c->ins[j].s[k];
                if (!same_reg(&c->ins[i].d, s))
                    continue;
                if (reads_alpha_of_rgb ? (s->swz == SWZ_BBBB || s->swz == SWZ_RGBA)
                                       : (s->swz == SWZ_AAAA))
                    return 1;
            }
    return 0;
}

static int stage(Ctx *c, uint32_t s)
{
    uint32_t r0, rn, a0, an;
    Ins tmp[40];
    c->stage = s;
    c->b2a = 0;
    if (!portion(c, c->rc->color_icw[s], c->rc->color_ocw[s], 0, &r0, &rn))
        return 0;
    if (!portion(c, c->rc->alpha_icw[s], c->rc->alpha_ocw[s], 1, &a0, &an))
        return 0;
    if (c->b2a) {
        if (an && clobbers(c, r0, rn, a0, an, 0))
            return fail(c, "blue-to-alpha read by the alpha portion");
        return 1;                               /* RGB (with its .a copies) first */
    }
    if (rn == 1 && an == 1 && c->ins[r0].op != OP_DP3) {
        c->ins[a0].coissue = 1;                 /* both read before either writes */
        return 1;
    }
    /* Sequential: the RGB portion first unless it writes what the alpha
     * portion reads (.b), then alpha first unless that clobbers RGB's .a reads. */
    if (rn && an && clobbers(c, r0, rn, a0, an, 1)) {
        if (clobbers(c, a0, an, r0, rn, 0))
            return fail(c, "RGB and alpha portions clobber each other");
        memcpy(tmp, &c->ins[r0], rn * sizeof(Ins));
        memmove(&c->ins[r0], &c->ins[a0], an * sizeof(Ins));
        memcpy(&c->ins[r0 + an], tmp, rn * sizeof(Ins));
    }
    return 1;
}

static int final_combiner(Ctx *c)
{
    uint32_t f0 = c->rc->final0, f1 = c->rc->final1, fflags = f1 & 0xFF;
    Src A, B, C, D, G, E, F, s3[3];
    Dst d;
    int uses_sum = 0, uses_ef = 0, k, mix_r1 = 0;
    uint32_t bytes[5] = { f0 >> 24, f0 >> 16, f0 >> 8, f0, f1 >> 8 };

    c->final = 1;
    for (k = 0; k < 5; k++) {
        uint32_t reg = bytes[k] & 0xF;
        if (reg == 14) uses_sum = 1;
        if (reg == 15) uses_ef = 1;
        if (reg == 13 && (uses_sum || uses_ef))
            return fail(c, "final combiner reads r1 and a special");
    }
    if (uses_sum && uses_ef)
        return fail(c, "final combiner uses both sum and EF");
    for (k = 0; k < 5; k++)
        if ((bytes[k] & 0xF) == 13 && (uses_sum || uses_ef))
            return fail(c, "final combiner reads r1 and a special");
    if (uses_ef) {
        if (!src_of(c, f1 >> 24, 0, &E) || !src_of(c, f1 >> 16, 0, &F))
            return 0;
        d.type = RT_TEMP; d.num = 1; d.mask = M_RGB; d.shift = 0; d.sat = 0;
        s3[0] = E; s3[1] = F;
        if (!emit(c, OP_MUL, &d, s3, 2)) return 0;
    } else if (uses_sum) {
        s3[0].type = RT_INPUT; s3[0].num = 1; s3[0].swz = SWZ_RGBA;
        s3[0].mod = (fflags & 0x40) ? MOD_COMP : 0;
        s3[1].type = RT_TEMP; s3[1].num = 0; s3[1].swz = SWZ_RGBA;
        s3[1].mod = (fflags & 0x20) ? MOD_COMP : 0;
        if (!(c->written & 1u)) c->need_r0_init = 1;
        d.type = RT_TEMP; d.num = 1; d.mask = M_RGB; d.shift = 0; d.sat = (fflags & 0x80) ? 1 : 0;
        if (!emit(c, OP_ADD, &d, s3, 2)) return 0;
    }
    if (!src_of(c, bytes[0], 0, &A) || !src_of(c, bytes[1], 0, &B) || !src_of(c, bytes[2], 0, &C)
        || !src_of(c, bytes[3], 0, &D) || !src_of(c, bytes[4], 1, &G))
        return 0;
    G.swz = (bytes[4] & 0x10) ? SWZ_AAAA : SWZ_BBBB;
    {
        /* D on r0 would read the mix instead of r0: mix into r1 when free. */
        int d_r0 = D.type == RT_TEMP && D.num == 0
                   && !((bytes[3] & 0xF) == 0 && ((bytes[3] >> 5) & 7) == 0);
        int r1_free = !uses_sum && !uses_ef;
        for (k = 0; k < 5; k++)
            if ((bytes[k] & 0xF) == 13)
                r1_free = 0;
        mix_r1 = d_r0 && r1_free;
    }
    d.type = RT_TEMP; d.num = mix_r1 ? 1 : 0; d.shift = 0; d.sat = 0;
    d.mask = M_RGB;
    s3[0] = A; s3[1] = B; s3[2] = C;
    if (!emit(c, OP_LRP, &d, s3, 3)) return 0;
    d.num = 0;
    d.mask = M_A;
    if (!emit(c, OP_MOV, &d, &G, 1)) return 0;
    c->ins[c->n - 1].coissue = 1;
    if (!((bytes[3] & 0xF) == 0 && ((bytes[3] >> 5) & 7) == 0)) {
        Src r;
        if (D.type == RT_TEMP && D.num == 0 && !mix_r1)
            return fail(c, "final D reads r0");
        r.type = RT_TEMP; r.num = mix_r1 ? 1 : 0; r.swz = SWZ_RGBA; r.mod = 0;
        d.mask = M_RGB;
        s3[0] = r; s3[1] = D;
        if (!emit(c, OP_ADD, &d, s3, 2)) return 0;
    }
    c->written |= 3u;
    return 1;
}

static uint32_t tok_dst(const Dst *d)
{
    return 0x80000000u | regtype(d->type) | (d->mask << 16) | ((d->shift & 0xF) << 24)
         | (d->sat ? (1u << 20) : 0u) | d->num;
}

static uint32_t tok_src(const Src *s)
{
    return 0x80000000u | regtype(s->type) | s->num | (s->swz << 16) | (s->mod << 24);
}

uint32_t nv2a_ps11_translate(const Nv2aCombiner *rc, uint32_t *tok, uint32_t cap,
                             Nv2aPs11Info *info)
{
    static Ctx c;
    uint32_t i, s, n = 0, stages = rc->control & 0xFF, arith = 0;

    memset(info, 0, sizeof *info);
    memset(&c, 0, sizeof c);
    c.rc = rc;
    c.info = info;
    c.vmap[0] = c.vmap[1] = -1;
    if (stages > 8)
        stages = 8;
    for (i = 0; i < 4; i++) {
        uint32_t mode = (rc->stage_program >> (5 * i)) & 0x1F;
        if (mode == 1 || mode == 2 || mode == 3)
            info->textures |= 1u << i;
        else if (mode == 4)
            info->texcoords |= 1u << i;
        else if (mode != 0) {
            info->fail = "texture stage mode";
            return 0;
        }
    }
    for (s = 0; s < stages; s++)
        if (!stage(&c, s))
            return 0;
    if (rc->final0 || rc->final1) {
        if (!final_combiner(&c))
            return 0;
    } else if ((c.written & 3u) != 3u) {
        if (!(c.written & 1u) || !(c.written & 2u))
            c.need_r0_init = 1;                 /* r0 as the output: its start */
    }
    if (info->fail)
        return 0;

#define PUT(t) do { if (n < cap) tok[n++] = (t); else { info->fail = "token buffer"; return 0; } } while (0)
    PUT(TOK_PS_1_1);
    for (i = 0; i < 4; i++)
        if ((info->textures | info->texcoords) & (1u << i)) {
            Dst t;
            t.type = RT_TEXTURE; t.num = i; t.mask = M_ALL; t.shift = 0; t.sat = 0;
            PUT(info->textures & (1u << i) ? OP_TEX : OP_TEXCOORD);
            PUT(tok_dst(&t));
        }
    /* r0 starts as (0, 0, 0, t0.a) -- (0, 0, 0, 1) with stage 0 off -- and
     * r1 as zero, as the combiners see them; ps_1_1 cannot read an unwritten
     * temp. */
    if (c.need_r0_init || c.need_r1_init) {
        int z = add_const(&c, 0, 0, 0, 0), one = add_const(&c, 0, 0, 0, 1);
        Dst d;
        Src src;
        if (z < 0 || one < 0)
            return 0;
        d.shift = 0; d.sat = 0; d.type = RT_TEMP;
        if (c.need_r0_init) {
            d.num = 0; d.mask = M_RGB;
            src.type = RT_CONST; src.num = (uint32_t)z; src.swz = SWZ_RGBA; src.mod = 0;
            PUT(OP_MOV); PUT(tok_dst(&d)); PUT(tok_src(&src));
            d.mask = M_A;
            if (info->textures & 1u) { src.type = RT_TEXTURE; src.num = 0; }
            else { src.type = RT_CONST; src.num = (uint32_t)one; }
            src.swz = SWZ_AAAA;
            PUT(OP_MOV | COISSUE); PUT(tok_dst(&d)); PUT(tok_src(&src));
            arith++;
        }
        if (c.need_r1_init) {
            d.num = 1; d.mask = M_ALL;
            src.type = RT_CONST; src.num = (uint32_t)z; src.swz = SWZ_RGBA; src.mod = 0;
            PUT(OP_MOV); PUT(tok_dst(&d)); PUT(tok_src(&src));
            arith++;
        }
    }
    for (i = 0; i < c.n; i++) {
        const Ins *in = &c.ins[i];
        uint32_t k;
        PUT(in->op | (in->coissue ? COISSUE : 0u));
        PUT(tok_dst(&in->d));
        for (k = 0; k < in->ns; k++)
            PUT(tok_src(&in->s[k]));
        if (!in->coissue)
            arith++;
    }
    PUT(TOK_END);
#undef PUT
    info->instructions = arith;
    if (arith > 8) {
        info->fail = "more than 8 arithmetic instructions";
        return 0;
    }
    info->ntok = n;
    return n;
}
