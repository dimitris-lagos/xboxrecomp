/* The window while shaders are compiled (nv2a_vk_progress.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_vk_progress.h"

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
        HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        HGDIOBJ old = SelectObject(dc, font);
        char text[256];
        RECT all, r;

        GetClientRect(w, &all);
        FillRect(dc, &all, GetSysColorBrush(COLOR_WINDOW));
        SetBkMode(dc, TRANSPARENT);
        snprintf(text, sizeof text, "Compiling shaders for %s: %ld of %ld\n"
                 "Only needed once, and again after a driver update.",
                 s.card, (long)s.done, (long)s.count);
        SetRect(&r, 20, 16, all.right - 20, all.bottom - 44);
        DrawTextA(dc, text, -1, &r, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
        SetRect(&r, 20, all.bottom - 36, all.right - 20, all.bottom - 18);
        FillRect(dc, &r, GetSysColorBrush(COLOR_BTNFACE));
        r.right = r.left + MulDiv(r.right - r.left, s.done, s.count ? s.count : 1);
        FillRect(dc, &r, GetSysColorBrush(COLOR_HIGHLIGHT));
        SelectObject(dc, old);
        EndPaint(w, &ps);
        return 0;
    }
    return DefWindowProcA(w, msg, wp, lp);
}

static HWND open_window(void)
{
    WNDCLASSA wc;
    RECT work, r = { 0, 0, 460, 110 };
    HWND w;

    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
    wc.hIcon = LoadIconA(wc.hInstance, MAKEINTRESOURCEA(1));
    wc.lpszClassName = "Nv2aVkProgress";
    RegisterClassA(&wc);
    if (!SystemParametersInfoA(SPI_GETWORKAREA, 0, &work, 0))
        SetRect(&work, 0, 0, 1280, 720);
    AdjustWindowRect(&r, WS_CAPTION | WS_SYSMENU, FALSE);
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
