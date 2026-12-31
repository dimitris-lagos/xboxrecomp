/*
 * The NV2A's video overlay (PVIDEO) in the D3D9 back end.
 *
 * Titles play movies through it (Bink's Xbox player does): a YUY2 image in
 * guest memory that the console scales over the framebuffer at scanout,
 * optionally only where the frame holds a colour key. A bank stays pending
 * until the scanout has taken it, so a back end that ignores the overlay
 * shows black and never gives the title its memory back.
 *
 * The card converts and scales the image (StretchRect from a YUY2 surface,
 * GeForce3/4 drivers have it). With a colour key, or on a card without the
 * conversion, pvideo_scanout.h does it on the CPU and the card only scales.
 *
 * RECOMP_NV2A_D3D9_YUY2=0: always on the CPU (comparison).
 */
#if defined(_WIN32)
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_d3d9_overlay.h"
#include "pvideo_scanout.h"
#include "../nv2a/nv2a_mmio_hook.h"  /* nv2a_hook_pvideo_snapshot / _consume */
#include "xbox_memory_layout.h"      /* xbox_GuestHostAddress */
extern uint32_t g_xbox_contig_size;

static IDirect3DSurface9 *s_surf;       /* what StretchRect reads (default pool) */
static uint32_t s_sw, s_sh;
static D3DFORMAT s_sfmt;
static int s_yuy2 = -1;                 /* the card converts YUY2 */
static int s_live;                      /* a picture is on the screen */
static int s_on_card;                   /* it is in s_surf, ready to scale */
static uint32_t s_regs[0x1000 / 4];     /* the registers it came with */
static unsigned s_bank;
static uint8_t *s_image;                /* its bytes, when the CPU converts them */
static size_t s_image_bytes, s_image_room;
static uint32_t *s_rgb;
static size_t s_rgb_room;               /* pixels */

#define PV(regs, reg, bank) (regs)[((reg) + (bank) * 4u) / 4u]

void nv2a_d3d9_overlay_release(void)
{
    if (s_surf)
        IDirect3DSurface9_Release(s_surf);
    s_surf = NULL;
    s_live = s_on_card = 0;
    s_yuy2 = -1;
    free(s_image);
    free(s_rgb);
    s_image = NULL;
    s_rgb = NULL;
    s_image_room = s_rgb_room = 0;
}

static int card_converts(IDirect3DDevice9 *dev)
{
    const char *e = getenv("RECOMP_NV2A_D3D9_YUY2");
    D3DDEVICE_CREATION_PARAMETERS cp;
    D3DDISPLAYMODE dm;
    IDirect3D9 *d3d = NULL;
    int ok = 0;

    if (e && e[0] == '0')
        return 0;
    if (FAILED(IDirect3DDevice9_GetDirect3D(dev, &d3d)))
        return 0;
    if (SUCCEEDED(IDirect3DDevice9_GetCreationParameters(dev, &cp))
        && SUCCEEDED(IDirect3D9_GetAdapterDisplayMode(d3d, cp.AdapterOrdinal, &dm)))
        ok = SUCCEEDED(IDirect3D9_CheckDeviceFormat(d3d, cp.AdapterOrdinal, cp.DeviceType, dm.Format, 0,
                                                    D3DRTYPE_SURFACE, D3DFMT_YUY2))
             && SUCCEEDED(IDirect3D9_CheckDeviceFormatConversion(d3d, cp.AdapterOrdinal, cp.DeviceType,
                                                                 D3DFMT_YUY2, D3DFMT_X8R8G8B8));
    IDirect3D9_Release(d3d);
    return ok;
}

/* rows x row_bytes from src into s_surf, made anew when size or format differ. */
static int to_card(IDirect3DDevice9 *dev, D3DFORMAT fmt, uint32_t w, uint32_t h,
                   const void *src, size_t src_pitch, size_t row_bytes)
{
    D3DLOCKED_RECT lk;
    uint32_t y;

    if (!s_surf || s_sw != w || s_sh != h || s_sfmt != fmt) {
        if (s_surf)
            IDirect3DSurface9_Release(s_surf);
        s_surf = NULL;
        if (FAILED(IDirect3DDevice9_CreateOffscreenPlainSurface(dev, w, h, fmt, D3DPOOL_DEFAULT,
                                                                &s_surf, NULL))) {
            s_surf = NULL;
            return 0;
        }
        s_sw = w;
        s_sh = h;
        s_sfmt = fmt;
    }
    if (FAILED(IDirect3DSurface9_LockRect(s_surf, &lk, NULL, 0)))
        return 0;
    for (y = 0; y < h; y++)
        memcpy((uint8_t *)lk.pBits + (size_t)y * lk.Pitch, (const uint8_t *)src + y * src_pitch, row_bytes);
    IDirect3DSurface9_UnlockRect(s_surf);
    return 1;
}

static int room(void **p, size_t *have, size_t want, size_t each)
{
    void *n;
    if (want <= *have)
        return 1;
    n = realloc(*p, want * each);
    if (!n)
        return 0;
    *p = n;
    *have = want;
    return 1;
}

int nv2a_d3d9_overlay_update(IDirect3DDevice9 *dev)
{
    uint32_t regs[0x1000 / 4];
    unsigned bank;

    if (!nv2a_hook_pvideo_snapshot(regs))
        return 0;
    if (regs[NV_PVIDEO_STOP / 4] & 1u)
        return s_live = 0;
    if (s_live && PV(regs, NV_PVIDEO_SIZE_IN, s_bank) == UINT32_MAX)
        s_live = 0;
    for (bank = 0; bank < 2; bank++) {
        uint32_t format = PV(regs, NV_PVIDEO_FORMAT, bank), pitch = format & NV_PVIDEO_FORMAT_PITCH;
        uint32_t iw = PV(regs, NV_PVIDEO_SIZE_IN, bank) & 0x7ff;
        uint32_t ih = (PV(regs, NV_PVIDEO_SIZE_IN, bank) >> 16) & 0x7ff;
        uint64_t physical = (uint64_t)PV(regs, NV_PVIDEO_BASE, bank) + PV(regs, NV_PVIDEO_OFFSET, bank);
        uint64_t bytes = (uint64_t)pitch * ih;
        const uint8_t *src;

        if (!(regs[NV_PVIDEO_BUFFER / 4] & (1u << (bank * 4u))))
            continue;
        if (!iw || !ih || (iw & 1u) || pitch < iw * 2u || ((format & NV_PVIDEO_FORMAT_COLOR) >> 16) != 1u
            || (uint64_t)PV(regs, NV_PVIDEO_OFFSET, bank) + bytes > PV(regs, NV_PVIDEO_LIMIT, bank)
            || physical + bytes > g_xbox_contig_size)
            continue;
        src = (const uint8_t *)xbox_GuestHostAddress(0x80000000u + (uint32_t)physical);
        if (s_yuy2 < 0)
            s_yuy2 = card_converts(dev);
        s_on_card = 0;
        if (s_yuy2 && !(format & NV_PVIDEO_FORMAT_DISPLAY)) {
            s_on_card = to_card(dev, D3DFMT_YUY2, iw, ih, src, pitch, iw * 2u);
            if (!s_on_card)
                s_yuy2 = 0;
        }
        if (!s_on_card) {
            if (!room((void **)&s_image, &s_image_room, (size_t)bytes, 1))
                continue;
            memcpy(s_image, src, (size_t)bytes);
            s_image_bytes = (size_t)bytes;
        }
        if (!s_live)
            fprintf(stderr, "  [NV2A-D3D9] video overlay on (PVIDEO): %ux%u, colour key %s, converted by the %s\n",
                    iw, ih, format & NV_PVIDEO_FORMAT_DISPLAY ? "on" : "off", s_on_card ? "card" : "CPU");
        memcpy(s_regs, regs, sizeof s_regs);
        s_bank = bank;
        s_live = 1;
        nv2a_hook_pvideo_consume(bank);
    }
    return s_live;
}

/* How many of n output pixels, stepping `step` (12.20) from `start`, lie in an
 * image of `size`. */
static uint32_t covered(uint64_t start, uint32_t step, uint32_t size, uint32_t n)
{
    uint64_t end = (uint64_t)size << 20;
    if (start >= end)
        return 0;
    if (step && (end - start + step - 1) / step < n)
        return (uint32_t)((end - start + step - 1) / step);
    return n;
}

static LONG scaled(LONG from, LONG to, uint32_t v, uint32_t size)
{
    return from + (LONG)(((uint64_t)(to - from) * v + size / 2) / size);
}

static int stretch(IDirect3DDevice9 *dev, const RECT *from, IDirect3DSurface9 *to, const RECT *dst)
{
    return SUCCEEDED(IDirect3DDevice9_StretchRect(dev, s_surf, from, to, dst, D3DTEXF_LINEAR))
        || SUCCEEDED(IDirect3DDevice9_StretchRect(dev, s_surf, from, to, dst, D3DTEXF_NONE));
}

int nv2a_d3d9_overlay_draw(IDirect3DDevice9 *dev, IDirect3DSurface9 *to, const RECT *at,
                           uint32_t w, uint32_t h, Nv2aD3d9FrameReader frame, void *ctx)
{
    uint32_t regs[0x1000 / 4];
    const uint32_t ds = PV(s_regs, NV_PVIDEO_DS_DX, s_bank), dt = PV(s_regs, NV_PVIDEO_DT_DY, s_bank);
    const uint32_t in = PV(s_regs, NV_PVIDEO_POINT_IN, s_bank), size = PV(s_regs, NV_PVIDEO_SIZE_IN, s_bank);
    const uint32_t iw = size & 0x7ff, ih = (size >> 16) & 0x7ff;
    const uint64_t s0 = (uint64_t)(in & 0x7fff) << 16, t0 = (uint64_t)(in >> 17) << 17;
    uint32_t ox = PV(s_regs, NV_PVIDEO_POINT_OUT, s_bank) & 0xfff;
    uint32_t oy = (PV(s_regs, NV_PVIDEO_POINT_OUT, s_bank) >> 16) & 0xfff;
    uint32_t ow = PV(s_regs, NV_PVIDEO_SIZE_OUT, s_bank) & 0xfff;
    uint32_t oh = (PV(s_regs, NV_PVIDEO_SIZE_OUT, s_bank) >> 16) & 0xfff;
    const int keyed = (PV(s_regs, NV_PVIDEO_FORMAT, s_bank) & NV_PVIDEO_FORMAT_DISPLAY) != 0;
    RECT from, dst;

    if (!s_live || !w || !h || ox >= w || oy >= h)
        return 0;
    ow = covered(s0, ds, iw, min(ow, w - ox));
    oh = covered(t0, dt, ih, min(oh, h - oy));
    if (!ow || !oh)
        return 0;

    if (s_on_card) {
        /* whole pairs of pixels, as a YUY2 rectangle must be */
        from.left = (LONG)(s0 >> 20) & ~1;
        from.top = (LONG)(t0 >> 20);
        from.right = (LONG)min((((s0 + (uint64_t)ow * ds + 0xFFFFF) >> 20) + 1) & ~1ull, iw);
        from.bottom = (LONG)min((t0 + (uint64_t)oh * dt + 0xFFFFF) >> 20, ih);
        if (from.right <= from.left)
            from.right = from.left + 2;
        if (from.bottom <= from.top)
            from.bottom = from.top + 1;
    } else {
        /* The output pixels alone, or the whole frame when a key decides. */
        const uint32_t bw = keyed ? w : ow, bh = keyed ? h : oh;
        if (!s_image || !room((void **)&s_rgb, &s_rgb_room, (size_t)bw * bh, 4))
            return 0;
        memcpy(regs, s_regs, sizeof regs);
        if (!keyed)
            PV(regs, NV_PVIDEO_POINT_OUT, s_bank) = 0;
        else if (!frame || !frame(ctx, w, h, s_rgb))
            return 0;
        if (!pvideo_scanout(regs, s_image, s_image_bytes, s_rgb, bw, bh, s_bank)
            || !to_card(dev, D3DFMT_X8R8G8B8, bw, bh, s_rgb, (size_t)bw * 4, (size_t)bw * 4))
            return 0;
        SetRect(&from, 0, 0, (int)bw, (int)bh);
        if (keyed) {
            ox = oy = 0;
            ow = w;
            oh = h;
        }
    }
    dst.left = scaled(at->left, at->right, ox, w);
    dst.right = scaled(at->left, at->right, ox + ow, w);
    dst.top = scaled(at->top, at->bottom, oy, h);
    dst.bottom = scaled(at->top, at->bottom, oy + oh, h);
    if (dst.right <= dst.left || dst.bottom <= dst.top)
        return 0;
    if (stretch(dev, &from, to, &dst))
        return 1;
    if (s_on_card) {                    /* from the next bank on the CPU does it */
        fprintf(stderr, "  [NV2A-D3D9] video overlay: the card refused the YUY2 copy, the CPU converts\n");
        s_yuy2 = 0;
    }
    return 0;
}
#endif
