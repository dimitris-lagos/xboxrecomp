/*
 * File I/O APCs: where they run, and what they leave on the guest stack.
 *
 * ReadFileEx hands NtReadFile an APC routine. On hardware it runs in the
 * thread's next alertable wait, which then returns STATUS_USER_APC. The
 * runtime runs it inline by default; xbox_SetDeferredIoApc(1) gives the
 * hardware behaviour, which Fallout: Brotherhood of Steel's streamer needs.
 *
 * Both paths are driven the way a title drives them: through the thunk
 * table, with a buffer standing in for guest memory, as tests/kernel_bridge
 * does. The APC routine is a C function this test hands back from
 * recomp_lookup for a made-up guest VA.
 *
 * Checked:
 *   - inline: the routine runs during NtReadFile, and esp comes back exactly
 *     past NtReadFile's arguments. deliver_one_apc used to add 12 after a
 *     stdcall routine had popped its own 16 bytes.
 *   - deferred: the routine has not run when NtReadFile returns; an alertable
 *     user-mode NtWaitForSingleObjectEx runs it and returns STATUS_USER_APC;
 *     esp is exact after both calls.
 *   - asynchronous (a handle opened without FILE_SYNCHRONOUS_IO_*, deferred
 *     completions): NtReadFile returns STATUS_PENDING and the file I/O thread
 *     reads; a kernel-mode alertable wait is not ended by the completion; a
 *     user-mode alertable wait runs it, whether it arrived before the wait or
 *     during it, and returns STATUS_USER_APC with the buffer and the block
 *     filled. A write with an APC (WriteFileEx) on such a handle works the
 *     same way, and the bytes are in the file when its completion runs.
 *   - the end-of-file check before queueing a read: a file that grew since
 *     its size was last seen is read, and a read at the end still fails at
 *     once with STATUS_END_OF_FILE and completes nothing.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"   /* RECOMP_TLS */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);

extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp;
extern ptrdiff_t g_xbox_mem_offset;

#define APC_VA       0x00005000u   /* "guest" address of the APC routine */
#define APC_CONTEXT  0x0000C0DEu

static uint8_t *mem;
static int apc_runs;
static uint32_t apc_seen_context;

/* VOID NTAPI ApcRoutine(PVOID ApcContext, PIO_STATUS_BLOCK, ULONG):
 * stdcall, so it pops its return address and three arguments. */
static void test_apc(void)
{
    apc_seen_context = *(uint32_t *)(mem + g_esp + 4);
    apc_runs++;
    g_esp += 16;
}

recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va)
{
    return xbox_va == APC_VA ? test_apc : NULL;
}
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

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
    THUNK_VA = 0x10000,   /* NtOpenFile, NtReadFile, NtWaitForSingleObjectEx,
                             NtCreateFile, KeDelayExecutionThread, NtWriteFile,
                             NtClose */
    STACK_VA = 0x20000,
    NAME_VA  = 0x30000,   /* path characters */
    NAME2_VA = 0x30080,   /* the second file's */
    ANSI2_VA = 0x30180,
    OA2_VA   = 0x30280,
    ANSI_VA  = 0x30100,   /* ANSI_STRING */
    OA_VA    = 0x30200,   /* OBJECT_ATTRIBUTES */
    IOSB_VA  = 0x30300,
    HANDLE_VA = 0x30400,
    BUF_VA   = 0x31000,
    BUF2_VA  = 0x31100,
    TIMEOUT_VA = 0x32000,
    OFFSET_VA = 0x32100,  /* LARGE_INTEGER ByteOffset */
};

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

static uint32_t open_file(void)
{
    const char *path = "\\Device\\CdRom0\\apc.bin";
    uint32_t args[6] = { HANDLE_VA, 0x80100000u /* GENERIC_READ|SYNCHRONIZE */,
                         OA_VA, IOSB_VA, 1 /* FILE_SHARE_READ */,
                         0x20 /* FILE_SYNCHRONOUS_IO_NONALERT */ };

    strcpy((char *)mem + NAME_VA, path);
    *(uint16_t *)(mem + ANSI_VA)     = (uint16_t)strlen(path);
    *(uint16_t *)(mem + ANSI_VA + 2) = (uint16_t)strlen(path) + 1;
    *(uint32_t *)(mem + ANSI_VA + 4) = NAME_VA;
    *(uint32_t *)(mem + OA_VA)     = 0;         /* RootDirectory */
    *(uint32_t *)(mem + OA_VA + 4) = ANSI_VA;   /* ObjectName */
    *(uint32_t *)(mem + OA_VA + 8) = 0x40;      /* OBJ_CASE_INSENSITIVE */
    call(0, args, 6);
    return g_eax == 0 ? *(uint32_t *)(mem + HANDLE_VA) : 0;
}

/* The same file, opened for asynchronous completion: no FILE_SYNCHRONOUS_IO_*
 * option. NtCreateFile, as XAPI's CreateFile with FILE_FLAG_OVERLAPPED. */
static uint32_t create_async(void)
{
    uint32_t args[9] = { HANDLE_VA, 0x80000000u /* GENERIC_READ */, OA_VA, IOSB_VA,
                         0, 0x80 /* FILE_ATTRIBUTE_NORMAL */, 1 /* FILE_SHARE_READ */,
                         1 /* FILE_OPEN */, 0 };
    call(3, args, 9);
    return g_eax == 0 ? *(uint32_t *)(mem + HANDLE_VA) : 0;
}

/* A second file, created for asynchronous reading and writing. */
static uint32_t create_async_rw(const char *path)
{
    uint32_t args[9] = { HANDLE_VA, 0xC0000000u /* GENERIC_READ|GENERIC_WRITE */,
                         OA2_VA, IOSB_VA, 0, 0x80, 0,
                         5 /* FILE_OVERWRITE_IF */, 0 };

    strcpy((char *)mem + NAME2_VA, path);
    *(uint16_t *)(mem + ANSI2_VA)     = (uint16_t)strlen(path);
    *(uint16_t *)(mem + ANSI2_VA + 2) = (uint16_t)strlen(path) + 1;
    *(uint32_t *)(mem + ANSI2_VA + 4) = NAME2_VA;
    *(uint32_t *)(mem + OA2_VA)     = 0;
    *(uint32_t *)(mem + OA2_VA + 4) = ANSI2_VA;
    *(uint32_t *)(mem + OA2_VA + 8) = 0x40;
    call(3, args, 9);
    return g_eax == 0 ? *(uint32_t *)(mem + HANDLE_VA) : 0;
}

static void close_handle(uint32_t handle)
{
    uint32_t args[1] = { handle };
    call(6, args, 1);
}

/* KeDelayExecutionThread(mode, alertable, -ms), as SleepEx does. */
static void delay(uint32_t mode, uint32_t alertable, int ms)
{
    uint32_t args[3] = { mode, alertable, TIMEOUT_VA };
    *(int64_t *)(mem + TIMEOUT_VA) = -(int64_t)ms * 10000;
    call(4, args, 3);
}

/* From offset 0 each time. A sequential second read would start at the end
 * of the 4-byte file and fail with STATUS_END_OF_FILE, and a read that fails
 * before it is queued runs no APC (tests/kernel_read_eof). */
static void read_with_apc(uint32_t handle)
{
    uint32_t args[8] = { handle, 0, APC_VA, APC_CONTEXT, IOSB_VA,
                         BUF_VA, 4, OFFSET_VA };

    memset(mem + OFFSET_VA, 0, 8);
    call(1, args, 8);
}

int main(void)
{
    char dir[MAX_PATH], file[MAX_PATH], detail[160];
    FILE *f;
    uint32_t h;

    setvbuf(stdout, NULL, _IONBF, 0);

    mem = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT,
                       PAGE_READWRITE);
    if (!mem) {
        printf("guest memory stand-in not allocated\n");
        return 1;
    }
    g_xbox_mem_offset = (ptrdiff_t)mem;

    /* A host directory standing in for the disc, holding one file. */
    GetTempPathA(sizeof dir, dir);
    strcat(dir, "xr_io_apc");
    CreateDirectoryA(dir, NULL);
    /* A forward slash, which Win32 takes as readily as a backslash. fopen is
     * the C library, not the shim, so nothing normalises a separator for it:
     * with a backslash the file landed beside the directory as
     * "xr_io_apc\\apc.bin" rather than in it, and the open under test then
     * correctly found nothing. One spelling for every caller here. */
    snprintf(file, sizeof file, "%s/apc.bin", dir);
    f = fopen(file, "wb");
    if (!f) {
        printf("cannot create %s\n", file);
        return 1;
    }
    fwrite("APC!", 1, 4, f);
    fclose(f);

    *(uint32_t *)(mem + THUNK_VA)     = 0x80000000u | 202u;  /* NtOpenFile */
    *(uint32_t *)(mem + THUNK_VA + 4) = 0x80000000u | 219u;  /* NtReadFile */
    *(uint32_t *)(mem + THUNK_VA + 8) = 0x80000000u | 234u;  /* NtWaitForSingleObjectEx */
    *(uint32_t *)(mem + THUNK_VA + 12) = 0x80000000u | 190u; /* NtCreateFile */
    *(uint32_t *)(mem + THUNK_VA + 16) = 0x80000000u | 99u;  /* KeDelayExecutionThread */
    *(uint32_t *)(mem + THUNK_VA + 20) = 0x80000000u | 236u; /* NtWriteFile */
    *(uint32_t *)(mem + THUNK_VA + 24) = 0x80000000u | 187u; /* NtClose */
    xbox_kernel_set_thunk_address(THUNK_VA, 7);
    xbox_kernel_init();
    xbox_path_init(dir, dir);
    xbox_kernel_bridge_init();

    h = open_file();
    snprintf(detail, sizeof detail, "status 0x%08X", g_eax);
    check(h != 0, "NtOpenFile opens the stand-in disc file", detail);
    if (!h)
        goto done;

    /* Inline (the default). */
    read_with_apc(h);
    check(g_eax == 0 && memcmp(mem + BUF_VA, "APC!", 4) == 0,
          "inline: NtReadFile reads the file", NULL);
    check(apc_runs == 1 && apc_seen_context == APC_CONTEXT,
          "inline: the APC runs during NtReadFile, with its context", NULL);
    snprintf(detail, sizeof detail, "esp 0x%08X, expected 0x%08X",
             g_esp, STACK_VA + 4 + 32);
    check(g_esp == STACK_VA + 4 + 32,
          "inline: esp is exactly past NtReadFile's arguments", detail);

    /* Deferred. */
    xbox_SetDeferredIoApc(1);
    apc_runs = 0;
    read_with_apc(h);
    check(apc_runs == 0, "deferred: the APC has not run when NtReadFile returns",
          NULL);
    snprintf(detail, sizeof detail, "esp 0x%08X, expected 0x%08X",
             g_esp, STACK_VA + 4 + 32);
    check(g_esp == STACK_VA + 4 + 32,
          "deferred: esp is exactly past NtReadFile's arguments", detail);
    {
        /* Zero timeout, so a regression returns instead of hanging. */
        uint32_t args[4] = { h, 1 /* UserMode */, 1 /* Alertable */,
                             TIMEOUT_VA };
        memset(mem + TIMEOUT_VA, 0, 8);
        call(2, args, 4);
    }
    snprintf(detail, sizeof detail, "status 0x%08X, runs %d", g_eax, apc_runs);
    check(g_eax == 0xC0u && apc_runs == 1,
          "deferred: the alertable wait runs it and returns STATUS_USER_APC",
          detail);
    snprintf(detail, sizeof detail, "esp 0x%08X, expected 0x%08X",
             g_esp, STACK_VA + 4 + 16);
    check(g_esp == STACK_VA + 4 + 16,
          "deferred: esp is exactly past the wait's arguments", detail);

    /* Asynchronous, completions still deferred. */
    {
        uint32_t ah = create_async();
        ULONGLONG t0;

        snprintf(detail, sizeof detail, "status 0x%08X", g_eax);
        check(ah != 0, "async: NtCreateFile opens it for asynchronous I/O", detail);
        if (!ah)
            goto done;

        apc_runs = 0;
        apc_seen_context = 0;
        memset(mem + BUF_VA, 0, 4);
        memset(mem + IOSB_VA, 0xFF, 8);
        read_with_apc(ah);
        snprintf(detail, sizeof detail, "status 0x%08X", g_eax);
        check(g_eax == 0x103u, "async: NtReadFile returns STATUS_PENDING", detail);
        check(apc_runs == 0, "async: the APC has not run when NtReadFile returns", NULL);
        snprintf(detail, sizeof detail, "esp 0x%08X, expected 0x%08X",
                 g_esp, STACK_VA + 4 + 32);
        check(g_esp == STACK_VA + 4 + 32,
              "async: esp is exactly past NtReadFile's arguments", detail);

        /* Long enough for the read to finish: its completion is waiting. */
        delay(0 /* KernelMode */, 1, 200);
        snprintf(detail, sizeof detail, "status 0x%08X, runs %d", g_eax, apc_runs);
        check(g_eax == 0 && apc_runs == 0,
              "async: a kernel-mode alertable wait is not ended by it", detail);

        t0 = GetTickCount64();
        delay(1 /* UserMode */, 1, 5000);
        snprintf(detail, sizeof detail, "status 0x%08X, runs %d, context 0x%08X, %llu ms",
                 g_eax, apc_runs, apc_seen_context,
                 (unsigned long long)(GetTickCount64() - t0));
        check(g_eax == 0xC0u && apc_runs == 1 && apc_seen_context == APC_CONTEXT
              && GetTickCount64() - t0 < 2000,
              "async: a user-mode alertable wait runs the completion at once", detail);
        snprintf(detail, sizeof detail, "status 0x%08X, information %u",
                 *(uint32_t *)(mem + IOSB_VA), *(uint32_t *)(mem + IOSB_VA + 4));
        check(memcmp(mem + BUF_VA, "APC!", 4) == 0 && *(uint32_t *)(mem + IOSB_VA) == 0
              && *(uint32_t *)(mem + IOSB_VA + 4) == 4,
              "async: the buffer and the status block hold the read", detail);
        snprintf(detail, sizeof detail, "esp 0x%08X, expected 0x%08X",
                 g_esp, STACK_VA + 4 + 12);
        check(g_esp == STACK_VA + 4 + 12,
              "async: esp is exactly past the wait's arguments", detail);

        /* The wait at once: the completion usually arrives during it. */
        apc_runs = 0;
        read_with_apc(ah);
        t0 = GetTickCount64();
        delay(1 /* UserMode */, 1, 5000);
        snprintf(detail, sizeof detail, "status 0x%08X, runs %d, %llu ms", g_eax, apc_runs,
                 (unsigned long long)(GetTickCount64() - t0));
        check(g_eax == 0xC0u && apc_runs == 1 && GetTickCount64() - t0 < 2000,
              "async: a completion ends the alertable wait it arrives in", detail);
        close_handle(ah);
    }

    /* An asynchronous write with a completion routine (WriteFileEx). */
    {
        uint32_t wh = create_async_rw("\\Device\\CdRom0\\out.bin");
        uint32_t wargs[8], rargs[8] = { 0, 0, 0, 0, IOSB_VA, BUF2_VA, 4, OFFSET_VA };
        ULONGLONG t0;

        snprintf(detail, sizeof detail, "status 0x%08X", g_eax);
        check(wh != 0, "write: NtCreateFile creates a file for asynchronous I/O", detail);
        if (!wh)
            goto done;
        memcpy(mem + BUF_VA, "DATA", 4);
        memset(mem + OFFSET_VA, 0, 8);
        memset(mem + IOSB_VA, 0xFF, 8);
        apc_runs = 0;
        wargs[0] = wh; wargs[1] = 0; wargs[2] = APC_VA; wargs[3] = APC_CONTEXT;
        wargs[4] = IOSB_VA; wargs[5] = BUF_VA; wargs[6] = 4; wargs[7] = OFFSET_VA;
        call(5, wargs, 8);
        snprintf(detail, sizeof detail, "status 0x%08X, runs %d", g_eax, apc_runs);
        check(g_eax == 0x103u && apc_runs == 0,
              "write: NtWriteFile returns STATUS_PENDING, the APC not run", detail);
        t0 = GetTickCount64();
        delay(1 /* UserMode */, 1, 5000);
        snprintf(detail, sizeof detail, "status 0x%08X, runs %d, block 0x%08X/%u",
                 g_eax, apc_runs, *(uint32_t *)(mem + IOSB_VA),
                 *(uint32_t *)(mem + IOSB_VA + 4));
        check(g_eax == 0xC0u && apc_runs == 1 && GetTickCount64() - t0 < 2000
              && *(uint32_t *)(mem + IOSB_VA) == 0 && *(uint32_t *)(mem + IOSB_VA + 4) == 4,
              "write: the alertable wait runs its completion", detail);
        /* Read back on the same handle with neither an event nor an APC: the
         * read completes at once, and on an asynchronous handle answers
         * STATUS_PENDING all the same (tests/kernel_async_read). */
        rargs[0] = wh;
        memset(mem + BUF2_VA, 0, 4);
        call(1, rargs, 8);
        snprintf(detail, sizeof detail, "status 0x%08X", g_eax);
        check((g_eax == 0 || g_eax == 0x103u) && memcmp(mem + BUF2_VA, "DATA", 4) == 0,
              "write: the bytes are in the file", detail);

        /* The bridge keeps the file's size for the end-of-file check: an
         * asynchronous read sees it (4), a write grows the file to 8, and a
         * read at 4 must still be queued and find the new bytes. */
        rargs[2] = APC_VA; rargs[3] = APC_CONTEXT;
        apc_runs = 0;
        call(1, rargs, 8);                          /* at 0: size now known */
        delay(1, 1, 5000);
        memcpy(mem + BUF_VA, "MORE", 4);
        *(uint32_t *)(mem + OFFSET_VA) = 4;
        call(5, wargs, 8);
        delay(1, 1, 5000);
        memset(mem + BUF2_VA, 0, 4);
        call(1, rargs, 8);                          /* at 4 */
        snprintf(detail, sizeof detail, "status 0x%08X", g_eax);
        check(g_eax == 0x103u, "size: a read past the size seen before is queued once the file grew",
              detail);
        delay(1, 1, 5000);
        snprintf(detail, sizeof detail, "status 0x%08X, runs %d", g_eax, apc_runs);
        check(g_eax == 0xC0u && apc_runs == 3 && memcmp(mem + BUF2_VA, "MORE", 4) == 0,
              "size: and finds the bytes written there", detail);
        *(uint32_t *)(mem + OFFSET_VA) = 8;
        memset(mem + IOSB_VA, 0xFF, 8);
        call(1, rargs, 8);                          /* at the end */
        snprintf(detail, sizeof detail, "status 0x%08X, block 0x%08X, runs %d", g_eax,
                 *(uint32_t *)(mem + IOSB_VA), apc_runs);
        check(g_eax == 0xC0000011u && *(uint32_t *)(mem + IOSB_VA) == 0xFFFFFFFFu
              && apc_runs == 3,
              "size: a read at the end fails at once, completing nothing", detail);
        close_handle(wh);
    }

    /* A poller may close its handle as soon as the status changes, then
     * open the file exclusively (as a cache installer does). The worker
     * must have released its own duplicate before publishing completion. */
    {
        volatile uint32_t *status = (volatile uint32_t *)(mem + IOSB_VA);
        char out[MAX_PATH];
        int i;
        snprintf(out, sizeof out, "%s/out.bin", dir);
        for (i = 0; i < 512; i++) {
            uint32_t wh = create_async_rw("\\Device\\CdRom0\\out.bin");
            uint32_t args[8] = { wh, 0, APC_VA, APC_CONTEXT, IOSB_VA,
                                 BUF_VA, 4, OFFSET_VA };
            ULONGLONG start = GetTickCount64();
            HANDLE reopened;
            if (!wh)
                break;
            memset(mem + OFFSET_VA, 0, 8);
            call(5, args, 8);
            if (g_eax != 0x103u) {
                close_handle(wh);
                break;
            }
            while (*status == 0x103u && GetTickCount64() - start < 5000)
                YieldProcessor();
            close_handle(wh);
            reopened = CreateFileA(out, GENERIC_READ, 0, NULL, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, NULL);
            delay(1, 1, 5000);
            if (reopened == INVALID_HANDLE_VALUE)
                break;
            CloseHandle(reopened);
            if (*status != 0)
                break;
        }
        snprintf(detail, sizeof detail, "%d/512 exclusive reopens", i);
        check(i == 512, "completion: releases the duplicated handle before publication", detail);
    }
    close_handle(h);

done:
    DeleteFileA(file);
    {
        char out[MAX_PATH];
        snprintf(out, sizeof out, "%s/out.bin", dir);
        DeleteFileA(out);
    }
    RemoveDirectoryA(dir);
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
