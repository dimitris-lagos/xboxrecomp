/*
 * NV2A vertex program -> Direct3D 9 vs_1_1 shader tokens. See nv2a_d3d9_vs11.h.
 *
 * Instruction fields are read at the positions the interpreter and the HLSL
 * translator use (src/kernel/nv2a_vsh_interp.c, nv2a_vsh_hlsl.c): (dword,
 * lowest bit, width). The token format is the documented D3D9 shader
 * bytecode: a version token, then per instruction an opcode token followed by
 * a destination and source parameter tokens, then the end token.
 */
#include "nv2a_d3d9_vs11.h"

#include <string.h>

/* ---- D3D9 shader token encoding ---------------------------------------- */

#define TOK_VS_1_1  0xFFFE0101u
#define TOK_END     0x0000FFFFu

enum {                      /* D3DSIO_* opcodes used here */
    OP_MOV = 1, OP_ADD = 2, OP_MAD = 4, OP_MUL = 5, OP_RCP = 6, OP_RSQ = 7,
    OP_DP3 = 8, OP_DP4 = 9, OP_MIN = 10, OP_MAX = 11, OP_SLT = 12, OP_SGE = 13,
    OP_LIT = 16, OP_DST = 17, OP_DCL = 31, OP_EXPP = 78, OP_LOGP = 79
};

enum {                      /* D3DSPR_* register types */
    RT_TEMP = 0, RT_INPUT = 1, RT_CONST = 2, RT_ADDR = 3, RT_RASTOUT = 4,
    RT_ATTROUT = 5, RT_TEXCRDOUT = 6
};

static uint32_t regtype(uint32_t t)
{
    return ((t << 28) & 0x70000000u) | ((t << 8) & 0x00001800u);
}

/* ---- program fields ------------------------------------------------------ */

static uint32_t field(const uint32_t *ins, int dw, int lo, int width)
{
    return (ins[dw] >> lo) & ((1u << width) - 1u);
}

/* NV2A write mask (x=8 y=4 z=2 w=1) to D3D9's (x=1 y=2 z=4 w=8). */
static uint32_t d3d_mask(uint32_t m)
{
    return ((m >> 3) & 1) | ((m >> 1) & 2) | ((m << 1) & 4) | ((m << 3) & 8);
}

typedef struct {
    uint32_t type, num, swz, neg;   /* swz: D3D order, 2 bits per x y z w;
                                     * neg bit 0 negates, bit 1 (SRC_REL) reads
                                     * c[a0.x + num] */
} Src;

typedef struct {
    uint32_t type, num, mask;       /* mask: D3D order */
} Dst;

/* What a slot reads and writes: R0-R12 and the outputs kept in a temporary
 * until the epilogue. */
enum { TEMP_POS = 12, TEMP_T0 = 13, TEMP_FOG = 14, TEMP_T1 = 15, TEMPS = 18 };

typedef struct {
    uint32_t     *tok;
    uint32_t      cap, n, instr;
    int           overflow;
    int           tmap[TEMPS];      /* after the program: R12, staged outputs -> D3D9 r# */
    int           rmap[TEMPS];         /* this slot: NV2A R0..R12, oT0 staging -> r# read */
    int           wmap[TEMPS];         /* this slot: ... -> r# written */
    uint32_t      taken;            /* D3D9 temps in use */
    int           s_tex;            /* oT0 staging, -1 when oT0 is direct */
    uint32_t      staged;           /* bit i: temp i (TEMP_FOG up) stages an output */
    uint32_t      w_one;            /* D3D9 temps whose w starts as 1: a staged oT the
                                     * program leaves part of */
    int           scratch[4];       /* scratch temps, taken per slot */
    uint32_t      busy;             /* D3D9 temps holding live values in this slot */
    int           cidx[192];        /* NV2A constant -> D3D9 c#, -1 unused */
    uint32_t      slot_busy[136];   /* per program slot: D3D9 temps live in it */
    int8_t        rreg[136][TEMPS];    /* per slot: rmap */
    int8_t        wreg[136][TEMPS];    /* per slot: wmap */
    Nv2aVs11Info *info;
    uint32_t      flags;            /* NV2A_VS11_* */
} Ctx;

static void put(Ctx *c, uint32_t t)
{
    if (c->n < c->cap)
        c->tok[c->n++] = t;
    else
        c->overflow = 1;
}

/* Scratch register k (0..3) of the current slot: a temp no live value holds
 * in this slot and no other scratch of it took; -1 when none is left. */
static int scratch(Ctx *c, int k)
{
    if (c->scratch[k] < 0) {
        uint32_t used = c->busy;
        int r, j;
        for (j = 0; j < 4; j++)
            if (c->scratch[j] >= 0)
                used |= 1u << c->scratch[j];
        for (r = 0; r < 12; r++)
            if (!(used & (1u << r))) {
                c->scratch[k] = r;
                break;
            }
    }
    if (c->scratch[k] < 0 && !c->info->fail)
        c->info->fail = "no free temporary for a scratch register";
    return c->scratch[k];
}

static uint32_t tok_dst(const Dst *d)
{
    return 0x80000000u | regtype(d->type) | (d->mask << 16) | d->num;
}

#define SRC_REL 2u

static uint32_t tok_src(const Src *s)
{
    return 0x80000000u | regtype(s->type) | s->num | (s->swz << 16)
         | ((s->neg & 1u) ? (1u << 24) : 0u) | ((s->neg & SRC_REL) ? (1u << 13) : 0u);
}

static void instr(Ctx *c, uint32_t op, const Dst *d, const Src *s, int ns)
{
    int i;
    put(c, op);
    put(c, tok_dst(d));
    for (i = 0; i < ns; i++)
        put(c, tok_src(&s[i]));
    c->instr++;
}

static Src temp_src(int r, uint32_t swz)
{
    Src s;
    s.type = RT_TEMP; s.num = (uint32_t)r; s.swz = swz; s.neg = 0;
    return s;
}

static Dst temp_dst(int r, uint32_t mask)
{
    Dst d;
    d.type = RT_TEMP; d.num = (uint32_t)r; d.mask = mask;
    return d;
}

#define SWZ_XYZW 0xE4u                         /* x y z w */
static uint32_t swz_rep(uint32_t comp) { return comp * 0x55u; }

/* Source operand A (0), B (1) or C (2), mapped to D3D9 registers. */
static Src src_of(Ctx *c, const uint32_t *ins, int which)
{
    uint32_t neg, swz, mux, reg;
    Src s;

    if (which == 0) {
        neg = field(ins, 1, 8, 1); swz = field(ins, 1, 0, 8);
        mux = field(ins, 2, 26, 2); reg = field(ins, 2, 28, 4);
    } else if (which == 1) {
        neg = field(ins, 2, 25, 1); swz = field(ins, 2, 17, 8);
        mux = field(ins, 2, 11, 2); reg = field(ins, 2, 13, 4);
    } else {
        neg = field(ins, 2, 10, 1); swz = field(ins, 2, 2, 8);
        mux = field(ins, 3, 28, 2);
        reg = (field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2);
    }
    /* NV2A x select in bits 7-6 ... w in 1-0; D3D x in bits 1-0. */
    s.swz = ((swz >> 6) & 3) | (((swz >> 4) & 3) << 2) | (((swz >> 2) & 3) << 4)
          | ((swz & 3) << 6);
    s.neg = neg;
    if (mux == 1) {
        s.type = RT_TEMP;
        s.num = (uint32_t)c->rmap[reg <= 12 ? reg : 0u];   /* 13-15 read R0 */
    } else if (mux == 2) {
        s.type = RT_INPUT;
        s.num = field(ins, 1, 9, 4);
    } else {
        uint32_t ci = field(ins, 1, 13, 8);
        s.type = RT_CONST;
        s.num = (uint32_t)c->cidx[ci < 192 ? ci : 0u];
        if (field(ins, 3, 1, 1))
            s.neg |= SRC_REL;           /* c[a0.x + ci]: an offset into the window */
    }
    return s;
}

static int src_reads_temp(const Src *s, int n, uint32_t type, uint32_t num)
{
    int i;
    for (i = 0; i < n; i++)
        if (s[i].type == type && s[i].num == num)
            return 1;
    return 0;
}

/* vs_1_1 reads at most one constant and one input register per instruction:
 * copy the others into scratch registers first (before the slot writes). */
static void fix_ports(Ctx *c, Src *s, int ns, int *next_scratch)
{
    int i, j;
    for (i = 1; i < ns; i++) {
        for (j = 0; j < i; j++) {
            if ((s[i].type == RT_CONST || s[i].type == RT_INPUT)
                && s[j].type == s[i].type
                && (s[j].num != s[i].num || (s[j].neg & SRC_REL) != (s[i].neg & SRC_REL))) {
                int r = scratch(c, (*next_scratch)++ & 3);
                Dst d;
                Src m = s[i];
                if (r < 0)
                    return;
                m.swz = SWZ_XYZW;
                m.neg &= SRC_REL;
                d = temp_dst(r, 0xF);
                instr(c, OP_MOV, &d, &m, 1);
                s[i].type = RT_TEMP;
                s[i].num = (uint32_t)r;
                break;
            }
        }
    }
}

/* Write one operation's result to every destination in d[], reading s[].
 * A destination that is also a source goes last; two of them go through a
 * scratch register. */
static void op_to(Ctx *c, uint32_t op, const Src *s, int ns, Dst *d, int nd, int scr)
{
    int i, hazards = 0;
    for (i = 0; i < nd; i++)
        if (d[i].type == RT_TEMP && src_reads_temp(s, ns, RT_TEMP, d[i].num))
            hazards++;
    if (hazards > 1) {
        int r = scratch(c, scr);
        Dst t;
        if (r < 0)
            return;
        t = temp_dst(r, 0xF);
        instr(c, op, &t, s, ns);
        for (i = 0; i < nd; i++) {
            Src m = temp_src(r, SWZ_XYZW);
            instr(c, OP_MOV, &d[i], &m, 1);
        }
        return;
    }
    for (i = 0; i < nd; i++)
        if (!(d[i].type == RT_TEMP && src_reads_temp(s, ns, RT_TEMP, d[i].num)))
            instr(c, op, &d[i], s, ns);
    for (i = 0; i < nd; i++)
        if (d[i].type == RT_TEMP && src_reads_temp(s, ns, RT_TEMP, d[i].num))
            instr(c, op, &d[i], s, ns);
}

/* Add a destination, merging masks with an earlier one on the same register. */
static void add_dst(Dst *d, int *nd, uint32_t type, uint32_t num, uint32_t mask)
{
    int i;
    if (!mask)
        return;
    for (i = 0; i < *nd; i++)
        if (d[i].type == type && d[i].num == num) {
            d[i].mask |= mask;
            return;
        }
    d[*nd].type = type; d[*nd].num = num; d[*nd].mask = mask;
    (*nd)++;
}

/* An NV2A output register as a destination (oPos and oT0 are staged). */
static void add_output(Ctx *c, Dst *d, int *nd, uint32_t oaddr, uint32_t mask)
{
    if (oaddr == 0)
        add_dst(d, nd, RT_TEMP, (uint32_t)c->wmap[12], mask);
    else if (oaddr == 3 || oaddr == 4)
        add_dst(d, nd, RT_ATTROUT, oaddr - 3, mask);
    else if (oaddr == 5 && (c->staged & (1u << TEMP_FOG))) {
        add_dst(d, nd, RT_TEMP, (uint32_t)c->wmap[TEMP_FOG], mask & 1);
    }
    else if (oaddr == 5 && (mask & 1)) {
        /* oFog.x; Direct3D 9 refuses a vs_1_1 shader that writes less than
         * the whole of oFog, of which it reads x */
        add_dst(d, nd, RT_RASTOUT, 1, c->flags & NV2A_VS11_GL_DEPTH ? 1 : 0xF);
        if (c->flags & NV2A_VS11_PS2X)
            add_dst(d, nd, RT_TEXCRDOUT, 4, 1);
    }
    else if (oaddr == 9 && c->s_tex >= 0)
        add_dst(d, nd, RT_TEMP, (uint32_t)c->wmap[13], mask);
    else if (oaddr >= 10 && oaddr <= 12 && (c->staged & (1u << (TEMP_T1 + oaddr - 10))))
        add_dst(d, nd, RT_TEMP, (uint32_t)c->wmap[TEMP_T1 + oaddr - 10], mask);
    else if (oaddr >= 9 && oaddr <= 12)
        add_dst(d, nd, RT_TEXCRDOUT, oaddr - 9, mask);
    /* o[1], o[2], o[6..8]: point size and back colours, dropped as the
     * interpreter drops them. */
}

static int dsts_write_temp(const Dst *d, int nd, const Src *s, int ns)
{
    int i;
    for (i = 0; i < nd; i++)
        if (d[i].type == RT_TEMP && src_reads_temp(s, ns, RT_TEMP, d[i].num))
            return 1;
    return 0;
}

static void emit_mac(Ctx *c, uint32_t mac, Src *A, Src *B, Src *C, Dst *d, int nd)
{
    Src s[3];
    int ns = 0, k = 1;

    switch (mac) {
    case 2: case 5: case 7: case 8: case 9: case 10: case 11: case 12: case 6:
        s[0] = *A; s[1] = *B; ns = 2; break;
    case 3:  s[0] = *A; s[1] = *C; ns = 2; break;
    case 4:  s[0] = *A; s[1] = *B; s[2] = *C; ns = 3; break;
    default: s[0] = *A; ns = 1; break;                   /* 1, 13, 14, 15 */
    }
    fix_ports(c, s, ns, &k);
    if (mac == 13) {                                     /* ARL: a0.x = floor(A.x) */
        Dst a;
        a.type = RT_ADDR; a.num = 0; a.mask = 1;
        instr(c, OP_MOV, &a, s, 1);
        return;
    }
    if (!nd)
        return;
    if (mac == 6) {                                      /* DPH = dp3(A, B) + B.w */
        int r = scratch(c, 3);
        Dst t;
        Src add[2];
        if (r < 0)
            return;
        t = temp_dst(r, 1);
        instr(c, OP_DP3, &t, s, 2);
        add[0] = temp_src(r, swz_rep(0));
        add[1] = s[1];
        add[1].swz = swz_rep((s[1].swz >> 6) & 3);
        instr(c, OP_ADD, &t, add, 2);
        add[0] = temp_src(r, swz_rep(0));
        op_to(c, OP_MOV, add, 1, d, nd, 3);
        return;
    }
    {
        static const uint32_t ops[16] = {
            0, OP_MOV, OP_MUL, OP_ADD, OP_MAD, OP_DP3, 0, OP_DP4,
            OP_DST, OP_MIN, OP_MAX, OP_SLT, OP_SGE, 0, OP_MOV, OP_MOV
        };
        op_to(c, ops[mac], s, ns, d, nd, 2);
    }
}

static void emit_ilu(Ctx *c, uint32_t ilu, const Src *C, Dst *d, int nd)
{
    Src s = *C;
    uint32_t op;

    if (!nd)
        return;
    switch (ilu) {
    case 1:  op = OP_MOV; break;
    case 2:  case 3: op = OP_RCP; break;                 /* RCC: unclamped rcp */
    case 4:  op = OP_RSQ; break;
    case 5:  op = OP_EXPP; break;
    case 6:  op = OP_LOGP; break;
    case 7:  op = OP_LIT; break;
    default: return;
    }
    if (op != OP_MOV && op != OP_LIT)
        s.swz = swz_rep(s.swz & 3);                      /* the scalar is C.x */
    op_to(c, op, &s, 1, d, nd, 2);
}

static void emit_slot(Ctx *c, const uint32_t *ins)
{
    uint32_t mac = field(ins, 1, 21, 4), ilu = field(ins, 1, 25, 3);
    uint32_t mac_mask = field(ins, 3, 24, 4), ilu_mask = field(ins, 3, 16, 4);
    uint32_t tdst = field(ins, 3, 20, 4);
    uint32_t omask = field(ins, 3, 12, 4), oaddr = field(ins, 3, 3, 8);
    int out_ilu = (int)field(ins, 3, 2, 1);
    Src A = src_of(c, ins, 0), B = src_of(c, ins, 1), C = src_of(c, ins, 2);
    Dst md[4], id[4];
    int nm = 0, ni = 0;

    if (mac && mac != 13 && tdst <= 12)
        add_dst(md, &nm, RT_TEMP, (uint32_t)c->wmap[tdst], d3d_mask(mac_mask));
    if (ilu) {
        uint32_t t = mac ? 1u : tdst;                    /* paired: ILU writes R1 */
        if (t <= 12)
            add_dst(id, &ni, RT_TEMP, (uint32_t)c->wmap[t], d3d_mask(ilu_mask));
    }
    if (omask && field(ins, 3, 11, 1)) {
        if (out_ilu && ilu)
            add_output(c, id, &ni, oaddr, d3d_mask(omask));
        else if (!out_ilu && mac)
            add_output(c, md, &nm, oaddr, d3d_mask(omask));
    }

    if (!ilu) {
        if (mac)
            emit_mac(c, mac, &A, &B, &C, md, nm);
        return;
    }
    if (!mac) {
        emit_ilu(c, ilu, &C, id, ni);
        return;
    }
    {
        /* Both units read their sources before either writes. */
        Src macsrc[3] = { A, B, C };
        int ilu_clobbers_mac = dsts_write_temp(id, ni, macsrc, 3);
        int mac_clobbers_ilu = dsts_write_temp(md, nm, &C, 1);
        if (ilu_clobbers_mac && mac_clobbers_ilu) {
            int r = scratch(c, 0), i;
            Dst t;
            if (r < 0)
                return;
            t = temp_dst(r, 0xF);
            emit_ilu(c, ilu, &C, &t, 1);
            emit_mac(c, mac, &A, &B, &C, md, nm);
            for (i = 0; i < ni; i++) {
                Src m = temp_src(r, SWZ_XYZW);
                instr(c, OP_MOV, &id[i], &m, 1);
            }
        } else if (mac_clobbers_ilu) {
            emit_ilu(c, ilu, &C, id, ni);
            emit_mac(c, mac, &A, &B, &C, md, nm);
        } else {
            emit_mac(c, mac, &A, &B, &C, md, nm);
            emit_ilu(c, ilu, &C, id, ni);
        }
    }
}

uint32_t nv2a_vs11_hash(const uint32_t (*program)[4], uint32_t slots, uint32_t start)
{
    uint32_t s, h = 2166136261u;
    int w;
    for (s = start; s < slots; s++) {
        for (w = 0; w < 4; w++)
            h = (h ^ program[s][w]) * 16777619u;
        if (field(program[s], 3, 0, 1))
            return (h ^ start) * 16777619u;
    }
    return 0;
}

/* Which of A (1), B (2), C (4) a slot's MAC and ILU operations read. */
static uint32_t srcs_read(uint32_t mac, uint32_t ilu)
{
    uint32_t m = 0;
    switch (mac) {
    case 0:  break;
    case 3:  m = 1 | 4; break;
    case 4:  m = 1 | 2 | 4; break;
    case 1: case 13: case 14: case 15: m = 1; break;
    default: m = 1 | 2; break;
    }
    if (ilu)
        m |= 4;
    return m;
}

/* The components (x=1 y=2 z=4 w=8) of the register a slot's source w
 * (A 0, B 1, C 2) reads: the lanes its operation uses, through the swizzle. */
static uint32_t src_comps(const uint32_t *ins, int w)
{
    uint32_t mac = field(ins, 1, 21, 4), ilu = field(ins, 1, 25, 3);
    uint32_t mm = d3d_mask(field(ins, 3, 24, 4)), im = d3d_mask(field(ins, 3, 16, 4));
    uint32_t om = field(ins, 3, 11, 1) ? d3d_mask(field(ins, 3, 12, 4)) : 0;
    int out_ilu = (int)field(ins, 3, 2, 1);
    uint32_t lanes = 0, swz, comps = 0, q;

    if (mac && (w == 0 || w == 1 || (w == 2 && (mac == 3 || mac == 4)))) {
        uint32_t dl = mm | (out_ilu ? 0 : om);
        switch (mac) {
        case 5:  lanes = 7; break;                          /* dp3 */
        case 6:  lanes = w == 0 ? 7 : 0xF; break;           /* dph */
        case 7:  lanes = 0xF; break;                        /* dp4 */
        case 8:  lanes = w == 0 ? 6 : 0xA; break;           /* dst: A.yz, B.yw */
        case 13: lanes = 1; break;                          /* arl */
        default: lanes = dl; break;                         /* per component */
        }
    }
    if (ilu && w == 2) {
        uint32_t dl = im | (out_ilu ? om : 0);
        if (ilu == 1) lanes |= dl;                          /* mov */
        else if (ilu == 7) lanes |= 0xB;                    /* lit: x y w */
        else lanes |= 1;                                    /* scalar: C.x */
    }
    swz = w == 0 ? field(ins, 1, 0, 8) : w == 1 ? field(ins, 2, 17, 8) : field(ins, 2, 2, 8);
    for (q = 0; q < 4; q++)
        if (lanes & (1u << q))
            comps |= 1u << ((swz >> (6 - 2 * q)) & 3);
    return comps;
}

void nv2a_vs11_usage(uint32_t n, uint32_t *usage, uint32_t *index)
{
    /* v0-v7 as TEXCOORD0-7, the rest as usages vs_1_1 accepts as float4:
     * POSITION, NORMAL, COLOR0, COLOR1, TANGENT, BINORMAL, BLENDWEIGHT,
     * BLENDINDICES (D3DDECLUSAGE_* numbers). */
    static const uint32_t hi[8][2] = {
        { 0, 0 }, { 3, 0 }, { 10, 0 }, { 10, 1 }, { 6, 0 }, { 7, 0 }, { 1, 0 }, { 2, 0 }
    };
    if (n < 8) {
        *usage = 5;
        *index = n;
    } else {
        *usage = hi[(n - 8) & 7][0];
        *index = hi[(n - 8) & 7][1];
    }
}

uint32_t nv2a_vs11_translate(const uint32_t (*program)[4], uint32_t slots,
                             uint32_t start, uint32_t *tok, uint32_t cap,
                             Nv2aVs11Info *info)
{
    return nv2a_vs11_translate_ex(program, slots, start, tok, cap, info, 0);
}

uint32_t nv2a_vs11_translate_ex(const uint32_t (*program)[4], uint32_t slots,
                                uint32_t start, uint32_t *tok, uint32_t cap,
                                Nv2aVs11Info *info, uint32_t flags)
{
    Ctx c;
    uint32_t s, end = 0, h = 2166136261u, used_temps = 0, writes_t0 = 0;
    uint32_t rel_lo = 192, rel_hi = 0, nused = 0, owr[13] = { 0 };
    uint8_t used_order[192];
    uint32_t most = 93;                 /* constants for the program */
    int i, found = 0;

    memset(info, 0, sizeof *info);
    memset(&c, 0, sizeof c);
    c.tok = tok; c.cap = cap; c.info = info; c.s_tex = -1; c.flags = flags;
    for (i = 0; i < 4; i++) c.scratch[i] = -1;
    for (i = 0; i < 192; i++) c.cidx[i] = -1;

    if (flags & NV2A_VS11_PS1X) {
        most--;
        for (i = 1; i < 4; i++)
            most -= (flags & NV2A_VS11_SCALE(i)) != 0;
    }

    /* Pass 1: length, temps, constants, inputs, and what cannot be held. */
    for (s = start; s < slots; s++) {
        const uint32_t *ins = program[s];
        int w;
        for (w = 0; w < 4; w++)
            h = (h ^ ins[w]) * 16777619u;
        for (w = 0; w < 3; w++) {
            if (!(srcs_read(field(ins, 1, 21, 4), field(ins, 1, 25, 3)) & (1u << w)))
                continue;               /* a field the slot's operations do not read */
            uint32_t mux = w == 0 ? field(ins, 2, 26, 2) : w == 1 ? field(ins, 2, 11, 2)
                                                                  : field(ins, 3, 28, 2);
            uint32_t reg = w == 0 ? field(ins, 2, 28, 4) : w == 1 ? field(ins, 2, 13, 4)
                         : (field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2);
            if (mux == 1) {
                used_temps |= 1u << (reg <= 12 ? reg : 0u);
            } else if (mux == 2) {
                info->inputs |= 1u << field(ins, 1, 9, 4);
            } else {
                uint32_t ci = field(ins, 1, 13, 8);
                if (ci >= 192) ci = 0;
                if (field(ins, 3, 1, 1)) {
                    if (ci < rel_lo) rel_lo = ci;
                    if (ci > rel_hi) rel_hi = ci;
                } else if (c.cidx[ci] == -1) {
                    c.cidx[ci] = -2;                    /* read; mapped below */
                    used_order[nused++] = (uint8_t)ci;
                }
            }
        }
        {
            uint32_t mac = field(ins, 1, 21, 4), ilu = field(ins, 1, 25, 3);
            uint32_t tdst = field(ins, 3, 20, 4);
            if (mac && mac != 13 && field(ins, 3, 24, 4) && tdst <= 12)
                used_temps |= 1u << tdst;
            if (ilu && field(ins, 3, 16, 4) && (mac ? 1u : tdst) <= 12)
                used_temps |= 1u << (mac ? 1u : tdst);
            if (field(ins, 3, 12, 4)) {
                if (!field(ins, 3, 11, 1)) {
                    info->fail = "constant writes";
                    return 0;
                }
                if (field(ins, 3, 3, 8) == 9)
                    writes_t0 = 1;
                if (field(ins, 3, 3, 8) < 13 && (field(ins, 3, 2, 1) ? ilu : mac))
                    owr[field(ins, 3, 3, 8)] |= d3d_mask(field(ins, 3, 12, 4));
            }
        }
        if (field(ins, 3, 0, 1)) {
            end = s;
            found = 1;
            break;
        }
    }
    if (!found) {
        info->fail = "no final instruction";
        return 0;
    }
    info->length = end - start + 1;
    info->hash = (h ^ start) * 16777619u;

    /* Constants. Relative reads c[a0.x + n] need the NV2A constants they can
     * reach in one run of D3D9 registers: a window from the lowest base read
     * relatively, as long as the other constants still fit, mapped to c0 up
     * (an index taken by a0 is not known before the draw; the window covers
     * every index the 93 registers can). The other constants follow in the
     * order first read. */
    if (rel_lo < 192) {
        uint32_t wlen = 192 - rel_lo < most ? 192 - rel_lo : most, k, outside;
        for (;; wlen--) {
            for (k = 0, outside = 0; k < nused; k++)
                if (used_order[k] < rel_lo || used_order[k] >= rel_lo + wlen)
                    outside++;
            if (wlen + outside <= most)
                break;
        }
        if (wlen < rel_hi - rel_lo + 1 || rel_hi - rel_lo > 63) {
            info->fail = "relative constant window does not fit";
            return 0;
        }
        for (k = 0; k < wlen; k++) {
            c.cidx[rel_lo + k] = (int)k;
            info->cmap[k] = (uint8_t)(rel_lo + k);
        }
        info->cmap_n = wlen;
        info->rel_lo = rel_lo;
        info->rel_n = wlen;
    }
    {
        uint32_t k;
        for (k = 0; k < nused; k++) {
            uint32_t ci = used_order[k];
            if (c.cidx[ci] >= 0)
                continue;                           /* inside the window */
            if (info->cmap_n >= most) {
                info->fail = "more than 93 constants";
                return 0;
            }
            c.cidx[ci] = (int)info->cmap_n;
            info->cmap[info->cmap_n++] = (uint8_t)ci;
        }
    }

    if (flags & NV2A_VS11_PS1X) {
        if (owr[5] & 1)
            c.staged |= 1u << TEMP_FOG;
        for (i = 1; i < 4; i++)
            if ((flags & NV2A_VS11_SCALE(i)) && owr[9 + i])
                c.staged |= 1u << (TEMP_T1 + i - 1);
    }

    /* Temps by value. Component liveness, backwards over the slots, splits
     * each NV2A temp (R0..R12; R12 is oPos, read back by the viewport code
     * Xbox D3D appends) and the oT0 staging register (index 13) into values:
     * a value starts where a write leaves none of the older components live
     * and ends at its last read. Values whose slot ranges do not overlap
     * share a D3D9 temp, so a slot reads a temp's old value and writes its
     * new one in different registers when both meet in it. A component read
     * before any write reads the NV2A's initial zero: that value starts in
     * the prologue, which zeroes its register. The epilogue reads R12 and
     * oT0 (slot len). */
    {
        enum { NT = TEMPS, NSEG = TEMPS * 137 };
        static uint8_t R[136][NT], W[136][NT], lout[136][NT];
        static int16_t rseg[136][NT], wseg[136][NT];
        static int16_t sf[NSEG], sl[NSEG], stemp[NSEG], sreg[NSEG], order[NSEG];
        static uint8_t szero[NSEG];
        uint8_t live[NT];
        int len = (int)(end - start + 1), t, nseg = 0, cur[NT], reg_end[12], si;
        (void)used_temps;
        if (len > 136) {
            info->fail = "more than 136 slots";
            return 0;
        }
        memset(R, 0, sizeof R);
        memset(W, 0, sizeof W);
        for (s = start; s <= end; s++) {
            const uint32_t *ins = program[s];
            int idx = (int)(s - start), w;
            uint32_t mac = field(ins, 1, 21, 4), ilu = field(ins, 1, 25, 3);
            uint32_t rd = srcs_read(mac, ilu);
            for (w = 0; w < 3; w++) {
                uint32_t mux, reg;
                if (!(rd & (1u << w)))
                    continue;
                mux = w == 0 ? field(ins, 2, 26, 2) : w == 1 ? field(ins, 2, 11, 2)
                                                             : field(ins, 3, 28, 2);
                if (mux != 1)
                    continue;
                reg = w == 0 ? field(ins, 2, 28, 4) : w == 1 ? field(ins, 2, 13, 4)
                    : (field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2);
                if (reg > 12) reg = 0;
                R[idx][reg] |= (uint8_t)src_comps(ins, w);
            }
            {
                uint32_t tdst = field(ins, 3, 20, 4), mm = field(ins, 3, 24, 4);
                uint32_t im = field(ins, 3, 16, 4), om = field(ins, 3, 12, 4);
                uint32_t oaddr = field(ins, 3, 3, 8);
                if (mac && mac != 13 && mm && tdst <= 12)
                    W[idx][tdst] |= (uint8_t)d3d_mask(mm);
                if (ilu && im && (mac ? 1u : tdst) <= 12)
                    W[idx][mac ? 1u : tdst] |= (uint8_t)d3d_mask(im);
                int st = oaddr == 0 ? TEMP_POS : oaddr == 9 && writes_t0 ? TEMP_T0
                       : oaddr == 5 ? TEMP_FOG : oaddr >= 10 && oaddr <= 12 ? TEMP_T1 + (int)oaddr - 10 : 0;
                if (st >= TEMP_FOG && !(c.staged & (1u << st)))
                    st = 0;
                if (om && field(ins, 3, 11, 1) && st) {
                    int out_ilu = (int)field(ins, 3, 2, 1);
                    if ((out_ilu && ilu) || (!out_ilu && mac))
                        W[idx][st] |= (uint8_t)(d3d_mask(om) & (st == TEMP_FOG ? 1u : 15u));
                }
            }
        }
        /* backwards: which components of each temp are live after each slot */
        memset(live, 0, sizeof live);
        live[12] = 0xF;
        if (writes_t0) live[TEMP_T0] = 0xF;
        for (t = TEMP_FOG; t < NT; t++)
            if (c.staged & (1u << t)) live[t] = t == TEMP_FOG ? 1 : 0xF;
        for (si = len - 1; si >= 0; si--)
            for (t = 0; t < NT; t++) {
                lout[si][t] = live[t];
                live[t] = (uint8_t)((live[t] & ~W[si][t]) | R[si][t]);
            }
        /* forwards: the values (segments) */
        for (t = 0; t < NT; t++) {
            cur[t] = -1;
            if (live[t]) {                       /* read before written: zero */
                cur[t] = nseg; sf[nseg] = -1; sl[nseg] = -1; stemp[nseg] = (int16_t)t;
                szero[nseg] = 1; nseg++;
            }
        }
        for (si = 0; si < len; si++)
            for (t = 0; t < NT; t++) {
                rseg[si][t] = (int16_t)cur[t];
                if (W[si][t] && (cur[t] < 0 || !(lout[si][t] & ~W[si][t]))) {
                    if (cur[t] >= 0 && R[si][t])
                        sl[cur[t]] = (int16_t)si;    /* the old value's last read */
                    cur[t] = nseg; sf[nseg] = (int16_t)si; sl[nseg] = (int16_t)si;
                    stemp[nseg] = (int16_t)t; szero[nseg] = 0; nseg++;
                }
                wseg[si][t] = (int16_t)cur[t];
                if (cur[t] >= 0 && (R[si][t] || W[si][t] || lout[si][t]))
                    sl[cur[t]] = (int16_t)si;
                if (!lout[si][t])
                    cur[t] = -1;
            }
        for (t = 12; t < NT; t++)                /* the epilogue's reads */
            if (cur[t] >= 0)
                sl[cur[t]] = (int16_t)len;
        /* registers: values by first slot, each into a temp free by then */
        for (si = 0; si < nseg; si++) {
            int j = si - 1, v = si;
            while (j >= 0 && sf[order[j]] > sf[v]) { order[j + 1] = order[j]; j--; }
            order[j + 1] = (int16_t)v;
        }
        for (i = 0; i < 12; i++)
            reg_end[i] = -3;
        for (si = 0; si < nseg; si++) {
            int v = order[si], r, q;
            for (r = 0; r < 12; r++)
                if (reg_end[r] < sf[v])
                    break;
            if (r == 12) {
                info->fail = stemp[v] == 12 ? "no free temporary for oPos"
                           : stemp[v] == 13 ? "no free temporary for oT0"
                                            : "more live values than vs_1_1 has temporaries";
                return 0;
            }
            reg_end[r] = sl[v];
            sreg[v] = (int16_t)r;
            if (szero[v])
                c.taken |= 1u << r;              /* zeroed in the prologue */
            if (szero[v] && stemp[v] >= TEMP_T0 && stemp[v] != TEMP_FOG)
                c.w_one |= 1u << r;
            for (q = sf[v] < 0 ? 0 : sf[v]; q <= sl[v] && q < len; q++)
                c.slot_busy[q] |= 1u << r;
        }
        for (si = 0; si < len; si++)
            for (t = 0; t < NT; t++) {
                c.rreg[si][t] = (int8_t)(rseg[si][t] >= 0 ? sreg[rseg[si][t]] : 0);
                c.wreg[si][t] = (int8_t)(wseg[si][t] >= 0 ? sreg[wseg[si][t]] : 0);
            }
        c.tmap[12] = cur[12] >= 0 ? sreg[cur[12]] : 0;
        for (t = TEMP_FOG; t < NT; t++)
            c.tmap[t] = cur[t] >= 0 ? sreg[cur[t]] : 0;
        c.s_tex = writes_t0 ? (cur[13] >= 0 ? sreg[cur[13]] : 0) : -1;
    }
    info->c_conv = info->cmap_n;
    info->c_tex = info->cmap_n + 2;
    info->c_fog = info->cmap_n + 3;

    /* Pass 2: tokens. */
    put(&c, TOK_VS_1_1);
    for (i = 0; i < 16; i++)
        if (info->inputs & (1u << i)) {
            uint32_t usage, index;
            Dst v;
            nv2a_vs11_usage((uint32_t)i, &usage, &index);
            v.type = RT_INPUT; v.num = (uint32_t)i; v.mask = 0xF;
            put(&c, OP_DCL);
            put(&c, 0x80000000u | usage | (index << 16));
            put(&c, tok_dst(&v));
        }
    {
        /* NV2A temps start at zero; D3D9 refuses to read one never written.
         * c[c_conv + 1].w is 0. */
        Src zero;
        zero.type = RT_CONST; zero.num = info->c_conv + 1; zero.swz = swz_rep(3); zero.neg = 0;
        for (i = 0; i < 12; i++)
            if (c.taken & (1u << i)) {
                Dst d = temp_dst(i, 0xF);
                instr(&c, OP_MOV, &d, &zero, 1);
            }
        for (i = 0; i < 12; i++) {
            /* an NV2A output starts as (0, 0, 0, 1): q of a program that
             * writes only s and t is 1 (c[c_tex].w is 1) */
            Dst d = temp_dst(i, 8);
            Src one;
            if (!(c.w_one & (1u << i)))
                continue;
            one.type = RT_CONST; one.num = info->c_tex; one.swz = swz_rep(3); one.neg = 0;
            instr(&c, OP_MOV, &d, &one, 1);
        }
        if (flags & (NV2A_VS11_PS2X | NV2A_VS11_PS1X)) {
            /* the outputs' initial (0, 0, 0, 1), where the program leaves any
             * of it: oD0, oD1, oT1-oT3 (oT0 when it writes none of it) and
             * the fog distance in oT4 */
            static const uint8_t from[] = { 3, 4, 9, 10, 11, 12, 5 };
            uint32_t k;
            for (k = 0; k < sizeof from; k++) {
                Dst d;
                Src one;
                if (owr[from[k]] == 0xF || (from[k] == 9 && writes_t0)
                    || (from[k] == 5 && !(flags & NV2A_VS11_PS2X))
                    || (from[k] > 9 && (c.staged & (1u << (TEMP_T1 + from[k] - 10)))))
                    continue;
                d.type = from[k] < 5 ? RT_ATTROUT : RT_TEXCRDOUT;
                d.num = from[k] < 5 ? from[k] - 3u : from[k] == 5 ? 4u : from[k] - 9u;
                d.mask = 7;
                instr(&c, OP_MOV, &d, &zero, 1);
                d.mask = 8;
                one.type = RT_CONST; one.num = info->c_tex; one.swz = swz_rep(3); one.neg = 0;
                instr(&c, OP_MOV, &d, &one, 1);
            }
        }
    }
    for (s = start; s <= end && !info->fail; s++) {
        int k;
        c.busy = c.slot_busy[s - start];
        for (k = 0; k < TEMPS; k++) {
            c.rmap[k] = c.rreg[s - start][k];
            c.wmap[k] = c.wreg[s - start][k];
        }
        for (k = 0; k < 4; k++)
            c.scratch[k] = -1;
        emit_slot(&c, program[s]);
    }
    if (info->fail)
        return 0;

    /* Epilogue: oT0 scaled to [0, 1], oPos from screen to clip space. */
    if (c.s_tex >= 0) {
        Src m[2];
        Dst t;
        t.type = RT_TEXCRDOUT; t.num = 0; t.mask = 0xF;
        m[0] = temp_src(c.s_tex, SWZ_XYZW);
        m[1].type = RT_CONST; m[1].num = info->c_tex; m[1].swz = SWZ_XYZW; m[1].neg = 0;
        instr(&c, OP_MUL, &t, m, 2);
    }
    if (flags & NV2A_VS11_PS1X) {
        uint32_t at = info->c_fog;
        Src m[3];
        Dst t;
        t.type = RT_RASTOUT; t.num = 1; t.mask = 0xF;           /* oFog */
        m[1].type = RT_CONST; m[1].num = at; m[1].swz = swz_rep(0); m[1].neg = 0;
        m[2] = m[1]; m[2].swz = swz_rep(1);
        if (c.staged & (1u << TEMP_FOG)) {
            m[0] = temp_src(c.tmap[TEMP_FOG], swz_rep(0));
            instr(&c, OP_MAD, &t, m, 3);
        } else {
            instr(&c, OP_MOV, &t, &m[2], 1);
        }
        for (i = 1; i < 4; i++) {
            if (!(flags & NV2A_VS11_SCALE(i)))
                continue;
            at++;
            if (!(c.staged & (1u << (TEMP_T1 + i - 1))))
                continue;
            t.type = RT_TEXCRDOUT; t.num = (uint32_t)i; t.mask = 0xF;
            m[0] = temp_src(c.tmap[TEMP_T1 + i - 1], SWZ_XYZW);
            m[1].type = RT_CONST; m[1].num = at; m[1].swz = SWZ_XYZW; m[1].neg = 0;
            instr(&c, OP_MUL, &t, m, 2);
        }
    }
    {
        int p = c.tmap[12], e;
        Src m[3];
        Dst d, o;
        /* oPos.w == 0 (a program that writes only oPos.xy, as text and 2D
         * quads do): x, y, z are already surface units and the vertex is
         * drawn at w = 1, as the executor's CPU path does. Without it every
         * such vertex collapsed to the origin. The test squares w first: a
         * GeForce4 seems to take -0 as below +0: w >= 0 and -w >= 0 did not hold
         * together there, and the menus' text was not drawn.
         *   e = (0 >= w * w);  w += e */
        c.busy = 1u << p;
        for (e = 0; e < 4; e++)
            c.scratch[e] = -1;
        e = scratch(&c, 0);
        if (e < 0)
            return 0;
        d = temp_dst(e, 1);
        m[0] = temp_src(p, swz_rep(3));
        m[1] = m[0];
        instr(&c, OP_MUL, &d, m, 2);                      /* e.x = w * w */
        m[0].type = RT_CONST; m[0].num = info->c_conv + 1; m[0].swz = swz_rep(3); m[0].neg = 0;
        m[1] = temp_src(e, swz_rep(0));
        instr(&c, OP_SGE, &d, m, 2);                      /* e.x = 0 >= w * w */
        d = temp_dst(p, 8);
        m[0] = temp_src(p, swz_rep(3));
        m[1] = temp_src(e, swz_rep(0));
        instr(&c, OP_ADD, &d, m, 2);                      /* w += (w == 0) */
        d = temp_dst(p, 7);
        m[0] = temp_src(p, SWZ_XYZW);
        m[1] = temp_src(p, swz_rep(3));
        instr(&c, OP_MUL, &d, m, 2);                      /* P.xyz *= P.w */
        m[1].type = RT_CONST; m[1].num = info->c_conv; m[1].swz = SWZ_XYZW; m[1].neg = 0;
        instr(&c, OP_MUL, &d, m, 2);                      /* *= c_conv */
        o.type = RT_RASTOUT; o.num = 0; o.mask = 3;
        m[0] = temp_src(p, swz_rep(3));
        m[1].type = RT_CONST; m[1].num = info->c_conv + 1; m[1].swz = SWZ_XYZW; m[1].neg = 0;
        m[2] = temp_src(p, SWZ_XYZW);
        instr(&c, OP_MAD, &o, m, 3);                      /* xy: + P.w * c_conv1 */
        if (c.flags & NV2A_VS11_GL_WDEPTH) {
            d = temp_dst(p, 1);                           /* P.x is free from here */
            m[0] = temp_src(p, swz_rep(3));
            m[1].type = RT_CONST; m[1].num = info->c_conv + 1; m[1].swz = swz_rep(2); m[1].neg = 0;
            instr(&c, OP_MAX, &d, m, 2);
            m[0] = temp_src(p, swz_rep(0));
            instr(&c, OP_RCP, &d, m, 1);
            m[1].num = info->c_conv; m[1].swz = swz_rep(3);
            m[2].type = RT_CONST; m[2].num = info->c_conv; m[2].swz = swz_rep(2); m[2].neg = 0;
            instr(&c, OP_MAD, &d, m, 3);
            o.mask = 4;
            m[1] = temp_src(p, swz_rep(3));
            if (c.flags & NV2A_VS11_WCLAMP) {
                instr(&c, OP_ADD, &d, m, 2);
                m[1].type = RT_CONST; m[1].num = info->c_conv + 1; m[1].swz = swz_rep(3); m[1].neg = 0;
                instr(&c, OP_MAX, &o, m, 2);
            } else {
                instr(&c, OP_ADD, &o, m, 2);
            }
            goto w_out;
        }
        /* Depth clamp (the NV2A's depth_clip off): z between 0 and w instead
         * of clipping on it. k = c[c_conv].w (1 clamp, 0 clip) mixes the two,
         * in P.x, free once oPos.xy is out:
         *   x = min(max(z, 0), w) - z;  z += k * x */
        d = temp_dst(p, 1);
        m[0] = temp_src(p, swz_rep(2));
        m[1].type = RT_CONST; m[1].num = info->c_conv + 1; m[1].swz = swz_rep(3); m[1].neg = 0;
        instr(&c, OP_MAX, &d, m, 2);
        m[0] = temp_src(p, swz_rep(0));
        m[1] = temp_src(p, swz_rep(3));
        instr(&c, OP_MIN, &d, m, 2);
        m[1] = temp_src(p, swz_rep(2));
        m[1].neg = 1;
        instr(&c, OP_ADD, &d, m, 2);
        d = temp_dst(p, 4);
        m[1].type = RT_CONST; m[1].num = info->c_conv; m[1].swz = swz_rep(3); m[1].neg = 0;
        m[2] = temp_src(p, swz_rep(2));
        instr(&c, OP_MAD, &d, m, 3);
        o.mask = 4;
        if (c.flags & NV2A_VS11_GL_DEPTH) {
            /* OpenGL clips z to [-w, w]: oPos.z = 2 z - w (c_conv1.z is 2) */
            m[0] = temp_src(p, swz_rep(2));
            m[1].type = RT_CONST; m[1].num = info->c_conv + 1; m[1].swz = swz_rep(2); m[1].neg = 0;
            m[2] = temp_src(p, swz_rep(3));
            m[2].neg = 1;
            instr(&c, OP_MAD, &o, m, 3);
        } else {
            m[0] = temp_src(p, SWZ_XYZW);
            instr(&c, OP_MOV, &o, m, 1);                  /* oPos.z (c_conv1.z is 0) */
        }
w_out:
        o.mask = 8;
        m[0] = temp_src(p, SWZ_XYZW);
        instr(&c, OP_MOV, &o, m, 1);                      /* oPos.w = P.w */
    }
    put(&c, TOK_END);
    info->instructions = c.instr;
    if (c.overflow) {
        info->fail = "token buffer too small";
        return 0;
    }
    if (c.instr > 128) {
        info->fail = "more than 128 instructions";
        return 0;
    }
    info->ntok = c.n;
    return c.n;
}
