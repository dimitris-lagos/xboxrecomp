/*
 * NV2A register combiners -> Direct3D 9 ps_2_x shader tokens.
 *
 * ps_1_1 (nv2a_d3d9_ps11.h) holds eight arithmetic instructions, enough for a
 * simple material only. A GPU with ps_2_x runs every combiner program: all
 * eight general stages, the output bias, the LSB mux, blue-to-alpha, the
 * final combiner's sum and product, and the fog factor, step for step as the
 * executor's evaluator (src/kernel/nv2a_combiner.c) computes them. Not
 * ps_3_0: Direct3D 9 pairs that with vs_3_0 only, and the vertex programs are
 * vs_1_1 (nv2a_d3d9_vs11.h) or pre-transformed vertices. Pure C, no Direct3D
 * headers.
 *
 * Constants: c[0 .. NV2A_RCFP_LOCALS-1] are nv2a_rcfp_locals()'s (the OpenGL
 * back end's fragment programs take the same), so a combiner's colours do not
 * make a new shader. The literals follow as def instructions.
 *
 * Fog reads its coordinate from t4.x, which the vertex shader writes when it
 * was translated with NV2A_VS11_PS2X.
 */
#ifndef NV2A_D3D9_PS2X_H
#define NV2A_D3D9_PS2X_H

#include <stdint.h>
#include "nv2a_combiner.h"

#define NV2A_PS2X_MAX_TOKENS 2048

/* What besides the combiner words decides the shader. */
typedef struct {
    uint8_t  kind[4];      /* NV2A_RCFP_*: how each stage is sampled */
    uint8_t  scaled;       /* bit i: stage i's coordinates times c[19 + i] */
    uint8_t  has_v1;       /* the vertices carry a specular colour, else 0 */
    uint8_t  pad[2];
    uint32_t fog;          /* 0: factor 1; SET_FOG_MODE | NV2A_RCFP_FOG_ON: t4.x
                            * is the fog distance; NV2A_PS2X_FOG_FACTOR: t4.x is
                            * the factor itself */
} Nv2aPs2xKey;
#define NV2A_PS2X_FOG_FACTOR 0x20000u

typedef struct {
    uint32_t    ntok;
    uint32_t    textures;       /* bit i: stage i is sampled */
    uint32_t    texcoords;      /* bit i: stage i passes its coordinates */
    uint32_t    temps;          /* r# used */
    uint32_t    instructions;
    const char *fail;
} Nv2aPs2xInfo;

/* The shader for `rc` and `key`; returns its token count, 0 when it needs
 * more than max_temps registers or max_instr instructions (the device's
 * D3DPSHADERCAPS2_0) or `cap` tokens (info->fail says which). */
uint32_t nv2a_ps2x_translate(const Nv2aCombiner *rc, const Nv2aPs2xKey *key,
                             uint32_t max_temps, uint32_t max_instr,
                             uint32_t *tok, uint32_t cap, Nv2aPs2xInfo *info);

#endif
