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
 *  - NtYieldExecution and the thread's end hand over at once (with
 *    priorities a yield does only to an equal or higher thread).
 *  - NtSuspendThread stops its target here, where the target next takes the
 *    CPU, and never the host thread: one stopped by the host while it sat in
 *    the queue kept its ticket, the CPU was never granted past it, and every
 *    guest thread waited for good (a middleware whose lock suspends a helper
 *    thread that spins). The suspender holds the CPU once its call returns,
 *    so its target runs no guest instruction from there on. A suspended
 *    thread gives its place in the queue away and queues anew on resume.
 *
 * RECOMP_GUEST_PRIORITY=1 adds the console's thread priorities. Without it
 * the queue is first come, first served, which is enough for a title whose
 * threads lock what they share. Some do not: a middleware can raise its
 * thread to the highest priority around its shared state, sure that nothing
 * else runs until it lowers it again, and here a lower thread got in at the
 * end of the quantum and read a half-built object. With it:
 *  - the queue is ordered by priority, first come first served in each;
 *  - a holder is never made to hand over to a lower thread, and a higher
 *    one asks for the CPU at once;
 *  - a call that makes a higher thread ready (a resume, a raise), or lowers
 *    the caller below a waiter, hands over before it returns. A resumed
 *    thread is in the queue from the resume on, not from when the host gets
 *    round to waking it: on a busy host that is hundreds of milliseconds
 *    later. So is one raised while it is in a kernel call that does not
 *    wait, for as long as the call may keep the CPU (below);
 *  - a kernel call other than a wait keeps the free CPU from every thread
 *    but a higher one until it returns or is seen to block
 *    (xbox_GuestCpuBlocked), or for GUEST_CPU_RESERVE_NS where a bridge
 *    blocks without saying so;
 *  - the calls that change who runs next, those a title makes around them,
 *    and those that raise the IRQL (ordinal_keeps), do not let go of the CPU
 *    at all: a thread raising itself must not find another one running when
 *    the call returns. A higher thread that took the CPU inside a raise kept
 *    it reserved at its own raise and waited there for the gate, whose holder
 *    waited for the CPU: 100 ms each time, and a title's decoder thread below
 *    both starved;
 *  - the queue alone keeps a low thread waiting. Its host thread is never
 *    below normal (xbox_KeSetBasePriorityThread): one that had the CPU and
 *    lowered itself then waited behind every busy program on the host, and
 *    the title stood still for the seconds it did.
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
#define GUEST_CPU_RESERVE_NS 100000000ull       /* a kernel call may keep the others out this long: */
#define GUEST_CPU_RESERVE_BLOCK_NS 5000000ull   /* any, and one that may block. The first is for a
                                                 * bridge that blocks without saying so; the host
                                                 * can take a thread off its CPU for tens of ms. */

static CRITICAL_SECTION s_lock;
static CONDITION_VARIABLE s_cv;
static INIT_ONCE s_once = INIT_ONCE_STATIC_INIT;
static int s_on;
static uint64_t s_trace_ns;                 /* RECOMP_GUEST_CPU_TRACE; 0 = off */
static uint64_t s_quantum_ns;               /* RECOMP_GUEST_QUANTUM */
static int s_prio_on;                       /* RECOMP_GUEST_PRIORITY */

/* Under s_lock. The queue is a list of the waiters themselves, by priority
 * and then by arrival; its first runs when the CPU is free. granted says a
 * hand-off reserved the free CPU for the first, so a returning caller may
 * not barge. Every priority is 0 with RECOMP_GUEST_PRIORITY off. */
typedef struct waiter { struct waiter *next; DWORD tid; LONG prio; } waiter;
static waiter *s_first;
static int s_free = 1;
static int s_granted;
static unsigned s_waiting;
static DWORD s_holder_tid;                  /* has the free CPU, or had it last */
static LONG s_holder_prio;
static int s_reserved;                      /* free, but only for a thread above s_holder_prio */
static uint64_t s_release_ns, s_reserve_ns;
static unsigned s_acquires;                 /* every take of the CPU, for the turn record */
static volatile LONG s_owner_tid;

/* Guest threads the title suspended or gave a priority, under s_lock. */
#define GC_STATES 64
static struct thread_state {
    DWORD tid;
    DWORD suspended;
    LONG prio;
    int parked;                             /* sleeps until it is resumed, then takes the CPU */
    int placed;                             /* place is in the queue for it */
    waiter place;
    uint64_t place_ns;                      /* until when; 0 = until it comes */
    uint64_t away_ns;                       /* ready until then: in a kernel call that does not
                                             * wait, and another thread has the CPU */
} s_state[GC_STATES];
static int s_nplaced;                       /* entries with placed set */
static int s_nsusp;                         /* entries with a suspend count */
static CONDITION_VARIABLE s_resume_cv;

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
    const char *p = getenv("RECOMP_GUEST_PRIORITY");
    long qms = q && *q ? strtol(q, NULL, 0) : 4;

    s_on = e && *e == '1';
    s_prio_on = p && *p == '1';
    s_trace_ns = t ? (uint64_t)(*t ? strtoul(t, NULL, 0) : 1) * 1000000ull : 0;
    s_quantum_ns = (uint64_t)(qms >= 0 ? qms : 4) * 1000000ull;   /* 0: hand over at every call */
    if (s_on) {
        fprintf(stderr, "  [KERNEL] guest CPU lock on: one guest thread runs"
                        " guest code at a time, %lu ms quantum%s\n",
                (unsigned long)(s_quantum_ns / 1000000ull),
                s_prio_on ? ", by thread priority" : "");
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
    InitializeConditionVariable(&s_resume_cv);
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

/* Under s_lock: what the title set on the thread; NULL when it set nothing
 * and make is 0, or the table is full. */
static struct thread_state *state_of(DWORD tid, int make)
{
    struct thread_state *unused = NULL;
    int i;

    for (i = 0; i < GC_STATES; i++) {
        if (s_state[i].tid == tid)
            return &s_state[i];
        if (!s_state[i].tid && !unused)
            unused = &s_state[i];
    }
    if (!make || !unused)
        return NULL;
    unused->tid = tid;
    return unused;
}

static int is_suspended(DWORD tid)
{
    struct thread_state *s = s_nsusp ? state_of(tid, 0) : NULL;
    return s && s->suspended;
}

static LONG prio_of(DWORD tid)
{
    struct thread_state *s = s_prio_on ? state_of(tid, 0) : NULL;
    return s ? s->prio : 0;
}

/* Under s_lock: wait out the calling thread's suspension. takes: it asks for
 * the CPU once it is resumed, so the resume may queue it. */
static void suspended_wait(DWORD tid, int takes)
{
    struct thread_state *s = state_of(tid, 0);

    if (s)
        s->parked = takes;
    while (is_suspended(tid))
        SleepConditionVariableCS(&s_resume_cv, &s_lock, INFINITE);
    if (s)
        s->parked = 0;
}

static void queue_add(waiter *w)
{
    waiter **at = &s_first;

    while (*at && (*at)->prio >= w->prio)
        at = &(*at)->next;
    w->next = *at;
    *at = w;
    s_waiting++;
}

static void queue_remove(waiter *w)
{
    waiter **at = &s_first;

    while (*at && *at != w)
        at = &(*at)->next;
    if (*at)
        *at = w->next;
    s_waiting--;
}

/* Under s_lock: queue a ready thread the host has yet to bring here. Nobody
 * takes the CPU past it. A resumed one will come, for nothing but its own
 * suspension keeps it (place_drop): until_ns is 0. One in a kernel call may
 * be blocked in it without having said so. */
static void place_add(struct thread_state *s, uint64_t until_ns)
{
    s->place_ns = until_ns;
    s->place.tid = s->tid;
    s->place.prio = s->prio;
    s->placed = 1;
    s_nplaced++;
    queue_add(&s->place);
    /* It cannot ask the holder to hand over yet. */
    if (!s_free && s->prio > s_holder_prio)
        preempt_set(PREEMPT_QUANTUM);
}

/* Under s_lock: the thread is here and takes its place over. */
static int place_take(waiter *me)
{
    struct thread_state *s = s_prio_on ? state_of(me->tid, 0) : NULL;
    waiter **at = &s_first;

    if (!s)
        return 0;
    s->away_ns = 0;
    if (!s->placed)
        return 0;
    while (*at != &s->place)
        at = &(*at)->next;
    me->next = s->place.next;
    *at = me;
    s->placed = 0;
    s_nplaced--;
    return 1;
}

/* Under s_lock: suspended again before it woke, blocked, or gone. */
static void place_drop(struct thread_state *s)
{
    if (!s->placed)
        return;
    queue_remove(&s->place);
    s->placed = 0;
    s_nplaced--;
    /* A CPU granted to it is the next one's. */
    if (!s_waiting)
        s_granted = 0;
    else if (s_free)
        WakeAllConditionVariable(&s_cv);
}

/* Under s_lock: drop the places of threads whose call blocked after all. */
static void places_expire(void)
{
    uint64_t now = xbox_HostNowNs();
    int i;

    for (i = 0; i < GC_STATES; i++)
        if (s_state[i].placed && s_state[i].place_ns && now >= s_state[i].place_ns)
            place_drop(&s_state[i]);
}

/* Under s_lock: the free CPU may go to a thread of this priority. */
static int open_to(LONG prio)
{
    return s_free && !(s_reserved && prio <= s_holder_prio
                       && xbox_HostNowNs() - s_release_ns < s_reserve_ns);
}

/* Whether the holder is to hand over to the first waiter: read without the
 * lock when priorities are off, where any waiter will do. */
static int first_may_follow(void)
{
    int yes;

    if (!s_waiting || !s_prio_on)
        return s_waiting != 0;
    EnterCriticalSection(&s_lock);
    yes = s_first && s_first->prio >= s_holder_prio;
    LeaveCriticalSection(&s_lock);
    return yes;
}

/* With priorities: whether a thread above the holder waits. */
static int higher_waits(void)
{
    int yes;

    if (!s_waiting)
        return 0;
    EnterCriticalSection(&s_lock);
    yes = s_first && s_first->prio > s_holder_prio;
    LeaveCriticalSection(&s_lock);
    return yes;
}

/* Take the CPU. barge: a returning caller (back from a kernel call or into
 * a callback) takes a free, ungranted CPU past the queue, and when the CPU
 * is held it asks for it now: its wait just completed, and the console's
 * dispatcher boosts a thread out of a wait (KeSetEvent's increment, the I/O
 * completion's) above the thread it interrupted, so the woken thread runs
 * at once and the holder waits. A joining or handing-over thread (a
 * preemption) queues behind every waiter and asks only past the quantum,
 * the round robin of equal priorities. */
/* Under s_lock: the free CPU goes to the first waiter, not to whoever comes. */
static void grant_first(void)
{
    preempt_set(0);                     /* the waiter's turn comes now */
    s_free = 1;
    s_reserved = 0;
    InterlockedExchange(&s_owner_tid, 0);
    if (s_waiting) {
        s_granted = 1;
        WakeAllConditionVariable(&s_cv);
    }
}

/* yield: the caller holds the CPU and hands over first. In one step with its
 * place in the queue, so no lower thread gets in between the two. */
static void guest_cpu_take(int barge, int yield)
{
    waiter me;
    uint64_t t0 = 0;
    int away, placed;
    DWORD self = GetCurrentThreadId();

    EnterCriticalSection(&s_lock);
    if (yield)
        grant_first();
again:
    if (is_suspended(self)) {
        suspended_wait(self, 1);
        barge = 0;                      /* made ready again, not woken */
    }
    me.tid = self;
    me.prio = prio_of(self);
    placed = place_take(&me);
    if (placed)
        barge = 0;
    if (s_holder_tid == self)
        s_reserved = 0;                 /* back from the call it was kept for */
    if (!placed && open_to(me.prio) && !s_granted
        && (!s_waiting || (barge && s_first->prio <= me.prio))) {
        s_free = 0;
    } else {
        if (!placed)
            queue_add(&me);
        if (!t0)
            t0 = xbox_HostNowNs();
        /* Not for this thread, but for one that sleeps until its poll. */
        if (s_first != &me && open_to(s_first->prio))
            WakeAllConditionVariable(&s_cv);
        if (!s_free && (me.prio > s_holder_prio || (barge && me.prio == s_holder_prio)))
            preempt_set(PREEMPT_QUANTUM);
        else if (s_nspin && me.prio == s_holder_prio && !preempt_get())
            preempt_set(PREEMPT_SPIN);
        while (!(s_first == &me && open_to(me.prio))) {
            SleepConditionVariableCS(&s_cv, &s_lock, GUEST_CPU_POLL_MS);
            /* Ask the holder to hand over at its next loop back edge
             * (RECOMP_BACK_EDGE) or kernel call: a woken thread at once,
             * a queued one past the quantum (the console's timer tick),
             * and before that at a spin edge. The holder clears the flag
             * when it cannot (at DISPATCH, or a spin request at another
             * edge), and the waiter raises it again at its next poll. */
            if (s_nplaced)
                places_expire();
            if (s_first == &me && open_to(me.prio))
                break;
            if (me.prio < s_holder_prio)
                continue;
            if (preempt_get() != PREEMPT_QUANTUM
                && (barge || me.prio > s_holder_prio
                    || xbox_HostNowNs() - t0 >= s_quantum_ns))
                preempt_set(PREEMPT_QUANTUM);
            else if (s_nspin && !preempt_get())
                preempt_set(PREEMPT_SPIN);
        }
        s_granted = 0;
        queue_remove(&me);
        if (is_suspended(self)) {
            /* Suspended while it queued: the turn goes to the next one. */
            if (s_waiting) {
                s_granted = 1;
                WakeAllConditionVariable(&s_cv);
            }
            goto again;
        }
        s_free = 0;
    }
    /* Taken back without a wait, the turn still ended at the soft release
     * if another thread had the CPU meanwhile (this one blocked in the
     * call): otherwise the record counts the time away as one turn -- a
     * thread back from a 96 s critical-section wait read as a 96 s turn. */
    if (s_reserved && s_holder_tid != self) {
        /* Taken from a thread that is in a call the CPU was kept for. */
        struct thread_state *s = state_of(s_holder_tid, 0);
        if (s)
            s->away_ns = s_release_ns + s_reserve_ns;
    }
    s_holder_tid = self;
    s_holder_prio = me.prio;
    s_reserved = 0;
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
            s_thr[t_slot].prio = s_prio_on ? me.prio
                                           : GetThreadPriority(GetCurrentThread());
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
 * until it has taken it. The turn ends here. ready_ns: how long the caller
 * counts as ready in the call it goes on with, 0 for one that waits. */
static void guest_cpu_handoff(int kind, uint32_t where, uint64_t ready_ns)
{
    uint64_t now = xbox_HostNowNs();
    struct thread_state *s;

    t_held = 0;
    turn_ended(now, kind, where);
    EnterCriticalSection(&s_lock);
    if (ready_ns && s_prio_on && (s = state_of(GetCurrentThreadId(), 0)) != NULL)
        s->away_ns = now + ready_ns;
    grant_first();
    LeaveCriticalSection(&s_lock);
}

static void guest_cpu_acquire(int barge)
{
    guest_cpu_take(barge, 0);
}

/* The turn ends here and the caller queues for its next one. */
static void guest_cpu_yield(int kind, uint32_t where)
{
    t_held = 0;
    turn_ended(xbox_HostNowNs(), kind, where);
    guest_cpu_take(0, 1);
}

/* Let go for a kernel call: free, taken straight back on return unless a
 * waiter got there first. The waiters are told only when the call may
 * block; otherwise their own 2 ms look finds it, should the call take that
 * long. */
static void guest_cpu_soft_release(int kind, uint32_t where, int wake, int reserve)
{
    t_held = 0;
    InterlockedIncrement(&s_releases);
    t_soft_ns = xbox_HostNowNs();
    t_soft_kind = kind;
    t_soft_where = where;
    EnterCriticalSection(&s_lock);
    s_free = 1;
    s_reserved = reserve && s_prio_on;
    s_release_ns = t_soft_ns;
    s_reserve_ns = wake ? GUEST_CPU_RESERVE_BLOCK_NS : GUEST_CPU_RESERVE_NS;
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

/* Of those, the ones a caller makes to wait: they open the CPU to every
 * thread. The rest usually return at once, and on the console no lower
 * thread ran meanwhile. */
static int ordinal_waits(uint32_t ordinal)
{
    switch (ordinal) {
    case 99: case 158: case 159: case 223: case 230:
    case 233: case 234: case 235:
        return 1;
    default:
        return 0;
    }
}

/* The calls that set or read what the scheduler goes by; none blocks,
 * except NtSuspendThread on the caller itself, which lets go there. With them
 * the two the XDK's SetThreadPriority and its like make around each: a title
 * that sets a flag, raises the thread below it and resumes it counts on that
 * thread not to run before the raise, and the flag was seen and taken back
 * in the first of the two when the host kept the caller off its core past
 * the reservation. They look a handle up and count, and never wait. And the
 * calls that take the one-CPU gate: they return at DISPATCH_LEVEL or above
 * (or run a routine there), where the console switches no threads. They let
 * go only while another guest thread has the gate (xbox_GuestCpuBlocked). */
static int ordinal_keeps(uint32_t ordinal)
{
    switch (ordinal) {
    case 129: case 130: case 160:       /* KeRaiseIrqlTo{Dpc,Synch}Level, KfRaiseIrql */
    case 153:                           /* KeSynchronizeExecution */
    case 124:                           /* KeQueryBasePriorityThread */
    case 143: case 144:                 /* KeSet{BasePriority,DisableBoost}Thread */
    case 224: case 231:                 /* NtResumeThread, NtSuspendThread */
    case 246: case 250:                 /* ObReferenceObjectByHandle, ObfDereferenceObject */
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

/* The host reuses thread ids: nothing set may outlive its thread. */
static void state_forget(void)
{
    struct thread_state *s;

    if (!xbox_GuestCpuOn())
        return;
    EnterCriticalSection(&s_lock);
    s = state_of(GetCurrentThreadId(), 0);
    if (s) {
        if (s->suspended)
            s_nsusp--;
        place_drop(s);
        memset(s, 0, sizeof *s);
    }
    LeaveCriticalSection(&s_lock);
}

void xbox_GuestCpuPart(void)
{
    if (t_held)
        guest_cpu_handoff(XBOX_GUEST_CPU_EXIT, 0, 0);
    state_forget();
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
        if (where == 258 /* PsTerminateSystemThread: ExitThread, no return */) {
            guest_cpu_handoff(XBOX_GUEST_CPU_EXIT, where, 0);
            state_forget();             /* xbox_GuestCpuPart is never reached */
        }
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
        /* With priorities a yield gives way to an equal or higher thread
         * only, as on the console: a hand-over with nobody of the kind
         * waiting left the CPU to a lower one during the bridge's
         * SwitchToThread. */
        else if (where == 238 && s_prio_on && !first_may_follow())
            t_kept = 1;
        else if (where == 238 /* NtYieldExecution */
            || (s_waiting && !xbox_IrqlThisThreadBlocksDpcs()
                && (preempt_get() == PREEMPT_QUANTUM
                    || xbox_HostNowNs() - t_turn_ns >= s_quantum_ns)
                && first_may_follow())) {
            if (s_prio_on && ordinal_keeps(where)) {
                /* The turn ends before the call, not in it. */
                guest_cpu_yield(kind, where);
                t_kept = 1;
            } else {
                guest_cpu_handoff(kind, where,
                                  ordinal_waits(where) ? 0 :
                                  ordinal_may_block(where) ? GUEST_CPU_RESERVE_BLOCK_NS
                                                           : GUEST_CPU_RESERVE_NS);
            }
        } else if (s_prio_on && ordinal_keeps(where))
            t_kept = 1;
        else
            guest_cpu_soft_release(kind, where, ordinal_may_block(where),
                                   !ordinal_waits(where));
    } else {
        guest_cpu_soft_release(kind, where, 0, 0);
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
    int kept = t_kept;

    t_kept = 0;
    if (!t_held) {
        if (xbox_GuestCpuOn())
            guest_cpu_acquire(1);
    } else if (kept && s_prio_on && higher_waits()
               && !xbox_IrqlThisThreadBlocksDpcs()) {
        /* The call made a higher thread ready, or lowered this one below a
         * waiter: the console switches before it returns. */
        guest_cpu_yield(XBOX_GUEST_CPU_KERNEL, 0);
    }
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
        /* Kept over a call that blocks after all: let go now, as at any
         * call that may block. The thunk takes it back. */
        t_kept = 0;
        guest_cpu_soft_release(XBOX_GUEST_CPU_KERNEL, 0, 1, 0);
        return;
    }
    if (t_held || !t_guest || !xbox_GuestCpuOn())
        return;
    /* Nobody queued and nothing reserved: nothing to tell. A reservation is
     * dropped even with nobody queued: the thread this one waits for may be
     * away in a kernel call of its own and come for the CPU later. */
    if (!s_waiting && !s_reserved && !s_prio_on)
        return;
    EnterCriticalSection(&s_lock);
    if (s_prio_on) {
        struct thread_state *s = state_of(GetCurrentThreadId(), 0);
        if (s) {                        /* waits: not ready until it is back */
            s->away_ns = 0;
            place_drop(s);
        }
    }
    if (s_holder_tid == GetCurrentThreadId())
        s_reserved = 0;                 /* this call's, not another thread's */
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
    if (!first_may_follow() || xbox_IrqlThisThreadBlocksDpcs()) {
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
    guest_cpu_yield(XBOX_GUEST_CPU_PREEMPT, va);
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
        guest_cpu_soft_release(XBOX_GUEST_CPU_CALLBACK, 0, 0, 0);
}

DWORD xbox_GuestCpuSuspendThread(DWORD tid)
{
    struct thread_state *s;
    DWORD prev = (DWORD)-1;
    int takes = t_held;                 /* the thunk gets the CPU back for it */

    if (!tid || !xbox_GuestCpuOn())
        return prev;
    if (tid == GetCurrentThreadId())
        xbox_GuestCpuBlocked();
    EnterCriticalSection(&s_lock);
    s = state_of(tid, 1);
    if (s) {
        prev = s->suspended++;
        if (!prev)
            s_nsusp++;
        place_drop(s);
        if (tid == GetCurrentThreadId())
            suspended_wait(tid, takes);
    }
    LeaveCriticalSection(&s_lock);
    return prev;
}

DWORD xbox_GuestCpuResumeThread(DWORD tid)
{
    struct thread_state *s;
    DWORD prev = 0;

    if (!tid || !xbox_GuestCpuOn())
        return 0;
    EnterCriticalSection(&s_lock);
    s = state_of(tid, 0);
    if (s && s->suspended) {
        prev = s->suspended--;
        if (!s->suspended) {
            s_nsusp--;
            WakeAllConditionVariable(&s_resume_cv);
            /* Ready from here on, as on the console, whenever the host wakes
             * it: a higher thread gets the CPU before this call returns
             * (xbox_GuestCpuAcquire hands over to the first of the queue).
             * A caller that went on meanwhile did its next step first, and
             * one that raises a server and resumes it until it answers
             * raised it again after the answer, for good. */
            if (s_prio_on && s->parked && !s->placed)
                place_add(s, 0);
        }
    }
    LeaveCriticalSection(&s_lock);
    return prev;
}

/* KeSetBasePriorityThread. It holds from here on for the thread wherever it
 * is: holding the CPU, away in a kernel call, queued, or not started yet. */
int xbox_GuestCpuPriority(DWORD tid, LONG *increment)
{
    struct thread_state *s;

    if (!tid || !xbox_GuestCpuOn() || !s_prio_on)
        return 0;
    EnterCriticalSection(&s_lock);
    s = state_of(tid, 0);
    *increment = s ? s->prio : 0;
    LeaveCriticalSection(&s_lock);
    return 1;
}

void xbox_GuestCpuSetPriority(DWORD tid, LONG increment)
{
    struct thread_state *s;
    waiter *w;

    if (!tid || !xbox_GuestCpuOn() || !s_prio_on)
        return;
    EnterCriticalSection(&s_lock);
    s = state_of(tid, 1);
    if (s) {
        s->prio = increment;
        if (tid == s_holder_tid)        /* the CPU is kept at its new priority */
            s_holder_prio = increment;
        for (w = s_first; w && w->tid != tid; w = w->next)
            ;
        if (w) {
            queue_remove(w);
            w->prio = increment;
            queue_add(w);
        } else if (tid != s_holder_tid && increment > s_holder_prio
                   && !s->suspended && s->away_ns > xbox_HostNowNs()) {
            /* The console's thread was interrupted inside the call, and runs
             * now. A caller that went on would find it come at any later
             * step, in the middle of the next raise too. */
            place_add(s, s->away_ns);
        }
        if (s_first && open_to(s_first->prio))
            WakeAllConditionVariable(&s_cv);
    }
    LeaveCriticalSection(&s_lock);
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
