/* The D3D9 back end without a video overlay, for tests that play no movie. */
#include "nv2a_d3d9_overlay.h"

int nv2a_d3d9_overlay_update(IDirect3DDevice9 *dev) { (void)dev; return 0; }
int nv2a_d3d9_overlay_draw(IDirect3DDevice9 *dev, IDirect3DSurface9 *to, const RECT *at,
                           uint32_t w, uint32_t h, Nv2aD3d9FrameReader frame, void *ctx)
{
    (void)dev; (void)to; (void)at; (void)w; (void)h; (void)frame; (void)ctx;
    return 0;
}
void nv2a_d3d9_overlay_release(void) {}
