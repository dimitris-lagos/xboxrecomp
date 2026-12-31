/* Windows only: the GDI framebuffer presenter is Windows-only; POSIX hosts present through
 * fb_present_sdl.c.
 */
#if defined(_WIN32)
#include <windows.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define xbox_GetMemoryOffset present_test_memory_offset
#define settings_menu_picture present_test_menu
#define SetWindowPos present_test_set_window_pos    /* the test shows no window */
static BOOL present_test_set_window_pos(HWND h, HWND after, int x, int y, int w, int ht, UINT flags);
#include "../../src/video/fb_present.c"
#undef xbox_GetMemoryOffset
#undef settings_menu_picture
#undef SetWindowPos

static int moves;
static BOOL present_test_set_window_pos(HWND h, HWND after, int x, int y, int w, int ht, UINT flags)
{
    moves++;
    return SetWindowPos(h, after, x, y, w, ht, (flags & ~(UINT)SWP_SHOWWINDOW) | SWP_NOACTIVATE);
}

static uint32_t menu_px[32 * 8];
static unsigned menu_number;            /* 0: no menu */
int present_test_menu(int client_w, int client_h, SettingsMenuPicture *out)
{
    if (!menu_number || client_w != 640 || client_h != 480)
        return 0;
    out->pixels = menu_px;
    out->width = 32;
    out->height = 8;
    out->x = 100;
    out->y = 50;
    out->number = menu_number;
    return 1;
}

#define FRAME_VA 0x1000u
#define FRAME_PIXELS (640u * 480u)
#define FRAME_BYTES (FRAME_PIXELS * 4u)
#define THREAD_TIMEOUT_MS 5000

typedef void (*recomp_func_t)(void);

static uint8_t *guest;
static uint32_t *output;
static HANDLE started, finished;
static int copy_result;
static volatile LONG stress_done;

ptrdiff_t present_test_memory_offset(void)
{
    return (ptrdiff_t)guest;
}

recomp_func_t recomp_lookup(uint32_t xbox_va)
{
    (void)xbox_va;
    return NULL;
}

recomp_func_t recomp_lookup_manual(uint32_t xbox_va)
{
    (void)xbox_va;
    return NULL;
}

static void fill32(uint32_t value)
{
    uint32_t *frame = (uint32_t *)(guest + FRAME_VA);
    size_t i;
    for (i = 0; i < FRAME_PIXELS; ++i)
        frame[i] = value;
}

static int output_is(uint32_t value)
{
    size_t i;
    for (i = 0; i < FRAME_PIXELS; ++i)
        if (output[i] != value)
            return 0;
    return 1;
}

static int test_formats_and_gates(void)
{
    uint16_t *rgb565 = (uint16_t *)(guest + FRAME_VA);
    uint32_t *wide = (uint32_t *)(guest + FRAME_VA);
    size_t i;

    if (fb_copy_presented_frame(output))
        return 0;
    fill32(0x00112233u);
    xbox_FramebufferWindowPresent(FRAME_VA, 640u * 4u);
    if (!fb_copy_presented_frame(output) || !output_is(0x00112233u))
        return 0;
    if (_putenv_s("RECOMP_FB_VA", "1") != 0)
        return 0;
    fill32(0x00445566u);
    xbox_FramebufferWindowPresent(FRAME_VA, 640u * 4u);
    if (_putenv_s("RECOMP_FB_VA", "") != 0 ||
        !fb_copy_presented_frame(output) || !output_is(0x00112233u))
        return 0;
    InterlockedExchange(&s_fb_running, 0);
    xbox_FramebufferWindowPresent(FRAME_VA, 640u * 4u);
    InterlockedExchange(&s_fb_running, 1);
    if (!fb_copy_presented_frame(output) || !output_is(0x00112233u))
        return 0;

    for (i = 0; i < FRAME_PIXELS; ++i)
        rgb565[i] = 0xF800u;
    xbox_FramebufferWindowPresent(FRAME_VA, 640u * 2u);
    if (!fb_copy_presented_frame(output) || !output_is(0x00FF0000u))
        return 0;

    for (i = 0; i < FRAME_PIXELS * 4u; ++i)
        wide[i] = (i / 1280u) % 2u == 0 && i % 2u == 0
                    ? 0x00010203u : 0x00AABBCCu;
    xbox_FramebufferWindowSetAA(2);
    xbox_FramebufferWindowPresent(FRAME_VA, 640u * 8u);
    xbox_FramebufferWindowSetAA(1);
    return fb_copy_presented_frame(output) && output_is(0x00010203u);
}

static DWORD WINAPI publish_frame(LPVOID unused)
{
    (void)unused;
    SetEvent(started);
    xbox_FramebufferWindowPresent(FRAME_VA, 640u * 4u);
    SetEvent(finished);
    return 0;
}

static DWORD WINAPI copy_frame(LPVOID unused)
{
    (void)unused;
    SetEvent(started);
    copy_result = fb_copy_presented_frame(output);
    SetEvent(finished);
    return 0;
}

static void finish_thread(HANDLE thread)
{
    if (WaitForSingleObject(thread, THREAD_TIMEOUT_MS) != WAIT_OBJECT_0) {
        fprintf(stderr, "Presentation fixture thread did not finish\n");
        ExitProcess(2);
    }
    CloseHandle(thread);
}

static int test_lock_excludes_writer(void)
{
    HANDLE thread;
    int ok;

    fill32(0x00556677u);
    ResetEvent(started);
    ResetEvent(finished);
    AcquireSRWLockShared(&s_present_lock);
    thread = CreateThread(NULL, 0, publish_frame, NULL, 0, NULL);
    ok = thread != NULL &&
         WaitForSingleObject(started, THREAD_TIMEOUT_MS) == WAIT_OBJECT_0 &&
         WaitForSingleObject(finished, 100) == WAIT_TIMEOUT;
    ReleaseSRWLockShared(&s_present_lock);
    if (thread == NULL)
        return 0;
    finish_thread(thread);
    return ok && fb_copy_presented_frame(output) && output_is(0x00556677u);
}

static int test_lock_excludes_reader(void)
{
    HANDLE thread;
    int ok;

    copy_result = 0;
    ResetEvent(started);
    ResetEvent(finished);
    AcquireSRWLockExclusive(&s_present_lock);
    thread = CreateThread(NULL, 0, copy_frame, NULL, 0, NULL);
    ok = thread != NULL &&
         WaitForSingleObject(started, THREAD_TIMEOUT_MS) == WAIT_OBJECT_0 &&
         WaitForSingleObject(finished, 100) == WAIT_TIMEOUT;
    ReleaseSRWLockExclusive(&s_present_lock);
    if (thread == NULL)
        return 0;
    finish_thread(thread);
    return ok && copy_result && output_is(0x00556677u);
}

static DWORD WINAPI stress_publish(LPVOID unused)
{
    unsigned i;
    (void)unused;
    for (i = 0; i < 200; ++i) {
        fill32(i & 1u ? 0x00112233u : 0x00445566u);
        xbox_FramebufferWindowPresent(FRAME_VA, 640u * 4u);
    }
    InterlockedExchange(&stress_done, 1);
    return 0;
}

static int test_concurrent_frames(void)
{
    HANDLE thread;
    int ok = 1;

    fill32(0x00112233u);
    xbox_FramebufferWindowPresent(FRAME_VA, 640u * 4u);
    thread = CreateThread(NULL, 0, stress_publish, NULL, 0, NULL);
    if (thread == NULL)
        return 0;
    do {
        uint32_t value;
        if (!fb_copy_presented_frame(output)) {
            ok = 0;
            break;
        }
        value = output[0];
        if ((value != 0x00112233u && value != 0x00445566u) || !output_is(value)) {
            ok = 0;
            break;
        }
    } while (!InterlockedCompareExchange(&stress_done, 0, 0));
    finish_thread(thread);
    return ok;
}

static void set_graphics_log(const char *on)
{
    _putenv_s("RECOMP_LOG", on);
    _putenv_s("RECOMP_LOG_GRAPHICS", on);
    recomp_log_reload();
}

/* Without the graphics log no flip is counted and the caption is the name
 * alone, set once; with it the statistics follow the name. */
static int test_title_statistics(void)
{
    static const uint16_t name[] = { 'A', ' ', 't', 'i', 't', 'l', 'e', 0 };
    wchar_t tb[128];
    HWND h = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64,
                             NULL, NULL, GetModuleHandleW(NULL), NULL);
    LONG flips = s_flips;
    int ok;

    if (!h)
        return 0;
    xbox_FramebufferWindowSetTitle(name, 40);
    set_graphics_log("0");
    xbox_FramebufferWindowFrameStats(123);
    fb_update_title(h);
    GetWindowTextW(h, tb, 128);
    ok = s_flips == flips && s_frame_draws == 0 && !wcscmp(tb, L"A title");
    SetWindowTextW(h, L"untouched");
    fb_update_title(h);
    GetWindowTextW(h, tb, 128);
    ok = ok && !wcscmp(tb, L"untouched");

    set_graphics_log("1");
    xbox_FramebufferWindowFrameStats(123);
    fb_update_title(h);
    GetWindowTextW(h, tb, 128);
    ok = ok && s_flips == flips + 1 && !wcsncmp(tb, L"A title | FPS: ", 15)
         && wcsstr(tb, L"| draws: 123") != NULL;

    set_graphics_log("0");
    fb_update_title(h);
    GetWindowTextW(h, tb, 128);
    ok = ok && !wcscmp(tb, L"A title");
    DestroyWindow(h);
    return ok;
}

static int near_to(COLORREF got, int r, int g, int b)
{
    return abs(GetRValue(got) - r) < 3 && abs(GetGValue(got) - g) < 3 && abs(GetBValue(got) - b) < 3;
}

/* The settings menu over a frame shown with GDI: half red, another picture, none. */
static int test_gdi_menu(void)
{
    HWND h = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 640, 480, NULL, NULL,
                             GetModuleHandleW(NULL), NULL);
    HDC screen = GetDC(NULL), page = CreateCompatibleDC(screen);
    HBITMAP map = CreateCompatibleBitmap(screen, 640, 480);
    HGDIOBJ was = SelectObject(page, map);
    BITMAPINFO bi;
    int i, ok;

    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = 640;
    bi.bmiHeader.biHeight = -480;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    s_rgb = (uint32_t *)malloc(FRAME_BYTES);
    for (i = 0; i < (int)FRAME_PIXELS; i++)
        s_rgb[i] = 0x00204060u;
    gdi_blit(h, page, &bi);
    ok = near_to(GetPixel(page, 110, 54), 0x20, 0x40, 0x60);
    for (i = 0; i < 32 * 8; i++)
        menu_px[i] = 0x80800000u;
    menu_number = 1;
    gdi_blit(h, page, &bi);
    ok = ok && near_to(GetPixel(page, 100, 50), 0x90, 0x20, 0x30) && near_to(GetPixel(page, 131, 57), 0x90, 0x20, 0x30)
         && near_to(GetPixel(page, 99, 50), 0x20, 0x40, 0x60) && near_to(GetPixel(page, 132, 57), 0x20, 0x40, 0x60);
    for (i = 0; i < 32 * 8; i++)
        menu_px[i] = 0xFF00FF00u;
    menu_number = 2;
    gdi_blit(h, page, &bi);
    ok = ok && near_to(GetPixel(page, 110, 54), 0, 0xFF, 0);
    menu_number = 0;
    gdi_blit(h, page, &bi);
    ok = ok && near_to(GetPixel(page, 110, 54), 0x20, 0x40, 0x60) && !s_gdi_menu.px;
    free(s_rgb);
    s_rgb = NULL;
    SelectObject(page, was);
    DeleteObject(map);
    DeleteDC(page);
    ReleaseDC(NULL, screen);
    DestroyWindow(h);
    return ok;
}

static void change(const char *name, const char *value)
{
    _putenv_s(name, value);
    recomp_settings_changed();
}

static int client_is(HWND h, LONG w, LONG ht)
{
    RECT c;
    GetClientRect(h, &c);
    return c.right == w && c.bottom == ht;
}

/* RECOMP_RESOLUTION and RECOMP_FULLSCREEN changed while the window is there:
 * each only when it is another one, so F11 and a resize by hand stay. */
static int test_live_window(void)
{
    MONITORINFO mi;
    LONG fw, fh;
    RECT r;
    HWND h;
    int ok;

    _putenv_s("RECOMP_RESOLUTION", "640x480");
    _putenv_s("RECOMP_FULLSCREEN", "0");
    fb_window_rect(NULL, &r);
    h = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPEDWINDOW, r.left, r.top, r.right - r.left,
                        r.bottom - r.top, NULL, NULL, GetModuleHandleW(NULL), NULL);
    mi.cbSize = sizeof mi;
    if (!h || !GetMonitorInfoA(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi))
        return 0;
    fw = mi.rcMonitor.right - mi.rcMonitor.left;
    fh = mi.rcMonitor.bottom - mi.rcMonitor.top;
    moves = 0;
    fb_settings(h);
    ok = client_is(h, 640, 480) && !s_full && !moves;
    change("RECOMP_RESOLUTION", "800x600");
    fb_settings(h);
    ok = ok && client_is(h, 800, 600) && moves == 1;
    SetWindowPos(h, NULL, 10, 10, 500, 400, SWP_NOZORDER | SWP_NOACTIVATE);
    change("RECOMP_FPS_CAP", "60");                 /* some other setting */
    fb_settings(h);
    ok = ok && moves == 1;
    change("RECOMP_FULLSCREEN", "1");
    fb_settings(h);
    ok = ok && s_full && client_is(h, fw, fh);
    change("RECOMP_RESOLUTION", "640x480");         /* for when it is a window again */
    fb_settings(h);
    ok = ok && s_full && client_is(h, fw, fh);
    fb_toggle_fullscreen(h);                        /* F11 */
    ok = ok && !s_full && client_is(h, 640, 480);
    change("RECOMP_FPS_CAP", "0");
    fb_settings(h);
    ok = ok && !s_full;                             /* F11's choice stays */
    change("RECOMP_FULLSCREEN", "0");
    fb_settings(h);
    ok = ok && !s_full;
    fb_toggle_fullscreen(h);
    change("RECOMP_FULLSCREEN", "1");               /* there already */
    fb_settings(h);
    ok = ok && s_full;
    change("RECOMP_FULLSCREEN", "0");
    fb_settings(h);
    ok = ok && !s_full && client_is(h, 640, 480);
    DestroyWindow(h);
    return ok;
}

int main(void)
{
    int ok;

    guest = (uint8_t *)calloc(1, FRAME_VA + FRAME_BYTES * 4u);
    output = (uint32_t *)malloc(FRAME_BYTES);
    started = CreateEventA(NULL, TRUE, FALSE, NULL);
    finished = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!guest || !output || !started || !finished ||
        _putenv_s("RECOMP_FB_VA", "") != 0) {
        fprintf(stderr, "Cannot initialize the presentation fixture\n");
        return 2;
    }
    InterlockedExchange(&s_fb_running, 1);
    ok = test_formats_and_gates();
    if (!ok)
        fprintf(stderr, "Presentation format or gate regression\n");
    if (ok && !(ok = test_lock_excludes_writer()))
        fprintf(stderr, "Presentation writer did not respect the snapshot lock\n");
    if (ok && !(ok = test_lock_excludes_reader()))
        fprintf(stderr, "Presentation reader did not respect the snapshot lock\n");
    if (ok && !(ok = test_concurrent_frames()))
        fprintf(stderr, "Concurrent presentation produced a torn frame\n");
    if (ok && !(ok = test_title_statistics()))
        fprintf(stderr, "Title bar: statistics counted or shown with the graphics log off\n");
    if (ok && !(ok = test_gdi_menu()))
        fprintf(stderr, "The settings menu over a GDI frame is wrong\n");
    if (ok && !(ok = test_live_window()))
        fprintf(stderr, "The window did not follow its settings\n");

    InterlockedExchange(&s_fb_running, 0);
    CloseHandle(started);
    CloseHandle(finished);
    free(s_present[0]);
    free(s_present[1]);
    free(output);
    free(guest);
    return ok ? 0 : 1;
}

#else
#include <stdio.h>
int main(void) { printf("fb_present: Windows-only, skipped\n"); return 77; }
#endif
