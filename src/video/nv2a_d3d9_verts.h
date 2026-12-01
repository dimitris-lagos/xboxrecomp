#ifndef NV2A_D3D9_VERTS_H
#define NV2A_D3D9_VERTS_H

#include <stdint.h>
#include "../kernel/nv2a_gpu_backend.h"

typedef struct { float x, y, z, rhw; uint32_t diffuse; float u, v; } Nv2aD3d9Vtx;

typedef struct {
    uint32_t triangles;
    uint32_t behind_eye;
    uint32_t skipped_prims;
    uint32_t skipped_lit;
    uint32_t skipped_no_interp;
    uint32_t bad_attr;
} Nv2aD3d9VtxStats;



uint32_t nv2a_d3d9_build_triangles(const Nv2aGpuDraw *d, float scale_x, float scale_y,
                                   float zmax, Nv2aD3d9Vtx *out, uint32_t cap,
                                   Nv2aD3d9VtxStats *st);

#endif
