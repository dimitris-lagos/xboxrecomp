/*
 * The completion of one asynchronous read does not pass for the next one's.
 *
 * A title that reads ahead with one OVERLAPPED looks at its status, goes on
 * when it no longer says pending, and queues the next read with the same
 * status block and the same event. The console completes a request at once,
 * as far as the title can see: status and event change together. The I/O
 * thread wrote the status and set the event in two steps. A title that got
 * the CPU between them queued its next read, and the event of the first one
 * then ended the wait for the second, whose data had not arrived: the title
 * used what the buffer held before (Forza Motorsport's cache install on a PC
 * with one processor: "There's a problem with the disc").
 *
 * The status block lies in a write-protected page here. The handler lets each
 * write through and, after the I/O thread's write of the status, holds that
 * thread for a moment: the step between the two, long enough every time.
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

recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

/* Guest layout. */
enum {
    THUNK_VA  = 0x10000,
    STACK_VA  = 0x20000,
    NAME_VA   = 0x30000,
    ANSI_VA   = 0x30100,
    OA_VA     = 0x30200,
    OPEN_VA   = 0x30300,  /* status block of the open */
    HANDLE_VA = 0x30400,
    OFFSET_VA = 0x30500,
    EVENT_VA  = 0x30600,
    IOSB_VA   = 0x40000,  /* alone in its page */
    BUF_VA    = 0x50000,
};

enum { SLOT_CREATE, SLOT_READ, SLOT_CREATE_EVENT, SLOT_WAIT };

#define STATUS_PENDING_U 0x00000103u
#define CHUNK            4096u
#define ROUNDS           20
#define TRAP_FLAG        0x100u

static uint8_t *mem;
static int failures;
static DWORD s_title_thread;
static volatile LONG s_held;            /* status writes the I/O thread was held after */

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-62s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

static void protect_block(DWORD protection)
{
    DWORD old;
    VirtualProtect(mem + IOSB_VA, 4096, protection, &old);
}

static LONG CALLBACK on_exception(EXCEPTION_POINTERS *x)
{
    const EXCEPTION_RECORD *r = x->ExceptionRecord;

    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->ExceptionInformation[0] == 1
        && r->ExceptionInformation[1] - (ULONG_PTR)(mem + IOSB_VA) < 4096) {
        protect_block(PAGE_READWRITE);
        x->ContextRecord->EFlags |= TRAP_FLAG;      /* back here after the write */
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (r->ExceptionCode == EXCEPTION_SINGLE_STEP) {
        protect_block(PAGE_READONLY);
        if (GetCurrentThreadId() != s_title_thread
            && *(volatile uint32_t *)(mem + IOSB_VA) != STATUS_PENDING_U) {
            InterlockedIncrement(&s_held);
            Sleep(30);
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static uint32_t call(int slot, const uint32_t *args, int n)
{
    uint32_t *sp = (uint32_t *)(mem + STACK_VA);
    int i;

    sp[0] = 0xBEEF0000u | (uint32_t)slot;
    for (i = 0; i < n; i++)
        sp[1 + i] = args[i];
    g_esp = STACK_VA;
    g_eax = 0xDEADBEEFu;
    recomp_lookup_kernel(*(uint32_t *)(mem + THUNK_VA + 4 * slot))();
    return g_eax;
}

static uint32_t open_file(void)
{
    const char *path = "\\Device\\CdRom0\\chunks.bin";
    uint32_t args[9] = { HANDLE_VA, 0x80100000u, OA_VA, OPEN_VA, 0, 0x80, 1, 1, 0 };

    strcpy((char *)mem + NAME_VA, path);
    *(uint16_t *)(mem + ANSI_VA)     = (uint16_t)strlen(path);
    *(uint16_t *)(mem + ANSI_VA + 2) = (uint16_t)strlen(path) + 1;
    *(uint32_t *)(mem + ANSI_VA + 4) = NAME_VA;
    *(uint32_t *)(mem + OA_VA)     = 0;
    *(uint32_t *)(mem + OA_VA + 4) = ANSI_VA;
    *(uint32_t *)(mem + OA_VA + 8) = 0x40;
    return call(SLOT_CREATE, args, 9) == 0 ? *(uint32_t *)(mem + HANDLE_VA) : 0;
}

static uint32_t read_chunk(uint32_t file, uint32_t event, uint32_t chunk)
{
    uint32_t args[8] = { file, event, 0, 0, IOSB_VA, BUF_VA, CHUNK, OFFSET_VA };

    *(uint32_t *)(mem + OFFSET_VA)     = chunk * CHUNK;
    *(uint32_t *)(mem + OFFSET_VA + 4) = 0;
    return call(SLOT_READ, args, 8);
}

int main(void)
{
    volatile uint32_t *status;
    char dir[MAX_PATH], path[MAX_PATH], detail[160];
    uint32_t event_args[4] = { EVENT_VA, 0, 0 /* NotificationEvent */, 0 };
    uint32_t file, event, i;
    int early = 0, wrong = 0, not_queued = 0;
    FILE *f;

    setvbuf(stdout, NULL, _IONBF, 0);
    putenv((char *)"RECOMP_ASYNC_IO=1");
    mem = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) {
        printf("guest memory stand-in not allocated\n");
        return 1;
    }
    g_xbox_mem_offset = (ptrdiff_t)mem;
    status = (volatile uint32_t *)(mem + IOSB_VA);

    /* Chunk n of the file holds the byte n + 1. */
    GetTempPathA(sizeof dir, dir);
    strcat(dir, "xr_async_event");
    CreateDirectoryA(dir, NULL);
    snprintf(path, sizeof path, "%s/chunks.bin", dir);
    f = fopen(path, "wb");
    if (!f) {
        printf("cannot create %s\n", path);
        return 1;
    }
    for (i = 0; i < 2 * ROUNDS * CHUNK; i++)
        fputc((int)(i / CHUNK + 1), f);
    fclose(f);

    *(uint32_t *)(mem + THUNK_VA)      = 0x80000000u | 190u;  /* NtCreateFile */
    *(uint32_t *)(mem + THUNK_VA + 4)  = 0x80000000u | 219u;  /* NtReadFile */
    *(uint32_t *)(mem + THUNK_VA + 8)  = 0x80000000u | 189u;  /* NtCreateEvent */
    *(uint32_t *)(mem + THUNK_VA + 12) = 0x80000000u | 233u;  /* NtWaitForSingleObject */
    xbox_kernel_set_thunk_address(THUNK_VA, 4);
    xbox_kernel_init();
    xbox_path_init(dir, dir);
    xbox_kernel_bridge_init();

    file = open_file();
    check(file != 0, "NtCreateFile opens the stand-in disc file", NULL);
    call(SLOT_CREATE_EVENT, event_args, 4);
    event = *(uint32_t *)(mem + EVENT_VA);
    check(g_eax == 0 && event != 0, "NtCreateEvent makes a notification event", NULL);
    if (failures)
        return 1;

    s_title_thread = GetCurrentThreadId();
    AddVectoredExceptionHandler(1, on_exception);
    protect_block(PAGE_READONLY);

    for (i = 0; i < ROUNDS; i++) {
        uint32_t wait_args[3] = { event, 0, 0 };

        /* The first read's end is seen in the status block ... */
        not_queued += read_chunk(file, event, 2 * i) != STATUS_PENDING_U;
        while (*status == STATUS_PENDING_U)
            YieldProcessor();
        /* ... the second one's by its event. */
        not_queued += read_chunk(file, event, 2 * i + 1) != STATUS_PENDING_U;
        if (*status == STATUS_PENDING_U)
            call(SLOT_WAIT, wait_args, 3);
        early += *status == STATUS_PENDING_U;
        wrong += mem[BUF_VA] != (uint8_t)(2 * i + 2);
        while (*status == STATUS_PENDING_U)
            YieldProcessor();
    }

    check(not_queued == 0, "every read is queued", NULL);
    snprintf(detail, sizeof detail, "held %ld times", (long)s_held);
    check(s_held >= ROUNDS, "the I/O thread was held between status and event", detail);
    snprintf(detail, sizeof detail, "%d of %d waits", early, ROUNDS);
    check(early == 0, "a wait ends when its own read is done", detail);
    snprintf(detail, sizeof detail, "%d of %d reads", wrong, ROUNDS);
    check(wrong == 0, "the buffer then holds that read's data", detail);

    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
