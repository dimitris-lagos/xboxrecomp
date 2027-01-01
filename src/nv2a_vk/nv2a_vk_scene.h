/*
 * The title's 3D scene for an upscaler: which way each of its pixels has moved since the
 * frame before, and its depth. Its draws are kept as they are made and, once the scene is
 * whole, made again over its depths with a shader that writes only that (motion.frag).
 * The rasteriser's thread; commands through nv2a_vk_record.h.
 */
#ifndef NV2A_VK_SCENE_H
#define NV2A_VK_SCENE_H

#include <stdint.h>
#include "nv2a_vk_api.h"
#include "nv2a_vk_pipelines.h"

/* What the pass writes, in this order. */
enum { NV2A_VK_SCENE_MOTION, NV2A_VK_SCENE_NEW, NV2A_VK_SCENE_DEPTH, NV2A_VK_SCENE_IMAGES };
extern const VkFormat nv2a_vk_scene_formats[NV2A_VK_SCENE_IMAGES];

#define NV2A_VK_SCENE_NONE 0xFFFFFFFFu

typedef struct {
    const Nv2aVkOwnProgram *program;
    uint64_t key;               /* its pipeline's */
    VkBuffer from[16];
    VkDeviceSize at[16];
    uint32_t indices, first;
    int32_t  base;
    uint32_t index, vertex, constants;      /* push constants, as it was drawn with */
    float    offset;
    uint32_t before;            /* its constants a frame ago, or NV2A_VK_SCENE_NONE; until the
                                 * scene is whole, its number for nv2a_vk_motion_was() */
    VkCullModeFlags cull;
    VkFrontFace front;
    VkPrimitiveTopology topology;
    VkRect2D clip;
    float    far_end;
    int      unwritten;         /* its depths were compared only, as a sky's: what is there keeps
                                 * its own */
    int      covers;            /* blended by its alpha over what is there, without depths of its
                                 * own, as a tree: counts where it covers more than half */
    int      made;              /* nv2a_vk_scene_record() had a pipeline for it */
} Nv2aVkSceneDraw;

/* 0: the card cannot. */
int  nv2a_vk_scene_start(VkDevice dev, VkPhysicalDevice phys, VkPipelineLayout layout);
void nv2a_vk_scene_keep(const Nv2aVkSceneDraw *d);
uint32_t nv2a_vk_scene_kept(void);
Nv2aVkSceneDraw *nv2a_vk_scene_draws(void);     /* those */
void nv2a_vk_scene_drop(void);

typedef struct {
    VkCommandBuffer cmd;
    VkDescriptorSet set;
    VkBuffer stream;            /* the indices' */
    VkImageView depth;          /* the scene's, a depth attachment */
    VkImageView out[NV2A_VK_SCENE_IMAGES];      /* colour attachments, all of w x h */
    uint32_t w, h;
    float view_w, view_h;       /* the viewport its draws had: not always whole */
} Nv2aVkScenePass;
/* Outside rendering. All bound state is lost. How many draws it made, with those whose
 * pipeline is still being compiled: what `covers` is left out until then. */
uint32_t nv2a_vk_scene_record(const Nv2aVkScenePass *p);

#endif
