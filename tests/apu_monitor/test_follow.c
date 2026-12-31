/* The real frame thread and the system's audio outputs while the settings
 * menu changes RECOMP_AUDIO_BACKEND, RECOMP_AUDIO_HOST and RECOMP_INCIDENT
 * under it, and a title's thread takes the APU's lock all the time. The
 * output is silent (RECOMP_MUTE). Exit 77 without an audio device.
 *
 * "apu_follow_test still" plays as long without a change and prints what the
 * output's log counted: what this host does by itself. */
#include "apu_state.h"
#include "apu.h"
#include "apu_xaudio2.h"
#include "platform/recomp_settings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *recomp_lookup(unsigned long address) { (void)address; abort(); }
void *recomp_lookup_manual(unsigned long address) { (void)address; abort(); }

#if defined(_WIN32)
#include <mmsystem.h>

static int failures;
static volatile LONG stop, longest_ms, naps;
static MCPXAPUState *apu;

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static DWORD WINAPI title(LPVOID unused)
{
    (void)unused;
    while (!stop) {
        ULONGLONG t = GetTickCount64();
        qemu_mutex_lock(&apu->lock);
        qemu_mutex_unlock(&apu->lock);
        t = GetTickCount64() - t;
        if ((LONG)t > longest_ms) longest_ms = (LONG)t;
        Sleep(1);
        InterlockedIncrement(&naps);
    }
    return 0;
}

static void set(const char *name, const char *v)
{
    _putenv_s(name, v);
    recomp_settings_changed();
}

/* Frames in the next ms milliseconds; 1500 a second is real time. */
static int frames_in(int ms)
{
    int n = apu->ep_frame_div;
    Sleep((DWORD)ms);
    return apu->ep_frame_div - n;
}

static unsigned count(const char *path, const char *what)
{
    char line[512];
    unsigned n = 0;
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f)) n += strstr(line, what) != NULL;
    if (f) fclose(f);
    return n;
}

static void still(const char *log)
{
    int i;
    set("RECOMP_AUDIO_HOST", "1");
    for (i = 0; i < 5; i++) {
        LONG n = naps;
        Sleep(2000);
        printf("  still: %u starved so far, a nap of 1 ms takes %.1f ms\n",
               count(log, "starve "), 2000.0 / (naps - n + 1));
    }
}

/* The longest starvation the output's log reports. A busy host has some of
 * 10 to 20 ms by itself ("still"); a change that was counted has its whole
 * length, 100 ms and more. */
static double longest_starve(const char *path)
{
    char line[512];
    double ms, top = 0.0;
    const char *at;
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f))
        if (strstr(line, "starve ") && (at = strstr(line, " ms=")) != NULL && (ms = atof(at + 4)) > top)
            top = ms;
    if (f) fclose(f);
    return top;
}

int main(int argc, char **argv)
{
    static uint8_t ram[256u << 10];
    const char *log = "apu_follow.log";
    unsigned before;
    HANDLE th;
    int i, n;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (!freopen(log, "w", stderr)) return 2;
    setvbuf(stderr, NULL, _IONBF, 0);
    _putenv_s("RECOMP_MUTE", "1");
    _putenv_s("RECOMP_APU_PRIORITY", "critical");   /* not a test of the host's load */
    _putenv_s("RECOMP_AUDIO_BACKEND", "auto");
    _putenv_s("RECOMP_AUDIO_HOST", "0");
    _putenv_s("RECOMP_INCIDENT", "0");
    apu = mcpx_apu_init_standalone(ram);
    if (!apu || !xa2_is_active()) {
        puts("no audio device: skipped");
        return 77;
    }
    timeBeginPeriod(1);                             /* as a title's start does */
    mcpx_apu_play_test_tone(apu);
    th = CreateThread(NULL, 0, title, NULL, 0, NULL);
    Sleep(300);
    n = frames_in(1000);
    check(n > 1300 && n < 1700, "it plays at the device's pace");
    check(!count(log, "[AUDIO-HOST]"), "the output's log is off");

    if (argc > 1 && !strcmp(argv[1], "still")) {
        still(log);
        return 0;
    }
    set("RECOMP_AUDIO_HOST", "1");
    Sleep(2300);
    check(count(log, "[AUDIO-HOST] wav=") >= 1, "RECOMP_AUDIO_HOST=1: its lines come");
    set("RECOMP_AUDIO_BACKEND", "waveout");
    Sleep(1000);
    check(count(log, "[AUDIO] output now waveOut") == 1 && xa2_is_active(), "the output changes to waveOut");
    n = frames_in(1000);
    printf("  %d frames in a second\n", n);
    check(n > 1300 && n < 1700, "  and plays at its pace");
    set("RECOMP_AUDIO_BACKEND", "auto");
    naps = 0;
    Sleep(1000);
    printf("  a nap of 1 ms takes %.1f ms\n", 1000.0 / (naps + 1));
    check(count(log, "[AUDIO] output now XAudio2") == 1, "back to XAudio2");
    n = frames_in(1000);
    check(n > 1300 && n < 1700, "  and plays at its pace");
    check(longest_starve(log) < 50.0, "no change was counted as starvation");
    set("RECOMP_AUDIO_HOST", "0");
    Sleep(200);
    before = count(log, "[AUDIO-HOST]");
    Sleep(1500);
    check(count(log, "[AUDIO-HOST]") == before, "RECOMP_AUDIO_HOST=0: no more lines");

    for (i = 0; i < 12; i++) {
        set("RECOMP_AUDIO_BACKEND", i & 1 ? "auto" : "waveout");
        Sleep((DWORD)(i * 25));
    }
    Sleep(1200);
    n = frames_in(1000);
    check(n > 1300 && n < 1700 && xa2_is_active(), "after twelve quick changes it plays on");
    printf("  the title waited %ld ms for the APU at most\n", (long)longest_ms);
    check(longest_ms < 100, "  and the title never waited for a change");
    InterlockedExchange(&stop, 1);
    WaitForSingleObject(th, 5000);
    set("RECOMP_AUDIO_BACKEND", "waveout");         /* in the middle of a change */
    Sleep(20);
    mcpx_apu_play_test_tone(apu);                   /* off: the frame thread may pause */
    mcpx_apu_shutdown(apu);
    check(!xa2_is_active(), "shut down in the middle of a change");
    printf("apu_follow: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}

#else
int main(void) { puts("one output here: skipped"); return 77; }
#endif
