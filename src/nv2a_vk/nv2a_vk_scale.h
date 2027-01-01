/*
 * The drawing scale, in sixteenths: how many pixels one of the title's becomes, each way.
 * A surface whose sides are multiples of 16 (640x480, 256x256) is whole at each of them.
 * Every edge goes to the first drawn pixel whose centre is at or past it, so what the title
 * puts side by side stays so: a size is the distance between two edges.
 */
#ifndef NV2A_VK_SCALE_H
#define NV2A_VK_SCALE_H

#include <stdint.h>

#define NV2A_VK_SCALE_ONE 16u

/* The title's edge n, of what is drawn at k. */
static inline uint32_t nv2a_vk_scaled(uint32_t n, uint32_t k) { return (n * k + 7u) / 16u; }

/* The title's pixel under the centre of the drawn one (place.frag has it too). */
static inline uint32_t nv2a_vk_scaled_from(uint32_t p, uint32_t k)
{
    return 16u * (2u * p + 1u) / (2u * k);
}

/* From the title's edge `at` on, how many pixels one blit may take, up to `end`: its first
 * and last edges are to be whole ones, or it is one pixel. */
static inline uint32_t nv2a_vk_scaled_run(uint32_t at, uint32_t end, uint32_t k)
{
    uint32_t to = end;

    if (k % 16u == 0)
        return end - at;
    if (at * k % 16u)
        return 1;
    while (to > at && to * k % 16u)
        to--;
    return to > at ? to - at : 1;
}

/* The scale at which `rows` of the title's are `percent` of `lines`: no fewer than the title
 * draws, no more than `most`. */
static inline uint32_t nv2a_vk_scale_percent(uint32_t lines, uint32_t rows, uint32_t percent,
                                             uint32_t most)
{
    uint32_t k = (uint32_t)(((uint64_t)lines * percent * 32u / (100u * rows) + 1u) / 2u);

    return k < NV2A_VK_SCALE_ONE ? NV2A_VK_SCALE_ONE : k > most ? most : k;
}

#endif
