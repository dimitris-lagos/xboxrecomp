/*
 * pad_host_win32.c -- the host's game controllers on Windows (pad_host.h).
 *
 * One thread owns the devices: it opens and closes SDL gamepads as they come
 * and go (or polls the four XInput slots), reads them every 2 ms into a
 * snapshot per port, and sends rumble. Everything else reads the snapshot
 * under a lock, so a guest thread asking for a pad never touches SDL.
 */
#include "pad_host.h"
#include "input_latch.h"

#include <windows.h>
#include <xinput.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef XBOX_INPUT_HAVE_SDL3
#include <SDL3/SDL.h>
#endif

#define PAD_PORTS 4

typedef struct PadSlot {
    int connected;
    InputRaw raw;
    unsigned long packet;
    char name[96];
    unsigned short rumble_lo, rumble_hi;
    int rumble_dirty;
} PadSlot;

static PadSlot s_slot[PAD_PORTS];
static SRWLOCK s_lock = SRWLOCK_INIT;
static HANDLE s_thread;
static volatile LONG s_api = PAD_API_AUTO;
static char s_player1[96];                  /* under s_lock */
static volatile LONG s_reassign;            /* s_player1 is another one: the ports again */

/* Capture: the sources held when it began, and the one pressed since. */
static uint8_t s_cap_base[PAD_PORTS][INPUT_SRC_COUNT];
static volatile LONG s_cap_armed, s_cap_source = -1;

int xbox_PadHostHasSdl(void)
{
#ifdef XBOX_INPUT_HAVE_SDL3
    return 1;
#else
    return 0;
#endif
}

static int use_sdl(void)
{
    return xbox_PadHostHasSdl() && s_api != PAD_API_XINPUT;
}

/* The stick-direction sources the mapping reads as buttons. */
static void fill_directions(InputRaw *r)
{
    r->src[INPUT_SRC_LSTICK_UP]    = r->ly > 0 ? r->ly : 0;
    r->src[INPUT_SRC_LSTICK_DOWN]  = r->ly < 0 ? (int16_t)(r->ly == -32768 ? 32767 : -r->ly) : 0;
    r->src[INPUT_SRC_LSTICK_RIGHT] = r->lx > 0 ? r->lx : 0;
    r->src[INPUT_SRC_LSTICK_LEFT]  = r->lx < 0 ? (int16_t)(r->lx == -32768 ? 32767 : -r->lx) : 0;
    r->src[INPUT_SRC_RSTICK_UP]    = r->ry > 0 ? r->ry : 0;
    r->src[INPUT_SRC_RSTICK_DOWN]  = r->ry < 0 ? (int16_t)(r->ry == -32768 ? 32767 : -r->ry) : 0;
    r->src[INPUT_SRC_RSTICK_RIGHT] = r->rx > 0 ? r->rx : 0;
    r->src[INPUT_SRC_RSTICK_LEFT]  = r->rx < 0 ? (int16_t)(r->rx == -32768 ? 32767 : -r->rx) : 0;
}

/* Store a port's state; the packet number moves when it changed. Under
 * nothing: takes the lock itself. */
static void publish(int port, int connected, const InputRaw *raw, const char *name)
{
    PadSlot *s = &s_slot[port];
    int cap = -1, i, changed = 0;

    AcquireSRWLockExclusive(&s_lock);
    if (connected) {
        if (!s->connected || memcmp(&s->raw, raw, sizeof *raw)) {
            s->packet++;
            changed = 1;
        }
        s->raw = *raw;
        if (name)
            snprintf(s->name, sizeof s->name, "%s", name);
    } else {
        memset(&s->raw, 0, sizeof s->raw);
        s->name[0] = 0;
    }
    s->connected = connected;
    if (connected && s_cap_armed && s_cap_source < 0) {
        for (i = 1; i < INPUT_SRC_COUNT && cap < 0; i++) {
            if (raw->src[i] >= 16384 && !s_cap_base[port][i])
                cap = i;
            else if (raw->src[i] < 8192)
                s_cap_base[port][i] = 0;      /* released: may count next time */
        }
        if (cap >= 0)
            s_cap_source = cap;
    }
    ReleaseSRWLockExclusive(&s_lock);
    if (changed && port == 0)
        xbox_InputLatchEvent();
}

static int take_rumble(int port, unsigned short *lo, unsigned short *hi)
{
    int dirty;
    AcquireSRWLockExclusive(&s_lock);
    dirty = s_slot[port].rumble_dirty;
    *lo = s_slot[port].rumble_lo;
    *hi = s_slot[port].rumble_hi;
    s_slot[port].rumble_dirty = 0;
    ReleaseSRWLockExclusive(&s_lock);
    return dirty;
}

/* ---- XInput ------------------------------------------------------------- */

/* XInput is resolved at run time rather than imported: xinput1_4.dll ships
 * with Windows 8 and later only, xinput1_3.dll with the DirectX
 * redistributable (the only one on Windows XP), xinput9_1_0.dll with Vista
 * and 7. Without any of them the pads simply stay disconnected. */
typedef DWORD (WINAPI *XInputGetStateFn)(DWORD, XINPUT_STATE *);
typedef DWORD (WINAPI *XInputSetStateFn)(DWORD, XINPUT_VIBRATION *);
static XInputGetStateFn s_xi_get;
static XInputSetStateFn s_xi_set;

/* The packet number of what each port last published through XInput. */
static DWORD s_xi_packet[PAD_PORTS];
static int s_xi_known[PAD_PORTS];

static int load_xinput(void)
{
    static const char *const dlls[] = { "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll" };
    static int tried;
    size_t i;

    if (tried)
        return s_xi_get != NULL;
    tried = 1;
    for (i = 0; i < sizeof dlls / sizeof dlls[0] && !s_xi_get; i++) {
        HMODULE m = LoadLibraryA(dlls[i]);
        if (!m)
            continue;
        s_xi_get = (XInputGetStateFn)(void (*)(void))GetProcAddress(m, "XInputGetState");
        s_xi_set = (XInputSetStateFn)(void (*)(void))GetProcAddress(m, "XInputSetState");
        if (!s_xi_get || !s_xi_set) {
            s_xi_get = NULL;
            s_xi_set = NULL;
            FreeLibrary(m);
        }
    }
    if (!s_xi_get)
        fprintf(stderr, "  [PAD] no XInput DLL found: XInput controllers unavailable\n");
    return s_xi_get != NULL;
}

/* When each port was asked last, and whether it was empty then. */
static DWORD s_xi_asked[PAD_PORTS];
static int s_xi_absent[PAD_PORTS];

static void read_xinput(void)
{
    static const struct { WORD bit; int src; } k[] = {
        { XINPUT_GAMEPAD_A, INPUT_SRC_SOUTH }, { XINPUT_GAMEPAD_B, INPUT_SRC_EAST },
        { XINPUT_GAMEPAD_X, INPUT_SRC_WEST }, { XINPUT_GAMEPAD_Y, INPUT_SRC_NORTH },
        { XINPUT_GAMEPAD_BACK, INPUT_SRC_BACK }, { XINPUT_GAMEPAD_START, INPUT_SRC_START },
        { XINPUT_GAMEPAD_LEFT_THUMB, INPUT_SRC_LEFT_STICK_CLICK },
        { XINPUT_GAMEPAD_RIGHT_THUMB, INPUT_SRC_RIGHT_STICK_CLICK },
        { XINPUT_GAMEPAD_LEFT_SHOULDER, INPUT_SRC_LEFT_SHOULDER },
        { XINPUT_GAMEPAD_RIGHT_SHOULDER, INPUT_SRC_RIGHT_SHOULDER },
        { XINPUT_GAMEPAD_DPAD_UP, INPUT_SRC_DPAD_UP }, { XINPUT_GAMEPAD_DPAD_DOWN, INPUT_SRC_DPAD_DOWN },
        { XINPUT_GAMEPAD_DPAD_LEFT, INPUT_SRC_DPAD_LEFT }, { XINPUT_GAMEPAD_DPAD_RIGHT, INPUT_SRC_DPAD_RIGHT },
    };
    DWORD i;
    size_t j;

    if (!load_xinput())
        return;
    for (i = 0; i < PAD_PORTS; i++) {
        XINPUT_STATE st;
        InputRaw raw;
        unsigned short lo, hi;
        DWORD now = GetTickCount();

        /* A port without a controller is asked once a second: XInput then
         * enumerates devices (SetupAPI, RPC), and asking four empty ports
         * 500 times a second took 8 % of an Athlon XP. */
        if (s_xi_absent[i] && now - s_xi_asked[i] < 1000)
            continue;
        s_xi_asked[i] = now;
        s_xi_absent[i] = s_xi_get(i, &st) != ERROR_SUCCESS;
        if (s_xi_absent[i]) {
            s_xi_known[i] = 0;
            publish((int)i, 0, NULL, NULL);
            continue;
        }
        if (s_xi_known[i] && st.dwPacketNumber == s_xi_packet[i])
            goto rumble;                    /* nothing moved since the last look */
        s_xi_packet[i] = st.dwPacketNumber;
        s_xi_known[i] = 1;
        memset(&raw, 0, sizeof raw);
        for (j = 0; j < sizeof k / sizeof k[0]; j++)
            if (st.Gamepad.wButtons & k[j].bit)
                raw.src[k[j].src] = 32767;
        raw.src[INPUT_SRC_LEFT_TRIGGER] = (int16_t)(st.Gamepad.bLeftTrigger * 32767 / 255);
        raw.src[INPUT_SRC_RIGHT_TRIGGER] = (int16_t)(st.Gamepad.bRightTrigger * 32767 / 255);
        raw.lx = st.Gamepad.sThumbLX; raw.ly = st.Gamepad.sThumbLY;   /* XInput: Y up */
        raw.rx = st.Gamepad.sThumbRX; raw.ry = st.Gamepad.sThumbRY;
        fill_directions(&raw);
        publish((int)i, 1, &raw, "XInput controller");
rumble:
        if (take_rumble((int)i, &lo, &hi)) {
            XINPUT_VIBRATION v;
            v.wLeftMotorSpeed = lo;
            v.wRightMotorSpeed = hi;
            s_xi_set(i, &v);
        }
    }
}

/* ---- SDL3 --------------------------------------------------------------- */

#ifdef XBOX_INPUT_HAVE_SDL3
/* The other device layer takes over: nothing would send the motors their
 * stop any more. */
static void xinput_motors_off(void)
{
    XINPUT_VIBRATION v = { 0, 0 };
    DWORD i;

    for (i = 0; i < PAD_PORTS; i++)
        if (s_xi_known[i])
            s_xi_set(i, &v);
}

static SDL_Gamepad *s_pad[PAD_PORTS];
static int s_sdl_up;

/* gamecontrollerdb.txt: RECOMP_PAD_DB, else next to the executable. */
static void load_mappings(void)
{
    const char *e = getenv("RECOMP_PAD_DB");
    char path[MAX_PATH];
    int n;

    if (e && *e) {
        snprintf(path, sizeof path, "%s", e);
    } else {
        char *slash;
        GetModuleFileNameA(NULL, path, sizeof path);
        slash = strrchr(path, '\\');
        snprintf(slash ? slash + 1 : path, sizeof path - (slash ? (size_t)(slash + 1 - path) : 0),
                 "gamecontrollerdb.txt");
    }
    n = SDL_AddGamepadMappingsFromFile(path);
    if (n >= 0)
        fprintf(stderr, "  [PAD] %d controller mappings from %s\n", n, path);
}

static int sdl_start(void)
{
    if (s_sdl_up)
        return 1;
    /* PlayStation 3 pads: through SDL's own driver, also with Sony's
     * sixaxis.sys on Windows (DsHidMini works without it). Pads keep
     * working while the title's window, not an SDL one, has the focus. */
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS3, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS3_SIXAXIS_DRIVER, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "  [PAD] SDL gamepads unavailable (%s): XInput only\n", SDL_GetError());
        return 0;
    }
    load_mappings();
    s_sdl_up = 1;
    return 1;
}

static void sdl_close_all(void)
{
    int i;
    for (i = 0; i < PAD_PORTS; i++)
        if (s_pad[i]) {
            SDL_CloseGamepad(s_pad[i]);
            s_pad[i] = NULL;
        }
}

/* Ports in order: the preferred device first, the rest by connection. */
static void sdl_assign(void)
{
    SDL_JoystickID *ids;
    SDL_JoystickID order[PAD_PORTS];
    char player1[sizeof s_player1];
    int n = 0, count = 0, i, k, pref = -1;

    AcquireSRWLockShared(&s_lock);
    memcpy(player1, s_player1, sizeof player1);
    ReleaseSRWLockShared(&s_lock);

    ids = SDL_GetGamepads(&count);
    if (!ids)
        count = 0;
    if (player1[0])
        for (i = 0; i < count && pref < 0; i++) {
            const char *nm = SDL_GetGamepadNameForID(ids[i]);
            if (nm && strstr(nm, player1))
                pref = i;
        }
    if (pref >= 0)
        order[n++] = ids[pref];
    for (i = 0; i < count && n < PAD_PORTS; i++)
        if (i != pref)
            order[n++] = ids[i];
    SDL_free(ids);
    /* Keep the handles of pads that stay, close the others. */
    for (i = 0; i < PAD_PORTS; i++) {
        SDL_Gamepad *g = s_pad[i];
        int keep = 0;
        if (!g)
            continue;
        for (k = 0; k < n; k++)
            if (SDL_GetGamepadID(g) == order[k])
                keep = 1;
        if (!keep) {
            SDL_CloseGamepad(g);
            s_pad[i] = NULL;
        }
    }
    {
        SDL_Gamepad *next[PAD_PORTS] = { 0 };
        for (k = 0; k < n; k++) {
            for (i = 0; i < PAD_PORTS; i++)
                if (s_pad[i] && SDL_GetGamepadID(s_pad[i]) == order[k]) {
                    next[k] = s_pad[i];
                    s_pad[i] = NULL;
                }
            if (!next[k])
                next[k] = SDL_OpenGamepad(order[k]);
        }
        for (i = 0; i < PAD_PORTS; i++)
            if (s_pad[i])
                SDL_CloseGamepad(s_pad[i]);
        memcpy(s_pad, next, sizeof s_pad);
    }
    for (i = 0; i < PAD_PORTS; i++)
        if (s_pad[i])
            fprintf(stderr, "  [PAD] port %d: %s\n", i + 1, SDL_GetGamepadName(s_pad[i]));
}

static void read_sdl(void)
{
    static const struct { SDL_GamepadButton b; int src; } k[] = {
        { SDL_GAMEPAD_BUTTON_SOUTH, INPUT_SRC_SOUTH }, { SDL_GAMEPAD_BUTTON_EAST, INPUT_SRC_EAST },
        { SDL_GAMEPAD_BUTTON_WEST, INPUT_SRC_WEST }, { SDL_GAMEPAD_BUTTON_NORTH, INPUT_SRC_NORTH },
        { SDL_GAMEPAD_BUTTON_BACK, INPUT_SRC_BACK }, { SDL_GAMEPAD_BUTTON_GUIDE, INPUT_SRC_GUIDE },
        { SDL_GAMEPAD_BUTTON_START, INPUT_SRC_START },
        { SDL_GAMEPAD_BUTTON_LEFT_STICK, INPUT_SRC_LEFT_STICK_CLICK },
        { SDL_GAMEPAD_BUTTON_RIGHT_STICK, INPUT_SRC_RIGHT_STICK_CLICK },
        { SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, INPUT_SRC_LEFT_SHOULDER },
        { SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, INPUT_SRC_RIGHT_SHOULDER },
        { SDL_GAMEPAD_BUTTON_DPAD_UP, INPUT_SRC_DPAD_UP }, { SDL_GAMEPAD_BUTTON_DPAD_DOWN, INPUT_SRC_DPAD_DOWN },
        { SDL_GAMEPAD_BUTTON_DPAD_LEFT, INPUT_SRC_DPAD_LEFT }, { SDL_GAMEPAD_BUTTON_DPAD_RIGHT, INPUT_SRC_DPAD_RIGHT },
        { SDL_GAMEPAD_BUTTON_MISC1, INPUT_SRC_MISC1 }, { SDL_GAMEPAD_BUTTON_TOUCHPAD, INPUT_SRC_TOUCHPAD },
        { SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1, INPUT_SRC_PADDLE1 }, { SDL_GAMEPAD_BUTTON_LEFT_PADDLE1, INPUT_SRC_PADDLE2 },
        { SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2, INPUT_SRC_PADDLE3 }, { SDL_GAMEPAD_BUTTON_LEFT_PADDLE2, INPUT_SRC_PADDLE4 },
    };
    SDL_Event ev;
    int changed = 0, i;
    size_t j;

    while (SDL_PollEvent(&ev))
        if (ev.type == SDL_EVENT_GAMEPAD_ADDED || ev.type == SDL_EVENT_GAMEPAD_REMOVED)
            changed = 1;
    if (s_reassign && InterlockedExchange(&s_reassign, 0))
        changed = 1;
    if (changed)
        sdl_assign();
    SDL_UpdateGamepads();
    for (i = 0; i < PAD_PORTS; i++) {
        SDL_Gamepad *g = s_pad[i];
        InputRaw raw;
        unsigned short lo, hi;
        char name[96];

        if (!g || !SDL_GamepadConnected(g)) {
            publish(i, 0, NULL, NULL);
            continue;
        }
        memset(&raw, 0, sizeof raw);
        for (j = 0; j < sizeof k / sizeof k[0]; j++)
            if (SDL_GetGamepadButton(g, k[j].b))
                raw.src[k[j].src] = 32767;
        raw.src[INPUT_SRC_LEFT_TRIGGER] = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
        raw.src[INPUT_SRC_RIGHT_TRIGGER] = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
        if (raw.src[INPUT_SRC_LEFT_TRIGGER] < 0) raw.src[INPUT_SRC_LEFT_TRIGGER] = 0;
        if (raw.src[INPUT_SRC_RIGHT_TRIGGER] < 0) raw.src[INPUT_SRC_RIGHT_TRIGGER] = 0;
        /* SDL's Y points down; the Xbox's up. -1 - v keeps -32768 in range. */
        raw.lx = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTX);
        raw.ly = (int16_t)(-1 - SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTY));
        raw.rx = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTX);
        raw.ry = (int16_t)(-1 - SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTY));
        fill_directions(&raw);
        snprintf(name, sizeof name, "%s", SDL_GetGamepadName(g) ? SDL_GetGamepadName(g) : "Controller");
        publish(i, 1, &raw, name);
        /* The title restates the motors every frame; a second of rumble per
         * request keeps them going and stops them if it goes quiet. */
        if (take_rumble(i, &lo, &hi))
            SDL_RumbleGamepad(g, lo, hi, 1000);
    }
}
#endif

/* ---- the reader thread -------------------------------------------------- */

static DWORD WINAPI reader(LPVOID arg)
{
    int was_sdl = -1;
    DWORD nap;
    SYSTEM_INFO si;
    (void)arg;
    /* A look goes through the pad's driver. With one processor every look also
     * takes the title off it: 500 a second were 3 % of an Athlon XP. A pad
     * reports every 4-8 ms, and no press is as short as 8 ms. */
    GetSystemInfo(&si);
    nap = si.dwNumberOfProcessors == 1 ? 8 : 2;
    /* A press that begins and ends while this thread waits for a processor is
     * lost for good. */
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    for (;;) {
        int sdl = use_sdl();
#ifdef XBOX_INPUT_HAVE_SDL3
        if (sdl != was_sdl) {
            if (sdl)
                xinput_motors_off();
            if (sdl && sdl_start())
                sdl_assign();
            else if (!sdl && s_sdl_up)
                sdl_close_all();
            was_sdl = sdl;
            memset(s_xi_known, 0, sizeof s_xi_known);   /* the ports held SDL's pads */
            memset(s_xi_absent, 0, sizeof s_xi_absent);
        }
        if (sdl && s_sdl_up)
            read_sdl();
        else
            read_xinput();
#else
        (void)was_sdl; (void)sdl;
        read_xinput();
#endif
        Sleep(nap);
    }
}

void xbox_PadHostStart(int api, const char *player1)
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    BOOL pending;

    InterlockedExchange(&s_api, api);
    AcquireSRWLockExclusive(&s_lock);
    if (strncmp(s_player1, player1 ? player1 : "", sizeof s_player1 - 1)) {
        snprintf(s_player1, sizeof s_player1, "%s", player1 ? player1 : "");
        InterlockedExchange(&s_reassign, 1);
    }
    ReleaseSRWLockExclusive(&s_lock);
    if (InitOnceBeginInitialize(&once, 0, &pending, NULL) && pending) {
        s_thread = CreateThread(NULL, 0, reader, NULL, 0, NULL);
        InitOnceComplete(&once, 0, NULL);
        /* Let the first enumeration land before the title asks. */
        Sleep(50);
    }
}

int xbox_PadHostGet(int port, InputRaw *raw, unsigned long *packet)
{
    int c;
    if (port < 0 || port >= PAD_PORTS)
        return 0;
    AcquireSRWLockShared(&s_lock);
    c = s_slot[port].connected;
    if (c) {
        *raw = s_slot[port].raw;
        *packet = s_slot[port].packet;
    }
    ReleaseSRWLockShared(&s_lock);
    return c;
}

void xbox_PadHostRumble(int port, unsigned short low, unsigned short high)
{
    if (port < 0 || port >= PAD_PORTS)
        return;
    AcquireSRWLockExclusive(&s_lock);
    if (s_slot[port].rumble_lo != low || s_slot[port].rumble_hi != high || low || high) {
        s_slot[port].rumble_lo = low;
        s_slot[port].rumble_hi = high;
        s_slot[port].rumble_dirty = 1;
    }
    ReleaseSRWLockExclusive(&s_lock);
}

int xbox_PadHostList(char *names, int size, int max)
{
    int i, n = 0;
    AcquireSRWLockShared(&s_lock);
    for (i = 0; i < PAD_PORTS && n < max; i++)
        if (s_slot[i].connected)
            snprintf(names + (size_t)n++ * size, size, "%d: %s (%s)", i + 1, s_slot[i].name,
                     use_sdl() ? "SDL" : "XInput");
    ReleaseSRWLockShared(&s_lock);
    return n;
}

void xbox_PadHostCaptureBegin(void)
{
    int p, i;
    AcquireSRWLockExclusive(&s_lock);
    for (p = 0; p < PAD_PORTS; p++)
        for (i = 0; i < INPUT_SRC_COUNT; i++)
            s_cap_base[p][i] = s_slot[p].connected && s_slot[p].raw.src[i] >= 8192;
    s_cap_source = -1;
    s_cap_armed = 1;
    ReleaseSRWLockExclusive(&s_lock);
}

int xbox_PadHostCapturePoll(int *source)
{
    int got = 0;
    AcquireSRWLockExclusive(&s_lock);
    if (s_cap_armed && s_cap_source >= 0) {
        *source = (int)s_cap_source;
        s_cap_armed = 0;
        got = 1;
    }
    ReleaseSRWLockExclusive(&s_lock);
    return got;
}
