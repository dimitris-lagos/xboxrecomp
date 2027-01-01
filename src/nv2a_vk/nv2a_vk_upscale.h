/*
 * The title's scene made larger by FSR, with what the title draws over it (its instruments,
 * its menus) at the larger size already: the passes between the images nv2a_vk.c makes. The
 * rasteriser's thread; commands through nv2a_vk_record.h.
 */
#ifndef NV2A_VK_UPSCALE_H
#define NV2A_VK_UPSCALE_H

#include <stdint.h>
#include "nv2a_vk_api.h"

#define NV2A_VK_UP_GREY (128.0f / 255.0f)       /* compose.frag has it too */

/* The upscalers this build holds: the word in settings.ini and RECOMP_NV2A_VK_UPSCALE, what a
 * player reads, nv2a_vk_upscaler()'s number, and how nv2a_vk_upscale_says() begins with it on. */
#ifdef NV2A_VK_FSR
#define NV2A_VK_UPSCALERS_FSR(X) \
    X("fsr", "AMD FSR 3.1", 1, "FSR 3") \
    X("fsr4", "AMD FSR 4.1 (RX 6000+, slow first use)", 4, "FSR 4")
#else
#define NV2A_VK_UPSCALERS_FSR(X)
#endif
#ifdef NV2A_VK_DLSS
#define NV2A_VK_UPSCALERS_DLSS(X) \
    X("dlss", "NVIDIA DLSS (GeForce RTX)", 3, "DLSS")
#else
#define NV2A_VK_UPSCALERS_DLSS(X)
#endif
#define NV2A_VK_UPSCALERS(X) NV2A_VK_UPSCALERS_FSR(X) NV2A_VK_UPSCALERS_DLSS(X)

enum {
    UP_COLOR,                   /* w x h: the scene, clean */
    UP_MOTION, UP_NEW, UP_DEPTH,        /* and what nv2a_vk_scene.h has, at that size */
    UP_LARGE,                   /* out_w x out_h: of FSR */
    UP_BLACK, UP_GREY,          /* what is drawn over it, over these */
    UP_FINAL,
    UP_IMAGES
};

typedef struct {
    VkInstance instance;
    VkDevice dev;
    VkPhysicalDevice phys;
    VkQueue queue;              /* of `family`, for nv2a_vk_upscale_ahead(): used with
                                 * nv2a_vk_present_lock(1) */
    uint32_t family;
    uint32_t w, h, out_w, out_h;
    VkFormat format;            /* of UP_COLOR, UP_BLACK, UP_GREY and UP_FINAL */
    int plain;                  /* for tests: no FSR, out is w x h */
    int dlss;                   /* DLSS if it is to be had, else FSR */
    int fsr4;                   /* FSR 4 if it is to be had, else 3.1 */
    VkImage image[UP_IMAGES];
    VkImageView view[UP_IMAGES], scene[3];      /* nv2a_vk_scene.h's */
} Nv2aVkUpscaleOf;

VkFormat nv2a_vk_upscale_format(int image, VkFormat surface);
/* 0: not to be had, said why. Nothing may still run with what was open. */
int  nv2a_vk_upscale_open(const Nv2aVkUpscaleOf *of);
/* Whether open() would hold the title up: 1: no; 0: what takes long is being made on another
 * thread, ask again; -1: not to be had, said why. Of `of` all but the images counts. Nothing may
 * still run with what was open for another size. */
int  nv2a_vk_upscale_ahead(const Nv2aVkUpscaleOf *of);
int  nv2a_vk_upscale_busy(void);        /* that thread runs */
void nv2a_vk_upscale_close(void);
const char *nv2a_vk_upscale_says(void);
/* 1 once a frame was refused: it was shown as it is. */
int  nv2a_vk_upscale_failed(void);
/* Frames FSR or DLSS took, of those given to nv2a_vk_upscale_large(). */
uint32_t nv2a_vk_upscale_made(void);
/* The number of the last nv2a_vk_upscale_large(); and, of one of the last 16 that was recorded,
 * whether the upscaler took it (1) or the picture was stretched (0). -1: not known. */
uint32_t nv2a_vk_upscale_asked(void);
int nv2a_vk_upscale_took(uint32_t number);

void nv2a_vk_upscale_jitter(uint32_t n, float *x, float *y);

/* Each outside rendering; bound state is lost. What is read is in
 * SHADER_READ_ONLY_OPTIMAL, what is drawn in COLOR_ATTACHMENT_OPTIMAL, FSR's in GENERAL. */
void nv2a_vk_upscale_reduce(VkCommandBuffer cmd);
void nv2a_vk_upscale_large(VkCommandBuffer cmd, float jitter_x, float jitter_y, float ms, int reset);
void nv2a_vk_upscale_compose(VkCommandBuffer cmd);

#endif
