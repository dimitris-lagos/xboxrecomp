#ifndef NV2A_INDEX_PACK_H
#define NV2A_INDEX_PACK_H

#include <stdint.h>

#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#define NV2A_INDEX_PACK_SSE2 1
#elif defined(_MSC_VER) && defined(_M_IX86) && defined(_M_IX86_FP) && _M_IX86_FP >= 1
#define NV2A_INDEX_PACK_MMX 1
#endif

/* packed[k] = list[k] - first, in 16 bits. Returns the differences ORed together:
 * below a power of two exactly when every one of them is. Every draw's index
 * list passes here; one by one it was the dearest function of the Direct3D 9
 * back end. */
static inline uint32_t nv2a_index_pack16(const uint32_t *list, uint32_t n, uint32_t first, uint16_t *packed)
{
    uint32_t k = 0, any = 0;
#if defined(NV2A_INDEX_PACK_SSE2)
    if (n >= 8) {
        const __m128i f = _mm_set1_epi32((int)first);
        __m128i all = _mm_setzero_si128();
        uint32_t w[4];
        for (; k + 8 <= n; k += 8) {
            __m128i a = _mm_sub_epi32(_mm_loadu_si128((const __m128i *)(const void *)(list + k)), f);
            __m128i b = _mm_sub_epi32(_mm_loadu_si128((const __m128i *)(const void *)(list + k + 4)), f);
            all = _mm_or_si128(all, _mm_or_si128(a, b));
            /* the low halves with their own sign, so that nothing saturates */
            a = _mm_srai_epi32(_mm_slli_epi32(a, 16), 16);
            b = _mm_srai_epi32(_mm_slli_epi32(b, 16), 16);
            _mm_storeu_si128((__m128i *)(void *)(packed + k), _mm_packs_epi32(a, b));
        }
        _mm_storeu_si128((__m128i *)(void *)w, all);
        any = w[0] | w[1] | w[2] | w[3];
    }
#elif defined(NV2A_INDEX_PACK_MMX)
    if (n >= 8) {
        uint32_t w[2], eights = n / 8;
        /* in assembler: the compiler stores MMX registers it still needs */
        __asm {
            mov     esi, list
            mov     edi, packed
            mov     ecx, eights
            movd    mm7, first
            punpckldq mm7, mm7
            pxor    mm6, mm6
        again:
            movq    mm0, [esi]
            movq    mm1, [esi + 8]
            movq    mm2, [esi + 16]
            movq    mm3, [esi + 24]
            psubd   mm0, mm7
            psubd   mm1, mm7
            psubd   mm2, mm7
            psubd   mm3, mm7
            por     mm6, mm0
            por     mm6, mm1
            por     mm6, mm2
            por     mm6, mm3
            pslld   mm0, 16
            pslld   mm1, 16
            pslld   mm2, 16
            pslld   mm3, 16
            psrad   mm0, 16
            psrad   mm1, 16
            psrad   mm2, 16
            psrad   mm3, 16
            packssdw mm0, mm1
            packssdw mm2, mm3
            add     esi, 32
            movq    [edi], mm0
            movq    [edi + 8], mm2
            add     edi, 16
            dec     ecx
            jnz     again
            movq    w, mm6
            emms
        }
        any = w[0] | w[1];
        k = eights * 8;
    }
#endif
    for (; k < n; k++) {
        uint32_t v = list[k] - first;
        any |= v;
        packed[k] = (uint16_t)v;
    }
    return any;
}

/* packed[k] = list[k] - first, for a list whose lowest index is `first`. */
static inline void nv2a_index_lower16(const uint16_t *list, uint32_t n, uint32_t first, uint16_t *packed)
{
    uint32_t k = 0;
#if defined(NV2A_INDEX_PACK_SSE2)
    const __m128i f = _mm_set1_epi16((short)first);
    for (; k + 8 <= n; k += 8)
        _mm_storeu_si128((__m128i *)(void *)(packed + k),
                         _mm_sub_epi16(_mm_loadu_si128((const __m128i *)(const void *)(list + k)), f));
#elif defined(NV2A_INDEX_PACK_MMX)
    if (n >= 8) {
        uint32_t eights = n / 8;
        __asm {
            mov     esi, list
            mov     edi, packed
            mov     ecx, eights
            movd    mm7, first
            punpcklwd mm7, mm7
            punpckldq mm7, mm7
        again:
            movq    mm0, [esi]
            movq    mm1, [esi + 8]
            add     esi, 16
            psubw   mm0, mm7
            psubw   mm1, mm7
            movq    [edi], mm0
            movq    [edi + 8], mm1
            add     edi, 16
            dec     ecx
            jnz     again
            emms
        }
        k = eights * 8;
    }
#endif
    for (; k < n; k++)
        packed[k] = (uint16_t)(list[k] - first);
}

#endif
