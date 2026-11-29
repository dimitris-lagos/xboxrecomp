/*
 * host_stacks_log: a thread named "stuck-worker" waits on an event that is
 * never set, the way a stalled thread sits in a wait; the log must name it
 * and show frames in this executable and in the system's wait code.
 */
#include "host_sampler.h"
#include "host_thread_name.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;

#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

#if defined(_WIN32) && defined(_M_X64) && defined(_MSC_VER)
static HANDLE s_never, s_ready;

static DWORD WINAPI stuck_worker(LPVOID unused)
{
    (void)unused;
    host_thread_name(GetCurrentThread(), L"stuck-worker");
    SetEvent(s_ready);
    WaitForSingleObject(s_never, INFINITE);
    return 0;
}

static char *read_all(const char *path)
{
    FILE *f = fopen(path, "rb");
    long n;
    char *b;
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = (char *)calloc(1, (size_t)n + 1);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n)
        b[0] = 0;
    fclose(f);
    return b;
}

int main(void)
{
    char path[MAX_PATH], tmp[MAX_PATH];
    DWORD tid;
    HANDLE th;
    char *log, *line, *end;

    s_never = CreateEventW(NULL, TRUE, FALSE, NULL);
    s_ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    th = CreateThread(NULL, 0, stuck_worker, NULL, 0, &tid);
    CHECK(th != NULL, "thread");
    WaitForSingleObject(s_ready, INFINITE);
    Sleep(50);                          /* inside the wait */

    GetTempPathA(sizeof tmp, tmp);
    GetTempFileNameA(tmp, "hst", 0, path);
    fflush(stderr);
    CHECK(freopen(path, "w", stderr) != NULL, "stderr to a file");
    host_stacks_log("test", tid, 0);    /* the one thread */
    host_stacks_log("all", 0, 1);       /* every thread but this one */
    fflush(stderr);
    freopen("NUL", "w", stderr);

    log = read_all(path);
    CHECK(log != NULL, "log read back");
    if (log) {
        line = strstr(log, "[STACKS] test stuck-worker tid ");
        CHECK(line != NULL, "the focus thread's line: %s", log);
        if (line) {
            end = strchr(line, '\n');
            if (end)
                *end = 0;
            /* The wait itself is in ntdll; the thread's function in this exe. */
            CHECK(strstr(line, "ntdll.dll+0x") != NULL, "a frame in ntdll: %s", line);
            CHECK(strstr(line, "host_stacks_test.exe+0x") != NULL, "a frame in the test: %s", line);
            if (end)
                *end = '\n';
        }
        CHECK(strstr(log, "[STACKS] all stuck-worker tid ") != NULL, "the worker in the full dump");
        CHECK(strstr(log, "[STACKS] test ") == strstr(log, "[STACKS] test stuck-worker"),
              "only the focus thread with all = 0");
        free(log);
    }
    DeleteFileA(path);
    SetEvent(s_never);
    WaitForSingleObject(th, INFINITE);
    printf("%s\n", fails ? "FAILED" : "host_stacks: all passed");
    return fails ? 1 : 0;
}
#else
int main(void)
{
    host_stacks_log("test", 0, 1);      /* nothing to walk here: no output, no crash */
    printf("host_stacks: all passed (no stack walks on this host)\n");
    return 0;
}
#endif
