/*
 * DLSS Super Resolution on the renderer's own Vulkan device, through NVIDIA's NGX (DLSS SDK
 * 310.9.16). Its static library is needed to build, so it is an option (NV2A_VK_DLSS);
 * nvngx_dlss.dll is looked for beside the exe, or in RECOMP_NV2A_VK_DLSS_DIR. Without the
 * option, the DLL or a card that has it, open() says no. One thread at a time.
 */
#ifndef NV2A_VK_DLSS_H
#define NV2A_VK_DLSS_H

#include "nv2a_vk_fsr.h"            /* the same images, motion and jitter */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    VkInstance instance;
    PFN_vkGetInstanceProcAddr instance_proc;
    Nv2aVkFsrOf of;
} Nv2aVkDlssOf;

/* What NGX needs the instance and the device to be made with; none when it is not to be had
 * here. Only asked for where DLSS is chosen. */
const char *const *nv2a_vk_dlss_instance_extensions(uint32_t *n);
const char *const *nv2a_vk_dlss_device_extensions(VkInstance instance, VkPhysicalDevice phys,
                                                  uint32_t *n);
/* The instance or the device was made without them: why. */
void nv2a_vk_dlss_not(const char *why);

/* As in nv2a_vk_fsr.h; each image has its view here too. */
typedef struct {
    Nv2aVkFsrFrame f;
    VkImageView color, depth, motion, reactive, out;
} Nv2aVkDlssFrame;

int  nv2a_vk_dlss_open(const Nv2aVkDlssOf *of);
void nv2a_vk_dlss_close(void);
int  nv2a_vk_dlss_record(const Nv2aVkDlssFrame *f);
const char *nv2a_vk_dlss_says(void);

#ifdef __cplusplus
}
#endif
#endif
