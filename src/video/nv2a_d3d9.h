/*
 * The NV2A executor's D3D9 back end (nv2a_gpu_backend.h).
 *
 * Direct3D 9 fixed-function back end for old GPUs (GeForce 3/4, Windows XP).
 * Builds the frame: device, one render target per guest surface, clear, flip, readback.
 * Draws count calls only in part 1.
 *
 * Opt-in: RECOMP_NV2A_BACKEND=d3d9 together with RECOMP_PB_EXEC, read by
 * nv2a_d3d9_install_from_env().
 */
#ifndef XBOX_NV2A_D3D9_H
#define XBOX_NV2A_D3D9_H
#if defined(_WIN32)
#include <stdint.h>
#include "nv2a_gpu_backend.h"

/* Registers the back end when RECOMP_NV2A_BACKEND=d3d9; returns 1 if it did. */
int nv2a_d3d9_install_from_env(void);

/* The interface table, for a caller that registers it itself (tests). */
const Nv2aGpuBackend *nv2a_d3d9_backend(void);

/* Create the device now or lazily; hwnd == NULL creates a hidden 64x64 window. Returns 0 on success. */
int nv2a_d3d9_init(void *hwnd);
void nv2a_d3d9_shutdown(void);

/* Where flip presents; NULL: nowhere. */
void nv2a_d3d9_set_window(void *hwnd);

/* Where a picture of shape w : h goes in a window of cw x ch: as large as fits,
 * centred; out is left, top, right, bottom. */
void nv2a_d3d9_frame_rect(uint32_t w, uint32_t h, uint32_t cw, uint32_t ch, int32_t out[4]);

/* 1 once the back end is registered, a real window has been set, and at
 * least one Present has succeeded into it; 0 otherwise. */
int nv2a_d3d9_presenting(void);

/* 1 while the screen is the title's own (RECOMP_NV2A_D3D9_EXCLUSIVE): Windows
 * must draw nothing of the window's frame, it lands on the picture. */
int nv2a_d3d9_fullscreen(void);

/* Read back the D3D9 target standing for the colour surface at guest address
 * `color_va`: w x h real pixels from (x, y), as 0xAARRGGBB, row-major. Returns
 * 0 on success, non-zero on error (no target or outside). */
int nv2a_d3d9_read_surface(uint32_t color_va, uint32_t x, uint32_t y,
                             uint32_t w, uint32_t h, uint32_t *argb);

/* The next picture presented to the window, as it leaves for it (settings menu
 * included), into argb: w x h is the client area's size. For tests. */
void nv2a_d3d9_read_present(uint32_t *argb, uint32_t w, uint32_t h);

/* Texture decoder hook. The executor's thread owns the sampler caches; in tests
 * a stub is provided. Default (NULL) calls nv2a_gpu_decode_texture directly. */
typedef int (*Nv2aD3d9TexDecoder)(const Nv2aGpuTexture *tex, uint32_t *argb_out);
void nv2a_d3d9_set_texture_decoder(Nv2aD3d9TexDecoder fn);

/* For tests: 0, as on a device without volume textures (the first slice as a
 * 2D texture). */
void nv2a_d3d9_set_volumes_enabled(int on);

/* Textures (or cube faces) read from guest memory since the start: decoded on
 * the CPU, one that failed counted too; DXT sent to the card as stored; and how
 * many of those were not the texture's first read in their frame. */
void nv2a_d3d9_texture_reads(uint32_t reads[3]);
/* Bytes of the textures made: all, those drawn in the last 300 frames, the most
 * one frame drew with; and how many were read again within 600 frames of being
 * released. The last two since the last 10 s line of the log. */
void nv2a_d3d9_texture_memory(uint32_t of[4]);

/* So far: draws that found the last one's setup standing, those of them with its
 * constants too, others that kept its render state, stages that kept their texture. */
void nv2a_d3d9_kept(uint32_t out[4]);

#endif
#endif
