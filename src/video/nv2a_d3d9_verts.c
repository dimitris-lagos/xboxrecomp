/*
 * CPU vertex transformation for the NV2A D3D9 back end.
 *
 * GeForce 3 / GeForce 4 under Windows XP has no vertex shaders here; every
 * vertex is computed on the CPU and fed to D3D9 as pre-transformed, lit
 * vertices (Nv2aD3d9Vtx).  This file is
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
#include <math.h>
#include <string.h>
#include <stdlib.h>

/* --------------------------------------------------------------------------
 * Helpers
 * -------------------------------------------------------------------------- */

/* Clamp four [0,1] floats to [0,255] with rounding and pack as 0xAARRGGBB. */
static uint32_t pack_color(float r, float g, float b, float a)
{
    r = r > 0.0f ? r : 0.0f;            /* a negative float to unsigned is not 0 */
    g = g > 0.0f ? g : 0.0f;
    b = b > 0.0f ? b : 0.0f;
    a = a > 0.0f ? a : 0.0f;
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

/* The fog factor for a fog distance, from SET_FOG_ENABLE, _MODE and _PARAMS:
 * the executor's fog_factor(). */
float nv2a_d3d9_fog_factor(const uint32_t *regs, float dist)
{
    uint32_t mode;
    float p[2], f;

    if (!regs || !regs[0x02A4 / 4])
        return 1.0f;
    mode = regs[0x029C / 4];
    memcpy(p, &regs[0x09C0 / 4], sizeof p);
    if (isinf(dist))
        return mode >= 0x801 && mode <= 0x803 ? 0.0f : 1.0f;
    if (mode == 0x800 || mode == 0x802)                     /* EXP, EXP_ABS */
        f = p[0] + exp2f(dist * p[1] * 16.0f) - 1.5f;
    else if (mode == 0x801 || mode == 0x803)                /* EXP2, EXP2_ABS */
        f = p[0] + exp2f(-dist * dist * p[1] * p[1] * 32.0f) - 1.5f;
    else                                                    /* LINEAR, LINEAR_ABS */
        f = p[0] + dist * p[1] - 1.0f;
    if (mode >= 0x802 && mode <= 0x804)
        f = fabsf(f);
    return f >= 0.0f && f <= 1.0f ? f : f < 0.0f ? 0.0f : 1.0f;
}

/* ---- triangles ------------------------------------------------------------
 *
 * A transformed vertex keeps rhw = 1 / w whatever the sign: negative is behind
 * the eye, 0 has no image. Pre-transformed vertices are not clipped by
 * Direct3D 9, so a triangle that reaches behind the eye is cut here, as the
 * executor's raster_xf_clipped() does it: with every corner taken to
 * (x * w, y * w, z * w, w), an affine image of clip space, where colours and
 * coordinates are linear too. Dropping such triangles left the ground under a
 * chase camera out.
 *
 * So is one that reaches further than GUARD pixels off the target: close to
 * the eye a corner lands a hundred thousand pixels away, past what the
 * rasteriser of a pre-transformed vertex can hold, and the triangle came out
 * somewhere else (a building seen through the wall in front of it). */
#define CLIP_W 1e-3f
#define GUARD  4096.0f

typedef struct { float p[4], c[8], uv[2], rq[2]; } ClipVtx;    /* 16 floats */

static void clip_load(const Nv2aD3d9Vtx *v, const float *rq, ClipVtx *o)
{
    float w = 1.0f / v->rhw;
    int i;

    o->p[0] = v->x * w; o->p[1] = v->y * w; o->p[2] = v->z * w; o->p[3] = w;
    for (i = 0; i < 4; i++) {
        o->c[i] = (float)((v->diffuse >> (8 * i)) & 0xFF) / 255.0f;
        o->c[4 + i] = (float)((v->specular >> (8 * i)) & 0xFF) / 255.0f;
    }
    o->uv[0] = v->u; o->uv[1] = v->v;
    o->rq[0] = rq[0]; o->rq[1] = rq[1];
}

static void clip_store(const ClipVtx *v, Nv2aD3d9Vtx *o)
{
    o->rhw = 1.0f / v->p[3];
    o->x = v->p[0] * o->rhw; o->y = v->p[1] * o->rhw; o->z = v->p[2] * o->rhw;
    o->diffuse = pack_color(v->c[2], v->c[1], v->c[0], v->c[3]);
    o->specular = pack_color(v->c[6], v->c[5], v->c[4], v->c[7]);
    o->u = v->uv[0]; o->v = v->uv[1];
}

/* What is left of clip plane `pl` at v: w = CLIP_W, z = near_z * w, and the
 * four sides of the guard band. */
static float clip_dist(const ClipVtx *v, int pl, float near_z)
{
    switch (pl) {
    case 0:  return v->p[3] - CLIP_W;
    case 1:  return v->p[2] - near_z * v->p[3];
    case 2:  return v->p[0] + GUARD * v->p[3];
    case 3:  return GUARD * v->p[3] - v->p[0];
    case 4:  return v->p[1] + GUARD * v->p[3];
    default: return GUARD * v->p[3] - v->p[1];
    }
}

/* Sutherland-Hodgman: polygon in[0..n) against one plane. */
static int clip_plane(const ClipVtx *in, int n, int pl, float near_z, ClipVtx *out)
{
    int i, m = 0;
    size_t k;

    for (i = 0; i < n; i++) {
        const ClipVtx *a = &in[i], *b = &in[(i + 1) % n];
        float da = clip_dist(a, pl, near_z), db = clip_dist(b, pl, near_z);
        if (da >= 0.0f)
            out[m++] = *a;
        if ((da >= 0.0f) != (db >= 0.0f)) {
            const float *fa = (const float *)a, *fb = (const float *)b;
            float s = db / (db - da), t = da / (da - db), *o = (float *)&out[m];
            for (k = 0; k < sizeof *a / sizeof(float); k++)
                o[k] = fa[k] * s + fb[k] * t;
            if (pl == 0)
                out[m].p[3] = CLIP_W;           /* the lerp's rounding can reach 0 */
            else if (pl == 1)
                out[m].p[2] = near_z * out[m].p[3];
            m++;
        }
    }
    return m;
}

typedef struct {
    Nv2aD3d9Vtx *out;
    uint32_t n, cap;
    float near_z;
    Nv2aD3d9VtxStats *st;
    const Nv2aD3d9Vtx *in;
    const float (*rq_in)[2];                    /* by the vertices' places in `in` */
    float (*rq)[2];                             /* r and q beside `out`, or NULL */
} TriOut;

static int in_guard(const Nv2aD3d9Vtx *v)
{
    return v->x >= -GUARD && v->x <= GUARD && v->y >= -GUARD && v->y <= GUARD;
}

/* r and q of input vertex v, (0, 1) when nobody asked for them. */
static const float *tri_rq(const TriOut *t, const Nv2aD3d9Vtx *v)
{
    static const float none[2] = { 0.0f, 1.0f };
    return t->rq ? t->rq_in[v - t->in] : none;
}

static void rq_store(TriOut *t, const float *a, const float *b, const float *c)
{
    memcpy(t->rq[t->n], a, sizeof t->rq[0]);
    memcpy(t->rq[t->n + 1], b, sizeof t->rq[0]);
    memcpy(t->rq[t->n + 2], c, sizeof t->rq[0]);
}

static void tri(TriOut *t, const Nv2aD3d9Vtx *a, const Nv2aD3d9Vtx *b, const Nv2aD3d9Vtx *c)
{
    ClipVtx p[10], q[10];                       /* a corner more per plane */
    int i, n = 3, front = a->rhw > 0.0f && b->rhw > 0.0f && c->rhw > 0.0f;

    if (front && in_guard(a) && in_guard(b) && in_guard(c)) {
        if (t->n + 3 > t->cap)
            return;
        if (t->rq)
            rq_store(t, tri_rq(t, a), tri_rq(t, b), tri_rq(t, c));
        t->out[t->n++] = *a;
        t->out[t->n++] = *b;
        t->out[t->n++] = *c;
        t->st->triangles++;
        return;
    }
    if (a->rhw == 0.0f || b->rhw == 0.0f || c->rhw == 0.0f
        || (a->rhw < 0.0f && b->rhw < 0.0f && c->rhw < 0.0f)) {
        t->st->behind_eye++;
        return;
    }
    clip_load(a, tri_rq(t, a), &p[0]);
    clip_load(b, tri_rq(t, b), &p[1]);
    clip_load(c, tri_rq(t, c), &p[2]);
    for (i = front ? 2 : 0; i < 6 && n; i += 2) {
        n = clip_plane(p, n, i, t->near_z, q);
        n = clip_plane(q, n, i + 1, t->near_z, p);
    }
    if (n < 3) {
        t->st->behind_eye++;
        return;
    }
    t->st->clipped++;
    for (i = 1; i + 1 < n && t->n + 3 <= t->cap; i++) {
        if (t->rq)
            rq_store(t, p[0].rq, p[i].rq, p[i + 1].rq);
        clip_store(&p[0], &t->out[t->n++]);
        clip_store(&p[i], &t->out[t->n++]);
        clip_store(&p[i + 1], &t->out[t->n++]);
        t->st->triangles++;
    }
}

/* Scratch storage: one transformed vertex per input vertex number.
 * Grown with realloc; never freed (the function is short-lived per draw). */
static Nv2aD3d9Vtx *scratch_vtx = NULL;
static uint32_t     scratch_cap = 0;
static float      (*scratch_rq)[2] = NULL;
static uint32_t     scratch_rq_cap = 0;

/* --------------------------------------------------------------------------
 * Public API
 * -------------------------------------------------------------------------- */

uint32_t nv2a_d3d9_build_triangles(const Nv2aGpuDraw *d, float scale_x, float scale_y,
                                   float zmax, Nv2aD3d9Vtx *out, uint32_t cap,
                                   Nv2aD3d9VtxStats *st)
{
    return nv2a_d3d9_build_triangles_rq(d, scale_x, scale_y, zmax, out, NULL, cap, st);
}

uint32_t nv2a_d3d9_build_triangles_rq(const Nv2aGpuDraw *d, float scale_x, float scale_y,
                                      float zmax, Nv2aD3d9Vtx *out, float (*rq)[2],
                                      uint32_t cap, Nv2aD3d9VtxStats *st)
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
    if (rq && scratch_rq_cap < v_count) {
        float (*ns)[2] = (float (*)[2])realloc(scratch_rq, v_count * sizeof(*ns));
        if (!ns) return 0;
        scratch_rq = ns;
        scratch_rq_cap = v_count;
    }

    /* No fog coordinate comes with these, as in the executor's ffp_vertex(). */
    int fog_on = d->regs && d->regs[0x02A4 / 4];
    uint32_t no_spec = pack_color(0.0f, 0.0f, 0.0f, nv2a_d3d9_fog_factor(d->regs, 0.0f));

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
                scratch_vtx[i].rhw = 0.0f;    /* no position: left out      */
                continue;
            }
            /* out.pos.x/y are logical pixels, out.pos.z is depth units,
             * out.pos.w is clip-space w.  When w is +0.0 the title did not
             * perturb it (identical bits to +0.0f); replace by 1 so rhw is
             * finite, and +inf too, the reciprocal of a pre-transformed
             * vertex's 0 (as the executor's transform_vertex).  Scale x/y by
             * the surface's aa factor, normalise z to [0,1] via zmax, and
             * compute rhw = 1/w. */
            float w = vout.pos[3];
            uint32_t w_bits;
            memcpy(&w_bits, &w, sizeof(w_bits));
            if (w_bits == 0 || w_bits == 0x7F800000u) w = 1.0f;
            if (w == 0.0f || w != w) {
                scratch_vtx[i].rhw = 0.0f;
                continue;
            }
            scratch_vtx[i].x      = vout.pos[0] * scale_x;
            scratch_vtx[i].y      = vout.pos[1] * scale_y;
            scratch_vtx[i].z      = vout.pos[2] / zmax;
            scratch_vtx[i].rhw    = 1.0f / w;
            scratch_vtx[i].diffuse = pack_color(vout.d0[0], vout.d0[1],
                                                vout.d0[2], vout.d0[3]);
            scratch_vtx[i].specular = pack_color(vout.d1[0], vout.d1[1], vout.d1[2],
                                                 fog_on ? nv2a_d3d9_fog_factor(d->regs, vout.fog[0])
                                                        : vout.d1[3]);
            scratch_vtx[i].u = vout.tex[0][0];
            scratch_vtx[i].v = vout.tex[0][1];
            if (rq) memcpy(scratch_rq[i], &vout.tex[0][2], sizeof scratch_rq[i]);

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
            /* c.w < 0 is behind the eye, for tri() to cut; 0 has no image. */
            if (!(fabsf(c[3]) > 1e-6f)) {
                scratch_vtx[i].rhw = 0.0f;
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
            scratch_vtx[i].specular = no_spec;
            const float *tc = in[d->xf.texcoord_attr];
            scratch_vtx[i].u = tc[0];
            scratch_vtx[i].v = tc[1];
            if (rq) memcpy(scratch_rq[i], &tc[2], sizeof scratch_rq[i]);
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
            scratch_vtx[i].specular = no_spec;
            const float *tc = in[d->xf.texcoord_attr];
            scratch_vtx[i].u = tc[0];
            scratch_vtx[i].v = tc[1];
            if (rq) memcpy(scratch_rq[i], &tc[2], sizeof scratch_rq[i]);
            if (d->xf.lighting) st->skipped_lit = 1;
        }
    }

    /* ---- Phase 2: expand the index list into triangle vertices ---------- */
    {
        const uint32_t *I = d->indices;
        const Nv2aD3d9Vtx *v = scratch_vtx;
        uint32_t c = d->index_count, f = d->first, k;
        TriOut t;

        t.out = out;
        t.n = 0;
        t.cap = cap;
        t.near_z = d->xf.viewport_offset[2] / zmax;
        t.st = st;
        t.in = v;
        t.rq_in = (const float (*)[2])scratch_rq;
        t.rq = rq;
#define TRI(a, b, e) do { uint32_t i0 = I[a] - f, i1 = I[b] - f, i2 = I[e] - f; \
        if (i0 < v_count && i1 < v_count && i2 < v_count) tri(&t, &v[i0], &v[i1], &v[i2]); \
    } while (0)
        switch (d->primitive) {
        case 5:                                 /* triangle list */
            for (k = 0; k + 2 < c; k += 3)
                TRI(k, k + 1, k + 2);
            break;
        case 6:
            /* A strip: every second triangle has its first two corners
             * swapped, so that all wind the same way. Left as they come, a
             * strip drawn with culling lost every second triangle. */
            for (k = 0; k + 2 < c; k++)
                if (k & 1)
                    TRI(k + 1, k, k + 2);
                else
                    TRI(k, k + 1, k + 2);
            break;
        case 7: case 10:                        /* fan, polygon */
            for (k = 1; k + 1 < c; k++)
                TRI(0, k, k + 1);
            break;
        case 8:                                 /* quad list */
            for (k = 0; k + 3 < c; k += 4) {
                TRI(k, k + 1, k + 2);
                TRI(k, k + 2, k + 3);
            }
            break;
        default:                                /* 9: quad strip */
            for (k = 0; k + 3 < c; k += 2) {
                TRI(k, k + 1, k + 3);
                TRI(k, k + 3, k + 2);
            }
            break;
        }
#undef TRI
        return t.n;
    }
}
