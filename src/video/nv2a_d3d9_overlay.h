/*
 * The NV2A's video overlay (PVIDEO) in the D3D9 back end: the title's movies
 * over the frame a flip shows.
 */
#ifndef XBOX_NV2A_D3D9_OVERLAY_H
#define XBOX_NV2A_D3D9_OVERLAY_H
#if defined(_WIN32)
#include <stdint.h>
#include <d3d9.h>

/* The frame below the overlay, w x h as 0xAARRGGBB; 0: there is none. Asked
 * for only with a colour key. */
typedef int (*Nv2aD3d9FrameReader)(void *ctx, uint32_t w, uint32_t h, uint32_t *argb);

/* Take the bank the title submitted, if any, and hand it back. 1 while a
 * picture is to be shown. Once per flip, outside a scene. */
int nv2a_d3d9_overlay_update(IDirect3DDevice9 *dev);

/* The picture over the frame in `to`, where the frame (w x h guest pixels)
 * fills `at`. After an update that said 1. Returns 1 when it was drawn. */
int nv2a_d3d9_overlay_draw(IDirect3DDevice9 *dev, IDirect3DSurface9 *to, const RECT *at,
                           uint32_t w, uint32_t h, Nv2aD3d9FrameReader frame, void *ctx);

/* Before a Reset and at the end: nothing on the card, nothing to show. */
void nv2a_d3d9_overlay_release(void);

#endif
#endif
