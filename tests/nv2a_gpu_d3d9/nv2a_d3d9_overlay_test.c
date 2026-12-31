/* The NV2A's video overlay in the D3D9 back end (nv2a_d3d9_overlay.c), drawn
 * into a render target twice the guest's size and read back. The registers and
 * the memory of the title are this file's. Exit 77: no D3D9 device. */
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_d3d9_overlay.h"
#include "nv2a/nv2a_regs.h"

#define W 64u                           /* the guest's frame */
#define H 48u
#define FRAME 0xFF204060u               /* what lies below the overlay */
#define KEY   0xFF00FF00u

static uint32_t regs[0x1000 / 4];
static uint8_t mem[0x10000];
static unsigned consumed;
uint32_t g_xbox_contig_size = sizeof mem;
uintptr_t xbox_GuestHostAddress(uint32_t va) { return (uintptr_t)mem + (va - 0x80000000u); }
bool nv2a_hook_pvideo_snapshot(uint32_t out[0x1000 / 4]) { memcpy(out, regs, sizeof regs); return true; }
void nv2a_hook_pvideo_consume(unsigned bank)
{
    consumed |= 1u << bank;
    regs[NV_PVIDEO_BUFFER / 4] &= ~(1u << (bank * 4));
}

static IDirect3DDevice9 *dev;
static IDirect3DSurface9 *rt, *sys;
static uint32_t shot[2 * H][2 * W];
static int failures;
#define CHECK(c) do { if (!(c)) { failures++; printf("FAIL %s line %d: %s\n", name, __LINE__, #c); } } while (0)

static int near_to(uint32_t a, uint32_t b)
{
    int i;
    for (i = 0; i < 24; i += 8)
        if (abs((int)(a >> i & 255) - (int)(b >> i & 255)) > 12)
            return 0;
    return 1;
}
/* The screen where the guest's pixel (x, y) is. */
static uint32_t at(uint32_t x, uint32_t y) { return shot[2 * y + 1][2 * x + 1]; }

#define WHITE 0xFFFFFFFFu
#define BLUE  0xFF0000FFu
#define BLACK 0xFF000000u

/* A 32x24 image: left half white, right half blue, the lower half black. */
static void submit(unsigned bank, uint32_t offset, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    static const uint8_t white[4] = { 235, 128, 235, 128 }, blue[4] = { 41, 240, 41, 110 },
                         black[4] = { 16, 128, 16, 128 };
    uint32_t r, c;
    for (r = 0; r < 24; r++)
        for (c = 0; c < 16; c++)
            memcpy(mem + offset + r * 80 + c * 4, r >= 12 ? black : c < 8 ? white : blue, 4);
#define R(reg) regs[((reg) + bank * 4) / 4]
    R(NV_PVIDEO_BASE) = 0;
    R(NV_PVIDEO_OFFSET) = offset;
    R(NV_PVIDEO_LIMIT) = 0xFFFFFFFFu;
    R(NV_PVIDEO_FORMAT) = (1u << 16) | 80;
    R(NV_PVIDEO_SIZE_IN) = (24u << 16) | 32u;
    R(NV_PVIDEO_POINT_IN) = 0;
    R(NV_PVIDEO_POINT_OUT) = (y << 16) | x;
    R(NV_PVIDEO_SIZE_OUT) = (h << 16) | w;
    R(NV_PVIDEO_DS_DX) = (32u << 20) / w;
    R(NV_PVIDEO_DT_DY) = (24u << 20) / h;
#undef R
    regs[NV_PVIDEO_BUFFER / 4] |= 1u << (bank * 4);
}

static int read_frame(void *ctx, uint32_t w, uint32_t h, uint32_t *argb)
{
    uint32_t i;
    (void)ctx;
    for (i = 0; i < w * h; i++)
        argb[i] = i % w < 32 ? KEY : FRAME;
    return 1;
}

/* One flip. Returns what update said. */
static int flip(void)
{
    const RECT all = { 0, 0, 2 * W, 2 * H };
    D3DLOCKED_RECT lk;
    uint32_t y;
    int live;
    IDirect3DDevice9_ColorFill(dev, rt, NULL, FRAME);
    live = nv2a_d3d9_overlay_update(dev);
    if (live)
        nv2a_d3d9_overlay_draw(dev, rt, &all, W, H, read_frame, NULL);
    IDirect3DDevice9_GetRenderTargetData(dev, rt, sys);
    if (FAILED(IDirect3DSurface9_LockRect(sys, &lk, NULL, D3DLOCK_READONLY)))
        exit(2);
    for (y = 0; y < 2 * H; y++)
        memcpy(shot[y], (uint8_t *)lk.pBits + y * lk.Pitch, sizeof shot[y]);
    IDirect3DSurface9_UnlockRect(sys);
    return live;
}

static void fresh(void)
{
    nv2a_d3d9_overlay_release();
    memset(regs, 0, sizeof regs);
    consumed = 0;
}

int main(void)
{
    IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
    D3DPRESENT_PARAMETERS pp;
    const char *name;
    HWND wnd = CreateWindowA("STATIC", "overlay", WS_POPUP, 0, 0, 64, 64, NULL, NULL, NULL, NULL);

    memset(&pp, 0, sizeof pp);
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferWidth = pp.BackBufferHeight = 64;
    if (!d3d || FAILED(IDirect3D9_CreateDevice(d3d, 0, D3DDEVTYPE_HAL, wnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING,
                                               &pp, &dev))) {
        printf("skip: no D3D9 HAL device\n");
        return 77;
    }
    if (FAILED(IDirect3DDevice9_CreateRenderTarget(dev, 2 * W, 2 * H, D3DFMT_X8R8G8B8, D3DMULTISAMPLE_NONE, 0,
                                                   FALSE, &rt, NULL))
        || FAILED(IDirect3DDevice9_CreateOffscreenPlainSurface(dev, 2 * W, 2 * H, D3DFMT_X8R8G8B8,
                                                               D3DPOOL_SYSTEMMEM, &sys, NULL)))
        return 2;

    name = "a full-screen movie";
    fresh();
    submit(0, 0x100, 0, 0, W, H);
    CHECK(flip() == 1 && consumed == 1);
    CHECK(near_to(at(8, 8), WHITE) && near_to(at(56, 8), BLUE) && near_to(at(30, 40), BLACK));
    CHECK(near_to(at(0, 0), WHITE) && near_to(at(63, 0), BLUE));

    name = "no new bank: the last picture stays";
    CHECK(flip() == 1 && near_to(at(8, 8), WHITE) && near_to(at(56, 8), BLUE));

    name = "the other bank takes over";
    submit(1, 0x4000, 32, 0, 32, 24);
    CHECK(flip() == 1 && consumed == 3);
    CHECK(near_to(at(40, 6), WHITE) && near_to(at(60, 6), BLUE) && near_to(at(40, 20), BLACK));
    CHECK(near_to(at(8, 8), FRAME) && near_to(at(40, 40), FRAME));

    name = "stop";
    regs[NV_PVIDEO_STOP / 4] = 1;
    CHECK(flip() == 0 && near_to(at(40, 6), FRAME));

    name = "a picture that ends before its rectangle";
    fresh();
    submit(0, 0x100, 0, 0, W, H);
    regs[NV_PVIDEO_DS_DX / 4] = 1u << 20;           /* 1:1: 32 of the 64 pixels */
    CHECK(flip() == 1 && near_to(at(24, 8), BLUE) && near_to(at(40, 8), FRAME));

    name = "colour key";
    fresh();
    submit(0, 0x100, 0, 0, W, H);
    regs[NV_PVIDEO_FORMAT / 4] |= NV_PVIDEO_FORMAT_DISPLAY;
    regs[NV_PVIDEO_COLOR_KEY / 4] = KEY & 0xFFFFFFu;
    CHECK(flip() == 1 && near_to(at(8, 8), WHITE) && near_to(at(56, 8), FRAME));

    name = "a bank outside memory is left alone";
    fresh();
    submit(0, 0x100, 0, 0, W, H);
    regs[NV_PVIDEO_OFFSET / 4] = sizeof mem - 0x100;
    CHECK(flip() == 0 && consumed == 0 && near_to(at(8, 8), FRAME));

    name = "released before a Reset";
    fresh();
    submit(0, 0x100, 0, 0, W, H);
    flip();
    nv2a_d3d9_overlay_release();
    IDirect3DSurface9_Release(rt);
    CHECK(SUCCEEDED(IDirect3DDevice9_Reset(dev, &pp)));

    printf("%d failed\n", failures);
    return failures != 0;
}
