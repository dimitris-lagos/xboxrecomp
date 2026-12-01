/*
 * The NV2A executor's D3D9 back end (nv2a_gpu_backend.h).
 *
 * Direct3D 9 fixed-function back end for old GPUs (GeForce 3/4, Windows XP).
 * Switch: RECOMP_NV2A_BACKEND=d3d9.
 * Part 1 covers: device, render targets, clear, flip, readback.
 * Draws count calls only.
 *
 * COBJMACROS and IDirect3DDevice9_* macros used.
 */
#if defined(_WIN32)
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_d3d9.h"

#define MAX_TARGETS 32

typedef struct {
    uint32_t color_va;
    uint32_t width;
    uint32_t height;
    uint32_t zeta_va;
    uint32_t zeta_format;
    uint64_t last_used;
    IDirect3DSurface9 *render_target;
    IDirect3DSurface9 *depth_stencil;
} D3D9TargetEntry;

static IDirect3D9 *s_d3d = NULL;
static IDirect3DDevice9 *s_device = NULL;
static HWND s_window = NULL;
static HWND s_hidden_window = NULL;
static int s_initialized = 0;
static int s_need_reset = 0;
static int s_depth_warned = 0;
static uint32_t s_bb_w = 64;
static uint32_t s_bb_h = 64;

static D3D9TargetEntry s_targets[MAX_TARGETS];
static uint32_t s_num_targets = 0;
static uint64_t s_access_counter = 0;

/* Statistics */
static uint32_t s_flip_count = 0;
static uint32_t s_clear_count = 0;
static uint32_t s_partial_colour_masks = 0;
#include "nv2a_d3d9_verts.h"

/* ... */

static uint32_t s_draw_count = 0;
static uint32_t s_triangles = 0;
static uint32_t s_behind_eye = 0;
static uint32_t s_skipped_prims = 0;
static uint32_t s_skipped_lit = 0;
static uint32_t s_skipped_no_interp = 0;
static uint32_t s_bad_attr = 0;
static DWORD s_last_stats_tick = 0;

static LRESULT CALLBACK nv2a_d3d9_hidden_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

static HWND nv2a_d3d9_create_hidden_window(void)
{
    WNDCLASSA wc;
    HINSTANCE hinst = GetModuleHandleA(NULL);
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = nv2a_d3d9_hidden_wndproc;
    wc.hInstance = hinst;
    wc.lpszClassName = "Nv2aD3D9HiddenWindow";
    RegisterClassA(&wc);
    return CreateWindowExA(0, "Nv2aD3D9HiddenWindow", "NV2A D3D9 Hidden",
                           WS_POPUP, 0, 0, 64, 64, NULL, NULL, hinst, NULL);
}

static int d3d9_reset(uint32_t w, uint32_t h)
{
    if (w == 0) w = 1;
    if (h == 0) h = 1;

    if (s_device) {
        IDirect3DDevice9_SetDepthStencilSurface(s_device, NULL);
    }
    uint32_t i;
    for (i = 0; i < s_num_targets; i++) {
        if (s_targets[i].render_target) {
            IDirect3DSurface9_Release(s_targets[i].render_target);
            s_targets[i].render_target = NULL;
        }
        if (s_targets[i].depth_stencil) {
            IDirect3DSurface9_Release(s_targets[i].depth_stencil);
            s_targets[i].depth_stencil = NULL;
        }
    }
    s_num_targets = 0;

    if (!s_device) return -1;

    D3DPRESENT_PARAMETERS pp;
    memset(&pp, 0, sizeof(pp));
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferWidth = w;
    pp.BackBufferHeight = h;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    pp.hDeviceWindow = s_window ? s_window : s_hidden_window;

    HRESULT hr = IDirect3DDevice9_Reset(s_device, &pp);
    if (SUCCEEDED(hr)) {
        s_bb_w = w;
        s_bb_h = h;
        s_need_reset = 0;
        return 0;
    } else {
        s_need_reset = 1;
        return -1;
    }
}

int nv2a_d3d9_init(void *hwnd)
{
    if (s_initialized) {
        if (hwnd && !s_window) {
            s_window = (HWND)hwnd;
        }
        return 0;
    }

    if (hwnd) {
        s_window = (HWND)hwnd;
    } else {
        if (!s_hidden_window) {
            s_hidden_window = nv2a_d3d9_create_hidden_window();
        }
        s_window = s_hidden_window;
    }

    s_d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!s_d3d) {
        fprintf(stderr, "  [NV2A-D3D9] Direct3DCreate9 failed\n");
        return -1;
    }

    D3DPRESENT_PARAMETERS pp;
    memset(&pp, 0, sizeof(pp));
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferWidth = 64;
    pp.BackBufferHeight = 64;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    pp.hDeviceWindow = s_window ? s_window : s_hidden_window;

    HRESULT hr = IDirect3D9_CreateDevice(s_d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL,
                                         pp.hDeviceWindow,
                                         D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE,
                                         &pp, &s_device);
    if (FAILED(hr)) {
        hr = IDirect3D9_CreateDevice(s_d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_REF,
                                     pp.hDeviceWindow,
                                     D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE,
                                     &pp, &s_device);
        if (FAILED(hr)) {
            fprintf(stderr, "  [NV2A-D3D9] CreateDevice failed (0x%08X)\n", (unsigned int)hr);
            IDirect3D9_Release(s_d3d);
            s_d3d = NULL;
            return -1;
        }
    }

    s_bb_w = 64;
    s_bb_h = 64;
    s_initialized = 1;
    s_last_stats_tick = GetTickCount();
    return 0;
}

void nv2a_d3d9_shutdown(void)
{
    uint32_t i;
    for (i = 0; i < s_num_targets; i++) {
        if (s_targets[i].render_target) {
            IDirect3DSurface9_Release(s_targets[i].render_target);
            s_targets[i].render_target = NULL;
        }
        if (s_targets[i].depth_stencil) {
            IDirect3DSurface9_Release(s_targets[i].depth_stencil);
            s_targets[i].depth_stencil = NULL;
        }
    }
    s_num_targets = 0;

    if (s_device) {
        IDirect3DDevice9_Release(s_device);
        s_device = NULL;
    }
    if (s_d3d) {
        IDirect3D9_Release(s_d3d);
        s_d3d = NULL;
    }
    if (s_hidden_window) {
        DestroyWindow(s_hidden_window);
        s_hidden_window = NULL;
    }
    s_window = NULL;
    s_initialized = 0;
}

void nv2a_d3d9_set_window(void *hwnd)
{
    s_window = (HWND)hwnd;
    if (!s_window && s_initialized && !s_hidden_window) {
        s_hidden_window = nv2a_d3d9_create_hidden_window();
        s_window = s_hidden_window;
    }
}

static D3D9TargetEntry *nv2a_d3d9_get_or_create_target(const Nv2aGpuSurface *s)
{
    uint32_t i;
    uint32_t lru_idx = 0;
    uint64_t oldest_use = (uint64_t)-1;

    if (s_need_reset) {
        return NULL;
    }
    if (!s_initialized) {
        if (nv2a_d3d9_init(NULL) != 0) {
            return NULL;
        }
    }

    for (i = 0; i < s_num_targets; i++) {
        if (s_targets[i].color_va == s->color_va) {
            if (s_targets[i].width < s->width || s_targets[i].height < s->height ||
                s_targets[i].zeta_va != s->zeta_va || s_targets[i].zeta_format != s->zeta_format) {
                /* Recreated larger: old pixels are lost (acceptable in part 1). */
                if (s_targets[i].render_target) {
                    IDirect3DSurface9_Release(s_targets[i].render_target);
                    s_targets[i].render_target = NULL;
                }
                if (s_targets[i].depth_stencil) {
                    IDirect3DSurface9_Release(s_targets[i].depth_stencil);
                    s_targets[i].depth_stencil = NULL;
                }
                
                uint32_t w = s->width > s_targets[i].width ? s->width : s_targets[i].width;
                uint32_t h = s->height > s_targets[i].height ? s->height : s_targets[i].height;
                if (w == 0) w = 1;
                if (h == 0) h = 1;

                HRESULT hr = IDirect3DDevice9_CreateRenderTarget(s_device, w, h,
                                                                 D3DFMT_A8R8G8B8,
                                                                 D3DMULTISAMPLE_NONE, 0,
                                                                 FALSE,
                                                                 &s_targets[i].render_target, NULL);
                if (FAILED(hr)) return NULL;

                if (s->zeta_va != 0) {
                    D3DFORMAT zfmt = (s->zeta_format == 1) ? D3DFMT_D16 : D3DFMT_D24S8;
                    HRESULT zhr = IDirect3DDevice9_CreateDepthStencilSurface(s_device, w, h,
                                                                 zfmt,
                                                                 D3DMULTISAMPLE_NONE, 0,
                                                                 TRUE,
                                                                 &s_targets[i].depth_stencil, NULL);
                    if (FAILED(zhr)) {
                        s_targets[i].depth_stencil = NULL;
                        if (!s_depth_warned) {
                            s_depth_warned = 1;
                            fprintf(stderr, "  [NV2A-D3D9] depth surface %ux%u failed (0x%08X): drawing without depth\n",
                                    w, h, (unsigned int)zhr);
                        }
                    }
                }

                s_targets[i].width = w;
                s_targets[i].height = h;
                s_targets[i].zeta_va = s->zeta_va;
                s_targets[i].zeta_format = s->zeta_format;
            }
            s_access_counter++;
            s_targets[i].last_used = s_access_counter;
            return &s_targets[i];
        }
    }

    if (s_num_targets < MAX_TARGETS) {
        i = s_num_targets++;
    } else {
        for (i = 0; i < MAX_TARGETS; i++) {
            if (s_targets[i].last_used < oldest_use) {
                oldest_use = s_targets[i].last_used;
                lru_idx = i;
            }
        }
        i = lru_idx;
        if (s_targets[i].render_target) {
            IDirect3DSurface9_Release(s_targets[i].render_target);
            s_targets[i].render_target = NULL;
        }
        if (s_targets[i].depth_stencil) {
            IDirect3DSurface9_Release(s_targets[i].depth_stencil);
            s_targets[i].depth_stencil = NULL;
        }
    }

    uint32_t w = s->width ? s->width : 64;
    uint32_t h = s->height ? s->height : 64;

    HRESULT hr = IDirect3DDevice9_CreateRenderTarget(s_device, w, h,
                                                     D3DFMT_A8R8G8B8,
                                                     D3DMULTISAMPLE_NONE, 0,
                                                     FALSE,
                                                     &s_targets[i].render_target, NULL);
    if (FAILED(hr)) return NULL;

    s_targets[i].depth_stencil = NULL;
    if (s->zeta_va != 0) {
        D3DFORMAT zfmt = (s->zeta_format == 1) ? D3DFMT_D16 : D3DFMT_D24S8;
        HRESULT zhr = IDirect3DDevice9_CreateDepthStencilSurface(s_device, w, h,
                                                                 zfmt,
                                                                 D3DMULTISAMPLE_NONE, 0,
                                                                 TRUE,
                                                                 &s_targets[i].depth_stencil, NULL);
        if (FAILED(zhr)) {
            s_targets[i].depth_stencil = NULL;
            if (!s_depth_warned) {
                s_depth_warned = 1;
                fprintf(stderr, "  [NV2A-D3D9] depth surface %ux%u failed (0x%08X): drawing without depth\n",
                        w, h, (unsigned int)zhr);
            }
        }
    }

    s_targets[i].color_va = s->color_va;
    s_targets[i].width = w;
    s_targets[i].height = h;
    s_targets[i].zeta_va = s->zeta_va;
    s_targets[i].zeta_format = s->zeta_format;
    s_access_counter++;
    s_targets[i].last_used = s_access_counter;

    return &s_targets[i];
}

static void nv2a_d3d9_clear_internal(const Nv2aGpuSurface *s, const Nv2aRenderState *rs,
                                    const Nv2aGpuClear *c)
{
    if (s_need_reset) {
        return;
    }
    (void)rs;
    if (!s) return;
    D3D9TargetEntry *t = nv2a_d3d9_get_or_create_target(s);
    if (!t || !t->render_target) return;

    IDirect3DDevice9_SetRenderTarget(s_device, 0, t->render_target);
    IDirect3DDevice9_SetDepthStencilSurface(s_device, t->depth_stencil);

    DWORD flags = 0;
    /* D3DCLEAR_STENCIL is invalid on a depth format without stencil (D16) */
    if ((c->flags & 0xF0) != 0) {
        flags |= D3DCLEAR_TARGET;
    }
    if ((c->flags & 0x1) != 0 && t->depth_stencil != NULL) {
        flags |= D3DCLEAR_ZBUFFER;
    }
    if ((c->flags & 0x2) != 0 && t->depth_stencil != NULL && t->zeta_format == 2) {
        flags |= D3DCLEAR_STENCIL;
    }

    if (flags != 0) {
        D3DRECT rect;
        rect.x1 = (LONG)c->x0;
        rect.y1 = (LONG)c->y0;
        rect.x2 = (LONG)c->x1;
        rect.y2 = (LONG)c->y1;
        
        if (rect.x1 < 0) rect.x1 = 0;
        if (rect.y1 < 0) rect.y1 = 0;
        if (rect.x2 > (LONG)t->width) rect.x2 = (LONG)t->width;
        if (rect.y2 > (LONG)t->height) rect.y2 = (LONG)t->height;

        if (rect.x2 <= rect.x1 || rect.y2 <= rect.y1) {
            /* Still count the clear */
        } else {
            uint32_t argb = c->argb;
            DWORD d3d_color = argb;

            float depth = 1.0f;
            DWORD stencil = 0;
            if ((c->flags & 0x1) != 0) {
                if (t->zeta_format == 1) {
                    depth = (float)(c->zstencil & 0xFFFF) / 65535.0f;
                } else {
                    depth = (float)((c->zstencil >> 8) & 0xFFFFFF) / 16777215.0f;
                }
            }
            if ((c->flags & 0x2) != 0) {
                stencil = c->zstencil & 0xFF;
            }

            IDirect3DDevice9_Clear(s_device, 1, &rect, flags, d3d_color, depth, stencil);
        }
    }

    s_clear_count++;
    if ((c->flags & 0xF0) != 0) {
        uint32_t masked = c->flags & 0xF0;
        if (masked != 0xF0) {
            s_partial_colour_masks++;
        }
    }
}

static void nv2a_d3d9_draw_internal(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d)
{
    if (s_need_reset) return;
    s_draw_count++;

    D3D9TargetEntry *t = nv2a_d3d9_get_or_create_target(s);
    if (!t || !t->render_target) return;

    static Nv2aD3d9Vtx *buf = NULL;
    static uint32_t buf_cap = 0;
    uint32_t needed = 3 * d->index_count + 6;
    if (buf_cap < needed) {
        buf = (Nv2aD3d9Vtx *)realloc(buf, needed * sizeof(Nv2aD3d9Vtx));
        buf_cap = needed;
    }

    Nv2aD3d9VtxStats st;
    float sx = s->aa_sx == 0 ? 1.0f : (float)s->aa_sx;
    float sy = s->aa_sy == 0 ? 1.0f : (float)s->aa_sy;
    float zmax = (s->zeta_format == 1) ? 65535.0f : ((s->zeta_format == 2) ? 16777215.0f : 1.0f);
    
    uint32_t n = nv2a_d3d9_build_triangles(d, sx, sy, zmax, buf, buf_cap, &st);
    
    s_triangles += st.triangles;
    s_behind_eye += st.behind_eye;
    s_skipped_prims += st.skipped_prims;
    s_skipped_lit += st.skipped_lit;
    s_skipped_no_interp += st.skipped_no_interp;
    s_bad_attr += st.bad_attr;

    if (n == 0) return;

    IDirect3DDevice9_SetRenderTarget(s_device, 0, t->render_target);
    IDirect3DDevice9_SetDepthStencilSurface(s_device, t->depth_stencil);
    IDirect3DDevice9_SetFVF(s_device, D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1);

    IDirect3DDevice9_SetRenderState(s_device, D3DRS_LIGHTING, FALSE);
    IDirect3DDevice9_SetRenderState(s_device, D3DRS_CULLMODE, D3DCULL_NONE);
    IDirect3DDevice9_SetRenderState(s_device, D3DRS_ZENABLE, t->depth_stencil != NULL ? TRUE : FALSE);
    IDirect3DDevice9_SetRenderState(s_device, D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    IDirect3DDevice9_SetRenderState(s_device, D3DRS_ALPHABLENDENABLE, FALSE);
    
    IDirect3DDevice9_SetTextureStageState(s_device, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    IDirect3DDevice9_SetTextureStageState(s_device, 0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    IDirect3DDevice9_SetTextureStageState(s_device, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    IDirect3DDevice9_SetTextureStageState(s_device, 0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    IDirect3DDevice9_SetTexture(s_device, 0, NULL);

    IDirect3DDevice9_BeginScene(s_device);
    IDirect3DDevice9_DrawPrimitiveUP(s_device, D3DPT_TRIANGLELIST, n / 3, buf, sizeof(Nv2aD3d9Vtx));
    IDirect3DDevice9_EndScene(s_device);
}

static void nv2a_d3d9_flip_internal(const Nv2aGpuSurface *front)
{
    s_flip_count++;

    if (!front) return;
    
    if (s_need_reset) {
        if (s_device) {
            HRESULT hr = IDirect3DDevice9_TestCooperativeLevel(s_device);
            if (hr == D3DERR_DEVICENOTRESET) {
                RECT rect;
                GetClientRect(s_window ? s_window : s_hidden_window, &rect);
                d3d9_reset(rect.right - rect.left, rect.bottom - rect.top);
            }
        }
        if (s_need_reset) return;
    } else if (s_window && s_window != s_hidden_window) {
        RECT rect;
        GetClientRect(s_window, &rect);
        uint32_t w = rect.right - rect.left;
        uint32_t h = rect.bottom - rect.top;
        if (w > 0 && h > 0 && (w != s_bb_w || h != s_bb_h)) {
            if (d3d9_reset(w, h) != 0) return;
        }
    }

    uint32_t scanout = front->scanout_va != 0 ? front->scanout_va : front->color_va;
    D3D9TargetEntry *t = NULL;
    uint32_t i;
    for (i = 0; i < s_num_targets; i++) {
        if (s_targets[i].color_va == scanout) {
            t = &s_targets[i];
            break;
        }
    }
    if (!t && s_num_targets > 0) {
        t = &s_targets[0];
    }

    if (t && t->render_target && s_device) {
        IDirect3DSurface9 *back_buf = NULL;
        HRESULT hr = IDirect3DDevice9_GetBackBuffer(s_device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &back_buf);
        if (SUCCEEDED(hr) && back_buf) {
            IDirect3DDevice9_StretchRect(s_device, t->render_target, NULL, back_buf, NULL, D3DTEXF_NONE);
            IDirect3DSurface9_Release(back_buf);
        }
    }

    if (s_device) {
        HRESULT hr = IDirect3DDevice9_Present(s_device, NULL, NULL, NULL, NULL);
        if (hr == D3DERR_DEVICELOST) {
            s_need_reset = 1;
        } else if (hr == D3DERR_DEVICENOTRESET) {
            RECT rect;
            GetClientRect(s_window ? s_window : s_hidden_window, &rect);
            d3d9_reset(rect.right - rect.left, rect.bottom - rect.top);
        }
    }

    DWORD now = GetTickCount();
    if (now - s_last_stats_tick >= 10000) {
        fprintf(stderr, "  [NV2A-D3D9] 10 s: %u flips, %u clears (%u partial colour masks), %u draws, %u triangles (behind %u, skipped prim %u, lit %u, no interp %u, bad attr %u), %u targets\n",
                s_flip_count, s_clear_count, s_partial_colour_masks, s_draw_count, s_triangles, s_behind_eye, s_skipped_prims, s_skipped_lit, s_skipped_no_interp, s_bad_attr, s_num_targets);
        s_last_stats_tick = now;
        s_flip_count = 0; s_clear_count = 0; s_partial_colour_masks = 0;
        s_draw_count = 0; s_triangles = 0; s_behind_eye = 0;
        s_skipped_prims = 0; s_skipped_lit = 0; s_skipped_no_interp = 0; s_bad_attr = 0;
    }
}

int nv2a_d3d9_read_surface(uint32_t color_va, uint32_t x, uint32_t y,
                            uint32_t w, uint32_t h, uint32_t *argb)
{
    uint32_t i;
    D3D9TargetEntry *t = NULL;
    for (i = 0; i < s_num_targets; i++) {
        if (s_targets[i].color_va == color_va) {
            t = &s_targets[i];
            break;
        }
    }
    if (!t || !t->render_target || !s_device) {
        return -1;
    }

    if (w > t->width || h > t->height || x > t->width - w || y > t->height - h) {
        return -1;
    }

    IDirect3DSurface9 *sys_surf = NULL;
    HRESULT hr = IDirect3DDevice9_CreateOffscreenPlainSurface(s_device,
                                                              t->width, t->height,
                                                              D3DFMT_A8R8G8B8,
                                                              D3DPOOL_SYSTEMMEM,
                                                              &sys_surf, NULL);
    if (FAILED(hr)) {
        return -1;
    }

    hr = IDirect3DDevice9_GetRenderTargetData(s_device, t->render_target, sys_surf);
    if (FAILED(hr)) {
        IDirect3DSurface9_Release(sys_surf);
        return -1;
    }

    D3DLOCKED_RECT locked;
    hr = IDirect3DSurface9_LockRect(sys_surf, &locked, NULL, D3DLOCK_READONLY);
    if (FAILED(hr)) {
        IDirect3DSurface9_Release(sys_surf);
        return -1;
    }

    uint32_t row;
    for (row = 0; row < h; row++) {
        uint8_t *src_row = (uint8_t *)locked.pBits + (y + row) * locked.Pitch + x * 4;
        uint32_t *dest_row = argb + row * w;
        memcpy(dest_row, src_row, w * 4);
    }

    IDirect3DSurface9_UnlockRect(sys_surf);
    IDirect3DSurface9_Release(sys_surf);
    return 0;
}

static const Nv2aGpuBackend s_vtbl = {
    nv2a_d3d9_clear_internal,
    nv2a_d3d9_draw_internal,
    nv2a_d3d9_flip_internal
};

const Nv2aGpuBackend *nv2a_d3d9_backend(void)
{
    return &s_vtbl;
}

int nv2a_d3d9_install_from_env(void)
{
    const char *e = getenv("RECOMP_NV2A_BACKEND");
    if (!e || _stricmp(e, "d3d9") != 0) return 0;
    nv2a_gpu_backend_register(&s_vtbl);
    fprintf(stderr, "  [NV2A-D3D9] GPU back end selected (RECOMP_NV2A_BACKEND=d3d9)\n");
    return 1;
}
#endif /* _WIN32 */
