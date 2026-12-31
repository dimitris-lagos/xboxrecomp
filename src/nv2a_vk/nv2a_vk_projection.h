/*
 * The depth of a draw from its w alone. Whatever a perspective projection draws is at
 * the depth a + b / w, a and b the same for a whole scene. Worked out so it is rounded
 * once, where the title's own way there, a matrix for each object, rounds many times and
 * brings surfaces a step or two apart out of order. No Vulkan.
 */
#ifndef NV2A_VK_PROJECTION_H
#define NV2A_VK_PROJECTION_H

#include <stdint.h>
#include "nv2a_backend_services.h"

/* How many a frame may draw with; vertex.glsl takes the one nearest the title's depth. */
#define NV2A_VK_PROJECTIONS 4u

/* 1 - a and b, over the largest depth: 1 - a keeps the digits a float has no room for next
 * to 1. */
typedef struct { float less, b; } Nv2aVkProjection;

typedef struct {
    Nv2aVkProjection use[NV2A_VK_PROJECTIONS];
    float sum;          /* the most the title adds up to a w near the eye, all of it as if
                         * positive: what it rounds, thousands where its walls are placed
                         * by the world's origin */
} Nv2aVkProjections;

/* A batch that is drawn in depth: looks for its projection, for a few of them a frame.
 * `most`: the largest depth. NULL, or NV2A_VK_PROJECTIONS found in the frames before
 * this, some maybe the same, and the same for all of `frame`: passes over one surface have to agree. */
const Nv2aVkProjections *nv2a_vk_projections(const Nv2aRawBatch *b, double most, uint32_t frame);

#endif
