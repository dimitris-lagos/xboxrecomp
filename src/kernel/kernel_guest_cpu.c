/*
 * kernel_guest_cpu.c - the guest CPU (RECOMP_GUEST_LOCK=1).
 *
 * The Xbox has one CPU: two guest threads never run guest code at the same
 * instant, and titles lean on that without knowing it -- a worker fills a
 * buffer and sets a flag with plain stores, and the reader trusts the order;
 * two threads add to one pool with "slot = count; fill; count = slot + 1"
 * and on two host cores lose each other's entries. Pinning the title's
 * threads to one core (xbox_GuestThreadPin) makes that as rare as a console
 * quantum boundary where the host has thread affinity; macOS has none.
 *
 * The lock: a guest thread holds it while it runs guest code and lets go
 * for the length of every kernel call. Host threads that only run a guest
 * callback (the timer thread's DPCs, the device models' ISRs) never take
 * it: an interrupt ran between any two instructions of any thread on the
 * console, and the one-CPU gate (kernel_hal.c) already orders them against
 * guest code at DISPATCH_LEVEL. Taking it for a DPC would also deadlock a
 * guest thread spinning on the DPC's result.
 *
 * What the lock hands over, and when, is the console's scheduler, and a
 * plain critical section is not it (one title's attract mode: 32 flips/s
 * with the lock off, 28.5 with a critical section, 12.7 with a fair ticket
 * lock that switched at every kernel call):
 *  - a kernel call that returns at once switches nobody. A title makes a
 *    few hundred a frame (IRQL raises and lowers, event sets); a hand-off at
 *    each one is two context switches and a wake, and the frame goes to
 *    scheduling. So a kernel call is a soft release: the CPU is marked free
 *    and the caller takes it straight back on return if nobody took it
 *    meanwhile (it barges past the queue, as a mutex owner re-locking does).
 *  - a call that may block (a wait, a sleep, file I/O) wakes the waiters, so
 *    one takes the CPU if the caller does block; the others' turn comes
 *    through the queue. A waiter also looks again every 2 ms on its own, so
 *    a bridge that blocks without being on the list costs latency, never a
 *    hang.
 *  - a thread that has run for its quantum with another waiting hands over
 *    at its next kernel call or loop back edge (RECOMP_BACK_EDGE, in code
 *    lifted with --back-edge-yield; without it only at kernel calls): the
 *    oldest waiter is granted the CPU, barging is refused until it has
 *    taken it, and the releaser queues behind every waiter.
 *    Without this the unfair critical section let a worker keep the CPU
 *    through a whole decode burst while the main thread lost frames, and a
 *    guest loop spinning on another guest thread's flag with no kernel call
 *    in it deadlocked.
 *  - NtYieldExecution and the thread's end hand over at once.
 *
 * RECOMP_GUEST_QUANTUM (ms, default 4) is the quantum; RECOMP_GUEST_CPU_TRACE
 * (ms) prints each turn held at least that long and where it ended.
 */
#include "kernel.h"
#include "platform/host_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Read by RECOMP_BACK_EDGE at every loop back edge of lifted code: a waiter
 * has waited its quantum, so the holder hands over at the edge. Set by the
 * waiter at its poll, cleared by the hand-off; the one relaxed load the
 * check costs is the price of a turn bounded without a kernel call. */
int32_t g_xbox_guest_cpu_preempt;

static int32_t preempt_get(void)
{
    return (int32_t)InterlockedCompareExchange(
        (volatile LONG *)&g_xbox_guest_cpu_preempt, 0, 0);
}

static void preempt_set(int32_t v)
{
    InterlockedExchange((volatile LONG *)&g_xbox_guest_cpu_preempt, (LONG)v);
}

/* What the flag asks. PREEMPT_QUANTUM: a waiter has waited its quantum (or
 * was woken), so the holder hands over at its next back edge or kernel call.
 * PREEMPT_SPIN: a thread waits at all, and only a holder at a spin edge
 * (below) hands over for it; any other edge drops the flag, and the waiter
 * raises it again at its next poll. */
#define PREEMPT_QUANTUM 1
#define PREEMPT_SPIN    2

/* Back edges of loops that do nothing but wait for another agent to write
 * memory (another thread, a DPC, the GPU), named by the title
 * (xbox_GuestCpuSpinEdge). A thread spinning there holds the one CPU for
 * nothing while a waiter could run: one title's D3D fence wait spun through
 * half its main thread's time in the menus while its loader thread queued
 * for the CPU. On the console it would have been preempted at the timer
 * tick all the same; here it hands over as soon as anyone waits. */
#define SPIN_EDGES_MAX 16
static uint32_t s_spin_edges[SPIN_EDGES_MAX];
static volatile LONG s_nspin;

void xbox_GuestCpuSpinEdge(uint32_t va)
{
    LONG n = s_nspin;
    if (n >= SPIN_EDGES_MAX || !va)
        return;
    s_spin_edges[n] = va;
    MemoryBarrier();
    InterlockedExchange(&s_nspin, n + 1);
}

static int spin_edge(uint32_t va)
{
    LONG n = s_nspin, i;
    for (i = 0; i < n; i++)
        if (s_spin_edges[i] == va)
            return 1;
    return 0;
}

#define GUEST_CPU_POLL_MS 2             /* a waiter's own look at a free CPU */

static CRITICAL_SECTION s_lock;
static CONDITION_VARIABLE s_cv;
static INIT_ONCE s_once = INIT_ONCE_STATIC_INIT;
static int s_on;
static uint64_t s_trace_ns;                 /* RECOMP_GUEST_CPU_TRACE; 0 = off */
static uint64_t s_quantum_ns;               /* RECOMP_GUEST_QUANTUM */

/* Under s_lock. The queue is tickets: a waiter takes next_ticket and runs
 * when it is head and the CPU is free; granted says a hand-off reserved the
 * free CPU for the head, so a returning caller may not barge. */
static int s_free = 1;
static int s_granted;
static unsigned s_next_ticket, s_head, s_waiting;
static unsigned s_acquires;                 /* every take of the CPU, for the turn record */
static volatile LONG s_owner_tid;

static XBOX_THREAD_LOCAL int t_guest;       /* this host thread runs a guest thread */
static XBOX_THREAD_LOCAL int t_held;        /* and holds the guest CPU */
static XBOX_THREAD_LOCAL int t_kept;        /* held over a kernel call at DISPATCH */
/* The thread's turn: from the acquire that followed a wait or a hand-off
 * to the hand-off that ends it. A soft release the caller barges back from
 * keeps the turn open; one a waiter took the CPU at ends it there, which
 * is known only when the caller has waited. */
static XBOX_THREAD_LOCAL int t_turn_open;
static XBOX_THREAD_LOCAL uint64_t t_turn_ns, t_soft_ns;
static XBOX_THREAD_LOCAL int t_soft_kind;
static XBOX_THREAD_LOCAL uint32_t t_soft_where;
static XBOX_THREAD_LOCAL unsigned t_soft_acquires;

/* Per guest thread, for the report: how often it got the CPU after waiting
 * for it, how long it waited (sum and worst), and how long it ran. A thread
 * that should run every few milliseconds (a title's audio thread) and gets
 * the CPU late or rarely shows here. Slots are handed out at join. */
#define GC_THREADS 32
static struct {
    volatile LONG tid, prio;
    volatile LONG gets, waits, max_wait_us;
    volatile LONG64 wait_us, run_us;
} s_thr[GC_THREADS];
static volatile LONG s_nthr;
static XBOX_THREAD_LOCAL int t_slot = -1;

static void thr_note_join(void)
{
    LONG i = InterlockedIncrement(&s_nthr) - 1;
    if (i < GC_THREADS) {
        t_slot = (int)i;
        s_thr[i].tid = (LONG)GetCurrentThreadId();
    }
}

/* The window's counters (xbox_GuestCpuReport resets them). */
static volatile LONG s_turns, s_releases, s_switches, s_waits, s_preempts;
static volatile LONG s_max_turn_us, s_max_wait_us;
static volatile LONG s_max_turn_kind, s_max_turn_where;
static volatile LONG s_trace_lines;
static uint64_t s_trace_last_ns;

static void guest_cpu_config(void)
{
    const char *e = getenv("RECOMP_GUEST_LOCK");
    const char *t = getenv("RECOMP_GUEST_CPU_TRACE");
    const char *q = getenv("RECOMP_GUEST_QUANTUM");
    long qms = q && *q ? strtol(q, NULL, 0) : 4;

    s_on = e && *e == '1';
    s_trace_ns = t ? (uint64_t)(*t ? strtoul(t, NULL, 0) : 1) * 1000000ull : 0;
    s_quantum_ns = (uint64_t)(qms >= 0 ? qms : 4) * 1000000ull;   /* 0: hand over at every call */
    if (s_on) {
        fprintf(stderr, "  [KERNEL] guest CPU lock on: one guest thread runs"
                        " guest code at a time, %lu ms quantum\n",
                (unsigned long)(s_quantum_ns / 1000000ull));
        fflush(stderr);
    }
}

/* The config is read here, under the INIT_ONCE, so no thread sees s_on set
 * before s_quantum_ns: a lazy read outside it let a second thread at boot
 * find the lock on with a 0 quantum. */
static BOOL CALLBACK guest_cpu_init(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (void)o; (void)p; (void)c;
    InitializeCriticalSection(&s_lock);
    InitializeConditionVariable(&s_cv);
    guest_cpu_config();
    return TRUE;
}

int xbox_GuestCpuOn(void)
{
    InitOnceExecuteOnce(&s_once, guest_cpu_init, NULL, NULL);
    return s_on;
}

void xbox_GuestCpuReloadConfig(void)
{
    InitOnceExecuteOnce(&s_once, guest_cpu_init, NULL, NULL);
    guest_cpu_config();
}

static void raise_max(volatile LONG *slot, LONG v)
{
    LONG cur;
    while (v > (cur = *slot))
        if (InterlockedCompareExchange(slot, v, cur) == cur)
            break;
}

/* Where a turn ended: the kernel ordinal called, the loop back edge's VA,
 * or the end of a callback or of the thread. */
static const char *where_str(int kind, uint32_t where, char *buf, size_t n)
{
    switch (kind) {
    case XBOX_GUEST_CPU_KERNEL:
        snprintf(buf, n, "ordinal %u", where);
        break;
    case XBOX_GUEST_CPU_CALLBACK:
        snprintf(buf, n, "callback end");
        break;
    case XBOX_GUEST_CPU_PREEMPT:
        snprintf(buf, n, "back edge 0x%08X", where);
        break;
    case XBOX_GUEST_CPU_EXIT:
        snprintf(buf, n, "thread end");
        break;
    default:
        snprintf(buf, n, "?");
        break;
    }
    return buf;
}

static void turn_ended(uint64_t end_ns, int kind, uint32_t where)
{
    LONG us = (LONG)((end_ns - t_turn_ns) / 1000u);

    t_turn_open = 0;
    InterlockedIncrement(&s_turns);
    if (t_slot >= 0)
        InterlockedExchangeAdd64(&s_thr[t_slot].run_us, us);
    if (us > s_max_turn_us) {
        /* Three words, racy between threads; the summary is a diagnostic,
         * and a torn record names a turn that did happen. */
        raise_max(&s_max_turn_us, us);
        s_max_turn_kind = kind;
        s_max_turn_where = (LONG)where;
    }
    if (s_trace_ns && (uint64_t)us * 1000u >= s_trace_ns) {
        uint64_t now = xbox_HostNowNs();
        /* The first 50, then one a second: a frame loop can cross the
         * threshold on every pass. */
        if (InterlockedIncrement(&s_trace_lines) <= 50
            || now - s_trace_last_ns >= 1000000000ull) {
            char w[32];
            s_trace_last_ns = now;
            fprintf(stderr, "  [GUEST] cpu held %.2f ms by tid %lu, released at"
                    " %s\n", us / 1000.0, (unsigned long)GetCurrentThreadId(),
                    where_str(kind, where, w, sizeof w));
            fflush(stderr);
        }
    }
}

/* Take the CPU. barge: a returning caller (back from a kernel call or into
 * a callback) takes a free, ungranted CPU past the queue, and when the CPU
 * is held it asks for it now: its wait just completed, and the console's
 * dispatcher boosts a thread out of a wait (KeSetEvent's increment, the I/O
 * completion's) above the thread it interrupted, so the woken thread runs
 * at once and the holder waits. A joining or handing-over thread (a
 * preemption) queues behind every waiter and asks only past the quantum,
 * the round robin of equal priorities. */
static void guest_cpu_acquire(int barge)
{
    unsigned my;
    uint64_t t0 = 0;
    int away;

    EnterCriticalSection(&s_lock);
    if (s_free && !s_granted && (barge || !s_waiting)) {
        s_free = 0;
    } else {
        my = s_next_ticket++;
        s_waiting++;
        t0 = xbox_HostNowNs();
        if (barge && !s_free)
            preempt_set(PREEMPT_QUANTUM);
        else if (s_nspin && !preempt_get())
            preempt_set(PREEMPT_SPIN);
        while (!(s_free && my == s_head)) {
            SleepConditionVariableCS(&s_cv, &s_lock, GUEST_CPU_POLL_MS);
            /* Ask the holder to hand over at its next loop back edge
             * (RECOMP_BACK_EDGE) or kernel call: a woken thread at once,
             * a queued one past the quantum (the console's timer tick),
             * and before that at a spin edge. The holder clears the flag
             * when it cannot (at DISPATCH, or a spin request at another
             * edge), and the waiter raises it again at its next poll. */
            if (s_free && my == s_head)
                break;
            if (preempt_get() != PREEMPT_QUANTUM
                && (barge || xbox_HostNowNs() - t0 >= s_quantum_ns))
                preempt_set(PREEMPT_QUANTUM);
            else if (s_nspin && !preempt_get())
                preempt_set(PREEMPT_SPIN);
        }
        s_free = 0;
        s_granted = 0;
        s_head++;
        s_waiting--;
    }
    /* Taken back without a wait, the turn still ended at the soft release
     * if another thread had the CPU meanwhile (this one blocked in the
     * call): otherwise the record counts the time away as one turn -- a
     * thread back from a 96 s critical-section wait read as a 96 s turn. */
    away = t_turn_open && s_acquires != t_soft_acquires;
    s_acquires++;
    InterlockedExchange(&s_owner_tid, (LONG)GetCurrentThreadId());
    LeaveCriticalSection(&s_lock);
    t_held = 1;
    if (t_slot >= 0)
        InterlockedIncrement(&s_thr[t_slot].gets);
    if (t0) {
        uint64_t now = xbox_HostNowNs();
        LONG wus = (LONG)((now - t0) / 1000u);
        InterlockedIncrement(&s_waits);
        raise_max(&s_max_wait_us, wus);
        if (t_slot >= 0) {
            InterlockedIncrement(&s_thr[t_slot].waits);
            InterlockedExchangeAdd64(&s_thr[t_slot].wait_us, wus);
            raise_max(&s_thr[t_slot].max_wait_us, wus);
            s_thr[t_slot].prio = GetThreadPriority(GetCurrentThread());
        }
        /* Someone else ran: the turn that was open ended at its soft
         * release, and a new one starts now. */
        if (t_turn_open) {
            InterlockedIncrement(&s_switches);
            turn_ended(t_soft_ns, t_soft_kind, t_soft_where);
        }
        t_turn_ns = now;
        t_turn_open = 1;
    } else if (!t_turn_open || away) {
        if (away)
            turn_ended(t_soft_ns, t_soft_kind, t_soft_where);
        t_turn_ns = xbox_HostNowNs();
        t_turn_open = 1;
    }
}

/* Hand the CPU over: the oldest waiter is granted it, and nobody barges
 * until it has taken it. The turn ends here. */
static void guest_cpu_handoff(int kind, uint32_t where)
{
    t_held = 0;
    turn_ended(xbox_HostNowNs(), kind, where);
    EnterCriticalSection(&s_lock);
    preempt_set(0);                     /* the waiter's turn comes now */
    s_free = 1;
    InterlockedExchange(&s_owner_tid, 0);
    if (s_waiting) {
        s_granted = 1;
        WakeAllConditionVariable(&s_cv);
    }
    LeaveCriticalSection(&s_lock);
}

/* Let go for a kernel call: free, taken straight back on return unless a
 * waiter got there first. The waiters are told only when the call may
 * block; otherwise their own 2 ms look finds it, should the call take that
 * long. */
static void guest_cpu_soft_release(int kind, uint32_t where, int wake)
{
    t_held = 0;
    InterlockedIncrement(&s_releases);
    t_soft_ns = xbox_HostNowNs();
    t_soft_kind = kind;
    t_soft_where = where;
    EnterCriticalSection(&s_lock);
    s_free = 1;
    t_soft_acquires = s_acquires;
    InterlockedExchange(&s_owner_tid, 0);
    if (wake && s_waiting)
        WakeAllConditionVariable(&s_cv);
    LeaveCriticalSection(&s_lock);
}

/* The kernel calls that can block the caller: the waits and sleeps, file
 * I/O, a thread suspend. NtYieldExecution is a hand-off in its own right. */
static int ordinal_may_block(uint32_t ordinal)
{
    switch (ordinal) {
    case 99:                            /* KeDelayExecutionThread */
    case 158: case 159:                 /* KeWaitFor{Multiple,Single}Object(s) */
    case 190: case 202:                 /* NtCreateFile, NtOpenFile */
    case 196: case 198: case 200:       /* NtDeviceIoControlFile, NtFlushBuffersFile, NtFsControlFile */
    case 207:                           /* NtQueryDirectoryFile */
    case 219: case 220:                 /* NtReadFile, NtReadFileScatter */
    case 223:                           /* NtRemoveIoCompletion */
    case 230:                           /* NtSignalAndWaitForSingleObjectEx */
    case 231:                           /* NtSuspendThread */
    case 233: case 234: case 235:       /* NtWaitFor{Single,SingleEx,MultipleEx} */
    case 236: case 237:                 /* NtWriteFile, NtWriteFileGather */
        return 1;
    default:
        return 0;
    }
}

/* ── The entry points (kernel.h) ─────────────────────────── */

void xbox_GuestCpuJoin(void)
{
    t_guest = 1;
    if (t_slot < 0)
        thr_note_join();
    if (xbox_GuestCpuOn() && !t_held)
        guest_cpu_acquire(0);
}

void xbox_GuestCpuPart(void)
{
    if (t_held)
        guest_cpu_handoff(XBOX_GUEST_CPU_EXIT, 0);
    t_guest = 0;
}

int xbox_GuestCpuHeld(void)
{
    return t_held;
}

int xbox_GuestCpuIsGuestThread(void)
{
    return t_guest;
}

int xbox_GuestCpuRelease(int kind, uint32_t where)
{
    if (!t_held)
        return 0;
    if (kind == XBOX_GUEST_CPU_KERNEL) {
        if (where == 258 /* PsTerminateSystemThread: ExitThread, no return */)
            guest_cpu_handoff(XBOX_GUEST_CPU_EXIT, where);
        /* Not at DISPATCH: the thunk gets here at every ordinal, KfLowerIrql
         * and KeReleaseSpinLock included, while the caller still holds the
         * one-CPU gate; a hand-off there queues the gate holder behind
         * every waiter, and the waiter's own KfRaiseIrql then blocks on the
         * gate. The back edge refuses to hand over there too.
         *
         * Nor is the CPU let go for such a call: the console switches no
         * threads at DISPATCH_LEVEL. A soft release there let a waiter take
         * the free CPU in the middle of the holder's raised section (a
         * thread in DirectSound's own lock calls the kernel many times),
         * and the gate holder then queued for the CPU behind it while every
         * interrupt posted to the gate waited too: with Forza's audio
         * thread running beside the main thread, the APU's waited up to
         * 30 ms and the voice processor sat trapped for most of each
         * second. A call that may block still lets go, and so does a bridge
         * that blocks inside a quick one (xbox_GuestCpuBlocked). */
        else if (xbox_IrqlThisThreadBlocksDpcs() && !ordinal_may_block(where))
            t_kept = 1;
        else if (where == 238 /* NtYieldExecution */
            || (s_waiting && !xbox_IrqlThisThreadBlocksDpcs()
                && (preempt_get() == PREEMPT_QUANTUM
                    || xbox_HostNowNs() - t_turn_ns >= s_quantum_ns)))
            guest_cpu_handoff(kind, where);
        else
            guest_cpu_soft_release(kind, where, ordinal_may_block(where));
    } else {
        guest_cpu_soft_release(kind, where, 0);
    }
    return 1;
}

/* Whether a kernel call with nothing to wait for may run without letting go
 * of the CPU: this thread has it and nobody is owed it. The release and the
 * take around a free critical section cost far more than the lock. */
int xbox_GuestCpuKeeps(void)
{
    return t_held && preempt_get() != PREEMPT_QUANTUM;
}

void xbox_GuestCpuAcquire(void)
{
    t_kept = 0;
    if (!t_held && xbox_GuestCpuOn())
        guest_cpu_acquire(1);
}

/* The creating call is about to start a new guest thread. On the console a
 * thread created at its creator's priority is made ready, not run: the
 * creator goes on until it blocks or its quantum ends. Here the creating
 * kernel call had let the CPU go, so the new host thread could take it at
 * its join and run first. A title that starts a thread and then sets the
 * flag the thread checks on entry (Forza's audio thread: CreateThread, then
 * "threaded" = 1) saw it clear, and the thread ended at once. The creator
 * takes the CPU back here, so the new thread queues behind it. */
void xbox_GuestCpuReadyThread(void)
{
    if (t_guest && !t_held && xbox_GuestCpuOn())
        guest_cpu_acquire(1);
}

/* A bridge about to block on the host inside a kernel call that usually
 * does not (a contended critical section: the thread that holds it needs
 * the CPU to leave it): the CPU let go of at the call stays free for a
 * while, so the waiters learn now instead of at their next poll. */
void xbox_GuestCpuBlocked(void)
{
    if (t_held && t_kept) {
        /* Kept over a call at DISPATCH that blocks after all: let go now,
         * as at any call that may block. The thunk takes it back. */
        t_kept = 0;
        guest_cpu_soft_release(XBOX_GUEST_CPU_KERNEL, 0, 1);
        return;
    }
    if (t_held || !t_guest || !s_waiting || !xbox_GuestCpuOn())
        return;
    EnterCriticalSection(&s_lock);
    if (s_free && s_waiting)
        WakeAllConditionVariable(&s_cv);
    LeaveCriticalSection(&s_lock);
}

/* A loop back edge with the preempt flag set: the holder past its quantum
 * hands over and queues behind the waiters. Not at DISPATCH (the console
 * switched no threads there) and not on a thread that does not hold the CPU
 * (a host thread's callback, the lock off); the flag is cleared when
 * nothing is to be done, and the waiter sets it again at its next poll if
 * it still waits. */
void xbox_GuestCpuPreempt(uint32_t va)
{
    int32_t p;

    if (!t_held)
        return;
    if (!s_waiting || xbox_IrqlThisThreadBlocksDpcs()) {
        preempt_set(0);
        return;
    }
    p = preempt_get();
    if (p == 0)
        return;
    if (p == PREEMPT_SPIN && !spin_edge(va)) {
        /* Only a spin hands over before the quantum. Dropped only if still
         * a spin request: a waiter may have raised it to a quantum's. */
        InterlockedCompareExchange((volatile LONG *)&g_xbox_guest_cpu_preempt,
                                   0, PREEMPT_SPIN);
        return;
    }
    InterlockedIncrement(&s_preempts);
    guest_cpu_handoff(XBOX_GUEST_CPU_PREEMPT, va);
    guest_cpu_acquire(0);
}

/* Guest code a bridge runs on a guest thread (an unwind handler, a
 * KeSynchronizeExecution routine, a worker run inline) is thread code on
 * the console too, so it holds the CPU; the bridge let go of it at the
 * call. 1 when this took it, for the leave. */
int xbox_GuestCpuEnterCallback(void)
{
    /* Guest code from here, for a state snapshot (recomp_snapshot.c): the
     * kernel call around it is not what the thread is waiting in. */
    xbox_SnapshotGuestEnter();
    if (!t_guest || t_held || !xbox_GuestCpuOn())
        return 0;
    guest_cpu_acquire(1);
    return 1;
}

void xbox_GuestCpuLeaveCallback(int took)
{
    xbox_SnapshotGuestLeave();
    if (took && t_held)
        guest_cpu_soft_release(XBOX_GUEST_CPU_CALLBACK, 0, 0);
}

unsigned long xbox_GuestCpuOwner(void)
{
    return (unsigned long)InterlockedCompareExchange(&s_owner_tid, 0, 0);
}

int xbox_GuestCpuWaiting(void)
{
    int n;

    if (!xbox_GuestCpuOn())
        return 0;
    EnterCriticalSection(&s_lock);
    n = (int)s_waiting;
    LeaveCriticalSection(&s_lock);
    return n;
}

void xbox_GuestCpuStatsGet(XboxGuestCpuStats *out, int reset)
{
#define GC_TAKE(f) (reset ? InterlockedExchange(&(f), 0) : (f))
    out->turns = GC_TAKE(s_turns);
    out->releases = GC_TAKE(s_releases);
    out->switches = GC_TAKE(s_switches);
    out->waits = GC_TAKE(s_waits);
    out->preempts = GC_TAKE(s_preempts);
    out->max_turn_us = GC_TAKE(s_max_turn_us);
    out->max_wait_us = GC_TAKE(s_max_wait_us);
    out->max_turn_kind = (int)GC_TAKE(s_max_turn_kind);
    out->max_turn_where = (uint32_t)GC_TAKE(s_max_turn_where);
#undef GC_TAKE
}

/* Beside the [NV2A] vblank line, once per 600 vblanks, when the lock is on. */
void xbox_GuestCpuReport(void)
{
    XboxGuestCpuStats s;
    char w[32];

    if (!xbox_GuestCpuOn())
        return;
    xbox_GuestCpuStatsGet(&s, 1);
    if (!s.turns && !s.releases)
        return;
    fprintf(stderr, "  [GUEST] cpu: turns %ld (preempts %ld), kernel calls %ld"
            " of which switched %ld, waits %ld; longest turn %.2f ms (%s),"
            " longest wait %.2f ms\n",
            s.turns, s.preempts, s.releases, s.switches, s.waits,
            s.max_turn_us / 1000.0,
            where_str(s.max_turn_kind, s.max_turn_where, w, sizeof w),
            s.max_wait_us / 1000.0);
    {
        /* Per thread over the same window: turns (CPU taken), of them after
         * a wait, average and worst wait, and the share of the window run. */
        static uint64_t last_ns;
        uint64_t now = xbox_HostNowNs();
        double win = last_ns ? (now - last_ns) / 1e6 : 0;
        LONG n = s_nthr < GC_THREADS ? s_nthr : GC_THREADS, i;
        last_ns = now;
        for (i = 0; i < n; i++) {
            LONG gets = InterlockedExchange(&s_thr[i].gets, 0);
            LONG waits = InterlockedExchange(&s_thr[i].waits, 0);
            LONG maxw = InterlockedExchange(&s_thr[i].max_wait_us, 0);
            LONG64 wus = InterlockedExchange64(&s_thr[i].wait_us, 0);
            LONG64 rus = InterlockedExchange64(&s_thr[i].run_us, 0);
            if (!gets || win <= 0)
                continue;
            fprintf(stderr, "  [GUEST]   tid %5ld prio %3ld: %6.0f turns/s (%ld after waiting,"
                    " avg %.2f max %.2f ms), ran %4.1f%%\n",
                    s_thr[i].tid, s_thr[i].prio, gets * 1000.0 / win, waits,
                    waits ? wus / 1000.0 / waits : 0.0, maxw / 1000.0,
                    rus / 10.0 / win);
        }
    }
    fflush(stderr);
}
