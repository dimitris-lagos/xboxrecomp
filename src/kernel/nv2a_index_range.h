#ifndef NV2A_INDEX_RANGE_H
#define NV2A_INDEX_RANGE_H

#include <stdint.h>
#include <string.h>

#if defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 1) || defined(__SSE__)
#include <xmmintrin.h>
#define NV2A_INDEX_RANGE_SSE 1
#endif

/* The caller supplies a nonempty index list. */
static inline void nv2a_index_range_scalar(const uint32_t *indices, uint32_t count,
                                           uint32_t *lo, uint32_t *hi)
{
    uint32_t i, low = indices[0], high = indices[0];
    for (i = 1; i < count; i++) {
        if (indices[i] < low) low = indices[i];
        if (indices[i] > high) high = indices[i];
    }
    *lo = low;
    *hi = high;
}

/* SSE1 has packed float min/max but no packed unsigned integer min/max.
 * Map a 23-bit index into the mantissa of a positive normal float. The
 * resulting floats have precisely the same order as the integers, even
 * when MXCSR flushes denormals. Keep the OR of the original words so a
 * list containing wider indices always takes the full unsigned path. */
static inline void nv2a_index_range(const uint32_t *indices, uint32_t count,
                                    uint32_t *lo, uint32_t *hi)
{
#if defined(NV2A_INDEX_RANGE_SSE)
    if (count >= 16) {
        static const union { uint32_t words[4]; __m128 vec; } mask = {
            { 0x007FFFFFu, 0x007FFFFFu, 0x007FFFFFu, 0x007FFFFFu }
        };
        const __m128 exponent = _mm_set1_ps(1.0f);
        __m128 used = _mm_setzero_ps();
        __m128 low = _mm_set1_ps(2.0f), high = exponent;
        union { __m128 vec; uint32_t words[4]; } min_lanes, max_lanes, used_bits;
        uint32_t i, lane;
        for (i = 0; i + 4 <= count; i += 4) {
            __m128 raw, encoded;
#if defined(_MSC_VER)
            /* MSVC otherwise lowers a 16-byte memcpy to four scalar copies. */
            raw = _mm_loadu_ps((const float *)(const void *)(indices + i));
#else
            memcpy(&raw, indices + i, sizeof raw);
#endif
            used = _mm_or_ps(used, raw);
            encoded = _mm_or_ps(_mm_and_ps(raw, mask.vec), exponent);
            low = _mm_min_ps(low, encoded);
            high = _mm_max_ps(high, encoded);
        }
        used_bits.vec = used;
        if (!((used_bits.words[0] | used_bits.words[1] | used_bits.words[2] | used_bits.words[3]) & ~0x007FFFFFu)) {
            uint32_t minimum, maximum;
            min_lanes.vec = low;
            max_lanes.vec = high;
            minimum = min_lanes.words[0] & 0x007FFFFFu;
            maximum = max_lanes.words[0] & 0x007FFFFFu;
            for (lane = 1; lane < 4; lane++) {
                uint32_t a = min_lanes.words[lane] & 0x007FFFFFu;
                uint32_t b = max_lanes.words[lane] & 0x007FFFFFu;
                if (a < minimum) minimum = a;
                if (b > maximum) maximum = b;
            }
            for (; i < count; i++) {
                if (indices[i] < minimum) minimum = indices[i];
                if (indices[i] > maximum) maximum = indices[i];
            }
            *lo = minimum;
            *hi = maximum;
            return;
        }
    }
#endif
    nv2a_index_range_scalar(indices, count, lo, hi);
}

#endif
