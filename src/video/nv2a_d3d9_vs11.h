/*
 * NV2A vertex program -> Direct3D 9 vs_1_1 shader tokens.
 *
 * GeForce3/4-class GPUs run vs_1_1 in hardware, and the NV2A's programs are
 * of the same family, so most instructions map one to one. The translator
 * writes the D3D9 token stream itself (no shader compiler: Windows XP has
 * none for vs_1_1), following the rules of the CPU interpreter
 * (src/kernel/nv2a_vsh_interp.c). Pure C, no Direct3D headers, so a test can
 * check the tokens anywhere.
 *
 * What a vs_1_1 shader cannot hold is refused (info.fail says why) and the
 * caller draws through the CPU interpreter instead: relative constant reads
 * whose window (below) does not fit, constant writes, more values live at once than the 12 vs_1_1
 * temporaries hold (registers go to values, not to NV2A temps: a temp
 * rewritten with a new value may move, and values that never meet share a
 * register; oPos (R12) and the translator's scratch registers included),
 * more than 93 distinct constants, more than 128 instructions.
 *
 * The shader's inputs are v0..v15 as the NV2A numbers them, declared with
 * nv2a_vs11_usage(); the caller feeds them as float4 per vertex. Constants:
 * c[i] for i < info.cmap_n holds the NV2A constant info.cmap[i]; c[c_conv]
 * and c[c_conv + 1] the screen-to-clip conversion (see below); c[c_tex] the
 * scale applied to oT0 (1/width, 1/height, 1, 1 for a texture addressed in
 * texels, else 1).
 *
 * oPos: the NV2A program leaves logical-pixel x, y, depth-unit z and clip w;
 * D3D9 wants clip space. With P that position:
 *   oPos.xyz = P.xyz * P.w * c[c_conv].xyz + P.w * c[c_conv + 1].xyz
 *   oPos.w   = P.w
 * c[c_conv] = (2 * scale_x / width, -2 * scale_y / height, 1 / zmax, 0),
 * c[c_conv + 1] = (-1, 1, 0, 0), for a target of width x height real pixels.
 */
#ifndef NV2A_D3D9_VS11_H
#define NV2A_D3D9_VS11_H

#include <stdint.h>

#define NV2A_VS11_MAX_TOKENS 1024

typedef struct {
    uint32_t    ntok;          /* tokens written, 0 on failure */
    uint32_t    inputs;        /* bit n: v[n] is read */
    uint32_t    cmap_n;        /* constants c[0 .. cmap_n-1] are NV2A constants */
    uint8_t     cmap[96];      /* D3D9 c[i] <- NV2A c[cmap[i]] */
    uint32_t    c_conv, c_tex; /* the translator's own constants */
    uint32_t    c_fog;         /* with NV2A_VS11_PS1X, and the scales after it */
    uint32_t    instructions;  /* arithmetic instructions emitted */
    uint32_t    length;        /* NV2A slots translated */
    uint32_t    hash;          /* of those slots and the start slot */
    /* Relative reads c[a0.x + n]: NV2A constants rel_lo .. rel_lo+rel_n-1 sit
     * in c[0 .. rel_n-1] in order, so a0 indexes them as on the NV2A (an index
     * outside the window reads what the D3D/GL program reads there). rel_n is
     * 0 when the program reads none relatively. */
    uint32_t    rel_lo, rel_n;
    const char *fail;          /* NULL when translated */
} Nv2aVs11Info;

/* Translate the program at `start` (up to its FINAL slot) into `tok`
 * (capacity `cap` tokens). Returns info->ntok. */
uint32_t nv2a_vs11_translate(const uint32_t (*program)[4], uint32_t slots,
                             uint32_t start, uint32_t *tok, uint32_t cap,
                             Nv2aVs11Info *info);

/* NV2A_VS11_GL_DEPTH: oPos.z = 2 z - w for OpenGL's clip volume (z in
 * [-w, w]), with c[c_conv + 1].z = 2; x and y follow c[c_conv] and
 * c[c_conv + 1] as for D3D9 (an OpenGL target with row 0 at the bottom sets
 * c[c_conv].y = 2 scale_y / height and c[c_conv + 1].y = -1). */
#define NV2A_VS11_GL_DEPTH 1u
/* NV2A_VS11_GL_WDEPTH: a w-buffered draw (SET_CONTROL0 Z_PERSPECTIVE). The
 * program's z is ignored; the depth is 1 - n / w, with n a near distance of
 * the caller's choice and a polygon offset b given in units of w:
 *   oPos.z = w - 2 n + 2 n b / max(w, n)
 * from c[c_conv].z = -2 n, c[c_conv].w = 2 n b, c[c_conv + 1].z = n. For
 * Direct3D 9's clip volume (z in [0, w]) the first two are -n and n b. */
#define NV2A_VS11_GL_WDEPTH 2u
/* NV2A_VS11_PS2X: for a pixel shader of nv2a_d3d9_ps2x.h. oT4.x carries what
 * the program writes to oFog (0 when it does not), and the colours and
 * texture coordinates it leaves out, whole or in part, start as the NV2A's
 * (0, 0, 0, 1). Needs c[c_conv + 1].w = 0 and c[c_tex].w = 1. */
#define NV2A_VS11_PS2X 4u
/* NV2A_VS11_PS1X: for a pixel shader of nv2a_d3d9_ps11.h, behind which
 * Direct3D 9 does the fog. oFog is what the program writes there (0 when it
 * does not) * c[c_fog].x + c[c_fog].y: the weight of the pixel shader's
 * colour. The other outputs start as with NV2A_VS11_PS2X, and need the same
 * two constants. NV2A_VS11_SCALE(i), i 1 to 3: oT<i> times
 * c[c_fog + 1 + n] for the n-th such stage, as c_tex does for oT0. */
#define NV2A_VS11_PS1X 8u
#define NV2A_VS11_SCALE(i) (8u << (i))
/* NV2A_VS11_WCLAMP, with NV2A_VS11_GL_WDEPTH: a vertex nearer than n gets the
 * depth 0, for a clip volume that cuts it off there (the NV2A clamps depth
 * with SET_ZMIN_MAX_CONTROL's clamp: full-screen rectangles at w = 1). */
#define NV2A_VS11_WCLAMP 128u
uint32_t nv2a_vs11_translate_ex(const uint32_t (*program)[4], uint32_t slots,
                                uint32_t start, uint32_t *tok, uint32_t cap,
                                Nv2aVs11Info *info, uint32_t flags);

/* The cache key of the program at `start`: the hash translate() stores in
 * info.hash, without translating (0 when there is no FINAL slot). */
uint32_t nv2a_vs11_hash(const uint32_t (*program)[4], uint32_t slots, uint32_t start);

/* The D3D9 declaration usage and usage index of input v[n] (the values are
 * D3DDECLUSAGE_* numbers), as the shader's dcl tokens declare them. */
void nv2a_vs11_usage(uint32_t n, uint32_t *usage, uint32_t *index);

#endif
