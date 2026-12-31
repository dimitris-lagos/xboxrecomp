/* Whole DXT1/3/5 images to A8R8G8B8, a row of blocks at a time.
 *
 * Same texels as d3d8_dxt_decode_texel(), which does one of them. Where a
 * device takes no compressed volume textures, a title's volumes are decoded
 * while it draws, and a 512x512x2 one is 2 MB: more than the caches of an old
 * processor. So the blocks go to a small buffer that stays in the first-level
 * cache, and from there each texel is written once, where it is to be. */
#ifndef NV2A_DXT_H
#define NV2A_DXT_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "d3d/d3d8_swizzle.h"
#if defined(_M_IX86) && defined(_M_IX86_FP) && _M_IX86_FP >= 1
#include <xmmintrin.h>
#define NV2A_DXT_STREAM 1
#endif

#define NV2A_DXT_RUN 512u       /* texels of a row decoded together */
#ifndef NV2A_DXT_STREAM_FROM
#define NV2A_DXT_STREAM_FROM 65536u     /* texels of an image past the caches */
#endif

#if defined(_MSC_VER)
#define NV2A_DXT_INLINE static __forceinline
#else
#define NV2A_DXT_INLINE static inline __attribute__((always_inline))
#endif

typedef struct { uint8_t x5[32], x6[64], x4[16], third[766]; int ready; } Nv2aDxtTables;

static void nv2a_dxt_tables(Nv2aDxtTables *t)
{
    uint32_t x;
    if (t->ready)
        return;
    for (x = 0; x < 32; x++) t->x5[x] = (uint8_t)d3d8_expand_channel(x, 5);
    for (x = 0; x < 64; x++) t->x6[x] = (uint8_t)d3d8_expand_channel(x, 6);
    for (x = 0; x < 16; x++) t->x4[x] = (uint8_t)d3d8_expand_channel(x, 4);
    for (x = 0; x < 766; x++) t->third[x] = (uint8_t)(x / 3);
    t->ready = 1;
}

/* `n` blocks, `step` bytes apart, to four rows of NV2A_DXT_RUN texels. */
NV2A_DXT_INLINE void nv2a_dxt_blocks(const Nv2aDxtTables *t, const uint8_t *b, size_t step,
                                     uint32_t fmt, uint32_t n, uint32_t *o)
{
    const uint32_t opaque = fmt == 0x0C ? 0xFF000000u : 0;

    for (; n; n--, b += step, o += 4) {
        const uint8_t *cb = fmt == 0x0C ? b : b + 8;
        const uint32_t c0 = cb[0] | ((uint32_t)cb[1] << 8), c1 = cb[2] | ((uint32_t)cb[3] << 8);
        const uint32_t r0 = t->x5[c0 >> 11], g0 = t->x6[(c0 >> 5) & 63], b0 = t->x5[c0 & 31];
        const uint32_t r1 = t->x5[c1 >> 11], g1 = t->x6[(c1 >> 5) & 63], b1 = t->x5[c1 & 31];
        uint32_t c[4], a[8], y;

        c[0] = opaque | (r0 << 16) | (g0 << 8) | b0;
        c[1] = opaque | (r1 << 16) | (g1 << 8) | b1;
        if (fmt != 0x0C || c0 > c1) {
            const uint8_t *third = t->third;
            c[2] = opaque | ((uint32_t)third[2 * r0 + r1] << 16)
                 | ((uint32_t)third[2 * g0 + g1] << 8) | third[2 * b0 + b1];
            c[3] = opaque | ((uint32_t)third[r0 + 2 * r1] << 16)
                 | ((uint32_t)third[g0 + 2 * g1] << 8) | third[b0 + 2 * b1];
        } else {                        /* three colours and transparent black */
            c[2] = opaque | (((r0 + r1) >> 1) << 16) | (((g0 + g1) >> 1) << 8) | ((b0 + b1) >> 1);
            c[3] = 0;
        }
        if (fmt == 0x0F) {              /* two end points and 3-bit indices */
            const uint32_t a0 = b[0], a1 = b[1];
            uint32_t s;
            a[0] = a0 << 24;
            a[1] = a1 << 24;
            if (a0 > a1) {              /* x * 9363 >> 16 is x / 7 up to 1785 */
                s = 6 * a0 + a1;  a[2] = ((s * 9363u) >> 16) << 24;
                s += a1 - a0;     a[3] = ((s * 9363u) >> 16) << 24;
                s += a1 - a0;     a[4] = ((s * 9363u) >> 16) << 24;
                s += a1 - a0;     a[5] = ((s * 9363u) >> 16) << 24;
                s += a1 - a0;     a[6] = ((s * 9363u) >> 16) << 24;
                s += a1 - a0;     a[7] = ((s * 9363u) >> 16) << 24;
            } else {                    /* x * 13108 >> 16 is x / 5 up to 1275 */
                s = 4 * a0 + a1;  a[2] = ((s * 13108u) >> 16) << 24;
                s += a1 - a0;     a[3] = ((s * 13108u) >> 16) << 24;
                s += a1 - a0;     a[4] = ((s * 13108u) >> 16) << 24;
                s += a1 - a0;     a[5] = ((s * 13108u) >> 16) << 24;
                a[6] = 0;
                a[7] = 0xFF000000u;
            }
        }
        for (y = 0; y < 4; y++) {
            uint32_t *row = o + y * NV2A_DXT_RUN;
            const uint32_t i = cb[4 + y];
            if (fmt == 0x0C) {
                row[0] = c[i & 3];
                row[1] = c[(i >> 2) & 3];
                row[2] = c[(i >> 4) & 3];
                row[3] = c[i >> 6];
            } else {
                uint32_t k;
                if (fmt == 0x0E) {      /* four bits each */
                    k = b[2 * y] | ((uint32_t)b[2 * y + 1] << 8);
                    row[0] = ((uint32_t)t->x4[k & 15] << 24) | c[i & 3];
                    row[1] = ((uint32_t)t->x4[(k >> 4) & 15] << 24) | c[(i >> 2) & 3];
                    row[2] = ((uint32_t)t->x4[(k >> 8) & 15] << 24) | c[(i >> 4) & 3];
                    row[3] = ((uint32_t)t->x4[k >> 12] << 24) | c[i >> 6];
                } else {                /* twelve bits a row, from b[2] on */
                    const uint8_t *p = b + 2 + y + (y >> 1);
                    k = (p[0] | ((uint32_t)p[1] << 8)) >> (4 * (y & 1));
                    row[0] = a[k & 7] | c[i & 3];
                    row[1] = a[(k >> 3) & 7] | c[(i >> 2) & 3];
                    row[2] = a[(k >> 6) & 7] | c[(i >> 4) & 3];
                    row[3] = a[(k >> 9) & 7] | c[i >> 6];
                }
            }
        }
    }
}

/* One row of texels from the buffer to its place. Streamed past the caches
 * where the image is larger than they are: a cached write would read the line
 * first and push out what the frame needs next. */
NV2A_DXT_INLINE void nv2a_dxt_put(uint32_t *to, const uint32_t *from, uint32_t n, int stream)
{
#ifdef NV2A_DXT_STREAM
    if (stream && !((uintptr_t)to & 3)) {
        for (; n && ((uintptr_t)to & 15); n--)
            *to++ = *from++;
        for (; n >= 16; n -= 16, to += 16, from += 16) {
            const __m128 a = _mm_loadu_ps((const float *)from);
            const __m128 b = _mm_loadu_ps((const float *)(from + 4));
            const __m128 c = _mm_loadu_ps((const float *)(from + 8));
            const __m128 d = _mm_loadu_ps((const float *)(from + 12));
            _mm_stream_ps((float *)to, a);
            _mm_stream_ps((float *)(to + 4), b);
            _mm_stream_ps((float *)(to + 8), c);
            _mm_stream_ps((float *)(to + 12), d);
        }
        for (; n; n--)
            *to++ = *from++;
        return;
    }
#else
    (void)stream;
#endif
    memcpy(to, from, (size_t)n * 4);
}

/* The image at `base`, `d` slices deep, to `out`; the slices follow one
 * another. A volume keeps up to four slices together, each block of the
 * group's first slice followed by the same block of the others. */
static int nv2a_dxt_decode(const uint8_t *base, uint32_t fmt, uint32_t w, uint32_t h, uint32_t d,
                           uint32_t *out)
{
    static Nv2aDxtTables t;
    const uint32_t bb = d3d8_format_dxt_block_bytes(fmt), bd = d < 4 ? d : 4;
    const uint32_t bw = (w + 3) >> 2, bh = (h + 3) >> 2;
    const int stream = (size_t)w * h * d >= NV2A_DXT_STREAM_FROM;
#if defined(_MSC_VER)
    __declspec(align(16)) uint32_t buf[4 * NV2A_DXT_RUN];
#else
    uint32_t buf[4 * NV2A_DXT_RUN];
#endif
    uint32_t x, y, z, r;

    if (!bb || !w || !h || !d)
        return 0;
    nv2a_dxt_tables(&t);
    for (z = 0; z < d; z++, out += (size_t)w * h)
        for (y = 0; y < h; y += 4)
            for (x = 0; x < w; x += NV2A_DXT_RUN) {
                const uint32_t n = w - x < NV2A_DXT_RUN ? w - x : NV2A_DXT_RUN;
                const uint32_t rows = h - y < 4 ? h - y : 4;
                const uint8_t *b = base
                    + ((((size_t)(z / bd) * bh + (y >> 2)) * bw + (x >> 2)) * bd + z % bd) * bb;
                if (fmt == 0x0F)
                    nv2a_dxt_blocks(&t, b, (size_t)bd * bb, 0x0F, (n + 3) >> 2, buf);
                else if (fmt == 0x0E)
                    nv2a_dxt_blocks(&t, b, (size_t)bd * bb, 0x0E, (n + 3) >> 2, buf);
                else
                    nv2a_dxt_blocks(&t, b, (size_t)bd * bb, 0x0C, (n + 3) >> 2, buf);
                for (r = 0; r < rows; r++)
                    nv2a_dxt_put(out + (size_t)(y + r) * w + x, buf + r * NV2A_DXT_RUN, n, stream);
            }
#ifdef NV2A_DXT_STREAM
    if (stream)
        _mm_sfence();
#endif
    return 1;
}

#endif
