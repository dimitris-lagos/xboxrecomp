/*
 * The NV2A executor's D3D11 back end (nv2a_gpu_backend.h), phase A.
 *
 * Geometry, vertex programs, fixed-function transform and lighting, texture
 * stage 0 (modulated by the diffuse colour), depth/stencil, blend, alpha test
 * and the flip run on a D3D11 device instead of the CPU rasteriser. Register
 * combiners and stages 1-3 are passed through but not used yet; render
 * targets live on the GPU only (the guest copy of a surface is not updated).
 *
 * Opt-in: RECOMP_NV2A_BACKEND=d3d11 together with RECOMP_PB_EXEC, read by
 * nv2a_d3d11_install_from_env(), which a game's startup calls once
 * (templates/new-game/src/main.c does). RECOMP_NV2A_D3D11_WARP=1 renders on
 * the WARP software device instead of the GPU; RECOMP_NV2A_D3D11_CULL=1
 * honours the title's cull state (off by default, as the CPU path draws
 * both faces).
 *
 * One call at a time, on the thread that executes the pushbuffer or on the
 * pipeline's submit thread, like the interface.
 */
#ifndef XBOX_NV2A_D3D11_H
#define XBOX_NV2A_D3D11_H
#if defined(_WIN32)
#include <stdint.h>
#include "nv2a_gpu_backend.h"

/* Registers the back end when RECOMP_NV2A_BACKEND=d3d11; returns 1 if it did.
 * The device itself is created on the first clear or draw; if that fails the
 * back end unregisters itself and the CPU path carries on. */
int nv2a_d3d11_install_from_env(void);

/* The interface table, for a caller that registers it itself (tests). */
const Nv2aGpuBackend *nv2a_d3d11_backend(void);

/* Create the device now; warp != 0 picks the WARP software rasteriser (no GPU
 * needed, which is what the headless test uses). Returns 0 on failure. */
int nv2a_d3d11_init(int warp);
/* Not while the pipeline's submit thread still has draws for it: a title never
 * calls this, the device goes with the process. */
void nv2a_d3d11_shutdown(void);

/* Read back the D3D11 target standing for the colour surface at guest address
 * `color_va`: w x h real pixels from (x, y), as 0xAARRGGBB, row-major. Returns
 * 0 if there is no such target. For tests and for the flip's present. */
int nv2a_d3d11_read_surface(uint32_t color_va, uint32_t x, uint32_t y,
                            uint32_t w, uint32_t h, uint32_t *argb);

/* The next picture presented to the window, as it leaves for it (overlay and
 * settings menu included): its first w x h pixels into argb. For tests. */
void nv2a_d3d11_read_present(uint32_t *argb, uint32_t w, uint32_t h);

/* Run `n` random register-combiner configurations through the GPU combiner
 * shader and through nv2a_rc_eval; returns how many differ (-1: not run).
 * Prints the first `verbose` mismatches. */
int nv2a_d3d11_rc_selftest(int n, uint32_t seed, int verbose);

/* Upload the BC volume `t` (DXT1/3/5, depth > 1, one level) the way draws do,
 * read the blocks back and decode them; returns how many texels differ from
 * `ref` (the CPU path's decode, slice after slice), -1 if not run. */
int nv2a_d3d11_bc_volume_selftest(const Nv2aGpuTexture *t, const uint32_t *ref);

/* The window to present into (an HWND), from the framebuffer window's own
 * thread once it exists. The back end then presents each flip through a
 * swap chain of its device; while nv2a_d3d11_presenting() the window does
 * not draw frames itself. */
void nv2a_d3d11_set_window(void *hwnd);
int nv2a_d3d11_presenting(void);

/* Every vertex attribute format, size and byte alignment pulled by the GPU's
 * vertex shader against nv2a_gpu_attr_decode; returns how many components
 * differ (-1: not run). Prints the first `verbose` mismatches. */
int nv2a_d3d11_attr_selftest(uint32_t seed, int verbose);

/* The lists the title names (Nv2aGpuDraw.index_list): copied to their buffer,
 * drawn from what was there, how often it was started (the first time too),
 * named but drawn with 32-bit indices; bytes written by width; and draws that
 * took the same-state path. */
typedef struct {
    uint32_t put, turns, wide, same;
    uint64_t hits, bytes16, bytes32;
} Nv2aD3d11ListStats;
void nv2a_d3d11_list_stats(Nv2aD3d11ListStats *out);

/* Batches drawn, dropped (shader or upload failure), shaders compiled. */
void nv2a_d3d11_stats(uint32_t *draws, uint32_t *dropped, uint32_t *programs);

#endif
#endif
