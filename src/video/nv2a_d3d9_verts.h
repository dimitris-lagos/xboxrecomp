#ifndef NV2A_D3D9_VERTS_H
#define NV2A_D3D9_VERTS_H

#include <stdint.h>
#include "../kernel/nv2a_gpu_backend.h"

/* D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_SPECULAR | D3DFVF_TEX1. The
 * specular colour's alpha is the fog factor (1: no fog) while the title has
 * fog on, which is where Direct3D 9 looks for a pre-transformed vertex's. */
typedef struct { float x, y, z, rhw; uint32_t diffuse, specular; float u, v; } Nv2aD3d9Vtx;

typedef struct {
    uint32_t triangles;
    uint32_t behind_eye;        /* nothing of it in front of the eye: left out */
    uint32_t clipped;           /* reached behind the eye or far off the target: cut */
    uint32_t skipped_prims;
    uint32_t skipped_lit;
    uint32_t skipped_no_interp;
    uint32_t bad_attr;
} Nv2aD3d9VtxStats;

/* The batch as a triangle list, every triangle wound as the title's primitive
 * winds it. One that is cut (six planes, a corner more for each) may become
 * seven: NV2A_D3D9_MAX_VERTS(index_count) fits any but a batch of little else. */
#define NV2A_D3D9_MAX_VERTS(indices) (9u * (indices) + 21u)
uint32_t nv2a_d3d9_build_triangles(const Nv2aGpuDraw *d, float scale_x, float scale_y,
                                   float zmax, Nv2aD3d9Vtx *out, uint32_t cap,
                                   Nv2aD3d9VtxStats *st);
/* The same, and each vertex's r and q (stage 0) in rq[], which holds `cap`
 * pairs: a volume texture is looked up at r / q. NULL leaves them out. */
uint32_t nv2a_d3d9_build_triangles_rq(const Nv2aGpuDraw *d, float scale_x, float scale_y,
                                      float zmax, Nv2aD3d9Vtx *out, float (*rq)[2],
                                      uint32_t cap, Nv2aD3d9VtxStats *st);

/* The fog factor (1: none) of a fog distance, from the register mirror. */
float nv2a_d3d9_fog_factor(const uint32_t *regs, float dist);

#endif
