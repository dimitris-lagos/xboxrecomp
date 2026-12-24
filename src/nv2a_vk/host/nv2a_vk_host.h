/*
 * The Vulkan back end of the pushbuffer executor (RECOMP_NV2A_BACKEND=vk): the
 * renderer in .. behind this runtime's GPU-level interface
 * (src/kernel/nv2a_gpu_backend.h).
 */
#ifndef NV2A_VK_HOST_H
#define NV2A_VK_HOST_H

/* Starts Vulkan and registers when RECOMP_NV2A_BACKEND=vk (or vulkan); returns 1
 * if it did. 0 with a line in the log where this host cannot. */
int  nv2a_vk_install_from_env(void);
/* The window to present into. */
void nv2a_vk_set_window(void *hwnd);
/* 1 once the back end is registered and has a window. */
int  nv2a_vk_presenting(void);

#endif
