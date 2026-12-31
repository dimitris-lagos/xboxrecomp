/* xbox_InputReloadSettings under a reading thread: every report the title gets
 * is mapped by the one settings file or by the other, never by a mix, and the
 * device layer is told what the file says. The pad here holds everything the
 * two files map differently. */
#include "xinput_xbox.h"
#include "pad_host.h"

#include <stdio.h>
#include <string.h>

static volatile LONG s_starts, s_api = -1;
static char s_player1[96];
static int failures;

void xbox_PadHostStart(int api, const char *player1)
{
    InterlockedIncrement(&s_starts);
    s_api = api;
    snprintf(s_player1, sizeof s_player1, "%s", player1 ? player1 : "");
}

int xbox_PadHostGet(int port, InputRaw *raw, unsigned long *packet)
{
    if (port)
        return 0;
    memset(raw, 0, sizeof *raw);
    raw->src[INPUT_SRC_SOUTH] = 32767;
    raw->src[INPUT_SRC_LEFT_SHOULDER] = 32767;
    raw->lx = 30000;
    raw->ry = -30000;
    *packet = 1;
    return 1;
}

void xbox_PadHostRumble(int port, unsigned short low, unsigned short high)
{
    (void)port; (void)low; (void)high;
}

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (!f) { failures++; return; }
    fputs(text, f);
    fclose(f);
}

static XBOX_GAMEPAD s_want[2];
static volatile LONG s_stop, s_mixed, s_saw[2];

static DWORD WINAPI title_reads(LPVOID unused)
{
    (void)unused;
    while (!s_stop) {
        XBOX_INPUT_STATE st;
        int k;
        if (xbox_InputGetState(0, &st) != ERROR_SUCCESS)
            continue;
        for (k = 0; k < 2 && memcmp(&st.Gamepad, &s_want[k], sizeof s_want[k]); k++)
            ;
        if (k == 2) InterlockedIncrement(&s_mixed);
        else InterlockedIncrement(&s_saw[k]);
    }
    return 0;
}

int main(int argc, char **argv)
{
    char ini[2][600];
    XBOX_INPUT_STATE st;
    HANDLE th[2];
    int i;

    if (argc < 2) return 2;
    snprintf(ini[0], sizeof ini[0], "%s_a.ini", argv[1]);
    snprintf(ini[1], sizeof ini[1], "%s_b.ini", argv[1]);
    write_file(ini[0], "[controller]\nmap_a=south\nmap_white=left_shoulder\nleft_stick=left\nright_stick=right\n");
    write_file(ini[1], "[controller]\napi=xinput\nplayer1=Second\nmap_a=none\nmap_white=none\nmap_y=south\n"
                       "map_x=left_shoulder\nleft_stick=right\nright_stick=left\ndeadzone_left=0\ndeadzone_right=0\n");

    for (i = 0; i < 2; i++) {
        _putenv_s("RECOMP_SETTINGS", ini[i]);
        if (i)
            xbox_InputReloadSettings();
        check(xbox_InputGetState(0, &st) == ERROR_SUCCESS, "the pad reads");
        s_want[i] = st.Gamepad;
        if (!i)
            check(s_api == PAD_API_AUTO && !s_player1[0], "the first file: any layer, no first pad");
    }
    check(s_want[0].bAnalogButtons[XBOX_BUTTON_A] && !s_want[1].bAnalogButtons[XBOX_BUTTON_A]
              && s_want[1].bAnalogButtons[XBOX_BUTTON_Y], "a button moved with the second file");
    check(s_want[0].sThumbLX && !s_want[1].sThumbLX && s_want[1].sThumbLY, "and so did a stick");
    check(s_api == PAD_API_XINPUT && !strcmp(s_player1, "Second"), "the layer and the first pad too");
    check(s_starts == 2, "each load tells the device layer once");

    for (i = 0; i < 2; i++)
        th[i] = CreateThread(NULL, 0, title_reads, NULL, 0, NULL);
    for (i = 0; i < 600; i++) {
        _putenv_s("RECOMP_SETTINGS", ini[i & 1]);
        xbox_InputReloadSettings();
    }
    InterlockedExchange(&s_stop, 1);
    WaitForMultipleObjects(2, th, TRUE, INFINITE);
    printf("  %ld reports by the first file, %ld by the second, %ld mixed\n", s_saw[0], s_saw[1], s_mixed);
    check(s_saw[0] && s_saw[1], "both files were seen by the reading threads");
    check(!s_mixed, "no report was mapped by a mix");
    remove(ini[0]);
    remove(ini[1]);
    printf("%s\n", failures ? "FAILED" : "ok");
    return failures != 0;
}
