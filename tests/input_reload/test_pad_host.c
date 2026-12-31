/* The reader of the host's pads on a made-up XInput (no SDL3): the settings
 * menu lists the pads and waits for a press from a thread of its own while the
 * title reads and the settings are applied again. */
#include <windows.h>
#include <stdio.h>

static HMODULE fake_load(const char *name);
static FARPROC fake_proc(HMODULE m, const char *name);
#define LoadLibraryA fake_load
#define GetProcAddress fake_proc
#include "../../src/input/pad_host_win32.c"
#undef LoadLibraryA
#undef GetProcAddress

static volatile LONG s_buttons, s_number = 1;
static int failures;

static DWORD WINAPI fake_get(DWORD port, XINPUT_STATE *st)
{
    if (port)
        return ERROR_DEVICE_NOT_CONNECTED;
    memset(st, 0, sizeof *st);
    st->dwPacketNumber = (DWORD)s_number;
    st->Gamepad.wButtons = (WORD)s_buttons;
    return ERROR_SUCCESS;
}

static DWORD WINAPI fake_set(DWORD port, XINPUT_VIBRATION *v)
{
    (void)port; (void)v;
    return ERROR_SUCCESS;
}

static HMODULE fake_load(const char *name) { (void)name; return (HMODULE)1; }

static FARPROC fake_proc(HMODULE m, const char *name)
{
    (void)m;
    return !strcmp(name, "XInputGetState") ? (FARPROC)(void (*)(void))fake_get : (FARPROC)(void (*)(void))fake_set;
}

void xbox_InputLatchEvent(void) {}

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static void press(WORD buttons)
{
    InterlockedExchange(&s_buttons, buttons);
    InterlockedIncrement(&s_number);
    Sleep(60);
}

static DWORD WINAPI menu_waits(LPVOID out)
{
    int src = -1, i;
    for (i = 0; i < 2000 && !xbox_PadHostCapturePoll(&src); i++)
        Sleep(1);
    *(int *)out = src;
    return 0;
}

int main(void)
{
    char names[4][96];
    InputRaw raw;
    unsigned long packet;
    int got = -1, i;
    HANDLE th;

    xbox_PadHostStart(PAD_API_AUTO, "");
    Sleep(50);
    check(xbox_PadHostGet(0, &raw, &packet) == 1 && !xbox_PadHostGet(1, &raw, &packet), "one pad, on port 1");
    check(xbox_PadHostList(names[0], sizeof names[0], 4) == 1 && strstr(names[0], "XInput controller"),
          "the list names it");

    press(XINPUT_GAMEPAD_B);
    xbox_PadHostCaptureBegin();             /* B is held: it does not count */
    th = CreateThread(NULL, 0, menu_waits, &got, 0, NULL);
    for (i = 0; i < 200; i++) {
        xbox_PadHostStart(i & 1 ? PAD_API_XINPUT : PAD_API_AUTO, i & 2 ? "One" : "Two");
        xbox_PadHostGet(0, &raw, &packet);
    }
    check(WaitForSingleObject(th, 60) == WAIT_TIMEOUT, "what was held when the wait began is no press");
    press(XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_X);
    WaitForSingleObject(th, INFINITE);
    check(got == INPUT_SRC_WEST, "the press after it is, with the settings applied 200 times meanwhile");
    check(!xbox_PadHostCapturePoll(&got), "and is told once");
    check(!strcmp(s_player1, "One"), "the first pad's name is the last one set");
    printf("%s\n", failures ? "FAILED" : "ok");
    return failures != 0;
}
