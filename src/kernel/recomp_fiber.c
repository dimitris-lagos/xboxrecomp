/*
 * recomp_fiber.c - Guest stack switches on host fibers
 *
 * Why this exists:
 *   A fiber switch on the console is a stack switch. XAPI's SwitchToFiber
 *   pushes the callee-saved registers, stores esp in the fiber it leaves,
 *   loads esp from the fiber it enters, pops and returns -- into whatever code
 *   the new stack was suspended in. Recompiled code cannot follow that. A
 *   lifted function is a C function whose return address lives on the host
 *   stack, so the lifted `ret` goes back to the C caller that made the switch,
 *   now on the other fiber's guest stack. The first switch to a new fiber
 *   never reaches its start routine, and a title that runs its loading or
 *   saving on a fiber waits for that work forever.
 *
 *   So the host stack switches with the guest's: every guest stack that is
 *   switched to runs on a host fiber of its own. A title's hand-written
 *   replacement for its switch routine does everything the original does
 *   except the esp load, and calls recomp_fiber_switch() there instead. That
 *   suspends the calling context (its host stack and its guest registers)
 *   under the guest esp it stopped at, and resumes the context suspended at
 *   the esp being loaded. A stack nothing has run on yet, one a fiber
 *   constructor only laid out, gets a new host fiber, which runs the caller's
 *   first_run routine on it: whatever the original's tail would have done
 *   there, typically popping the laid-out frame and returning into it.
 *
 *   Contexts are found by guest esp because that is all the guest keeps: a
 *   fiber object holds the esp it was left at, and nothing else names it to
 *   the switch.
 *
 *   A context resumes only on the host thread it last ran on. The console
 *   lets any thread switch to a fiber, but the compiler keeps the address of
 *   a thread-local (every guest register is one) in a register across a
 *   call, so code that resumes on another host thread goes on using the old
 *   thread's registers. MSVC's /GT turns that caching off, at a cost to every
 *   access; without it such a switch is refused and reported, which leaves
 *   the guest where it was instead of corrupting two threads.
 *
 *   Saved per context: the integer registers and the frame bridges (g_ebp,
 *   g_seh_ebp). They are RECOMP_TLS, so they belong to the host thread, and
 *   every host fiber on that thread shares them. The x87 and SSE state is
 *   left alone, as the console's switch leaves it.
 */

#include "kernel.h"
#include "xbox_memory_layout.h"
#include "recomp_profile.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <ucontext.h>
#endif

typedef void (*recomp_func_t)(void);

extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
extern RECOMP_TLS uint32_t g_ebp, g_seh_ebp;

#define FIBER_LOG_PREFIX "  [FIBER] "

/* A host fiber's stack where the host does not pick one (POSIX). Lifted
 * code is deep but not unusual; this matches a default thread stack. */
#define FIBER_POSIX_STACK   (8u * 1024 * 1024)

enum { R_EAX, R_ECX, R_EDX, R_EBX, R_ESP, R_EBP, R_ESI, R_EDI, R_SEH_EBP, R_COUNT };

typedef struct recomp_fiber {
    struct recomp_fiber *next;      /* in s_suspended while suspended */
    uint32_t      esp;              /* guest esp it was suspended at */
    uint32_t      regs[R_COUNT];
    recomp_func_t first_run;        /* until it has started */
    int           is_thread;        /* a thread's own context, not one made here */
    void         *prof;             /* its timing-profile shadow stack (recomp_profile.c) */
    int           frames;           /* host call stack at suspension, for */
    uint64_t      frame[XBOX_SNAPSHOT_FRAMES];  /* state snapshots only */
#ifdef _WIN32
    DWORD         owner;            /* host thread it last ran on */
    LPVOID        host;
#else
    pthread_t     owner;
    ucontext_t    host;
    void         *stack;
#endif
} recomp_fiber;

/* Suspended contexts. A title has a handful of fibers, so a list will do. */
static recomp_fiber *s_suspended;

#ifdef _WIN32
static SRWLOCK s_lock = SRWLOCK_INIT;
#define LOCK()   AcquireSRWLockExclusive(&s_lock)
#define UNLOCK() ReleaseSRWLockExclusive(&s_lock)
#else
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
#define LOCK()   pthread_mutex_lock(&s_lock)
#define UNLOCK() pthread_mutex_unlock(&s_lock)
#endif

/* The context running on this host thread, and the one this thread has just
 * switched away from. The second is made resumable by whoever runs next on
 * the thread, not by the context itself: until the host switch is done, its
 * host stack is still in use, and another thread resuming it then would run
 * one stack twice. */
static RECOMP_TLS recomp_fiber *t_running;
static RECOMP_TLS recomp_fiber *t_outgoing;

static void own(recomp_fiber *f)
{
#ifdef _WIN32
    f->owner = GetCurrentThreadId();
#else
    f->owner = pthread_self();
#endif
}

static int owned_here(const recomp_fiber *f)
{
#ifdef _WIN32
    return f->owner == GetCurrentThreadId();
#else
    return pthread_equal(f->owner, pthread_self());
#endif
}

static void regs_save(uint32_t *r)
{
    r[R_EAX] = g_eax; r[R_ECX] = g_ecx; r[R_EDX] = g_edx; r[R_EBX] = g_ebx;
    r[R_ESP] = g_esp; r[R_EBP] = g_ebp; r[R_ESI] = g_esi; r[R_EDI] = g_edi;
    r[R_SEH_EBP] = g_seh_ebp;
}

static void regs_load(const uint32_t *r)
{
    g_eax = r[R_EAX]; g_ecx = r[R_ECX]; g_edx = r[R_EDX]; g_ebx = r[R_EBX];
    g_esp = r[R_ESP]; g_ebp = r[R_EBP]; g_esi = r[R_ESI]; g_edi = r[R_EDI];
    g_seh_ebp = r[R_SEH_EBP];
}

/* First thing on a host fiber after every switch: the context that left is
 * off its host stack now, so it can be resumed. */
static void settle(recomp_fiber *self)
{
    recomp_fiber *out = t_outgoing;

    t_outgoing = NULL;
    t_running = self;
    own(self);
    if (out) {
        LOCK();
        out->next = s_suspended;
        s_suspended = out;
        UNLOCK();
    }
}

static void host_free(recomp_fiber *f)
{
    RECOMP_PROFILE_FIBER_FREE(f->prof);
#ifdef _WIN32
    if (f->host)
        DeleteFiber(f->host);
#else
    free(f->stack);
#endif
    free(f);
}

/* A new context's first run. The guest stack it starts on was laid out for a
 * return into it, which first_run performs; if first_run itself returns, the
 * stack had nothing below that return and there is nowhere to go. */
static void fiber_start(recomp_fiber *self)
{
    recomp_func_t run = self->first_run;

    self->first_run = NULL;
    settle(self);
    regs_load(self->regs);
    RECOMP_PROFILE_FIBER_ENTER(NULL);   /* a new context: a new shadow stack */
    run();
    fprintf(stderr, FIBER_LOG_PREFIX "a fiber's first run returned from the bottom of its "
                    "guest stack (esp 0x%08X); ending its thread\n", g_esp);
    fflush(stderr);
#ifdef _WIN32
    ExitThread(0);
#else
    pthread_exit(NULL);
#endif
}

#ifdef _WIN32
static void CALLBACK fiber_main(void *param)
{
    fiber_start((recomp_fiber *)param);
}
#else
/* makecontext passes only ints; the new context runs on this thread straight
 * away, so a thread-local is the hand-over. */
static RECOMP_TLS recomp_fiber *t_starting;

static void fiber_main(void)
{
    fiber_start(t_starting);
}
#endif

/* The calling thread's own context, made on its first switch. */
static recomp_fiber *running(void)
{
    recomp_fiber *f = t_running;

    if (f)
        return f;
    f = (recomp_fiber *)calloc(1, sizeof *f);
    if (!f)
        return NULL;
    f->is_thread = 1;
    own(f);
#ifdef _WIN32
    f->host = ConvertThreadToFiber(NULL);
    if (!f->host && GetLastError() == ERROR_ALREADY_FIBER)
        f->host = GetCurrentFiber();
    if (!f->host) {
        free(f);
        return NULL;
    }
#endif
    /* POSIX: the ucontext is filled in by the swapcontext that suspends it. */
    t_running = f;
    return f;
}

static recomp_fiber *fiber_new(uint32_t esp, recomp_func_t first_run)
{
    recomp_fiber *f = (recomp_fiber *)calloc(1, sizeof *f);

    if (!f)
        return NULL;
    f->esp = esp;
    f->first_run = first_run;
    /* The new stack's code pops what it needs; the rest carries over from
     * the switching context, as the registers do on the console. */
    regs_save(f->regs);
    f->regs[R_ESP] = esp;
#ifdef _WIN32
    f->host = CreateFiberEx(0, 0, 0, fiber_main, f);
    if (!f->host) {
        free(f);
        return NULL;
    }
#else
    f->stack = malloc(FIBER_POSIX_STACK);
    if (!f->stack || getcontext(&f->host) != 0) {
        free(f->stack);
        free(f);
        return NULL;
    }
    f->host.uc_stack.ss_sp = f->stack;
    f->host.uc_stack.ss_size = FIBER_POSIX_STACK;
    f->host.uc_link = NULL;
    makecontext(&f->host, fiber_main, 0);
#endif
    return f;
}

/* 1 once the caller runs again: another context switched back to it, or the
 * switch was to itself. 0 when the switch could not be made; the caller is
 * still the running context and should undo what it recorded for the switch
 * (XAPI's current fiber). */
int recomp_fiber_switch(uint32_t resume_esp, recomp_func_t first_run)
{
    recomp_fiber *self, *to, **pp;

    if (resume_esp == g_esp)
        return 1;                   /* a switch to itself moves nothing */

    self = running();
    if (!self) {
        fprintf(stderr, FIBER_LOG_PREFIX "this thread cannot host fibers; the switch to "
                        "esp 0x%08X is not made\n", resume_esp);
        fflush(stderr);
        return 0;
    }

    LOCK();
    for (pp = &s_suspended; *pp && (*pp)->esp != resume_esp; pp = &(*pp)->next)
        ;
    to = *pp;
    if (to && !owned_here(to)) {
        UNLOCK();
        fprintf(stderr, FIBER_LOG_PREFIX "the context at esp 0x%08X last ran on another host "
                        "thread and cannot resume on this one (thread-local addresses are "
                        "cached across calls; see recomp_fiber.c); the switch is not made\n",
                resume_esp);
        fflush(stderr);
        return 0;
    }
    if (to)
        *pp = to->next;             /* it runs again */
    UNLOCK();

    if (!to) {
        if (!first_run) {
            fprintf(stderr, FIBER_LOG_PREFIX "nothing is suspended at esp 0x%08X and there is "
                            "no first run for it; the switch is not made\n", resume_esp);
            fflush(stderr);
            return 0;
        }
        to = fiber_new(resume_esp, first_run);
        if (!to) {
            fprintf(stderr, FIBER_LOG_PREFIX "no host fiber for the guest stack at esp 0x%08X; "
                            "the switch is not made\n", resume_esp);
            fflush(stderr);
            return 0;
        }
        fprintf(stderr, FIBER_LOG_PREFIX "guest stack at esp 0x%08X starts on a host fiber\n",
                resume_esp);
    }

    regs_save(self->regs);
    self->esp = g_esp;
    self->frames = 0;
#ifdef _WIN32
    /* Where this context stops, for a snapshot taken while it is suspended:
     * its host stack is not a thread's, so nothing else can walk it then. */
    if (xbox_SnapshotOn()) {
        void *pc[XBOX_SNAPSHOT_FRAMES];
        int i, n = (int)CaptureStackBackTrace(0, XBOX_SNAPSHOT_FRAMES, pc, NULL);
        for (i = 0; i < n; i++)
            self->frame[i] = (uint64_t)(uintptr_t)pc[i];
        self->frames = n;
    }
#endif
    /* The calls open on this context stay with it while it is suspended, so
     * the profile pairs their returns with them when it resumes. */
    RECOMP_PROFILE_FIBER_LEAVE(self->prof);
    t_outgoing = self;
#ifdef _WIN32
    SwitchToFiber(to->host);
#else
    if (to->first_run)
        t_starting = to;
    swapcontext(&self->host, &to->host);
#endif
    /* Resumed: another context switched back to this one. */
    settle(self);
    regs_load(self->regs);
    RECOMP_PROFILE_FIBER_ENTER(self->prof);
    return 1;
}

void recomp_fiber_release(uint32_t stack_lo, uint32_t stack_hi)
{
    recomp_fiber *gone = NULL, **pp, *f;
    int n = 0;

    LOCK();
    pp = &s_suspended;
    while ((f = *pp) != NULL) {
        if (!f->is_thread && f->esp >= stack_lo && f->esp < stack_hi) {
            *pp = f->next;
            f->next = gone;
            gone = f;
        } else {
            pp = &f->next;
        }
    }
    UNLOCK();

    while ((f = gone) != NULL) {
        gone = f->next;
        host_free(f);
        n++;
    }
    if (n)
        fprintf(stderr, FIBER_LOG_PREFIX "released %d host fiber(s) of the guest stack "
                        "0x%08X-0x%08X\n", n, stack_lo, stack_hi);
}

int recomp_fiber_snapshot(XBOX_FIBER_VIEW *out, int max)
{
    recomp_fiber *f;
    int n = 0, i;

    LOCK();
    for (f = s_suspended; f; f = f->next, n++) {
        if (n >= max)
            continue;
        out[n].esp = f->esp;
        for (i = 0; i < R_COUNT; i++)
            out[n].regs[i] = f->regs[i];
#ifdef _WIN32
        out[n].owner_tid = (unsigned long)f->owner;
#else
        out[n].owner_tid = 0;
#endif
        out[n].is_thread = f->is_thread;
        out[n].frames = f->frames;
        for (i = 0; i < f->frames; i++)
            out[n].frame[i] = f->frame[i];
    }
    UNLOCK();
    return n;
}
