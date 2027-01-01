/*
 * The settings menu over the running title (settings_menu.h).
 *
 * The settings are the start window's (launcher_model.h). This file holds what
 * is on screen and what the pad does with it, and draws it with GDI into a
 * bitmap when something changed. The title's pad thread and the presenting
 * thread meet under one lock.
 */
#include "settings_menu.h"
#include "launcher_model.h"
#include "xinput_xbox.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PAGE_CONTROLS = MODEL_DIAG, PAGE_DIAGNOSTICS, PAGE_FILES, PAGES };
static const char *const s_page_name[PAGES] = {
    "System", "Graphics", "Audio", "Controls", "Diagnostics", "Files",
};

/* The pad as the menu reads it. */
enum { K_UP = 1, K_DOWN = 2, K_LEFT = 4, K_RIGHT = 8, K_OK = 16, K_BACK = 32, K_DEFAULT = 64,
       K_PREV = 128, K_NEXT = 256, K_ARROWS = 15 };

enum { ASK_NOTHING, ASK_DEFAULT, ASK_RESTART };

#define ROWS_MAX       64
#define REPEAT_FIRST   400          /* ms a direction is held before it repeats */
#define REPEAT_NEXT    110
#define APPLY_AFTER    500          /* ms without a further step: a resolution on the
                                       way to another one is not made */
#define CAPTURE_FOR    5000

static CRITICAL_SECTION s_lock;
static volatile LONG s_lock_state;  /* 0 none, 1 being made, 2 there */
static volatile LONG s_open;        /* 1 open, 2 closed and waiting for the buttons to be up */
static volatile LONG s_restart;

static int s_can_save, s_page, s_row[PAGES], s_top[PAGES], s_ask, s_answer;
static int s_changed;               /* chosen, not yet handed to the title ... */
static DWORD s_changed_at;          /* ... since */
static int s_capture = -1;          /* the control being set by a press */
static DWORD s_capture_at;
static int s_picking;               /* a file or folder window is up */
static int s_wait_rest;             /* nothing counts until every button is up */
static unsigned s_held;
static DWORD s_held_at, s_repeat_at;
static char s_message[400];         /* over the row's own explanation */
static char s_asked_for[400];       /* the waiting settings "Later" was said to */
static int s_visible = 10;          /* rows on the screen, from the last drawing */

static int s_dirty = 1;
static unsigned s_number;
static HDC s_dc;
static HBITMAP s_bmp;
static uint32_t *s_bits;
static int s_w, s_h, s_client_w, s_client_h;
static HFONT s_font_title, s_font, s_font_small;

static void lock(void)
{
    if (InterlockedCompareExchange(&s_lock_state, 1, 0) == 0) {
        InitializeCriticalSection(&s_lock);
        InterlockedExchange(&s_lock_state, 2);
    }
    while (s_lock_state != 2)
        Sleep(0);
    EnterCriticalSection(&s_lock);
}

static void unlock(void)
{
    LeaveCriticalSection(&s_lock);
}

/* ---- the rows ------------------------------------------------------------ */

typedef struct {
    const char *label, *value;
    int enabled;                    /* can be selected and changed */
    int waits;                      /* chosen, and the title has it after a restart */
    int path;                       /* a path: cut in the middle */
} Row;

/* The settings' ids on a page of the model, or -1 for the other two pages. */
static int model_page(int page)
{
    return page < PAGE_CONTROLS ? page : page == PAGE_DIAGNOSTICS ? MODEL_DIAG : -1;
}

static int rows_of(int page, int *ids)
{
    int on, waits;

    if (model_page(page) >= 0)
        return launcher_model_rows(model_page(page), ids, ROWS_MAX);
    if (page == PAGE_CONTROLS)
        return launcher_pad_model_rows();
    return launcher_path_count() + (launcher_import_model(&on, &waits) != NULL);
}

static Row row_at(int page, const int *ids, int r)
{
    const char *why;
    Row row;

    memset(&row, 0, sizeof row);
    row.enabled = 1;
    if (model_page(page) >= 0) {
        row.label = launcher_model_label(ids[r]);
        row.value = launcher_model_instead(ids[r], &why);
        if (!row.value)
            row.value = launcher_model_name(ids[r], launcher_model_sel(ids[r]));
        row.enabled = launcher_model_enabled(ids[r]);
        row.waits = launcher_model_waits(ids[r]);
    } else if (page == PAGE_CONTROLS) {
        row.label = launcher_pad_model_label(r);
        row.value = r == s_capture ? "Press it on the controller..." : launcher_pad_model_value(r);
        row.enabled = launcher_pad_model_enabled(r);
    } else if (r < launcher_path_count()) {
        row.label = launcher_path_label(r);
        row.value = launcher_path_value(r);
        if (!row.value[0])
            row.value = "(not set)";
        row.waits = launcher_path_waits(r);
        row.path = 1;
    } else {
        int on = 0;
        row.label = launcher_import_model(&on, &row.waits);
        if (!row.label)
            row.label = "";
        row.value = on ? "On" : "Off";
    }
    return row;
}

/* What the selected row does, or why it is grey. */
static void explain(int page, const int *ids, int r, char *out, size_t size)
{
    if (s_message[0]) {
        snprintf(out, size, "%s", s_message);
    } else if (model_page(page) >= 0) {
        const int by = launcher_model_blocked_by(ids[r]);
        const char *why;
        if (launcher_model_instead(ids[r], &why))
            snprintf(out, size, "%s", why);
        else if (by >= 0)
            snprintf(out, size, "Has no effect while \"%s\" is \"%s\".", launcher_model_label(by),
                     launcher_model_name(by, launcher_model_sel(by)));
        else if (launcher_model_count(ids[r]) < 2)
            snprintf(out, size, "There is nothing else to choose on this PC.");
        else
            snprintf(out, size, "%s", launcher_model_at_restart(ids[r])
                     ? "Takes effect after the game is restarted." : "Takes effect at once.");
    } else if (page == PAGE_CONTROLS) {
        snprintf(out, size, "%s", launcher_pad_model_capture_row(r)
                 ? "A: press the control you want on the controller. Left and right: choose from the list."
                 : "Takes effect at once.");
    } else if (r < launcher_path_count()) {
        snprintf(out, size, "%s A: choose it in a window. Takes effect after the game is restarted.",
                 launcher_path_hint(r));
    } else {
        snprintf(out, size, "It has saves of its own. Takes effect after the game is restarted.");
    }
}

/* A on this row waits for a control to be pressed, or opens a window to choose a path in. */
static int ok_opens(int page, int r)
{
    return page == PAGE_CONTROLS ? launcher_pad_model_capture_row(r)
                                 : model_page(page) < 0 && r < launcher_path_count();
}

/* The next row that can be selected from `r` on, by steps of `by`, round the
 * ends; `r` itself when there is no other. */
static int next_row(int page, const int *ids, int n, int r, int by)
{
    int k, at = r;
    for (k = 0; k < n; k++) {
        at = (at + by + n) % n;
        if (row_at(page, ids, at).enabled)
            return at;
    }
    return r;
}

/* The selection onto a row that can have it, and into sight. */
static void settle(void)
{
    int ids[ROWS_MAX], n = rows_of(s_page, ids), *r = &s_row[s_page], *top = &s_top[s_page];

    if (*r >= n)
        *r = n - 1;
    if (*r < 0)
        *r = 0;
    if (n && !row_at(s_page, ids, *r).enabled)
        *r = next_row(s_page, ids, n, *r, 1);
    if (*r < *top)
        *top = *r;
    if (*r >= *top + s_visible)
        *top = *r - s_visible + 1;
    if (*top > n - s_visible)
        *top = n - s_visible;
    if (*top < 0)
        *top = 0;
}

/* ---- what the pad does --------------------------------------------------- */

static unsigned keys_of(const XBOX_GAMEPAD *g)
{
    enum { STICK = 18000, PRESSED = 64 };
    unsigned k = 0;

    if ((g->wButtons & XBOX_GAMEPAD_DPAD_UP) || g->sThumbLY > STICK)     k |= K_UP;
    if ((g->wButtons & XBOX_GAMEPAD_DPAD_DOWN) || g->sThumbLY < -STICK)  k |= K_DOWN;
    if ((g->wButtons & XBOX_GAMEPAD_DPAD_LEFT) || g->sThumbLX < -STICK)  k |= K_LEFT;
    if ((g->wButtons & XBOX_GAMEPAD_DPAD_RIGHT) || g->sThumbLX > STICK)  k |= K_RIGHT;
    if (g->bAnalogButtons[XBOX_BUTTON_A] > PRESSED || (g->wButtons & XBOX_GAMEPAD_START)) k |= K_OK;
    if (g->bAnalogButtons[XBOX_BUTTON_B] > PRESSED || (g->wButtons & XBOX_GAMEPAD_BACK))  k |= K_BACK;
    if (g->bAnalogButtons[XBOX_BUTTON_X] > PRESSED) k |= K_DEFAULT;
    if (g->bAnalogButtons[XBOX_BUTTON_WHITE] > PRESSED || g->bAnalogButtons[XBOX_BUTTON_LTRIGGER] > PRESSED)
        k |= K_PREV;
    if (g->bAnalogButtons[XBOX_BUTTON_BLACK] > PRESSED || g->bAnalogButtons[XBOX_BUTTON_RTRIGGER] > PRESSED)
        k |= K_NEXT;
    return k;
}

static void apply_now(void)
{
    if (!s_changed)
        return;
    s_changed = 0;
    launcher_model_apply();
}

static void close_menu(void)
{
    apply_now();
    s_ask = ASK_NOTHING;
    InterlockedExchange(&s_open, 2);
}

/* Closing asks about the restart, once for the same settings. */
static void leave(void)
{
    char waiting[sizeof s_asked_for];

    apply_now();
    if (launcher_model_pending(waiting, sizeof waiting) && strcmp(waiting, s_asked_for)) {
        s_ask = ASK_RESTART;
        s_answer = s_can_save ? 0 : 1;      /* in a race "Later" is the safe one */
        return;
    }
    close_menu();
}

static DWORD WINAPI pick_thread(LPVOID arg)
{
    const int i = (int)(INT_PTR)arg;
    char path[MAX_PATH], error[MAX_PATH + 160] = "";
    HWND owner = GetForegroundWindow();
    DWORD pid = 0;
    int ok;

    GetWindowThreadProcessId(owner, &pid);
    if (pid != GetCurrentProcessId())
        owner = NULL;
    lock();
    snprintf(path, sizeof path, "%s", launcher_path_value(i));
    unlock();
    ok = launcher_path_browse(i, owner, path, sizeof path);
    lock();
    s_message[0] = 0;
    if (ok && !launcher_path_set(i, path, error, sizeof error))
        snprintf(s_message, sizeof s_message, "%s", error);
    s_picking = 0;
    s_dirty = 1;
    unlock();
    return 0;
}

static void files_press(int r, unsigned keys)
{
    int on, waits;

    if (r < launcher_path_count()) {
        HANDLE t;
        if (!(keys & K_OK))
            return;
        t = CreateThread(NULL, 0, pick_thread, (LPVOID)(INT_PTR)r, 0, NULL);
        if (t) {
            CloseHandle(t);
            s_picking = 1;
            snprintf(s_message, sizeof s_message, "Choose it in the window that opened.");
        }
        return;
    }
    if (!launcher_import_model(&on, &waits))
        return;
    if (!launcher_import_model_set(!on, launcher_path_value(1)))
        snprintf(s_message, sizeof s_message, "The saves for it could not be made.");
}

static void answer(unsigned keys)
{
    if (keys & (K_LEFT | K_RIGHT | K_UP | K_DOWN))
        s_answer = !s_answer;
    if (keys & K_BACK) {
        s_ask = ASK_NOTHING;
        return;
    }
    if (!(keys & K_OK))
        return;
    if (s_ask == ASK_RESTART) {
        if (s_answer == 0)
            InterlockedExchange(&s_restart, 1);
        else
            launcher_model_pending(s_asked_for, sizeof s_asked_for);
        close_menu();
        return;
    }
    s_ask = ASK_NOTHING;
    if (s_answer != 0)
        return;
    if (model_page(s_page) >= 0) {
        launcher_model_default(model_page(s_page));
        s_changed = 1;
        apply_now();
    } else if (s_page == PAGE_CONTROLS) {
        launcher_pad_model_default();
    } else {
        int on, waits;
        launcher_path_defaults();
        if (launcher_import_model(&on, &waits) && on)
            launcher_import_model_set(0, "");
    }
}

static void turn_page(int by)
{
    apply_now();
    s_page = (s_page + by + PAGES) % PAGES;
}

static void press(unsigned keys)
{
    int ids[ROWS_MAX], n, r, by;

    s_dirty = 1;
    if (s_ask) {
        answer(keys);
        return;
    }
    s_message[0] = 0;
    if (keys & K_BACK) {
        leave();
        return;
    }
    if (keys & (K_PREV | K_NEXT)) {
        turn_page(keys & K_NEXT ? 1 : -1);
        settle();
        return;
    }
    if (keys & K_DEFAULT) {
        s_ask = ASK_DEFAULT;
        s_answer = 0;
        return;
    }
    n = rows_of(s_page, ids);
    r = s_row[s_page];
    if (keys & (K_UP | K_DOWN)) {
        apply_now();
        s_row[s_page] = next_row(s_page, ids, n, r, keys & K_DOWN ? 1 : -1);
        settle();
        return;
    }
    if (!(keys & (K_OK | K_LEFT | K_RIGHT)) || r >= n || !row_at(s_page, ids, r).enabled)
        return;
    /* Only left and right change a value; A opens what asks for one (ok_opens). */
    if (!(keys & (K_LEFT | K_RIGHT)) && !ok_opens(s_page, r))
        return;
    by = keys & K_LEFT ? -1 : 1;
    if (model_page(s_page) >= 0) {
        const int count = launcher_model_count(ids[r]);
        launcher_model_choose(ids[r], (launcher_model_sel(ids[r]) + by + count) % count);
        s_changed = 1;
        s_changed_at = GetTickCount();
    } else if (s_page == PAGE_CONTROLS) {
        if ((keys & K_OK) && launcher_pad_model_capture(r)) {
            s_capture = r;
            s_capture_at = GetTickCount();
        } else {
            launcher_pad_model_step(r, by);
        }
    } else {
        files_press(r, keys);
    }
    settle();
}

int settings_menu_open(int can_save)
{
    int ok;

    lock();
    ok = s_open != 1 && launcher_model_ready();
    if (ok) {
        s_can_save = can_save;
        s_ask = ASK_NOTHING;
        s_capture = -1;
        s_message[0] = 0;
        s_wait_rest = 1;
        s_held = 0;
        s_dirty = 1;
        settle();
        InterlockedExchange(&s_open, 1);
    }
    unlock();
    return ok;
}

int settings_menu_is_open(void)
{
    return s_open == 1;
}

int settings_menu_restart_wanted(void)
{
    return s_restart && InterlockedExchange(&s_restart, 0);
}

int settings_menu_pad(const struct XBOX_GAMEPAD *pad)
{
    unsigned keys, down;
    DWORD now;

    if (!s_open)
        return 0;
    keys = keys_of(pad);
    now = GetTickCount();
    lock();
    if (s_open == 2) {
        if (!keys)
            InterlockedExchange(&s_open, 0);
        unlock();
        return 1;                       /* this read is still at rest for the title */
    }
    if (s_changed && now - s_changed_at >= APPLY_AFTER) {
        apply_now();
        s_dirty = 1;
    }
    if (launcher_model_look()) {
        snprintf(s_message, sizeof s_message, "This PC cannot do that. The run log says why, if it is on.");
        s_dirty = 1;
    }
    if (s_capture >= 0) {
        if (launcher_pad_model_captured(s_capture) || now - s_capture_at > CAPTURE_FOR) {
            s_capture = -1;
            s_wait_rest = 1;            /* the press was for the binding */
            s_dirty = 1;
        }
    } else if (s_picking) {
        s_wait_rest = 1;
    } else if (s_wait_rest) {
        if (!keys)
            s_wait_rest = 0;
        s_held = 0;
    } else {
        down = keys & ~s_held;
        if (down) {
            s_held_at = now;
            s_repeat_at = now + REPEAT_FIRST;
            press(down);
        } else if ((keys & K_ARROWS) && (LONG)(now - s_repeat_at) >= 0) {
            s_repeat_at = now + REPEAT_NEXT;
            press(keys & K_ARROWS);
        }
        s_held = keys;
    }
    unlock();
    return 1;
}

/* ---- the picture --------------------------------------------------------- */

#define COL_BACK    RGB(16, 20, 28)
#define COL_BAND    RGB(28, 34, 46)
#define COL_ACCENT  RGB(232, 112, 20)
#define COL_SELECT  RGB(52, 66, 92)
#define COL_TEXT    RGB(236, 240, 246)
#define COL_DIM     RGB(158, 168, 184)
#define COL_GREY    RGB(88, 96, 108)
#define COL_WAITS   RGB(255, 190, 70)
#define PANEL_ALPHA 240u

static HFONT font(int px, int heavy)
{
    LOGFONTA lf;
    NONCLIENTMETRICSA ncm;

    memset(&lf, 0, sizeof lf);
    memset(&ncm, 0, sizeof ncm);
    ncm.cbSize = sizeof ncm;
    if (SystemParametersInfoA(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0))
        lf = ncm.lfMessageFont;         /* Tahoma on Windows XP, Segoe UI since */
    lf.lfHeight = -px;
    lf.lfWidth = 0;
    lf.lfWeight = heavy ? FW_BOLD : FW_NORMAL;
    lf.lfQuality = ANTIALIASED_QUALITY; /* no colour fringes: it is blended */
    return CreateFontIndirectA(&lf);
}

static void drop_canvas(void)
{
    if (s_dc) DeleteDC(s_dc);
    if (s_bmp) DeleteObject(s_bmp);
    if (s_font_title) DeleteObject(s_font_title);
    if (s_font) DeleteObject(s_font);
    if (s_font_small) DeleteObject(s_font_small);
    s_dc = NULL;
    s_bmp = NULL;
    s_bits = NULL;
    s_font_title = s_font = s_font_small = NULL;
    s_client_w = s_client_h = 0;
}

/* A length of a 720-line screen. */
static int len(int v)
{
    const int px = MulDiv(v, s_client_h, 720);
    return px > 0 ? px : 1;
}

static int make_canvas(int cw, int ch)
{
    BITMAPINFO bi;

    if (s_bits && cw == s_client_w && ch == s_client_h)
        return 1;
    drop_canvas();
    s_client_w = cw;
    s_client_h = ch;
    s_h = ch * 86 / 100;
    s_w = s_h * 135 / 100;
    if (s_w > cw * 94 / 100)
        s_w = cw * 94 / 100;
    if (s_w < 64 || s_h < 64)
        return 0;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = s_w;
    bi.bmiHeader.biHeight = -s_h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    s_dc = CreateCompatibleDC(NULL);
    if (s_dc)
        s_bmp = CreateDIBSection(s_dc, &bi, DIB_RGB_COLORS, (void **)&s_bits, NULL, 0);
    if (!s_bmp) {
        drop_canvas();
        return 0;
    }
    SelectObject(s_dc, s_bmp);
    SetBkMode(s_dc, TRANSPARENT);
    s_font_title = font(len(26), 1);
    s_font = font(len(17) < 11 ? 11 : len(17), 0);
    s_font_small = font(len(14) < 10 ? 10 : len(14), 0);
    s_dirty = 1;
    return 1;
}

static void fill(int x0, int y0, int x1, int y1, COLORREF c)
{
    RECT r;
    HBRUSH b = CreateSolidBrush(c);
    SetRect(&r, x0, y0, x1, y1);
    FillRect(s_dc, &r, b);
    DeleteObject(b);
}

static void text(HFONT f, COLORREF c, int x0, int y0, int x1, int y1, UINT how, const char *t)
{
    RECT r;
    SetRect(&r, x0, y0, x1, y1);
    SelectObject(s_dc, f);
    SetTextColor(s_dc, c);
    DrawTextA(s_dc, t, -1, &r, DT_NOPREFIX | how);
}

#define ONE_LINE (DT_SINGLELINE | DT_VCENTER)

static void draw_ask(void)
{
    char t[sizeof s_asked_for + 240], waiting[sizeof s_asked_for];
    const char *yes = s_ask == ASK_RESTART ? "Restart now" : "Yes", *no = s_ask == ASK_RESTART ? "Later" : "No";
    const int w = s_w * 74 / 100, h = len(230), x = (s_w - w) / 2, y = (s_h - h) / 2;
    const int bw = len(170), bh = len(36), by = y + h - bh - len(18);
    int k;

    if (s_ask == ASK_RESTART) {
        launcher_model_pending(waiting, sizeof waiting);
        snprintf(t, sizeof t, "Saved. These take effect after the game is restarted:\n%s\n\n%s", waiting,
                 s_can_save ? "Your profile is saved before the restart."
                            : "Any progress since the last save will be lost if you restart now.");
    } else {
        snprintf(t, sizeof t, "Set everything on the page \"%s\" back to its default?", s_page_name[s_page]);
    }
    fill(x - len(2), y - len(2), x + w + len(2), y + h + len(2), COL_ACCENT);
    fill(x, y, x + w, y + h, COL_BAND);
    text(s_font, COL_TEXT, x + len(20), y + len(18), x + w - len(20), by - len(8),
         DT_WORDBREAK | DT_END_ELLIPSIS, t);
    for (k = 0; k < 2; k++) {
        const int bx = x + w / 2 + (k ? len(10) : -len(10) - bw);
        fill(bx, by, bx + bw, by + bh, s_answer == k ? COL_ACCENT : COL_SELECT);
        text(s_font, COL_TEXT, bx, by, bx + bw, by + bh, ONE_LINE | DT_CENTER, k ? no : yes);
    }
}

static void draw(void)
{
    const int pad = len(22), title_h = len(50), tab_h = len(34), row_h = len(30);
    const int help_h = len(50), foot_h = len(32);
    const int list_y = title_h + tab_h + len(10), list_h = s_h - list_y - help_h - foot_h - len(6);
    const int value_x = s_w * 44 / 100, arrow = len(22), mark = len(76);
    int ids[ROWS_MAX], n = rows_of(s_page, ids), k, x;
    char help[600];

    s_visible = list_h / row_h > 0 ? list_h / row_h : 1;
    settle();
    fill(0, 0, s_w, s_h, COL_BACK);
    fill(0, 0, s_w, title_h, COL_BAND);
    fill(0, 0, len(8), title_h, COL_ACCENT);
    text(s_font_title, COL_TEXT, pad, 0, s_w - pad, title_h, ONE_LINE, "PC SETTINGS");

    for (k = 0, x = 0; k < PAGES; k++) {
        const int x1 = s_w * (k + 1) / PAGES;
        if (k == s_page)
            fill(x, title_h, x1, title_h + tab_h, COL_ACCENT);
        text(s_font, k == s_page ? COL_TEXT : COL_DIM, x, title_h, x1, title_h + tab_h,
             ONE_LINE | DT_CENTER | DT_END_ELLIPSIS, s_page_name[k]);
        x = x1;
    }

    for (k = 0; k < s_visible && s_top[s_page] + k < n; k++) {
        const int r = s_top[s_page] + k, y = list_y + k * row_h, on = r == s_row[s_page];
        const Row row = row_at(s_page, ids, r);
        const COLORREF c = !row.enabled ? COL_GREY : on ? COL_TEXT : COL_DIM;
        if (on)
            fill(pad / 2, y, s_w - pad / 2, y + row_h - len(2), COL_SELECT);
        text(s_font, c, pad, y, value_x - len(8), y + row_h - len(2), ONE_LINE | DT_END_ELLIPSIS, row.label);
        text(s_font, c, value_x + arrow, y, s_w - pad - mark - arrow, y + row_h - len(2),
             ONE_LINE | (row.path ? DT_PATH_ELLIPSIS : DT_CENTER | DT_END_ELLIPSIS), row.value);
        if (on && row.enabled && !row.path) {
            text(s_font, COL_ACCENT, value_x, y, value_x + arrow, y + row_h - len(2), ONE_LINE, "<");
            text(s_font, COL_ACCENT, s_w - pad - mark - arrow, y, s_w - pad - mark, y + row_h - len(2),
                 ONE_LINE | DT_RIGHT, ">");
        }
        if (row.waits)
            text(s_font_small, COL_WAITS, s_w - pad - mark + len(6), y, s_w - pad, y + row_h - len(2),
                 ONE_LINE | DT_RIGHT, "restart");
    }
    if (n > s_visible) {
        const int bar = s_visible * row_h, at = bar * s_top[s_page] / n, size = bar * s_visible / n;
        fill(s_w - len(7), list_y, s_w - len(4), list_y + bar, COL_BAND);
        fill(s_w - len(7), list_y + at, s_w - len(4), list_y + at + size, COL_DIM);
    }

    help[0] = 0;
    if (n)
        explain(s_page, ids, s_row[s_page], help, sizeof help);
    text(s_font_small, COL_DIM, pad, s_h - foot_h - help_h, s_w - pad, s_h - foot_h - len(4),
         DT_WORDBREAK | DT_END_ELLIPSIS, help);
    fill(0, s_h - foot_h, s_w, s_h, COL_BAND);
    text(s_font_small, COL_DIM, pad, s_h - foot_h, s_w - pad, s_h, ONE_LINE | DT_CENTER,
         !n || !ok_opens(s_page, s_row[s_page])
             ? "Left / Right  change      X  defaults for this page      LT / RT  page      B  close"
         : s_page == PAGE_CONTROLS
             ? "Left / Right  change      A  press a control      X  defaults for this page      LT / RT  page      B  close"
             : "A  choose      X  defaults for this page      LT / RT  page      B  close");
    if (s_ask)
        draw_ask();
    GdiFlush();
}

/* GDI leaves the alpha at 0: the whole panel gets one, multiplied in. */
static void blend_ready(void)
{
    uint32_t *p = s_bits, *end = s_bits + (size_t)s_w * s_h;
    for (; p < end; p++) {
        const uint32_t rb = ((*p & 0x00FF00FFu) * PANEL_ALPHA >> 8) & 0x00FF00FFu;
        const uint32_t g = ((*p & 0x0000FF00u) * PANEL_ALPHA >> 8) & 0x0000FF00u;
        *p = PANEL_ALPHA << 24 | rb | g;
    }
}

int settings_menu_picture(int client_w, int client_h, SettingsMenuPicture *out)
{
    int ok;

    if (s_open != 1)
        return 0;
    lock();
    ok = s_open == 1 && client_w > 0 && client_h > 0 && make_canvas(client_w, client_h);
    if (ok) {
        if (s_dirty) {
            draw();
            blend_ready();
            s_dirty = 0;
            s_number++;
        }
        out->pixels = s_bits;
        out->width = s_w;
        out->height = s_h;
        out->x = (client_w - s_w) / 2;
        out->y = (client_h - s_h) / 2;
        out->number = s_number;
    }
    unlock();
    return ok;
}
