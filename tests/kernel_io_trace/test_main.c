/*
 * The per-event diagnostic lines of the kernel bridge, and what caps them.
 *
 * A title that streams its assets makes thousands of NtReadFile, NtCreateFile
 * and NtCreateEvent calls, and each one used to write a line to stderr. The
 * lines are cheap to read and dear to write: a sampling profile of one title
 * put 48% of its main thread in WriteFile while the log went to a slow disk.
 * They now print the first few of each kind, say once that they have gone
 * quiet, and print all of them under RECOMP_IO_TRACE=1. The periodic
 * "[KERNEL] summary" backs off, and RECOMP_KERNEL_SUMMARY sets its rate.
 *
 * Driven through the thunk table, as tests/kernel_read_eof does, with a buffer
 * standing in for guest memory and a host directory standing in for the disc.
 * The switches are read once and cached, so each mode is its own process:
 *   default  nothing set
 *   all      RECOMP_IO_TRACE=1, RECOMP_KERNEL_SUMMARY=1
 *   off      RECOMP_IO_TRACE=0, RECOMP_KERNEL_SUMMARY=0
 *
 * Checked, 40 events of each kind (20 good reads, 20 past the end):
 *   - [FILE] opens, [PATH] translations, [READ] lines, [BRIDGE] NtCreateEvent
 *     lines and the DVD IOCTL line: 16 of each by default, with one notice
 *     naming the switch; all of them under "all"; "0" is off, not on;
 *   - failures are not capped: every failed open still prints FAILED, and a
 *     read that fails for a reason other than the end of the file has a
 *     budget of its own;
 *   - a DVD IOCTL prints once per distinct code;
 *   - the kernel summary doubles its gap by default, is fixed by
 *     RECOMP_KERNEL_SUMMARY=<seconds> and is silent at 0.
 */
#include "kernel.h"
#include "kernel_trace.h"       /* XBOX_TRACE_FREE */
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

#define EVENTS 40

static uint8_t *mem;
static int failures;
static char g_log[MAX_PATH + 32];

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-66s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

/* Guest layout. */
enum {
    THUNK_VA   = 0x10000,
    STACK_VA   = 0x20000,
    NAME_VA    = 0x30000,  /* path characters */
    ANSI_VA    = 0x30100,  /* ANSI_STRING */
    OA_VA      = 0x30200,  /* OBJECT_ATTRIBUTES */
    IOSB_VA    = 0x30300,
    HANDLE_VA  = 0x30400,
    OFFSET_VA  = 0x30500,  /* LARGE_INTEGER ByteOffset */
    BUF_VA     = 0x31000,
};

enum { SLOT_CREATE, SLOT_OPEN, SLOT_READ, SLOT_EVENT, SLOT_CLOSE, SLOT_IOCTL,
       SLOT_COUNT };

#define STATUS_EOF         0xC0000011u
#define CDROM_HANDLE       0xDECD0001u    /* the bridge's synthetic DVD device */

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

static void set_name(const char *path)
{
    strcpy((char *)mem + NAME_VA, path);
    *(uint16_t *)(mem + ANSI_VA)     = (uint16_t)strlen(path);
    *(uint16_t *)(mem + ANSI_VA + 2) = (uint16_t)strlen(path) + 1;
    *(uint32_t *)(mem + ANSI_VA + 4) = NAME_VA;
    *(uint32_t *)(mem + OA_VA)     = 0;         /* RootDirectory */
    *(uint32_t *)(mem + OA_VA + 4) = ANSI_VA;   /* ObjectName */
    *(uint32_t *)(mem + OA_VA + 8) = 0x40;      /* OBJ_CASE_INSENSITIVE */
}

/* NtCreateFile, FILE_OPEN, synchronous. Returns the handle, 0 on failure. */
static uint32_t create_file(const char *path)
{
    uint32_t args[9] = { HANDLE_VA, 0x80100000u /* GENERIC_READ|SYNCHRONIZE */,
                         OA_VA, IOSB_VA, 0, 0, 1 /* FILE_SHARE_READ */,
                         1 /* FILE_OPEN */, 0x20 /* SYNCHRONOUS_IO_NONALERT */ };

    set_name(path);
    call(SLOT_CREATE, args, 9);
    return g_eax == 0 ? *(uint32_t *)(mem + HANDLE_VA) : 0;
}

static void open_missing(const char *path)
{
    uint32_t args[6] = { HANDLE_VA, 0x80100000u, OA_VA, IOSB_VA, 1,
                         0x20 };

    set_name(path);
    call(SLOT_OPEN, args, 6);
}

static void close_handle(uint32_t h)
{
    uint32_t args[1] = { h };

    call(SLOT_CLOSE, args, 1);
}

static void read_at(uint32_t handle, uint32_t offset, uint32_t length)
{
    uint32_t args[8] = { handle, 0, 0, 0, IOSB_VA, BUF_VA, length, OFFSET_VA };

    *(uint32_t *)(mem + OFFSET_VA)     = offset;
    *(uint32_t *)(mem + OFFSET_VA + 4) = 0;
    call(SLOT_READ, args, 8);
}

static void create_event(void)
{
    uint32_t args[4] = { HANDLE_VA, 0, 0 /* NotificationEvent */, 0 };

    call(SLOT_EVENT, args, 4);
    if (g_eax == 0)
        close_handle(*(uint32_t *)(mem + HANDLE_VA));
}

static void dvd_ioctl(uint32_t code)
{
    uint32_t args[10] = { CDROM_HANDLE, 0, 0, 0, IOSB_VA, code, 0, 0, 0, 0 };

    call(SLOT_IOCTL, args, 10);
}

/* Occurrences of s in the captured stderr so far. */
static int count(const char *s)
{
    static char buf[1 << 22];
    FILE *f;
    size_t n;
    int c = 0;
    const char *p;

    fflush(stderr);
    f = fopen(g_log, "rb");
    if (!f) return -1;
    n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    for (p = buf; (p = strstr(p, s)) != NULL; p += strlen(s))
        c++;
    return c;
}

/* Does the log hold `lines` of what, with `notice` notices that name it? */
static void check_kind(const char *what, const char *pattern, int all,
                       int lines_all, const char *notice, int total)
{
    char label[160], detail[160];
    int want = all ? lines_all : XBOX_TRACE_FREE;
    int got = count(pattern);

    snprintf(label, sizeof label, "%s: %d of %d lines", what, want, total);
    snprintf(detail, sizeof detail, "found %d", got);
    check(got == want, label, detail);
    if (notice) {
        snprintf(label, sizeof label, "%s: %s", what,
                 all ? "no notice under RECOMP_IO_TRACE=1"
                     : "one notice that names the switch");
        snprintf(detail, sizeof detail, "found %d", count(notice));
        check(count(notice) == (all ? 0 : 1), label, detail);
    }
}

int main(int argc, char **argv)
{
    char dir[MAX_PATH], file[MAX_PATH];
    const char *mode = argc > 1 ? argv[1] : "default";
    int all = strcmp(mode, "all") == 0;
    int off = strcmp(mode, "off") == 0;
    int i, before, after, summaries, expected_gap_ms;
    uint32_t h;
    FILE *f;

    setvbuf(stdout, NULL, _IONBF, 0);
    printf("mode %s\n", mode);

    /* Every failed open must print, so the missing-file report (which would
     * silence the repeats of a path it has named) is off. */
    _putenv_s("RECOMP_MISSING_FILES", "0");
    if (all) {
        _putenv_s("RECOMP_IO_TRACE", "1");
        _putenv_s("RECOMP_KERNEL_SUMMARY", "1");
    } else if (off) {
        _putenv_s("RECOMP_IO_TRACE", "0");
        _putenv_s("RECOMP_KERNEL_SUMMARY", "0");
    }

    mem = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT,
                       PAGE_READWRITE);
    if (!mem) {
        printf("guest memory stand-in not allocated\n");
        return 1;
    }
    g_xbox_mem_offset = (ptrdiff_t)mem;

    /* A host directory standing in for the disc, holding one 4-byte file. */
    GetTempPathA(sizeof dir, dir);
    strcat(dir, "xr_io_trace");
    CreateDirectoryA(dir, NULL);
    snprintf(file, sizeof file, "%s\\io.bin", dir);
    snprintf(g_log, sizeof g_log, "%s\\stderr.log", dir);
    f = fopen(file, "wb");
    if (!f) {
        printf("cannot create %s\n", file);
        return 1;
    }
    fwrite("EOF!", 1, 4, f);
    fclose(f);
    /* The lines are read back from the file, so stderr goes there. */
    if (!freopen(g_log, "w", stderr))
        return 2;

    *(uint32_t *)(mem + THUNK_VA)      = 0x80000000u | 190u;  /* NtCreateFile */
    *(uint32_t *)(mem + THUNK_VA + 4)  = 0x80000000u | 202u;  /* NtOpenFile */
    *(uint32_t *)(mem + THUNK_VA + 8)  = 0x80000000u | 219u;  /* NtReadFile */
    *(uint32_t *)(mem + THUNK_VA + 12) = 0x80000000u | 189u;  /* NtCreateEvent */
    *(uint32_t *)(mem + THUNK_VA + 16) = 0x80000000u | 187u;  /* NtClose */
    *(uint32_t *)(mem + THUNK_VA + 20) = 0x80000000u | 196u;  /* NtDeviceIoControlFile */
    xbox_kernel_set_thunk_address(THUNK_VA, SLOT_COUNT);
    xbox_kernel_init();
    xbox_path_init(dir, dir);
    xbox_kernel_bridge_init();

    /* Opens: each one translates a path and logs its success. */
    h = 0;
    for (i = 0; i < EVENTS; i++) {
        uint32_t got = create_file("\\Device\\CdRom0\\io.bin");
        if (!h) h = got;
        else if (got) close_handle(got);
    }
    check(h != 0, "NtCreateFile opens the stand-in disc file", NULL);
    if (!h)
        goto done;
    check_kind("[FILE] opens", "(disp 1 opts 0x", all, EVENTS,
               "[IO] [FILE] open:", EVENTS);
    check_kind("[PATH] translations", "  [PATH] ", all, EVENTS,
               "[IO] [PATH]:", EVENTS);

    /* Failures print every time, past any cap. */
    before = count("FAILED");
    for (i = 0; i < EVENTS; i++)
        open_missing("\\Device\\CdRom0\\missing.bin");
    after = count("FAILED");
    {
        char detail[80];
        snprintf(detail, sizeof detail, "%d FAILED lines", after - before);
        check(after - before == EVENTS,
              "failed opens: every one prints FAILED, past the cap", detail);
    }

    /* Reads: half inside the file, half past its end. */
    for (i = 0; i < EVENTS / 2; i++)
        read_at(h, 0, 4);
    for (i = 0; i < EVENTS / 2; i++)
        read_at(h, 0x20000, 4);
    check_kind("[READ] lines", "  [READ] from=", all, EVENTS,
               "[IO] [READ]:", EVENTS);

    /* A read that fails for another reason is counted on its own. */
    before = count("  [READ] from=");
    for (i = 0; i < EVENTS / 2; i++)
        read_at(0x7777u, 0, 4);
    after = count("  [READ] from=");
    {
        char detail[120];
        snprintf(detail, sizeof detail, "status 0x%08X, %d more lines",
                 g_eax, after - before);
        check((g_eax >> 30) == 3u && g_eax != STATUS_EOF
              && after - before == (all ? EVENTS / 2 : XBOX_TRACE_FREE),
              all ? "failed reads: every line prints"
                  : "failed reads: a budget of their own, not the successes'",
              detail);
    }
    if (!all) {
        char detail[80];
        snprintf(detail, sizeof detail, "found %d", count("[IO] [READ] failed:"));
        check(count("[IO] [READ] failed:") == 1,
              "failed reads: one notice of their own", detail);
    }

    for (i = 0; i < EVENTS; i++)
        create_event();
    check_kind("[BRIDGE] NtCreateEvent", "  [BRIDGE] NtCreateEvent:", all, EVENTS,
               "[IO] [BRIDGE] NtCreateEvent:", EVENTS);

    /* A DVD IOCTL prints once per distinct code, whatever the switch says
     * about the cap on the rest. */
    for (i = 0; i < EVENTS; i++)
        dvd_ioctl(0x2D1400u);
    dvd_ioctl(0x2D0800u);
    {
        char detail[80];
        int n = count("DVD device IOCTL 0x");
        snprintf(detail, sizeof detail, "found %d", n);
        check(n == (all ? EVENTS + 1 : 2),
              all ? "DVD IOCTL: every one prints"
                  : "DVD IOCTL: once per distinct code", detail);
    }

    /* The kernel summary. The default gap is 2 s and doubles; "all" fixes
     * it at 1 s; "off" never prints one. More than 200 calls have been made
     * by now, which is the other condition. */
    expected_gap_ms = all ? 1000 : 2000;
    Sleep((DWORD)expected_gap_ms + 200);
    create_event();                       /* any kernel call */
    summaries = count("[KERNEL] summary:");
    {
        char detail[80];
        snprintf(detail, sizeof detail, "found %d", summaries);
        check(off ? summaries == 0 : summaries >= 1,
              off ? "summary: none at RECOMP_KERNEL_SUMMARY=0"
                  : "summary: the first after the first gap", detail);
    }
    Sleep((DWORD)expected_gap_ms + 200);
    create_event();
    after = count("[KERNEL] summary:");
    {
        char detail[80];
        snprintf(detail, sizeof detail, "%d then %d", summaries, after);
        check(off ? after == 0
                  : all ? after == summaries + 1 : after == summaries,
              off ? "summary: still none"
                  : all ? "summary: another one a fixed gap later"
                        : "summary: none a second gap later; the gap doubled",
              detail);
    }

done:
    DeleteFileA(file);
    fclose(stderr);
    DeleteFileA(g_log);
    RemoveDirectoryA(dir);
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
