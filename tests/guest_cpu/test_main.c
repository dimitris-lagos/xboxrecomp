/*
 * The guest CPU (kernel_guest_cpu.c, RECOMP_GUEST_LOCK=1): one guest thread
 * runs guest code at a time, handed over in FIFO order at kernel calls and
 * at loop back edges past the quantum.
 *
 * A title's level loader and its loader thread can add entries to one
 * global pool with a read-modify-write the console's one CPU never
 * interleaved. The cases, each ordered by events or by the lock's own waiter count rather
 * than run many times:
 *  - off: every call is a no-op, and two guest threads run guest code at
 *    once (the race, recorded);
 *  - off: four threads' unlocked read-modify-writes lose updates (the bug,
 *    recorded); on: none lost, with yields and kernel-call releases between
 *    the iterations;
 *  - a yield (NtYieldExecution) with three waiters serves them oldest
 *    first and the yielder last;
 *  - at DISPATCH a kernel call keeps the CPU, even past the quantum;
 *  - a kernel call that may block lets a waiter run, and the caller takes
 *    the CPU back only when the waiter has let go; one that returns at once
 *    switches nobody, even with a waiter queued; past the quantum (here 0)
 *    any kernel call hands over, as NtYieldExecution does;
 *  - a bridge-run callback on a guest thread takes the CPU the call let go
 *    of; a host thread's does not;
 *  - a thread created by a guest thread runs once its creator lets the CPU
 *    go, not inside the creating call (and without that, first: recorded);
 *  - a back edge registered as a spin hands over as soon as a thread waits,
 *    long before the quantum; any other edge keeps the CPU and drops that
 *    request;
 *  - a thread suspended while it queues gives its place away, runs nothing
 *    until its resume and then runs; one that suspends itself waits for the
 *    resume, and counts nest;
 *  - RECOMP_GUEST_PRIORITY=1: a lower thread gets the CPU neither past the
 *    quantum nor in the middle of a quick kernel call, but does at a wait;
 *    a higher one gets it at the next back edge, before older lower ones;
 *    and a raise keeps the CPU, so a higher thread woken meanwhile cannot take
 *    it and then wait for the gate the raise took, each waiting for the other;
 *  - a resumed higher thread runs before its resumer goes on however late the
 *    host wakes it, the calls around a change of priority keep the CPU however
 *    long the host takes the caller off its core, a raise waits for a thread
 *    in the middle of such a call, and the host never runs a
 *    thread below normal for a low guest priority; the three together, with
 *    every core the test has busy: a server raised, resumed until it answers
 *    and lowered again is never left raised;
 *  - the counters: holds, waits, yields, the longest hold and where it ended.
 * A watchdog fails the test instead of hanging it.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "platform/host_time.h"

#include <stdio.h>
#ifdef _WIN32
#include <mmsystem.h>   /* timeBeginPeriod */
#endif
#include <stdlib.h>
#include <string.h>

/* Provided by the generated title; nothing here calls a guest function. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static int failures;

/* The flag is only ever accessed atomically (kernel.h). */
static int32_t preempt_flag(void)
{
    return (int32_t)InterlockedCompareExchange(
        (volatile LONG *)&g_xbox_guest_cpu_preempt, 0, 0);
}

static void preempt_flag_set(int32_t v)
{
    InterlockedExchange((volatile LONG *)&g_xbox_guest_cpu_preempt, (LONG)v);
}

static void check(int ok, const char *what)
{
    printf("  %-62s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static void set_env(const char *name, const char *v)
{
#ifdef _WIN32
    _putenv_s(name, v ? v : "");
#else
    if (v)
        setenv(name, v, 1);
    else
        unsetenv(name);
#endif
    xbox_GuestCpuReloadConfig();
}

static void set_lock(const char *v)
{
    set_env("RECOMP_GUEST_LOCK", v);
}

/* The kernel thunk's NtYieldExecution: a hand-off whatever the quantum. */
static void yield_cpu(void)
{
    if (xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 238))
        xbox_GuestCpuAcquire();
}

static void join(HANDLE t)
{
    WaitForSingleObject(t, 20000);
    CloseHandle(t);
}

/* Wait for the guest CPU's queue to reach n waiters; 0 on timeout. */
static int wait_waiting(int n, int ms)
{
    uint64_t t0 = xbox_HostNowNs();
    while (xbox_GuestCpuWaiting() != n) {
        if (xbox_HostNowNs() - t0 > (uint64_t)ms * 1000000ull)
            return 0;
        Sleep(1);
    }
    return 1;
}

/* Wait for a shared word to reach a value; 0 on timeout. */
static int wait_for(volatile LONG *w, LONG v, int ms)
{
    uint64_t t0 = xbox_HostNowNs();
    while (InterlockedCompareExchange(w, 0, 0) != v) {
        if (xbox_HostNowNs() - t0 > (uint64_t)ms * 1000000ull)
            return 0;
        Sleep(0);
    }
    return 1;
}

static DWORD WINAPI watchdog(LPVOID unused)
{
    (void)unused;
    Sleep(90000);
    fprintf(stderr, "guest_cpu: watchdog: a case hung\n");
    fflush(stderr);
    _Exit(1);
    return 0;
}

/* ── Two guest threads in guest code at once (the lock off) ───────── */

static volatile LONG s_in[2], s_saw_other[2];

static DWORD WINAPI overlap_thread(LPVOID p)
{
    int me = (int)(intptr_t)p, other = 1 - me;
    uint64_t t0 = xbox_HostNowNs();

    xbox_GuestCpuJoin();
    InterlockedExchange(&s_in[me], 1);
    /* Guest code that waits for the other thread's guest code: with the
     * lock on and no yield this would never end. */
    while (!s_in[other] && xbox_HostNowNs() - t0 < 2000000000ull)
        Sleep(0);
    InterlockedExchange(&s_saw_other[me], s_in[other]);
    xbox_GuestCpuPart();
    return 0;
}

static void switched_off(void)
{
    HANDLE a, b;

    set_lock(NULL);
    check(!xbox_GuestCpuOn(), "off: the default is off");
    xbox_GuestCpuJoin();
    check(!xbox_GuestCpuHeld() && xbox_GuestCpuIsGuestThread(),
          "off: a join marks the thread and takes nothing");
    check(xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 1) == 0,
          "off: a release has nothing to let go of");
    xbox_GuestCpuAcquire();
    yield_cpu();
    check(!xbox_GuestCpuHeld() && xbox_GuestCpuEnterCallback() == 0,
          "off: acquire, yield and a callback entry are no-ops");
    xbox_GuestCpuPart();

    a = CreateThread(NULL, 0, overlap_thread, (LPVOID)0, 0, NULL);
    b = CreateThread(NULL, 0, overlap_thread, (LPVOID)1, 0, NULL);
    join(a);
    join(b);
    check(s_saw_other[0] && s_saw_other[1],
          "off: two guest threads run guest code at once (the race, recorded)");
}

/* ── The read-modify-write ────────────────────────────────────────── */

#define RMW_THREADS 4
#define RMW_ITERS   60000
static volatile LONG s_shared;
static volatile LONG s_rmw_started;

static void rmw_delay(void)
{
    /* The lifted add is a load, an add and a store; a few dozen host
     * instructions between them is the window a host tick lands in. */
    volatile int k;
    for (k = 0; k < 40; k++) ;
}

static DWORD WINAPI rmw_thread(LPVOID p)
{
    int i;

    (void)p;
    xbox_GuestCpuJoin();
    InterlockedIncrement(&s_rmw_started);
    for (i = 0; i < RMW_ITERS; i++) {
        LONG v = s_shared;                  /* the guest's unlocked RMW */
        rmw_delay();
        s_shared = v + 1;
        /* Between two RMWs, not inside one: a yield is a preemption point,
         * and an RMW across one is the title's own bug on the console too. */
        if ((i & 15) == 15)
            yield_cpu();
        if ((i & 63) == 63) {               /* a kernel call */
            int held = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 99);
            Sleep(0);
            if (held)
                xbox_GuestCpuAcquire();
        }
    }
    xbox_GuestCpuPart();
    return 0;
}

static LONG run_rmw(void)
{
    HANDLE t[RMW_THREADS];
    int i;

    s_shared = 0;
    s_rmw_started = 0;
    /* Lock on: hold the CPU until all four have queued, or a loaded host
     * can run them one after another and none ever waits. */
    if (xbox_GuestCpuOn())
        xbox_GuestCpuJoin();
    for (i = 0; i < RMW_THREADS; i++)
        t[i] = CreateThread(NULL, 0, rmw_thread, NULL, 0, NULL);
    if (xbox_GuestCpuOn()) {
        wait_waiting(RMW_THREADS, 5000);
        xbox_GuestCpuPart();
    }
    for (i = 0; i < RMW_THREADS; i++)
        join(t[i]);
    return s_shared;
}

static void exclusion(void)
{
    LONG off, on;
    XboxGuestCpuStats st;

    set_lock(NULL);
    off = run_rmw();
    printf("    lock off: %ld of %d updates kept\n", (long)off,
           RMW_THREADS * RMW_ITERS);
    check(off <= RMW_THREADS * RMW_ITERS,
          "off: the count never exceeds the updates (lost ones recorded above)");

    set_lock("1");
    xbox_GuestCpuStatsGet(&st, 1);
    on = run_rmw();
    xbox_GuestCpuStatsGet(&st, 0);
    check(on == RMW_THREADS * RMW_ITERS,
          "on: four threads' unlocked RMWs lose nothing");
    check(st.turns > 0 && st.waits > 0,
          "on: the threads waited and the holder yielded to them");
}

/* ── FIFO ─────────────────────────────────────────────────────────── */

static volatile LONG s_order[8], s_seq;

static DWORD WINAPI waiter_thread(LPVOID p)
{
    LONG me = (LONG)(intptr_t)p;
    LONG i;

    xbox_GuestCpuJoin();
    i = InterlockedIncrement(&s_seq) - 1;
    s_order[i] = me;
    xbox_GuestCpuPart();
    return 0;
}

static void fifo(void)
{
    HANDLE t[3];
    LONG i;
    int queued = 1;

    set_lock("1");
    s_seq = 0;
    memset((void *)s_order, 0, sizeof s_order);
    xbox_GuestCpuJoin();
    for (i = 0; i < 3; i++) {
        t[i] = CreateThread(NULL, 0, waiter_thread, (LPVOID)(intptr_t)(i + 1), 0, NULL);
        /* Each one queued before the next starts, so the order is known. */
        queued &= wait_waiting(i + 1, 5000);
    }
    check(queued, "fifo: three waiters queued in order");
    yield_cpu();
    i = InterlockedIncrement(&s_seq) - 1;
    s_order[i] = 9;
    check(s_order[0] == 1 && s_order[1] == 2 && s_order[2] == 3 && s_order[3] == 9,
          "fifo: a yield serves the oldest waiter first, the yielder last");
    check(xbox_GuestCpuWaiting() == 0, "fifo: nobody left waiting");
    xbox_GuestCpuPart();
    for (i = 0; i < 3; i++)
        join(t[i]);
}

/* ── A kernel call ────────────────────────────────────────────────── */

static volatile LONG s_kc_ran, s_kc_let_go;

static DWORD WINAPI kernel_call_waiter(LPVOID p)
{
    (void)p;
    xbox_GuestCpuJoin();
    InterlockedExchange(&s_kc_ran, 1);
    Sleep(20);                              /* holds it a while */
    InterlockedExchange(&s_kc_let_go, 1);
    xbox_GuestCpuPart();
    return 0;
}

static void kernel_call(void)
{
    HANDLE t;
    int held, ran_during;

    set_lock("1");
    s_kc_ran = s_kc_let_go = 0;
    xbox_GuestCpuJoin();
    t = CreateThread(NULL, 0, kernel_call_waiter, NULL, 0, NULL);
    check(wait_waiting(1, 5000),
          "kernel call: the other thread waits while this one runs");
    held = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 233); /* NtWaitForSingleObject */
    ran_during = wait_for(&s_kc_ran, 1, 5000);
    xbox_GuestCpuAcquire();                                /* back to guest code */
    check(held && ran_during, "kernel call: the waiter ran for the call's length");
    check(s_kc_let_go && xbox_GuestCpuHeld(),
          "kernel call: the caller got the CPU back once the waiter let go");
    xbox_GuestCpuPart();
    join(t);
}

/* ── A short kernel call, and the quantum ─────────────────────────── */

static volatile LONG s_short_ran;
static HANDLE s_short_go;

static DWORD WINAPI short_waiter(LPVOID p)
{
    (void)p;
    xbox_GuestCpuJoin();
    /* Got in on its poll during the short call (a loaded host): keep the
     * CPU until the test has read the release's counts. */
    WaitForSingleObject(s_short_go, 10000);
    InterlockedExchange(&s_short_ran, 1);
    xbox_GuestCpuPart();
    return 0;
}

static void short_call(void)
{
    HANDLE t;
    int held;
    XboxGuestCpuStats st;

    set_lock("1");
    /* Inside the quantum however slow the host is in getting here. */
    set_env("RECOMP_GUEST_QUANTUM", "1000");
    s_short_ran = 0;
    s_short_go = CreateEventA(NULL, TRUE, FALSE, NULL);
    xbox_GuestCpuJoin();
    t = CreateThread(NULL, 0, short_waiter, NULL, 0, NULL);
    check(wait_waiting(1, 5000),
          "short call: a waiter is queued");
    /* KfRaiseIrql, say: returns at once. The call soft-releases without
     * waking the waiter and the caller barges back. The counts tell the
     * choice; who runs does not: a caller descheduled for 2 ms lets the
     * waiter's poll find the CPU free. */
    xbox_GuestCpuStatsGet(&st, 1);
    held = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 161);
    xbox_GuestCpuStatsGet(&st, 0);
    SetEvent(s_short_go);
    xbox_GuestCpuAcquire();
    check(held && xbox_GuestCpuHeld() && st.releases == 1 && st.turns == 0,
          "short call: a call that returns at once switches nobody");
    if (s_short_ran) {
        /* The waiter got in on its poll and has left: queue another. */
        join(t);
        s_short_ran = 0;
        t = CreateThread(NULL, 0, short_waiter, NULL, 0, NULL);
        check(wait_waiting(1, 5000), "short call: a second waiter is queued");
    }
    /* NtYieldExecution hands over whatever the quantum. */
    xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 238);
    xbox_GuestCpuAcquire();
    check(s_short_ran && xbox_GuestCpuHeld(), "short call: NtYieldExecution hands over");
    xbox_GuestCpuPart();
    join(t);

    /* Quantum 0: any kernel call hands over once a thread waits. */
    set_env("RECOMP_GUEST_QUANTUM", "0");
    s_short_ran = 0;
    xbox_GuestCpuStatsGet(&st, 1);
    xbox_GuestCpuJoin();
    t = CreateThread(NULL, 0, short_waiter, NULL, 0, NULL);
    check(wait_waiting(1, 5000),
          "quantum 0: a waiter is queued");
    xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 161);
    xbox_GuestCpuAcquire();
    xbox_GuestCpuStatsGet(&st, 0);
    check(s_short_ran && xbox_GuestCpuHeld() && st.turns >= 1,
          "quantum 0: the same call hands over, a turn ended at ordinal 161");
    check(st.max_turn_kind == XBOX_GUEST_CPU_KERNEL && st.max_turn_where == 161,
          "quantum 0: the longest turn names the ordinal");
    xbox_GuestCpuPart();
    join(t);
    CloseHandle(s_short_go);
    set_env("RECOMP_GUEST_QUANTUM", NULL);
}

/* ── A bridge-run callback ────────────────────────────────────────── */

static volatile LONG s_host_took;

static DWORD WINAPI host_thread(LPVOID p)
{
    (void)p;
    s_host_took = xbox_GuestCpuEnterCallback();  /* not a guest thread */
    xbox_GuestCpuLeaveCallback((int)s_host_took);
    return 0;
}

static void callback(void)
{
    HANDLE t;
    int took, took2;

    set_lock("1");
    xbox_GuestCpuJoin();
    xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 3);        /* in a bridge */
    took = xbox_GuestCpuEnterCallback();
    check(took == 1 && xbox_GuestCpuHeld(),
          "callback: on a guest thread it takes the CPU the call let go of");
    took2 = xbox_GuestCpuEnterCallback();
    check(took2 == 0, "callback: a nested entry finds it held and takes nothing");
    xbox_GuestCpuLeaveCallback(took2);
    check(xbox_GuestCpuHeld(), "callback: the nested leave leaves it held");
    xbox_GuestCpuLeaveCallback(took);
    check(!xbox_GuestCpuHeld(), "callback: the leave gives it back to the bridge");
    xbox_GuestCpuAcquire();
    xbox_GuestCpuPart();
    t = CreateThread(NULL, 0, host_thread, NULL, 0, NULL);
    join(t);
    check(s_host_took == 0, "callback: a host thread's routine takes nothing");
}

/* ── A new thread waits for its creator ────────────────────────────── */

static volatile LONG s_ready_flag, s_child_saw = -1;

static DWORD WINAPI child_thread(LPVOID p)
{
    (void)p;
    xbox_GuestCpuJoin();
    InterlockedExchange(&s_child_saw, s_ready_flag);
    xbox_GuestCpuPart();
    return 0;
}

/* A title creates a thread and then sets the flag the thread checks first.
 * The creating call (PsCreateSystemThreadEx) let the CPU go; without the
 * creator taking it back the child joins on the free CPU and runs first,
 * sees the flag clear (the race, recorded); with xbox_GuestCpuReadyThread
 * it queues, and runs only once the creator has set the flag and blocked. */
static void ready_thread(void)
{
    HANDLE t;

    set_lock("1");
    xbox_GuestCpuJoin();

    s_ready_flag = 0;
    s_child_saw = -1;
    xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 255);
    t = CreateThread(NULL, 0, child_thread, NULL, 0, NULL);
    check(wait_for(&s_child_saw, 0, 5000),
          "ready: unheld, the child ran first and saw the flag clear");
    xbox_GuestCpuAcquire();
    InterlockedExchange(&s_ready_flag, 1);
    join(t);

    s_ready_flag = 0;
    s_child_saw = -1;
    xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 255);
    xbox_GuestCpuReadyThread();
    check(xbox_GuestCpuHeld(), "ready: the creator holds the CPU again");
    t = CreateThread(NULL, 0, child_thread, NULL, 0, NULL);
    xbox_GuestCpuAcquire();             /* the thunk's return: held already */
    check(wait_waiting(1, 5000) && s_child_saw == -1,
          "ready: the child queues behind its creator");
    InterlockedExchange(&s_ready_flag, 1);
    xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 99);  /* a sleep */
    check(wait_for(&s_child_saw, 1, 5000),
          "ready: it runs when the creator blocks, and sees the flag set");
    xbox_GuestCpuAcquire();
    join(t);
    xbox_GuestCpuPart();
    set_lock("0");
}

/* ── A loop back edge past the quantum (RECOMP_BACK_EDGE) ─────────── */

static volatile LONG s_be_ran;

static DWORD WINAPI back_edge_waiter(LPVOID p)
{
    (void)p;
    xbox_GuestCpuJoin();
    InterlockedExchange(&s_be_ran, 1);
    xbox_GuestCpuPart();
    return 0;
}

/* The holder loops in "lifted code" with no kernel call, checking the flag
 * at the back edge as generated code does. */
static void back_edge(void)
{
    HANDLE t;
    uint64_t t0;
    int preempted = 0, flagged = 0;
    XboxGuestCpuStats st;

    set_lock("1");
    set_env("RECOMP_GUEST_QUANTUM", "4");
    s_be_ran = 0;
    xbox_GuestCpuJoin();
    xbox_GuestCpuStatsGet(&st, 1);
    t = CreateThread(NULL, 0, back_edge_waiter, NULL, 0, NULL);
    check(wait_waiting(1, 5000),
          "back edge: the other thread waits while this one loops");
    t0 = xbox_HostNowNs();
    while (!s_be_ran && xbox_HostNowNs() - t0 < 2000000000ull) {
        if (preempt_flag()) {
            flagged = 1;
            xbox_GuestCpuPreempt(0x00010001u);       /* RECOMP_BACK_EDGE */
            preempted = 1;
        }
    }
    check(flagged, "back edge: past the quantum the waiter raised the preempt flag");
    check(preempted && s_be_ran, "back edge: the holder handed over there and the waiter ran");
    check(xbox_GuestCpuHeld(), "back edge: the holder queued behind it and has the CPU again");
    check(!preempt_flag(), "back edge: the hand-off cleared the flag");
    xbox_GuestCpuStatsGet(&st, 0);
    check(st.preempts >= 1 && st.max_turn_kind == XBOX_GUEST_CPU_PREEMPT,
          "back edge: the turn is counted as a preemption at the edge");
    join(t);
    xbox_GuestCpuPart();
    set_env("RECOMP_GUEST_QUANTUM", NULL);

    /* The lock off: the flag never rises and the check is inert. */
    set_lock("0");
    preempt_flag_set(1);
    xbox_GuestCpuPreempt(0x00010001u);
    check(preempt_flag() == 1 && !xbox_GuestCpuHeld(),
          "back edge: with the lock off the check does nothing");
    preempt_flag_set(0);
}

/* ── A spin edge hands over as soon as a thread waits ─────────────── */

static volatile LONG s_sp_ran;

static DWORD WINAPI spin_waiter(LPVOID p)
{
    (void)p;
    xbox_GuestCpuJoin();
    InterlockedExchange(&s_sp_ran, 1);
    xbox_GuestCpuPart();
    return 0;
}

/* A quantum of a second, so only the spin edge can explain a hand-off in
 * the first 500 ms. Another edge does not hand over for the same request,
 * and drops it. Run last: the spin edge stays registered. */
static void spin_edge(void)
{
    HANDLE t;
    uint64_t t0;
    int other_kept = 1, other_dropped = 0;

    set_lock("1");
    set_env("RECOMP_GUEST_QUANTUM", "1000");
    xbox_GuestCpuSpinEdge(0x00020002u);
    s_sp_ran = 0;
    xbox_GuestCpuJoin();
    t = CreateThread(NULL, 0, spin_waiter, NULL, 0, NULL);
    check(wait_waiting(1, 5000), "spin edge: the other thread waits");
    /* An ordinary back edge first: it keeps the CPU and drops the request. */
    t0 = xbox_HostNowNs();
    while (!other_dropped && xbox_HostNowNs() - t0 < 200000000ull) {
        if (preempt_flag()) {
            xbox_GuestCpuPreempt(0x00010001u);
            other_kept &= xbox_GuestCpuHeld() && !s_sp_ran;
            other_dropped = !preempt_flag();
        }
    }
    check(other_kept && other_dropped,
          "spin edge: another edge keeps the CPU and drops the spin request");
    /* The spin edge: the waiter's next poll asks again, and it hands over. */
    t0 = xbox_HostNowNs();
    while (!s_sp_ran && xbox_HostNowNs() - t0 < 500000000ull) {
        if (preempt_flag())
            xbox_GuestCpuPreempt(0x00020002u);
    }
    check(s_sp_ran, "spin edge: the holder hands over there long before its quantum");
    check(xbox_GuestCpuHeld(), "spin edge: and has the CPU again after the waiter");
    join(t);
    xbox_GuestCpuPart();
    set_env("RECOMP_GUEST_QUANTUM", NULL);
    set_lock("0");
}

/* ── A thread back from a wait preempts the holder at once ─────────── */

static volatile LONG s_wk_ran, s_wk_wait_ms = -1, s_wk_go;

/* "Blocks" in a kernel call with the CPU let go, then comes back: the
 * acquire must raise the flag at once, not past the (here 1 s) quantum. */
static DWORD WINAPI wake_waiter(LPVOID p)
{
    uint64_t t0;
    (void)p;
    xbox_GuestCpuJoin();
    xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 233 /* NtWaitForSingleObject */);
    InterlockedExchange(&s_wk_go, 1);
    Sleep(50);
    t0 = xbox_HostNowNs();
    xbox_GuestCpuAcquire();
    InterlockedExchange(&s_wk_wait_ms, (LONG)((xbox_HostNowNs() - t0) / 1000000u));
    InterlockedExchange(&s_wk_ran, 1);
    xbox_GuestCpuPart();
    return 0;
}

static volatile uint64_t s_bl_ran_ns;

static DWORD WINAPI blocked_waiter(LPVOID p)
{
    (void)p;
    xbox_GuestCpuJoin();
    s_bl_ran_ns = xbox_HostNowNs();
    InterlockedExchange(&s_wk_ran, 2);
    xbox_GuestCpuPart();
    return 0;
}

static void wake(void)
{
    HANDLE t;
    XboxGuestCpuStats st;
    uint64_t t0;
    int preempted = 0, flagged = 0;

    set_lock("1");
    set_env("RECOMP_GUEST_QUANTUM", "1000");
    s_wk_ran = 0;
    s_wk_go = 0;
    xbox_GuestCpuStatsGet(&st, 1);
    t = CreateThread(NULL, 0, wake_waiter, NULL, 0, NULL);
    check(wait_for(&s_wk_go, 1, 5000), "wake: the other thread let go in its call");
    xbox_GuestCpuJoin();
    check(xbox_GuestCpuHeld(), "wake: this thread took the free CPU meanwhile");
    t0 = xbox_HostNowNs();
    while (xbox_HostNowNs() - t0 < 2000000000ull && !s_wk_ran) {
        if (preempt_flag()) {
            flagged = 1;
            xbox_GuestCpuPreempt(0x00010001u);
            preempted = 1;
        }
    }
    check(flagged && preempted && s_wk_ran == 1,
          "wake: back from its call it asked, and the holder handed over at the edge");
    check(s_wk_wait_ms >= 0 && s_wk_wait_ms < 500,
          "wake: it ran well inside the 1 s quantum");
    check(xbox_GuestCpuHeld() && !preempt_flag(),
          "wake: the holder has the CPU back and the flag is clear");
    xbox_GuestCpuStatsGet(&st, 0);
    check(st.preempts >= 1, "wake: the turn is counted as a preemption");
    join(t);

    /* A contended critical section: the holder of the guest CPU lets go in
     * a call that does not wake the waiters, then blocks on the host; the
     * Blocked hook wakes them so one takes the CPU, and the thread takes
     * it back (and preempts) on its return. Without the hook the waiter's
     * 2 ms poll would take the CPU all the same, so the gap from the hook
     * to the waiter's run is what tells: eight rounds, none over 1.5 ms
     * and under 4 ms in all (the poll alone would spend about 8). */
    {
        int i, ok = 1;
        uint64_t sum = 0, worst = 0;
        for (i = 0; i < 8; i++) {
            uint64_t gap;
            s_wk_ran = 0;
            s_bl_ran_ns = 0;
            t = CreateThread(NULL, 0, blocked_waiter, NULL, 0, NULL);
            ok &= wait_waiting(1, 5000);
            xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 277 /* RtlEnterCriticalSection */);
            t0 = xbox_HostNowNs();
            xbox_GuestCpuBlocked();
            ok &= wait_for(&s_wk_ran, 2, 5000);
            join(t);
            gap = s_bl_ran_ns > t0 ? s_bl_ran_ns - t0 : 0;
            sum += gap;
            if (gap > worst)
                worst = gap;
            xbox_GuestCpuAcquire();
            ok &= xbox_GuestCpuHeld();
        }
        check(ok, "blocked: told, the waiter took the free CPU each round, and the thread took it back");
        check(worst < 1500000ull && sum < 4000000ull,
              "blocked: the waiter ran on the hook, not on its poll");
        if (!(worst < 1500000ull && sum < 4000000ull))
            printf("    (worst %.2f ms, sum %.2f ms)\n", worst / 1e6, sum / 1e6);
    }
    xbox_GuestCpuPart();
    set_env("RECOMP_GUEST_QUANTUM", NULL);
    set_lock("0");
}

/* ── A kernel call at DISPATCH never hands over ───────────────────── */

static volatile LONG s_dp_ran;
static HANDLE s_dp_go;

/* Keeps the CPU, once it has it, until the test has looked: its leaving is a
 * hand-off, which would lower the flag the test reads. */
static DWORD WINAPI dispatch_waiter(LPVOID p)
{
    (void)p;
    xbox_GuestCpuJoin();
    InterlockedExchange(&s_dp_ran, 1);
    WaitForSingleObject(s_dp_go, 10000);
    xbox_GuestCpuPart();
    return 0;
}

/* The thunk comes here at every ordinal, KfLowerIrql and KeReleaseSpinLock
 * included, with the caller still holding the DISPATCH gate: the call must
 * keep the CPU, flag or quantum notwithstanding (the console switches no
 * threads at DISPATCH), or the gate holder queues behind waiters, and so
 * does every interrupt posted to the gate. */
static void dispatch_call(void)
{
    HANDLE t;
    XboxGuestCpuStats st;
    int saved, held;
    int32_t flag;

    set_lock("1");
    set_env("RECOMP_GUEST_QUANTUM", "0");
    s_dp_ran = 0;
    s_dp_go = CreateEventA(NULL, TRUE, FALSE, NULL);
    xbox_GuestCpuJoin();
    xbox_GuestCpuStatsGet(&st, 1);
    t = CreateThread(NULL, 0, dispatch_waiter, NULL, 0, NULL);
    check(wait_waiting(1, 5000),
          "dispatch: the other thread waits while this one runs");
    g_fs_base = 0;
    saved = xbox_IrqlEnterInterrupt(DISPATCH_LEVEL);
    preempt_flag_set(1);
    Sleep(5);                           /* past the 0 ms quantum, flag up */
    held = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 161 /* KfLowerIrql */);
    check(held && xbox_GuestCpuHeld() && xbox_GuestCpuOwner() == GetCurrentThreadId(),
          "dispatch: inside the call the CPU stays held, nobody can take it");
    Sleep(5);                           /* the waiter's own polls find it held */
    check(s_dp_ran == 0, "dispatch: the waiter did not run meanwhile");
    xbox_GuestCpuAcquire();
    xbox_GuestCpuStatsGet(&st, 0);
    check(held && xbox_GuestCpuHeld() && st.turns == 0 && st.releases == 0,
          "dispatch: the call kept the CPU, no release and no hand-off");
    xbox_IrqlLeaveInterrupt(saved);
    preempt_flag_set(0);
    held = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 161);
    xbox_GuestCpuAcquire();
    xbox_GuestCpuStatsGet(&st, 0);
    check(held && wait_for(&s_dp_ran, 1, 5000) && st.turns >= 1,
          "dispatch: below DISPATCH the same call past the quantum hands over");
    join(t);
    CloseHandle(s_dp_go);
    xbox_GuestCpuPart();
    set_env("RECOMP_GUEST_QUANTUM", NULL);
    set_lock("0");
}

/* ── Suspended by another guest thread, and by itself ───────────── */

static volatile LONG s_su_ran, s_su_next, s_su_back;
static volatile LONG s_su_tid;

static DWORD WINAPI suspended_thread(LPVOID unused)
{
    (void)unused;
    InterlockedExchange(&s_su_tid, (LONG)GetCurrentThreadId());
    xbox_GuestCpuJoin();
    InterlockedExchange(&s_su_ran, 1);
    if (xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 231)) {
        xbox_GuestCpuSuspendThread(GetCurrentThreadId());
        xbox_GuestCpuAcquire();
    }
    InterlockedExchange(&s_su_back, 1);
    xbox_GuestCpuPart();
    return 0;
}

static DWORD WINAPI behind_thread(LPVOID unused)
{
    (void)unused;
    xbox_GuestCpuJoin();
    InterlockedExchange(&s_su_next, 1);
    xbox_GuestCpuPart();
    return 0;
}

static void suspended(void)
{
    HANDLE a, b;
    DWORD tid;
    int queued;

    set_lock("1");
    xbox_GuestCpuJoin();
    a = CreateThread(NULL, 0, suspended_thread, NULL, 0, NULL);
    queued = wait_waiting(1, 5000);
    b = CreateThread(NULL, 0, behind_thread, NULL, 0, NULL);
    queued &= wait_waiting(2, 5000);
    tid = (DWORD)s_su_tid;
    check(queued && xbox_GuestCpuSuspendThread(tid) == 0
          && xbox_GuestCpuSuspendThread(tid) == 1,
          "suspend: the oldest waiter, twice; the previous counts");
    xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 159);
    check(wait_for(&s_su_next, 1, 5000),
          "suspend: the waiter behind it gets the CPU");
    Sleep(20);
    check(s_su_ran == 0 && xbox_GuestCpuResumeThread(tid) == 2,
          "suspend: it ran nothing");
    Sleep(20);
    check(s_su_ran == 0 && xbox_GuestCpuResumeThread(tid) == 1
          && wait_for(&s_su_ran, 1, 5000),
          "suspend: it runs after as many resumes, not before");
    Sleep(20);
    check(s_su_back == 0, "suspend: a thread that suspends itself stops there");
    while (xbox_GuestCpuResumeThread(tid) == 0)
        Sleep(1);
    check(wait_for(&s_su_back, 1, 5000), "suspend: and goes on when resumed");
    xbox_GuestCpuAcquire();
    xbox_GuestCpuPart();
    join(a);
    join(b);
    set_lock("0");
}

/* ── Thread priorities ─────────────────────────────────────────── */

static volatile LONG s_pr_order, s_pr_low, s_pr_high;

static DWORD WINAPI prio_thread(LPVOID p)
{
    volatile LONG *slot = p;
    xbox_GuestCpuSetPriority(GetCurrentThreadId(), slot == &s_pr_high ? 2 : -2);
    xbox_GuestCpuJoin();
    InterlockedExchange(slot, InterlockedIncrement(&s_pr_order));
    xbox_GuestCpuPart();
    return 0;
}

/* A lock made of priorities, as a middleware builds it: the thread notes its
 * own priority in a shared cell, raises itself to the top, and counts itself
 * in; the last one out puts the noted priority back. Nothing but the
 * scheduler keeps the others out. */
static volatile LONG s_pl_depth, s_pl_saved, s_pl_inside, s_pl_both, s_pl_mixed;
static volatile LONG s_pl_stop, s_pl_rounds[5];

static void pl_call(uint32_t ordinal)
{
    if (xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, ordinal)) {
        SwitchToThread();
        xbox_GuestCpuAcquire();
    }
}

static void pl_set(LONG *mine, LONG prio)
{
    int let_go = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 143);
    SwitchToThread();
    xbox_GuestCpuSetPriority(GetCurrentThreadId(), prio);
    *mine = prio;
    SwitchToThread();
    if (let_go)
        xbox_GuestCpuAcquire();
}

static DWORD WINAPI prio_locker(LPVOID p)
{
    static const LONG prio[5] = { 1, 1, 0, -1, -2 };
    int i, rounds, me = (int)(LONG_PTR)p;
    LONG base = prio[me], mine = base;

    xbox_GuestCpuSetPriority(GetCurrentThreadId(), base);
    xbox_GuestCpuJoin();
    for (rounds = 0; !s_pl_stop && rounds < 100000; rounds++) {
        if (!s_pl_depth) {
            LONG was = mine;
            pl_call(246);
            pl_set(&mine, 15);
            pl_call(250);
            s_pl_saved = was;
        }
        s_pl_depth++;
        if (InterlockedIncrement(&s_pl_inside) != 1)
            InterlockedIncrement(&s_pl_both);
        for (i = 0; i < 3; i++) {
            pl_call(161);
            if (g_xbox_guest_cpu_preempt)
                xbox_GuestCpuPreempt(0x1000);
        }
        InterlockedDecrement(&s_pl_inside);
        if (!--s_pl_depth)
            pl_set(&mine, s_pl_saved);
        if (mine != base)
            InterlockedIncrement(&s_pl_mixed);
        xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 99);
        SwitchToThread();
        xbox_GuestCpuAcquire();
    }
    s_pl_rounds[me] = rounds;
    xbox_GuestCpuPart();
    return 0;
}

static void priority_lock(void)
{
    HANDLE h[5];
    int i, idle = 0;

    set_env("RECOMP_GUEST_PRIORITY", "1");
    set_lock("1");
    for (i = 0; i < 5; i++)
        h[i] = CreateThread(NULL, 0, prio_locker, (LPVOID)(LONG_PTR)i, 0, NULL);
    Sleep(2000);
    s_pl_stop = 1;
    for (i = 0; i < 5; i++)
        join(h[i]);
    for (i = 0; i < 5; i++)
        idle += !s_pl_rounds[i];
    printf("  (priority lock: %ld times two inside, %ld times a changed priority;"
           " rounds %ld %ld %ld %ld %ld)\n", (long)s_pl_both, (long)s_pl_mixed,
           (long)s_pl_rounds[0], (long)s_pl_rounds[1], (long)s_pl_rounds[2],
           (long)s_pl_rounds[3], (long)s_pl_rounds[4]);
    check(!s_pl_both && !s_pl_mixed && !idle,
          "priority: a lock made of priorities keeps the others out");
    set_env("RECOMP_GUEST_PRIORITY", NULL);
    set_lock("0");
}

static void priorities(void)
{
    HANDLE lo, hi;
    int queued;

    set_env("RECOMP_GUEST_PRIORITY", "1");
    set_env("RECOMP_GUEST_QUANTUM", "0");
    set_lock("1");
    xbox_GuestCpuJoin();
    xbox_GuestCpuSetPriority(GetCurrentThreadId(), 1);
    yield_cpu();                        /* takes it again at the new priority */
    lo = CreateThread(NULL, 0, prio_thread, (LPVOID)&s_pr_low, 0, NULL);
    queued = wait_waiting(1, 5000);
    preempt_flag_set(1);
    xbox_GuestCpuPreempt(0x1000);
    {
        /* The end of a lock made of priorities, many times over: the thread
         * lowers itself inside the call that keeps the CPU for it. */
        ULONGLONG t0 = GetTickCount64();
        int i;
        for (i = 0; i < 200; i++) {
            xbox_GuestCpuSetPriority(GetCurrentThreadId(), 15);
            if (xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 161))
                xbox_GuestCpuAcquire();
            xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 143);
            xbox_GuestCpuSetPriority(GetCurrentThreadId(), 1);
            xbox_GuestCpuAcquire();
        }
        check(GetTickCount64() - t0 < 200,
              "priority: a thread that lowers itself is not kept out by itself");
    }
    if (xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 161))
        xbox_GuestCpuAcquire();
    check(queued && s_pr_low == 0,
          "priority: past the quantum a lower thread gets nothing");
    xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 219);
    SwitchToThread();
    xbox_GuestCpuAcquire();
    check(s_pr_low == 0, "priority: nor in a kernel call that returns at once");
    {
        /* The bridge calls SwitchToThread in the middle of the yield. */
        int i;
        for (i = 0; i < 20; i++) {
            int let_go = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 238);
            Sleep(1);
            if (let_go)
                xbox_GuestCpuAcquire();
        }
        check(s_pr_low == 0, "priority: nor at a yield of a higher thread");
    }
    hi = CreateThread(NULL, 0, prio_thread, (LPVOID)&s_pr_high, 0, NULL);
    queued = wait_waiting(2, 5000);
    check(queued && wait_for((volatile LONG *)&g_xbox_guest_cpu_preempt, 1, 5000),
          "priority: a higher thread asks at once");
    xbox_GuestCpuPreempt(0x1000);
    check(s_pr_high == 1 && s_pr_low == 0,
          "priority: it runs at the back edge, before the older lower one");
    xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 159);
    check(wait_for(&s_pr_low, 2, 5000), "priority: the lower one runs at a wait");
    xbox_GuestCpuAcquire();
    xbox_GuestCpuPart();
    join(lo);
    join(hi);
    set_env("RECOMP_GUEST_PRIORITY", NULL);
    set_env("RECOMP_GUEST_QUANTUM", NULL);
    set_lock("0");
}

/* ── A resumed or raised thread runs at once, with priorities ─────── */

static volatile LONG s_boost_flag, s_boost_end;

static void set_priority(DWORD tid, LONG prio)
{
    int let_go = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 143);
    xbox_GuestCpuSetPriority(tid, prio);
    if (let_go)
        xbox_GuestCpuAcquire();
}

static void resume(DWORD tid)
{
    int let_go = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 224);
    xbox_GuestCpuResumeThread(tid);
    if (let_go)
        xbox_GuestCpuAcquire();
}

/* A middleware's server: takes back the priority it was given for one round
 * and sleeps until it is resumed. */
static DWORD WINAPI boost_server(LPVOID p)
{
    DWORD self = GetCurrentThreadId();

    (void)p;
    xbox_GuestCpuSetPriority(self, -1);
    xbox_GuestCpuJoin();
    while (!s_boost_end) {
        int let_go;
        if (s_boost_flag) {
            s_boost_flag = 0;
            set_priority(self, -1);
        }
        let_go = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 231);
        xbox_GuestCpuSuspendThread(self);
        if (let_go)
            xbox_GuestCpuAcquire();
    }
    xbox_GuestCpuPart();
    return 0;
}

/* The caller raises the server and resumes it until it has answered. On the
 * console the resume of a higher thread runs it before it returns, so the
 * loop never raises a server that has already lowered itself again. When the
 * resumed thread only got going some time later, the second raise came after
 * the answer: the server stayed at the highest priority with nobody left to
 * lower it, and everything below it stood still. */
static void resume_runs_now(void)
{
    enum { ROUNDS = 5000 };
    HANDLE t;
    DWORD tid;
    int i, k, left_high = 0, again = 0;

    set_env("RECOMP_GUEST_PRIORITY", "1");
    set_env("RECOMP_GUEST_QUANTUM", "4");
    set_lock("1");
    s_boost_flag = s_boost_end = 0;
    t = CreateThread(NULL, 0, boost_server, NULL, 0, &tid);
    Sleep(20);
    xbox_GuestCpuJoin();
    for (i = 0; i < ROUNDS; i++) {
        LONG prio = 0;
        s_boost_flag = 1;
        for (k = 0; k < 100000; k++) {
            set_priority(tid, 15);
            resume(tid);
            if (!s_boost_flag)
                break;
            if (g_xbox_guest_cpu_preempt)
                xbox_GuestCpuPreempt(0x1000);
        }
        again += k > 1;
        xbox_GuestCpuPriority(tid, &prio);
        left_high += prio != -1;
        set_priority(tid, -1);
    }
    printf("  (resume: %d of %d rounds left the server raised, %d took over two resumes)\n",
           left_high, ROUNDS, again);
    check(left_high == 0, "resume: a higher thread runs before the resume returns");
    s_boost_end = 1;
    for (i = 0; i < 1000 && WaitForSingleObject(t, 0) != WAIT_OBJECT_0; i++) {
        resume(tid);
        xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 159);
        Sleep(1);
        xbox_GuestCpuAcquire();
    }
    check(i < 1000, "resume: and ends when told to");
    xbox_GuestCpuPart();
    join(t);
    set_env("RECOMP_GUEST_PRIORITY", NULL);
    set_env("RECOMP_GUEST_QUANTUM", NULL);
    set_lock("0");
}

/* ── The same on a busy host ───────────────────────────────────── */

static volatile LONG s_lt_ran, s_lt_low, s_lt_stop;
static HANDLE s_lt_thread;

/* The thread's guest priority as the title sets it: the kernel call's own
 * routine, which sets the host thread's too. */
static void title_priority(HANDLE t, LONG prio)
{
    int let_go = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 246);
    if (let_go)
        xbox_GuestCpuAcquire();
    let_go = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 143);
    xbox_KeSetBasePriorityThread(t, prio);
    if (let_go)
        xbox_GuestCpuAcquire();
    let_go = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 250);
    if (let_go)
        xbox_GuestCpuAcquire();
}

static void suspend_self(void)
{
    int let_go = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 231);
    xbox_GuestCpuSuspendThread(GetCurrentThreadId());
    if (let_go)
        xbox_GuestCpuAcquire();
}

static DWORD WINAPI late_thread(LPVOID unused)
{
    (void)unused;
    xbox_GuestCpuSetPriority(GetCurrentThreadId(), 15);
    xbox_GuestCpuJoin();
    suspend_self();
    InterlockedExchange(&s_lt_ran, 1);
    xbox_GuestCpuPart();
    return 0;
}

/* The host gets round to the resumed thread only now. */
static DWORD WINAPI late_waker(LPVOID unused)
{
    (void)unused;
    Sleep(150);
    ResumeThread(s_lt_thread);
    return 0;
}

static DWORD WINAPI late_low(LPVOID unused)
{
    (void)unused;
    xbox_GuestCpuSetPriority(GetCurrentThreadId(), -1);
    xbox_GuestCpuJoin();
    InterlockedExchange(&s_lt_low, 1);
    xbox_GuestCpuPart();
    return 0;
}

/* In a kernel call with nothing to wait for, the CPU taken from it by a higher
 * thread meanwhile: ready, on the console, not away. */
static volatile LONG s_aw_in, s_aw_ran;
static volatile LONG s_aw_ms, s_aw_asked;

static DWORD WINAPI away_thread(LPVOID unused)
{
    int let_go;

    (void)unused;
    xbox_GuestCpuSetPriority(GetCurrentThreadId(), -1);
    xbox_GuestCpuJoin();
    if (s_aw_asked) {                   /* hands over at the call: it is asked to */
        InterlockedExchange(&s_aw_in, 1);
        wait_for((volatile LONG *)&g_xbox_guest_cpu_preempt, 1, 5000);
    }
    let_go = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 145);
    InterlockedExchange(&s_aw_in, 1);
    Sleep((DWORD)s_aw_ms);              /* off its core inside the call */
    if (let_go)
        xbox_GuestCpuAcquire();
    InterlockedExchange(&s_aw_ran, 1);
    xbox_GuestCpuPart();
    return 0;
}

static void raise_away(void)
{
    int i;

    set_env("RECOMP_GUEST_PRIORITY", "1");
    set_lock("1");
    for (i = 0; i < 3; i++) {
        HANDLE t;
        DWORD tid;
        uint64_t t0;
        double ms;
        int in;

        s_aw_in = s_aw_ran = 0;
        s_aw_asked = i == 1;
        s_aw_ms = i == 2 ? 600 : 40;
        xbox_GuestCpuJoin();
        t = CreateThread(NULL, 0, away_thread, NULL, 0, &tid);
        xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 159);
        in = wait_for(&s_aw_in, 1, 5000);
        xbox_GuestCpuAcquire();
        t0 = xbox_HostNowNs();
        set_priority(tid, 15);
        ms = (xbox_HostNowNs() - t0) / 1e6;
        if (i < 2)
            check(in && s_aw_ran == 1, i ? "busy host: also one that handed the CPU over there"
                  : "busy host: a raise waits for a thread inside a kernel call"
                    " that does not wait");
        else
            check(in && ms < 400, "busy host: but not for one whose call blocks after all");
        xbox_GuestCpuPart();
        join(t);
    }
    set_env("RECOMP_GUEST_PRIORITY", NULL);
    set_lock("0");
}

/* What a busy host does, made to happen: a thread kept off its core. */
static void late_host(void)
{
    static const uint32_t around[2] = { 246, 250 };
    HANDLE low, waker, self = GetCurrentThread();
    DWORD tid;
    LONG prio;
    int i, queued, host_low;

    set_env("RECOMP_GUEST_PRIORITY", "1");
    set_lock("1");
    s_lt_ran = s_lt_low = 0;
    s_lt_thread = CreateThread(NULL, 0, late_thread, NULL, 0, &tid);
    Sleep(50);                          /* it has suspended itself */
    xbox_GuestCpuJoin();
    low = CreateThread(NULL, 0, late_low, NULL, 0, NULL);
    queued = wait_waiting(1, 5000);
    SuspendThread(s_lt_thread);         /* the host, not the title */
    waker = CreateThread(NULL, 0, late_waker, NULL, 0, NULL);
    resume(tid);
    check(queued && s_lt_ran == 1 && s_lt_low == 0,
          "busy host: a resume waits for a higher thread the host wakes late");
    join(waker);
    for (i = 0; i < 2; i++) {
        int let_go = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, around[i]);
        Sleep(150);
        if (let_go)
            xbox_GuestCpuAcquire();
        check(s_lt_low == 0, i ? "busy host: nor one in ObfDereferenceObject"
              : "busy host: a caller kept off its core in ObReferenceObjectByHandle"
                " lets no lower thread in");
    }
    xbox_KeSetBasePriorityThread(self, -2);
    prio = xbox_KeQueryBasePriorityThread(self);
    host_low = GetThreadPriority(self);
    xbox_KeSetBasePriorityThread(self, 0);
    check(prio == -2 && host_low == THREAD_PRIORITY_NORMAL,
          "busy host: a low guest priority is the queue's, not the host thread's");
    xbox_GuestCpuPart();
    join(low);
    join(s_lt_thread);
    set_env("RECOMP_GUEST_PRIORITY", NULL);
    set_lock("0");
    xbox_KeSetBasePriorityThread(self, -2);
    prio = xbox_KeQueryBasePriorityThread(self);
    host_low = GetThreadPriority(self);
    xbox_KeSetBasePriorityThread(self, 0);
    check(prio == -2 && host_low < THREAD_PRIORITY_NORMAL,
          "busy host: without RECOMP_GUEST_PRIORITY it is the host thread's");
}

/* A middleware's decoder: it runs at the bottom, and a caller that needs it
 * now raises it, sets a flag and resumes it until the flag is taken back.
 * Raised with no flag set it would decode for as long as there is work, with
 * nobody able to lower it: the title stands still. Counted here instead. */
static volatile LONG s_ld_flag, s_ld_end, s_ld_stuck, s_ld_answers;
static uint64_t s_ld_until;

static DWORD WINAPI load_burner(LPVOID prio)
{
    volatile uint32_t x = 1;
    SetThreadPriority(GetCurrentThread(), (int)(LONG_PTR)prio);
    while (!s_lt_stop && xbox_HostNowNs() < s_ld_until) {
        int i;
        for (i = 0; i < 100000; i++)
            x = x * 1664525u + 1013904223u;
    }
    return 0;
}

static DWORD WINAPI load_server(LPVOID unused)
{
    HANDLE self = GetCurrentThread();

    (void)unused;
    title_priority(self, -1);
    xbox_GuestCpuJoin();
    while (!s_ld_end) {
        LONG prio = 0;
        int let_go, i;
        if (s_ld_flag) {
            s_ld_flag = 0;
            s_ld_answers++;
            title_priority(self, -1);
        }
        xbox_GuestCpuPriority(GetCurrentThreadId(), &prio);
        if (prio == 15 && !s_ld_flag) {
            s_ld_stuck++;
            title_priority(self, -1);   /* the title would not get here */
        }
        /* Its work at the bottom: the caller finds it anywhere in here. */
        for (i = 0; i < 200 && !s_ld_flag && !s_ld_end; i++) {
            let_go = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 145);  /* KeSetEvent */
            if (let_go)
                xbox_GuestCpuAcquire();
            if (g_xbox_guest_cpu_preempt)
                xbox_GuestCpuPreempt(0x2000);
        }
        if (i == 200 || s_ld_flag == 0)
            suspend_self();
    }
    xbox_GuestCpuPart();
    return 0;
}

/* burners threads at the host priority given, over the cores of mask. */
static void loaded(const char *what, int burners, int host_prio, DWORD_PTR mask)
{
    HANDLE t, b[128];
    DWORD tid;
    DWORD_PTR proc = 0, sys = 0;
    uint64_t t0 = xbox_HostNowNs(), worst = 0;
    int i, k, rounds = 0, again = 0;

    set_env("RECOMP_GUEST_PRIORITY", "1");
    set_lock("1");
    s_ld_flag = s_ld_end = s_ld_stuck = s_ld_answers = s_lt_stop = 0;
    s_ld_until = t0 + 12000000000ull;   /* whatever becomes of the test */
    GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys);
    if (!mask)
        mask = proc;
    SetThreadAffinityMask(GetCurrentThread(), mask);
    t = CreateThread(NULL, 0, load_server, NULL, CREATE_SUSPENDED, &tid);
    SetThreadAffinityMask(t, mask);
    ResumeThread(t);
    Sleep(20);
    for (i = 0; i < burners; i++) {
        b[i] = CreateThread(NULL, 0, load_burner, (LPVOID)(LONG_PTR)host_prio,
                            CREATE_SUSPENDED, NULL);
        SetThreadAffinityMask(b[i], mask);
        ResumeThread(b[i]);
    }
    xbox_GuestCpuJoin();
    while (xbox_HostNowNs() - t0 < 5000000000ull) {
        uint64_t r0 = xbox_HostNowNs();
        s_ld_flag = 1;
        for (k = 0; k < 100000; k++) {
            title_priority(t, 15);
            resume(tid);
            if (!s_ld_flag)
                break;
            if (g_xbox_guest_cpu_preempt)
                xbox_GuestCpuPreempt(0x1000);
        }
        title_priority(t, -1);
        rounds++;
        again += k > 0;
        r0 = xbox_HostNowNs() - r0;
        if (r0 > worst)
            worst = r0;
        /* The rest of the frame: the server works meanwhile. */
        resume(tid);
        xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 159);
        Sleep(rounds % 8 == 0);
        xbox_GuestCpuAcquire();
    }
    s_lt_stop = 1;
    s_ld_end = 1;
    for (i = 0; i < 5000 && WaitForSingleObject(t, 0) != WAIT_OBJECT_0; i++) {
        resume(tid);
        xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 159);
        Sleep(1);
        xbox_GuestCpuAcquire();
    }
    xbox_GuestCpuPart();
    for (i = 0; i < burners; i++)
        join(b[i]);
    join(t);
    SetThreadAffinityMask(GetCurrentThread(), proc);
    printf("  (%s: %ld of %d rounds left the server raised with nothing to answer,"
           " %d took over one resume, longest round %.1f ms)\n", what,
           (long)s_ld_stuck, rounds, again, worst / 1e6);
    /* A host thread below normal gets nothing beside these until the host's
     * starvation boost, after about 4 s: the round took 5 to 6. */
    check(s_ld_stuck == 0 && rounds > 0
          && (host_prio > THREAD_PRIORITY_NORMAL || worst < 4000000000ull), what);
    set_env("RECOMP_GUEST_PRIORITY", NULL);
    set_lock("0");
}

static void busy_host(void)
{
    DWORD_PTR proc = 0, sys = 0, one;
    const char *all;
    int cores = 0;

    GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys);
    one = proc & (DWORD_PTR)(-(intptr_t)proc);
    for (sys = proc; sys; sys &= sys - 1)
        cores++;
    loaded("busy host: the server at work, quiet", 0, 0, 0);
    if (one) {
        /* One core stands for all of them, so a run disturbs nobody. */
        loaded("busy core: threads of normal priority", 8,
               THREAD_PRIORITY_NORMAL, one);
        loaded("busy core: threads of the highest priority", 4,
               THREAD_PRIORITY_TIME_CRITICAL, one);
    }
    all = getenv("GUEST_CPU_TEST_ALL_CORES");
    if (all && *all == '1')
        loaded("every core busy", cores * 4 > 128 ? 128 : cores * 4,
               THREAD_PRIORITY_HIGHEST, 0);
}

/* ── A raise and the one-CPU gate, with priorities ──────────────── */

/* The thunk around one of the calls that take the gate or give it back. */
static void gate_raise(void)
{
    int let_go = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 129);
    xbox_KeRaiseIrqlToDpcLevel();
    if (let_go)
        xbox_GuestCpuAcquire();
}

static void gate_lower(void)
{
    int let_go = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 161);
    xbox_KfLowerIrql(0);
    if (let_go)
        xbox_GuestCpuAcquire();
}

static HANDLE s_ga_go;
static volatile LONG s_ga_woke, s_ga_done, s_ga_low;

/* Waits in the kernel, then raises: the thread a vblank wakes. */
static DWORD WINAPI gate_woken(LPVOID p)
{
    (void)p;
    g_fs_base = 0;
    xbox_GuestCpuSetPriority(GetCurrentThreadId(), 1);
    xbox_GuestCpuJoin();
    xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 159);
    WaitForSingleObject(s_ga_go, 10000);
    xbox_GuestCpuAcquire();
    InterlockedExchange(&s_ga_woke, 1);
    gate_raise();
    gate_lower();
    InterlockedExchange(&s_ga_done, 1);
    xbox_GuestCpuPart();
    return 0;
}

static DWORD WINAPI gate_low(LPVOID p)
{
    (void)p;
    xbox_GuestCpuSetPriority(GetCurrentThreadId(), -1);
    xbox_GuestCpuJoin();
    InterlockedExchange(&s_ga_low, 1);
    xbox_GuestCpuPart();
    return 0;
}

/* A host thread's DPC: it holds the gate and needs no guest CPU. */
static DWORD WINAPI gate_host(LPVOID p)
{
    (void)p;
    xbox_DispatchGateEnter();
    SetEvent(s_ga_go);
    Sleep(10);
    xbox_DispatchGateLeave();
    return 0;
}

static void gate_start(HANDLE *t)
{
    s_ga_woke = s_ga_done = s_ga_low = 0;
    s_ga_go = CreateEventA(NULL, TRUE, FALSE, NULL);
    *t = CreateThread(NULL, 0, gate_woken, NULL, 0, NULL);
    Sleep(20);                          /* in its wait, the CPU let go of */
    xbox_GuestCpuJoin();
}

static void gate_priority(void)
{
    HANDLE t, h;
    uint64_t t0;
    double ms;
    int let_go, woke;

    set_env("RECOMP_GUEST_PRIORITY", "1");
    set_env("RECOMP_GUEST_QUANTUM", "1000");
    set_lock("1");
    g_fs_base = 0;

    /* A thread raises; a higher one wakes while it is in that call and
     * raises too. On the console the raise switches nobody. When the raise
     * let the CPU go, the higher thread took it, kept it reserved for itself
     * at its own raise and waited there for the gate, whose holder waited
     * for the CPU: both stood still until the reservation ran out, 100 ms. */
    gate_start(&t);
    let_go = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 129);
    xbox_KeRaiseIrqlToDpcLevel();
    SetEvent(s_ga_go);
    Sleep(20);
    t0 = xbox_HostNowNs();
    if (let_go)
        xbox_GuestCpuAcquire();
    ms = (xbox_HostNowNs() - t0) / 1e6;
    woke = s_ga_woke;
    gate_lower();
    printf("  (gate: back from the raise after %.1f ms)\n", ms);
    check(ms < 20, "gate: a thread that raised is not kept from the CPU");
    check(!woke, "gate: nor does a higher one run while it is at DISPATCH");
    xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 159);
    check(wait_for(&s_ga_done, 1, 5000), "gate: the higher one has its turn after");
    xbox_GuestCpuAcquire();
    xbox_GuestCpuPart();
    join(t);
    CloseHandle(s_ga_go);

    /* The gate's holder lets the CPU go in a call that may block, and the
     * higher thread runs into the gate: it has to let go in turn. */
    gate_start(&t);
    gate_raise();
    let_go = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 219);
    SetEvent(s_ga_go);
    woke = wait_for(&s_ga_woke, 1, 5000);
    Sleep(20);
    t0 = xbox_HostNowNs();
    if (let_go)
        xbox_GuestCpuAcquire();
    ms = (xbox_HostNowNs() - t0) / 1e6;
    gate_lower();
    printf("  (gate: back from the blocking call after %.1f ms)\n", ms);
    check(woke && ms < 20, "gate: a thread waiting for the gate lets its holder run");
    xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 159);
    check(wait_for(&s_ga_done, 1, 5000), "gate: and gets the gate after it");
    xbox_GuestCpuAcquire();
    xbox_GuestCpuPart();
    join(t);
    CloseHandle(s_ga_go);

    /* A host thread's DPC holds the gate: it comes back by itself, and no
     * lower thread runs meanwhile. */
    s_ga_low = 0;
    s_ga_go = CreateEventA(NULL, TRUE, FALSE, NULL);
    xbox_GuestCpuJoin();
    t = CreateThread(NULL, 0, gate_low, NULL, 0, NULL);
    let_go = wait_waiting(1, 5000);
    h = CreateThread(NULL, 0, gate_host, NULL, 0, NULL);
    WaitForSingleObject(s_ga_go, 5000);
    gate_raise();
    check(let_go && !s_ga_low && xbox_GuestCpuHeld(),
          "gate: held by a DPC, no lower thread runs in the raise");
    gate_lower();
    xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 159);
    check(wait_for(&s_ga_low, 1, 5000), "gate: the lower one runs at a wait");
    xbox_GuestCpuAcquire();
    xbox_GuestCpuPart();
    join(t);
    join(h);
    CloseHandle(s_ga_go);
    set_env("RECOMP_GUEST_PRIORITY", NULL);
    set_env("RECOMP_GUEST_QUANTUM", NULL);
    set_lock("0");
}

int main(void)
{
    HANDLE wd;
    XboxGuestCpuStats st;

#ifdef _WIN32
    /* The waits here are 1-2 ms; at the default 15.6 ms tick a turn
     * outlives its quantum and a late DPC looks late. */
    timeBeginPeriod(1);
#endif

    wd = CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
    CloseHandle(wd);

    /* Read once, at the first raise. */
#ifdef _WIN32
    _putenv_s("RECOMP_DISPATCH_GATE", "1");
#else
    setenv("RECOMP_DISPATCH_GATE", "1", 1);
#endif

    printf("guest_cpu\n");
    switched_off();
    exclusion();
    fifo();
    kernel_call();
    short_call();
    back_edge();
    wake();
    dispatch_call();
    callback();
    ready_thread();
    spin_edge();
    suspended();
    priorities();
    priority_lock();
    resume_runs_now();
    late_host();
    raise_away();
    busy_host();
    gate_priority();

    /* The dispatch case reset the counters last, so only it and the
     * callback case are in here. */
    xbox_GuestCpuStatsGet(&st, 0);
    check(st.turns > 0 && st.waits > 0 && st.releases > 0,
          "stats: turns, releases and waits were counted since the reset");
    xbox_GuestCpuReport();
    xbox_GuestCpuStatsGet(&st, 1);
    xbox_GuestCpuStatsGet(&st, 0);
    check(st.turns == 0 && st.releases == 0 && st.max_turn_us == 0,
          "stats: a reset clears them");

    if (failures) {
        printf("guest_cpu: %d failure(s)\n", failures);
        return 1;
    }
    printf("guest_cpu: ok\n");
    return 0;
}
