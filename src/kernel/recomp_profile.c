/*
 * recomp_profile.c - Per-function timing profile of lifted code
 *
 * Why this exists:
 *   A recompiled title that runs slowly gives the host profiler nothing to
 *   hold on to: the native profile is a wall of sub_XXXXXXXX, and the guest
 *   has no program counter to sample. RECOMP_TRACE_PROFILE counts entries,
 *   which says where the calls go but not where the time goes -- a function
 *   called once that loops for a minute does not show up at all.
 *
 *   Every call between lifted functions already goes through one macro,
 *   RECOMP_ABI_CALL: direct calls, the arms of guarded indirect calls, and
 *   the dispatch of RECOMP_ICALL* and RECOMP_ITAIL. Built with
 *   -DRECOMP_PROFILE, that macro brackets the call with
 *   recomp_profile_enter/leave, which time it on a shadow stack. Per guest
 *   function the result is calls, inclusive min / max / total and self
 *   (exclusive) total; per caller->callee pair, calls. That ranks functions
 *   by where the time is spent, which is also the order worth naming them in
 *   (tools/xprofile.py keeps the runs in a database and answers that).
 *
 * Cost:
 *   Two out-of-line calls, two timestamps and two hash probes per lifted
 *   call; nothing at all without -DRECOMP_PROFILE, where RECOMP_ABI_CALL is
 *   the plain call it always was and this file is empty. The timestamp is the
 *   TSC where there is one: invariant on every CPU recent enough to run a
 *   recompiled title, and an order of magnitude cheaper than
 *   QueryPerformanceCounter. Ticks become seconds at dump time, against the
 *   monotonic clock measured over the same interval.
 *
 * Threads:
 *   Each host thread has its own tables and shadow stack, reached through a
 *   thread-local, so the hot path takes no lock and writes no shared line.
 *   The tables are never freed (a thread that ended still has its numbers)
 *   and are read by the dump without stopping their owners: a dump is a
 *   consistent sum of whole 64-bit counters, give or take the calls in
 *   flight while it runs.
 *
 * Fibers:
 *   recomp_fiber.c runs a guest stack switch as a host fiber switch, so one
 *   host thread can have calls suspended on several host stacks at once. A
 *   single shadow stack per thread would see the resumed context's returns
 *   against the other context's frames. So each context gets its own shadow
 *   stack: the switch detaches the running one (recomp_profile_fiber_leave)
 *   and attaches the resumed context's (recomp_profile_fiber_enter). The time
 *   a context spends suspended is taken out of its open frames on resume, so
 *   the frames of a fiber do not absorb the run time of the other fibers.
 *   A switch the profiler is not told about cannot corrupt the numbers
 *   either: each frame's token names its shadow stack, and a return seen on a
 *   different one, or at a depth that has no open frame, is counted and
 *   discarded rather than charged to a stranger.
 *
 * Calls that do not return:
 *   A guest longjmp unwinds host frames without running their returns, and a
 *   thread can end inside a call. The next return seen below such frames
 *   pops them first (counted as unwound, their time left with the frame that
 *   resumed), so the stack resynchronises at the first return that matches.
 *   The depth is bounded; calls past it are counted but not timed.
 *
 * Output: RECOMP_PROFILE_OUT/profile.json (default "profile" in the working
 * directory), written to a temporary name and renamed over the old one, so a
 * reader never sees half a file: every RECOMP_PROFILE_EVERY_S seconds
 * (default 30, 0 = off), at exit (atexit, the windows' exit hook, the
 * firmware and bugcheck exits) and on request (F12, the snapshot key).
 */

#ifdef RECOMP_PROFILE

#include "recomp_profile.h"
#include "xbox_memory_layout.h"
#include "platform/host_time.h"
#include "platform/recomp_exit_hook.h"
#include "platform/recomp_snapshot_hook.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <sched.h>
#endif

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#define PROF_NOW()      __rdtsc()
#define PROF_CLOCK      "rdtsc"
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
#include <x86intrin.h>
#define PROF_NOW()      __rdtsc()
#define PROF_CLOCK      "rdtsc"
#else
#define PROF_NOW()      xbox_HostNowNs()
#define PROF_CLOCK      "monotonic-ns"
#define PROF_NS_CLOCK   1
#endif

#define PROF_LOG_PREFIX "  [TIMEPROF] "

/* Table sizes, per thread. A title has tens of thousands of functions but a
 * run reaches far fewer; a full table drops the newcomers and says how many
 * calls it dropped, rather than slowing every probe. Powers of two. */
#ifndef RECOMP_PROFILE_FUNC_BITS
#define RECOMP_PROFILE_FUNC_BITS  15
#endif
#ifndef RECOMP_PROFILE_EDGE_BITS
#define RECOMP_PROFILE_EDGE_BITS  16
#endif
#ifndef RECOMP_PROFILE_DEPTH
#define RECOMP_PROFILE_DEPTH      1024
#endif
#ifndef RECOMP_PROFILE_THREADS
#define RECOMP_PROFILE_THREADS    256
#endif

#define FUNC_SLOTS  (1u << RECOMP_PROFILE_FUNC_BITS)
#define EDGE_SLOTS  (1u << RECOMP_PROFILE_EDGE_BITS)
/* Open addressing stays fast only while it is not nearly full, and a probe
 * on the hot path must be bounded whatever the load. */
#define FUNC_LIMIT  (FUNC_SLOTS / 4 * 3)
#define EDGE_LIMIT  (EDGE_SLOTS / 4 * 3)
#define PROBES      32
/* Tokens carry the depth in 16 bits; deeper than that is not even counted
 * as depth (see recomp_profile_enter). */
#define DEPTH_CAP   0xFFFEu

typedef struct prof_func {
    uint32_t va;            /* 0: empty slot (no guest function lives at 0) */
    uint32_t active;        /* activations open on this thread */
    uint64_t calls, completed;
    uint64_t incl_min, incl_max, incl_total, self_total;
} prof_func;

typedef struct prof_edge {
    uint32_t caller, callee;    /* callee 0: empty slot; caller 0: a root */
    uint64_t calls;
} prof_edge;

typedef struct prof_frame {
    uint32_t   va;
    prof_func *fn;
    uint64_t   t0;          /* entry timestamp */
    uint64_t   child;       /* ticks spent in callees that returned */
} prof_frame;

typedef struct prof_stack {
    uint32_t   serial;      /* names it in tokens */
    uint32_t   depth;       /* may exceed RECOMP_PROFILE_DEPTH: untimed frames */
    int        is_base;     /* the thread's own, embedded in prof_thread */
    uint64_t   left_at;     /* when its context was suspended */
    prof_frame f[RECOMP_PROFILE_DEPTH];
} prof_stack;

typedef struct prof_thread {
    prof_stack *cur;        /* NULL between a fiber leave and enter */
    uint32_t    used_funcs, used_edges;
    uint64_t    dropped_funcs, dropped_edges, too_deep, unwound, mismatched;
    prof_func   sink;       /* stands in for a function the table had no room for */
    prof_stack  base;
    prof_func   funcs[FUNC_SLOTS];
    prof_edge   edges[EDGE_SLOTS];
} prof_thread;

static prof_thread *volatile s_threads[RECOMP_PROFILE_THREADS];
static volatile long s_nthreads;
static volatile long s_dropped_threads;
static volatile long s_serial;
static volatile long s_init;            /* 0 none, 1 in progress, 2 done */
static volatile long s_request;
static const char *volatile s_request_why;

static RECOMP_TLS prof_thread *t_prof;
static RECOMP_TLS int t_refused;

static char     s_dir[512];
static char     s_path[600], s_tmp[608];
static unsigned s_every_s = 30;
static uint64_t s_tick0, s_ns0;
static time_t   s_wall0;
static long     s_seq;

#ifdef _WIN32
static SRWLOCK s_dump_lock = SRWLOCK_INIT;
#define DUMP_LOCK()     AcquireSRWLockExclusive(&s_dump_lock)
#define DUMP_UNLOCK()   ReleaseSRWLockExclusive(&s_dump_lock)
#define ATOMIC_INC(p)   InterlockedIncrement(p)
#define ATOMIC_XCHG(p, v) InterlockedExchange((p), (v))
#define ATOMIC_CAS(p, cmp, v) InterlockedCompareExchange((p), (v), (cmp))
#else
static pthread_mutex_t s_dump_lock = PTHREAD_MUTEX_INITIALIZER;
#define DUMP_LOCK()     pthread_mutex_lock(&s_dump_lock)
#define DUMP_UNLOCK()   pthread_mutex_unlock(&s_dump_lock)
#define ATOMIC_INC(p)   __sync_add_and_fetch((p), 1)
#define ATOMIC_XCHG(p, v) __sync_lock_test_and_set((p), (v))
#define ATOMIC_CAS(p, cmp, v) __sync_val_compare_and_swap((p), (cmp), (v))
#endif

static uint32_t new_serial(void)
{
    return (uint32_t)ATOMIC_INC(&s_serial);
}

/* ---- setup ------------------------------------------------------------------ */

static void dump_at_exit(void)
{
    recomp_profile_dump("exit");
}

static void exit_hook(const char *why)
{
    recomp_profile_dump(why ? why : "exit");
}

/* F12 arrives on the window thread, which must not stall writing a file:
 * the dump thread picks the request up within 100 ms. */
static void request_hook(const char *why)
{
    s_request_why = why ? why : "request";
    ATOMIC_XCHG(&s_request, 1);
}

#ifdef _WIN32
static DWORD WINAPI dump_thread(LPVOID unused)
#else
static void *dump_thread(void *unused)
#endif
{
    uint64_t next = s_every_s ? xbox_HostNowNs() + (uint64_t)s_every_s * 1000000000ull : 0;

    (void)unused;
    for (;;) {
        uint64_t now;

        xbox_HostSleepNs(100000000ull);
        now = xbox_HostNowNs();
        if (ATOMIC_XCHG(&s_request, 0))
            recomp_profile_dump(s_request_why);
        if (next && now >= next) {
            recomp_profile_dump("periodic");
            next = now + (uint64_t)s_every_s * 1000000000ull;
        }
    }
}

static void prof_init(void)
{
    const char *v;

    v = getenv("RECOMP_PROFILE_OUT");
    snprintf(s_dir, sizeof s_dir, "%s", v && *v ? v : "profile");
    snprintf(s_path, sizeof s_path, "%s/profile.json", s_dir);
    snprintf(s_tmp, sizeof s_tmp, "%s.tmp", s_path);
    v = getenv("RECOMP_PROFILE_EVERY_S");
    if (v && *v)
        s_every_s = (unsigned)strtoul(v, NULL, 0);
    s_tick0 = PROF_NOW();
    s_ns0 = xbox_HostNowNs();
    s_wall0 = time(NULL);
#ifdef _WIN32
    CreateDirectoryA(s_dir, NULL);
#else
    mkdir(s_dir, 0755);
#endif
    /* Every way out of the process: atexit for a clean exit, the windows'
     * exit hook for their ExitProcess/TerminateProcess (which skip atexit);
     * the firmware and bugcheck exits call RECOMP_PROFILE_DUMP themselves. */
    atexit(dump_at_exit);
    recomp_exit_hook_add(exit_hook);
    recomp_snapshot_hook_add(request_hook);
    {
#ifdef _WIN32
        HANDLE h = CreateThread(NULL, 0, dump_thread, NULL, 0, NULL);
        if (h)
            CloseHandle(h);
#else
        pthread_t th;
        if (pthread_create(&th, NULL, dump_thread, NULL) == 0)
            pthread_detach(th);
#endif
    }
    fprintf(stderr, PROF_LOG_PREFIX "on (%s clock): %s every %u s, at exit and on F12\n",
            PROF_CLOCK, s_path, s_every_s);
    fflush(stderr);
}

/* Once, on whichever thread makes the first profiled call. The others wait
 * for it: the init is short and runs once. */
static void prof_init_once(void)
{
    if (s_init == 2)
        return;
    if (ATOMIC_CAS(&s_init, 0, 1) == 0) {
        prof_init();
        ATOMIC_XCHG(&s_init, 2);
        return;
    }
    while (s_init != 2) {
#ifdef _WIN32
        Sleep(0);
#else
        sched_yield();
#endif
    }
}

static prof_thread *thread_attach(void)
{
    prof_thread *t;
    long slot;

    if (t_refused)
        return NULL;
    prof_init_once();
    t = (prof_thread *)calloc(1, sizeof *t);
    if (!t) {
        t_refused = 1;
        return NULL;
    }
    slot = ATOMIC_INC(&s_nthreads) - 1;
    if (slot >= RECOMP_PROFILE_THREADS) {
        free(t);
        ATOMIC_INC(&s_dropped_threads);
        t_refused = 1;
        return NULL;
    }
    t->base.serial = new_serial();
    t->base.is_base = 1;
    t->cur = &t->base;
    t->sink.incl_min = UINT64_MAX;
    s_threads[slot] = t;
    t_prof = t;
    return t;
}

/* ---- the hot path ----------------------------------------------------------- */

static uint32_t hash32(uint32_t v, unsigned bits)
{
    return (v * 2654435761u) >> (32 - bits);
}

static prof_func *func_slot(prof_thread *t, uint32_t va)
{
    uint32_t i = hash32(va, RECOMP_PROFILE_FUNC_BITS);
    unsigned n;

    for (n = 0; n < PROBES; n++) {
        prof_func *f = &t->funcs[(i + n) & (FUNC_SLOTS - 1)];
        if (f->va == va)
            return f;
        if (!f->va) {
            if (t->used_funcs >= FUNC_LIMIT)
                break;
            t->used_funcs++;
            f->incl_min = UINT64_MAX;
            f->va = va;             /* last: a dump skips the slot until now */
            return f;
        }
    }
    t->dropped_funcs++;
    return &t->sink;
}

static void edge_count(prof_thread *t, uint32_t caller, uint32_t callee)
{
    uint32_t i = hash32(caller * 0x9E3779B1u ^ callee, RECOMP_PROFILE_EDGE_BITS);
    unsigned n;

    for (n = 0; n < PROBES; n++) {
        prof_edge *e = &t->edges[(i + n) & (EDGE_SLOTS - 1)];
        if (e->callee == callee && e->caller == caller) {
            e->calls++;
            return;
        }
        if (!e->callee) {
            if (t->used_edges >= EDGE_LIMIT)
                break;
            t->used_edges++;
            e->caller = caller;
            e->calls = 1;
            e->callee = callee;     /* last, as in func_slot */
            return;
        }
    }
    t->dropped_edges++;
}

uint32_t recomp_profile_enter(uint32_t va)
{
    prof_thread *t = t_prof;
    prof_stack *s;
    prof_frame *fr;
    prof_func *fn;
    uint32_t d;

    if (!t) {
        t = thread_attach();
        if (!t)
            return 0;
    }
    s = t->cur;
    if (!s)
        return 0;
    d = s->depth;
    if (d >= RECOMP_PROFILE_DEPTH) {
        /* Counted as depth, so the returns still pair up, but not timed. */
        t->too_deep++;
        if (d >= DEPTH_CAP)
            return 0;
        s->depth = d + 1;
        return ((s->serial & 0xFFFFu) << 16) | (d + 1);
    }
    fn = func_slot(t, va);
    fn->calls++;
    fn->active++;
    edge_count(t, d ? s->f[d - 1].va : 0, va);
    fr = &s->f[d];
    fr->va = va;
    fr->fn = fn;
    fr->child = 0;
    s->depth = d + 1;
    fr->t0 = PROF_NOW();            /* last: the bookkeeping is the caller's */
    return ((s->serial & 0xFFFFu) << 16) | (d + 1);
}

void recomp_profile_leave(uint32_t token)
{
    uint64_t now = PROF_NOW(), incl, self;
    prof_thread *t = t_prof;
    prof_stack *s;
    prof_frame *fr;
    prof_func *fn;
    uint32_t d = token & 0xFFFFu;

    if (!token || !t)
        return;
    s = t->cur;
    if (!s || (token >> 16) != (s->serial & 0xFFFFu) || d > s->depth) {
        t->mismatched++;
        return;
    }
    /* Frames above this one never returned (longjmp, a switch the profiler
     * was not told about): close them without charging their time. */
    while (s->depth > d) {
        uint32_t k = --s->depth;
        if (k < RECOMP_PROFILE_DEPTH)
            s->f[k].fn->active--;
        t->unwound++;
    }
    s->depth = d - 1;
    if (d > RECOMP_PROFILE_DEPTH)
        return;
    fr = &s->f[d - 1];
    fn = fr->fn;
    incl = now - fr->t0;
    self = incl > fr->child ? incl - fr->child : 0;
    fn->completed++;
    if (incl < fn->incl_min)
        fn->incl_min = incl;
    if (incl > fn->incl_max)
        fn->incl_max = incl;
    fn->self_total += self;
    /* Recursion: only the outermost activation adds to the total, which is
     * then the time the function was on the stack, never more than the run. */
    if (--fn->active == 0)
        fn->incl_total += incl;
    if (d > 1)
        s->f[d - 2].child += incl;
}

/* ---- fibers ------------------------------------------------------------------ */

static uint32_t timed_depth(const prof_stack *s)
{
    return s->depth < RECOMP_PROFILE_DEPTH ? s->depth : RECOMP_PROFILE_DEPTH;
}

void *recomp_profile_fiber_leave(void)
{
    prof_thread *t = t_prof;
    prof_stack *s;
    uint32_t i;

    if (!t || !t->cur)
        return NULL;
    s = t->cur;
    /* Its activations are not open on this thread while it is suspended:
     * the recursion test must not see them from the context that runs. */
    for (i = 0; i < timed_depth(s); i++)
        s->f[i].fn->active--;
    s->left_at = PROF_NOW();
    t->cur = NULL;
    return s;
}

void recomp_profile_fiber_enter(void *stack)
{
    prof_thread *t = t_prof;
    prof_stack *s = (prof_stack *)stack;
    uint64_t paused;
    uint32_t i;

    if (!t)
        return;     /* nothing profiled on this thread yet: attach does it */
    if (!s) {
        s = (prof_stack *)calloc(1, sizeof *s);
        if (s)
            s->serial = new_serial();
        t->cur = s;                 /* NULL: this context goes unprofiled */
        return;
    }
    paused = PROF_NOW() - s->left_at;
    for (i = 0; i < timed_depth(s); i++) {
        s->f[i].t0 += paused;
        s->f[i].fn->active++;
    }
    t->cur = s;
}

void recomp_profile_fiber_free(void *stack)
{
    prof_stack *s = (prof_stack *)stack;

    if (s && !s->is_base)
        free(s);
}

/* ---- merged view ------------------------------------------------------------- */

static double tick_hz(void)
{
#ifdef PROF_NS_CLOCK
    return 1e9;
#else
    uint64_t ns, ticks;

    /* Calibrated over the whole run so far; a dump right after startup
     * waits for a 20 ms baseline rather than report a guess. */
    do
        ns = xbox_HostNowNs() - s_ns0;
    while (ns < 20000000ull);
    ticks = PROF_NOW() - s_tick0;
    return (double)ticks * 1e9 / (double)ns;
#endif
}

double recomp_profile_tick_hz(void)
{
    prof_init_once();
    return tick_hz();
}

static prof_func *func_find(prof_thread *t, uint32_t va)
{
    uint32_t i = hash32(va, RECOMP_PROFILE_FUNC_BITS);
    unsigned n;

    for (n = 0; n < PROBES; n++) {
        prof_func *f = &t->funcs[(i + n) & (FUNC_SLOTS - 1)];
        if (f->va == va)
            return f;
        if (!f->va)
            return NULL;
    }
    return NULL;
}

static void func_add(recomp_profile_func_stats *m, const prof_func *f)
{
    uint64_t mn = f->incl_min;

    if (m->completed == 0 || (f->completed && mn < m->incl_min))
        m->incl_min = f->completed ? mn : 0;
    if (f->incl_max > m->incl_max)
        m->incl_max = f->incl_max;
    m->calls += f->calls;
    m->completed += f->completed;
    m->incl_total += f->incl_total;
    m->self_total += f->self_total;
}

int recomp_profile_func(uint32_t va, recomp_profile_func_stats *out)
{
    long i, n = s_nthreads;
    int found = 0;

    memset(out, 0, sizeof *out);
    if (n > RECOMP_PROFILE_THREADS)
        n = RECOMP_PROFILE_THREADS;
    for (i = 0; i < n; i++) {
        prof_thread *t = s_threads[i];
        const prof_func *f = t ? func_find(t, va) : NULL;
        if (f) {
            func_add(out, f);
            found = 1;
        }
    }
    return found;
}

uint64_t recomp_profile_edge(uint32_t caller, uint32_t callee)
{
    long i, n = s_nthreads;
    uint64_t calls = 0;

    if (n > RECOMP_PROFILE_THREADS)
        n = RECOMP_PROFILE_THREADS;
    for (i = 0; i < n; i++) {
        prof_thread *t = s_threads[i];
        uint32_t h = hash32(caller * 0x9E3779B1u ^ callee, RECOMP_PROFILE_EDGE_BITS);
        unsigned k;
        if (!t)
            continue;
        for (k = 0; k < PROBES; k++) {
            const prof_edge *e = &t->edges[(h + k) & (EDGE_SLOTS - 1)];
            if (!e->callee)
                break;
            if (e->callee == callee && e->caller == caller) {
                calls += e->calls;
                break;
            }
        }
    }
    return calls;
}

void recomp_profile_get_counters(recomp_profile_counters *out)
{
    long i, n = s_nthreads;

    memset(out, 0, sizeof *out);
    out->dropped_threads = (uint64_t)s_dropped_threads;
    if (n > RECOMP_PROFILE_THREADS)
        n = RECOMP_PROFILE_THREADS;
    for (i = 0; i < n; i++) {
        const prof_thread *t = s_threads[i];
        if (!t)
            continue;
        out->dropped_funcs += t->dropped_funcs;
        out->dropped_edges += t->dropped_edges;
        out->too_deep += t->too_deep;
        out->unwound += t->unwound;
        out->mismatched += t->mismatched;
    }
}

/* ---- dump -------------------------------------------------------------------- */

/* The merge tables for a dump: functions and edges of every thread, keyed as
 * in the per-thread tables but four times their size, since threads mostly
 * run different code. Allocated per dump: a dump is rare, and a title that
 * never dumps should not carry them. */
#define MERGE_FUNC_BITS  (RECOMP_PROFILE_FUNC_BITS + 2)
#define MERGE_EDGE_BITS  (RECOMP_PROFILE_EDGE_BITS + 2)

typedef struct merged_func {
    uint32_t va;
    recomp_profile_func_stats st;
} merged_func;

static uint64_t ticks_to_ns(uint64_t ticks, double hz)
{
    return (uint64_t)((double)ticks * 1e9 / hz + 0.5);
}

static void put_iso_time(FILE *f, const char *key, time_t when)
{
    struct tm tmv;
    char buf[32];

#ifdef _WIN32
    gmtime_s(&tmv, &when);
#else
    gmtime_r(&when, &tmv);
#endif
    strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tmv);
    fprintf(f, "  \"%s\": \"%s\",\n", key, buf);
}

/* Something that ties the dump to the executable that produced it, so a
 * profile is not read against the wrong build's names. The PE header's link
 * time and image size where there is one; a project can also name its build
 * with -DRECOMP_PROFILE_BUILD_ID="...". */
static void put_build_id(FILE *f)
{
#if defined(RECOMP_PROFILE_BUILD_ID)
    fprintf(f, "  \"build_id\": \"%s\",\n", RECOMP_PROFILE_BUILD_ID);
#elif defined(_WIN32)
    const uint8_t *base = (const uint8_t *)GetModuleHandleA(NULL);
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    fprintf(f, "  \"build_id\": \"pe:%08lX:%08lX\",\n",
            (unsigned long)nt->FileHeader.TimeDateStamp,
            (unsigned long)nt->OptionalHeader.SizeOfImage);
#else
    fprintf(f, "  \"build_id\": \"\",\n");
#endif
}

static int write_dump(FILE *f, const char *why, long seq)
{
    const uint32_t fmask = (1u << MERGE_FUNC_BITS) - 1;
    const uint32_t emask = (1u << MERGE_EDGE_BITS) - 1;
    merged_func *mf = (merged_func *)calloc((size_t)fmask + 1, sizeof *mf);
    prof_edge *me = (prof_edge *)calloc((size_t)emask + 1, sizeof *me);
    recomp_profile_counters c;
    uint64_t merge_dropped_funcs = 0, merge_dropped_edges = 0;
    long i, n = s_nthreads, threads = 0;
    double hz = tick_hz();
    uint64_t ns_now = xbox_HostNowNs();
    uint32_t k;
    int first;

    if (!mf || !me) {
        free(mf);
        free(me);
        return 0;
    }
    if (n > RECOMP_PROFILE_THREADS)
        n = RECOMP_PROFILE_THREADS;
    for (i = 0; i < n; i++) {
        const prof_thread *t = s_threads[i];
        if (!t)
            continue;
        threads++;
        for (k = 0; k < FUNC_SLOTS; k++) {
            const prof_func *fn = &t->funcs[k];
            uint32_t h, p;
            if (!fn->va)
                continue;
            h = hash32(fn->va, MERGE_FUNC_BITS);
            for (p = 0; p <= fmask; p++) {
                merged_func *m = &mf[(h + p) & fmask];
                if (!m->va)
                    m->va = fn->va;
                if (m->va == fn->va) {
                    func_add(&m->st, fn);
                    break;
                }
            }
            if (p > fmask)
                merge_dropped_funcs += fn->calls;
        }
        for (k = 0; k < EDGE_SLOTS; k++) {
            const prof_edge *e = &t->edges[k];
            uint32_t h, p;
            if (!e->callee)
                continue;
            h = hash32(e->caller * 0x9E3779B1u ^ e->callee, MERGE_EDGE_BITS);
            for (p = 0; p <= emask; p++) {
                prof_edge *m = &me[(h + p) & emask];
                if (!m->callee) {
                    m->caller = e->caller;
                    m->callee = e->callee;
                }
                if (m->callee == e->callee && m->caller == e->caller) {
                    m->calls += e->calls;
                    break;
                }
            }
            if (p > emask)
                merge_dropped_edges += e->calls;
        }
    }
    recomp_profile_get_counters(&c);

    fprintf(f, "{\n  \"format\": \"xboxrecomp-profile\",\n  \"version\": 1,\n");
    fprintf(f, "  \"reason\": \"");
    for (; why && *why; why++)          /* a literal, but keep the JSON valid */
        if (*why != '"' && *why != '\\' && (unsigned char)*why >= 0x20)
            fputc(*why, f);
    fprintf(f, "\",\n  \"seq\": %ld,\n", seq);
    put_iso_time(f, "timestamp", time(NULL));
    put_iso_time(f, "start_time", s_wall0);
    fprintf(f, "  \"elapsed_s\": %.3f,\n", (double)(ns_now - s_ns0) / 1e9);
#ifdef _WIN32
    fprintf(f, "  \"pid\": %lu,\n", (unsigned long)GetCurrentProcessId());
    fprintf(f, "  \"host_module_base\": \"0x%016llX\",\n",
            (unsigned long long)(uintptr_t)GetModuleHandleA(NULL));
#else
    fprintf(f, "  \"pid\": %ld,\n", (long)getpid());
    fprintf(f, "  \"host_module_base\": \"0x0000000000000000\",\n");
#endif
    put_build_id(f);
    fprintf(f, "  \"guest_image\": {\"lo\": \"0x%08X\", \"hi\": \"0x%08X\"},\n",
            g_xbox_image_lo, g_xbox_image_hi);
    fprintf(f, "  \"clock\": \"%s\",\n  \"tick_hz\": %.0f,\n  \"threads\": %ld,\n",
            PROF_CLOCK, hz, threads);
    fprintf(f, "  \"dropped\": {\"functions\": %llu, \"edges\": %llu, \"threads\": %llu, "
               "\"too_deep\": %llu, \"unwound\": %llu, \"mismatched\": %llu},\n",
            (unsigned long long)(c.dropped_funcs + merge_dropped_funcs),
            (unsigned long long)(c.dropped_edges + merge_dropped_edges),
            (unsigned long long)c.dropped_threads, (unsigned long long)c.too_deep,
            (unsigned long long)c.unwound, (unsigned long long)c.mismatched);

    fprintf(f, "  \"functions\": [");
    first = 1;
    for (k = 0; k <= fmask; k++) {
        const merged_func *m = &mf[k];
        if (!m->va)
            continue;
        fprintf(f, "%s\n    {\"va\": \"0x%08X\", \"calls\": %llu, \"completed\": %llu, "
                   "\"incl_min_ns\": %llu, \"incl_max_ns\": %llu, \"incl_total_ns\": %llu, "
                   "\"self_total_ns\": %llu}",
                first ? "" : ",", m->va, (unsigned long long)m->st.calls,
                (unsigned long long)m->st.completed,
                (unsigned long long)ticks_to_ns(m->st.incl_min, hz),
                (unsigned long long)ticks_to_ns(m->st.incl_max, hz),
                (unsigned long long)ticks_to_ns(m->st.incl_total, hz),
                (unsigned long long)ticks_to_ns(m->st.self_total, hz));
        first = 0;
    }
    fprintf(f, "\n  ],\n  \"edges\": [");
    first = 1;
    for (k = 0; k <= emask; k++) {
        const prof_edge *m = &me[k];
        if (!m->callee)
            continue;
        fprintf(f, "%s\n    {\"caller\": \"0x%08X\", \"callee\": \"0x%08X\", \"calls\": %llu}",
                first ? "" : ",", m->caller, m->callee, (unsigned long long)m->calls);
        first = 0;
    }
    fprintf(f, "\n  ]\n}\n");
    free(mf);
    free(me);
    return !ferror(f);
}

int recomp_profile_dump(const char *why)
{
    FILE *f;
    int ok;
    long seq;

    prof_init_once();
    DUMP_LOCK();
    seq = ++s_seq;
    f = fopen(s_tmp, "w");
    if (!f) {
        DUMP_UNLOCK();
        fprintf(stderr, PROF_LOG_PREFIX "cannot write %s\n", s_tmp);
        return 0;
    }
    ok = write_dump(f, why, seq);
    ok = fclose(f) == 0 && ok;
    /* Rename over the previous dump: a reader sees the old file or the new
     * one, never one being written. */
#ifdef _WIN32
    ok = ok && MoveFileExA(s_tmp, s_path, MOVEFILE_REPLACE_EXISTING);
#else
    ok = ok && rename(s_tmp, s_path) == 0;
#endif
    DUMP_UNLOCK();
    if (!ok)
        fprintf(stderr, PROF_LOG_PREFIX "dump #%ld (%s) failed: %s\n", seq,
                why ? why : "?", s_path);
    return ok;
}

#else  /* !RECOMP_PROFILE */

/* ISO C forbids an empty translation unit. */
typedef int recomp_profile_disabled;

#endif
