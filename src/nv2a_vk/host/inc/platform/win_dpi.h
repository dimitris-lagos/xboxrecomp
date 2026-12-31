/*
 * Windows display scaling. A program that does not say it handles it is told the
 * screen is smaller than it is, and Windows stretches what it draws: at 200% a 4K
 * screen is 1920x1080 to it, blurred whatever it draws at.
 *
 * Looked up at run time: Windows 10 before 1703 has not all of them.
 */
#ifndef XR_WIN_DPI_H
#define XR_WIN_DPI_H
#if defined(_WIN32)
#include <windows.h>

#define XR_WM_DPICHANGED 0x02E0         /* the header has it for Windows 8.1 up */

static inline FARPROC xr_dpi_find(const char *name)
{
    return GetProcAddress(GetModuleHandleA("user32.dll"), name);
}

/* Sizes in real pixels, on each screen, for the whole process. Before a window is
 * made; again does nothing, nor does it change what a manifest or the file's
 * compatibility settings say. */
static inline void xr_dpi_aware(void)
{
    typedef BOOL (WINAPI *Set)(HANDLE);
    Set set = (Set)(void *)xr_dpi_find("SetProcessDpiAwarenessContext");

    if (set)
        set((HANDLE)(LONG_PTR)-4);      /* PER_MONITOR_AWARE_V2 */
    else
        SetProcessDPIAware();
}

/* The main screen's, 96 for 100%. */
static inline UINT xr_dpi_screen(void)
{
    typedef UINT (WINAPI *Get)(void);
    Get get = (Get)(void *)xr_dpi_find("GetDpiForSystem");
    UINT dpi = get ? get() : 96;

    return dpi ? dpi : 96;
}

/* Of the screen the window is on, from any thread. */
static inline UINT xr_dpi_window(HWND w)
{
    typedef UINT (WINAPI *Get)(HWND);
    Get get = (Get)(void *)xr_dpi_find("GetDpiForWindow");
    UINT dpi = get ? get(w) : 96;

    return dpi ? dpi : 96;
}

/* AdjustWindowRect for a screen of that scaling. */
static inline void xr_dpi_adjust(RECT *r, DWORD style, UINT dpi)
{
    typedef BOOL (WINAPI *Adjust)(RECT *, DWORD, BOOL, DWORD, UINT);
    Adjust adjust = (Adjust)(void *)xr_dpi_find("AdjustWindowRectExForDpi");

    if (!adjust || !adjust(r, style, FALSE, 0, dpi))
        AdjustWindowRect(r, style, FALSE);
}
#endif
#endif
