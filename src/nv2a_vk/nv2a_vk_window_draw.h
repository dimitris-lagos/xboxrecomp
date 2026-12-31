/*
 * A finished picture drawn into the window's image: scaled and through the display
 * palette in one draw, inside a pass of the caller's. What Android has in place of the
 * palette's pass, a clear and a blit, which are dear on its GPUs.
 *
 * One thread's, the present thread's.
 */
#ifndef NV2A_VK_WINDOW_DRAW_H
#define NV2A_VK_WINDOW_DRAW_H

#include "nv2a_vk_api.h"

#define NV2A_VK_WINDOW_DRAW_SLOTS 2     /* pictures in flight, at most */

void nv2a_vk_window_draw_start(VkPhysicalDevice phys, VkDevice dev);

/* Before the pass: the picture for the slot, whose commands the GPU is done with. It is in
 * TRANSFER_SRC_OPTIMAL, past its writes for the transfer stage. `rgb`: the palette's 256
 * entries, NULL for none. `window`: the format drawn to. 0: it cannot be drawn. */
int nv2a_vk_window_draw_prepare(unsigned slot, VkCommandBuffer cmd, VkImage picture,
                                VkFormat format, const uint8_t *rgb, VkFormat window);
/* In the pass: the picture's `from`, of w x h, over `to`. */
void nv2a_vk_window_draw(unsigned slot, VkCommandBuffer cmd, const VkOffset3D to[2],
                         const VkOffset3D from[2], uint32_t w, uint32_t h, int nearest);
/* After the pass: the picture as it was found. */
void nv2a_vk_window_draw_done(unsigned slot, VkCommandBuffer cmd);

#endif
