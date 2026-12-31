/*
 * The settings window's Controller page (launcher_pad.h).
 *
 * Controller detection and the per-model button layouts come from the input
 * layer (pad_host.h: SDL3's gamepad database, or XInput); this page only
 * chooses the layer and player 1, shows what is connected, and remaps the
 * Xbox controls onto the controller's positional controls (input_map.h), by
 * list or by pressing the control. Everything is saved as names in the
 * [controller] section of the settings file.
 */
#include "launcher_pad.h"
#include "launcher_model.h"
#include "pad_host.h"
#include "input_map.h"
#include "xinput_xbox.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ID_PAD_API     300
#define ID_PAD_PLAYER1 301
#define ID_PAD_LIST    302
#define ID_PAD_RESET   303
#define ID_PAD_STATUS  304
#define ID_PAD_COMBO   320     /* + control */
#define ID_PAD_BIND    340     /* + control */
#define ID_PAD_LSTICK  360
#define ID_PAD_RSTICK  361
#define ID_PAD_DZL     362
#define ID_PAD_DZR     363
#define ID_PAD_TRIG    364
#define TIMER_PAD_LIST    7
#define TIMER_PAD_CAPTURE 8

/* What the player sees for each Xbox control, in InputControl order. */
static const char *const k_control_label[INPUT_PAD_CONTROL_COUNT] = {
    "D-pad up", "D-pad down", "D-pad left", "D-pad right",
    "Start", "Back", "Left stick click", "Right stick click",
    "A", "B", "X", "Y", "Black", "White", "Left trigger", "Right trigger",
};
/* And for each physical control, in InputSource order: Xbox / PlayStation names. */
static const char *const k_source_label[INPUT_SRC_COUNT] = {
    "(none)",
    "A / Cross", "B / Circle", "X / Square", "Y / Triangle",
    "Back / Select / Share", "Guide / PS / Home", "Start / Options",
    "Left stick click (L3)", "Right stick click (R3)",
    "Left bumper (LB / L1)", "Right bumper (RB / R1)",
    "D-pad up", "D-pad down", "D-pad left", "D-pad right",
    "Misc (Share / Capture)", "Touchpad",
    "Paddle 1", "Paddle 2", "Paddle 3", "Paddle 4",
    "Left trigger (LT / L2)", "Right trigger (RT / R2)",
    "Left stick up", "Left stick down", "Left stick left", "Left stick right",
    "Right stick up", "Right stick down", "Right stick left", "Right stick right",
};
static const char *const k_stick_label[3] = { "Left stick", "Right stick", "(none)" };
static const char *const k_stick_value[3] = { "left", "right", "none" };
static const int k_deadzones[] = { 0, 5, 10, 15, 20, 25, 30 };
static const int k_triggers[] = { 0, 5, 10, 15, 20 };

static InputPadMap s_map;
static int s_api;                       /* PAD_API_* */
static char s_player1[96];
static HWND s_ctl[128];
static int s_nctl;
static HWND s_api_cb, s_player_cb, s_list, s_status, s_combo[INPUT_PAD_CONTROL_COUNT];
static HWND s_lstick, s_rstick, s_dzl, s_dzr, s_trig;
static int s_capturing = -1;            /* the control being bound by a press */
static DWORD s_capture_start;
static char s_last_list[4][128];

static void read_ini(const char *ini)
{
    char v[96], key[48];
    int i;

    xbox_InputMap_PadMapDefaults(&s_map);
    s_map.deadzone_left = s_map.deadzone_right = 10;
    s_api = PAD_API_AUTO;
    s_player1[0] = 0;
    if (ini && *ini) {
        GetPrivateProfileStringA("controller", "api", "auto", v, sizeof v, ini);
        s_api = !_stricmp(v, "xinput") ? PAD_API_XINPUT : PAD_API_AUTO;
        GetPrivateProfileStringA("controller", "player1", "", s_player1, sizeof s_player1, ini);
        for (i = 0; i < INPUT_PAD_CONTROL_COUNT; i++) {
            int s;
            snprintf(key, sizeof key, "map_%s", xbox_InputMap_ControlName(i));
            GetPrivateProfileStringA("controller", key, "", v, sizeof v, ini);
            if (v[0] && (s = xbox_InputMap_SourceFromName(v)) >= 0)
                s_map.source[i] = (uint8_t)s;
        }
        for (i = 0; i < 2; i++) {
            int k;
            GetPrivateProfileStringA("controller", i ? "right_stick" : "left_stick", "", v, sizeof v, ini);
            for (k = 0; k < 3; k++)
                if (v[0] && !_stricmp(v, k_stick_value[k])) {
                    if (i) s_map.right_stick = (uint8_t)k; else s_map.left_stick = (uint8_t)k;
                }
        }
        s_map.deadzone_left = (uint8_t)GetPrivateProfileIntA("controller", "deadzone_left", s_map.deadzone_left, ini);
        s_map.deadzone_right = (uint8_t)GetPrivateProfileIntA("controller", "deadzone_right", s_map.deadzone_right, ini);
        s_map.trigger_threshold = (uint8_t)GetPrivateProfileIntA("controller", "trigger_threshold",
                                                                 s_map.trigger_threshold, ini);
    }
    if (!xbox_PadHostHasSdl())
        s_api = PAD_API_XINPUT;
}

void launcher_pad_load(const char *ini)
{
    read_ini(ini);
    xbox_PadHostStart(s_api, s_player1);
}

/* Rows: layer, player 1, the list (3 rows), a heading, 8 rows of two
 * controls, sticks, deadzones, threshold + reset, status. */
int launcher_pad_height(int width, int dpi)
{
    (void)width;
    return MulDiv(30, dpi, 96) * 17;
}

static HWND add(HWND parent, HFONT font, const char *cls, const char *text, DWORD style,
                int x, int y, int w, int h, int id)
{
    HWND c = CreateWindowA(cls, text, WS_CHILD | style, x, y, w, h, parent,
                           (HMENU)(INT_PTR)id, GetModuleHandleA(NULL), NULL);
    SendMessageA(c, WM_SETFONT, (WPARAM)font, TRUE);
    if (s_nctl < (int)(sizeof s_ctl / sizeof s_ctl[0]))
        s_ctl[s_nctl++] = c;
    return c;
}

static HWND add_combo(HWND parent, HFONT font, int x, int y, int w, int id, int dpi)
{
    return add(parent, font, "COMBOBOX", "", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST,
               x, y, w, MulDiv(320, dpi, 96), id);
}

static void fill_source_combo(HWND cb, int sel)
{
    int i;
    for (i = 0; i < INPUT_SRC_COUNT; i++)
        SendMessageA(cb, CB_ADDSTRING, 0, (LPARAM)k_source_label[i]);
    SendMessageA(cb, CB_SETCURSEL, sel, 0);
}

static int index_of(const int *vals, int n, int v)
{
    int i, best = 0;
    for (i = 0; i < n; i++)
        if (abs(vals[i] - v) < abs(vals[best] - v))
            best = i;
    return best;
}

static void fill_percent(HWND cb, const int *vals, int n, int v)
{
    char t[16];
    int i;
    for (i = 0; i < n; i++) {
        snprintf(t, sizeof t, "%d%%", vals[i]);
        SendMessageA(cb, CB_ADDSTRING, 0, (LPARAM)t);
    }
    SendMessageA(cb, CB_SETCURSEL, index_of(vals, n, v), 0);
}

static void set_map_controls(void)
{
    int i;
    for (i = 0; i < INPUT_PAD_CONTROL_COUNT; i++)
        SendMessageA(s_combo[i], CB_SETCURSEL, s_map.source[i], 0);
    SendMessageA(s_lstick, CB_SETCURSEL, s_map.left_stick, 0);
    SendMessageA(s_rstick, CB_SETCURSEL, s_map.right_stick, 0);
    SendMessageA(s_dzl, CB_SETCURSEL, index_of(k_deadzones, 7, s_map.deadzone_left), 0);
    SendMessageA(s_dzr, CB_SETCURSEL, index_of(k_deadzones, 7, s_map.deadzone_right), 0);
    SendMessageA(s_trig, CB_SETCURSEL, index_of(k_triggers, 5, s_map.trigger_threshold), 0);
}

/* The connected controllers, and the player 1 choices (kept by name). */
static void refresh_list(void)
{
    char names[4][128], cur[96] = "";
    int n = xbox_PadHostList(&names[0][0], sizeof names[0], 4), i;

    if (n == 0) {
        snprintf(names[0], sizeof names[0], "%s", "No controller found (the keyboard is player 1)");
        n = 1;
    }
    {
        /* Rebuilt only when the set changed: the player 1 list is open to
         * the user meanwhile. */
        char now[4][128];
        memset(now, 0, sizeof now);
        for (i = 0; i < n; i++)
            snprintf(now[i], sizeof now[i], "%s", names[i]);
        if (!memcmp(now, s_last_list, sizeof now))
            return;
        memcpy(s_last_list, now, sizeof now);
    }
    SendMessageA(s_list, LB_RESETCONTENT, 0, 0);
    for (i = 0; i < n; i++)
        SendMessageA(s_list, LB_ADDSTRING, 0, (LPARAM)names[i]);
    /* Player 1: "first connected", then each controller's name. */
    {
        int sel = (int)SendMessageA(s_player_cb, CB_GETCURSEL, 0, 0);
        if (sel > 0)
            SendMessageA(s_player_cb, CB_GETLBTEXT, sel, (LPARAM)cur);
        else if (sel < 0)
            snprintf(cur, sizeof cur, "%s", s_player1);
    }
    SendMessageA(s_player_cb, CB_RESETCONTENT, 0, 0);
    SendMessageA(s_player_cb, CB_ADDSTRING, 0, (LPARAM)"The first one connected");
    SendMessageA(s_player_cb, CB_SETCURSEL, 0, 0);
    for (i = 0; i < n; i++) {
        /* "1: Name (SDL)" -> "Name" */
        char nm[96], *p = strchr(names[i], ':'), *q;
        if (!p)
            continue;
        snprintf(nm, sizeof nm, "%s", p + 2);
        if ((q = strrchr(nm, '(')) != NULL && q > nm)
            q[-1] = 0;
        SendMessageA(s_player_cb, CB_ADDSTRING, 0, (LPARAM)nm);
        if (cur[0] && !strcmp(cur, nm))
            SendMessageA(s_player_cb, CB_SETCURSEL, i + 1, 0);
    }
    if (cur[0] && SendMessageA(s_player_cb, CB_GETCURSEL, 0, 0) == 0
        && SendMessageA(s_player_cb, CB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)cur) == CB_ERR) {
        /* Saved but not connected now: keep it as a choice. */
        int k = (int)SendMessageA(s_player_cb, CB_ADDSTRING, 0, (LPARAM)cur);
        SendMessageA(s_player_cb, CB_SETCURSEL, k, 0);
    }
}

void launcher_pad_create(HWND parent, HFONT font, int x, int y, int width, int dpi)
{
    int rh = MulDiv(30, dpi, 96), pad = MulDiv(8, dpi, 96), lw = MulDiv(130, dpi, 96);
    int col = (width - pad) / 2, clw = MulDiv(108, dpi, 96), bw = MulDiv(44, dpi, 96);
    int ccw = col - clw - bw - pad, row = y, i;
    HWND w;

    add(parent, font, "STATIC", "Controller API", SS_LEFT, x, row + 4, lw, rh, 0);
    s_api_cb = add_combo(parent, font, x + lw, row, width - lw, ID_PAD_API, dpi);
    if (xbox_PadHostHasSdl())
        SendMessageA(s_api_cb, CB_ADDSTRING, 0,
                     (LPARAM)"Auto - SDL3 (Xbox, PlayStation, Switch, generic)");
    SendMessageA(s_api_cb, CB_ADDSTRING, 0, (LPARAM)"XInput only (Xbox pads)");
    SendMessageA(s_api_cb, CB_SETCURSEL, xbox_PadHostHasSdl() ? (s_api == PAD_API_XINPUT) : 0, 0);
    row += rh;
    add(parent, font, "STATIC", "Player 1", SS_LEFT, x, row + 4, lw, rh, 0);
    s_player_cb = add_combo(parent, font, x + lw, row, width - lw, ID_PAD_PLAYER1, dpi);
    row += rh;
    add(parent, font, "STATIC", "Connected", SS_LEFT, x, row + 4, lw, rh, 0);
    s_list = add(parent, font, "LISTBOX", "", WS_BORDER | LBS_NOSEL | WS_VSCROLL,
                 x + lw, row, width - lw, rh * 2 + pad, ID_PAD_LIST);
    row += rh * 2 + pad * 2;
    w = add(parent, font, "STATIC",
            "Xbox control <- your controller's control (Set: press it on the controller)",
            SS_LEFT, x, row + 4, width, rh, 0);
    (void)w;
    row += rh;
    for (i = 0; i < INPUT_PAD_CONTROL_COUNT; i++) {
        int cx = x + (i / 8) * (col + pad), cy = row + (i % 8) * rh;
        add(parent, font, "STATIC", k_control_label[i], SS_LEFT, cx, cy + 4, clw, rh, 0);
        s_combo[i] = add_combo(parent, font, cx + clw, cy, ccw, ID_PAD_COMBO + i, dpi);
        fill_source_combo(s_combo[i], s_map.source[i]);
        add(parent, font, "BUTTON", "Set", WS_TABSTOP, cx + clw + ccw + pad / 2, cy, bw, rh - pad / 2,
            ID_PAD_BIND + i);
    }
    row += 8 * rh;
    add(parent, font, "STATIC", "Xbox left stick", SS_LEFT, x, row + 4, clw, rh, 0);
    s_lstick = add_combo(parent, font, x + clw, row, ccw, ID_PAD_LSTICK, dpi);
    add(parent, font, "STATIC", "Xbox right stick", SS_LEFT, x + col + pad, row + 4, clw, rh, 0);
    s_rstick = add_combo(parent, font, x + col + pad + clw, row, ccw, ID_PAD_RSTICK, dpi);
    for (i = 0; i < 3; i++) {
        SendMessageA(s_lstick, CB_ADDSTRING, 0, (LPARAM)k_stick_label[i]);
        SendMessageA(s_rstick, CB_ADDSTRING, 0, (LPARAM)k_stick_label[i]);
    }
    row += rh;
    add(parent, font, "STATIC", "Left deadzone", SS_LEFT, x, row + 4, clw, rh, 0);
    s_dzl = add_combo(parent, font, x + clw, row, ccw, ID_PAD_DZL, dpi);
    fill_percent(s_dzl, k_deadzones, 7, s_map.deadzone_left);
    add(parent, font, "STATIC", "Right deadzone", SS_LEFT, x + col + pad, row + 4, clw, rh, 0);
    s_dzr = add_combo(parent, font, x + col + pad + clw, row, ccw, ID_PAD_DZR, dpi);
    fill_percent(s_dzr, k_deadzones, 7, s_map.deadzone_right);
    row += rh;
    add(parent, font, "STATIC", "Trigger threshold", SS_LEFT, x, row + 4, clw, rh, 0);
    s_trig = add_combo(parent, font, x + clw, row, ccw, ID_PAD_TRIG, dpi);
    fill_percent(s_trig, k_triggers, 5, s_map.trigger_threshold);
    add(parent, font, "BUTTON", "Reset to defaults", WS_TABSTOP, x + col + pad + clw, row,
        ccw + bw, rh - pad / 2, ID_PAD_RESET);
    row += rh;
    s_status = add(parent, font, "STATIC", "", SS_LEFT, x, row + 4, width, rh, ID_PAD_STATUS);
    set_map_controls();
    refresh_list();
    SetTimer(parent, TIMER_PAD_LIST, 1000, NULL);
}

void launcher_pad_show(int show)
{
    int i;
    for (i = 0; i < s_nctl; i++)
        ShowWindow(s_ctl[i], show ? SW_SHOW : SW_HIDE);
}

static void capture_end(HWND hwnd, const char *msg)
{
    KillTimer(hwnd, TIMER_PAD_CAPTURE);
    s_capturing = -1;
    SetWindowTextA(s_status, msg);
}

int launcher_pad_command(HWND hwnd, WPARAM wp, LPARAM lp)
{
    int id = LOWORD(wp);
    (void)lp;
    if (id == ID_PAD_API && HIWORD(wp) == CBN_SELCHANGE) {
        int sel = (int)SendMessageA(s_api_cb, CB_GETCURSEL, 0, 0);
        s_api = (!xbox_PadHostHasSdl() || sel == 1) ? PAD_API_XINPUT : PAD_API_AUTO;
        xbox_PadHostStart(s_api, s_player1);
        memset(s_last_list, 0, sizeof s_last_list);
        return 1;
    }
    if (id >= ID_PAD_BIND && id < ID_PAD_BIND + INPUT_PAD_CONTROL_COUNT && HIWORD(wp) == BN_CLICKED) {
        char t[128];
        s_capturing = id - ID_PAD_BIND;
        s_capture_start = GetTickCount();
        xbox_PadHostCaptureBegin();
        snprintf(t, sizeof t, "Press the control for \"%s\" on the controller (5 s)...",
                 k_control_label[s_capturing]);
        SetWindowTextA(s_status, t);
        SetTimer(hwnd, TIMER_PAD_CAPTURE, 30, NULL);
        return 1;
    }
    if (id == ID_PAD_RESET && HIWORD(wp) == BN_CLICKED) {
        xbox_InputMap_PadMapDefaults(&s_map);
        s_map.deadzone_left = s_map.deadzone_right = 10;
        set_map_controls();
        SetWindowTextA(s_status, "Mapping reset to the controller's own layout.");
        return 1;
    }
    return id >= ID_PAD_API && id <= ID_PAD_TRIG;
}

int launcher_pad_timer(HWND hwnd, WPARAM id)
{
    if (id == TIMER_PAD_LIST) {
        refresh_list();
        return 1;
    }
    if (id == TIMER_PAD_CAPTURE) {
        int src;
        if (s_capturing < 0) {
            KillTimer(hwnd, TIMER_PAD_CAPTURE);
        } else if (xbox_PadHostCapturePoll(&src)) {
            char t[160];
            SendMessageA(s_combo[s_capturing], CB_SETCURSEL, src, 0);
            snprintf(t, sizeof t, "%s <- %s", k_control_label[s_capturing], k_source_label[src]);
            capture_end(hwnd, t);
        } else if (GetTickCount() - s_capture_start > 5000) {
            capture_end(hwnd, "Nothing pressed: the binding is unchanged.");
        }
        return 1;
    }
    return 0;
}

static void write_ini(const char *ini)
{
    char key[48], v[16];
    int i;

    WritePrivateProfileStringA("controller", "api", s_api == PAD_API_XINPUT ? "xinput" : "auto", ini);
    WritePrivateProfileStringA("controller", "player1", s_player1, ini);
    for (i = 0; i < INPUT_PAD_CONTROL_COUNT; i++) {
        snprintf(key, sizeof key, "map_%s", xbox_InputMap_ControlName(i));
        WritePrivateProfileStringA("controller", key, xbox_InputMap_SourceName(s_map.source[i]), ini);
    }
    WritePrivateProfileStringA("controller", "left_stick", k_stick_value[s_map.left_stick % 3], ini);
    WritePrivateProfileStringA("controller", "right_stick", k_stick_value[s_map.right_stick % 3], ini);
    snprintf(v, sizeof v, "%d", s_map.deadzone_left);
    WritePrivateProfileStringA("controller", "deadzone_left", v, ini);
    snprintf(v, sizeof v, "%d", s_map.deadzone_right);
    WritePrivateProfileStringA("controller", "deadzone_right", v, ini);
    snprintf(v, sizeof v, "%d", s_map.trigger_threshold);
    WritePrivateProfileStringA("controller", "trigger_threshold", v, ini);
}

void launcher_pad_save(const char *ini)
{
    int i, sel;

    if (!s_api_cb)
        return;
    for (i = 0; i < INPUT_PAD_CONTROL_COUNT; i++) {
        sel = (int)SendMessageA(s_combo[i], CB_GETCURSEL, 0, 0);
        if (sel >= 0)
            s_map.source[i] = (uint8_t)sel;
    }
    s_map.left_stick = (uint8_t)SendMessageA(s_lstick, CB_GETCURSEL, 0, 0);
    s_map.right_stick = (uint8_t)SendMessageA(s_rstick, CB_GETCURSEL, 0, 0);
    s_map.deadzone_left = (uint8_t)k_deadzones[SendMessageA(s_dzl, CB_GETCURSEL, 0, 0)];
    s_map.deadzone_right = (uint8_t)k_deadzones[SendMessageA(s_dzr, CB_GETCURSEL, 0, 0)];
    s_map.trigger_threshold = (uint8_t)k_triggers[SendMessageA(s_trig, CB_GETCURSEL, 0, 0)];
    sel = (int)SendMessageA(s_player_cb, CB_GETCURSEL, 0, 0);
    s_player1[0] = 0;
    if (sel > 0)
        SendMessageA(s_player_cb, CB_GETLBTEXT, sel, (LPARAM)s_player1);
    write_ini(ini);
}

/* ---- the page while the title runs (launcher_model.h) --------------------- */

enum { ROW_API, ROW_PLAYER1, ROW_MAP, ROW_LSTICK = ROW_MAP + INPUT_PAD_CONTROL_COUNT, ROW_RSTICK,
       ROW_DZL, ROW_DZR, ROW_TRIG, ROW_COUNT };
static char s_model_ini[MAX_PATH];

void launcher_pad_model_load(const char *ini)
{
    snprintf(s_model_ini, sizeof s_model_ini, "%s", ini);
    read_ini(ini);
}

int launcher_pad_model_rows(void) { return ROW_COUNT; }

const char *launcher_pad_model_label(int row)
{
    static const char *const after[] = { "Xbox left stick", "Xbox right stick", "Left deadzone",
                                         "Right deadzone", "Trigger threshold" };
    return row == ROW_API ? "Controller API" : row == ROW_PLAYER1 ? "Player 1"
         : row < ROW_LSTICK ? k_control_label[row - ROW_MAP] : after[row - ROW_LSTICK];
}

const char *launcher_pad_model_value(int row)
{
    static char v[16];

    switch (row) {
    case ROW_API:
        return s_api == PAD_API_XINPUT ? "XInput only (Xbox pads)" : "Auto - SDL3 (all controllers)";
    case ROW_PLAYER1: return s_player1[0] ? s_player1 : "The first one connected";
    case ROW_LSTICK:  return k_stick_label[s_map.left_stick % 3];
    case ROW_RSTICK:  return k_stick_label[s_map.right_stick % 3];
    case ROW_DZL:     snprintf(v, sizeof v, "%d%%", s_map.deadzone_left); return v;
    case ROW_DZR:     snprintf(v, sizeof v, "%d%%", s_map.deadzone_right); return v;
    case ROW_TRIG:    snprintf(v, sizeof v, "%d%%", s_map.trigger_threshold); return v;
    }
    return k_source_label[s_map.source[row - ROW_MAP]];
}

int launcher_pad_model_enabled(int row)
{
    return row != ROW_API || xbox_PadHostHasSdl();
}

static void model_changed(void)
{
    write_ini(s_model_ini);
    xbox_InputReloadSettings();
}

static uint8_t step_percent(const int *vals, int n, int v, int by)
{
    return (uint8_t)vals[(index_of(vals, n, v) + by + n) % n];
}

/* "1: Name (SDL)" -> "Name"; 0 when there is none in it. */
static int pad_name(const char *listed, char *out, size_t size)
{
    const char *p = strchr(listed, ':');
    char *q;
    if (!p || !p[1])
        return 0;
    snprintf(out, size, "%s", p + 2);
    if ((q = strrchr(out, '(')) != NULL && q > out)
        q[-1] = 0;
    return out[0] != 0;
}

/* The first one connected, each connected one, and round again. */
static void step_player1(int by)
{
    char list[4][128], names[5][96];
    int n = xbox_PadHostList(&list[0][0], sizeof list[0], 4), count = 1, at = 0, i;

    names[0][0] = 0;
    for (i = 0; i < n; i++)
        if (pad_name(list[i], names[count], sizeof names[0])) {
            if (!strcmp(names[count], s_player1))
                at = count;
            count++;
        }
    snprintf(s_player1, sizeof s_player1, "%s", names[(at + by + count) % count]);
}

void launcher_pad_model_step(int row, int by)
{
    switch (row) {
    case ROW_API:
        if (!xbox_PadHostHasSdl())
            return;
        s_api = s_api == PAD_API_XINPUT ? PAD_API_AUTO : PAD_API_XINPUT;
        break;
    case ROW_PLAYER1: step_player1(by); break;
    case ROW_LSTICK:  s_map.left_stick = (uint8_t)((s_map.left_stick + by + 3) % 3); break;
    case ROW_RSTICK:  s_map.right_stick = (uint8_t)((s_map.right_stick + by + 3) % 3); break;
    case ROW_DZL:     s_map.deadzone_left = step_percent(k_deadzones, 7, s_map.deadzone_left, by); break;
    case ROW_DZR:     s_map.deadzone_right = step_percent(k_deadzones, 7, s_map.deadzone_right, by); break;
    case ROW_TRIG:    s_map.trigger_threshold = step_percent(k_triggers, 5, s_map.trigger_threshold, by); break;
    default:
        s_map.source[row - ROW_MAP] =
            (uint8_t)((s_map.source[row - ROW_MAP] + by + INPUT_SRC_COUNT) % INPUT_SRC_COUNT);
    }
    model_changed();
}

int launcher_pad_model_capture_row(int row)
{
    return row >= ROW_MAP && row < ROW_LSTICK;
}

int launcher_pad_model_capture(int row)
{
    if (!launcher_pad_model_capture_row(row))
        return 0;
    xbox_PadHostCaptureBegin();
    return 1;
}

int launcher_pad_model_captured(int row)
{
    int src;
    if (!xbox_PadHostCapturePoll(&src))
        return 0;
    s_map.source[row - ROW_MAP] = (uint8_t)src;
    model_changed();
    return 1;
}

void launcher_pad_model_default(void)
{
    xbox_InputMap_PadMapDefaults(&s_map);
    s_map.deadzone_left = s_map.deadzone_right = 10;
    s_api = xbox_PadHostHasSdl() ? PAD_API_AUTO : PAD_API_XINPUT;
    s_player1[0] = 0;
    model_changed();
}
