/*
 * Which draw of the frame before a draw of this one was, for motion vectors: the title
 * sends the same geometry again with other constants. No Vulkan in it; one thread.
 */
#ifndef NV2A_VK_MOTION_H
#define NV2A_VK_MOTION_H

#include <stdint.h>

enum { NV2A_VK_MOTION_FLOATS = 192 * 4 };
#define NV2A_VK_MOTION_NONE 0xFFFFFFFFu

typedef struct {
    uint32_t draws, found, among;       /* `among`: found where several had the key */
    uint32_t unsure;                    /* not found: several had it, all too far off */
} Nv2aVkMotionStats;

/* A draw into the scene: `key` is of its geometry and program, `constants` its
 * NV2A_VK_MOTION_FLOATS, which are the same while `revision` is. Its number in this frame, or
 * NV2A_VK_MOTION_NONE: there is no room. */
uint32_t nv2a_vk_motion_draw(uint64_t key, const float *constants, uint32_t revision);
/* Once all draws of the frame are told: the constants the draw of this number had a frame ago,
 * good until the frame's end, or NULL: it was not there. */
const float *nv2a_vk_motion_was(uint32_t draw);
/* The scene is whole. */
void nv2a_vk_motion_end(Nv2aVkMotionStats *of_it);
/* What was is no guide: nothing is found in the next frame. */
void nv2a_vk_motion_forget(void);
void nv2a_vk_motion_free(void);

uint64_t nv2a_vk_motion_hash(uint64_t seed, const void *bytes, uint32_t n);

#endif
