/*
 * A read on an asynchronous file object leaves the file's position alone.
 *
 * The Xbox kernel keeps a file's current byte offset only for a synchronous
 * file object (opened with FILE_SYNCHRONOUS_IO_ALERT or _NONALERT). A read
 * with an explicit offset on an asynchronous one does not move it. The host
 * ReadFile moves it to the end of the read whatever the handle, so a loader
 * that keeps its own cursor -- read at the cursor, then set the position past
 * the chunk once the read completes -- advanced twice and skipped every other
 * chunk (Burnout 2's traffic.tra, 128 KB chunks, under RECOMP_ASYNC_IO).
 *
 * Driven through the thunk table, as tests/kernel_io_apc does. Checked, with
 * RECOMP_ASYNC_IO=1:
 *   - asynchronous handle: a read at an explicit offset returns the data and
 *     STATUS_PENDING, and the position stays where it was, at 0 and at a
 *     position the title set itself;
 *   - synchronous handle: a read at an explicit offset moves the position to
 *     the end of the read, as before;
 *   - asynchronous handle on a file kept in memory (RECOMP_FILE_AHEAD): the
 *     same status, bytes, count and position without a read of the file, and
 *     a read past its end still ends as the file system says.
 */
#include "kernel.h"
#include "file_ahead.h"
#include "xbox_memory_layout.h"   /* RECOMP_TLS */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);

extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp;
extern ptrdiff_t g_xbox_mem_offset;

recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static uint8_t *mem;
static int failures;

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-62s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

/* Guest layout. */
enum {
    THUNK_VA  = 0x10000,  /* NtCreateFile, NtReadFile, NtQuery/SetInformationFile */
    STACK_VA  = 0x20000,
    NAME_VA   = 0x30000,  /* path characters */
    ANSI_VA   = 0x30100,  /* ANSI_STRING */
    OA_VA     = 0x30200,  /* OBJECT_ATTRIBUTES */
    IOSB_VA   = 0x30300,
    HANDLE_VA = 0x30400,
    OFFSET_VA = 0x30500,  /* LARGE_INTEGER ByteOffset */
    POS_VA    = 0x30600,  /* FILE_POSITION_INFORMATION */
    BUF_VA    = 0x31000,
};

enum { SLOT_CREATE, SLOT_READ, SLOT_QUERY, SLOT_SET };

#define FILE_POSITION_INFORMATION 14u
#define STATUS_PENDING_U          0x00000103u

static void call(int slot, const uint32_t *args, int n)
{
    uint32_t *sp = (uint32_t *)(mem + STACK_VA);
    int i;

    sp[0] = 0xBEEF0000u | (uint32_t)slot;   /* guest return address */
    for (i = 0; i < n; i++)
        sp[1 + i] = args[i];
    g_esp = STACK_VA;
    g_eax = 0xDEADBEEFu;
    recomp_lookup_kernel(*(uint32_t *)(mem + THUNK_VA + 4 * slot))();
}

/* options: 0x20 (FILE_SYNCHRONOUS_IO_NONALERT) or 0, asynchronous. */
static uint32_t open_path(const char *path, uint32_t options)
{
    uint32_t args[9] = { HANDLE_VA, 0x80100000u /* GENERIC_READ|SYNCHRONIZE */,
                         OA_VA, IOSB_VA, 0 /* AllocationSize */,
                         0x80 /* FILE_ATTRIBUTE_NORMAL */,
                         1 /* FILE_SHARE_READ */, 1 /* FILE_OPEN */, options };

    strcpy((char *)mem + NAME_VA, path);
    *(uint16_t *)(mem + ANSI_VA)     = (uint16_t)strlen(path);
    *(uint16_t *)(mem + ANSI_VA + 2) = (uint16_t)strlen(path) + 1;
    *(uint32_t *)(mem + ANSI_VA + 4) = NAME_VA;
    *(uint32_t *)(mem + OA_VA)     = 0;         /* RootDirectory */
    *(uint32_t *)(mem + OA_VA + 4) = ANSI_VA;   /* ObjectName */
    *(uint32_t *)(mem + OA_VA + 8) = 0x40;      /* OBJ_CASE_INSENSITIVE */
    call(SLOT_CREATE, args, 9);
    return g_eax == 0 ? *(uint32_t *)(mem + HANDLE_VA) : 0;
}

static uint32_t open_file(uint32_t options)
{
    return open_path("\\Device\\CdRom0\\chunks.bin", options);
}

static uint32_t read_at(uint32_t handle, uint32_t offset, uint32_t length)
{
    uint32_t args[8] = { handle, 0, 0, 0, IOSB_VA, BUF_VA, length, OFFSET_VA };
    *(uint32_t *)(mem + OFFSET_VA)     = offset;
    *(uint32_t *)(mem + OFFSET_VA + 4) = 0;
    memset(mem + BUF_VA, 0, length);
    call(SLOT_READ, args, 8);
    return g_eax;
}

static long long position(uint32_t handle)
{
    uint32_t args[5] = { handle, IOSB_VA, POS_VA, 8, FILE_POSITION_INFORMATION };
    memset(mem + POS_VA, 0xCC, 8);
    call(SLOT_QUERY, args, 5);
    return g_eax == 0 ? *(long long *)(mem + POS_VA) : -1;
}

static void set_position(uint32_t handle, uint32_t pos)
{
    uint32_t args[5] = { handle, IOSB_VA, POS_VA, 8, FILE_POSITION_INFORMATION };
    *(uint32_t *)(mem + POS_VA)     = pos;
    *(uint32_t *)(mem + POS_VA + 4) = 0;
    call(SLOT_SET, args, 5);
}

int main(void)
{
    char dir[MAX_PATH], file[MAX_PATH], songs[MAX_PATH], song[MAX_PATH], detail[160];
    FILE *f;
    uint32_t h, st;
    long long pos;
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    putenv((char *)"RECOMP_ASYNC_IO=1");
    putenv((char *)"RECOMP_FILE_AHEAD=songs");

    mem = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT,
                       PAGE_READWRITE);
    if (!mem) {
        printf("guest memory stand-in not allocated\n");
        return 1;
    }
    g_xbox_mem_offset = (ptrdiff_t)mem;

    /* A host directory standing in for the disc, holding one file of 64
     * bytes: 0, 1, 2, ... */
    GetTempPathA(sizeof dir, dir);
    strcat(dir, "xr_async_read");
    CreateDirectoryA(dir, NULL);
    snprintf(file, sizeof file, "%s/chunks.bin", dir);
    f = fopen(file, "wb");
    if (!f) {
        printf("cannot create %s\n", file);
        return 1;
    }
    for (i = 0; i < 64; i++)
        fputc(i, f);
    fclose(f);
    snprintf(songs, sizeof songs, "%s/songs", dir);
    CreateDirectoryA(songs, NULL);
    snprintf(song, sizeof song, "%s/one.bin", songs);
    f = fopen(song, "wb");
    if (!f) {
        printf("cannot create %s\n", song);
        return 1;
    }
    for (i = 0; i < 64; i++)
        fputc(100 + i, f);
    fclose(f);

    *(uint32_t *)(mem + THUNK_VA)      = 0x80000000u | 190u;  /* NtCreateFile */
    *(uint32_t *)(mem + THUNK_VA + 4)  = 0x80000000u | 219u;  /* NtReadFile */
    *(uint32_t *)(mem + THUNK_VA + 8)  = 0x80000000u | 211u;  /* NtQueryInformationFile */
    *(uint32_t *)(mem + THUNK_VA + 12) = 0x80000000u | 226u;  /* NtSetInformationFile */
    xbox_kernel_set_thunk_address(THUNK_VA, 4);
    xbox_kernel_init();
    xbox_path_init(dir, dir);
    xbox_kernel_bridge_init();

    /* Asynchronous. */
    h = open_file(0);
    snprintf(detail, sizeof detail, "status 0x%08X", g_eax);
    check(h != 0, "async: NtCreateFile opens the stand-in disc file", detail);
    if (h) {
        st = read_at(h, 8, 4);
        snprintf(detail, sizeof detail, "status 0x%08X", st);
        check(st == STATUS_PENDING_U && mem[BUF_VA] == 8 && mem[BUF_VA + 3] == 11,
              "async: a read at offset 8 returns its data, pending", detail);
        pos = position(h);
        snprintf(detail, sizeof detail, "position %lld", pos);
        check(pos == 0, "async: the position stays at 0", detail);

        /* The loader's pattern: read a chunk at the file's position, then
         * once it completes move the position on by the chunk's size. */
        set_position(h, 16);
        read_at(h, (uint32_t)position(h), 8);
        pos = position(h);
        snprintf(detail, sizeof detail, "position %lld", pos);
        check(pos == 16, "async: a position the title set stays where it was",
              detail);
        set_position(h, (uint32_t)position(h) + 8);
        read_at(h, (uint32_t)position(h), 8);
        snprintf(detail, sizeof detail, "chunk starts with byte %u", mem[BUF_VA]);
        check(mem[BUF_VA] == 24 && mem[BUF_VA + 7] == 31,
              "async: the next chunk is the one after, not the one past it",
              detail);
    }

    /* Synchronous: the kernel keeps the position, at the end of the read. */
    h = open_file(0x20);
    snprintf(detail, sizeof detail, "status 0x%08X", g_eax);
    check(h != 0, "sync: NtCreateFile opens the stand-in disc file", detail);
    if (h) {
        st = read_at(h, 8, 4);
        snprintf(detail, sizeof detail, "status 0x%08X", st);
        check(st == 0 && mem[BUF_VA] == 8, "sync: a read at offset 8 succeeds",
              detail);
        pos = position(h);
        snprintf(detail, sizeof detail, "position %lld", pos);
        check(pos == 12, "sync: the position moves to the end of the read",
              detail);
    }

    /* A file kept in memory. That the bytes come from there shows by changing
     * the file after its start was read; no title does that to its music. */
    for (i = 0; i < 500 && !file_ahead_idle(); i++)
        Sleep(10);
    f = fopen(song, "r+b");
    check(f != NULL, "ahead: the file can be changed behind it", NULL);
    for (i = 0; f && i < 64; i++)
        fputc(0, f);
    if (f)
        fclose(f);
    h = open_path("\\Device\\CdRom0\\songs\\one.bin", 0);
    check(h != 0, "ahead: NtCreateFile opens the kept file", NULL);
    if (h && f) {
        st = read_at(h, 8, 16);
        snprintf(detail, sizeof detail, "status 0x%08X, first byte %u", st, mem[BUF_VA]);
        check(st == STATUS_PENDING_U && mem[BUF_VA] == 108 && mem[BUF_VA + 15] == 123,
              "ahead: a read gives the kept bytes, pending", detail);
        snprintf(detail, sizeof detail, "status 0x%08X, %u bytes",
                 *(uint32_t *)(mem + IOSB_VA), *(uint32_t *)(mem + IOSB_VA + 4));
        check(*(uint32_t *)(mem + IOSB_VA) == 0 && *(uint32_t *)(mem + IOSB_VA + 4) == 16,
              "ahead: the status block says success and 16 bytes", detail);
        pos = position(h);
        snprintf(detail, sizeof detail, "position %lld", pos);
        check(pos == 0, "ahead: the position stays at 0", detail);
        read_at(h, 60, 16);
        snprintf(detail, sizeof detail, "%u bytes", *(uint32_t *)(mem + IOSB_VA + 4));
        check(*(uint32_t *)(mem + IOSB_VA + 4) == 4 && mem[BUF_VA + 3] == 163 && mem[BUF_VA + 4] == 0,
              "ahead: a read over the end gives what is left", detail);
        st = read_at(h, 64, 16);
        snprintf(detail, sizeof detail, "status 0x%08X", st);
        check(st == 0xC0000011u,
              "ahead: a read at the end is the end of the file", detail);
    }

    DeleteFileA(song);
    RemoveDirectoryA(songs);
    DeleteFileA(file);
    RemoveDirectoryA(dir);
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
