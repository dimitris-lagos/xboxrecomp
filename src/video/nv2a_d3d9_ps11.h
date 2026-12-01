/*
 * NV2A register combiners -> Direct3D 9 ps_1_1 shader tokens.
 *
 * ps_1_x was modelled on NVIDIA's register combiners, so a combiner stage
 * maps onto a few instructions: input mappings become source modifiers
 * (1-x, _bias, _bx2, negation), output scales instruction modifiers (_x2,
 * _x4, _d2), AB/CD products mul or dp3, the sum mad/add, the mux cnd on
 * r0.a, and the final combiner lrp + add. spare0/spare1 are r0/r1, the
 * texture stages t0-t3 (tex, or texcoord for a pass-through stage), the
 * colours v0/v1, the stage factors and the zero and fog registers constants.
 *
 * Refused (info.fail says why; the caller keeps its fixed-function stage 0):
 * more than 8 arithmetic instructions or 8 constants, writes to v0/v1, an
 * output bias, the LSB mux, blue-to-alpha, a result that a later write of
 * the same stage would clobber, texture modes other than 2D/3D/cube/
 * pass-through. Pure C, no Direct3D headers.
 *
 * Fog: the combiners' fog register reads (0, 0, 0, 0): factor 0, no fog (the
 * final combiner mixes fog.a * fog colour + (1 - fog.a) * colour) -- until
 * the fixed-function fog after the shader is wired.
 */
#ifndef NV2A_D3D9_PS11_H
#define NV2A_D3D9_PS11_H

#include <stdint.h>
#include "nv2a_combiner.h"

#define NV2A_PS11_MAX_TOKENS 512

typedef struct {
    uint32_t    ntok;
    uint32_t    textures;      /* bit i: stage i is sampled (tex) */
    uint32_t    texcoords;     /* bit i: stage i passes its coordinates */
    uint32_t    nconst;        /* c[0 .. nconst-1] below */
    float       c[8][4];       /* the constants' values, r g b a */
    uint32_t    instructions;  /* arithmetic, co-issued pairs counted once */
    const char *fail;
} Nv2aPs11Info;

uint32_t nv2a_ps11_translate(const Nv2aCombiner *rc, uint32_t *tok, uint32_t cap,
                             Nv2aPs11Info *info);

#endif
