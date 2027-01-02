/**
 * Xbox Input Compatibility Layer
 *
 * Translates the Xbox controller API to a host gamepad backend.
 * Handles the structural differences between the Xbox gamepad
 * (analog buttons as bytes, separate trigger channels) and the host
 * (digital face buttons, trigger axes).
 *
 *   _WIN32 -> pad_host_win32.c: SDL3 gamepads (when built with SDL3) or
 *             XInput, remapped through input_map
 *   POSIX  -> SDL2 GameController
 */

#include "xinput_xbox.h"
#include "keyboard.h"
#include "mkb_input.h"
#include <stdlib.h>
#include <string.h>

/* Merge the keyboard on top of a pad on port 0 rather than only standing in
 * for a missing one.
 *
 * The first version put the keyboard behind XInput's failure, on the
 * assumption that with nothing plugged in the call would fail. It does
 * not: under Wine XInputGetState returns ERROR_SUCCESS and a gamepad
 * with every button at rest, so the fallback was unreachable and
 * pressing a key did nothing at all.
 *
 * Merging is also the better rule. A real pad keeps working -- its
 * buttons are already in pState and the keyboard only adds to them --
 * and there is no special case left to get wrong. */
static void keyboard_merge(XBOX_INPUT_STATE *pState)
{
    XBOX_INPUT_STATE kb;
    int i;

    if (!xbox_InputKeyboardPoll(&kb))
        return;
    pState->Gamepad.wButtons |= kb.Gamepad.wButtons;
    for (i = 0; i < 8; i++)
        if (kb.Gamepad.bAnalogButtons[i] > pState->Gamepad.bAnalogButtons[i])
            pState->Gamepad.bAnalogButtons[i] = kb.Gamepad.bAnalogButtons[i];
    if (kb.Gamepad.sThumbLX) pState->Gamepad.sThumbLX = kb.Gamepad.sThumbLX;
    if (kb.Gamepad.sThumbLY) pState->Gamepad.sThumbLY = kb.Gamepad.sThumbLY;
    if (kb.Gamepad.sThumbRX) pState->Gamepad.sThumbRX = kb.Gamepad.sThumbRX;
    if (kb.Gamepad.sThumbRY) pState->Gamepad.sThumbRY = kb.Gamepad.sThumbRY;
    /* The input layer records edges, so an unchanged packet number is
     * read as the same state and the press never happens. */
    pState->dwPacketNumber = kb.dwPacketNumber;
}

/* ======================================================================== */
#if defined(_WIN32)
/* ====================  XInput backend  ================================== */
/* ======================================================================== */

#include <xinput.h>
#include <stdio.h>
#include "pad_host.h"
#include "input_latch.h"
#include "keyboard.h"
#pragma comment(lib, "xinput.lib")

static BOOL  g_controller_connected[XBOX_MAX_CONTROLLERS] = { FALSE };

/* The keyboard on port 0 (RECOMP_KEYBOARD=1) comes from keyboard.c, shared
 * with the SDL backend; the GDI window in fb_present.c records the keys. */

/* The pads come from pad_host (SDL3 gamepads or XInput, read on its own
 * thread) and are mapped onto the Xbox pad through an InputPadMap: the
 * identity by default, or the [controller] section of the settings file
 * (RECOMP_SETTINGS, written by the settings window):
 *
 *   api=auto|xinput          the device layer (auto: SDL3 when built with it)
 *   player1=<name part>      the controller that takes port 1
 *   map_<control>=<source>   input_map.h names: map_a=south, map_black=left_shoulder
 *   left_stick, right_stick  left|right|none
 *   deadzone_left, deadzone_right, trigger_threshold   percent
 */
static InputPadMap g_map;
static SRWLOCK s_map_lock = SRWLOCK_INIT;       /* g_map, read and replaced whole */
static SRWLOCK s_load_lock = SRWLOCK_INIT;      /* one load at a time, the last one stays */

static void load_pad_settings(void)
{
    const char *ini = getenv("RECOMP_SETTINGS");
    char v[96], key[48];
    int i, api = PAD_API_AUTO;
    InputPadMap m;

    xbox_InputMap_PadMapDefaults(&m);
    m.deadzone_left = m.deadzone_right = 10;
    v[0] = 0;
    if (ini && *ini) {
        GetPrivateProfileStringA("controller", "api", "auto", v, sizeof v, ini);
        if (!_stricmp(v, "xinput"))
            api = PAD_API_XINPUT;
        for (i = 0; i < INPUT_PAD_CONTROL_COUNT; i++) {
            int s;
            snprintf(key, sizeof key, "map_%s", xbox_InputMap_ControlName(i));
            GetPrivateProfileStringA("controller", key, "", v, sizeof v, ini);
            if (v[0] && (s = xbox_InputMap_SourceFromName(v)) >= 0)
                m.source[i] = (uint8_t)s;
        }
        for (i = 0; i < 2; i++) {
            GetPrivateProfileStringA("controller", i ? "right_stick" : "left_stick", "", v, sizeof v, ini);
            if (v[0]) {
                uint8_t st = !_stricmp(v, "left") ? INPUT_STICK_LEFT
                           : !_stricmp(v, "right") ? INPUT_STICK_RIGHT : INPUT_STICK_NONE;
                if (i) m.right_stick = st; else m.left_stick = st;
            }
        }
        m.deadzone_left = (uint8_t)GetPrivateProfileIntA("controller", "deadzone_left",
                                                             m.deadzone_left, ini);
        m.deadzone_right = (uint8_t)GetPrivateProfileIntA("controller", "deadzone_right",
                                                              m.deadzone_right, ini);
        m.trigger_threshold = (uint8_t)GetPrivateProfileIntA("controller", "trigger_threshold",
                                                                 m.trigger_threshold, ini);
        GetPrivateProfileStringA("controller", "player1", "", v, sizeof v, ini);
    }
    AcquireSRWLockExclusive(&s_map_lock);
    g_map = m;
    ReleaseSRWLockExclusive(&s_map_lock);
    xbox_PadHostStart(api, v);
}

void xbox_InputInit(void)
{
    static volatile LONG done;

    if (done)
        return;
    AcquireSRWLockExclusive(&s_load_lock);
    if (!done) {
        load_pad_settings();
        InterlockedExchange(&done, 1);
    }
    ReleaseSRWLockExclusive(&s_load_lock);
}

void xbox_InputReloadSettings(void)
{
    xbox_InputInit();
    AcquireSRWLockExclusive(&s_load_lock);
    load_pad_settings();
    ReleaseSRWLockExclusive(&s_load_lock);
}

DWORD xbox_InputGetState(DWORD dwPort, XBOX_INPUT_STATE *pState)
{
    InputRaw raw;
    InputPadMap map;
    unsigned long packet;

    if (dwPort >= XBOX_MAX_CONTROLLERS || !pState)
        return ERROR_DEVICE_NOT_CONNECTED;

    xbox_InputInit();
    if (!xbox_PadHostGet((int)dwPort, &raw, &packet)) {
        DWORD result = ERROR_DEVICE_NOT_CONNECTED;
        g_controller_connected[dwPort] = FALSE;
        if (dwPort == 0) {
            /* Keyboard and mouse stand in for an absent pad, so the game is
             * playable with no controller plugged in. */
            int kb;
            memset(pState, 0, sizeof *pState);
            kb = xbox_InputKeyboardPoll(pState);
            if (mkb_merge(dwPort, pState))
                g_controller_connected[dwPort] = TRUE;
            if (kb || mkb_enabled())
                return ERROR_SUCCESS;
        }
        return result;
    }

    g_controller_connected[dwPort] = TRUE;
    memset(pState, 0, sizeof(XBOX_INPUT_STATE));
    pState->dwPacketNumber = (DWORD)packet;
    AcquireSRWLockShared(&s_map_lock);
    map = g_map;
    ReleaseSRWLockShared(&s_map_lock);
    xbox_InputMap_PadMap(&map, &raw, &pState->Gamepad);

    if (dwPort == 0)
        keyboard_merge(pState);

    /* Mouse+keyboard merges on top of a real pad too: the mouse owns the
     * aim stick while it is moving, WASD owns movement while held. */
    if (dwPort == 0)
        mkb_merge(dwPort, pState);

    return ERROR_SUCCESS;
}

/* ---- presses counted for a title that looks once a frame (input_latch.h) --- */

static SRWLOCK s_latch_lock = SRWLOCK_INIT;
static InputLatch s_latch = { .one_axis = 1 };
static volatile LONG s_latch_on;        /* 0 not asked yet, 1 counting, -1 not possible */
static volatile LONG s_diagonals_to;    /* GetTickCount up to which the title takes diagonals, 0 not */

void xbox_InputLatchDiagonals(uint32_t ms)
{
    LONG to = (LONG)(GetTickCount() + ms);
    InterlockedExchange(&s_diagonals_to, to ? to : 1);
}

void xbox_InputLatchEvent(void)
{
    XBOX_INPUT_STATE st;
    if (s_latch_on != 1)
        return;
    AcquireSRWLockExclusive(&s_latch_lock);
    if (xbox_InputGetState(0, &st) == ERROR_SUCCESS)
        xbox_InputLatch_Feed(&s_latch, &st.Gamepad, GetTickCount());
    ReleaseSRWLockExclusive(&s_latch_lock);
}

int xbox_InputLatchRead(XBOX_GAMEPAD *g)
{
    XBOX_INPUT_STATE st;
    int ok;

    if (!s_latch_on) {
        /* A script or a recording drives the report the title gets; the
         * mouse's movement is taken by whoever asks for it. */
        static const char *const other[] = { "RECOMP_PAD_PRESS", "RECOMP_PAD_SCRIPT", "RECOMP_PAD_LIVE",
                                             "RECOMP_PAD_MOVIE", "RECOMP_PAD_SYNC", "RECOMP_KEY_SCRIPT" };
        const char *v = getenv("RECOMP_INPUT_LATCH");
        LONG on = v && v[0] == '0' ? -1 : 1;
        size_t i;
        for (i = 0; i < sizeof other / sizeof other[0]; i++) {
            const char *o = getenv(other[i]);
            if (o && *o)
                on = -1;
        }
        if (mkb_enabled())
            on = -1;
        xbox_InputOnKey = xbox_InputLatchEvent;
        InterlockedExchange(&s_latch_on, on);
        fprintf(stderr, "  [INPUT] %s\n", on == 1 ? "every press is shown to the title once"
                                                   : "the title sees the pad's reports as they are");
    }
    if (s_latch_on != 1)
        return 0;
    AcquireSRWLockExclusive(&s_latch_lock);
    ok = xbox_InputGetState(0, &st) == ERROR_SUCCESS;
    if (ok) {
        static int trace = -1;
        const uint16_t was = s_latch.shown;
        const LONG to = s_diagonals_to;
        if (to && (LONG)(GetTickCount() - (DWORD)to) >= 0)
            InterlockedCompareExchange(&s_diagonals_to, 0, to);
        s_latch.one_axis = !s_diagonals_to;
        xbox_InputLatch_Show(&s_latch, &st.Gamepad, GetTickCount());
        *g = st.Gamepad;
        if (trace < 0) {
            const char *v = getenv("RECOMP_KEY_TRACE");
            trace = v && *v && *v != '0';
        }
        /* bits: the digital buttons, then the analog ones from A */
        if (trace && (s_latch.shown & ~was))
            fprintf(stderr, "  [INPUT] the title sees a press: %04X\n", (unsigned)(s_latch.shown & ~was));
    }
    ReleaseSRWLockExclusive(&s_latch_lock);
    return ok;
}

DWORD xbox_InputSetState(DWORD dwPort, const XBOX_VIBRATION *pVibration)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pVibration)
        return ERROR_DEVICE_NOT_CONNECTED;
    if (!g_controller_connected[dwPort])
        return ERROR_DEVICE_NOT_CONNECTED;
    xbox_PadHostRumble((int)dwPort, pVibration->wLeftMotorSpeed, pVibration->wRightMotorSpeed);
    return ERROR_SUCCESS;
}

BOOL xbox_InputIsConnected(DWORD dwPort)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS) return FALSE;
    return g_controller_connected[dwPort];
}

DWORD xbox_InputGetCapabilities(DWORD dwPort, DWORD dwFlags, XBOX_INPUT_CAPABILITIES *pCaps)
{
    InputRaw raw;
    unsigned long packet;

    (void)dwFlags;
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pCaps)
        return ERROR_DEVICE_NOT_CONNECTED;
    xbox_InputInit();
    if (!xbox_PadHostGet((int)dwPort, &raw, &packet))
        return ERROR_DEVICE_NOT_CONNECTED;
    memset(pCaps, 0, sizeof(XBOX_INPUT_CAPABILITIES));
    pCaps->Type    = 1;   /* XINPUT_DEVTYPE_GAMEPAD */
    pCaps->SubType = 1;   /* XINPUT_DEVSUBTYPE_GAMEPAD */
    return ERROR_SUCCESS;
}

/* ======================================================================== */
#else /* !_WIN32 */
/* ====================  SDL2 GameController backend  ===================== */
/* ======================================================================== */

#include <SDL.h>

static SDL_GameController *g_pads[XBOX_MAX_CONTROLLERS];
static BOOL  g_controller_connected[XBOX_MAX_CONTROLLERS];
static DWORD g_packet[XBOX_MAX_CONTROLLERS];

/* Set while the framebuffer window's main thread pumps SDL events
 * (src/video/fb_present_sdl.c). The pump already updates the controllers,
 * and SDL_GameControllerUpdate pumps events itself, which on macOS must only
 * happen on the main thread; so then this side only reads them. */
static SDL_atomic_t g_main_pump;

void xbox_InputSetMainPump(int on)
{
    SDL_AtomicSet(&g_main_pump, on);
}

static void update_controllers(void)
{
    if (!SDL_AtomicGet(&g_main_pump))
        SDL_GameControllerUpdate();
}

static int controller_is_open_locked(SDL_JoystickID instance_id)
{
    for (int slot = 0; slot < XBOX_MAX_CONTROLLERS; slot++) {
        if (g_pads[slot]) {
            SDL_Joystick *joystick = SDL_GameControllerGetJoystick(g_pads[slot]);
            if (joystick && SDL_JoystickInstanceID(joystick) == instance_id)
                return 1;
        }
    }
    return 0;
}

static void refresh_controllers_locked(void)
{
    int count;

    for (int slot = 0; slot < XBOX_MAX_CONTROLLERS; slot++) {
        if (g_pads[slot] && !SDL_GameControllerGetAttached(g_pads[slot])) {
            SDL_GameControllerClose(g_pads[slot]);
            g_pads[slot] = NULL;
            g_controller_connected[slot] = FALSE;
        }
    }

    count = SDL_NumJoysticks();
    for (int i = 0; i < count; i++) {
        SDL_GameController *controller;
        SDL_JoystickID instance_id;
        int slot;

        if (!SDL_IsGameController(i))
            continue;
        instance_id = SDL_JoystickGetDeviceInstanceID(i);
        if (instance_id < 0 || controller_is_open_locked(instance_id))
            continue;
        for (slot = 0; slot < XBOX_MAX_CONTROLLERS; slot++)
            if (!g_pads[slot])
                break;
        if (slot == XBOX_MAX_CONTROLLERS)
            break;
        controller = SDL_GameControllerOpen(i);
        if (controller) {
            g_pads[slot] = controller;
            g_controller_connected[slot] = TRUE;
        }
    }
}

static SDL_GameController *controller_for_port_locked(DWORD port)
{
    SDL_GameController *controller = g_pads[port];

    if (!controller || !SDL_GameControllerGetAttached(controller)) {
        refresh_controllers_locked();
        controller = g_pads[port];
    }
    g_controller_connected[port] =
        controller && SDL_GameControllerGetAttached(controller);
    return g_controller_connected[port] ? controller : NULL;
}

/* Whether any controller is open: SDL must stay up for it at shutdown. */
int xbox_InputAnyOpen(void)
{
    int any = 0;

    update_controllers();
    SDL_LockJoysticks();
    for (int i = 0; i < XBOX_MAX_CONTROLLERS; i++) {
        if (g_pads[i] && !SDL_GameControllerGetAttached(g_pads[i])) {
            SDL_GameControllerClose(g_pads[i]);
            g_pads[i] = NULL;
            g_controller_connected[i] = FALSE;
        }
        any |= g_pads[i] != NULL;
    }
    SDL_UnlockJoysticks();
    return any;
}

void xbox_InputInit(void)
{
    /* Keep the default SIGINT/SIGTERM: SDL would turn them into an SDL_QUIT
     * that nothing reads without a window, and Ctrl-C would stop working. */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (!SDL_WasInit(SDL_INIT_GAMECONTROLLER))
        SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
    SDL_LockJoysticks();
    refresh_controllers_locked();
    SDL_UnlockJoysticks();
}

DWORD xbox_InputGetState(DWORD dwPort, XBOX_INPUT_STATE *pState)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pState)
        return ERROR_DEVICE_NOT_CONNECTED;

    update_controllers();
    SDL_LockJoysticks();
    SDL_GameController *c = controller_for_port_locked(dwPort);
    if (!c) {
        SDL_UnlockJoysticks();
        if (dwPort == 0 && xbox_InputKeyboardPoll(pState))
            return ERROR_SUCCESS;
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    memset(pState, 0, sizeof(XBOX_INPUT_STATE));
    pState->dwPacketNumber = ++g_packet[dwPort];

    WORD btn = 0;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_UP))    btn |= XBOX_GAMEPAD_DPAD_UP;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_DOWN))  btn |= XBOX_GAMEPAD_DPAD_DOWN;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_LEFT))  btn |= XBOX_GAMEPAD_DPAD_LEFT;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) btn |= XBOX_GAMEPAD_DPAD_RIGHT;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_START))      btn |= XBOX_GAMEPAD_START;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_BACK))       btn |= XBOX_GAMEPAD_BACK;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_LEFTSTICK))  btn |= XBOX_GAMEPAD_LEFT_THUMB;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_RIGHTSTICK)) btn |= XBOX_GAMEPAD_RIGHT_THUMB;
    pState->Gamepad.wButtons = btn;

    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_A] =
        SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_A) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_B] =
        SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_B) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_X] =
        SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_X) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_Y] =
        SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_Y) ? 255 : 0;
    /* White and Black on the left and right bumpers (input_map's default). */
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_WHITE] =
        SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_LEFTSHOULDER) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_BLACK] =
        SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER) ? 255 : 0;

    /* SDL trigger axes are 0..32767 -> Xbox analog button 0..255 */
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_LTRIGGER] =
        (BYTE)(SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERLEFT) >> 7);
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_RTRIGGER] =
        (BYTE)(SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) >> 7);

    /* SDL Y axis points down; the Xbox Y axis points up -- invert.
     * Use (-1 - v) so v = -32768 does not overflow SHORT. */
    pState->Gamepad.sThumbLX = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX);
    pState->Gamepad.sThumbLY =
        (SHORT)(-1 - SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY));
    pState->Gamepad.sThumbRX = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTX);
    pState->Gamepad.sThumbRY =
        (SHORT)(-1 - SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTY));
    SDL_UnlockJoysticks();

    if (dwPort == 0)
        keyboard_merge(pState);
    return ERROR_SUCCESS;
}

DWORD xbox_InputSetState(DWORD dwPort, const XBOX_VIBRATION *pVibration)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pVibration)
        return ERROR_DEVICE_NOT_CONNECTED;

    update_controllers();
    SDL_LockJoysticks();
    SDL_GameController *c = controller_for_port_locked(dwPort);
    if (!c) {
        SDL_UnlockJoysticks();
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    /* SDL rumble needs a duration; refresh for ~1s on each call (the game
     * polls vibration continuously). */
    SDL_GameControllerRumble(c, pVibration->wLeftMotorSpeed,
                             pVibration->wRightMotorSpeed, 1000);
    SDL_UnlockJoysticks();
    return ERROR_SUCCESS;
}

BOOL xbox_InputIsConnected(DWORD dwPort)
{
    BOOL connected;

    if (dwPort >= XBOX_MAX_CONTROLLERS)
        return FALSE;
    update_controllers();
    SDL_LockJoysticks();
    connected = controller_for_port_locked(dwPort) != NULL;
    SDL_UnlockJoysticks();
    return connected;
}

DWORD xbox_InputGetCapabilities(DWORD dwPort, DWORD dwFlags, XBOX_INPUT_CAPABILITIES *pCaps)
{
    (void)dwFlags;
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pCaps)
        return ERROR_DEVICE_NOT_CONNECTED;

    update_controllers();
    SDL_LockJoysticks();
    if (!controller_for_port_locked(dwPort)) {
        SDL_UnlockJoysticks();
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    memset(pCaps, 0, sizeof(XBOX_INPUT_CAPABILITIES));
    pCaps->Type    = 1;   /* XINPUT_DEVTYPE_GAMEPAD */
    pCaps->SubType = 1;   /* XINPUT_DEVSUBTYPE_GAMEPAD */
    pCaps->Flags   = 0;
    SDL_UnlockJoysticks();
    return ERROR_SUCCESS;
}

#include "input_latch.h"

void xbox_InputReloadSettings(void) {}

/* The press counter is fed by the Windows pad thread and window only. */
void xbox_InputLatchEvent(void) {}
void xbox_InputLatchDiagonals(uint32_t ms) { (void)ms; }

int xbox_InputLatchRead(XBOX_GAMEPAD *g)
{
    (void)g;
    return 0;
}

#endif /* _WIN32 */
