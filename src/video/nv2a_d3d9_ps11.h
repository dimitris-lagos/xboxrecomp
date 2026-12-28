/*
 * NV2A register combiners -> Direct3D 9 ps_1_1 .. ps_1_3 shader tokens.
 *
 * GeForce3/4-class GPUs run ps_1_1 to ps_1_3: eight arithmetic instructions,
 * each a pair of an RGB and an alpha operation, on two temporaries and the
 * four texture registers. A combiner stage does more than such a pair (two
 * products and their sum, for RGB and for alpha), so a title's eight stages do
 * not map one to one. This is a small compiler instead:
 *
 *   build     the stages become a graph of values: constants folded, products
 *             with 0 and 1 gone, copies read through, equal values shared;
 *   compile   sums are laid out as multiply-adds, and the operations placed
 *             in instruction pairs and registers by a bounded search. What
 *             does not fit into one shader and is a sum is drawn in several
 *             passes that add up in the target.
 *
 * It writes the D3D9 token stream itself (Windows XP has no shader compiler
 * for these versions). The combiner semantics are the CPU evaluator's
 * (src/kernel/nv2a_combiner.c). Pure C, no Direct3D headers.
 *
 * Between two steps a combiner holds [-1, 1]. So does the GPU this is for; a
 * later one keeps more, and gets a _sat wherever a value that is never
 * negative can pass 1.
 *
 * Fog: Direct3D 9's own, behind the pixel shader. A final combiner that mixes
 * its result with the fog colour by the fog factor is split accordingly:
 * `fogged` passes want the fog on, the others do not.
 */
#ifndef NV2A_D3D9_PS11_H
#define NV2A_D3D9_PS11_H

#include <stdint.h>
#include "nv2a_combiner.h"

#define NV2A_PS11_MAX_TOKENS 128
#define NV2A_PS11_MAX_PASSES 4
#define NV2A_PS11_NODES 160

/* What the draw wants of the shader. */
#define NV2A_PS11_ALPHA 1u      /* alpha counts in the first pass: written, tested or blended by */
#define NV2A_PS11_ALPHA_ADD 2u  /* ... in the passes after it */
#define NV2A_PS11_ONE_PASS 4u   /* the draw cannot be split */
#define NV2A_PS11_FOG 8u        /* fog is on; else its factor is 1 */
#define NV2A_PS11_1_3 16u       /* ps_1_3: three texture registers in an instruction */

typedef struct {
    uint8_t node, blue, mod;    /* blue: the .b of an RGB value, for alpha */
} Nv2aPs11Arg;

typedef struct {
    uint8_t kind, scalar, op, shift, sat, gray, reg, na, neg;
    uint8_t inv_of;             /* a constant that is 1 - this one, 0: none known */
    Nv2aPs11Arg a[3];
    float lo, hi;
    float v[3];                 /* a constant's value; not part of the structure */
} Nv2aPs11Node;

typedef struct {
    Nv2aPs11Node node[NV2A_PS11_NODES];
    uint32_t n;
    Nv2aPs11Arg in[4], out[4];  /* the RGB result's terms: fogged, and not */
    uint32_t nin, nout;
    Nv2aPs11Arg alpha;
    uint32_t flags;             /* NV2A_PS11_* asked for */
    uint32_t textures, texcoords;   /* bit i: t[i] samples / passes coordinates through */
    int fog_mixed;              /* the final combiner mixes with the fog colour */
    int fog_inverse;            /* the fog factor weighs the fog colour, not the result */
    uint64_t hash;              /* of the structure: graphs with the same one share shaders */
    const char *fail;
} Nv2aPs11Graph;

typedef struct {
    uint32_t tok[NV2A_PS11_MAX_TOKENS], ntok;
    uint32_t instructions;
    int fogged;
    uint32_t nconst;
    uint8_t c_rgb[8], c_a[8];   /* c[i].rgb and c[i].a: the graph's constants (0: none) */
} Nv2aPs11Pass;

typedef struct {
    uint32_t passes;
    Nv2aPs11Pass pass[NV2A_PS11_MAX_PASSES];
    const char *fail;           /* NULL when compiled */
} Nv2aPs11Program;

/* The graph of `rc`; 0 with g->fail when ps_1_x cannot express it. fog_color:
 * SET_FOG_COLOR (red in bits 0-7), which a program can read with the fog off. */
int nv2a_ps11_build(const Nv2aCombiner *rc, uint32_t flags, uint32_t fog_color,
                    Nv2aPs11Graph *g);
/* Its shaders; 0 with p->fail when they do not fit. */
int nv2a_ps11_compile(const Nv2aPs11Graph *g, Nv2aPs11Program *p);
/* The constants of one pass for the values in `g`, a graph with the
 * structure `p` was compiled from. */
void nv2a_ps11_constants(const Nv2aPs11Graph *g, const Nv2aPs11Pass *p, float c[8][4]);

#endif
