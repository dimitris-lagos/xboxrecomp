/* A small window that says shaders are being compiled, before the title has one. */
#ifndef NV2A_VK_PROGRESS_H
#define NV2A_VK_PROGRESS_H

#include "kernel.h"

/* Until *done is `count`: 1. 0: the user closed the window first. It opens only
 * after a moment, never takes the focus, and needs RECOMP_FB_WINDOW; without it this
 * only waits. */
int nv2a_vk_progress(const volatile LONG *done, LONG count, const char *card);

#endif
