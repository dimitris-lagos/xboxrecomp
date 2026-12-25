/*
 * The NV2A's fixed-function vertex unit written as an NV2A vertex program.
 * See nv2a_ffp_vsh.h. The rules are the executor's: ffp_vertex(),
 * lit_color(), texture_generation() and texture_matrix() in nv2a_pb_exec.c;
 * the instruction fields are those of nv2a_vsh_interp.c.
 */
#include "nv2a_ffp_vsh.h"

#include <string.h>

/* ---- one instruction a slot ---------------------------------------------- */

enum { MAC_MOV = 1, MAC_MUL, MAC_ADD, MAC_MAD, MAC_DP3, MAC_DP4 = 7, MAC_DST, MAC_MAX = 10,
       MAC_SLT, MAC_SGE };
enum { ILU_RCP = 2, ILU_RCC, ILU_RSQ };
enum { X = 8, Y = 4, Z = 2, W = 1, XYZ = 14, XYZW = 15 };       /* write masks */
enum { O_POS = 0, O_D0 = 3, O_D1 = 4, O_FOG = 5, O_T0 = 9 };
#define SW(x, y, z, w) ((x) << 6 | (y) << 4 | (z) << 2 | (w))
#define SW_ALL  SW(0, 1, 2, 3)
#define SW_X    SW(0, 0, 0, 0)
#define SW_Y    SW(1, 1, 1, 1)
#define SW_Z    SW(2, 2, 2, 2)
#define SW_W    SW(3, 3, 3, 3)

typedef struct { uint32_t mux, reg, swz, neg; } Src;            /* mux: 1 temp, 2 input, 3 constant */

static Src R(uint32_t n, uint32_t swz) { Src s = { 1, 0, 0, 0 }; s.reg = n; s.swz = swz; return s; }
static Src V(uint32_t n, uint32_t swz) { Src s = { 2, 0, 0, 0 }; s.reg = n; s.swz = swz; return s; }
static Src C(uint32_t n, uint32_t swz) { Src s = { 3, 0, 0, 0 }; s.reg = n; s.swz = swz; return s; }
static Src neg(Src s) { s.neg = 1; return s; }

static uint32_t s_prog[NV2A_GPU_PROGRAM_SLOTS][4];
static uint32_t s_n;                    /* slots written; past the end: too long */

/* Sources a, b, c are the unit's A, B, C. An instruction has room for one
 * constant and one input register. Writes temp `t` with `mask`, or, for
 * t = OUT(o), the output register o. */
#define OUT(o) (0x100u | (uint32_t)(o))
static void slot(uint32_t mac, uint32_t ilu, uint32_t t, uint32_t mask, Src a, Src b, Src c)
{
    Src s[3];
    uint32_t cidx = 0, vidx = 0, *w, i, out = t & 0x100, o = t & 0xFF;

    s[0] = a; s[1] = b; s[2] = c;
    if (s_n >= NV2A_GPU_PROGRAM_SLOTS) {
        s_n = NV2A_GPU_PROGRAM_SLOTS + 1;
        return;
    }
    for (i = 0; i < 3; i++) {
        if (s[i].mux == 3) cidx = s[i].reg;
        if (s[i].mux == 2) vidx = s[i].reg;
        if (s[i].mux != 1) s[i].reg = 0;
    }
    w = s_prog[s_n++];
    w[0] = 0;
    w[1] = ilu << 25 | mac << 21 | cidx << 13 | vidx << 9 | s[0].neg << 8 | s[0].swz;
    w[2] = s[0].reg << 28 | s[0].mux << 26 | s[1].neg << 25 | s[1].swz << 17 | s[1].reg << 13
         | s[1].mux << 11 | s[2].neg << 10 | s[2].swz << 2 | s[2].reg >> 2;
    w[3] = (s[2].reg & 3) << 30 | s[2].mux << 28;
    if (out)
        w[3] |= mask << 12 | 1u << 11 | o << 3 | (ilu ? 4u : 0u);
    else
        w[3] |= t << 20 | (ilu ? mask << 16 : mask << 24);
}

static void op1(uint32_t mac, uint32_t t, uint32_t mask, Src a) { slot(mac, 0, t, mask, a, a, a); }
static void op2(uint32_t mac, uint32_t t, uint32_t mask, Src a, Src b)
{
    if (mac == MAC_ADD)                                         /* A + C */
        slot(mac, 0, t, mask, a, a, b);
    else
        slot(mac, 0, t, mask, a, b, a);
}
static void mad(uint32_t t, uint32_t mask, Src a, Src b, Src c) { slot(MAC_MAD, 0, t, mask, a, b, c); }
static void ilu(uint32_t op, uint32_t t, uint32_t mask, Src c) { slot(0, op, t, mask, c, c, c); }

/* ---- constants ------------------------------------------------------------ */

static float s_const[NV2A_GPU_CONSTANTS][4];
enum {
    K_MAT = 0,                          /* composite, rows */
    K_OFF = 4,                          /* viewport offset */
    K_MV = 5, K_INV = 8,                /* model-view, the normals' matrix: three rows each */
    K_NUM = 11,                         /* 0, 1, -2, smallest square of a length */
    K_HALF = 12,                        /* 0.5, fog, material alpha */
    K_AMB = 13, K_VAMB = 14, K_EMIS = 15,   /* light sums: alone, times a vertex colour */
    K_TM = 16,                          /* texture matrices, four rows a stage */
    K_LIGHT = 32                        /* four a light: place or direction, diffuse, ambient,
                                         * attenuation with the range in w */
};

static void set(uint32_t k, float x, float y, float z, float w)
{
    s_const[k][0] = x; s_const[k][1] = y; s_const[k][2] = z; s_const[k][3] = w;
}

/* ---- the program ----------------------------------------------------------- */

/* Temporaries. The back ends' translator gives registers to values, so a name
 * used for one thing each costs nothing. */
enum { T_POS = 5, T_EYE = 0, T_NRM = 1, T_COL = 2, T_L = 3, T_A = 4, T_B = 6, T_DIF = 7, T_AMB = 8,
       T_N = 9, T_REF = 10, T_SPH = 11 };

#define ZERO C(K_NUM, SW_X)

/* t.xyz = t.xyz / |t.xyz|, 0 for a vector of no length. */
static void normalise(uint32_t t)
{
    op2(MAC_DP3, t, W, R(t, SW_ALL), R(t, SW_ALL));
    op2(MAC_MAX, t, W, R(t, SW_W), C(K_NUM, SW_W));
    ilu(ILU_RSQ, t, W, R(t, SW_W));
    op2(MAC_MUL, t, XYZ, R(t, SW_ALL), R(t, SW_W));
}

static void rows(uint32_t mac, uint32_t t, uint32_t n, Src v, uint32_t k)
{
    uint32_t i;
    for (i = 0; i < n; i++)
        op2(mac, t, (uint32_t)X >> i, v, C(k + i, SW_ALL));
}

static void lighting(const Nv2aGpuDraw *d, const float *f, int have_vc)
{
    const uint32_t *regs = d->regs;
    uint32_t mask = regs[0x03BC / 4] & 0xFFFF, colmat = regs[0x0298 / 4], from, i, k;
    int vamb = have_vc && ((colmat >> 2) & 3) == 1, vdif = have_vc && ((colmat >> 4) & 3) == 1;
    float amb[3], sum[3] = { 0, 0, 0 };             /* of the infinite lights' ambient */
    int local = 0, any = 0;

    for (i = 0; i < 3; i++)
        amb[i] = f[0x0A10 / 4 + i];
    for (i = 0; i < 8; i++) {
        uint32_t kind = (mask >> (2 * i)) & 3, b = (0x1000 + i * 0x80) / 4;
        any |= kind != 0;
        local |= kind > 1;
        if (kind == 1)
            for (k = 0; k < 3; k++)
                sum[k] += f[b + k];
    }
    from = (colmat >> 2) & 3 ? (colmat >> 2) & 3 : colmat & 3;
    for (i = 0; i < 3; i++) {
        s_const[K_AMB][i] = amb[i] + (vamb ? 0.0f : sum[i]);
        s_const[K_VAMB][i] = (vamb ? sum[i] : 0.0f)
                           + (from == 1 && have_vc ? f[0x03A8 / 4 + i] : 0.0f);
        s_const[K_EMIS][i] = f[0x03A8 / 4 + i];
    }

    if (any) {
        rows(MAC_DP3, T_NRM, 3, V(2, SW_ALL), K_MV);
        normalise(T_NRM);
    }
    if (local || (any && d->xf.flip_normals))
        rows(MAC_DP4, T_EYE, 3, V(0, SW_ALL), K_MV);
    if (any && d->xf.flip_normals) {                /* n = n.e > 0 ? -n : n */
        op2(MAC_DP3, T_A, X, R(T_NRM, SW_ALL), R(T_EYE, SW_ALL));
        op2(MAC_SLT, T_A, X, ZERO, R(T_A, SW_X));
        mad(T_A, X, R(T_A, SW_X), C(K_NUM, SW_Z), C(K_NUM, SW_Y));
        op2(MAC_MUL, T_NRM, XYZ, R(T_NRM, SW_ALL), R(T_A, SW_X));
    }
    op1(MAC_MOV, T_COL, XYZ, C(K_AMB, SW_ALL));
    if (vamb || (from == 1 && have_vc))
        mad(T_COL, XYZ, V(d->xf.color_attr, SW_ALL), C(K_VAMB, SW_ALL), R(T_COL, SW_ALL));
    if (from == 2)
        mad(T_COL, XYZ, V(4, SW_ALL), C(K_EMIS, SW_ALL), R(T_COL, SW_ALL));
    if (vdif && any)
        op1(MAC_MOV, T_DIF, XYZ, ZERO);
    if (vamb && local)
        op1(MAC_MOV, T_AMB, XYZ, ZERO);
    for (i = 0; i < 8; i++) {
        uint32_t kind = (mask >> (2 * i)) & 3, b = (0x1000 + i * 0x80) / 4, c = K_LIGHT + 4 * i;
        uint32_t dif = vdif ? T_DIF : T_COL, la = vamb ? T_AMB : T_COL;

        if (!kind)
            continue;
        set(c + 1, f[b + 3], f[b + 4], f[b + 5], 0.0f);
        if (kind == 1) {                            /* infinite */
            set(c, f[b + 13], f[b + 14], f[b + 15], 0.0f);
            op2(MAC_DP3, T_A, X, R(T_NRM, SW_ALL), C(c, SW_ALL));
            op2(MAC_MAX, T_A, X, R(T_A, SW_X), ZERO);
            mad(dif, XYZ, R(T_A, SW_X), C(c + 1, SW_ALL), R(dif, SW_ALL));
            continue;
        }
        set(c, f[b + 23], f[b + 24], f[b + 25], 0.0f);
        set(c + 2, f[b], f[b + 1], f[b + 2], 0.0f);
        set(c + 3, f[b + 26], f[b + 27], f[b + 28], f[b + 9] > 0.0f ? f[b + 9] : 1e30f);
        if (!(s_const[c + 3][0] > 0.0f || s_const[c + 3][1] > 0.0f || s_const[c + 3][2] > 0.0f))
            set(c + 3, 1.0f, 0.0f, 0.0f, s_const[c + 3][3]);    /* no attenuation: 1 */
        op2(MAC_ADD, T_L, XYZ, C(c, SW_ALL), neg(R(T_EYE, SW_ALL)));
        op2(MAC_DP3, T_L, W, R(T_L, SW_ALL), R(T_L, SW_ALL));
        op2(MAC_MAX, T_L, W, R(T_L, SW_W), C(K_NUM, SW_W));
        ilu(ILU_RSQ, T_A, X, R(T_L, SW_W));
        op2(MAC_MUL, T_L, XYZ, R(T_L, SW_ALL), R(T_A, SW_X));
        op2(MAC_DST, T_B, XYZW, R(T_L, SW_W), R(T_A, SW_X));    /* 1, d, d * d, 1 / d */
        op2(MAC_DP3, T_A, W, R(T_B, SW_ALL), C(c + 3, SW_ALL));
        ilu(ILU_RCP, T_A, W, R(T_A, SW_W));
        op2(MAC_SGE, T_A, Z, C(c + 3, SW_W), R(T_B, SW_Y));     /* in range */
        op2(MAC_MUL, T_A, W, R(T_A, SW_W), R(T_A, SW_Z));
        op2(MAC_DP3, T_A, Y, R(T_NRM, SW_ALL), R(T_L, SW_ALL));
        op2(MAC_MAX, T_A, Y, R(T_A, SW_Y), ZERO);
        op2(MAC_MUL, T_A, Y, R(T_A, SW_Y), R(T_A, SW_W));
        mad(dif, XYZ, R(T_A, SW_Y), C(c + 1, SW_ALL), R(dif, SW_ALL));
        if (f[b] != 0.0f || f[b + 1] != 0.0f || f[b + 2] != 0.0f)
            mad(la, XYZ, R(T_A, SW_W), C(c + 2, SW_ALL), R(la, SW_ALL));
    }
    if (vdif && any)
        mad(T_COL, XYZ, R(T_DIF, SW_ALL), V(d->xf.color_attr, SW_ALL), R(T_COL, SW_ALL));
    if (vamb && local)
        mad(T_COL, XYZ, R(T_AMB, SW_ALL), V(d->xf.color_attr, SW_ALL), R(T_COL, SW_ALL));
    op1(MAC_MOV, OUT(O_D0), XYZ, R(T_COL, SW_ALL));
    op1(MAC_MOV, OUT(O_D0), W, vdif ? V(d->xf.color_attr, SW_W) : C(K_HALF, SW_Z));
}

#define GEN_SPHERE      0x2402u
#define GEN_NORMAL      0x8511u
#define GEN_REFLECTION  0x8512u

static void coordinates(const Nv2aGpuDraw *d)
{
    const uint32_t *regs = d->regs;
    uint32_t src[4][3], st, i, made = 0;            /* a temporary per coordinate, 0: the array's */
    static const uint32_t comp[3] = { X, Y, Z };

    for (st = 0; st < 4; st++)
        for (i = 0; i < 3; i++) {
            uint32_t mode = regs[(0x03C0 + 16 * st + 4 * i) / 4];
            src[st][i] = !d->attr[0].data || !d->attr[2].data ? 0
                       : mode == GEN_NORMAL ? T_N : mode == GEN_REFLECTION ? T_REF
                       : mode == GEN_SPHERE && i < 2 ? T_SPH : 0;
            if (src[st][i])
                made |= 1u << src[st][i];
        }
    if (made) {
        rows(MAC_DP3, T_N, 3, V(2, SW_ALL), K_INV);
        if (regs[0x03A4 / 4])                       /* SET_NORMALIZATION_ENABLE */
            normalise(T_N);
    }
    if (made & (1u << T_REF | 1u << T_SPH)) {       /* r = u - 2 (n.u) n */
        rows(MAC_DP4, T_L, 3, V(0, SW_ALL), K_MV);
        normalise(T_L);
        op2(MAC_DP3, T_A, X, R(T_N, SW_ALL), R(T_L, SW_ALL));
        op2(MAC_MUL, T_A, X, R(T_A, SW_X), C(K_NUM, SW_Z));
        mad(T_REF, XYZ, R(T_N, SW_ALL), R(T_A, SW_X), R(T_L, SW_ALL));
    }
    if (made & 1u << T_SPH) {                       /* r / (2 |r + (0, 0, 1)|) + 0.5 */
        op2(MAC_ADD, T_SPH, XYZ, R(T_REF, SW_ALL), C(K_NUM, SW(0, 0, 1, 0)));
        op2(MAC_DP3, T_SPH, W, R(T_SPH, SW_ALL), R(T_SPH, SW_ALL));
        op2(MAC_MAX, T_SPH, W, R(T_SPH, SW_W), C(K_NUM, SW_W));
        ilu(ILU_RSQ, T_SPH, W, R(T_SPH, SW_W));
        op2(MAC_MUL, T_SPH, W, R(T_SPH, SW_W), C(K_HALF, SW_X));
        mad(T_SPH, X | Y, R(T_REF, SW_ALL), R(T_SPH, SW_W), C(K_HALF, SW_X));
    }
    for (st = 0; st < 4; st++) {
        uint32_t in = st ? 9 + st : d->xf.texcoord_attr, matrix = regs[(0x0420 + 4 * st) / 4];
        uint32_t to = matrix ? T_B : OUT(O_T0 + st), whole = XYZW;

        if (st && !d->tex[st].enabled
            && !(d->combiner && ((d->combiner->stage_program >> (5 * st)) & 0x1F)))
            continue;
        for (i = 0; i < 3; i++)
            if (src[st][i])
                whole &= ~comp[i];
        if (whole == XYZW && matrix) {
            rows(MAC_DP4, OUT(O_T0 + st), 4, V(in, SW_ALL), K_TM + 4 * st);
            continue;
        }
        op1(MAC_MOV, to, whole, V(in, SW_ALL));
        for (i = 0; i < 3; i++)
            if (whole & comp[i])
                continue;
            else if (i == 0 && src[st][0] == src[st][1] && src[st][0] == src[st][2]) {
                op1(MAC_MOV, to, XYZ, R(src[st][0], SW_ALL));
                break;
            } else
                op1(MAC_MOV, to, comp[i], R(src[st][i], SW_ALL));
        if (matrix)
            rows(MAC_DP4, OUT(O_T0 + st), 4, R(T_B, SW_ALL), K_TM + 4 * st);
    }
}

int nv2a_ffp_program(const Nv2aGpuDraw *d, float fog, Nv2aGpuDraw *out)
{
    /* The programs made so far, by their words, for program_gen. */
    static struct { uint32_t n, hash, gen; } last;
    static uint32_t gen;
    const uint32_t *regs = d->regs;
    const float *f = (const float *)regs;
    uint32_t i, k, h = 2166136261u;
    int have_vc;

    if (d->xf.mode != NV2A_GPU_XF_FIXED || !regs || !d->xf.composite
        || d->xf.color_attr >= NV2A_GPU_ATTRS || d->xf.texcoord_attr >= NV2A_GPU_ATTRS)
        return 0;
    have_vc = d->attr[d->xf.color_attr].data != NULL;
    memcpy(s_const[K_MAT], d->xf.composite, 16 * sizeof(float));
    memcpy(s_const[K_OFF], d->xf.viewport_offset, 4 * sizeof(float));
    memcpy(s_const[K_MV], &f[0x0480 / 4], 12 * sizeof(float));
    memcpy(s_const[K_INV], &f[0x0580 / 4], 12 * sizeof(float));
    memcpy(s_const[K_TM], &f[0x06C0 / 4], 64 * sizeof(float));
    set(K_NUM, 0.0f, 1.0f, -2.0f, 1e-16f);
    set(K_HALF, 0.5f, fog, f[0x03B4 / 4], 0.0f);                /* material alpha */

    s_n = 0;
    /* Divided as D3D's vertex programs end, RCC of w and a MAD: ffp_vertex(). */
    rows(MAC_DP4, T_POS, 4, V(0, SW_ALL), K_MAT);
    ilu(ILU_RCC, T_A, X, R(T_POS, SW_W));
    mad(OUT(O_POS), XYZ, R(T_POS, SW_ALL), R(T_A, SW_X), C(K_OFF, SW_ALL));
    op1(MAC_MOV, OUT(O_POS), W, R(T_POS, SW_ALL));
    if (d->xf.lighting)
        lighting(d, f, have_vc);
    else
        op1(MAC_MOV, OUT(O_D0), XYZW, have_vc ? V(d->xf.color_attr, SW_ALL) : C(K_NUM, SW_Y));
    op1(MAC_MOV, OUT(O_D1), XYZW, C(K_NUM, SW(0, 0, 0, 1)));
    op1(MAC_MOV, OUT(O_FOG), X, C(K_HALF, SW_Y));
    coordinates(d);
    if (s_n > NV2A_GPU_PROGRAM_SLOTS)
        return 0;
    s_prog[s_n - 1][3] |= 1;                                    /* final */

    for (i = 0; i < s_n; i++)
        for (k = 0; k < 4; k++)
            h = (h ^ s_prog[i][k]) * 16777619u;
    if (!gen || h != last.hash || s_n != last.n) {
        last.hash = h;
        last.n = s_n;
        last.gen = 0x80000000u | ++gen;
    }
    *out = *d;
    out->xf.mode = NV2A_GPU_XF_PROGRAM;
    out->xf.program = (const uint32_t (*)[4])s_prog;
    out->xf.program_start = 0;
    out->xf.constants = (const float (*)[4])s_const;
    out->xf.program_writes_constants = 0;
    out->xf.constants_gen_ok = 0;
    out->xf.program_gen = last.gen;
    out->state_gen = 0;
    return 1;
}
