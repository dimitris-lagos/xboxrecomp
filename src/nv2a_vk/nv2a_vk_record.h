/*
 * What the rasteriser (nv2a_vk.c) records into command buffers. Each rec* is the
 * Vulkan command of that name: made at once, or written to a ring from which a
 * thread of its own makes them, in the same order (nv2a_vk_record_use).
 *
 * All of it is for the executor's thread but nv2a_vk_record_failed(). The
 * window's thread records its own command buffers without this.
 */
#ifndef NV2A_VK_RECORD_H
#define NV2A_VK_RECORD_H

#include <stdint.h>
#include "nv2a_vk_api.h"

/* From here on through the ring, or not. What is in it is made first. */
void nv2a_vk_record_use(int ring);
int  nv2a_vk_record_ring(void);

/* The ring so far, for nv2a_vk_record_reach(): until the thread is past it. */
uint64_t nv2a_vk_record_mark(void);
void nv2a_vk_record_reach(uint64_t mark);
void nv2a_vk_record_drain(void);

/* 1 once a submission failed: nothing waits for the ones after it. Any thread. */
int  nv2a_vk_record_failed(void);

/* Two command buffers, or none; `number` is signalled on `timeline`. */
void nv2a_vk_record_submit(VkQueue queue, const VkCommandBuffer cmd[2], uint32_t cmds,
                           VkSemaphore timeline, uint64_t number, VkFence fence);
/* nv2a_vk_present_show(), after the submission before it: on a queue that the
 * window shares, its wait for `number` must not come first. */
void nv2a_vk_record_show(int picture, uint64_t number, uint32_t rows, uint32_t frame);

typedef struct {
    uint64_t full, waited;      /* times the executor waited: for room, for a mark */
    uint64_t wait_ns, busy_ns;  /* that, and the thread at work */
    uint64_t bytes;
} Nv2aVkRecordStats;
void nv2a_vk_record_stats(Nv2aVkRecordStats *out);

/* For the tests, before the ring's first use: its size (a power of two), and with a seed the thread
 * stops now and then, so that it is behind. */
void nv2a_vk_record_test(uint32_t bytes, uint32_t seed);

void recResetCommandPool(VkDevice dev, VkCommandPool pool, VkCommandPoolResetFlags flags);
void recBeginCommandBuffer(VkCommandBuffer cmd, const VkCommandBufferBeginInfo *info);
void recEndCommandBuffer(VkCommandBuffer cmd);

void recCmdResetQueryPool(VkCommandBuffer cmd, VkQueryPool pool, uint32_t first, uint32_t n);
void recCmdWriteTimestamp2(VkCommandBuffer cmd, VkPipelineStageFlags2 stage, VkQueryPool pool,
                           uint32_t query);
void recCmdBeginQuery(VkCommandBuffer cmd, VkQueryPool pool, uint32_t query,
                      VkQueryControlFlags flags);
void recCmdEndQuery(VkCommandBuffer cmd, VkQueryPool pool, uint32_t query);

/* No structure given to these has a pNext. */
void recCmdPipelineBarrier2(VkCommandBuffer cmd, const VkDependencyInfo *info);
void recCmdCopyBuffer(VkCommandBuffer cmd, VkBuffer from, VkBuffer to, uint32_t n,
                      const VkBufferCopy *regions);
void recCmdCopyBufferToImage(VkCommandBuffer cmd, VkBuffer from, VkImage to, VkImageLayout layout,
                             uint32_t n, const VkBufferImageCopy *regions);
void recCmdCopyImageToBuffer(VkCommandBuffer cmd, VkImage from, VkImageLayout layout, VkBuffer to,
                             uint32_t n, const VkBufferImageCopy *regions);
void recCmdCopyImage(VkCommandBuffer cmd, VkImage from, VkImageLayout from_layout, VkImage to,
                     VkImageLayout to_layout, uint32_t n, const VkImageCopy *regions);
void recCmdBlitImage(VkCommandBuffer cmd, VkImage from, VkImageLayout from_layout, VkImage to,
                     VkImageLayout to_layout, uint32_t n, const VkImageBlit *regions,
                     VkFilter filter);
void recCmdResolveImage(VkCommandBuffer cmd, VkImage from, VkImageLayout from_layout, VkImage to,
                        VkImageLayout to_layout, uint32_t n, const VkImageResolve *regions);
void recCmdClearDepthStencilImage(VkCommandBuffer cmd, VkImage image, VkImageLayout layout,
                                  const VkClearDepthStencilValue *value, uint32_t n,
                                  const VkImageSubresourceRange *ranges);

void recCmdBeginRendering(VkCommandBuffer cmd, const VkRenderingInfo *info);
void recCmdEndRendering(VkCommandBuffer cmd);
void recCmdClearAttachments(VkCommandBuffer cmd, uint32_t n, const VkClearAttachment *at,
                            uint32_t rects, const VkClearRect *rect);

void recCmdBindPipeline(VkCommandBuffer cmd, VkPipelineBindPoint point, VkPipeline pipe);
void recCmdBindDescriptorSets(VkCommandBuffer cmd, VkPipelineBindPoint point,
                              VkPipelineLayout layout, uint32_t first, uint32_t n,
                              const VkDescriptorSet *sets, uint32_t offsets,
                              const uint32_t *offset);
void recCmdPushConstants(VkCommandBuffer cmd, VkPipelineLayout layout, VkShaderStageFlags stages,
                         uint32_t at, uint32_t bytes, const void *values);
void recCmdBindVertexBuffers(VkCommandBuffer cmd, uint32_t first, uint32_t n,
                             const VkBuffer *buffers, const VkDeviceSize *at);
void recCmdBindIndexBuffer(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize at, VkIndexType type);
void recCmdDrawIndexed(VkCommandBuffer cmd, uint32_t indices, uint32_t instances, uint32_t first,
                       int32_t vertex, uint32_t instance);
void recCmdDraw(VkCommandBuffer cmd, uint32_t vertices, uint32_t instances, uint32_t first,
                uint32_t instance);

void recCmdSetViewport(VkCommandBuffer cmd, uint32_t first, uint32_t n, const VkViewport *v);
void recCmdSetScissor(VkCommandBuffer cmd, uint32_t first, uint32_t n, const VkRect2D *r);
void recCmdSetBlendConstants(VkCommandBuffer cmd, const float c[4]);
void recCmdSetLineWidth(VkCommandBuffer cmd, float width);
void recCmdSetPrimitiveTopology(VkCommandBuffer cmd, VkPrimitiveTopology topology);
void recCmdSetCullMode(VkCommandBuffer cmd, VkCullModeFlags mode);
void recCmdSetFrontFace(VkCommandBuffer cmd, VkFrontFace face);
void recCmdSetDepthTestEnable(VkCommandBuffer cmd, VkBool32 on);
void recCmdSetDepthWriteEnable(VkCommandBuffer cmd, VkBool32 on);
void recCmdSetDepthCompareOp(VkCommandBuffer cmd, VkCompareOp op);
void recCmdSetDepthBiasEnable(VkCommandBuffer cmd, VkBool32 on);
void recCmdSetDepthBias(VkCommandBuffer cmd, float constant, float clamp, float slope);
void recCmdSetStencilTestEnable(VkCommandBuffer cmd, VkBool32 on);
void recCmdSetStencilOp(VkCommandBuffer cmd, VkStencilFaceFlags faces, VkStencilOp fail,
                        VkStencilOp pass, VkStencilOp zfail, VkCompareOp op);
void recCmdSetStencilCompareMask(VkCommandBuffer cmd, VkStencilFaceFlags faces, uint32_t mask);
void recCmdSetStencilWriteMask(VkCommandBuffer cmd, VkStencilFaceFlags faces, uint32_t mask);
void recCmdSetStencilReference(VkCommandBuffer cmd, VkStencilFaceFlags faces, uint32_t ref);
/* `make` with a copy of `data`, on the thread that makes the commands. Bound state is lost. */
void recCall(VkCommandBuffer cmd, void (*make)(VkCommandBuffer cmd, const void *data),
             const void *data, size_t bytes);

/* One attachment, the first. */
void recCmdSetColorBlend(VkCommandBuffer cmd, VkBool32 on, const VkColorBlendEquationEXT *e,
                         VkColorComponentFlags mask);

#endif
