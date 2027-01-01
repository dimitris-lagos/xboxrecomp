/*
 * FSR 3.1, or 4 on the cards that have it, on the renderer's own Vulkan device, through AMD's signed DLLs (FidelityFX SDK
 * 2.4.0), which are loaded when first asked for: a build needs only their headers
 * (NV2A_VK_FSR), and without the DLLs, or on a card they refuse, open() says no.
 * One thread at a time; what nv2a_vk_fsr_ahead() starts is waited for by the others.
 */
#ifndef NV2A_VK_FSR_H
#define NV2A_VK_FSR_H

#include <stdint.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    VkPhysicalDevice phys;
    VkDevice dev;
    PFN_vkGetDeviceProcAddr proc;
    uint32_t render_w, render_h, out_w, out_h;
    int four;                   /* FSR 4 if the DLL has it for this card, else 3.1 */
    VkQueue queue;              /* nv2a_vk_fsr_ahead()'s: used with nv2a_vk_present_lock(1) */
    uint32_t family;
} Nv2aVkFsrOf;

typedef struct { VkImage image; VkFormat format; } Nv2aVkFsrImage;

typedef struct {
    VkCommandBuffer cmd;
    /* Of the render size but the last, each of one mip and one sample; in
     * SHADER_READ_ONLY_OPTIMAL, and `out`, made for storage, in GENERAL. `motion`: from a
     * pixel now to where it was a frame ago, in parts of the picture. `depth`: 1 / w.
     * `reactive`: 0 to 0.9, how little of the frames before may be used; may be none. */
    Nv2aVkFsrImage color, depth, motion, reactive, out;
    float jitter_x, jitter_y;   /* nv2a_vk_fsr_jitter()'s, in pixels of the render size */
    float ms;                   /* since the frame before */
    float fov;                  /* vertical, in radians */
    float sharpness;            /* 0: none, to 1 */
    int   reset;                /* what was before is no guide */
} Nv2aVkFsrFrame;

/* 1: ready for that size (what was open for another goes: nothing may still run with it). */
int  nv2a_vk_fsr_open(const Nv2aVkFsrOf *of);
void nv2a_vk_fsr_close(void);
/* The same on a thread of its own, for it takes a quarter of a second. Then `first` of these, on
 * that thread too: it is to give FSR a frame, for the driver compiles what it runs only then (10 s
 * for FSR 4.1 where it has not seen it). 1: nv2a_vk_fsr_open() of these has it at once; 0: not yet,
 * ask again; -1: not to be had, said why. What was open for another goes here too. */
int  nv2a_vk_fsr_ahead(const Nv2aVkFsrOf *of, void (*first)(const Nv2aVkFsrOf *of));
int  nv2a_vk_fsr_busy(void);    /* that thread runs */
/* Where in its pixel frame number `n` samples: the scene is to be moved by that much. */
void nv2a_vk_fsr_jitter(uint32_t n, uint32_t render_w, uint32_t out_w, float *x, float *y);
int  nv2a_vk_fsr_record(const Nv2aVkFsrFrame *f);
/* The version in use, or why there is none. */
const char *nv2a_vk_fsr_says(void);
/* For the test: which of these versions is taken, or -1: the newest 3.1, or with `four` the
 * newest 4. */
int  nv2a_vk_fsr_pick(const char *const *names, uint32_t n, int four);

#ifdef __cplusplus
}
#endif
#endif
