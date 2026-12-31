/*
 * Performance overlay drawn over the presented frame (top left): a frame
 * time graph with the current frame time and rate, GPU memory in use, GPU
 * and CPU utilisation and the process's thread count. RECOMP_PERF_OVERLAY=1
 * turns it on (the settings window's "Performance overlay").
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

struct IDXGISwapChain;
struct ID3D11Device;

int perf_overlay_enabled(void);

/* Draws the overlay into the swap chain's back buffer; call right before
 * Present. Records the time since the last call as one frame. */
void perf_overlay_frame(struct ID3D11Device *dev, struct IDXGISwapChain *chain);

/* Drops the overlay's views of the back buffer: call before ResizeBuffers. */
void perf_overlay_release_target(void);

#ifdef __cplusplus
}
#endif
