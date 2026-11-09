/*
 * recomp_fiber: guest stack switches on host fibers (src/kernel/recomp_fiber.c)
 *
 * A miniature of a title that statically links XAPI's fibers, written the way
 * the lifter writes code: guest registers in the g_ globals, the guest stack
 * in guest memory, and a call as "push the return address, call the C
 * function, which pops it". Its SwitchToFiber is the hand-written kind a
 * title supplies: the original's pushes, stores and pops around
 * recomp_fiber_switch(), which stands where the original loads esp. Its
 * CreateFiber lays out a new stack the way XAPI does, so the first switch to
 * it returns into the fiber startup routine, which calls the start routine
 * with the fiber's data.
 *
 * Before the runtime had the switch, the lifted `ret` of SwitchToFiber went
 * back to its C caller on the other fiber's guest stack: a new fiber's start
 * routine never ran, and its creator carried on with a foreign esp.
 *
 * Checks: a new fiber runs its start routine with its own data; switches go
 * back and forth in order and each one resumes, not restarts; each side's
 * callee-saved registers, esp and SEH head survive the other side's run; a
 * switch to the running fiber does nothing; a switch from another host
 * thread to a fiber that last ran on this one is refused, leaving that
 * thread as it was (the compiler caches thread-local addresses across calls,
 * see recomp_fiber.c), and the fiber still resumes here afterwards; and a
 * context released with its stack is gone, so a fresh frame laid out at the
 * same esp starts instead of the old context resuming.
 */

#include "xbox_memory_layout.h"     /* RECOMP_TLS, g_fs_base */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

/* The runtime's side, as recomp_types.h declares it for generated code. */
int recomp_fiber_switch(uint32_t resume_esp, void (*first_run)(void));
void recomp_fiber_release(uint32_t stack_lo, uint32_t stack_hi);

/* The runtime links against a title's dispatch; this test has none. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
extern RECOMP_TLS uint32_t g_ebp, g_seh_ebp;

/* ---- guest memory --------------------------------------------------------- */

#define GUEST_SIZE      0x300000u
static uint8_t *g_mem;

#define MEM32(va)   (*(volatile uint32_t *)(g_mem + (uint32_t)(va)))

static void push(uint32_t v) { g_esp -= 4; MEM32(g_esp) = v; }
static uint32_t pop(void) { uint32_t v = MEM32(g_esp); g_esp += 4; return v; }

#define TIB1            0x001000u   /* main thread: fs base, fs:[0] = SEH head */
#define TIB2            0x001100u   /* second thread */
#define TD1             0x002000u   /* per-thread XAPI data: +0xC current fiber, */
#define TD2             0x002100u   /*   +0x10 the thread's own fiber object     */
#define BOX_A           0x003000u   /* fiber data: +0 runs, +4 fiber to go back to */
#define BOX_B           0x003100u
#define FIBER_B2        0x003200u   /* a fiber object for the released-stack check */
#define MAIN_TOP        0x100000u
#define THREAD2_TOP     0x180000u
#define FIBER_STACK     0x010000u
#define A_TOP           0x200000u
#define B_TOP           0x280000u

/* Guest addresses of the routines below, for the dispatch. */
#define VA_STARTUP      0x00401000u
#define VA_BODY         0x00402000u
#define VA_RET_STARTUP  0x00401100u     /* return addresses pushed by calls */
#define VA_RET_BODY     0x00402100u
#define VA_RET_TEST     0x00403000u

/* What fs:[4] and the TLS index give XAPI: this thread's data block. */
static RECOMP_TLS uint32_t t_thread_data;

/* ---- results -------------------------------------------------------------- */

static int g_failures;
static char g_events[64];
static int g_event_count;
static int g_starts_a, g_starts_b;
static int g_body_errors;

static void check(int ok, const char *what)
{
    printf("  %-62s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok)
        g_failures++;
}

/* ---- the miniature title ---------------------------------------------------- */

typedef void (*guest_fn)(void);
static guest_fn lookup(uint32_t va);

static void first_run(void);

/* SwitchToFiber(lpFiber), stdcall: the original with recomp_fiber_switch()
 * where it loads esp from the new fiber. A switch that is not made leaves the
 * caller current. */
static void x_switch_to_fiber(void)
{
    uint32_t to = MEM32(g_esp + 4);
    uint32_t td = t_thread_data;
    uint32_t cur = MEM32(td + 0xC);

    push(g_ebp);
    push(g_esi);
    push(g_edi);
    push(g_ebx);
    push(MEM32(g_fs_base));
    MEM32(cur + 0xC) = g_esp;
    MEM32(td + 0xC) = to;
    if (!recomp_fiber_switch(MEM32(to + 0xC), first_run))
        MEM32(td + 0xC) = cur;
    MEM32(g_fs_base) = pop();
    g_ebx = pop();
    g_edi = pop();
    g_esi = pop();
    g_ebp = pop();
    g_esp += 8;                         /* ret 4 */
}

/* The same tail on a stack that has never run: pop the frame CreateFiber laid
 * out and return into it, which is a dispatch of the address it holds. */
static void first_run(void)
{
    uint32_t ret;

    MEM32(g_fs_base) = pop();
    g_ebx = pop();
    g_edi = pop();
    g_esi = pop();
    g_ebp = pop();
    ret = pop();
    g_esp += 4;                         /* ret 4 */
    lookup(ret)();
}

/* CreateFiber's frame, ending just below frame_top: what the startup routine
 * reads (the start routine) and what the switch pops. Returns the esp to keep
 * in the fiber object. */
static uint32_t lay_out(uint32_t frame_top, uint32_t start)
{
    uint32_t sp = frame_top;

    sp -= 4; MEM32(sp) = start;
    sp -= 4; MEM32(sp) = VA_STARTUP;    /* the startup routine's own return slot */
    sp -= 4; MEM32(sp) = 0;
    sp -= 4; MEM32(sp) = VA_STARTUP;    /* what the switch returns into */
    sp -= 4; MEM32(sp) = 0;             /* ebp */
    sp -= 4; MEM32(sp) = 0;             /* esi */
    sp -= 4; MEM32(sp) = 0;             /* edi */
    sp -= 4; MEM32(sp) = 0;             /* ebx */
    sp -= 4; MEM32(sp) = 0xFFFFFFFFu;   /* SEH head: end of chain */
    return sp;
}

/* CreateFiber: the fiber object sits at the top of its stack. */
static uint32_t create_fiber(uint32_t top, uint32_t start, uint32_t data)
{
    uint32_t f = top - 16;

    MEM32(f + 0x0) = data;
    MEM32(f + 0x4) = top;
    MEM32(f + 0x8) = top - FIBER_STACK;
    MEM32(f + 0xC) = lay_out(f, start);
    return f;
}

/* ConvertThreadToFiber: the thread's own fiber object, inside its data. */
static uint32_t convert_thread(void)
{
    uint32_t f = t_thread_data + 0x10;

    MEM32(f) = 0;
    MEM32(t_thread_data + 0xC) = f;
    return f;
}

/* The fiber startup routine: start(GetFiberData()). */
static void x_startup(void)
{
    uint32_t start = MEM32(g_esp + 4);
    uint32_t data = MEM32(MEM32(t_thread_data + 0xC));

    push(data);
    push(VA_RET_STARTUP);
    lookup(start)();
    /* XAPI ends the thread here; no start routine in this test returns. */
    g_body_errors++;
}

/* A fiber's start routine, stdcall(box): count a run, go back, forever. */
static void x_body(void)
{
    uint32_t box = MEM32(g_esp + 4);
    uint32_t mine = 0xB0D10000u | (box & 0xFFFFu);
    char tag = box == BOX_A ? 'A' : box == BOX_B ? 'B' : '?';

    if (tag == 'A')
        g_starts_a++;
    else if (tag == 'B')
        g_starts_b++;
    else
        g_body_errors++;

    push(g_ebx);                        /* a frame of its own, as code has */
    g_ebx = mine;
    for (;;) {
        uint32_t esp_before = g_esp;

        MEM32(box) += 1;
        if (g_event_count < (int)sizeof g_events - 1)
            g_events[g_event_count++] = tag;
        push(MEM32(box + 4));
        push(VA_RET_BODY);
        x_switch_to_fiber();
        /* Resumed by a later switch: its own registers and stack again. */
        if (g_ebx != mine || g_esp != esp_before)
            g_body_errors++;
    }
}

static guest_fn lookup(uint32_t va)
{
    switch (va) {
    case VA_STARTUP: return x_startup;
    case VA_BODY:    return x_body;
    }
    fprintf(stderr, "no guest routine at 0x%08X\n", va);
    exit(2);
}

/* SwitchToFiber(fiber) from test code, as a lifted call makes it. */
static void call_switch(uint32_t fiber)
{
    push(fiber);
    push(VA_RET_TEST);
    x_switch_to_fiber();
}

/* ---- a second host thread ------------------------------------------------------ */

static uint32_t g_fiber_a;
static uint32_t t2_runs_before, t2_runs_after;
static int t2_esp_ok, t2_regs_ok, t2_current_ok;

static void thread2_body(void)
{
    uint32_t self;

    t_thread_data = TD2;
    g_fs_base = TIB2;
    MEM32(TIB2) = 0x5EF20000u;
    g_esp = THREAD2_TOP;
    g_ebx = 0x2B2B2B2Bu;
    g_esi = 0x2C2C2C2Cu;
    g_edi = 0x2D2D2D2Du;
    g_ebp = 0x2E2E2E2Eu;
    self = convert_thread();
    MEM32(BOX_A + 4) = self;            /* fiber A comes back to this thread */
    t2_runs_before = MEM32(BOX_A);
    call_switch(g_fiber_a);
    t2_runs_after = MEM32(BOX_A);
    t2_current_ok = MEM32(TD2 + 0xC) == self;
    t2_esp_ok = g_esp == THREAD2_TOP;
    t2_regs_ok = g_ebx == 0x2B2B2B2Bu && g_esi == 0x2C2C2C2Cu && g_edi == 0x2D2D2D2Du
              && g_ebp == 0x2E2E2E2Eu && MEM32(TIB2) == 0x5EF20000u;
}

#ifdef _WIN32
static DWORD WINAPI thread2_main(LPVOID p) { (void)p; thread2_body(); return 0; }
#else
static void *thread2_main(void *p) { (void)p; thread2_body(); return NULL; }
#endif

static void run_thread2(void)
{
#ifdef _WIN32
    HANDLE h = CreateThread(NULL, 0, thread2_main, NULL, 0, NULL);
    if (!h) { puts("CreateThread failed"); exit(2); }
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
#else
    pthread_t t;
    if (pthread_create(&t, NULL, thread2_main, NULL) != 0) { puts("pthread_create failed"); exit(2); }
    pthread_join(t, NULL);
#endif
}

/* ---- the test --------------------------------------------------------------- */

static int main_regs_ok(void)
{
    return g_ebx == 0x11111111u && g_esi == 0x22222222u && g_edi == 0x33333333u
        && g_ebp == 0x44444444u && MEM32(TIB1) == 0x5EF10000u;
}

int main(void)
{
    uint32_t main_fiber, fiber_b, old_b_esp;

    setvbuf(stdout, NULL, _IONBF, 0);
    g_mem = (uint8_t *)calloc(1, GUEST_SIZE);
    if (!g_mem) { puts("no memory"); return 2; }

    t_thread_data = TD1;
    g_fs_base = TIB1;
    MEM32(TIB1) = 0x5EF10000u;
    g_esp = MAIN_TOP;
    g_ebx = 0x11111111u;
    g_esi = 0x22222222u;
    g_edi = 0x33333333u;
    g_ebp = 0x44444444u;

    main_fiber = convert_thread();
    g_fiber_a = create_fiber(A_TOP, VA_BODY, BOX_A);
    fiber_b = create_fiber(B_TOP, VA_BODY, BOX_B);
    MEM32(BOX_A + 4) = main_fiber;
    MEM32(BOX_B + 4) = main_fiber;

    puts("recomp_fiber:");

    call_switch(g_fiber_a);
    check(g_starts_a == 1 && MEM32(BOX_A) == 1, "a new fiber runs its start routine with its data");
    check(g_esp == MAIN_TOP, "the switch back returns to the caller with its esp");
    check(main_regs_ok(), "  and its ebx, esi, edi, ebp and SEH head");
    check(MEM32(TD1 + 0xC) == main_fiber, "  and it is the current fiber again");

    call_switch(fiber_b);
    call_switch(g_fiber_a);
    check(g_starts_a == 1 && g_starts_b == 1 && MEM32(BOX_A) == 2 && MEM32(BOX_B) == 1,
          "a second switch resumes a fiber; it does not restart it");
    check(g_esp == MAIN_TOP && main_regs_ok(), "the caller's state survives three switches");

    call_switch(main_fiber);
    check(g_esp == MAIN_TOP && main_regs_ok() && MEM32(BOX_A) == 2 && MEM32(BOX_B) == 1,
          "a switch to the running fiber changes nothing");

    run_thread2();
    check(t2_runs_before == 2 && t2_runs_after == 2,
          "another host thread cannot resume a fiber that last ran here");
    check(t2_esp_ok && t2_regs_ok && t2_current_ok,
          "  and that thread carries on as it was, still its own fiber");

    MEM32(BOX_A + 4) = main_fiber;
    call_switch(g_fiber_a);
    check(MEM32(BOX_A) == 3 && g_starts_a == 1, "  and the fiber still resumes on its own thread");
    check(g_esp == MAIN_TOP && main_regs_ok(), "  with this thread's state intact");

    /* Release B's stack, then lay a fresh frame out at the very esp B's old
     * context is suspended at. Resuming the old context would count a run
     * without a start; a fresh start counts both. */
    old_b_esp = MEM32(fiber_b + 0xC);
    recomp_fiber_release(B_TOP - FIBER_STACK, B_TOP);
    MEM32(FIBER_B2 + 0x0) = BOX_B;
    MEM32(FIBER_B2 + 0xC) = lay_out(old_b_esp + 36, VA_BODY);
    check(MEM32(FIBER_B2 + 0xC) == old_b_esp, "a fresh frame laid out at the released esp");
    call_switch(FIBER_B2);
    check(g_starts_b == 2 && MEM32(BOX_B) == 2, "a released context is gone: the same esp starts afresh");
    check(g_esp == MAIN_TOP && main_regs_ok(), "  and the caller's state survives it");

    g_events[g_event_count] = 0;
    check(strcmp(g_events, "ABAAB") == 0, "the fibers ran in the order they were switched to");
    printf("    order %s\n", g_events);
    check(g_body_errors == 0, "every fiber found its own registers and esp on each resume");

    printf("RESULT: %s (%d failure(s))\n", g_failures ? "FAIL" : "PASS", g_failures);
    return g_failures ? 1 : 0;
}
