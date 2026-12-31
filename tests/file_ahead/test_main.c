/*
 * Files a title streams, kept in memory ahead of its reads (file_ahead.h).
 *
 * Every read that is answered must give the bytes of the file, as many as
 * ReadFile would, and a read that is not in memory must be refused, never
 * answered short. Checked: the kept start, the block after the last read, the
 * end of the file, a file one folder below, a file that is not in a named
 * folder, a closed handle, and two handles on one file.
 */
#include "file_ahead.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BLOCK 65536u
#define BIG   (5u * BLOCK + 1000u)
#define SMALL 5000u

static int failures;
static uint8_t buf[BLOCK + 16];

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static uint8_t byte_at(uint32_t i) { return (uint8_t)(i * 7u + (i >> 8) * 13u + (i >> 16)); }

static void make(const char *dir, const char *name, uint32_t n)
{
    char p[MAX_PATH];
    FILE *f;
    uint32_t i;

    snprintf(p, sizeof p, "%s\\%s", dir, name);
    f = fopen(p, "wb");
    if (!f) { printf("cannot create %s\n", name); exit(1); }
    for (i = 0; i < n; i++)
        fputc(byte_at(i), f);
    fclose(f);
}

static HANDLE open_it(const char *dir, const char *name)
{
    char p[MAX_PATH];
    snprintf(p, sizeof p, "%s\\%s", dir, name);
    return CreateFileA(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
}

/* The read gives exactly `want` right bytes and writes nothing past them. */
static int gives(uint32_t token, uint32_t at, uint32_t length, uint32_t want)
{
    uint32_t i, n;

    memset(buf, 0xA5, sizeof buf);
    n = file_ahead_read(token, at, length, buf);
    if (n != want)
        return 0;
    for (i = 0; i < n; i++)
        if (buf[i] != byte_at(at + i))
            return 0;
    return buf[n] == 0xA5;
}

static int settle(void)
{
    int i;
    for (i = 0; i < 500 && !file_ahead_idle(); i++)
        Sleep(10);
    return file_ahead_idle();
}

int main(void)
{
    char base[MAX_PATH], dir[MAX_PATH], below[MAX_PATH];
    wchar_t wbase[MAX_PATH];
    HANDLE big, big2, small_, other;
    uint32_t at;
    int ok;

    setvbuf(stdout, NULL, _IONBF, 0);
    GetTempPathA(sizeof base, base);
    snprintf(base + strlen(base), sizeof base - strlen(base), "xr_file_ahead_%lu",
             (unsigned long)GetCurrentProcessId());
    snprintf(dir, sizeof dir, "%s\\songs", base);
    snprintf(below, sizeof below, "%s\\set1", dir);
    CreateDirectoryA(base, NULL);
    CreateDirectoryA(dir, NULL);
    CreateDirectoryA(below, NULL);
    make(below, "big.bin", BIG);
    make(dir, "small.bin", SMALL);
    make(dir, "empty.bin", 0);
    make(base, "other.bin", SMALL);
    big = open_it(below, "big.bin");
    big2 = open_it(below, "big.bin");
    small_ = open_it(dir, "small.bin");
    other = open_it(base, "other.bin");
    MultiByteToWideChar(CP_ACP, 0, base, -1, wbase, MAX_PATH);

    SetEnvironmentVariableA("RECOMP_FILE_AHEAD", NULL);
    file_ahead_start(wbase);
    file_ahead_open(1, big);
    check(gives(1, 0, BLOCK, 0), "without RECOMP_FILE_AHEAD nothing is answered");

    SetEnvironmentVariableA("RECOMP_FILE_AHEAD", "none;songs");
    file_ahead_start(wbase);
    check(settle(), "the starts are read, a folder that is missing is passed over");

    file_ahead_open(1, big);
    file_ahead_open(2, small_);
    file_ahead_open(3, other);
    check(gives(1, 0, BLOCK, BLOCK), "the first block comes from the kept start");
    check(gives(1, 100, 200, 200), "so does a part of it at any offset");
    check(gives(3, 0, 100, 0), "a file outside the named folders is refused");
    check(gives(9, 0, 100, 0), "a handle that was never opened is refused");
    check(gives(2, 0, BLOCK, SMALL), "a file shorter than the read gives what it has");
    check(gives(2, SMALL, 100, 0), "a read at the end of the file is left to ReadFile");

    /* A song, block after block, with time between the reads. */
    ok = 1;
    for (at = 0; at < BIG; at += BLOCK) {
        const uint32_t want = BIG - at < BLOCK ? BIG - at : BLOCK;
        ok = ok && gives(1, at, BLOCK, want) && settle();
    }
    check(ok, "read in order, every block is there, the short last one too");

    /* A jump: refused once, then the block after it is there. */
    check(gives(1, 3 * BLOCK, BLOCK, 0), "a jump past the kept start is refused");
    settle();
    check(gives(1, 4 * BLOCK, BLOCK, BLOCK), "the block after the jump is there");
    settle();
    check(gives(1, 4 * BLOCK, BLOCK, 0), "a block is given once, then it is refused");

    /* Two handles on one file do not share their next blocks. */
    file_ahead_open(4, big2);
    check(gives(4, 2 * BLOCK, BLOCK, 0), "a second handle starts with no block");
    settle();
    check(gives(4, 3 * BLOCK, BLOCK, BLOCK), "and gets its own");

    file_ahead_close(1);
    check(gives(1, 0, BLOCK, 0), "a closed handle is refused");
    file_ahead_open(1, small_);
    check(gives(1, 0, BLOCK, SMALL), "its number given to another file reads that file");
    file_ahead_close(1);
    file_ahead_close(2);
    file_ahead_close(4);

    CloseHandle(big); CloseHandle(big2); CloseHandle(small_); CloseHandle(other);
    printf("\n%d failure(s)\n", failures);
    fflush(NULL);
    {   /* the kept files are open for the whole run: remove what can be, the
         * rest goes at the next clean-up of the temporary folder */
        char p[MAX_PATH];
        snprintf(p, sizeof p, "%s\\big.bin", below);   DeleteFileA(p);
        snprintf(p, sizeof p, "%s\\small.bin", dir);   DeleteFileA(p);
        snprintf(p, sizeof p, "%s\\empty.bin", dir);   DeleteFileA(p);
        snprintf(p, sizeof p, "%s\\other.bin", base);  DeleteFileA(p);
        RemoveDirectoryA(below); RemoveDirectoryA(dir); RemoveDirectoryA(base);
    }
    return failures ? 1 : 0;
}
