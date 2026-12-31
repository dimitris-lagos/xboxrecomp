/*
 * The NV2A executor's OpenGL back end (nv2a_gpu_backend.h), for old GPUs.
 *
 * Aimed at GeForce3/4-class hardware under Windows XP (OpenGL 1.5 with
 * NVIDIA's extensions), which shares the NV2A's design: one pbuffer per guest
 * surface, sampled through WGL_ARB_render_texture. Any driver with
 * WGL_ARB_pbuffer + WGL_ARB_render_texture runs it (the development PC's
 * Radeon does), so the common parts are testable without the old machine.
 *
 * Opt-in: RECOMP_NV2A_BACKEND=gl together with RECOMP_PB_EXEC, read by
 * nv2a_gl_install_from_env().
 */
#ifndef XBOX_NV2A_GL_H
#define XBOX_NV2A_GL_H
#if defined(_WIN32)
#include <stdint.h>
#include "nv2a_gpu_backend.h"

/* Registers the back end when RECOMP_NV2A_BACKEND=gl; returns 1 if it did. */
int nv2a_gl_install_from_env(void);

/* The interface table, for a caller that registers it itself (tests). */
const Nv2aGpuBackend *nv2a_gl_backend(void);

/* The window frames are presented to (from the window's thread; adopted by
 * the executor's thread at the next flip). */
void nv2a_gl_set_window(void *hwnd);

/* 1 once the back end presents into the window itself. */
int nv2a_gl_presenting(void);

/* Read back w x h pixels at (x, y) of the target for `color_va`, rows from
 * the guest's row y downwards, as 0xAARRGGBB. Returns 0 on success. */
int nv2a_gl_read_surface(uint32_t color_va, uint32_t x, uint32_t y,
                         uint32_t w, uint32_t h, uint32_t *argb);

/* The next picture presented to the window, as it leaves for it (settings menu
 * included), into argb: w x h is the client area's size. For tests. */
void nv2a_gl_read_present(uint32_t *argb, uint32_t w, uint32_t h);

/* Tests: decode textures with `fn` instead of the executor's sampler. */
typedef int (*Nv2aGlTexDecoder)(const Nv2aGpuTexture *tex, uint32_t *argb_out);
void nv2a_gl_set_texture_decoder(Nv2aGlTexDecoder fn);

/* Tests: what the card is used for, and the draws by the path they took since
 * the last 10 s report (made by a flip). */
typedef struct {
    int      volumes;                   /* volume textures with all their slices */
    int      buffers;                   /* vertices kept in the card's buffers */
    uint32_t fragment_draws, combiner_draws;    /* ARB program; NV_register_combiners */
    uint32_t program_draws, memory_draws;       /* vertex program; of those, not from a buffer */
} Nv2aGlPaths;
void nv2a_gl_paths(Nv2aGlPaths *out);

#endif
#endif
