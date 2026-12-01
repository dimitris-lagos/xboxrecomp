/*
 * NV2A register combiners -> ARB_fragment_program text.
 *
 * Every general stage and the final combiner, step for step as the
 * executor's evaluator (src/kernel/nv2a_combiner.c) computes them: input
 * mappings, products or dot products, sums or the r0.a mux, output scale and
 * bias, the [-1, 1] clamp, blue-to-alpha, both portions read before either
 * writes. ARB_fragment_program has no 8-instruction limit, so nothing is
 * refused. GPUs with it (the development PC's) draw the combiners exactly; a
 * GeForce3/4 has NV_register_combiners instead. Pure C, no OpenGL headers.
 *
 * Inputs: fragment.color.primary/secondary are v0/v1, texture[i] with
 * fragment.texcoord[i] (times a scale) is stage i. The program's constants
 * live in program.local (nv2a_rcfp_locals): the stage factors, the final
 * combiner's, fog, and each stage's coordinate scale. Fog: (fog colour,
 * factor), the factor from fragment.fogcoord (the vertex program's oFog) by
 * SET_FOG_MODE and SET_FOG_PARAMS, saturated; 1 with fog off.
 */
#ifndef NV2A_GL_RCFP_H
#define NV2A_GL_RCFP_H

#include <stddef.h>
#include <stdint.h>
#include "nv2a_combiner.h"

/* How stage i is sampled (what is bound to texture unit i). */
enum {
    NV2A_RCFP_NONE = 0,     /* reads (0, 0, 0, 0) */
    NV2A_RCFP_2D,
    NV2A_RCFP_RECT,
    NV2A_RCFP_3D,
    NV2A_RCFP_CUBE,
    NV2A_RCFP_TEXCOORD      /* pass-through: the coordinates as a colour */
};

#define NV2A_RCFP_LOCALS 26

/* The program for `rc` with stages sampled as `kind`; returns its length,
 * 0 when `cap` is too small. The text does not depend on the combiners'
 * constants (factor0/1, final_c0/1): those are locals. */
/* fog_mode: 0 with fog off (or no fog coordinate: the CPU path), else
 * SET_FOG_MODE | NV2A_RCFP_FOG_ON. */
#define NV2A_RCFP_FOG_ON 0x10000u
size_t nv2a_rcfp_text(const Nv2aCombiner *rc, const uint8_t kind[4], uint32_t fog_mode,
                      char *out, size_t cap);

/* program.local[0 .. NV2A_RCFP_LOCALS-1] for `rc`: c0 of stages 0-7, c1 of
 * stages 0-7, the final combiner's c0 and c1, fog, each stage's coordinate
 * scale (s, t, 1, 1), what v1 is multiplied by: 1 when the vertices carry a
 * specular colour (a vertex program writes it), 0 when they do not (the CPU
 * path draws the diffuse colour only), the fog colour (SET_FOG_COLOR, red in
 * bits 0-7) and SET_FOG_PARAMS 0 and 1. */
void nv2a_rcfp_locals(const Nv2aCombiner *rc, const float scale[4][2], int has_v1,
                      uint32_t fog_color, float fog_p0, float fog_p1,
                      float loc[NV2A_RCFP_LOCALS][4]);

#endif
