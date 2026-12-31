/*
 * Flat pictures drawn larger: how near its edges a rectangle's texture is read.
 *
 * Text and icons are drawn one texel to a pixel, each a part of a larger picture. Drawn
 * at 2x or more, the pixels nearest an edge lie between that part's last texel and the
 * next part's first (a font's next letter), and a linear filter takes in some of it: a
 * faint line. At 1x no pixel's centre is that near, so the coordinates of the first and
 * the last one there are the furthest that may be read. No Vulkan.
 */
#ifndef NV2A_VK_EDGES_H
#define NV2A_VK_EDGES_H

#include <stdint.h>
#include "nv2a_vk_vtx.h"

/* In the batch's order: four corners a rectangle, and in place of corner st its
 * coordinates in stage st: the least u and v, the most u and v. */
typedef struct {
    const float (*limits)[4];
    uint32_t count;             /* of them: the batch's vertices */
    uint32_t stages;            /* bit st: some of the rectangles have limits there */
} Nv2aVkEdges;

/* `size`: what a stage's coordinates are taken times for texels, 0 for one to leave
 * alone. `mem`: as nv2a_vk_vertices_copy(). stages is 0 for a batch that is not flat
 * rectangles one texel to a pixel, which is most. What was found is remembered, by all
 * it was found from. The limits last until the next call; the executor's thread, in
 * draw() only. */
void nv2a_vk_edges(const Nv2aRawBatch *b, const Nv2aVkVertices *v, const uint8_t *mem,
                   const float size[4][2], Nv2aVkEdges *out);

#endif
