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
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if defined(_M_IX86) || defined(_M_X64) || defined(__SSE__)
#include <xmmintrin.h>
#define NV2A_PACK_FETCH(p) _mm_prefetch((const char *)(p), _MM_HINT_NTA)
#else
#define NV2A_PACK_FETCH(p) ((void)(p))
#endif
#if defined(_M_IX86) && defined(_M_IX86_FP) && _M_IX86_FP >= 1
#define NV2A_PACK_MMX 1                 /* shorts to floats four at a time, with SSE and MMX only */
/* The EMMS is at the end of nv2a_pack_shape(), whose floats are all SSE. */
#pragma warning(disable : 4799 4730)
#endif
#if defined(_MSC_VER)
#define NV2A_PACK_INLINE static __forceinline
#else
#define NV2A_PACK_INLINE static inline __attribute__((always_inline))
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

/* h / 32767.0f, the same bits for every h, without the division: 1/32767 is
 * 2^-15 + 2^-30 + 2^-45 + ..., the first product is exact, and the second one
 * carries enough of the rest for the sum to round as the quotient does. */
#define NV2A_PACK_N1 (1.0f / 32768.0f)
#define NV2A_PACK_N2 (32769.0f / 32768.0f / 1073741824.0f)

NV2A_PACK_INLINE void nv2a_pack_shortn(uint8_t *o, const uint8_t *s, uint32_t words)
{
#ifdef NV2A_PACK_MMX
    const __m128 n1 = _mm_set1_ps(NV2A_PACK_N1), n2 = _mm_set1_ps(NV2A_PACK_N2);
    if (words == 3) {                   /* reads a fourth short: not for the last vertex */
        const __m64 h = *(const __m64 *)s;
        __m128 v = _mm_cvtpi32x2_ps(_mm_srai_pi32(_mm_unpacklo_pi16(h, h), 16),
                                    _mm_srai_pi32(_mm_unpackhi_pi16(h, h), 16));
        v = _mm_add_ps(_mm_mul_ps(v, n1), _mm_mul_ps(v, n2));
        _mm_storel_pi((__m64 *)o, v);
        _mm_store_ss((float *)(o + 8), _mm_movehl_ps(v, v));
    } else {                            /* two: the shapes have no other */
        const __m64 h = _mm_cvtsi32_si64(*(const int *)s);
        __m128 v = _mm_cvtpi32_ps(_mm_setzero_ps(), _mm_srai_pi32(_mm_unpacklo_pi16(h, h), 16));
        v = _mm_add_ps(_mm_mul_ps(v, n1), _mm_mul_ps(v, n2));
        _mm_storel_pi((__m64 *)o, v);
    }
#else
    while (words--) {
        int16_t h;
        float f;
        memcpy(&h, s, 2);
        f = (float)h * NV2A_PACK_N1 + (float)h * NV2A_PACK_N2;
        memcpy(o, &f, 4);
        s += 2;
        o += 4;
    }
#endif
}

NV2A_PACK_INLINE uint8_t *nv2a_pack_one(uint8_t *o, const uint8_t *s, uint32_t op, uint32_t words)
{
    uint32_t w, i;
    if (op == PK_COPY) {
        for (i = 0; i < words; i++) {
            memcpy(&w, s + 4 * i, 4);
            memcpy(o + 4 * i, &w, 4);
        }
    } else if (op == PK_NORMAL) {
        memcpy(&w, s, 4);
        memcpy(o, &s_pk_n11[w & 2047], 4);
        memcpy(o + 4, &s_pk_n11[w >> 11 & 2047], 4);
        memcpy(o + 8, &s_pk_n10[w >> 22], 4);
    } else if (op == PK_RGBA) {
        memcpy(&w, s, 4);
        w = (w & 0xFF00FF00u) | (w >> 16 & 0xFFu) | (w & 0xFFu) << 16;
        memcpy(o, &w, 4);
    } else {
        nv2a_pack_shortn(o, s, words);
    }
    return o + 4 * words;
}

/* A whole draw of one shape: up to four runs of one array, known when this is
 * compiled, so that a vertex is a straight line of code. */
NV2A_PACK_INLINE uint8_t *nv2a_pack_shape(Nv2aPackRun *run, uint32_t count, uint8_t *o, uint32_t n,
                                          uint32_t op0, uint32_t w0, uint32_t op1, uint32_t w1,
                                          uint32_t op2, uint32_t w2, uint32_t op3, uint32_t w3)
{
    const uint32_t step = run[0].step;
    const uint8_t *s = run[0].at;
    const ptrdiff_t d1 = n > 1 ? run[1].at - s : 0, d2 = n > 2 ? run[2].at - s : 0;
    const ptrdiff_t d3 = n > 3 ? run[3].at - s : 0;
    uint32_t k;
    for (k = count; k; k--, s += step) {
        NV2A_PACK_FETCH(s + NV2A_PACK_AHEAD);
        o = nv2a_pack_one(o, s, op0, w0);
        if (n > 1) o = nv2a_pack_one(o, s + d1, op1, w1);
        if (n > 2) o = nv2a_pack_one(o, s + d2, op2, w2);
        if (n > 3) o = nv2a_pack_one(o, s + d3, op3, w3);
    }
#ifdef NV2A_PACK_MMX
    _mm_empty();
#endif
    for (k = 0; k < n; k++)
        run[k].at += (size_t)count * step;
    return o;
}

/* The shapes most of a race's vertices have: car bodies (normalised shorts),
 * the course (floats and packed normals), skinned or lit ones (a wide copy).
 * Writes `count` vertices of one of them, or none; returns how many. */
static inline uint32_t nv2a_vertex_pack_shapes(Nv2aPackRun *run, uint32_t nruns, uint32_t count, uint8_t **o)
{
    uint32_t shape = 0, r;
    if (!nruns || nruns > 4 || !count || run[0].step < 8)
        return 0;
    for (r = 0; r < nruns; r++) {
        if (!run[r].step || run[r].step != run[0].step || run[r].op > PK_SHORTN || run[r].words > 15
            || (r && run[r].ahead))
            return 0;
        shape = shape << 8 | (uint32_t)(run[r].op + 1) << 4 | run[r].words;
    }
#define S1(a, x) ((uint32_t)((a) + 1) << 4 | (x))
#define S2(a, x, b, y) (S1(a, x) << 8 | S1(b, y))
#define S3(a, x, b, y, c, z) (S2(a, x, b, y) << 8 | S1(c, z))
#define S4(a, x, b, y, c, z, d, q) (S3(a, x, b, y, c, z) << 8 | S1(d, q))
#define SHAPE(name, n, a, x, b, y, c, z, d, q) \
    case name: *o = nv2a_pack_shape(run, count, *o, n, a, x, b, y, c, z, d, q); return count
    switch (shape) {
    SHAPE(S4(PK_SHORTN, 3, PK_SHORTN, 3, PK_RGBA, 1, PK_SHORTN, 2), 4,
          PK_SHORTN, 3, PK_SHORTN, 3, PK_RGBA, 1, PK_SHORTN, 2);
    SHAPE(S3(PK_SHORTN, 3, PK_SHORTN, 3, PK_RGBA, 1), 3, PK_SHORTN, 3, PK_SHORTN, 3, PK_RGBA, 1, 0, 0);
    SHAPE(S2(PK_SHORTN, 3, PK_SHORTN, 3), 2, PK_SHORTN, 3, PK_SHORTN, 3, 0, 0, 0, 0);
    SHAPE(S2(PK_SHORTN, 3, PK_SHORTN, 2), 2, PK_SHORTN, 3, PK_SHORTN, 2, 0, 0, 0, 0);
    SHAPE(S1(PK_SHORTN, 3), 1, PK_SHORTN, 3, 0, 0, 0, 0, 0, 0);
    SHAPE(S3(PK_COPY, 3, PK_NORMAL, 3, PK_COPY, 1), 3, PK_COPY, 3, PK_NORMAL, 3, PK_COPY, 1, 0, 0);
    SHAPE(S2(PK_COPY, 3, PK_COPY, 2), 2, PK_COPY, 3, PK_COPY, 2, 0, 0, 0, 0);
    SHAPE(S2(PK_COPY, 3, PK_COPY, 1), 2, PK_COPY, 3, PK_COPY, 1, 0, 0, 0, 0);
    SHAPE(S1(PK_COPY, 3), 1, PK_COPY, 3, 0, 0, 0, 0, 0, 0);
    SHAPE(S2(PK_COPY, 4, PK_COPY, 8), 2, PK_COPY, 4, PK_COPY, 8, 0, 0, 0, 0);
    default: return 0;
    }
#undef S1
#undef S2
#undef S3
#undef S4
#undef SHAPE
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
    /* The last one apart: a shape may read two bytes past its array. */
    k = count > 1 ? nv2a_vertex_pack_shapes(run, nruns, count - 1, &o) : 0;
    for (; k < count; k++) {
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
                    f = (float)h * NV2A_PACK_N1 + (float)h * NV2A_PACK_N2;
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
