/**
 * Show the guest framebuffer in a window.
 *
 * The title renders into its own framebuffer in guest RAM and tells the kernel
 * where it is through AvSetDisplayMode; on hardware the CRTC scans that memory
 * out. Nothing here scans anything out, so however much of the GPU is
 * implemented, none of it is observable. This is the other half: a window that
 * reads that memory and puts it on screen.
 *
 * Deliberately plain GDI rather than the D3D8 layer. The point is to display
 * whatever the guest actually wrote, so the fewer stages between guest memory
 * and the screen the better -- and it must keep working while the D3D8 layer
 * is busy with something else, such as the FMV player's own window.
 * RECOMP_D3D_PRESENT=1 shows the same frames through a D3D11 swap chain of
 * the window's own instead (gpu_present.c): scaled on the GPU, vsync-paced.
 *
 * The window opens at RECOMP_WINDOW_SCALE times the frame (default 2, made
 * smaller until it fits the desktop) and can be resized; the frame is
 * letterboxed to its 4:3 shape. F11 or Alt+Enter toggles borderless
 * fullscreen, RECOMP_FULLSCREEN=1 starts in it. Closing the window ends the
 * process, as the SDL window does.
 *
 * Off unless RECOMP_FB_WINDOW is set.
 */
#include <stdint.h>

#if defined(_WIN32)
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
/* Which keys are down, for the pad stand-in in src/input: this window
 * records them in the shared key table (src/input/keyboard.c).
 *
 * GetAsyncKeyState looked like the cheaper way to ask and does not work
 * here: it reads a state Wine keeps for the X server, and a guest process
 * drawing through GDI never sees it change. The window that has the focus
 * is the thing that receives the keys, so that is what has to remember
 * them. */
#include "keyboard.h"   /* src/input */
#include "gpu_present.h"
#include "nv2a_d3d11.h"     /* the GPU back end presents into this window */
#include "nv2a_d3d9.h"      /* same for the D3D9 fixed-function path */
#include "nv2a_gl.h"        /* and the OpenGL back end */
#include "../nv2a_vk/host/nv2a_vk_host.h"
#include "../kernel/cache_keep.h"
#include "recomp_exit_hook.h"   /* src/platform */
#include "recomp_snapshot_hook.h"   /* src/platform: F12 */
#include <stdbool.h>
#include "pvideo_scanout.h"
#include "../nv2a/nv2a_mmio_hook.h"
#include "../platform/host_thread_name.h"
#include "../platform/recomp_log.h"    /* recomp_log_on: who reads the frame statistics */
#include "../platform/recomp_settings.h"
#include "settings_menu.h"

/* The contiguous window's size (kernel.h): 64 MB, 128 MB with a devkit's RAM. */
extern uint32_t g_xbox_contig_size;

extern ptrdiff_t xbox_GetMemoryOffset(void);

static volatile LONG s_fb_running;
static uint32_t      s_fb_va, s_fb_pitch, s_fb_width = 640, s_fb_height = 480;
static uint32_t     *s_rgb;           /* converted 32-bit copy for GDI */

/* A finished frame, taken at the flip and shown until the next one.
 *
 * The window used to convert straight out of guest memory every 16 ms. Even
 * pointed at the buffer the title had just finished, that races the executor
 * drawing the next frame into the other one and, whenever the two swap, puts
 * a half-drawn image on the screen -- which is the flicker. Copying the
 * finished frame once per flip means the window never reads memory the
 * rasteriser is writing, so what it shows cannot be half of anything.
 *
 * The lock also protects the window's copy: two flips can otherwise reuse
 * the buffer the window is still reading. */
static uint32_t     *s_present[2];
static LONG          s_present_idx = -1;   /* -1 until the first flip */
static SRWLOCK       s_present_lock = SRWLOCK_INIT;

/* The last PVIDEO frame shown. A frame stays on screen until the next one or
 * STOP, but once its bank is consumed the title may reuse the memory, so the
 * pixels are kept here rather than read again. */
static uint8_t      *s_pvideo_source;
static size_t        s_pvideo_bytes;
static unsigned      s_pvideo_bank;
static uint32_t      s_pvideo_regs[0x1000 / 4];

/* Draw the video overlay over s_rgb: a newly submitted bank if there is one
 * (copied, drawn, then handed back to the title), else the last frame. */
static void fb_overlay(void)
{
    uint32_t regs[0x1000 / 4];
    unsigned bank;
    bool presented = false;

    if (!s_rgb || !nv2a_hook_pvideo_snapshot(regs)) return;
    if ((regs[NV_PVIDEO_STOP / 4] & 1u) ||
        (s_pvideo_source &&
         regs[(NV_PVIDEO_SIZE_IN + s_pvideo_bank * 4) / 4] == UINT32_MAX)) {
        free(s_pvideo_source);
        s_pvideo_source = NULL;
        if (regs[NV_PVIDEO_STOP / 4] & 1u) return;
    }
    for (bank = 0; bank < 2; ++bank) {
        uint64_t physical = (uint64_t)regs[(NV_PVIDEO_BASE + bank * 4) / 4] +
                            regs[(NV_PVIDEO_OFFSET + bank * 4) / 4];
        unsigned pitch = regs[(NV_PVIDEO_FORMAT + bank * 4) / 4] & NV_PVIDEO_FORMAT_PITCH;
        unsigned height = (regs[(NV_PVIDEO_SIZE_IN + bank * 4) / 4] >> 16) & 0x7ff;
        uint64_t bytes = (uint64_t)pitch * height;
        uintptr_t va;
        MEMORY_BASIC_INFORMATION mapping;
        uint8_t *snapshot;

        if (!(regs[NV_PVIDEO_BUFFER / 4] & (1u << (bank * 4u)))) continue;
        if (!bytes || physical + bytes > g_xbox_contig_size) continue;
        va = (uintptr_t)(0x80000000u + (uint32_t)physical) +
             (uintptr_t)xbox_GetMemoryOffset();
        if (!VirtualQuery((const void *)va, &mapping, sizeof(mapping)) ||
            mapping.State != MEM_COMMIT ||
            (mapping.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
            bytes > mapping.RegionSize - (size_t)(va - (uintptr_t)mapping.BaseAddress))
            continue;
        snapshot = (uint8_t *)malloc((size_t)bytes);
        if (!snapshot) continue;
        memcpy(snapshot, (const void *)va, (size_t)bytes);
        if (!pvideo_scanout(regs, snapshot, (size_t)bytes, s_rgb,
                            s_fb_width, s_fb_height, bank)) {
            free(snapshot);
            continue;
        }
        free(s_pvideo_source);
        s_pvideo_source = snapshot;
        s_pvideo_bytes = (size_t)bytes;
        s_pvideo_bank = bank;
        memcpy(s_pvideo_regs, regs, sizeof(s_pvideo_regs));
        presented = true;
        nv2a_hook_pvideo_consume(bank);
    }
    if (!presented && s_pvideo_source)
        pvideo_scanout(s_pvideo_regs, s_pvideo_source, s_pvideo_bytes, s_rgb,
                       s_fb_width, s_fb_height, s_pvideo_bank);
}

void xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch)
{
    /* RECOMP_FB_VA pins the window to one guest address instead of following
     * whichever surface is being drawn into. A black window cannot distinguish
     * "the read path is broken" from "the title rendered black", and pointing
     * it at memory known to have content settles that. */
    const char *pin = getenv("RECOMP_FB_VA");

    s_fb_va = pin ? (uint32_t)strtoul(pin, NULL, 0) : fb_va;
    if (pitch)
        s_fb_pitch = pitch;
}

/* Vertical anti-aliasing factor of the surface being shown: 2 for 2x2, where
 * the surface has twice the rows as well as twice the columns, and 1 for
 * everything else (2x1 included). Only the pushbuffer executor knows it. */
static uint32_t s_fb_aa_sy = 1;

void xbox_FramebufferWindowSetAA(uint32_t sy)
{
    s_fb_aa_sy = sy ? sy : 1;
}

/* Called by the pushbuffer executor when the title flips. */
void xbox_FramebufferWindowPresent(uint32_t fb_va, uint32_t pitch)
{
    const uint8_t *src;
    LONG next;
    uint32_t bpp, x, y;

    if (!s_fb_running || !fb_va || !pitch)
        return;
    if (getenv("RECOMP_FB_VA"))
        return;                       /* pinned: leave the old path alone */
    AcquireSRWLockExclusive(&s_present_lock);
    next = (s_present_idx == 0) ? 1 : 0;
    if (!s_present[next]) {
        s_present[next] = (uint32_t *)calloc((size_t)s_fb_width * s_fb_height,
                                             4);
        if (!s_present[next]) {
            ReleaseSRWLockExclusive(&s_present_lock);
            fprintf(stderr, "  [FBWIN] cannot allocate a presentation frame\n");
            return;
        }
    }
    bpp = pitch / s_fb_width;
    src = (const uint8_t *)((uintptr_t)fb_va + xbox_GetMemoryOffset());
    for (y = 0; y < s_fb_height; y++) {
        const uint8_t *row = src + (size_t)y * pitch * (bpp == 8 ? s_fb_aa_sy : 1);
        uint32_t *dst = s_present[next] + (size_t)y * s_fb_width;

        if (bpp == 4) {
            memcpy(dst, row, (size_t)s_fb_width * 4);
        } else if (bpp == 8) {
            /* 2x-wide anti-aliased 32-bit surface: every other pixel, as in
             * fb_convert. */
            const uint32_t *p = (const uint32_t *)row;
            for (x = 0; x < s_fb_width; x++)
                dst[x] = p[x * 2];
        } else if (bpp == 2) {
            const uint16_t *p = (const uint16_t *)row;
            for (x = 0; x < s_fb_width; x++) {
                uint16_t v = p[x];
                uint32_t r = (uint32_t)((v >> 11) & 0x1F) * 255u / 31u;
                uint32_t g = (uint32_t)((v >>  5) & 0x3F) * 255u / 63u;
                uint32_t b = (uint32_t)( v        & 0x1F) * 255u / 31u;
                dst[x] = (r << 16) | (g << 8) | b;
            }
        } else {
            memset(dst, 0, (size_t)s_fb_width * 4);
        }
    }
    s_present_idx = next;
    ReleaseSRWLockExclusive(&s_present_lock);
}

static int fb_copy_presented_frame(uint32_t *dst)
{
    int copied = 0;

    AcquireSRWLockShared(&s_present_lock);
    if (s_present_idx >= 0) {
        memcpy(dst, s_present[s_present_idx],
               (size_t)s_fb_width * s_fb_height * 4);
        copied = 1;
    }
    ReleaseSRWLockShared(&s_present_lock);
    return copied;
}

/* A finished frame that is not in guest memory: the GPU back end
 * (nv2a_d3d11.c) renders into its own targets and hands the frame over here
 * at the flip, width x height 0xAARRGGBB. Same double buffer as the guest
 * path above, cropped or padded with black to the window's frame size. */
void xbox_FramebufferWindowPresentPixels(const uint32_t *argb, uint32_t width,
                                         uint32_t height)
{
    LONG next;
    uint32_t y, x, w, sx, sy;

    if (!s_fb_running || !argb || !width || !height)
        return;
    if (getenv("RECOMP_FB_VA"))
        return;                       /* pinned: leave the old path alone */
    next = (s_present_idx == 0) ? 1 : 0;
    if (!s_present[next]) {
        s_present[next] = (uint32_t *)calloc((size_t)s_fb_width * s_fb_height, 4);
        if (!s_present[next])
            return;
    }
    /* A frame twice the window's width (or height) is a 2x-wide surface the
     * flip did not recognise as anti-aliased: every other pixel, as the
     * guest-memory path does from the pitch. */
    sx = width >= 2 * s_fb_width ? 2 : 1;
    sy = height >= 2 * s_fb_height ? 2 : 1;
    for (y = 0; y < s_fb_height; y++) {
        uint32_t *dst = s_present[next] + (size_t)y * s_fb_width;
        const uint32_t *src = argb + (size_t)y * sy * width;
        w = y * sy < height ? (width / sx < s_fb_width ? width / sx : s_fb_width) : 0;
        if (sx == 1) {
            if (w)
                memcpy(dst, src, (size_t)w * 4);
        } else {
            for (x = 0; x < w; x++)
                dst[x] = src[x * 2];
        }
        if (w < s_fb_width)
            memset(dst + w, 0, (size_t)(s_fb_width - w) * 4);
    }
    /* Published only once it is whole. */
    InterlockedExchange(&s_present_idx, next);
}

/* Title bar: the title's name, and with the graphics log on the frame rate
 * and the draws of a frame after it, the way ps3recomp's window shows them.
 * With the log off nothing is counted, and a build for Windows XP
 * (XBOXRECOMP_XP_TARGET) never does: its one processor has better things to
 * do. Written by the flip, read once a second by the window thread; a torn
 * read shows one stale number for a second, which nobody can tell apart from
 * a real one. */
static wchar_t       s_title[48] = L"Xbox Recomp";
static volatile LONG s_flips;
static volatile LONG s_frame_draws;

static int fb_stats_on(void)
{
#ifdef XBOXRECOMP_XP_TARGET
    return 0;
#else
    return recomp_log_on(RECOMP_LOG_GRAPHICS);
#endif
}

void xbox_FramebufferWindowSetTitle(const uint16_t *name, int max_chars)
{
    int i;
    for (i = 0; i < max_chars && i < 47 && name[i]; i++)
        s_title[i] = (wchar_t)name[i];
    if (i)
        s_title[i] = 0;
}

void xbox_FramebufferWindowFrameStats(uint32_t draws)
{
    if (!fb_stats_on())
        return;
    InterlockedIncrement(&s_flips);
    InterlockedExchange(&s_frame_draws, (LONG)draws);
}

/* Window thread, every turn of its loop. The name alone is set only when it
 * is another one: each SetWindowText makes Windows draw the caption. */
static void fb_update_title(HWND hwnd)
{
    static wchar_t shown[48];
    static DWORD t0;
    static LONG f0;
    wchar_t tb[128];

    if (fb_stats_on()) {
        DWORD now = GetTickCount();
        LONG f = s_flips;
        if (now - t0 < 1000)
            return;
        _snwprintf(tb, 127, L"%ls | FPS: %.1f | draws: %ld", s_title,
                   t0 ? (f - f0) * 1000.0 / (now - t0) : 0.0, (long)s_frame_draws);
        tb[127] = 0;
        SetWindowTextW(hwnd, tb);
        t0 = now;
        f0 = f;
        shown[0] = 0;
        return;
    }
    if (!wcscmp(shown, s_title))
        return;
    /* A copy first: the loader may be writing the name. */
    memcpy(tb, s_title, sizeof s_title);
    tb[47] = 0;
    SetWindowTextW(hwnd, tb);
    memcpy(shown, tb, sizeof shown);
}

/* Alt+Enter / F11: borderless fullscreen on the window's monitor, and back.
 * (DXGI's own Alt+Enter, exclusive mode at the frame's 640x480, is off --
 * gpu_present.c; both presenters letterbox to any size.) */
static int  s_full;
static RECT s_full_saved;               /* the window to go back to */
static void fb_toggle_fullscreen(HWND h)
{
    static LONG_PTR saved_style;
    if (!s_full) {
        MONITORINFO mi;
        mi.cbSize = sizeof mi;
        if (!GetMonitorInfoA(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi))
            return;
        GetWindowRect(h, &s_full_saved);
        saved_style = GetWindowLongPtrA(h, GWL_STYLE);
        SetWindowLongPtrA(h, GWL_STYLE, (saved_style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        s_full = 1;
    } else {
        SetWindowLongPtrA(h, GWL_STYLE, saved_style);
        SetWindowPos(h, NULL, s_full_saved.left, s_full_saved.top, s_full_saved.right - s_full_saved.left,
                     s_full_saved.bottom - s_full_saved.top, SWP_FRAMECHANGED | SWP_NOZORDER | SWP_SHOWWINDOW);
        s_full = 0;
    }
}

/* Where the window goes. RECOMP_WINDOW_SCALE (1-8, default 2, as in the SDL
 * window): the client area is the frame times this, made smaller until the
 * window fits the desktop work area (the one `h` is on, else the first), and
 * centred on it. RECOMP_RESOLUTION (<width>x<height>, or <height> for a 4:3
 * width) asks for that client size instead, shrunk the same way if the
 * desktop is smaller. */
static void fb_window_rect(HWND h, RECT *out)
{
    const char *e = getenv("RECOMP_WINDOW_SCALE"), *res = getenv("RECOMP_RESOLUTION");
    int scale = e ? atoi(e) : 2;
    long rw = 0, rh = 0;
    MONITORINFO mi;
    RECT work, r;

    if (scale < 1 || scale > 8)
        scale = 2;
    mi.cbSize = sizeof mi;
    if (h && GetMonitorInfoA(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)) {
        work = mi.rcWork;
    } else if (!SystemParametersInfoA(SPI_GETWORKAREA, 0, &work, 0)) {
        work.left = work.top = 0; work.right = 1920; work.bottom = 1080;
    }
    if (res && *res) {
        const char *x = strchr(res, 'x');
        rh = strtol(x ? x + 1 : res, NULL, 10);
        rw = x ? strtol(res, NULL, 10) : rh * 4 / 3;
    }
    for (;; scale--) {
        r.left = 0; r.top = 0;
        r.right = (LONG)s_fb_width * scale; r.bottom = (LONG)s_fb_height * scale;
        if (rw > 0 && rh > 0) {
            r.right = (LONG)rw; r.bottom = (LONG)rh;
        }
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        if (rw > 0 && rh > 0) {
            if (r.right - r.left <= work.right - work.left
                && r.bottom - r.top <= work.bottom - work.top)
                break;
            rw = rw * 9 / 10; rh = rh * 9 / 10;   /* desktop too small */
            continue;
        }
        if (scale <= 1 || (r.right - r.left <= work.right - work.left
                           && r.bottom - r.top <= work.bottom - work.top))
            break;
    }
    out->left = work.left + ((work.right - work.left) - (r.right - r.left)) / 2;
    out->top = work.top + ((work.bottom - work.top) - (r.bottom - r.top)) / 2;
    out->right = out->left + (r.right - r.left);
    out->bottom = out->top + (r.bottom - r.top);
}

/* The window's own settings, on its thread. Each is acted on only when its own
 * variable is another one than before: F11 and a window the player pulled to a
 * size of their own stay when some other setting changes. */
static void fb_settings(HWND h)
{
    static unsigned seen;
    static int full = -1;               /* -1: not read yet */
    static char size[32];
    const char *e;
    char now[32];
    int want;

    if (!recomp_settings_new(&seen))
        return;
    e = getenv("RECOMP_RESOLUTION");
    _snprintf(now, sizeof now - 1, "%s", e ? e : "");
    now[sizeof now - 1] = 0;
    e = getenv("RECOMP_FULLSCREEN");
    want = e && *e && *e != '0';
    if (full < 0) {                     /* the window was made at this size */
        full = 0;
    } else if (strcmp(now, size) && !nv2a_d3d9_fullscreen()) {
        RECT r;
        fb_window_rect(h, &r);
        if (s_full) {
            s_full_saved = r;
        } else {
            if (IsZoomed(h))
                ShowWindow(h, SW_RESTORE);
            SetWindowPos(h, NULL, r.left, r.top, r.right - r.left, r.bottom - r.top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
    strcpy(size, now);
    if (want != full && want != s_full && !nv2a_d3d9_fullscreen())
        fb_toggle_fullscreen(h);
    full = want;
}

static LRESULT CALLBACK fb_wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    /* First press only (bit 30: the key was already down), and with Alt held
     * (bit 29) for Enter; neither reaches the key table. */
    if ((m == WM_SYSKEYDOWN && w == VK_RETURN && (l & (1 << 29)) && !(l & (1 << 30)))
        || (m == WM_KEYDOWN && w == VK_F11 && !(l & (1 << 30)))) {
        fb_toggle_fullscreen(h);
        return 0;
    }
    if (m == WM_SYSKEYDOWN && w == VK_RETURN)
        return 0;                       /* auto-repeat of Alt+Enter */
    /* F12: a state snapshot (src/kernel/recomp_snapshot.c), when they are on.
     * First press only; it does not reach the key table. */
    if (m == WM_KEYDOWN && w == VK_F12) {
        if (!(l & (1 << 30)))
            recomp_snapshot_request("key");
        return 0;
    }
    switch (m) {
    case WM_CLOSE:
    case WM_DESTROY:
        /* Closing the window ends the run. Only stopping this thread left
         * every other one running -- audio played on, and the process had
         * to be ended from Task Manager. The guest has no exit path of its
         * own to ask. TerminateProcess rather than ExitProcess: the guest
         * threads are still running, and ExitProcess's cleanup can wait on
         * a lock one of them held. The exit hook does the reporting that
         * would otherwise be skipped. RECOMP_CLOSE_KEEPS_RUNNING=1 only
         * closes the window, as before. */
        InterlockedExchange(&s_fb_running, 0);
        if (!getenv("RECOMP_CLOSE_KEEPS_RUNNING")) {
            fprintf(stderr, "  [FBWIN] window closed: exiting\n");
            xbox_cache_leave();
            recomp_exit_hook_run("window");
            fflush(stdout);
            fflush(stderr);
            TerminateProcess(GetCurrentProcess(), 0);
        }
        return 0;

    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        xbox_InputKeySet((int)w, 1);
        /* A Shift, Ctrl or Alt is also its side's key, for bindings to
         * "lshift" and the like; wParam stays the either-side one. */
        {
            int side = xbox_InputWin32SideVk((int)w, (uint32_t)l);
            if (side)
                xbox_InputKeySet(side, 1);
        }
        /* RECOMP_KEY_TRACE: each key as it arrives, edge-triggered.
         *
         * The obvious diagnostic -- sampling which keys are held, once a
         * second, from the input path -- cannot tell a key that was never
         * pressed from one that was tapped: a 100 ms press is caught about
         * one time in ten. That ambiguity is expensive when the only way
         * to test is to ask someone to press a key and describe what
         * happened. This answers "did it arrive" on its own. */
        if (getenv("RECOMP_KEY_TRACE")) {
            static unsigned n;
            if (n++ < 40) {
                fprintf(stderr, "  [KEY] down vk=0x%02X\n", (unsigned)w);
                fflush(stderr);
            }
        }
        /* System keys still go to Windows, or Alt+F4 stops closing us. */
        return m == WM_SYSKEYDOWN ? DefWindowProcA(h, m, w, l) : 0;

    case WM_KEYUP:
    case WM_SYSKEYUP:
        xbox_InputKeySet((int)w, 0);
        {
            int side = xbox_InputWin32SideVk((int)w, (uint32_t)l);
            if (side)
                xbox_InputKeySet(side, 0);
            /* With both Shifts down Windows sends one key-up, for the
             * last released, so the other side would stay held. Autorepeat
             * sets a Shift still down again. */
            if (w == VK_SHIFT) {
                xbox_InputKeySet(VK_LSHIFT, 0);
                xbox_InputKeySet(VK_RSHIFT, 0);
            }
        }
        return m == WM_SYSKEYUP ? DefWindowProcA(h, m, w, l) : 0;

    /* Mouse buttons go in the same table, for bindings that name them.
     * Capturing the mouse while one is down delivers its release even
     * outside the window. */
    case WM_LBUTTONDOWN: case WM_LBUTTONUP:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP:
    case WM_XBUTTONDOWN: case WM_XBUTTONUP:
        {
            int down = 0;
            int vk = xbox_InputWin32MouseVk(m, (uint32_t)w, &down);
            if (vk)
                xbox_InputKeySet(vk, down);
            if (down)
                SetCapture(h);
            else if (!(w & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2)))
                ReleaseCapture();
        }
        return m == WM_XBUTTONDOWN || m == WM_XBUTTONUP ? TRUE : 0;

    /* Alt-tabbing away with a key held would leave it held for ever. */
    case WM_KILLFOCUS:
        xbox_InputKeysClear();
        return 0;

    /* The caption and the borders are still the window's in full screen, and
     * GDI would draw them into the page on show. */
    case WM_NCPAINT:
        if (nv2a_d3d9_fullscreen())
            return 0;
        break;
    case WM_NCACTIVATE:
        if (nv2a_d3d9_fullscreen())
            return TRUE;
        break;
    }
    return DefWindowProcA(h, m, w, l);
}

/* The display formats an Xbox front buffer is actually set to. The pitch says
 * how wide a row is in bytes, so pitch/width gives the pixel size; the exact
 * component layout only matters for 16-bit, where 5:6:5 and 1:5:5:5 differ. */
static void fb_convert(const uint8_t *src, uint32_t bpp)
{
    uint32_t x, y;

    for (y = 0; y < s_fb_height; y++) {
        const uint8_t *row = src + (size_t)y * s_fb_pitch
                           * (bpp == 8 ? s_fb_aa_sy : 1);
        uint32_t *dst = s_rgb + (size_t)y * s_fb_width;

        if (bpp == 4) {
            memcpy(dst, row, (size_t)s_fb_width * 4);
        } else if (bpp == 8) {
            /* A 2x-wide anti-aliased 32-bit surface (pitch = 2 * width * 4):
             * take every other pixel. X-Men Legends renders its 640-wide
             * frame into a 1280-wide surface, which read as "8 bytes per
             * pixel" and showed black. */
            const uint32_t *p = (const uint32_t *)row;
            for (x = 0; x < s_fb_width; x++)
                dst[x] = p[x * 2];
        } else if (bpp == 2) {
            const uint16_t *p = (const uint16_t *)row;
            for (x = 0; x < s_fb_width; x++) {
                uint16_t v = p[x];
                uint32_t r = (uint32_t)((v >> 11) & 0x1F) * 255u / 31u;
                uint32_t g = (uint32_t)((v >>  5) & 0x3F) * 255u / 63u;
                uint32_t b = (uint32_t)( v        & 0x1F) * 255u / 31u;
                dst[x] = (r << 16) | (g << 8) | b;
            }
        } else {
            memset(dst, 0, (size_t)s_fb_width * 4);
        }
    }
}

/* Write what the window is currently showing to a 24-bit BMP.
 *
 * A black window is ambiguous: it means either that the read path is wrong or
 * that the title really did render black. Dumping the same converted pixels
 * the window draws settles which, and does it without a screenshot. */
int xbox_FramebufferDumpBmp(const char *path)
{
    FILE *f;
    uint32_t row = ((s_fb_width * 3u) + 3u) & ~3u;
    uint32_t img = row * s_fb_height, total = 54u + img, y, x;
    uint8_t hdr[54], *line;

    if (!s_rgb || !s_fb_va)
        return -1;
    f = fopen(path, "wb");
    if (!f)
        return -1;
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &total, 4);
    hdr[10] = 54; hdr[14] = 40;
    memcpy(hdr + 18, &s_fb_width, 4);
    memcpy(hdr + 22, &s_fb_height, 4);
    hdr[26] = 1; hdr[28] = 24;
    memcpy(hdr + 34, &img, 4);
    fwrite(hdr, 1, sizeof(hdr), f);

    line = (uint8_t *)calloc(1, row);
    for (y = 0; y < s_fb_height; y++) {
        const uint32_t *src = s_rgb + (size_t)(s_fb_height - 1 - y) * s_fb_width;
        for (x = 0; x < s_fb_width; x++) {
            line[x * 3 + 0] = (uint8_t)(src[x] & 0xFF);
            line[x * 3 + 1] = (uint8_t)((src[x] >> 8) & 0xFF);
            line[x * 3 + 2] = (uint8_t)((src[x] >> 16) & 0xFF);
        }
        fwrite(line, 1, row, f);
    }
    free(line);
    fclose(f);
    fprintf(stderr, "  [FBWIN] wrote %s (%ux%u from 0x%08X)\n",
            path, s_fb_width, s_fb_height, s_fb_va);
    return 0;
}

/* The settings menu over the frame, both put together beside the screen: drawn
 * onto it one after the other they would flicker. */
static struct {
    HDC page_dc, menu_dc;
    HBITMAP page, menu;
    HGDIOBJ page_was, menu_was;
    uint32_t *px;                       /* the menu's */
    LONG cw, ch;
    int mw, mh;
    unsigned number;
} s_gdi_menu;

static void gdi_menu_release(void)
{
    if (s_gdi_menu.page_was) SelectObject(s_gdi_menu.page_dc, s_gdi_menu.page_was);
    if (s_gdi_menu.menu_was) SelectObject(s_gdi_menu.menu_dc, s_gdi_menu.menu_was);
    if (s_gdi_menu.page) DeleteObject(s_gdi_menu.page);
    if (s_gdi_menu.menu) DeleteObject(s_gdi_menu.menu);
    if (s_gdi_menu.page_dc) DeleteDC(s_gdi_menu.page_dc);
    if (s_gdi_menu.menu_dc) DeleteDC(s_gdi_menu.menu_dc);
    memset(&s_gdi_menu, 0, sizeof s_gdi_menu);
}

/* The page to draw the frame on instead of the window; NULL: no memory. */
static HDC gdi_menu_page(HDC hdc, LONG cw, LONG ch, const SettingsMenuPicture *p)
{
    if (!s_gdi_menu.px || cw != s_gdi_menu.cw || ch != s_gdi_menu.ch
        || p->width != s_gdi_menu.mw || p->height != s_gdi_menu.mh) {
        BITMAPINFO mi;
        gdi_menu_release();
        memset(&mi, 0, sizeof mi);
        mi.bmiHeader.biSize = sizeof mi.bmiHeader;
        mi.bmiHeader.biWidth = p->width;
        mi.bmiHeader.biHeight = -p->height;
        mi.bmiHeader.biPlanes = 1;
        mi.bmiHeader.biBitCount = 32;
        s_gdi_menu.page_dc = CreateCompatibleDC(hdc);
        s_gdi_menu.menu_dc = CreateCompatibleDC(hdc);
        s_gdi_menu.page = CreateCompatibleBitmap(hdc, cw, ch);
        s_gdi_menu.menu = CreateDIBSection(hdc, &mi, DIB_RGB_COLORS, (void **)&s_gdi_menu.px, NULL, 0);
        if (!s_gdi_menu.page_dc || !s_gdi_menu.menu_dc || !s_gdi_menu.page || !s_gdi_menu.menu) {
            gdi_menu_release();
            return NULL;
        }
        s_gdi_menu.page_was = SelectObject(s_gdi_menu.page_dc, s_gdi_menu.page);
        s_gdi_menu.menu_was = SelectObject(s_gdi_menu.menu_dc, s_gdi_menu.menu);
        s_gdi_menu.cw = cw; s_gdi_menu.ch = ch;
        s_gdi_menu.mw = p->width; s_gdi_menu.mh = p->height;
        s_gdi_menu.number = p->number - 1;
    }
    if (s_gdi_menu.number != p->number) {
        GdiFlush();
        memcpy(s_gdi_menu.px, p->pixels, (size_t)p->width * p->height * 4);
        s_gdi_menu.number = p->number;
    }
    return s_gdi_menu.page_dc;
}

/* GDI: the frame letterboxed into the client area, like the D3D11
 * presenter; the borders are cleared when the size changes. */
static void gdi_blit(HWND hwnd, HDC window, const BITMAPINFO *bi)
{
    static LONG lw, lh;
    SettingsMenuPicture menu;
    HDC hdc = window, page = NULL;
    RECT c;
    LONG cw, ch, w, h;
    GetClientRect(hwnd, &c);
    cw = c.right - c.left; ch = c.bottom - c.top;
    if (cw <= 0 || ch <= 0)
        return;
    if (settings_menu_picture(cw, ch, &menu) && menu.pixels && menu.width > 0 && menu.height > 0) {
        page = gdi_menu_page(window, cw, ch, &menu);
        if (page)
            hdc = page;
        lw = 0;                         /* it may lie on the borders */
    } else if (s_gdi_menu.px) {
        gdi_menu_release();
    }
    if (cw != lw || ch != lh) {
        FillRect(hdc, &c, (HBRUSH)GetStockObject(BLACK_BRUSH));
        if (!page) {
            lw = cw; lh = ch;
        }
    }
    if ((long long)cw * s_fb_height <= (long long)ch * s_fb_width) {
        w = cw; h = (LONG)((long long)cw * s_fb_height / s_fb_width);
    } else {
        h = ch; w = (LONG)((long long)ch * s_fb_width / s_fb_height);
    }
    SetStretchBltMode(hdc, HALFTONE);
    SetBrushOrgEx(hdc, 0, 0, NULL);     /* HALFTONE wants it after the mode */
    StretchDIBits(hdc, (cw - w) / 2, (ch - h) / 2, w, h,
                  0, 0, (int)s_fb_width, (int)s_fb_height,
                  s_rgb, bi, DIB_RGB_COLORS, SRCCOPY);
    if (page) {
        static const BLENDFUNCTION over = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        GdiAlphaBlend(page, menu.x, menu.y, menu.width, menu.height,
                      s_gdi_menu.menu_dc, 0, 0, menu.width, menu.height, over);
        BitBlt(window, 0, 0, cw, ch, page, 0, 0, SRCCOPY);
    }
}

/* The converted frame in s_rgb, on screen: D3D11 when it is up (which waits
 * for vsync, so returns 1 when the loop is already paced), else GDI. */
static int fb_show(HWND hwnd, HDC hdc, const BITMAPINFO *bi)
{
    if (gpu_present_active())
        return gpu_present_frame(s_rgb);
    gdi_blit(hwnd, hdc, bi);
    return 0;
}

static DWORD WINAPI fb_thread(LPVOID unused)
{
    host_thread_name(GetCurrentThread(), L"present");
    HWND hwnd;
    HDC hdc;
    BITMAPINFO bi;
    RECT r;
    int fb_pinned;

    (void)unused;

    {
        WNDCLASSA wc;
        memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc   = fb_wndproc;
        wc.hInstance     = GetModuleHandleA(NULL);
        wc.hCursor       = LoadCursorA(NULL, IDC_ARROW);
        wc.lpszClassName = "XboxRecompFramebuffer";
        RegisterClassA(&wc);
    }
    {
        fb_window_rect(NULL, &r);
        hwnd = CreateWindowExA(0, "XboxRecompFramebuffer", "Xbox Recomp - Framebuffer",
                               WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                               r.left, r.top, r.right - r.left, r.bottom - r.top,
                               NULL, NULL, GetModuleHandleA(NULL), NULL);
    }
    if (!hwnd) {
        InterlockedExchange(&s_fb_running, 0);
        return 0;
    }
    hdc = GetDC(hwnd);
    fb_settings(hwnd);                  /* RECOMP_FULLSCREEN */
    {
        /* Keep the display (and the machine) awake while the game's window
         * is open, as games do: a player on a gamepad gives Windows no
         * keyboard or mouse input, so the power plan would switch the
         * monitor off mid-game, and with the display off Present is
         * throttled to about 55 Hz. ES_CONTINUOUS holds for this thread,
         * which lives as long as the window. RECOMP_KEEP_DISPLAY_ON=0
         * leaves the power plan alone. */
        const char *kd = getenv("RECOMP_KEEP_DISPLAY_ON");
        if (!(kd && kd[0] == '0' && kd[1] == '\0')) {
            SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
            fprintf(stderr, "  [FBWIN] display kept on while the window is open"
                            " (RECOMP_KEEP_DISPLAY_ON=0: power plan decides)\n");
        }
    }

    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize        = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth       = (LONG)s_fb_width;
    bi.bmiHeader.biHeight      = -(LONG)s_fb_height;   /* top-down */
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    s_rgb = (uint32_t *)calloc((size_t)s_fb_width * s_fb_height, 4);
    /* A window pinned to one address shows that memory and nothing else. */
    fb_pinned = getenv("RECOMP_FB_VA") != NULL;

    fprintf(stderr, "  [FBWIN] framebuffer window open (%ux%u)\n",
            s_fb_width, s_fb_height);
    if (gpu_present_enabled())
        gpu_present_init(hwnd, s_fb_width, s_fb_height);
    nv2a_d3d11_set_window(hwnd);
    nv2a_d3d9_set_window(hwnd);
    nv2a_gl_set_window(hwnd);
    nv2a_vk_set_window(hwnd);

    /* On one busy processor a key waits for this thread's turn, up to a
     * tenth of a second, and a release that comes late is a longer press.
     * With the GPU presenting it only passes messages on. */
    int above = 0;
    while (InterlockedCompareExchange(&s_fb_running, 1, 1)) {
        MSG msg;
        int paced = 0;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        fb_settings(hwnd);
        if (nv2a_d3d11_presenting() || nv2a_d3d9_presenting() || nv2a_gl_presenting()
            || nv2a_vk_presenting()) {
            /* The GPU back end presents straight into this window. */
            if (s_gdi_menu.px)
                gdi_menu_release();
            if (!above)
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            above = 1;
        } else if (s_rgb && fb_copy_presented_frame(s_rgb)) {
            /* A finished frame, published by the flip. Copied into s_rgb so
             * the dump path and GDI see one consistent image even if the
             * next flip lands mid-blit. */
            if (!fb_pinned)
                fb_overlay();
            paced = fb_show(hwnd, hdc, &bi);
        } else if (s_fb_va && s_fb_pitch && s_rgb) {
            /* No flip yet, or pinned with RECOMP_FB_VA: read guest memory as
             * before, which is also what a title that never flips needs. */
            const uint8_t *src =
                (const uint8_t *)((uintptr_t)s_fb_va + xbox_GetMemoryOffset());
            fb_convert(src, s_fb_pitch / s_fb_width);
            if (!fb_pinned)
                fb_overlay();
            paced = fb_show(hwnd, hdc, &bi);
        }
        {
            /* One dump a few seconds in, so the title has had time to render
             * something rather than catching the first blank frame.
             *
             * RECOMP_FB_WINDOW_DUMP_EVERY=<frames> dumps repeatedly instead.
             * This window follows the address AvSetDisplayMode gave, which is
             * what the CRTC scans and therefore what a person sees; the
             * pushbuffer executor's own dump follows its draw surface. With
             * double buffering those are different buffers, and measuring
             * progress from the executor's dump reports a blank screen while
             * the window is showing the title's logo. Ask the window. */
            const char *dump = getenv("RECOMP_FB_DUMP");
            const char *every = getenv("RECOMP_FB_WINDOW_DUMP_EVERY");
            static int frames;
            int period = every ? atoi(every) : 0;
            frames++;
            if (dump && period > 0) {
                if (frames % period == 0)
                    xbox_FramebufferDumpBmp(dump);
            } else if (dump && frames == 600) {
                xbox_FramebufferDumpBmp(dump);
            }
        }
        /* Not in full screen: a new title draws the caption over the picture. */
        if (!nv2a_d3d9_fullscreen())
            fb_update_title(hwnd);
        if (!paced)
            Sleep(16);                  /* D3D11's Present waited for vsync */
    }

    gpu_present_shutdown();
    gdi_menu_release();
    ReleaseDC(hwnd, hdc);
    DestroyWindow(hwnd);
    free(s_rgb);
    s_rgb = NULL;
    free(s_pvideo_source);
    s_pvideo_source = NULL;
    return 0;
}

void xbox_FramebufferWindowStart(void)
{
    HANDLE th;

    if (!getenv("RECOMP_FB_WINDOW"))
        return;
    if (InterlockedCompareExchange(&s_fb_running, 1, 0) != 0)
        return;
    th = CreateThread(NULL, 0, fb_thread, NULL, 0, NULL);
    if (th)
        CloseHandle(th);
    else
        InterlockedExchange(&s_fb_running, 0);
}

#endif /* _WIN32: POSIX hosts get the SDL2 window in fb_present_sdl.c */
