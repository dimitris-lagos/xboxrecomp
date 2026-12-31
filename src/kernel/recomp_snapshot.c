/*
 * recomp_snapshot.c - State snapshots: where every guest thread is, on demand
 *
 * Why this exists:
 *   A title that freezes leaves no crash dump. Finding where it stopped meant
 *   rerunning it with more logging, rebuilding, and hoping the timing came
 *   out the same; the watchdog sees only the main thread, once, and then ends
 *   the run. A snapshot is the missing view: for every guest thread at the
 *   same moment, written while the title keeps running.
 *
 *   The host call stack is the centre of it. Every lifted function is a C
 *   function named after its guest address (sub_XXXXXXXX), so walking a
 *   thread's host stack gives the title's real call chain, not a guess from
 *   stray words on the guest stack; tools/xstate.py turns the addresses back
 *   into names with the linker map. Beside it: the guest registers, what the
 *   thread is in -- a kernel call (ordinal, arguments, how long) or guest code
 *   a kernel call called back into (the title's main thread runs inside
 *   PsCreateSystemThreadEx, a completion routine inside NtReadFile) -- with
 *   the nesting that led there, the top of its
 *   guest stack, the fibers suspended in recomp_fiber.c with the host stack
 *   each stopped on, who holds the guest CPU, and the recent indirect calls.
 *
 * When:
 *   - stall: frames stop for max(RECOMP_SNAPSHOT_STALL_MS, 20 frame times),
 *     measured from the title's own recent frame rate, so a loading screen at
 *     2 fps does not trip it and a game at 60 fps is caught in seconds. A
 *     second snapshot follows a second later, so what still moves shows up
 *     in a diff. Re-armed by the next frame.
 *   - blocked: every guest thread has been inside one kernel call for a
 *     second and no frame came: a deadlock, caught without waiting for the
 *     stall timeout. Works before the first frame too.
 *   - F12 in the framebuffer window, and xbox_StateSnapshot() from code.
 *
 * Safety: a thread is suspended only while its own state is copied into
 * static buffers -- no allocation, no stdio, no lock it might hold -- and
 * resumed before the next one; the file is written after every thread runs
 * again. Off unless RECOMP_SNAPSHOT names an output directory ("1" means
 * ./snapshots). RECOMP_SNAPSHOT_MAX (default 10) caps the files per run.
 *
 * Host call stacks are walked on Windows x64; elsewhere a snapshot carries
 * the kernel-call and fiber state only.
 */

#include "kernel.h"
#include "xbox_memory_layout.h"
#include "platform/recomp_snapshot_hook.h"
#include "platform/host_sampler.h"
#include "recomp_incident.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#endif

#if defined(_WIN32) && defined(_M_X64) && defined(_MSC_VER)
#define SNAP_HOST_STACKS 1
#endif

extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
extern RECOMP_TLS uint32_t g_ebp, g_seh_ebp;
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern volatile uint64_t g_icall_count;

#define SNAP_LOG_PREFIX     "  [SNAPSHOT] "
#define SNAP_THREADS        32
#define SNAP_FIBERS         16
#define SNAP_STACK_WORDS    256
#define SNAP_ARGS           6
/* Guest stacks live in RAM; a wild esp elsewhere is not read (the MMIO
 * windows above it are trapped device models, and a read has effects). */
#define SNAP_GUEST_READ_END 0x10000000u
#define SNAP_BLOCKED_MS     1000u
/* A stall this long is an incident (recomp_incident.h). */
#define SNAP_INCIDENT_MS    10000u
#define SNAP_NEST           16

enum { SR_EAX, SR_ECX, SR_EDX, SR_EBX, SR_ESP, SR_EBP, SR_ESI, SR_EDI, SR_SEH_EBP, SR_COUNT };
static const char *const s_reg_names[SR_COUNT] = {
    "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi", "seh_ebp"
};

/* One level of what a thread is in: a kernel call (its ordinal), or guest
 * code a kernel call called back into (ordinal 0). */
typedef struct {
    uint32_t ordinal, esp, caller;
    uint64_t since;
} snap_level;

/* One guest thread. Written by the thread itself (its levels) and read by the
 * watcher while the thread is suspended. */
typedef struct {
    volatile LONG     used;
    DWORD             tid;
    HANDLE            thread;
    char              role[24];
    uint32_t         *reg[SR_COUNT];    /* its RECOMP_TLS registers */
    uint32_t         *fs_base;
    volatile int      depth;            /* may exceed SNAP_NEST; only those are kept */
    snap_level        lv[SNAP_NEST];
    volatile LONG     kcalls;
} snap_thread;

/* What a snapshot copies out of one thread. */
typedef struct {
    int      used, alive, suspended;
    DWORD    tid;
    char     role[24];
    uint32_t regs[SR_COUNT], fs_base;
    int      in_kernel;
    uint32_t kordinal, kesp, kcaller, kargs[SNAP_ARGS];
    uint64_t kms;
    int      nest;
    snap_level lv[SNAP_NEST];
    LONG     kcalls;
    int      stack_words;
    uint32_t stack[SNAP_STACK_WORDS];
    int      frames;
    uint64_t frame[XBOX_SNAPSHOT_FRAMES];
} snap_capture;

static snap_thread s_thr[SNAP_THREADS];
static volatile LONG s_thr_count;
static RECOMP_TLS snap_thread *t_me;
/* This thread asked for its place in s_thr while snapshots were off: it takes
 * it at its next kernel call once they are on. */
static RECOMP_TLS int t_waiting;
static RECOMP_TLS char t_role[24];

static volatile LONG s_init;
static volatile LONG s_on;
static char s_dir[512];
static int s_dir_incident;          /* s_dir is the incidents' folder: no files while they are off */
static unsigned s_stall_min_ms = 3000;
static LONG s_max = 10;
static volatile LONG s_seq;
static uint64_t s_start_ms;
static const char *volatile s_request_reason;
static volatile LONG s_request;
/* An incident's folder (recomp_incident.h) the next snapshot goes into. */
static char s_into_dir[600];
static volatile LONG s_into;

/* Watcher state the file reports. */
static volatile uint64_t s_last_frame_ms;
static volatile double s_frame_ms_avg;
static volatile unsigned s_stall_ms;

static uint64_t now_ms(void)
{
    return (uint64_t)GetTickCount64();
}

static const uint8_t *guest_base(void)
{
    return (const uint8_t *)xbox_GetMemoryOffset();
}

/* Copies guest words, or fewer when the range leaves RAM or faults. */
static int guest_read(uint32_t va, uint32_t *out, int words)
{
    uint64_t end = (uint64_t)va + (uint64_t)words * 4u;

    if (va < 0x1000u || va >= SNAP_GUEST_READ_END)
        return 0;
    if (end > SNAP_GUEST_READ_END)
        words = (int)((SNAP_GUEST_READ_END - va) / 4u);
#ifdef _MSC_VER
    __try {
        memcpy(out, guest_base() + va, (size_t)words * 4u);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
#else
    memcpy(out, guest_base() + va, (size_t)words * 4u);
#endif
    return words;
}

/* ---- the guest threads' side --------------------------------------------- */

int xbox_SnapshotOn(void)
{
    return s_on != 0;
}

void xbox_SnapshotRegisterThread(const char *role)
{
    snap_thread *t;

    xbox_SnapshotInit();
    if (!s_on) {
        t_waiting = 1;
        if (role)
            snprintf(t_role, sizeof t_role, "%s", role);
        return;
    }
    t = t_me;
    if (!t) {
        LONG i = InterlockedIncrement(&s_thr_count) - 1;
        if (i >= SNAP_THREADS)
            return;
        t = &s_thr[i];
        t->tid = GetCurrentThreadId();
#ifdef _WIN32
        if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                             &t->thread,
                             THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                             THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
                             FALSE, 0))
            t->thread = NULL;
#endif
        t->reg[SR_EAX] = &g_eax; t->reg[SR_ECX] = &g_ecx; t->reg[SR_EDX] = &g_edx;
        t->reg[SR_EBX] = &g_ebx; t->reg[SR_ESP] = &g_esp; t->reg[SR_EBP] = &g_ebp;
        t->reg[SR_ESI] = &g_esi; t->reg[SR_EDI] = &g_edi; t->reg[SR_SEH_EBP] = &g_seh_ebp;
        t->fs_base = &g_fs_base;
        t_me = t;
        InterlockedExchange(&t->used, 1);
    }
    if (role)
        snprintf(t->role, sizeof t->role, "%s", role);
}

static void level_push(snap_thread *t, uint32_t ordinal, uint32_t caller)
{
    int d = t->depth;

    if (d >= 0 && d < SNAP_NEST) {
        t->lv[d].ordinal = ordinal;
        t->lv[d].esp = g_esp;
        t->lv[d].caller = caller;
        t->lv[d].since = now_ms();
    }
    t->depth = d + 1;
}

static void level_pop(snap_thread *t)
{
    if (t->depth > 0)
        t->depth--;
}

void xbox_SnapshotKernelEnter(uint32_t ordinal)
{
    snap_thread *t = t_me;
    uint32_t caller = 0;

    if (!t) {
        if (!t_waiting || !s_on)
            return;
        t_waiting = 0;
        xbox_SnapshotRegisterThread(t_role[0] ? t_role : NULL);
        t = t_me;
        if (!t)
            return;
    }
    guest_read(g_esp, &caller, 1);
    level_push(t, ordinal ? ordinal : 0xFFFFFFFFu, caller);
    InterlockedIncrement(&t->kcalls);
}

void xbox_SnapshotKernelLeave(void)
{
    snap_thread *t = t_me;

    if (t)
        level_pop(t);
}

void xbox_SnapshotGuestEnter(void)
{
    snap_thread *t = t_me;

    if (t)
        level_push(t, 0, 0);
}

void xbox_SnapshotGuestLeave(void)
{
    snap_thread *t = t_me;

    if (t)
        level_pop(t);
}

/* The innermost level, or NULL when the thread is in none (or deeper than
 * the levels kept). */
static const snap_level *level_top(const snap_thread *t)
{
    int d = t->depth;

    if (d <= 0 || d > SNAP_NEST)
        return NULL;
    return &t->lv[d - 1];
}

/* reason: a string that outlives the call (a literal). */
void xbox_StateSnapshot(const char *reason)
{
    if (!s_on || !s_dir[0])             /* the registry alone (debug window): no files */
        return;
    s_request_reason = reason ? reason : "request";
    InterlockedExchange(&s_request, 1);
}

static void request_hook(const char *why)
{
    xbox_StateSnapshot(why);
}

/* ---- capture ---------------------------------------------------------------- */

#ifdef SNAP_HOST_STACKS
/* The thread's host call stack from its suspended context: x64 unwind data,
 * the way a debugger walks it. A frame without unwind data is a leaf whose
 * return address is on top of the stack. */
static int walk_host_stack(HANDLE th, uint64_t *frame, int max)
{
    CONTEXT ctx;
    int n = 0;

    memset(&ctx, 0, sizeof ctx);
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    if (!GetThreadContext(th, &ctx))
        return 0;
    __try {
        while (n < max && ctx.Rip) {
            DWORD64 image = 0;
            PRUNTIME_FUNCTION fn;

            frame[n++] = ctx.Rip;
            fn = RtlLookupFunctionEntry(ctx.Rip, &image, NULL);
            if (fn) {
                PVOID handler_data = NULL;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx.Rip, fn, &ctx,
                                 &handler_data, &establisher, NULL);
            } else {
                ctx.Rip = *(DWORD64 *)ctx.Rsp;
                ctx.Rsp += 8;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        /* a damaged stack: keep the frames read so far */
    }
    return n;
}
#endif

static void copy_levels(const snap_thread *t, snap_capture *c, uint64_t now)
{
    const snap_level *top = level_top(t);
    int i;

    c->kcalls = t->kcalls;
    c->nest = t->depth < SNAP_NEST ? t->depth : SNAP_NEST;
    if (c->nest < 0)
        c->nest = 0;
    for (i = 0; i < c->nest; i++)
        c->lv[i] = t->lv[i];
    if (top && top->ordinal) {
        c->in_kernel = 1;
        c->kordinal = top->ordinal;
        c->kesp = top->esp;
        c->kcaller = top->caller;
        c->kms = now - top->since;
        guest_read(c->kesp + 4, c->kargs, SNAP_ARGS);
    }
}

static void capture_thread(snap_thread *t, snap_capture *c, uint64_t now)
{
    int i;

    memset(c, 0, sizeof *c);
    if (!t->used)
        return;
    c->used = 1;
    c->tid = t->tid;
    memcpy(c->role, t->role, sizeof c->role);
#ifdef _WIN32
    if (!t->thread || WaitForSingleObject(t->thread, 0) == WAIT_OBJECT_0)
        return;                         /* gone: its registers went with it */
    c->alive = 1;
    if (SuspendThread(t->thread) == (DWORD)-1)
        return;
    c->suspended = 1;

    /* From here until ResumeThread: copies only. */
    for (i = 0; i < SR_COUNT; i++)
        c->regs[i] = *t->reg[i];
    c->fs_base = *t->fs_base;
    copy_levels(t, c, now);
    c->stack_words = guest_read(c->regs[SR_ESP], c->stack, SNAP_STACK_WORDS);
#ifdef SNAP_HOST_STACKS
    c->frames = walk_host_stack(t->thread, c->frame, XBOX_SNAPSHOT_FRAMES);
#endif
    ResumeThread(t->thread);
#else
    /* No suspension here: the kernel-call state is the thread's own writes,
     * read as they stand. */
    (void)i;
    c->alive = 1;
    copy_levels(t, c, now);
#endif
}

/* ---- the file ----------------------------------------------------------------- */

static void put_hex_list(FILE *f, const uint32_t *v, int n)
{
    int i;
    for (i = 0; i < n; i++)
        fprintf(f, "%s\"0x%08X\"", i ? ", " : "", v[i]);
}

static void put_frames(FILE *f, const uint64_t *v, int n)
{
    int i;
    for (i = 0; i < n; i++)
        fprintf(f, "%s\"0x%llX\"", i ? ", " : "", (unsigned long long)v[i]);
}

static void put_regs(FILE *f, const uint32_t *r)
{
    int i;
    for (i = 0; i < SR_COUNT; i++)
        fprintf(f, "%s\"%s\": \"0x%08X\"", i ? ", " : "", s_reg_names[i], r[i]);
}

static void write_file(const char *dir, LONG seq, const char *reason, uint64_t now,
                       const snap_capture *cap, int n,
                       const XBOX_FIBER_VIEW *fib, int nf, int nf_total)
{
    char path[600], tag[24];
    FILE *f;
    int i, j, threads = 0;
    uint64_t base = 0;

    for (i = 0, j = 0; reason[i] && j < (int)sizeof tag - 1; i++) {
        char ch = reason[i];
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-')
            tag[j++] = ch;
    }
    tag[j] = 0;
    snprintf(path, sizeof path, "%s/snapshot-%03ld-%s.json", dir, (long)seq, tag[0] ? tag : "x");
    f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, SNAP_LOG_PREFIX "#%ld %s: cannot write %s\n", (long)seq, reason, path);
        fflush(stderr);
        return;
    }
#ifdef _WIN32
    base = (uint64_t)(uintptr_t)GetModuleHandleA(NULL);
#endif
    fprintf(f, "{\n  \"format\": \"xboxrecomp-snapshot-1\",\n");
    fprintf(f, "  \"seq\": %ld,\n  \"reason\": \"%s\",\n", (long)seq, tag);
    fprintf(f, "  \"uptime_ms\": %llu,\n", (unsigned long long)(now - s_start_ms));
    {
        /* Chosen outside the call: fprintf may be a macro (recomp_log_gate.h),
         * and a directive inside a macro's arguments does not compile. */
#ifdef SNAP_HOST_STACKS
        const char *host_stacks = "true";
#else
        const char *host_stacks = "false";
#endif
        fprintf(f, "  \"host_stacks\": %s,\n", host_stacks);
    }
    fprintf(f, "  \"module_base\": \"0x%llX\",\n", (unsigned long long)base);
    fprintf(f, "  \"frames\": %lu,\n", recomp_snapshot_frames());
    fprintf(f, "  \"ms_since_frame\": %llu,\n", (unsigned long long)(now - s_last_frame_ms));
    fprintf(f, "  \"frame_ms_avg\": %.1f,\n  \"stall_ms\": %u,\n", s_frame_ms_avg, s_stall_ms);
    fprintf(f, "  \"guest_cpu_owner_tid\": %lu,\n", xbox_GuestCpuOwner());
    fprintf(f, "  \"icalls\": %llu,\n  \"icall_recent\": [", (unsigned long long)g_icall_count);
    {
        uint32_t recent[16], idx = g_icall_trace_idx;
        for (i = 0; i < 16; i++)
            recent[i] = g_icall_trace[(idx + (uint32_t)i) & 15];
        put_hex_list(f, recent, 16);
    }
    fprintf(f, "],\n  \"threads\": [");
    for (i = 0; i < n; i++) {
        const snap_capture *c = &cap[i];
        if (!c->used)
            continue;
        fprintf(f, "%s\n    {\"tid\": %lu, \"role\": \"%s\", \"alive\": %s, \"suspended\": %s,",
                threads++ ? "," : "", (unsigned long)c->tid, c->role,
                c->alive ? "true" : "false", c->suspended ? "true" : "false");
        fprintf(f, "\n     \"regs\": {");
        put_regs(f, c->regs);
        fprintf(f, ", \"fs_base\": \"0x%08X\"},", c->fs_base);
        fprintf(f, "\n     \"kernel_calls\": %ld,\n     \"nesting\": [", (long)c->kcalls);
        for (j = 0; j < c->nest; j++)
            fprintf(f, "%s{\"ordinal\": %u, \"ms\": %llu}", j ? ", " : "", c->lv[j].ordinal,
                    (unsigned long long)(now - c->lv[j].since));
        fprintf(f, "],");
        if (c->in_kernel) {
            fprintf(f, "\n     \"kernel_call\": {\"ordinal\": %u, \"caller\": \"0x%08X\", "
                       "\"esp\": \"0x%08X\", \"ms\": %llu, \"args\": [",
                    c->kordinal, c->kcaller, c->kesp, (unsigned long long)c->kms);
            put_hex_list(f, c->kargs, SNAP_ARGS);
            fprintf(f, "]},");
        } else {
            fprintf(f, "\n     \"kernel_call\": null,");
        }
        fprintf(f, "\n     \"host_frames\": [");
        put_frames(f, c->frame, c->frames);
        fprintf(f, "],\n     \"guest_stack\": {\"esp\": \"0x%08X\", \"words\": [", c->regs[SR_ESP]);
        put_hex_list(f, c->stack, c->stack_words);
        fprintf(f, "]}}");
    }
    fprintf(f, "\n  ],\n  \"fibers_suspended\": %d,\n  \"fibers\": [", nf_total);
    for (i = 0; i < nf; i++) {
        uint32_t words[SNAP_STACK_WORDS];
        int nw = guest_read(fib[i].esp, words, SNAP_STACK_WORDS);
        fprintf(f, "%s\n    {\"esp\": \"0x%08X\", \"owner_tid\": %lu, \"thread_context\": %s,",
                i ? "," : "", fib[i].esp, fib[i].owner_tid, fib[i].is_thread ? "true" : "false");
        fprintf(f, "\n     \"regs\": {");
        put_regs(f, fib[i].regs);
        fprintf(f, "},\n     \"host_frames\": [");
        put_frames(f, fib[i].frame, fib[i].frames);
        fprintf(f, "],\n     \"guest_stack\": {\"esp\": \"0x%08X\", \"words\": [", fib[i].esp);
        put_hex_list(f, words, nw);
        fprintf(f, "]}}");
    }
    fprintf(f, "\n  ]\n}\n");
    fclose(f);
    fprintf(stderr, SNAP_LOG_PREFIX "#%ld %s: %d thread(s), %d fiber(s) -> %s\n",
            (long)seq, reason, threads, nf_total, path);
    fflush(stderr);
}

/* dir: s_dir, or an incident's folder (not counted against s_max). */
static void take_into(const char *dir, const char *reason)
{
    static snap_capture cap[SNAP_THREADS];
    static XBOX_FIBER_VIEW fib[SNAP_FIBERS];
    static int warned;
    uint64_t now = now_ms();
    LONG seq;
    int n = (int)s_thr_count, nf, i;

    if (dir == s_dir && s_seq >= s_max) {
        if (!warned) {
            warned = 1;
            fprintf(stderr, SNAP_LOG_PREFIX "%s: the limit of %ld snapshots is reached "
                            "(RECOMP_SNAPSHOT_MAX)\n", reason, (long)s_max);
            fflush(stderr);
        }
        return;
    }
    seq = InterlockedIncrement(&s_seq);
    if (n > SNAP_THREADS)
        n = SNAP_THREADS;
    for (i = 0; i < n; i++)
        capture_thread(&s_thr[i], &cap[i], now);
    /* After every thread runs again: the fiber list takes a lock a
     * suspended thread could have held. */
    nf = recomp_fiber_snapshot(fib, SNAP_FIBERS);
    write_file(dir, seq, reason, now, cap, n, fib, nf < SNAP_FIBERS ? nf : SNAP_FIBERS, nf);
}

static void take(const char *reason)
{
    if (s_dir_incident && !xbox_IncidentOn())
        return;
    take_into(s_dir, reason);
}

/* The incident collector: the watcher writes the next snapshot there. */
static void incident_collect(const char *dir, const char *reason)
{
    (void)reason;
    snprintf(s_into_dir, sizeof s_into_dir, "%s", dir);
    InterlockedExchange(&s_into, 1);
}

/* ---- the live view (recomp_debug_window.c) ------------------------------------ */

/* The same capture as a snapshot's, for a caller that formats it itself. Run
 * from a thread that is not registered: it suspends each registered one. */
int xbox_SnapshotThreads(XBOX_THREAD_VIEW *out, int max)
{
    snap_capture c;                     /* on this stack: no allocation while suspended */
    uint64_t now = now_ms();
    int n = (int)s_thr_count, i, j, k = 0;

    if (!s_on || !out || t_me)          /* a registered caller would suspend itself */
        return 0;
    if (n > SNAP_THREADS)
        n = SNAP_THREADS;
    for (i = 0; i < n && k < max; i++) {
        XBOX_THREAD_VIEW *v;
        capture_thread(&s_thr[i], &c, now);
        if (!c.used)
            continue;
        v = &out[k++];
        memset(v, 0, sizeof *v);
        v->tid = (unsigned long)c.tid;
        memcpy(v->role, c.role, sizeof v->role < sizeof c.role ? sizeof v->role : sizeof c.role);
        v->role[sizeof v->role - 1] = 0;
        v->alive = c.alive;
        v->suspended = c.suspended;
        for (j = 0; j < SR_COUNT && j < 9; j++)
            v->regs[j] = c.regs[j];
        v->kernel_calls = (long)c.kcalls;
        /* The capture keeps only the levels; past SNAP_NEST the count is read
         * again, after the resume: it only says that there were more. */
        v->depth = c.nest < SNAP_NEST ? c.nest : s_thr[i].depth;
        v->nest = c.nest < XBOX_SNAPSHOT_NEST ? c.nest : XBOX_SNAPSHOT_NEST;
        for (j = 0; j < v->nest; j++) {
            v->nest_ordinal[j] = c.lv[j].ordinal;
            v->nest_ms[j] = now - c.lv[j].since;
        }
        v->in_kernel = c.in_kernel;
        v->ordinal = c.kordinal;
        v->caller = c.kcaller;
        v->ms = c.kms;
        v->frames = c.frames;
        for (j = 0; j < c.frames; j++)
            v->frame[j] = c.frame[j];
    }
    return k;
}

/* ---- the watcher ---------------------------------------------------------------- */

/* Every live guest thread has been inside one kernel call for at least ms. */
static int all_in_kernel(uint64_t now, uint64_t ms)
{
    int i, n = (int)s_thr_count, live = 0;

    if (n > SNAP_THREADS)
        n = SNAP_THREADS;
    for (i = 0; i < n; i++) {
        snap_thread *t = &s_thr[i];
        if (!t->used)
            continue;
#ifdef _WIN32
        if (!t->thread || WaitForSingleObject(t->thread, 0) == WAIT_OBJECT_0)
            continue;
#endif
        live++;
        {
            const snap_level *top = level_top(t);
            if (!top || !top->ordinal || now - top->since < ms)
                return 0;
        }
    }
    return live > 0;
}

static DWORD WINAPI watcher_main(LPVOID unused)
{
    unsigned long seen = recomp_snapshot_frames();
    uint64_t followup_at = 0;
    int stall_armed = 1, blocked_armed = 1, incident_armed = 0;

    (void)unused;
    s_last_frame_ms = now_ms();
    for (;;) {
        unsigned long frames;
        const char *req;
        uint64_t now;

        Sleep(100);
        now = now_ms();
        frames = recomp_snapshot_frames();
#ifdef _WIN32
        {
            /* <RECOMP_INCIDENT_DIR>\now, looked for once a second: an
             * incident by hand (scripts, a tester away from the window). */
            static uint64_t next_look;
            const char *base = getenv("RECOMP_INCIDENT_DIR");
            char trig[520];
            if (now >= next_look && base && xbox_IncidentOn()) {
                next_look = now + 1000;
                snprintf(trig, sizeof trig, "%s/now", base);
                if (GetFileAttributesA(trig) != INVALID_FILE_ATTRIBUTES) {
                    DeleteFileA(trig);
                    xbox_Incident("manual");
                }
            }
        }
#endif
        if (frames != seen) {
            uint64_t gap = now - s_last_frame_ms;
            /* The first frames, and the first after a stall, end a gap that
             * is not a frame time: left out of the average. */
            if (seen && gap < s_stall_ms) {
                double per = (double)gap / (double)(frames - seen);
                s_frame_ms_avg = s_frame_ms_avg > 0 ? s_frame_ms_avg * 0.9 + per * 0.1 : per;
            }
            seen = frames;
            s_last_frame_ms = now;
            stall_armed = 1;
            blocked_armed = 1;
            incident_armed = 0;
        }
        {
            double adaptive = s_frame_ms_avg * 20.0;
            s_stall_ms = adaptive > s_stall_min_ms ? (unsigned)adaptive : s_stall_min_ms;
        }

        if (InterlockedExchange(&s_into, 0))
            take_into(s_into_dir, "incident");
        if (InterlockedExchange(&s_request, 0)) {
            req = s_request_reason;
            take(req ? req : "request");
        }
        if (followup_at && now >= followup_at) {
            followup_at = 0;
            take("stall-later");
        }
        if (seen && stall_armed && now - s_last_frame_ms >= s_stall_ms) {
            stall_armed = 0;
            take("stall");
            followup_at = now + 1000;
            incident_armed = 1;
        }
        if (blocked_armed && now - s_last_frame_ms >= SNAP_BLOCKED_MS
            && all_in_kernel(now, SNAP_BLOCKED_MS)) {
            blocked_armed = 0;
            take("blocked");
            incident_armed = 1;
        }
        /* An incident only for a stall that lasts: a title loading a track
         * shows no frame for several seconds every time. */
        if (incident_armed && seen && now - s_last_frame_ms >= SNAP_INCIDENT_MS) {
            incident_armed = 0;
            xbox_Incident("stall");
        }
    }
}

/* The watcher, when RECOMP_SNAPSHOT or the incidents ask for it. Once. */
static void watcher_start(void)
{
    static int running, collecting;
    const char *dir, *v;
    HANDLE h;

    if (running) {
        if (!collecting && xbox_IncidentOn()) {     /* turned on since */
            collecting = 1;
            xbox_IncidentRegister(incident_collect);
        }
        return;
    }
    dir = getenv("RECOMP_SNAPSHOT");
    /* Incidents need the watcher (stalls) and its captures: without
     * RECOMP_SNAPSHOT its own snapshots go under the incident folder. */
    if ((!dir || !*dir || !strcmp(dir, "0")) && xbox_IncidentOn()) {
        static char inc[460];
        snprintf(inc, sizeof inc, "%s/snapshots", getenv("RECOMP_INCIDENT_DIR"));
        dir = inc;
        s_dir_incident = 1;
    }
    if (!dir || !*dir || !strcmp(dir, "0"))
        return;
    running = 1;
    snprintf(s_dir, sizeof s_dir, "%s", strcmp(dir, "1") ? dir : "snapshots");
    v = getenv("RECOMP_SNAPSHOT_STALL_MS");
    if (v && atoi(v) > 0)
        s_stall_min_ms = (unsigned)atoi(v);
    v = getenv("RECOMP_SNAPSHOT_MAX");
    if (v && atoi(v) > 0)
        s_max = atoi(v);
#ifdef _WIN32
    CreateDirectoryA(s_dir, NULL);
#else
    mkdir(s_dir, 0755);
#endif
    s_start_ms = now_ms();
    s_stall_ms = s_stall_min_ms;
    recomp_snapshot_hook_set(request_hook);
    if (xbox_IncidentOn()) {
        collecting = 1;
        xbox_IncidentRegister(incident_collect);
    }
    InterlockedExchange(&s_on, 1);
    h = CreateThread(NULL, 0, watcher_main, NULL, 0, NULL);
    if (h)
        CloseHandle(h);
    fprintf(stderr, SNAP_LOG_PREFIX "on: a stall (no frame for max(%u ms, 20 frame times)), "
                    "every guest thread in the kernel for %u ms, F12, or "
                    "xbox_StateSnapshot(); at most %ld, written to RECOMP_SNAPSHOT\n",
            s_stall_min_ms, SNAP_BLOCKED_MS, (long)s_max);
    fflush(stderr);
}

void xbox_SnapshotInit(void)
{
    if (InterlockedCompareExchange(&s_init, 1, 0) != 0)
        return;
    watcher_start();
    /* The debug window reads the same thread registry; without
     * RECOMP_SNAPSHOT it is on for the window alone: no watcher, no files. */
    if (xbox_DebugWindowWanted()) {
        InterlockedExchange(&s_on, 1);
        xbox_DebugWindowStart();
    }
}

/* ---- the settings menu ------------------------------------------------------- */

/* On a thread of its own: old folders are removed, a linker map is read, a
 * profile is written. */
static DWORD WINAPI follow_main(LPVOID unused)
{
    static volatile LONG busy;

    (void)unused;
    while (InterlockedCompareExchange(&busy, 1, 0) != 0)
        Sleep(10);                      /* the last one to run sees the last values */
    xbox_IncidentFollow();
    xbox_SnapshotInit();
    watcher_start();
    if (xbox_DebugWindowWanted())
        InterlockedExchange(&s_on, 1);
    xbox_DebugWindowFollow();
    host_sampler_follow();
    InterlockedExchange(&busy, 0);
    return 0;
}

void xbox_DiagnosticsFollowSettings(void)
{
    HANDLE h = CreateThread(NULL, 0, follow_main, NULL, 0, NULL);
    if (h)
        CloseHandle(h);
}
