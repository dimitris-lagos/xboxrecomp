/*
 * The keyboard as a pad on port 0. See keyboard.h.
 *
 * A title that waits on PRESS START is unreachable on a machine with no
 * controller plugged in, which is most machines someone brings this up on.
 * The whole point of a recompilation is to be able to look at the thing
 * running, and a build nobody can press a button in cannot be looked at.
 *
 * Off by default, because a keyboard silently acting as player 1 is
 * surprising when a real pad is what you meant to use. RECOMP_KEYBOARD=1
 * turns it on. It only ever answers for port 0, and is merged on top of a
 * pad connected there (xinput_device.c), so a real controller keeps working.
 *
 * Keys come from the game's window, which only receives them while it has
 * the focus, so typing in another window does not drive the game. Losing
 * the focus releases every key, or a key held across Alt-Tab or Cmd-Tab
 * would stay held for ever.
 */
#include "keyboard.h"
#include "input_map.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Reading this needs no lock. Each entry is written only by the window's
 * thread and read only by the game's poll, one byte at a time, and a press
 * seen a poll late is indistinguishable from one made a poll later. */
static volatile unsigned char s_key_down[256];
static volatile long s_key_presses[256];       /* xbox_FramebufferKeyPresses */

void (*volatile xbox_InputOnKey)(void);

void xbox_InputKeySet(int vk, int down)
{
    if ((unsigned)vk < 256) {
        const int was = s_key_down[vk];
        if (down && !s_key_down[vk])
            s_key_presses[vk]++;
        s_key_down[vk] = down ? 1 : 0;
        if (xbox_InputOnKey && was != (down ? 1 : 0))
            xbox_InputOnKey();
    }
}

int xbox_FramebufferKeyPresses(int vk)
{
    long n;
    if ((unsigned)vk > 255)
        return 0;
    n = s_key_presses[vk];
    s_key_presses[vk] -= n;
    return (int)n;
}

void xbox_InputKeysClear(void)
{
    memset((void *)s_key_down, 0, sizeof s_key_down);
}

int xbox_InputWin32SideVk(int vk, uint32_t lparam)
{
    unsigned scan = (lparam >> 16) & 0xFF;
    int extended = (lparam >> 24) & 1;

    switch (vk) {
    case XBOX_VK_SHIFT:
        /* Right Shift is its own scan code, not an extended key. */
        return scan == 0x36 ? XBOX_VK_RSHIFT : XBOX_VK_LSHIFT;
    case XBOX_VK_CONTROL:
        return extended ? XBOX_VK_RCONTROL : XBOX_VK_LCONTROL;
    case XBOX_VK_MENU:
        return extended ? XBOX_VK_RMENU : XBOX_VK_LMENU;
    }
    return 0;
}

int xbox_InputWin32MouseVk(unsigned msg, uint32_t wparam, int *down)
{
    /* winuser.h's message numbers; no window header here. */
    switch (msg) {
    case 0x0201: *down = 1; return XBOX_VK_LBUTTON;   /* WM_LBUTTONDOWN */
    case 0x0202: *down = 0; return XBOX_VK_LBUTTON;   /* WM_LBUTTONUP */
    case 0x0204: *down = 1; return XBOX_VK_RBUTTON;   /* WM_RBUTTONDOWN */
    case 0x0205: *down = 0; return XBOX_VK_RBUTTON;   /* WM_RBUTTONUP */
    case 0x0207: *down = 1; return XBOX_VK_MBUTTON;   /* WM_MBUTTONDOWN */
    case 0x0208: *down = 0; return XBOX_VK_MBUTTON;   /* WM_MBUTTONUP */
    case 0x020B:                                      /* WM_XBUTTONDOWN */
    case 0x020C:                                      /* WM_XBUTTONUP */
        *down = msg == 0x020B;
        switch (wparam >> 16) {                       /* GET_XBUTTON_WPARAM */
        case 1: return XBOX_VK_XBUTTON1;
        case 2: return XBOX_VK_XBUTTON2;
        }
        return 0;
    }
    return 0;
}

int xbox_FramebufferKeyDown(int vk)
{
    if ((unsigned)vk > 255)
        return 0;
    return s_key_down[vk] != 0;
}

/* The one map, on every host. Z X C V for A B X Y is the usual emulator
 * row. The left thumb is W/S/A/D, because Mac laptops have no numeric
 * keypad and a title may walk on the stick, not the d-pad; keypad 8/2/4/6
 * drive the left stick too. Arrows stay the d-pad: as a stick
 * too they would feed the menus two sources for one press. */
const xbox_key_row xbox_key_map[] = {
    { "Up arrow",        { XBOX_VK_UP },     XBOX_KEY_BUTTON, XBOX_GAMEPAD_DPAD_UP,     0, "D-pad up" },
    { "Down arrow",      { XBOX_VK_DOWN },   XBOX_KEY_BUTTON, XBOX_GAMEPAD_DPAD_DOWN,   0, "D-pad down" },
    { "Left arrow",      { XBOX_VK_LEFT },   XBOX_KEY_BUTTON, XBOX_GAMEPAD_DPAD_LEFT,   0, "D-pad left" },
    { "Right arrow",     { XBOX_VK_RIGHT },  XBOX_KEY_BUTTON, XBOX_GAMEPAD_DPAD_RIGHT,  0, "D-pad right" },
    { "Enter",           { XBOX_VK_RETURN }, XBOX_KEY_BUTTON, XBOX_GAMEPAD_START,       0, "START" },
    { "Backspace",       { XBOX_VK_BACK },   XBOX_KEY_BUTTON, XBOX_GAMEPAD_BACK,        0, "BACK" },
    { "Shift",           { XBOX_VK_SHIFT },  XBOX_KEY_BUTTON, XBOX_GAMEPAD_LEFT_THUMB,  0, "Left stick click" },
    { "Ctrl",            { XBOX_VK_CONTROL },XBOX_KEY_BUTTON, XBOX_GAMEPAD_RIGHT_THUMB, 0, "Right stick click" },
    { "Z",               { 'Z' },            XBOX_KEY_ANALOG, XBOX_BUTTON_A,            0, "A" },
    { "X",               { 'X' },            XBOX_KEY_ANALOG, XBOX_BUTTON_B,            0, "B" },
    { "C",               { 'C' },            XBOX_KEY_ANALOG, XBOX_BUTTON_X,            0, "X" },
    { "V",               { 'V' },            XBOX_KEY_ANALOG, XBOX_BUTTON_Y,            0, "Y" },
    { "Q",               { 'Q' },            XBOX_KEY_ANALOG, XBOX_BUTTON_WHITE,        0, "White" },
    { "E",               { 'E' },            XBOX_KEY_ANALOG, XBOX_BUTTON_BLACK,        0, "Black" },
    { "1",               { '1' },            XBOX_KEY_ANALOG, XBOX_BUTTON_LTRIGGER,     0, "Left trigger" },
    { "3",               { '3' },            XBOX_KEY_ANALOG, XBOX_BUTTON_RTRIGGER,     0, "Right trigger" },
    { "W or keypad 8",   { 'W', XBOX_VK_NUMPAD8 }, XBOX_KEY_AXIS, XBOX_KEY_LY, +1, "Left stick up" },
    { "S or keypad 2",   { 'S', XBOX_VK_NUMPAD2 }, XBOX_KEY_AXIS, XBOX_KEY_LY, -1, "Left stick down" },
    { "A or keypad 4",   { 'A', XBOX_VK_NUMPAD4 }, XBOX_KEY_AXIS, XBOX_KEY_LX, -1, "Left stick left" },
    { "D or keypad 6",   { 'D', XBOX_VK_NUMPAD6 }, XBOX_KEY_AXIS, XBOX_KEY_LX, +1, "Left stick right" },
    { "I",               { 'I' },            XBOX_KEY_AXIS,   XBOX_KEY_RY,             +1, "Right stick up" },
    { "K",               { 'K' },            XBOX_KEY_AXIS,   XBOX_KEY_RY,             -1, "Right stick down" },
    { "J",               { 'J' },            XBOX_KEY_AXIS,   XBOX_KEY_RX,             -1, "Right stick left" },
    { "L",               { 'L' },            XBOX_KEY_AXIS,   XBOX_KEY_RX,             +1, "Right stick right" },
};
const size_t xbox_key_map_count = sizeof xbox_key_map / sizeof xbox_key_map[0];

/* The control a row of the map drives. The digital controls are the
 * wButtons bits in order and the analog ones the bAnalogButtons[] slots
 * (input_map.h), so the row's target says which. */
static int row_control(const xbox_key_row *r)
{
    static const uint8_t axis_control[4][2] = {      /* [axis][sign > 0] */
        [XBOX_KEY_LX] = { INPUT_LSTICK_LEFT, INPUT_LSTICK_RIGHT },
        [XBOX_KEY_LY] = { INPUT_LSTICK_DOWN, INPUT_LSTICK_UP },
        [XBOX_KEY_RX] = { INPUT_RSTICK_LEFT, INPUT_RSTICK_RIGHT },
        [XBOX_KEY_RY] = { INPUT_RSTICK_DOWN, INPUT_RSTICK_UP },
    };
    int bit;

    switch (r->kind) {
    case XBOX_KEY_BUTTON:
        for (bit = 0; bit < 8; bit++)
            if (r->target == 1u << bit)
                return INPUT_DPAD_UP + bit;
        break;
    case XBOX_KEY_ANALOG:
        if (r->target < 8)
            return INPUT_A + r->target;
        break;
    case XBOX_KEY_AXIS:
        if (r->target < 4)
            return axis_control[r->target][r->sign > 0];
        break;
    }
    return -1;
}

void xbox_InputKeyboardBindings(InputBindings *b)
{
    memset(b, 0, sizeof *b);
    /* Full deflection on a diagonal, as this map has always given. */
    b->diagonal = INPUT_DIAGONAL_FULL;
    for (size_t i = 0; i < xbox_key_map_count; i++) {
        const xbox_key_row *r = &xbox_key_map[i];
        int c = row_control(r);
        for (int k = 0; k < 2; k++)
            if (c >= 0 && r->vk[k] && b->count[c] < INPUT_BINDINGS_PER_CONTROL)
                b->key[c][b->count[c]++] = r->vk[k];
    }
}

/* ---- map text ------------------------------------------------------------ */

/* The bindings in force (keyboard.h). Set by the port before the guest
 * runs and read by its polls; the file is put on top at the first poll
 * after either, on the polling thread. */
static InputBindings s_active;
static int s_active_set;
static int s_file_done;

static const char *skip_blank(const char *p)
{
    while (*p == ' ' || *p == '\t')
        p++;
    return p;
}

int xbox_InputKeyboardMapParse(InputBindings *b, const char *text,
                               const char *what)
{
    const char *p = text;
    int line = 0, rejected = 0;

    if (!b || !text)
        return -1;
    if (!what)
        what = "keyboard map";
    while (*p) {
        const char *end = p + strcspn(p, "\r\n");
        const char *eq, *k, *v;
        char name[32], value[256];
        size_t n;
        int control;

        line++;
        k = skip_blank(p);
        /* Next line: one of \r\n, \n or \r ends this one. */
        p = end;
        if (*p == '\r') p++;
        if (*p == '\n') p++;

        if (k >= end || *k == '#' || *k == ';')
            continue;
        eq = memchr(k, '=', (size_t)(end - k));
        if (!eq) {
            fprintf(stderr, "  [KEY] %s line %d: no '='\n", what, line);
            rejected++;
            continue;
        }
        n = (size_t)(eq - k);
        while (n && (k[n - 1] == ' ' || k[n - 1] == '\t'))
            n--;
        if (n == 0 || n >= sizeof name) {
            fprintf(stderr, "  [KEY] %s line %d: no control name\n", what, line);
            rejected++;
            continue;
        }
        memcpy(name, k, n);
        name[n] = 0;

        v = skip_blank(eq + 1);
        n = (size_t)(end - v);
        while (n && (v[n - 1] == ' ' || v[n - 1] == '\t'))
            n--;
        if (n >= sizeof value)
            n = sizeof value - 1;
        memcpy(value, v, n);
        value[n] = 0;

        if (strcmp(name, "diagonal") == 0) {
            /* Letters are ASCII here, as the control names are. */
            if (strcmp(value, "round") == 0 || strcmp(value, "ROUND") == 0)
                b->diagonal = INPUT_DIAGONAL_ROUND;
            else if (strcmp(value, "full") == 0 || strcmp(value, "FULL") == 0)
                b->diagonal = INPUT_DIAGONAL_FULL;
            else {
                fprintf(stderr, "  [KEY] %s line %d: diagonal is full or "
                        "round, not \"%s\"\n", what, line, value);
                rejected++;
            }
            continue;
        }
        control = xbox_InputMap_ControlFromName(name);
        if (control < 0) {
            fprintf(stderr, "  [KEY] %s line %d: no control \"%s\"\n",
                    what, line, name);
            rejected++;
            continue;
        }
        {
            int bad = xbox_InputMap_BindingsParse(b, control, value);
            if (bad > 0) {
                fprintf(stderr, "  [KEY] %s line %d: %d name(s) in \"%s\" "
                        "are not keys\n", what, line, bad, value);
                rejected += bad;
            }
        }
    }
    return rejected;
}

int xbox_InputKeyboardMapLoad(InputBindings *b, const char *path)
{
    static char buf[16384];
    FILE *f;
    size_t n;
    int rc;

    if (!b || !path)
        return -1;
    f = fopen(path, "rb");
    if (!f)
        return -1;
    n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    rc = xbox_InputKeyboardMapParse(b, buf, path);
    return rc;
}

void xbox_InputKeyboardSetBindings(const InputBindings *b)
{
    if (b)
        s_active = *b;
    else
        xbox_InputKeyboardBindings(&s_active);
    s_active_set = 1;
    s_file_done = 0;
}

/* The bindings a poll resolves: the port's or the map, then the file. */
static const InputBindings *active_bindings(void)
{
    if (!s_active_set)
        xbox_InputKeyboardSetBindings(NULL);
    if (!s_file_done) {
        const char *path = getenv("RECOMP_KEYBOARD_MAP");
        s_file_done = 1;
        if (path && *path) {
            int rc = xbox_InputKeyboardMapLoad(&s_active, path);
            if (rc < 0)
                fprintf(stderr, "  [KEY] cannot open map %s\n", path);
            else
                fprintf(stderr, "  [KEY] map %s read, %d name(s) rejected\n",
                        path, rc);
            fflush(stderr);
        }
    }
    return &s_active;
}

void xbox_InputKeyboardGetBindings(InputBindings *out)
{
    *out = *active_bindings();
}

/* ---- the key script ------------------------------------------------------ */

typedef struct {
    unsigned long at_ms, hold_ms;
    uint8_t vk[8];
    uint8_t n;
    int announced;
} KeyStep;

static KeyStep s_steps[XBOX_KEY_SCRIPT_MAX];
static int     s_steps_len = -1;

int xbox_InputKeyScriptParse(const char *text, int *rejected)
{
    const char *p = text ? text : "";
    int bad = 0;

    s_steps_len = 0;
    while (*p && s_steps_len < XBOX_KEY_SCRIPT_MAX) {
        KeyStep st;
        char *end;
        const char *b;

        while (*p == ',' || *p == ' ' || *p == '\r' || *p == '\n' || *p == '\t')
            p++;
        if (!*p)
            break;
        memset(&st, 0, sizeof st);
        st.hold_ms = 150;
        st.at_ms = strtoul(p, &end, 0);
        if (end == p || *end != ':') {
            fprintf(stderr, "  [KEY] script entry without <ms>: at \"%.20s\"\n", p);
            bad++;
            break;
        }
        b = end + 1;
        for (;;) {
            char name[32];
            size_t n = strcspn(b, "+:,\r\n\t ");
            int vk = -1;
            if (n && n < sizeof name) {
                memcpy(name, b, n);
                name[n] = 0;
                vk = xbox_InputMap_KeyFromName(name);
            }
            if (vk < 0) {
                fprintf(stderr, "  [KEY] script: no key \"%.*s\"\n", (int)n, b);
                bad++;
            } else if (st.n < sizeof st.vk) {
                st.vk[st.n++] = (uint8_t)vk;
            }
            b += n;
            if (*b != '+')
                break;
            b++;
        }
        if (*b == ':')
            st.hold_ms = strtoul(b + 1, (char **)&b, 0);
        s_steps[s_steps_len++] = st;
        p = b;
    }
    if (rejected)
        *rejected = bad;
    return s_steps_len;
}

void xbox_InputKeyScriptApply(uint8_t *down, unsigned long t_ms)
{
    int i, j;

    for (i = 0; i < s_steps_len; i++) {
        KeyStep *st = &s_steps[i];
        if (t_ms < st->at_ms || t_ms >= st->at_ms + st->hold_ms)
            continue;
        if (!st->announced) {
            st->announced = 1;
            fprintf(stderr, "  [KEY] t=%lu ms script step %d:", t_ms, i);
            for (j = 0; j < st->n; j++) {
                const char *name = xbox_InputMap_KeyName(st->vk[j]);
                fprintf(stderr, " %s", name ? name : "?");
            }
            fprintf(stderr, " (%lu ms)\n", st->hold_ms);
            fflush(stderr);
        }
        for (j = 0; j < st->n; j++)
            down[st->vk[j]] = 1;
    }
}

static void key_script_load(void)
{
    const char *spec = getenv("RECOMP_KEY_SCRIPT");
    int bad = 0;

    s_steps_len = 0;
    if (!spec || !*spec)
        return;
    if (spec[0] == '@') {
        static char buf[16384];
        FILE *f = fopen(spec + 1, "rb");
        size_t n;
        if (!f) {
            fprintf(stderr, "  [KEY] cannot open script %s\n", spec + 1);
            return;
        }
        n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[n] = 0;
        xbox_InputKeyScriptParse(buf, &bad);
    } else {
        xbox_InputKeyScriptParse(spec, &bad);
    }
    fprintf(stderr, "  [KEY] script of %d step(s), %d name(s) rejected\n",
            s_steps_len, bad);
    fflush(stderr);
}

/* Milliseconds from some fixed point: C11, so no window header here. */
static unsigned long clock_ms(void)
{
    struct timespec ts;
    if (timespec_get(&ts, TIME_UTC) != TIME_UTC)
        return 0;
    return (unsigned long)ts.tv_sec * 1000ul + (unsigned long)(ts.tv_nsec / 1000000L);
}

/* The script's keys at this poll, timed from the first poll. */
static void key_script_poll(uint8_t *down)
{
    static unsigned long t0;
    unsigned long now;

    if (s_steps_len < 0)
        key_script_load();
    if (s_steps_len == 0)
        return;
    now = clock_ms();
    if (!t0)
        t0 = now ? now : 1;
    xbox_InputKeyScriptApply(down, now - t0);
}

/* ---- the poll ------------------------------------------------------------ */

void xbox_InputKeyboardState(XBOX_INPUT_STATE *out)
{
    static DWORD packet;
    const InputBindings *b;
    uint8_t down[INPUT_KEY_COUNT];

    /* One snapshot of the table, so a poll sees one set of keys. */
    for (int vk = 0; vk < INPUT_KEY_COUNT; vk++)
        down[vk] = s_key_down[vk];
    key_script_poll(down);
    b = active_bindings();

    memset(out, 0, sizeof *out);
    /* Buttons set their bit, analog keys read 255 (a title that reads
     * these as a pressure never sees a press if they are 1), stick keys
     * are full deflection and opposite keys cancel. */
    xbox_InputMap_KeysResolve(b, down, &out->Gamepad);

    /* The title's input layer looks for button edges, so the packet number
     * has to move whenever the state does or a press is never noticed. */
    out->dwPacketNumber = ++packet;
}

int xbox_InputKeyboardPoll(XBOX_INPUT_STATE *out)
{
    const char *v = getenv("RECOMP_KEYBOARD");
    if (!v || !*v || *v == '0')
        return 0;
    xbox_InputKeyboardState(out);
    return 1;
}
