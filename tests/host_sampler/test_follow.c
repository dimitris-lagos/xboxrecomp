/* The sampler turned on and off while the program runs (host_sampler_follow):
 * each stretch writes a file of its own samples, and marks may come from
 * other threads all the time. */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "host_sampler.h"

static volatile LONG g_stop;
static int g_fails;

static DWORD WINAPI flips(LPVOID arg)
{
    (void)arg;
    while (!g_stop) {
        host_sampler_mark(1);
        host_sampler_frame(1.0);
        Sleep(1);
    }
    return 0;
}

static void check(int ok, const char *what)
{
    printf("  %s: %s\n", ok ? "PASS" : "FAIL", what);
    g_fails += !ok;
}

/* The file's samples of one thread and its marks, once it is written. */
static int read_file(const char *path, DWORD tid, unsigned *samples, unsigned *marks)
{
    char line[1024];
    unsigned t, n;
    unsigned long id;
    FILE *f;
    int i;

    *samples = *marks = 0;
    for (i = 0; i < 200 && GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES; i++)
        Sleep(20);
    Sleep(300);
    f = fopen(path, "r");
    if (!f)
        return 0;
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "thread %u %lu %u", &t, &id, &n) == 3 && id == tid)
            *samples = n;
        *marks += !strncmp(line, "mark ", 5);
    }
    fclose(f);
    return 1;
}

int main(void)
{
    const char *path = "host_sampler_follow.txt";
    unsigned s1, m1, s2, m2;
    DWORD tid;
    HANDLE th = CreateThread(NULL, 0, flips, NULL, 0, &tid);
    int i;

    remove(path);
    _putenv("RECOMP_SAMPLE_OUT=host_sampler_follow.txt");
    _putenv("RECOMP_SAMPLE_DELAY_S=100");           /* the start's delay, not the menu's */
    _putenv("RECOMP_SAMPLE_PERIOD_MS=2");
    host_sampler_start_from_env();
    host_sampler_follow();
    Sleep(200);
    check(GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES, "off it writes nothing");
    _putenv("RECOMP_SAMPLE=1");
    host_sampler_follow();
    Sleep(1500);
    host_sampler_follow();                          /* another setting changed */
    _putenv("RECOMP_SAMPLE=0");
    host_sampler_follow();
    check(read_file(path, tid, &s1, &m1) && s1 > 50 && m1 > 50, "turned on and off: the samples are written");
    remove(path);
    _putenv("RECOMP_SAMPLE=1");
    host_sampler_follow();
    Sleep(500);
    _putenv("RECOMP_SAMPLE=0");
    host_sampler_follow();
    check(read_file(path, tid, &s2, &m2) && s2 > 10 && s2 < s1 && m2 < m1, "a second stretch has only its own");
    printf("  %u samples and %u marks, then %u and %u\n", s1, m1, s2, m2);
    for (i = 0; i < 6; i++) {
        _putenv(i & 1 ? "RECOMP_SAMPLE=0" : "RECOMP_SAMPLE=1");
        host_sampler_follow();
    }
    g_stop = 1;
    check(WaitForSingleObject(th, 5000) == WAIT_OBJECT_0, "the other threads ran on");
    printf(g_fails ? "FAILED\n" : "PASSED\n");
    return g_fails != 0;
}
