/*
 * CPU vertex transformation for the NV2A D3D9 back end.
 *
 * GeForce 3 / GeForce 4 under Windows XP has no vertex shaders here; every
 * vertex is computed on the CPU and fed to D3D9 as pre-transformed, lit
 * vertices (D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1).  This file is
 * pure C with no Direct3D and no windows.h so it can be unit-tested anywhere.
 *
 * Three XF modes are supported:
 *   NV2A_GPU_XF_PROGRAM  -- run the interpreter's vertex program;
 *   NV2A_GPU_XF_FIXED    -- multiply position by the 4x4 composite matrix;
 *   NV2A_GPU_XF_SCREEN   -- attribute 0 is already in logical pixels.
 */
#include "nv2a_d3d9_verts.h"
#include "../kernel/nv2a_gpu_backend.h"
#include "../kernel/nv2a_vsh_interp.h"
#include <string.h>
#include <stdlib.h>

/* --------------------------------------------------------------------------
 * Helpers
 * -------------------------------------------------------------------------- */

/* Clamp four [0,1] floats to [0,255] with rounding and pack as 0xAARRGGBB. */
static uint32_t pack_color(float r, float g, float b, float a)
{
    uint32_t ur = (uint32_t)(r * 255.0f + 0.5f);
    uint32_t ug = (uint32_t)(g * 255.0f + 0.5f);
    uint32_t ub = (uint32_t)(b * 255.0f + 0.5f);
    uint32_t ua = (uint32_t)(a * 255.0f + 0.5f);
    if (ur > 255) ur = 255;
    if (ug > 255) ug = 255;
    if (ub > 255) ub = 255;
    if (ua > 255) ua = 255;
    return (ua << 24) | (ur << 16) | (ug << 8) | ub;
}

/* Scratch storage: one transformed vertex per input vertex number.
 * Grown with realloc; never freed (the function is short-lived per draw). */
static Nv2aD3d9Vtx *scratch_vtx = NULL;
static uint32_t     scratch_cap = 0;

/* --------------------------------------------------------------------------
 * Public API
 * -------------------------------------------------------------------------- */

uint32_t nv2a_d3d9_build_triangles(const Nv2aGpuDraw *d, float scale_x, float scale_y,
                                   float zmax, Nv2aD3d9Vtx *out, uint32_t cap,
                                   Nv2aD3d9VtxStats *st)
{
    memset(st, 0, sizeof(Nv2aD3d9VtxStats));

    /* Points and lines are handled in phase B; skip them here. */
    if (d->primitive < 5 || d->primitive > 10) {
        st->skipped_prims = 1;
        return 0;
    }

    /* PROGRAM mode requires the interpreter's program to be loaded. */
    if (d->xf.mode == NV2A_GPU_XF_PROGRAM) {
        if (d->xf.program != nv2a_vsh_program_memory()) {
            st->skipped_no_interp = 1;
            return 0;
        }
    }

    /* ---- Phase 1: transform each distinct vertex once -------------------- */

    uint32_t v_count = d->vertex_count;
    if (scratch_cap < v_count) {
        Nv2aD3d9Vtx *ns = (Nv2aD3d9Vtx *)realloc(scratch_vtx, v_count * sizeof(*ns));
        if (!ns) return 0;
        scratch_vtx = ns;
        scratch_cap = v_count;
    }

    for (uint32_t i = 0; i < v_count; i++) {
        /* global vertex number           */
        float in[NV2A_VSH_INPUTS][4];        /* inputs for the vertex program    */
        int had_bad = 0;

        /* Fetch each attribute.  When data == NULL there is no array; use
         * the current value left by SET_VERTEX_DATA*.  When the element
         * offset plus its decoded byte span exceeds attr->span the element
         * is out of bounds; fall back to current and record the error. */
        for (uint32_t a = 0; a < NV2A_GPU_ATTRS; a++) {
            const Nv2aGpuAttr *at = &d->attr[a];
            if (at->data) {
                size_t off = (size_t)i * at->stride;
                uint32_t bytes = nv2a_gpu_attr_bytes(at->type, at->size);
                if (off + bytes <= at->span) {
                    nv2a_gpu_attr_decode(at->type, at->size, at->data + off, in[a]);
                } else {
                    memcpy(in[a], at->current, sizeof(at->current));
                    had_bad = 1;
                }
            } else {
                memcpy(in[a], at->current, sizeof(at->current));
            }
        }
        if (had_bad) st->bad_attr++;

        if (d->xf.mode == NV2A_GPU_XF_PROGRAM) {
            /* Run the interpreter's vertex program.  Inputs in[a] (a < 16)
             * come from the attributes above.  Returns 0 when no FINAL
             * instruction was found inside program memory -- treat as a
             * bad vertex and skip it. */
            Nv2aVshOutput vout;
            if (!nv2a_vsh_run(in, &vout)) {
                scratch_vtx[i].rhw = -1.0f;   /* sentinel: skip later       */
                continue;
            }
            /* out.pos.x/y are logical pixels, out.pos.z is depth units,
             * out.pos.w is clip-space w.  When w is +0.0 the title did not
             * perturb it (identical bits to +0.0f); replace by 1 so rhw is
             * finite.  Scale x/y by the surface's aa factor, normalise z to
             * [0,1] via zmax, and compute rhw = 1/w. */
            float w = vout.pos[3];
            uint32_t w_bits;
            memcpy(&w_bits, &w, sizeof(w_bits));
            if (w_bits == 0) w = 1.0f;
            if (w <= 0.0f) {
                scratch_vtx[i].rhw = -1.0f;
                continue;
            }
            scratch_vtx[i].x      = vout.pos[0] * scale_x;
            scratch_vtx[i].y      = vout.pos[1] * scale_y;
            scratch_vtx[i].z      = vout.pos[2] / zmax;
            scratch_vtx[i].rhw    = 1.0f / w;
            scratch_vtx[i].diffuse = pack_color(vout.d0[0], vout.d0[1],
                                                vout.d0[2], vout.d0[3]);
            scratch_vtx[i].u = vout.tex[0][0];
            scratch_vtx[i].v = vout.tex[0][1];

        } else if (d->xf.mode == NV2A_GPU_XF_FIXED) {
            /* c = composite * position, where composite is 16 floats stored
             * row-major and position is attribute 0 (x,y,z,w). */
            const float *p = in[0];
            const float *mat = d->xf.composite;
            float c[4];
            for (uint32_t j = 0; j < 4; j++) {
                c[j] = mat[j*4+0]*p[0] + mat[j*4+1]*p[1] +
                       mat[j*4+2]*p[2] + mat[j*4+3]*p[3];
            }
            /* c.w <= 0 means the vertex is behind the eye; D3D9 will not
             * rasterise pre-transformed vertices with w <= 0. */
            if (c[3] <= 0.0f) {
                scratch_vtx[i].rhw = -1.0f;
                continue;
            }
            /* Screen-space: divide by w and add viewport offset. */
            float sx = c[0] / c[3] + d->xf.viewport_offset[0];
            float sy = c[1] / c[3] + d->xf.viewport_offset[1];
            float sz = c[2] / c[3] + d->xf.viewport_offset[2];
            scratch_vtx[i].x      = sx * scale_x;
            scratch_vtx[i].y      = sy * scale_y;
            scratch_vtx[i].z      = sz / zmax;
            scratch_vtx[i].rhw    = 1.0f / c[3];
            /* Colour comes from the named diffuse attribute (already decoded
             * to R,G,B,A in [0,1]).  Texture coords from the named texcoord
             * attribute. */
            const float *col = in[d->xf.color_attr];
            scratch_vtx[i].diffuse = pack_color(col[0], col[1], col[2], col[3]);
            const float *tc = in[d->xf.texcoord_attr];
            scratch_vtx[i].u = tc[0];
            scratch_vtx[i].v = tc[1];
            if (d->xf.lighting) st->skipped_lit = 1;

        } else { /* NV2A_GPU_XF_SCREEN */
            /* Attribute 0 is (x, y, z) already in logical surface pixels.
             * Apply AA scale, normalise z, set rhw = 1. */
            scratch_vtx[i].x      = in[0][0] * scale_x;
            scratch_vtx[i].y      = in[0][1] * scale_y;
            scratch_vtx[i].z      = in[0][2] / zmax;
            scratch_vtx[i].rhw    = 1.0f;
            const float *col = in[d->xf.color_attr];
            scratch_vtx[i].diffuse = pack_color(col[0], col[1], col[2], col[3]);
            const float *tc = in[d->xf.texcoord_attr];
            scratch_vtx[i].u = tc[0];
            scratch_vtx[i].v = tc[1];
            if (d->xf.lighting) st->skipped_lit = 1;
        }
    }

    /* ---- Phase 2: expand the index list into triangle vertices -------------
     *
     * Each primitive type consumes a different number of indices per triangle
     * and may emit more than one triangle per "step".  We check cap before
     * emitting each triangle so we never overflow the caller's buffer. */

    uint32_t out_idx = 0;
    uint32_t k = 0;

    while (k < d->index_count) {
        uint32_t i0, i1, i2;
        int emit_one = 0;

        if (d->primitive == 5) {               /* triangle list, step 3      */
            if (k + 2 >= d->index_count) break;
            i0 = d->indices[k];   i1 = d->indices[k+1];   i2 = d->indices[k+2];
            k += 3;
            emit_one = 1;
        } else if (d->primitive == 6) {         /* triangle strip, step 1     */
            if (k + 2 >= d->index_count) break;
            i0 = d->indices[k];   i1 = d->indices[k+1];   i2 = d->indices[k+2];
            k += 1;
            emit_one = 1;
        } else if (d->primitive == 7 || d->primitive == 10) { /* fan / polygon */
            /* Fan/polygon: first vertex is indices[0], then each pair
             * (indices[k], indices[k+1]) forms a triangle. */
            if (k == 0 && d->index_count < 3) break;
            if (k + 1 >= d->index_count) break;
            i0 = d->indices[0];
            i1 = d->indices[k];
            i2 = d->indices[k+1];
            k += 1;
            emit_one = 1;
        } else if (d->primitive == 8) {         /* quad list, step 4          */
            /* Two triangles per quad: (i,i+1,i+2) and (i,i+2,i+3). */
            if (k + 3 >= d->index_count) break;
            i0 = d->indices[k];   i1 = d->indices[k+1];   i2 = d->indices[k+2];
            /* Triangle 1 */
            if (out_idx + 3 > cap) break;
            {
                uint32_t vi[3] = {i0, i1, i2};
                uint32_t bi = 0;
                for (int t = 0; t < 3; t++) {
                    uint32_t vi2 = vi[t];
                    if (scratch_vtx[vi2 - d->first].rhw < 0.0f) { bi = 1; break; }
                }
                if (!bi) {
                    out[out_idx++] = scratch_vtx[i0 - d->first];
                    out[out_idx++] = scratch_vtx[i1 - d->first];
                    out[out_idx++] = scratch_vtx[i2 - d->first];
                    st->triangles++;
                } else {
                    st->behind_eye++;
                }
            }
            /* Triangle 2 */
            if (out_idx + 3 > cap) break;
            i0 = d->indices[k];   i1 = d->indices[k+2];   i2 = d->indices[k+3];
            {
                uint32_t vi[3] = {i0, i1, i2};
                uint32_t bi = 0;
                for (int t = 0; t < 3; t++) {
                    uint32_t vi2 = vi[t];
                    if (scratch_vtx[vi2 - d->first].rhw < 0.0f) { bi = 1; break; }
                }
                if (!bi) {
                    out[out_idx++] = scratch_vtx[i0 - d->first];
                    out[out_idx++] = scratch_vtx[i1 - d->first];
                    out[out_idx++] = scratch_vtx[i2 - d->first];
                    st->triangles++;
                } else {
                    st->behind_eye++;
                }
            }
            k += 4;
            continue;
        } else if (d->primitive == 9) {         /* quad strip, step 2         */
            /* Two triangles per quad: (i,i+1,i+3) and (i,i+3,i+2). */
            if (k + 3 >= d->index_count) break;
            i0 = d->indices[k];   i1 = d->indices[k+1]; i2 = d->indices[k+3];
            /* Triangle 1 */
            if (out_idx + 3 > cap) break;
            {
                uint32_t vi[3] = {i0, i1, i2};
                uint32_t bi = 0;
                for (int t = 0; t < 3; t++) {
                    uint32_t vi2 = vi[t];
                    if (scratch_vtx[vi2 - d->first].rhw < 0.0f) { bi = 1; break; }
                }
                if (!bi) {
                    out[out_idx++] = scratch_vtx[i0 - d->first];
                    out[out_idx++] = scratch_vtx[i1 - d->first];
                    out[out_idx++] = scratch_vtx[i2 - d->first];
                    st->triangles++;
                } else {
                    st->behind_eye++;
                }
            }
            /* Triangle 2 */
            if (out_idx + 3 > cap) break;
            i0 = d->indices[k];   i1 = d->indices[k+3]; i2 = d->indices[k+2];
            {
                uint32_t vi[3] = {i0, i1, i2};
                uint32_t bi = 0;
                for (int t = 0; t < 3; t++) {
                    uint32_t vi2 = vi[t];
                    if (scratch_vtx[vi2 - d->first].rhw < 0.0f) { bi = 1; break; }
                }
                if (!bi) {
                    out[out_idx++] = scratch_vtx[i0 - d->first];
                    out[out_idx++] = scratch_vtx[i1 - d->first];
                    out[out_idx++] = scratch_vtx[i2 - d->first];
                    st->triangles++;
                } else {
                    st->behind_eye++;
                }
            }
            k += 2;
            continue;
        } else {
            break;
        }

        if (!emit_one) continue;

        /* Drop the triangle when any vertex is behind the eye; pre-transformed
         * vertices are not clipped by D3D9. */
        if (scratch_vtx[i0 - d->first].rhw < 0.0f ||
            scratch_vtx[i1 - d->first].rhw < 0.0f ||
            scratch_vtx[i2 - d->first].rhw < 0.0f) {
            st->behind_eye++;
            continue;
        }
        if (out_idx + 3 > cap) break;
        out[out_idx++] = scratch_vtx[i0 - d->first];
        out[out_idx++] = scratch_vtx[i1 - d->first];
        out[out_idx++] = scratch_vtx[i2 - d->first];
        st->triangles++;
    }

    return out_idx;
}
