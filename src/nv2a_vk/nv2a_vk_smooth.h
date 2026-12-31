/*
 * Edges smoothed in a finished picture, with FXAA or SMAA 1x: compute passes
 * between the title's picture and the window. The size is a number they are
 * given, so no other needs other pipelines.
 *
 * One thread's, the present thread's.
 */
#ifndef NV2A_VK_SMOOTH_H
#define NV2A_VK_SMOOTH_H

#include "nv2a_vk_api.h"

enum { NV2A_VK_SMOOTH_OFF = 0, NV2A_VK_SMOOTH_FXAA, NV2A_VK_SMOOTH_SMAA, NV2A_VK_SMOOTHS };

#define NV2A_VK_SMOOTH_SLOTS 2          /* pictures in flight, at most */
#define NV2A_VK_SMOOTH_FORMAT VK_FORMAT_R8G8B8A8_UNORM  /* of the smoothed one, which can be sampled */

/* `family`: of the queue the commands go to. */
void nv2a_vk_smooth_start(VkPhysicalDevice phys, VkDevice dev, uint32_t family);

/* A picture for the slot, whose commands the GPU is done with; `idle` waits for
 * the other slots' too. 0: it cannot be, and goes out as it is. */
int nv2a_vk_smooth_prepare(unsigned slot, int how, VkImage picture, VkFormat format, uint32_t w,
                           uint32_t h, void (*idle)(void));
/* The passes of what was prepared. The picture is in TRANSFER_SRC_OPTIMAL, read
 * by the transfer stage, and left so; so is the image returned, the smoothed one. */
VkImage nv2a_vk_smooth_record(unsigned slot, VkCommandBuffer cmd);

#endif
