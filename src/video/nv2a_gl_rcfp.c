/*
 * NV2A register combiners -> ARB_fragment_program text. See nv2a_gl_rcfp.h.
 *
 * Register numbers (an input or output byte's low nibble), as in
 * nv2a_combiner.c: 0 zero/discard, 1 c0, 2 c1, 3 fog, 4 v0, 5 v1, 8-11 t0-t3,
 * 12 r0, 13 r1, 14 v1+r0 sum and 15 E*F (final combiner). Each is a TEMP
 * R<n>. KC and KD hold the literals the mappings need.
 */
#include "nv2a_gl_rcfp.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    char  *out;
    size_t cap, len;
    int    full;
} Buf;

static void put(Buf *b, const char *fmt, ...)
{
    va_list ap;
    int w;
    if (b->full)
        return;
    va_start(ap, fmt);
    w = vsnprintf(b->out + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    if (w < 0 || (size_t)w >= b->cap - b->len)
        b->full = 1;
    else
        b->len += (size_t)w;
}

/* An input byte read into `dst`: reg | alpha << 4 | mapping << 5. In the RGB
 * portion the alpha bit replicates .a; in the alpha portion .a or .b. */
static void read_in(Buf *b, const char *dst, uint32_t byte, int alpha)
{
    char src[16];
    uint32_t reg = byte & 0xF;
    snprintf(src, sizeof src, "R%u%s", reg,
             (byte & 0x10) ? ".w" : alpha ? ".z" : "");
    switch ((byte >> 5) & 7) {
    case 0:  put(b, "MAX %s, %s, KC.x;\n", dst, src); break;                 /* max(x, 0) */
    case 1:  put(b, "MOV_SAT X, %s;\nSUB %s, KC.z, X;\n", src, dst); break;  /* 1 - sat(x) */
    case 2:  put(b, "MAX X, %s, KC.x;\nMAD %s, X, KC.w, -KC.z;\n", src, dst); break;
    case 3:  put(b, "MAX X, %s, KC.x;\nMAD %s, X, -KC.w, KC.z;\n", src, dst); break;
    case 4:  put(b, "MAX X, %s, KC.x;\nSUB %s, X, KC.y;\n", src, dst); break;
    case 5:  put(b, "MAX X, %s, KC.x;\nSUB %s, KC.y, X;\n", src, dst); break;
    case 6:  put(b, "MOV %s, %s;\n", dst, src); break;
    default: put(b, "MOV %s, -%s;\n", dst, src); break;
    }
}

/* Output scale/bias (OCW bits 3-5 after >> 12, as fl & 0x38), then [-1, 1]. */
static void map_out(Buf *b, const char *v, uint32_t m)
{
    switch (m) {
    case 0x08: put(b, "SUB %s, %s, KC.y;\n", v, v); break;
    case 0x10: put(b, "MUL %s, %s, KC.w;\n", v, v); break;
    case 0x18: put(b, "SUB %s, %s, KC.y;\nMUL %s, %s, KC.w;\n", v, v, v, v); break;
    case 0x20: put(b, "MUL %s, %s, KC.w;\nMUL %s, %s, KC.w;\n", v, v, v, v); break;
    case 0x30: put(b, "MUL %s, %s, KC.y;\n", v, v); break;
    default:   break;
    }
    put(b, "MAX %s, %s, -KC.z;\nMIN %s, %s, KC.z;\n", v, v, v, v);
}

/* One portion's products and sum into P, Q, S (prefix p: "r" or "a"). */
static void portion(Buf *b, uint32_t icw, uint32_t fl, int alpha, const char *p)
{
    char P[8], Q[8], S[8];
    snprintf(P, sizeof P, "P%s", p);
    snprintf(Q, sizeof Q, "Q%s", p);
    snprintf(S, sizeof S, "S%s", p);
    read_in(b, "A", icw >> 24, alpha);
    read_in(b, "B", (icw >> 16) & 0xFF, alpha);
    read_in(b, "C", (icw >> 8) & 0xFF, alpha);
    read_in(b, "D", icw & 0xFF, alpha);
    put(b, "%s %s, A, B;\n", !alpha && (fl & 2) ? "DP3" : "MUL", P);
    put(b, "%s %s, C, D;\n", !alpha && (fl & 1) ? "DP3" : "MUL", Q);
    if (fl & 4)
        put(b, "CMP %s, M.x, %s, %s;\n", S, P, Q);      /* the mux: r0.a picks CD */
    else
        put(b, "ADD %s, %s, %s;\n", S, P, Q);
    map_out(b, P, fl & 0x38);
    map_out(b, Q, fl & 0x38);
    map_out(b, S, fl & 0x38);
}

size_t nv2a_rcfp_text(const Nv2aCombiner *rc, const uint8_t kind[4], uint32_t fog_mode,
                      char *out, size_t cap)
{
    Buf b;
    uint32_t n = rc->control & 0xFF, flags = rc->control >> 8, s, i;

    b.out = out; b.cap = cap; b.len = 0; b.full = 0;
    if (n > 8)
        n = 8;
    put(&b, "!!ARBfp1.0\n");
    put(&b, "TEMP R0, R1, R2, R3, R4, R5, R6, R7, R8, R9, R10, R11, R12, R13, R14, R15;\n");
    put(&b, "TEMP A, B, C, D, X, M, Pr, Qr, Sr, Pa, Qa, Sa;\n");
    put(&b, "PARAM K[%d] = { program.local[0..%d] };\n", NV2A_RCFP_LOCALS, NV2A_RCFP_LOCALS - 1);
    put(&b, "PARAM KC = { 0, 0.5, 1, 2 };\n");
    put(&b, "PARAM KD = { 255, 0.25, 1.5, 16 };\n");
    put(&b, "PARAM KE = { 32, 0, 0, 0 };\n");
    put(&b, "MOV R0, KC.x;\nMOV R3, K[24];\nMOV R4, fragment.color.primary;\n"
            "MUL R5, fragment.color.secondary, K[23];\nMOV R6, KC.x;\nMOV R7, KC.x;\n"
            "MOV R12, KC.x;\nMOV R13, KC.x;\nMOV R14, KC.x;\nMOV R15, KC.x;\n");
    /* the fog factor, as the NV2A computes it from the fog coordinate */
    if (fog_mode & NV2A_RCFP_FOG_ON) {
        uint32_t m = fog_mode & 0xFFFF;
        if (m == 0x800 || m == 0x802)
            put(&b, "MUL X, fragment.fogcoord.x, K[25].y;\nMUL X, X, KD.w;\nEX2 X, X.x;\n"
                    "ADD X, X, K[25].x;\nSUB X, X, KD.z;\n");          /* p0 + 2^(16 d p1) - 1.5 */
        else if (m == 0x801 || m == 0x803)
            put(&b, "MUL X, fragment.fogcoord.x, K[25].y;\nMUL X, X, X;\nMUL X, X, -KE.x;\n"
                    "EX2 X, X.x;\nADD X, X, K[25].x;\nSUB X, X, KD.z;\n"); /* p0 + 2^(-32 (d p1)^2) - 1.5 */
        else
            put(&b, "MAD X, fragment.fogcoord.x, K[25].y, K[25].x;\nSUB X, X, KC.z;\n");
        if (m == 0x802 || m == 0x803 || m == 0x804)
            put(&b, "ABS X, X;\n");
        put(&b, "MOV_SAT R3.w, X.x;\n");
    } else {
        put(&b, "MOV R3.w, KC.z;\n");                                  /* fog off: factor 1 */
    }
    for (i = 0; i < 4; i++) {
        static const char *const tgt[] = { "", "2D", "RECT", "3D", "CUBE" };
        switch (kind[i]) {
        case NV2A_RCFP_2D: case NV2A_RCFP_RECT: case NV2A_RCFP_3D: case NV2A_RCFP_CUBE: {
            /* PROJECT2D / PROJECT3D (modes 1, 2) divide by q; a cube map
             * looks up its direction as it is */
            uint32_t mode = (rc->stage_program >> (5 * i)) & 0x1F;
            int proj = (mode == 1 || mode == 2) && kind[i] != NV2A_RCFP_CUBE;
            put(&b, "MUL X, fragment.texcoord[%u], K[%u];\n", i, 19 + i);
            put(&b, "%s R%u, X, texture[%u], %s;\n", proj ? "TXP" : "TEX", 8 + i, i,
                tgt[kind[i]]);
            break;
        }
        case NV2A_RCFP_TEXCOORD:
            /* PASSTHRU: the coordinates clamped to [0, 1], as the NV2A */
            put(&b, "MOV_SAT R%u, fragment.texcoord[%u];\n", 8 + i, i);
            break;
        default:
            put(&b, "MOV R%u, KC.x;\n", 8 + i);
            break;
        }
    }
    /* r0.a starts as texture 0's alpha, or 1 with stage 0 off */
    if (rc->stage_program & 0x1F)
        put(&b, "MOV R12.w, R8.w;\n");
    else
        put(&b, "MOV R12.w, KC.z;\n");

    for (s = 0; s < n; s++) {
        uint32_t icw = rc->color_icw[s], ocw = rc->color_ocw[s];
        uint32_t aicw = rc->alpha_icw[s], aocw = rc->alpha_ocw[s];
        uint32_t fl = ocw >> 12, afl = aocw >> 12, r;

        put(&b, "# stage %u\nMOV R1, K[%u];\nMOV R2, K[%u];\n", s, s, 8 + s);
        if ((fl | afl) & 4) {
            if (flags & 1) {
                put(&b, "SUB M, R12.w, KC.y;\n");                /* MSB: r0.a >= 0.5 */
            } else {                                            /* LSB of r0.a * 255 */
                put(&b, "MAD X, R12.w, KD.x, KC.y;\nFLR X, X;\nMUL X, X, KC.y;\nFRC X, X;\n"
                        "SUB M, X, KD.y;\n");
            }
        }
        portion(&b, icw, fl, 0, "r");
        portion(&b, aicw, afl, 1, "a");
        if ((r = (ocw >> 4) & 0xF) != 0) {
            put(&b, "MOV R%u.xyz, Pr;\n", r);
            if (fl & 0x80)
                put(&b, "MOV R%u.w, Pr.z;\n", r);
        }
        if ((r = ocw & 0xF) != 0) {
            put(&b, "MOV R%u.xyz, Qr;\n", r);
            if (fl & 0x40)
                put(&b, "MOV R%u.w, Qr.z;\n", r);
        }
        if ((r = (ocw >> 8) & 0xF) != 0)
            put(&b, "MOV R%u.xyz, Sr;\n", r);
        if ((r = (aocw >> 4) & 0xF) != 0)
            put(&b, "MOV R%u.w, Pa.w;\n", r);
        if ((r = aocw & 0xF) != 0)
            put(&b, "MOV R%u.w, Qa.w;\n", r);
        if ((r = (aocw >> 8) & 0xF) != 0)
            put(&b, "MOV R%u.w, Sa.w;\n", r);
        put(&b, "MOV R0, KC.x;\n");
    }

    if (rc->final0 || rc->final1) {
        uint32_t f0 = rc->final0, f1 = rc->final1, ff = f1 & 0xFF;
        put(&b, "# final\nMOV R1, K[16];\nMOV R2, K[17];\n");
        /* the v1 + r0 sum, optional complements, optional clamp */
        put(&b, ff & 0x40 ? "SUB A, KC.z, R5;\n" : "MOV A, R5;\n");
        put(&b, ff & 0x20 ? "SUB B, KC.z, R12;\n" : "MOV B, R12;\n");
        put(&b, ff & 0x80 ? "ADD_SAT R14.xyz, A, B;\n" : "ADD R14.xyz, A, B;\n");
        put(&b, "MOV R14.w, KC.x;\n");
        read_in(&b, "A", f1 >> 24, 0);
        read_in(&b, "B", (f1 >> 16) & 0xFF, 0);
        put(&b, "MUL R15.xyz, A, B;\nMOV R15.w, KC.x;\n");
        read_in(&b, "A", f0 >> 24, 0);
        read_in(&b, "B", (f0 >> 16) & 0xFF, 0);
        read_in(&b, "C", (f0 >> 8) & 0xFF, 0);
        read_in(&b, "D", f0 & 0xFF, 0);
        put(&b, "LRP Pr.xyz, A, B, C;\nADD Pr.xyz, Pr, D;\n");       /* D + mix(C, B, A) */
        read_in(&b, "Qr", (f1 >> 8) & 0xFF, 1);                     /* alpha from G */
        put(&b, "MOV Pr.w, Qr.w;\nMOV_SAT result.color, Pr;\n");
    } else {
        put(&b, "MOV_SAT result.color, R12;\n");
    }
    put(&b, "END\n");
    return b.full ? 0 : b.len;
}

static void unpack(uint32_t c, float o[4])
{
    o[0] = (float)((c >> 16) & 0xFF) / 255.0f;
    o[1] = (float)((c >> 8) & 0xFF) / 255.0f;
    o[2] = (float)(c & 0xFF) / 255.0f;
    o[3] = (float)(c >> 24) / 255.0f;
}

void nv2a_rcfp_locals(const Nv2aCombiner *rc, const float scale[4][2], int has_v1,
                      uint32_t fog_color, float fog_p0, float fog_p1,
                      float loc[NV2A_RCFP_LOCALS][4])
{
    uint32_t flags = rc->control >> 8, s;
    for (s = 0; s < 8; s++) {
        unpack(rc->factor0[(flags & 0x010) ? s : 0], loc[s]);
        unpack(rc->factor1[(flags & 0x100) ? s : 0], loc[8 + s]);
    }
    unpack(rc->final_c0, loc[16]);
    unpack(rc->final_c1, loc[17]);
    /* fog: (colour, factor); factor 1 is no fog (the final combiner's usual
     * mix keeps the colour) -- until the fog factor is computed */
    loc[18][0] = loc[18][1] = loc[18][2] = 0.0f;
    loc[18][3] = 1.0f;
    for (s = 0; s < 4; s++) {
        loc[19 + s][0] = scale[s][0];
        loc[19 + s][1] = scale[s][1];
        loc[19 + s][2] = 1.0f;
        loc[19 + s][3] = 1.0f;
    }
    loc[23][0] = loc[23][1] = loc[23][2] = loc[23][3] = has_v1 ? 1.0f : 0.0f;
    loc[24][0] = (float)(fog_color & 0xFF) / 255.0f;              /* red in bits 0-7 */
    loc[24][1] = (float)((fog_color >> 8) & 0xFF) / 255.0f;
    loc[24][2] = (float)((fog_color >> 16) & 0xFF) / 255.0f;
    loc[24][3] = 0.0f;
    loc[25][0] = fog_p0;
    loc[25][1] = fog_p1;
    loc[25][2] = loc[25][3] = 0.0f;
}
