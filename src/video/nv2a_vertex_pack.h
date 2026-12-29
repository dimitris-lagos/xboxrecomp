#ifndef NV2A_VERTEX_PACK_H
#define NV2A_VERTEX_PACK_H

/* The inputs a vertex shader reads, written vertex by vertex straight into
 * the vertex buffer: each as small as the title keeps it, in the types every
 * vs_1_1 card takes. No Direct3D in here.
 *
 * Written in rows, one vertex after the other and each byte once, because the
 * place is a locked dynamic buffer: write-combined memory, which is fast only
 * when it is filled in order and never read. One input after the other over
 * the whole batch (as before) would need a buffer in between and a copy.
 *
 * A draw's inputs become a few "runs": inputs that lie side by side in the
 * title's vertex and are taken as they are make one copy; a packed normal
 * (11:11:10) is three table look-ups instead of three divisions; an input
 * without an array is a copy that does not move on. */

#include "nv2a_gpu_backend.h"
#include <stdint.h>
#include <string.h>
#if defined(_M_IX86) || defined(_M_X64) || defined(__SSE__)
#include <xmmintrin.h>
#define NV2A_PACK_FETCH(p) _mm_prefetch((const char *)(p), _MM_HINT_NTA)
#else
#define NV2A_PACK_FETCH(p) ((void)(p))
#endif

/* How an input lies in a packed vertex. */
enum { VF_NONE, VF_F1, VF_F2, VF_F3, VF_F4, VF_COLOUR, VF_S2, VF_S4 };
static const uint8_t nv2a_vf_bytes[8] = { 0, 4, 8, 12, 16, 4, 4, 8 };

#define NV2A_PACK_AHEAD 256             /* bytes of an array fetched ahead of the reading: four cache lines */

enum { PK_COPY, PK_NORMAL, PK_RGBA, PK_SHORTN, PK_UBYTEN, PK_PAD, PK_DECODE };

typedef struct {
    const uint8_t *at;                  /* this vertex's element */
    uint32_t step;                      /* bytes to the next vertex's; 0: one value for all */
    uint8_t op, words;                  /* PK_, and the 4-byte words it writes */
    uint8_t ahead;                      /* fetch its array ahead of the reading */
    uint8_t have, pad;                  /* PK_PAD: bytes taken, and the short put after them */
    uint32_t type, size;                /* the array's format */
    const uint8_t *base;                /* PK_DECODE: the array, and the bytes of it that can be read */
    uint32_t span;
    const float *current;               /* PK_DECODE: what a vertex past the array reads */
    uint32_t one[4];                    /* step 0: the value */
} Nv2aPackRun;

/* The fields of a packed normal and a normalised byte as floats: the bits
 * nv2a_gpu_attr_decode() gives, taken from it once. */
static uint32_t s_pk_n11[2048], s_pk_n10[1024], s_pk_u8[256];
static int s_pk_ready;

static inline void nv2a_vertex_pack_tables(void)
{
    uint32_t i;
    float f[4];
    for (i = 0; i < 2048; i++) {
        nv2a_gpu_attr_decode(6, 3, (const uint8_t *)&i, f);
        memcpy(&s_pk_n11[i], &f[0], 4);
    }
    for (i = 0; i < 1024; i++) {
        const uint32_t v = i << 22;
        nv2a_gpu_attr_decode(6, 3, (const uint8_t *)&v, f);
        memcpy(&s_pk_n10[i], &f[2], 4);
    }
    for (i = 0; i < 256; i++) {
        const uint8_t b = (uint8_t)i;
        nv2a_gpu_attr_decode(4, 1, &b, f);
        memcpy(&s_pk_u8[i], &f[0], 4);
    }
    s_pk_ready = 1;
}

/* A constant input as a D3DCOLOR, when it is one exactly. */
static inline int nv2a_vf_colour_of(const float v[4], uint32_t *argb)
{
    uint32_t i, c[4];
    for (i = 0; i < 4; i++) {
        if (!(v[i] >= 0.0f && v[i] <= 1.0f))
            return 0;
        c[i] = (uint32_t)(v[i] * 255.0f + 0.5f);
        if ((float)c[i] / 255.0f != v[i])
            return 0;
    }
    *argb = c[3] << 24 | c[0] << 16 | c[1] << 8 | c[2];
    return 1;
}

/* The runs that pack the inputs of `format` (four bits of VF_ an input) of the
 * draw's vertices, in run[0 .. 15]; *stride: the bytes of one packed vertex.
 * Returns how many. */
static inline uint32_t nv2a_vertex_pack_plan(const Nv2aGpuDraw *d, uint64_t format, Nv2aPackRun *run, uint32_t *stride)
{
    const uint32_t count = d->vertex_count;
    uint32_t a, n = 0, st = 0, k;

    if (!s_pk_ready)
        nv2a_vertex_pack_tables();
    for (a = 0; a < 16; a++) {
        const Nv2aGpuAttr *at = &d->attr[a];
        const uint32_t v = (uint32_t)(format >> (4 * a)) & 7, bytes = nv2a_vf_bytes[v];
        Nv2aPackRun *r = &run[n];
        if (!v)
            continue;
        st += bytes;
        r->at = at->data;
        r->step = at->stride;
        r->op = PK_COPY;
        r->words = (uint8_t)(bytes / 4);
        r->type = at->type;
        r->size = at->size;
        r->ahead = 0;
        if (!at->data) {
            uint32_t c;
            memcpy(r->one, at->current, 16);
            if (v == VF_COLOUR && nv2a_vf_colour_of(at->current, &c))
                r->one[0] = c;
            r->at = (const uint8_t *)r->one;
            r->step = 0;
        } else if (v == VF_COLOUR && at->type == 4) {       /* R,G,B,A in memory */
            r->op = PK_RGBA;
        } else if (v == VF_COLOUR || v == VF_S2 || v == VF_S4 || (at->type == 2 && v != VF_F4)) {
            const uint32_t have = nv2a_gpu_attr_bytes(at->type, at->size);
            if (have != bytes) {                            /* one short of two, three of four */
                r->op = PK_PAD;
                r->have = (uint8_t)(have < bytes ? have : bytes);
                r->pad = v == VF_S4;
            }
        } else {
            const uint32_t have = nv2a_gpu_attr_bytes(at->type, at->size);
            const int whole = !count || (uint64_t)(count - 1) * at->stride + have <= at->span;
            if (whole && at->type == 6 && v == VF_F3) {
                r->op = PK_NORMAL;
            } else if (whole && at->type == 1 && at->size && v == VF_F1 + at->size - 1) {
                r->op = PK_SHORTN;
            } else if (whole && at->type == 4 && at->size && v == VF_F1 + at->size - 1) {
                r->op = PK_UBYTEN;
            } else if (!(whole && at->type == 2 && at->size == 4 && v == VF_F4)) {
                r->op = PK_DECODE;
                r->base = at->data;
                r->span = at->span;
                r->current = at->current;
            }
        }
        /* beside the copy before it in the title's vertex too: one copy */
        if (n && r->op == PK_COPY && r->step && run[n - 1].op == PK_COPY && run[n - 1].step == r->step
            && run[n - 1].at + 4u * run[n - 1].words == r->at) {
            run[n - 1].words = (uint8_t)(run[n - 1].words + r->words);
            continue;
        }
        if (r->step) {                                      /* the first run of each of the title's arrays */
            r->ahead = 1;
            for (k = 0; k < n; k++)
                if (run[k].ahead && run[k].step == r->step && (size_t)(r->at - run[k].at) < 64)
                    r->ahead = 0;
        }
        n++;
    }
    *stride = st;
    return n;
}

/* Write the `count` vertices of the runs to dst, which is only written, from
 * its start to its end. *bad counts the elements that lay past their array. */
static inline void nv2a_vertex_pack_rows(Nv2aPackRun *run, uint32_t nruns, uint32_t count, void *dst, uint32_t *bad)
{
    uint8_t *o = (uint8_t *)dst;
    uint32_t k, r, i, w;

    if (nruns == 1 && run[0].op == PK_COPY && run[0].step == 4u * run[0].words) {
        memcpy(dst, run[0].at, (size_t)count * run[0].step);    /* the title's vertices as they are */
        return;
    }
    for (k = 0; k < count; k++) {
        for (r = 0; r < nruns; r++) {
            Nv2aPackRun *p = &run[r];
            const uint8_t *s = p->at;
            const uint32_t op = p->op;
            p->at = s + p->step;
            if (p->ahead)
                NV2A_PACK_FETCH(s + NV2A_PACK_AHEAD);
            if (op == PK_COPY) {
                i = p->words;
                do {
                    memcpy(&w, s, 4);
                    memcpy(o, &w, 4);
                    s += 4;
                    o += 4;
                } while (--i);
            } else if (op == PK_NORMAL) {
                memcpy(&w, s, 4);
                memcpy(o, &s_pk_n11[w & 2047], 4);
                memcpy(o + 4, &s_pk_n11[w >> 11 & 2047], 4);
                memcpy(o + 8, &s_pk_n10[w >> 22], 4);
                o += 12;
            } else if (op == PK_RGBA) {
                memcpy(&w, s, 4);
                w = (w & 0xFF00FF00u) | (w >> 16 & 0xFFu) | (w & 0xFFu) << 16;
                memcpy(o, &w, 4);
                o += 4;
            } else if (op == PK_SHORTN) {
                for (i = 0; i < p->words; i++, o += 4) {
                    int16_t h;
                    float f;
                    memcpy(&h, s + 2 * i, 2);
                    f = (float)h / 32767.0f;
                    memcpy(o, &f, 4);
                }
            } else if (op == PK_UBYTEN) {
                for (i = 0; i < p->words; i++, o += 4)
                    memcpy(o, &s_pk_u8[s[i]], 4);
            } else if (op == PK_PAD) {
                const int16_t pad = p->pad;
                for (i = 0; i < p->have; i++)
                    o[i] = s[i];
                if (p->have < 4u * p->words)
                    memcpy(o + p->have, &pad, 2);
                o += 4u * p->words;
            } else {
                float f[4];
                if ((size_t)(s - p->base) + nv2a_gpu_attr_bytes(p->type, p->size) <= p->span) {
                    nv2a_gpu_attr_decode(p->type, p->size, s, f);
                } else {
                    memcpy(f, p->current, 16);
                    (*bad)++;
                }
                memcpy(o, f, 4u * p->words);
                o += 4u * p->words;
            }
        }
    }
}

#endif
