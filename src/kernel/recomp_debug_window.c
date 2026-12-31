/*
 * recomp_debug_window.c - a live view of every guest thread, in its own window
 *
 * Why this exists:
 *   A snapshot file (recomp_snapshot.c) answers "where was everything when
 *   it stopped". Watching a title load, stutter or spin needs the same view
 *   while it moves: which kernel call each thread sits in and for how long,
 *   who holds the guest CPU, and the lifted call chain under each. This
 *   window refreshes that view about once a second.
 *
 * RECOMP_DEBUG_WINDOW=1 turns it on (Windows only). It starts with the
 * thread registry (xbox_SnapshotInit), which then runs even without
 * RECOMP_SNAPSHOT. Host frames are named from the linker map next to the
 * executable (<exe>.map, from /MAP) or RECOMP_DEBUG_MAP; RECOMP_DEBUG_NAMES
 * adds guest names ({"0x00012345": "Name"}); RECOMP_DEBUG_WINDOW_MS sets
 * the refresh period (default 1000).
 *
 * The window runs on a thread of its own that is never registered, so the
 * capture never suspends it; every capture copies into buffers allocated
 * once at start, and the text is formatted after every thread runs again
 * (recomp_debug_view.c). It does not touch the title's own window.
 */

#include "kernel.h"
#include "recomp_debug_view.h"
#include "platform/recomp_snapshot_hook.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>

#define DBGWIN_LOG_PREFIX "  [DEBUGWIN] "
#define DBGWIN_THREADS    32
#define DBGWIN_FIBERS     16
#define DBGWIN_TEXT       (512u * 1024u)
#define DBGWIN_CLASS      "xboxrecomp_debug_window"

enum { ID_SNAPSHOT = 101, ID_COPY, ID_PAUSE, ID_TEXT };
enum { TIMER_FRAMES = 1, TIMER_REFRESH };

/* All of it belongs to the window's thread. */
static struct {
    HWND             wnd, text, b_snap, b_copy, b_pause;
    HFONT            mono;
    recomp_symbols  *sym;
    XBOX_THREAD_VIEW *thr;
    XBOX_FIBER_VIEW *fib;
    char            *buf;
    char             note[200], load_note[200];
    int              paused, frame_seen;
    unsigned long    frames_seen, frames_at_refresh;
    uint64_t         start_ms, last_frame_ms, last_refresh_ms;
    unsigned         period_ms;
} w;

static volatile LONG s_started;
static volatile LONG s_close;       /* asked for before the window was there */
static int s_asked;                 /* what RECOMP_DEBUG_WINDOW said last */

int xbox_DebugWindowWanted(void)
{
    const char *v = getenv("RECOMP_DEBUG_WINDOW");
    return v && *v && strcmp(v, "0") != 0;
}

static uint64_t now_ms(void)
{
    return (uint64_t)GetTickCount64();
}

static const char *base_name(const char *path)
{
    const char *file = path, *p;

    for (p = path; *p; p++)
        if (*p == '\\' || *p == '/')
            file = p + 1;
    return file;
}

/* The map and names, before the window shows; a missing map is reported,
 * not fatal: frames then print as exe offsets. */
static void load_symbols(void)
{
    char path[MAX_PATH + 8];
    const char *map = getenv("RECOMP_DEBUG_MAP"), *names = getenv("RECOMP_DEBUG_NAMES");
    HMODULE exe = GetModuleHandleA(NULL);
    uint64_t size = 0;
    int n;

    w.sym = recomp_symbols_new();
    if (!w.sym)
        return;
    if (exe) {
        const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)exe;
        const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)((const char *)exe + dos->e_lfanew);
        size = nt->OptionalHeader.SizeOfImage;
    }
    recomp_symbols_set_module(w.sym, (uint64_t)(uintptr_t)exe, size);

    if (!map || !*map) {
        DWORD len = GetModuleFileNameA(NULL, path, MAX_PATH);
        char *dot;
        if (!len || len >= MAX_PATH)
            path[0] = 0;
        dot = strrchr(path, '.');
        if (dot && dot > strrchr(path, '\\'))
            strcpy(dot, ".map");
        else if (path[0])
            strcat(path, ".map");
        map = path;
    }
    n = map[0] ? recomp_symbols_load_map(w.sym, map) : -1;
    if (n < 0)
        snprintf(w.load_note, sizeof w.load_note, "no linker map at %s", base_name(map));
    else
        snprintf(w.load_note, sizeof w.load_note, "map %s", base_name(map));
    if (names && *names) {
        size_t k = strlen(w.load_note);
        n = recomp_symbols_load_names(w.sym, names);
        snprintf(w.load_note + k, sizeof w.load_note - k, n < 0 ? "; names %s unreadable or malformed"
                                                                 : "; names %s", base_name(names));
    }
}

static void layout(void)
{
    RECT rc;
    int bw = 110, bh = 26, pad = 4;

    GetClientRect(w.wnd, &rc);
    MoveWindow(w.b_snap, pad, pad, bw, bh, TRUE);
    MoveWindow(w.b_copy, pad * 2 + bw, pad, bw, bh, TRUE);
    MoveWindow(w.b_pause, pad * 3 + bw * 2, pad, bw, bh, TRUE);
    MoveWindow(w.text, 0, bh + pad * 2, rc.right, rc.bottom - (bh + pad * 2), TRUE);
}

static void refresh(void)
{
    RECOMP_DEBUG_STATUS st;
    uint64_t now = now_ms();
    int nthr, nfib, first;
    DWORD sel_a = 0, sel_b = 0;
    char note[420];

    /* Copies only, while each thread is suspended in turn; then text. */
    nthr = xbox_SnapshotThreads(w.thr, DBGWIN_THREADS);
    nfib = recomp_fiber_snapshot(w.fib, DBGWIN_FIBERS);

    memset(&st, 0, sizeof st);
    st.uptime_ms = now - w.start_ms;
    st.frames = recomp_snapshot_frames();
    st.fps = -1.0;
    if (w.last_refresh_ms && now > w.last_refresh_ms)
        st.fps = (double)(st.frames - w.frames_at_refresh) * 1000.0 / (double)(now - w.last_refresh_ms);
    w.frames_at_refresh = st.frames;
    w.last_refresh_ms = now;
    if (st.frames != w.frames_seen) {   /* the 100 ms sampler may not have run yet */
        w.frames_seen = st.frames;
        w.last_frame_ms = now;
        w.frame_seen = 1;
    }
    st.frame_seen = w.frame_seen;
    st.ms_since_frame = now - w.last_frame_ms;
    st.cpu_owner_tid = xbox_GuestCpuOwner();
    st.fibers_total = nfib;
    snprintf(note, sizeof note, "%s%s%s", w.load_note, w.note[0] ? "\r\n" : "", w.note);
    st.note = note;
    recomp_debug_format(w.buf, DBGWIN_TEXT, w.sym, &st, w.thr, nthr,
                        w.fib, nfib < DBGWIN_FIBERS ? nfib : DBGWIN_FIBERS);

    /* Keep the reader's place: the scroll position and any selection. */
    first = (int)SendMessageA(w.text, EM_GETFIRSTVISIBLELINE, 0, 0);
    SendMessageA(w.text, EM_GETSEL, (WPARAM)&sel_a, (LPARAM)&sel_b);
    SendMessageA(w.text, WM_SETREDRAW, FALSE, 0);
    SetWindowTextA(w.text, w.buf);
    SendMessageA(w.text, EM_SETSEL, sel_a, sel_b);
    SendMessageA(w.text, EM_LINESCROLL, 0, first);
    SendMessageA(w.text, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(w.text, NULL, TRUE);
}

static void copy_all(void)
{
    size_t len = strlen(w.buf);
    HGLOBAL mem;

    if (!OpenClipboard(w.wnd))
        return;
    EmptyClipboard();
    mem = GlobalAlloc(GMEM_MOVEABLE, len + 1);
    if (mem) {
        char *dst = (char *)GlobalLock(mem);
        if (dst) {
            memcpy(dst, w.buf, len + 1);
            GlobalUnlock(mem);
            if (!SetClipboardData(CF_TEXT, mem))
                GlobalFree(mem);
        } else {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
}

static void request_snapshot(void)
{
    const char *dir = getenv("RECOMP_SNAPSHOT");

    if (!dir || !*dir || !strcmp(dir, "0")) {
        snprintf(w.note, sizeof w.note, "snapshot: RECOMP_SNAPSHOT is unset, no file is written");
    } else {
        xbox_StateSnapshot("window");
        snprintf(w.note, sizeof w.note, "snapshot requested at %.1f s (its path goes to stderr)",
                 (double)(now_ms() - w.start_ms) / 1000.0);
    }
    refresh();
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_SIZE:
        if (w.text)
            layout();
        return 0;
    case WM_TIMER:
        if (wp == TIMER_FRAMES) {
            unsigned long f = recomp_snapshot_frames();
            if (f != w.frames_seen) {
                w.frames_seen = f;
                w.last_frame_ms = now_ms();
                w.frame_seen = 1;
            }
        } else if (wp == TIMER_REFRESH && !w.paused) {
            refresh();
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_SNAPSHOT: request_snapshot(); break;
        case ID_COPY:     copy_all(); break;
        case ID_PAUSE:
            w.paused = !w.paused;
            SetWindowTextA(w.b_pause, w.paused ? "Resume" : "Pause");
            if (!w.paused)
                refresh();
            break;
        default: break;
        }
        return 0;
    case WM_DESTROY:
        /* Only this thread's loop ends; the title runs on. */
        KillTimer(hwnd, TIMER_FRAMES);
        KillTimer(hwnd, TIMER_REFRESH);
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcA(hwnd, msg, wp, lp);
    }
}

static HWND button(const char *label, int id)
{
    HWND b = CreateWindowA("BUTTON", label, WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                           0, 0, 10, 10, w.wnd, (HMENU)(INT_PTR)id, GetModuleHandleA(NULL), NULL);
    SendMessageA(b, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), TRUE);
    return b;
}

static DWORD window_run(void)
{
    WNDCLASSA wc;
    HINSTANCE inst = GetModuleHandleA(NULL);
    MSG m;
    const char *v = getenv("RECOMP_DEBUG_WINDOW_MS");

    w.start_ms = now_ms();
    w.period_ms = v && atoi(v) >= 100 ? (unsigned)atoi(v) : 1000u;
    w.thr = (XBOX_THREAD_VIEW *)calloc(DBGWIN_THREADS, sizeof *w.thr);
    w.fib = (XBOX_FIBER_VIEW *)calloc(DBGWIN_FIBERS, sizeof *w.fib);
    w.buf = (char *)calloc(1, DBGWIN_TEXT);
    if (!w.thr || !w.fib || !w.buf)
        return 1;
    load_symbols();

    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = DBGWIN_CLASS;
    RegisterClassA(&wc);
    w.wnd = CreateWindowExA(0, DBGWIN_CLASS, "xboxrecomp debug", WS_OVERLAPPEDWINDOW,
                            CW_USEDEFAULT, CW_USEDEFAULT, 980, 760, NULL, NULL, inst, NULL);
    if (!w.wnd) {
        fprintf(stderr, DBGWIN_LOG_PREFIX "cannot create the window (%lu)\n", GetLastError());
        fflush(stderr);
        return 1;
    }
    w.b_snap = button("Snapshot (F12)", ID_SNAPSHOT);
    w.b_copy = button("Copy all", ID_COPY);
    w.b_pause = button("Pause", ID_PAUSE);
    w.text = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "",
                             WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL |
                             ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | ES_AUTOHSCROLL,
                             0, 0, 10, 10, w.wnd, (HMENU)(INT_PTR)ID_TEXT, inst, NULL);
    w.mono = CreateFontA(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                         OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                         FIXED_PITCH | FF_MODERN, "Consolas");
    SendMessageA(w.text, WM_SETFONT, (WPARAM)(w.mono ? w.mono : GetStockObject(ANSI_FIXED_FONT)), TRUE);
    SendMessageA(w.text, EM_SETLIMITTEXT, 0, 0);    /* the view can pass 32 KB */
    layout();
    /* Shown without taking focus from the title's window. */
    ShowWindow(w.wnd, SW_SHOWNOACTIVATE);
    SetTimer(w.wnd, TIMER_FRAMES, 100, NULL);
    SetTimer(w.wnd, TIMER_REFRESH, w.period_ms, NULL);
    refresh();
    fprintf(stderr, DBGWIN_LOG_PREFIX "on: refresh every %u ms; %d map functions, %d guest names (%s)\n",
            w.period_ms, recomp_symbols_count(w.sym), recomp_symbols_name_count(w.sym), w.load_note);
    fflush(stderr);

    if (s_close)
        PostMessageA(w.wnd, WM_CLOSE, 0, 0);
    while (GetMessageA(&m, NULL, 0, 0) > 0) {
        /* F12 reaches the focused child (the text), not the window. */
        if (m.message == WM_KEYDOWN && m.wParam == VK_F12) {
            request_snapshot();
            continue;
        }
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }
    if (w.mono)
        DeleteObject(w.mono);
    recomp_symbols_free(w.sym);
    free(w.buf);
    free(w.fib);
    free(w.thr);
    memset(&w, 0, sizeof w);
    return 0;
}

static DWORD WINAPI window_main(LPVOID unused)
{
    DWORD r = window_run();

    (void)unused;
    InterlockedExchange(&s_started, 0);
    return r;
}

void xbox_DebugWindowStart(void)
{
    HANDLE h;

    if (!xbox_DebugWindowWanted() || InterlockedCompareExchange(&s_started, 1, 0) != 0)
        return;
    s_asked = 1;
    InterlockedExchange(&s_close, 0);
    h = CreateThread(NULL, 0, window_main, NULL, 0, NULL);
    if (h)
        CloseHandle(h);
    else
        InterlockedExchange(&s_started, 0);
}

void xbox_DebugWindowFollow(void)
{
    int want = xbox_DebugWindowWanted(), i;

    if (want == s_asked)
        return;
    s_asked = want;
    if (want) {
        for (i = 0; s_started && i < 300; i++)
            Sleep(10);
        xbox_DebugWindowStart();
    } else if (s_started) {
        HWND wnd;
        InterlockedExchange(&s_close, 1);
        wnd = w.wnd;
        if (wnd)
            PostMessageA(wnd, WM_CLOSE, 0, 0);
    }
}

#else /* !_WIN32 */

/* No window off Windows: the registry stays as RECOMP_SNAPSHOT sets it. */
int xbox_DebugWindowWanted(void)
{
    return 0;
}

void xbox_DebugWindowStart(void)
{
}

void xbox_DebugWindowFollow(void)
{
}

#endif
