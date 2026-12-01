/*
 * The NV2A executor's D3D9 back end (nv2a_gpu_backend.h).
 *
 * Direct3D 9 fixed-function back end for old GPUs (GeForce 3/4, Windows XP).
 * Switch: RECOMP_NV2A_BACKEND=d3d9.
 * Parts 1-2 cover: device, render targets, clear, flip, readback, triangle build.
 * Part 3 adds render-state mapping from Nv2aRenderState with state-cache and
 * statistics counters.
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
/* Part 3 render-state statistics */
static uint32_t s_unknown_enums = 0;
static uint32_t s_approx_blend_factors = 0;
static uint32_t s_wbuffer_draws = 0;
static uint32_t s_depth_clamp_draws = 0;
static uint32_t s_culled_whole = 0;
static uint32_t s_state_sent = 0;
static uint32_t s_state_skipped = 0;
static DWORD s_last_stats_tick = 0;

/* Cached last SetRenderState value; -1 means "unknown / not yet set".
 * Reset after each device reset so stale values are not reused. */
#define MAX_RENDER_STATES 256
static DWORD s_cached_state[MAX_RENDER_STATES];
static uint8_t s_cached_valid[MAX_RENDER_STATES];   /* 1: s_cached_state holds the device's value */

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

    memset(s_cached_state, 0xFF, sizeof(s_cached_state));
    memset(s_cached_valid, 0, sizeof(s_cached_valid));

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
    /* A new device starts from D3D9's defaults, not from what the cache
     * remembers of an earlier one. */
    memset(s_cached_valid, 0, sizeof(s_cached_valid));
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

static void nv2a_d3d9_set_render_state(D3DRENDERSTATETYPE type, DWORD value)
{
    if ((unsigned)type < MAX_RENDER_STATES && s_cached_valid[type]) {
        if (s_cached_state[type] == value) {
            s_state_skipped++;
            return;
        }
    }
    IDirect3DDevice9_SetRenderState(s_device, type, value);
    if ((unsigned)type < MAX_RENDER_STATES) {
        s_cached_state[type] = value;
        s_cached_valid[type] = 1;
    }
    s_state_sent++;
}

/* Map an NV2A OpenGL-style compare function to a D3D9 compare.
 * Returns D3DCMP_LESSEQUAL for unknown values; counts them in s_unknown_enums. */
static DWORD nv2a_cmp_to_d3d9(uint32_t f)
{
    if (f >= 0x200 && f <= 0x207)
        return (DWORD)(D3DCMP_NEVER + (f - 0x200));
    s_unknown_enums++;
    return D3DCMP_LESSEQUAL;
}

/* Map an NV2A blend factor to a D3D9 blend.  For the two CONSTANT_ALPHA
 * values (0x8003 / 0x8004) we approximate with BLENDFACTOR / INVBLENDFACTOR
 * and count them in s_approx_blend_factors.  Unknowns get a safe default and
 * are counted in s_unknown_enums. */
static DWORD nv2a_blend_to_d3d9(uint32_t f)
{
    switch (f) {
    case 0x0000: return D3DBLEND_ZERO;
    case 0x0001: return D3DBLEND_ONE;
    case 0x0300: return D3DBLEND_SRCCOLOR;
    case 0x0301: return D3DBLEND_INVSRCCOLOR;
    case 0x0302: return D3DBLEND_SRCALPHA;
    case 0x0303: return D3DBLEND_INVSRCALPHA;
    case 0x0304: return D3DBLEND_DESTALPHA;
    case 0x0305: return D3DBLEND_INVDESTALPHA;
    case 0x0306: return D3DBLEND_DESTCOLOR;
    case 0x0307: return D3DBLEND_INVDESTCOLOR;
    case 0x0308: return D3DBLEND_SRCALPHASAT;
    case 0x8001: /* CONSTANT_COLOR -> BLENDFACTOR */
        return D3DBLEND_BLENDFACTOR;
    case 0x8002: /* ONE_MINUS_CONSTANT_COLOR -> INVBLENDFACTOR */
        return D3DBLEND_INVBLENDFACTOR;
    case 0x8003: /* CONSTANT_ALPHA approximated as BLENDFACTOR */
    case 0x8004: /* ONE_MINUS_CONSTANT_ALPHA approximated as INVBLENDFACTOR */
        s_approx_blend_factors++;
        return (f == 0x8003) ? D3DBLEND_BLENDFACTOR : D3DBLEND_INVBLENDFACTOR;
    default:
        s_unknown_enums++;
        return D3DBLEND_ONE;   /* safe default */
    }
}

/* Map an NV2A blend equation to a D3D9 blend op. Unknowns default to ADD. */
static DWORD nv2a_blendop_to_d3d9(uint32_t eq)
{
    switch (eq) {
    case 0x800A: return D3DBLENDOP_SUBTRACT;
    case 0x800B: return D3DBLENDOP_REVSUBTRACT;
    case 0x8007: return D3DBLENDOP_MIN;
    case 0x8008: return D3DBLENDOP_MAX;
    default:     return D3DBLENDOP_ADD;   /* 0x8006 and everything else */
    }
}

/* Map an NV2A stencil operation to a D3D9 stencil op. Unknowns default to KEEP. */
static DWORD nv2a_stencil_op_to_d3d9(uint32_t op)
{
    switch (op) {
    case 0x1E01: return D3DSTENCILOP_REPLACE;
    case 0x1E02: return D3DSTENCILOP_INCRSAT;
    case 0x1E03: return D3DSTENCILOP_DECRSAT;
    case 0x150A: return D3DSTENCILOP_INVERT;
    case 0x8507: return D3DSTENCILOP_INCR;
    case 0x8508: return D3DSTENCILOP_DECR;
    case 0x0000: return D3DSTENCILOP_ZERO;
    default:     return D3DSTENCILOP_KEEP;
    }
}

/* Apply an Nv2aRenderState to the D3D9 device.  rs == NULL restores the old
 * phase-A defaults (cull none, Z on when has_depth, LEQUAL, no blending).
 * zmax is the depth-buffer max in integer depth units (16777215 for D24S8,
 * 65535 for D16, 1 otherwise) used only for polygon-offset bias.
 * Returns 0 when the draw must be skipped (both-face culling enabled). */
static int d3d9_apply_state(const Nv2aRenderState *rs, int has_depth, float zmax)
{
    /* ---- Cull mode -------------------------------------------------------- */
    static int s_cull_on = -1;
    if (s_cull_on < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D9_CULL");
        s_cull_on = !(e && *e == '0');
    }
    if (!s_cull_on) {
        nv2a_d3d9_set_render_state(D3DRS_CULLMODE, D3DCULL_NONE);
    } else if (rs && rs->cull_enable) {
        if (rs->cull_face == 0x408) {          /* GL_FRONT_AND_BACK */
            /* Both faces culled: skip the draw entirely; caller handles this. */
            s_culled_whole++;
        } else {
            int front_is_ccw = (rs->front_face == 0x901);
            int cull_back = (rs->cull_face == 0x405);
            /* BACK + CCW-wound front means back faces wind CW in screen space
             * (y grows downward, same as D3D9 screen-space coords), so cull CW.
             * FRONT is the opposite convention. */
            DWORD mode;
            if (cull_back)
                mode = front_is_ccw ? D3DCULL_CW : D3DCULL_CCW;
            else
                mode = front_is_ccw ? D3DCULL_CCW : D3DCULL_CW;
            nv2a_d3d9_set_render_state(D3DRS_CULLMODE, mode);
        }
    } else {
        nv2a_d3d9_set_render_state(D3DRS_CULLMODE, D3DCULL_NONE);
    }

    if (!rs) {
        /* Phase-A defaults: Z on when available, LEQUAL, no blending. */
        nv2a_d3d9_set_render_state(D3DRS_ZENABLE,  has_depth ? TRUE  : FALSE);
        nv2a_d3d9_set_render_state(D3DRS_ZWRITEENABLE, FALSE);
        nv2a_d3d9_set_render_state(D3DRS_ZFUNC,    D3DCMP_LESSEQUAL);
        nv2a_d3d9_set_render_state(D3DRS_ALPHATESTENABLE, FALSE);
        nv2a_d3d9_set_render_state(D3DRS_ALPHABLENDENABLE, FALSE);
        return 1;
    }

    /* Depth test / write --------------------------------------------------- */
    nv2a_d3d9_set_render_state(D3DRS_ZENABLE,      rs->depth_test_enable && has_depth ? TRUE : FALSE);
    nv2a_d3d9_set_render_state(D3DRS_ZWRITEENABLE,  rs->depth_write           && has_depth ? TRUE : FALSE);
    nv2a_d3d9_set_render_state(D3DRS_ZFUNC,         nv2a_cmp_to_d3d9(rs->depth_func));

    /* Alpha test ----------------------------------------------------------- */
    nv2a_d3d9_set_render_state(D3DRS_ALPHATESTENABLE, rs->alpha_test_enable ? TRUE : FALSE);
    nv2a_d3d9_set_render_state(D3DRS_ALPHAFUNC,       nv2a_cmp_to_d3d9(rs->alpha_func));
    nv2a_d3d9_set_render_state(D3DRS_ALPHAREF,        rs->alpha_ref & 0xFF);

    /* Blending ------------------------------------------------------------- */
    nv2a_d3d9_set_render_state(D3DRS_ALPHABLENDENABLE, rs->blend_enable ? TRUE : FALSE);
    nv2a_d3d9_set_render_state(D3DRS_SRCBLEND,         nv2a_blend_to_d3d9(rs->blend_src));
    nv2a_d3d9_set_render_state(D3DRS_DESTBLEND,        nv2a_blend_to_d3d9(rs->blend_dst));
    nv2a_d3d9_set_render_state(D3DRS_BLENDOP,          nv2a_blendop_to_d3d9(rs->blend_eq));
    nv2a_d3d9_set_render_state(D3DRS_BLENDFACTOR,      rs->blend_color);

    /* Colour write mask ----------------------------------------------------
     * NV2A packs A/R/G/B into bits 24/16/8/0; D3D uses bits 0/1/2/3. */
    {
        DWORD mask = 0;
        if (rs->color_mask & 0x01000000u) mask |= D3DCOLORWRITEENABLE_ALPHA;
        if (rs->color_mask & 0x00010000u) mask |= D3DCOLORWRITEENABLE_RED;
        if (rs->color_mask & 0x00000100u) mask |= D3DCOLORWRITEENABLE_GREEN;
        if (rs->color_mask & 0x00000001u) mask |= D3DCOLORWRITEENABLE_BLUE;
        nv2a_d3d9_set_render_state(D3DRS_COLORWRITEENABLE, mask);
    }

    /* Stencil -------------------------------------------------------------- */
    {
        /* Stencil is valid only on D24S8 targets. */
        int has_stencil = has_depth;  /* true when target's depth format is D24S8 */
        nv2a_d3d9_set_render_state(D3DRS_STENCILENABLE,
                              rs->stencil_enable && has_stencil ? TRUE : FALSE);
        if (rs->stencil_enable && has_stencil) {
            nv2a_d3d9_set_render_state(D3DRS_STENCILFUNC,     nv2a_cmp_to_d3d9(rs->stencil_func));
            nv2a_d3d9_set_render_state(D3DRS_STENCILREF,      rs->stencil_ref & 0xFF);
            nv2a_d3d9_set_render_state(D3DRS_STENCILMASK,     rs->stencil_func_mask & 0xFFFFFFFFu);
            nv2a_d3d9_set_render_state(D3DRS_STENCILWRITEMASK,rs->stencil_write_mask & 0xFFFFFFFFu);
            nv2a_d3d9_set_render_state(D3DRS_STENCILFAIL,     nv2a_stencil_op_to_d3d9(rs->stencil_fail));
            nv2a_d3d9_set_render_state(D3DRS_STENCILZFAIL,    nv2a_stencil_op_to_d3d9(rs->stencil_zfail));
            nv2a_d3d9_set_render_state(D3DRS_STENCILPASS,     nv2a_stencil_op_to_d3d9(rs->stencil_zpass));
        }
    }

    /* Polygon offset -------------------------------------------------------
     * D3D9 stores float bias/slope as DWORD bit patterns. */
    if (rs->poly_offset_fill && (rs->poly_offset_units != 0.0f || rs->poly_offset_factor != 0.0f)) {
        float bias_f  = rs->poly_offset_units / zmax;
        float slope_f = rs->poly_offset_factor;
        DWORD bias_dw  = *(DWORD *)&bias_f;
        DWORD slope_dw = *(DWORD *)&slope_f;
        nv2a_d3d9_set_render_state(D3DRS_DEPTHBIAS,          bias_dw);
        nv2a_d3d9_set_render_state(D3DRS_SLOPESCALEDEPTHBIAS, slope_dw);
    } else {
        nv2a_d3d9_set_render_state(D3DRS_DEPTHBIAS,          0);
        nv2a_d3d9_set_render_state(D3DRS_SLOPESCALEDEPTHBIAS, 0);
    }
    /* Return 1 when the draw should be skipped (FRONT_AND_BACK cull with env
     * switch on). */
    return !(rs && rs->cull_enable && rs->cull_face == 0x408);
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

    /* Track w-buffer and depth-clamp draws for statistics. */
    if (d->state && d->state->z_perspective) s_wbuffer_draws++;
    if (d->state && d->state->depth_clip == 0) s_depth_clamp_draws++;

    IDirect3DDevice9_SetRenderTarget(s_device, 0, t->render_target);
    IDirect3DDevice9_SetDepthStencilSurface(s_device, t->depth_stencil);
    IDirect3DDevice9_SetFVF(s_device, D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1);

    /* Lighting, FVF, and stage-0 diffuse are set here per phase-A contract;
     * the remaining fixed-function states come from the title's render state. */
    IDirect3DDevice9_SetRenderState(s_device, D3DRS_LIGHTING, FALSE);
    int proceed = d3d9_apply_state(d->state, t->depth_stencil != NULL, zmax);
    if (!proceed) return;   /* both-face cull: skip entirely */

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
        fprintf(stderr, "  [NV2A-D3D9] 10 s: %u flips, %u clears (%u partial colour masks), %u draws, %u triangles (behind %u, skipped prim %u, lit %u, no interp %u, bad attr %u), unknown enums %u, approx blend factors %u, W-buffer %u, depth-clamp %u, culled-whole %u, state sent/skipped %u/%u, %u targets\n",
                s_flip_count, s_clear_count, s_partial_colour_masks, s_draw_count, s_triangles, s_behind_eye, s_skipped_prims, s_skipped_lit, s_skipped_no_interp, s_bad_attr, s_unknown_enums, s_approx_blend_factors, s_wbuffer_draws, s_depth_clamp_draws, s_culled_whole, s_state_sent, s_state_skipped, s_num_targets);
        s_last_stats_tick = now;
        s_flip_count = 0; s_clear_count = 0; s_partial_colour_masks = 0;
        s_draw_count = 0; s_triangles = 0; s_behind_eye = 0;
        s_skipped_prims = 0; s_skipped_lit = 0; s_skipped_no_interp = 0; s_bad_attr = 0;
        s_unknown_enums = 0; s_approx_blend_factors = 0;
        s_wbuffer_draws = 0; s_depth_clamp_draws = 0; s_culled_whole = 0;
        s_state_sent = 0; s_state_skipped = 0;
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
