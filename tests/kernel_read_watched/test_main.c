/*
 * NtReadFile into memory a GPU back end watches.
 *
 * The write tracker (guest_dirty) keeps watched pages read-only and learns of
 * a write from the fault. ReadFile does not fault on such a page, it fails
 * with ERROR_NOACCESS, so NtReadFile hands the pages back first. A watcher on
 * another thread can protect them again before the read gets there -- a GPU
 * back end re-watches its textures every frame -- and the read then failed.
 * An asynchronous read that fails runs no completion routine, and a title
 * waiting for that completion waited for ever.
 *
 * Here one thread watches the destination buffer in a tight loop while the
 * main thread reads a file into it, many times over.
 *
 * Checked:
 *   - every read succeeds and delivers every byte of the file;
 *   - the tracker sees each read as a write (the watch signature moves).
 */
#include "kernel.h"
#include "guest_dirty.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);

recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

#define REGION   (1u << 20)        /* the watched memory */
#define READ_LEN (64u * 1024 + 300) /* spans pages, not page aligned */
#define READ_AT  4100u
#define ROUNDS   2000

static uint8_t *region;
static volatile LONG stop;

static DWORD WINAPI watcher(LPVOID arg)
{
    uint64_t sig;
    (void)arg;
    while (!stop) {
        guest_dirty_watch(region + READ_AT, READ_LEN, &sig);
        Sleep(0);   /* often, not every instant: the reader's copy must get through */
    }
    return 0;
}

static int failures;

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-62s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

int main(void)
{
    char dir[MAX_PATH], path[MAX_PATH], detail[128];
    uint8_t *data;
    HANDLE f, t;
    DWORD put;
    uint32_t i;
    int round, failed = 0, wrong = 0, unseen = 0;
    NTSTATUS first_bad = 0;

    printf("kernel_read_watched: NtReadFile into watched pages\n");
    region = (uint8_t *)VirtualAlloc(NULL, REGION, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    data = (uint8_t *)malloc(READ_LEN + 8192);
    if (!region || !data || !guest_dirty_init(region, REGION, NULL, 0)) {
        printf("  setup failed\n");
        return 1;
    }
    for (i = 0; i < READ_LEN + 8192; i++)
        data[i] = (uint8_t)(i * 7u + (i >> 9));
    GetTempPathA(sizeof dir, dir);
    snprintf(path, sizeof path, "%skernel_read_watched_%lu.bin", dir, (unsigned long)GetCurrentProcessId());
    f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE || !WriteFile(f, data, READ_LEN + 8192, &put, NULL)) {
        printf("  cannot write %s\n", path);
        return 1;
    }
    CloseHandle(f);
    f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        printf("  cannot open %s\n", path);
        return 1;
    }

    t = CreateThread(NULL, 0, watcher, NULL, 0, NULL);
    for (round = 0; round < ROUNDS; round++) {
        XBOX_IO_STATUS_BLOCK ios;
        LARGE_INTEGER at;
        uint64_t before;
        NTSTATUS st;
        /* A different window of the file each round, so the bytes change. */
        at.QuadPart = (LONGLONG)(round % 8) * 1024;
        guest_dirty_watch(region + READ_AT, READ_LEN, &before);
        memset(&ios, 0, sizeof ios);
        st = xbox_NtReadFile(f, NULL, NULL, NULL, &ios, region + READ_AT, READ_LEN, &at);
        if (st != 0 || ios.Information != READ_LEN) {
            if (!failed++) first_bad = st;
            continue;
        }
        if (memcmp(region + READ_AT, data + at.QuadPart, READ_LEN))
            wrong++;
        if (!guest_dirty_changed(region + READ_AT, READ_LEN, before))
            unseen++;
    }
    InterlockedExchange(&stop, 1);
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    CloseHandle(f);
    DeleteFileA(path);

    snprintf(detail, sizeof detail, "%d of %d failed (first status 0x%08lX)",
             failed, ROUNDS, (unsigned long)first_bad);
    check(failed == 0, "every read succeeds while a watcher re-protects the pages", detail);
    snprintf(detail, sizeof detail, "%d reads delivered other bytes", wrong);
    check(wrong == 0, "every read delivers the file's bytes", detail);
    snprintf(detail, sizeof detail, "%d reads not seen as writes", unseen);
    check(unseen == 0, "the tracker sees every read as a write", detail);

    guest_dirty_shutdown();
    VirtualFree(region, 0, MEM_RELEASE);
    free(data);
    printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
