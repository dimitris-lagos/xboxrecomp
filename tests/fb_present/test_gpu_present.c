/* gpu_present.c with the settings menu over the frame: what the window's back
 * buffer holds when it is presented. 77, skipped, without a D3D11 device. */
#if defined(_WIN32)
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static HRESULT seen(IDXGISwapChain *chain);
#undef IDXGISwapChain_Present
#define IDXGISwapChain_Present(chain, interval, flags) ((void)(interval), seen(chain))
#include "../../src/video/gpu_present.c"
#include "test_menu.h"

#define FRAME_W 64
#define FRAME_H 48
#define WIN_W 96                        /* bars of 16 left and right */
#define WIN_H 48
#define UNDER 0xFF204060u

static uint32_t s_px[WIN_W * WIN_H];

static HRESULT seen(IDXGISwapChain *chain)
{
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE m;
    ID3D11Texture2D *back = NULL, *copy = NULL;
    int y;

    memset(s_px, 0, sizeof s_px);
    if (FAILED(IDXGISwapChain_GetBuffer(chain, 0, &IID_ID3D11Texture2D, (void **)&back)))
        return E_FAIL;
    ID3D11Texture2D_GetDesc(back, &td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    if (td.Width == WIN_W && td.Height == WIN_H
        && SUCCEEDED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &copy))) {
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)copy, (ID3D11Resource *)back);
        if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)copy, 0, D3D11_MAP_READ, 0, &m))) {
            for (y = 0; y < WIN_H; y++)
                memcpy(s_px + y * WIN_W, (uint8_t *)m.pData + (size_t)y * m.RowPitch, WIN_W * 4);
            ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)copy, 0);
        }
        ID3D11Texture2D_Release(copy);
    }
    ID3D11Texture2D_Release(back);
    return S_OK;
}

/* The bars count as black, so the menu's part over one is checked too. */
static int wrong(uint32_t right)
{
    static uint32_t frame[WIN_W * WIN_H], bars[WIN_W * WIN_H];
    int i;

    for (i = 0; i < WIN_W * WIN_H; i++) {
        const int bar = i % WIN_W < 16 || i % WIN_W >= 80;
        const int x = i % WIN_W - TEST_MENU_X, y = i / WIN_W - TEST_MENU_Y;
        const int menu = right && x >= 0 && y >= 0 && x < TEST_MENU_W && y < TEST_MENU_H_;
        frame[i] = bar ? UNDER : s_px[i];
        bars[i] = bar ? s_px[i] : 0;
        if (bar && menu)                /* both pictures have the menu */
            frame[i] = x < TEST_MENU_W / 2 ? 0xFF902030u : UNDER;
        if (!bar && menu)
            bars[i] = x < TEST_MENU_W / 2 ? 0xFF800000u : right & 0xFFFFFFu;
    }
    if (right)
        return test_menu_wrong(frame, WIN_W, WIN_H, UNDER, right, 1)
             + test_menu_wrong(bars, WIN_W, WIN_H, 0, right, 1);
    for (i = 0; i < WIN_W * WIN_H; i++)
        if ((s_px[i] ^ (i % WIN_W < 16 || i % WIN_W >= 80 ? 0u : UNDER)) & 0xFFFFFFu)
            return 1;
    return 0;
}

int main(void)
{
    static uint32_t frame[FRAME_W * FRAME_H];
    HWND w = CreateWindowExA(0, "STATIC", "gpu-present", WS_POPUP, 0, 0, WIN_W, WIN_H, NULL, NULL,
                             GetModuleHandleA(NULL), NULL);
    int i, bad = 0;

    for (i = 0; i < FRAME_W * FRAME_H; i++)
        frame[i] = UNDER;
    if (!gpu_present_init(w, FRAME_W, FRAME_H)) {
        printf("skip: no D3D11 device\n");
        return 77;
    }
    for (i = 0; i < 4; i++) {           /* none, a picture, another one, none again */
        const uint32_t right = i == 1 ? 0xFF102030u : i == 2 ? 0x40004000u : 0;
        int n;
        g_test_menu_on = right != 0;
        if (right)
            test_menu_paint(right);
        gpu_present_frame(frame);
        n = wrong(right);
        printf("frame %d, menu %s: %s, asked for %dx%d\n", i, right ? "on" : "off", n ? "WRONG" : "ok",
               g_test_menu_client_w, g_test_menu_client_h);
        bad += n != 0 || g_test_menu_client_w != WIN_W || g_test_menu_client_h != WIN_H;
    }
    gpu_present_shutdown();
    DestroyWindow(w);
    return bad != 0;
}
#else
int main(void) { return 77; }
#endif
