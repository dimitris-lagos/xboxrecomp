/* The window while shaders are compiled (nv2a_vk_progress.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_vk_progress.h"
#include "platform/win_dpi.h"

#if defined(_WIN32)
#define AFTER_MS 400u                   /* from a file they are there sooner */

static struct {
    LONG done, count;
    const char *card;
    int closed;
} s;

static LRESULT CALLBACK proc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_CLOSE) {
        s.closed = 1;
        return 0;
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(w, &ps);
        const int dpi = (int)xr_dpi_window(w);
        LOGFONTA face;
        HFONT font;
        HGDIOBJ old;
        char text[256];
        RECT all, r;

        GetObjectA(GetStockObject(DEFAULT_GUI_FONT), sizeof face, &face);
        face.lfHeight = MulDiv(-11, dpi, 96);
        font = CreateFontIndirectA(&face);
        old = SelectObject(dc, font);
        GetClientRect(w, &all);
        FillRect(dc, &all, GetSysColorBrush(COLOR_WINDOW));
        SetBkMode(dc, TRANSPARENT);
        snprintf(text, sizeof text, "Compiling shaders for %s: %ld of %ld\n"
                 "Only needed once, and again after a driver update.",
                 s.card, (long)s.done, (long)s.count);
#define AT(n) MulDiv(n, dpi, 96)
        SetRect(&r, AT(20), AT(16), all.right - AT(20), all.bottom - AT(44));
        DrawTextA(dc, text, -1, &r, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
        SetRect(&r, AT(20), all.bottom - AT(36), all.right - AT(20), all.bottom - AT(18));
#undef AT
        FillRect(dc, &r, GetSysColorBrush(COLOR_BTNFACE));
        r.right = r.left + MulDiv(r.right - r.left, s.done, s.count ? s.count : 1);
        FillRect(dc, &r, GetSysColorBrush(COLOR_HIGHLIGHT));
        SelectObject(dc, old);
        DeleteObject(font);
        EndPaint(w, &ps);
        return 0;
    }
    if (msg == XR_WM_DPICHANGED) {
        const RECT *to = (const RECT *)lp;

        SetWindowPos(w, NULL, to->left, to->top, to->right - to->left, to->bottom - to->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    return DefWindowProcA(w, msg, wp, lp);
}

static HWND open_window(void)
{
    WNDCLASSA wc;
    RECT work, r;
    HWND w;
    UINT dpi;

    xr_dpi_aware();
    dpi = xr_dpi_screen();
    SetRect(&r, 0, 0, MulDiv(460, (int)dpi, 96), MulDiv(110, (int)dpi, 96));
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
    wc.hIcon = LoadIconA(wc.hInstance, MAKEINTRESOURCEA(1));
    wc.lpszClassName = "Nv2aVkProgress";
    RegisterClassA(&wc);
    if (!SystemParametersInfoA(SPI_GETWORKAREA, 0, &work, 0))
        SetRect(&work, 0, 0, 1280, 720);
    xr_dpi_adjust(&r, WS_CAPTION | WS_SYSMENU, dpi);
    w = CreateWindowExA(0, wc.lpszClassName, "Preparing the game", WS_CAPTION | WS_SYSMENU,
                        (work.left + work.right - (r.right - r.left)) / 2,
                        (work.top + work.bottom - (r.bottom - r.top)) / 2,
                        r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    if (w)
        ShowWindow(w, SW_SHOWNOACTIVATE);
    return w;
}

int nv2a_vk_progress(const volatile LONG *done, LONG count, const char *card)
{
    int windowed = getenv("RECOMP_FB_WINDOW") != NULL;
    ULONGLONG from = GetTickCount64();
    HWND w = NULL;
    MSG msg;

    memset(&s, 0, sizeof s);
    s.count = count;
    s.card = card;
    while (*done < count && !s.closed) {
        if (windowed && !w && GetTickCount64() - from >= AFTER_MS) {
            w = open_window();
            windowed = w != NULL;
        }
        if (w && s.done != *done) {
            s.done = *done;
            InvalidateRect(w, NULL, FALSE);
        }
        while (w && PeekMessageA(&msg, w, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        Sleep(10);
    }
    if (w)
        DestroyWindow(w);
    return !s.closed;
}
#else
int nv2a_vk_progress(const volatile LONG *done, LONG count, const char *card)
{
    (void)card;
    while (*done < count)
        Sleep(10);
    return 1;
}
#endif
