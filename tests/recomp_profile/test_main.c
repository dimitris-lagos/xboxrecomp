/*
 * recomp_profile: the per-function timing profile (src/kernel/recomp_profile.c)
 *
 * A handful of functions written the way the lifter writes them -- guest
 * registers in the g_ globals, the return address pushed on the guest stack
 * and popped by the callee's `ret` -- calling each other through the macros
 * generated code uses: RECOMP_ABI_CALL for direct calls, RECOMP_ICALL and
 * RECOMP_ITAIL through a dispatch of this test's own. Built with
 * RECOMP_PROFILE, so every one of those calls is timed.
 *
 * Checks: calls and caller->callee edges are counted exactly (calls from code
 * that is not profiled have caller 0); a function's inclusive time minus its
 * self time is exactly the inclusive time of its callees; a recursive
 * function's total is its outermost activation, never more; a call left by a
 * longjmp is unwound at the next return below it, and its caller's numbers
 * are right; calls past the depth bound are counted, not timed; a fiber's
 * calls go on a shadow stack of their own, a return seen on the wrong one is
 * discarded, and the time a context spends suspended is not charged to its
 * open calls; a second thread's calls merge into the same totals; the dump
 * is valid and complete, is written through a temporary file, and is also
 * written on a request (the snapshot key's path).
 *
 * Also measures the cost: calls per second through RECOMP_ABI_CALL with the
 * profile, against the same call made plainly.
 */

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RECOMP_GENERATED_CODE 1
#include "recomp_types.h"
#include "recomp_profile.h"
#include "platform/host_time.h"
#include "platform/recomp_snapshot_hook.h"

#ifndef RECOMP_PROFILE
#error "this test needs RECOMP_PROFILE (the CMake option turns it on)"
#endif

#if defined(_MSC_VER)
/* setjmp in C has no destructors to skip; the warning is about C++. */
#pragma warning(disable: 4611)
#endif

static int g_failures;
#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); g_failures++; } } while (0)

/* ---- what generated code expects of its host -------------------------------- */

volatile uint64_t g_icall_count;
void recomp_icall_fail_log(uint32_t va) { fprintf(stderr, "icall fail 0x%08X\n", va); }
void recomp_icall_not_code_log(uint32_t va) { fprintf(stderr, "icall not code 0x%08X\n", va); }

#define VA_LEAF     0x00011000u
#define VA_LEAF2    0x00011010u
#define VA_EMPTY    0x00011020u
#define VA_MID      0x00011100u
#define VA_REC      0x00011200u
#define VA_ICALL    0x00011300u
#define VA_JUMPER   0x00011400u
#define VA_CATCHER  0x00011500u
#define VA_DEEP     0x00011600u
#define VA_FIB_A    0x00011700u
#define VA_FIB_B    0x00011710u
#define VA_FIB_C    0x00011720u

#define GUEST_BASE  0x00100000u
#define GUEST_SIZE  0x00100000u
#define SLOT_VA     (GUEST_BASE + 0x100u)       /* a function pointer in guest data */
#define STACK1_TOP  (GUEST_BASE + 0x80000u)
#define STACK2_TOP  (GUEST_BASE + 0xF0000u)

static void spin(unsigned n)
{
    volatile unsigned i;
    for (i = 0; i < n; i++)
        ;
}

/* ---- lifted-style functions ------------------------------------------------- */

void sub_00011000(void) { spin(200); esp += 4; }
void sub_00011010(void) { spin(100); esp += 4; }
void sub_00011020(void) { esp += 4; }

/* Two direct calls to the leaf. */
void sub_00011100(void)
{
    PUSH32(esp, 0x00011105u);
    RECOMP_ABI_CALL(0x00011000u, sub_00011000);
    spin(100);
    PUSH32(esp, 0x0001110Au);
    RECOMP_ABI_CALL(0x00011000u, sub_00011000);
    esp += 4;
}

/* Calls itself eax times. */
void sub_00011200(void)
{
    if (eax) {
        eax--;
        PUSH32(esp, 0x00011205u);
        RECOMP_ABI_CALL(0x00011200u, sub_00011200);
    }
    spin(50);
    esp += 4;
}

/* An indirect call through a pointer in guest data, then an indirect tail
 * jump (the target's ret pops this function's return address). */
void sub_00011300(void)
{
    PUSH32(esp, 0x00011306u);
    RECOMP_ICALL(MEM32(SLOT_VA));
    RECOMP_ITAIL(VA_LEAF2);
    return;
}

/* The same shape as sub_00011200, for the depth bound. */
void sub_00011600(void)
{
    if (eax) {
        eax--;
        PUSH32(esp, 0x00011605u);
        RECOMP_ABI_CALL(0x00011600u, sub_00011600);
    }
    esp += 4;
}

/* Calls the leaf, then never returns: a longjmp to its caller's setjmp. */
static jmp_buf g_jb;
void sub_00011400(void)
{
    PUSH32(esp, 0x00011405u);
    RECOMP_ABI_CALL(0x00011010u, sub_00011010);
    longjmp(g_jb, 1);
}

/* Called through a pointer: the compiler would otherwise see that the call
 * never returns and drop the return hook the profile is to recover from. */
static recomp_func_t volatile g_jumper = sub_00011400;
void sub_00011500(void)
{
    uint32_t saved = esp;
    if (!setjmp(g_jb)) {
        recomp_func_t fn = g_jumper;
        PUSH32(esp, 0x00011505u);
        RECOMP_ABI_CALL(0x00011400u, fn);
    }
    esp = saved;
    spin(100);
    esp += 4;
}

void sub_00011710(void) { spin(400000); esp += 4; }

/* The test's dispatch: what the generated table would hold. */
recomp_func_t recomp_lookup(uint32_t xbox_va)
{
    switch (xbox_va) {
    case VA_LEAF:  return sub_00011000;
    case VA_LEAF2: return sub_00011010;
    case VA_MID:   return sub_00011100;
    default:       return NULL;
    }
}
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

/* A call from code that is not profiled, as main() is here. */
static void root_call(uint32_t va, recomp_func_t fn)
{
    PUSH32(esp, 0xDEAD0000u);
    RECOMP_ABI_CALL(va, fn);
}

static recomp_profile_func_stats stat_of(uint32_t va)
{
    recomp_profile_func_stats st;
    recomp_profile_func(va, &st);
    return st;
}

/* ---- a second thread -------------------------------------------------------- */

#define THREAD_CALLS 500

#ifdef _WIN32
static DWORD WINAPI worker(LPVOID unused)
#else
static void *worker(void *unused)
#endif
{
    int i;
    (void)unused;
    esp = STACK2_TOP;
    for (i = 0; i < THREAD_CALLS; i++)
        root_call(VA_MID, sub_00011100);
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

static void run_worker(void)
{
#ifdef _WIN32
    HANDLE h = CreateThread(NULL, 0, worker, NULL, 0, NULL);
    CHECK(h != NULL);
    if (h) {
        WaitForSingleObject(h, INFINITE);
        CloseHandle(h);
    }
#else
    pthread_t th;
    CHECK(pthread_create(&th, NULL, worker, NULL) == 0);
    pthread_join(th, NULL);
#endif
}

/* ---- the dump --------------------------------------------------------------- */

#define OUT_DIR "recomp_profile_out"

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    char *buf;
    long n;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = (char *)malloc((size_t)n + 1);
    if (buf) {
        n = (long)fread(buf, 1, (size_t)n, f);
        buf[n] = 0;
    }
    fclose(f);
    return buf;
}

static void check_dump_has(const char *json, uint32_t va)
{
    recomp_profile_func_stats st = stat_of(va);
    char want[96];
    snprintf(want, sizeof want, "{\"va\": \"0x%08X\", \"calls\": %llu, \"completed\": %llu,",
             va, (unsigned long long)st.calls, (unsigned long long)st.completed);
    if (!strstr(json, want)) {
        fprintf(stderr, "dump lacks %s\n", want);
        g_failures++;
    }
}

/* ---- main ----------------------------------------------------------------- */

#define MID_CALLS 1000

int main(void)
{
    static uint8_t mem[GUEST_SIZE];
    recomp_profile_counters c0, c1;
    recomp_profile_func_stats st, leaf, mid;

#ifdef _WIN32
    _putenv_s("RECOMP_PROFILE_OUT", OUT_DIR);
    _putenv_s("RECOMP_PROFILE_EVERY_S", "0");
#else
    setenv("RECOMP_PROFILE_OUT", OUT_DIR, 1);
    setenv("RECOMP_PROFILE_EVERY_S", "0", 1);
#endif
    remove(OUT_DIR "/profile.json");
    g_xbox_mem_offset = (ptrdiff_t)((uintptr_t)mem - GUEST_BASE);
    esp = STACK1_TOP;
    MEM32(SLOT_VA) = VA_LEAF;

    /* Counts and edges, and inclusive time as the sum of self and callees. */
    {
        int i;
        for (i = 0; i < MID_CALLS; i++)
            root_call(VA_MID, sub_00011100);
        mid = stat_of(VA_MID);
        leaf = stat_of(VA_LEAF);
        CHECK(mid.calls == MID_CALLS && mid.completed == MID_CALLS);
        CHECK(leaf.calls == 2 * MID_CALLS && leaf.completed == 2 * MID_CALLS);
        CHECK(recomp_profile_edge(0, VA_MID) == MID_CALLS);
        CHECK(recomp_profile_edge(VA_MID, VA_LEAF) == 2 * MID_CALLS);
        CHECK(recomp_profile_edge(0, VA_LEAF) == 0);
        CHECK(mid.incl_total >= mid.self_total);
        CHECK(mid.incl_total - mid.self_total == leaf.incl_total);   /* nesting */
        CHECK(leaf.incl_total == leaf.self_total);                    /* no callees */
        CHECK(mid.incl_min > 0 && mid.incl_min <= mid.incl_max);
        CHECK(mid.incl_max <= mid.incl_total);
        CHECK(esp == STACK1_TOP);
    }

    /* Indirect calls resolved through the dispatch, and the tail jump. */
    {
        root_call(VA_ICALL, sub_00011300);
        root_call(VA_ICALL, sub_00011300);
        CHECK(stat_of(VA_ICALL).calls == 2);
        CHECK(recomp_profile_edge(VA_ICALL, VA_LEAF) == 2);
        CHECK(recomp_profile_edge(VA_ICALL, VA_LEAF2) == 2);
        CHECK(stat_of(VA_LEAF2).completed == 2);
        CHECK(esp == STACK1_TOP);
    }

    /* Recursion: eleven activations, and the total is the outermost one. */
    {
        uint64_t t0 = xbox_HostNowNs(), wall;
        eax = 10;
        root_call(VA_REC, sub_00011200);
        wall = xbox_HostNowNs() - t0;
        st = stat_of(VA_REC);
        CHECK(st.calls == 11 && st.completed == 11);
        CHECK(st.incl_total == st.incl_max);
        CHECK(st.incl_total >= st.self_total);
        CHECK((double)st.incl_total / recomp_profile_tick_hz() * 1e9 <= (double)wall * 1.05 + 1000.0);
        CHECK(recomp_profile_edge(VA_REC, VA_REC) == 10);
        CHECK(esp == STACK1_TOP);
    }

    /* A call that never returns: the longjmp skips the jumper's return. */
    {
        recomp_profile_get_counters(&c0);
        root_call(VA_CATCHER, sub_00011500);
        recomp_profile_get_counters(&c1);
        CHECK(c1.unwound - c0.unwound == 1);
        CHECK(c1.mismatched == c0.mismatched);
        st = stat_of(VA_JUMPER);
        CHECK(st.calls == 1 && st.completed == 0);
        st = stat_of(VA_CATCHER);
        CHECK(st.calls == 1 && st.completed == 1);
        CHECK(recomp_profile_edge(VA_CATCHER, VA_JUMPER) == 1);
        /* The stack is back in sync: the next calls pair up as before. */
        root_call(VA_MID, sub_00011100);
        CHECK(stat_of(VA_MID).completed == MID_CALLS + 1);
        recomp_profile_get_counters(&c0);
        CHECK(c0.unwound == c1.unwound && c0.mismatched == c1.mismatched);
        CHECK(esp == STACK1_TOP);
    }

    /* Past the depth bound: counted as too deep, timed up to the bound. */
    {
        recomp_profile_get_counters(&c0);
        eax = 1100;
        root_call(VA_DEEP, sub_00011600);
        recomp_profile_get_counters(&c1);
        st = stat_of(VA_DEEP);
        CHECK(c1.too_deep - c0.too_deep == 1101 - 1024);
        CHECK(st.calls == 1024 && st.completed == 1024);
        CHECK(c1.unwound == c0.unwound && c1.mismatched == c0.mismatched);
        CHECK(esp == STACK1_TOP);
    }

    /* Fibers: a context switch moves to a shadow stack of its own. */
    {
        uint32_t ta, tc;
        void *ctx1, *ctx2;
        recomp_profile_func_stats a, b;

        recomp_profile_get_counters(&c0);
        ta = recomp_profile_enter(VA_FIB_A);        /* context 1 is inside A */
        ctx1 = recomp_profile_fiber_leave();
        CHECK(ctx1 != NULL);
        recomp_profile_fiber_enter(NULL);           /* a new context */
        root_call(VA_FIB_B, sub_00011710);          /* a root there, not A's callee */
        tc = recomp_profile_enter(VA_FIB_C);        /* left open in context 2 */
        ctx2 = recomp_profile_fiber_leave();
        recomp_profile_fiber_enter(ctx1);           /* back to context 1 */
        recomp_profile_leave(tc);                   /* wrong stack: discarded */
        recomp_profile_leave(ta);
        recomp_profile_fiber_free(ctx2);
        recomp_profile_get_counters(&c1);
        a = stat_of(VA_FIB_A);
        b = stat_of(VA_FIB_B);
        CHECK(recomp_profile_edge(0, VA_FIB_B) == 1);
        CHECK(recomp_profile_edge(VA_FIB_A, VA_FIB_B) == 0);
        CHECK(c1.mismatched - c0.mismatched == 1);
        CHECK(a.completed == 1 && b.completed == 1);
        CHECK(stat_of(VA_FIB_C).completed == 0);
        CHECK(a.incl_total < b.incl_total);         /* the suspension is not A's */
        CHECK(a.self_total == a.incl_total);
        CHECK(esp == STACK1_TOP);
    }

    /* A second thread: its own tables, merged into the same totals. */
    {
        uint64_t before = stat_of(VA_MID).calls;
        run_worker();
        CHECK(stat_of(VA_MID).calls == before + THREAD_CALLS);
        CHECK(recomp_profile_edge(VA_MID, VA_LEAF) == 2 * (before + THREAD_CALLS));
    }

    /* The dump. */
    {
        char *json;
        FILE *tmp;

        CHECK(recomp_profile_dump("test"));
        json = read_file(OUT_DIR "/profile.json");
        CHECK(json != NULL);
        tmp = fopen(OUT_DIR "/profile.json.tmp", "rb");
        CHECK(tmp == NULL);
        if (tmp)
            fclose(tmp);
        if (json) {
            CHECK(strstr(json, "\"format\": \"xboxrecomp-profile\"") != NULL);
            CHECK(strstr(json, "\"reason\": \"test\"") != NULL);
            CHECK(strstr(json, "\"tick_hz\": ") != NULL);
            CHECK(strstr(json, "\"threads\": 2,") != NULL);
            CHECK(strstr(json, "\"unwound\": 1,") != NULL);
            CHECK(strstr(json, "\"mismatched\": 1}") != NULL);
            CHECK(strstr(json, "{\"caller\": \"0x00011100\", \"callee\": \"0x00011000\", ") != NULL);
            check_dump_has(json, VA_MID);
            check_dump_has(json, VA_LEAF);
            check_dump_has(json, VA_REC);
            check_dump_has(json, VA_JUMPER);
            free(json);
        }
    }

    /* A request (F12's path) reaches the dump thread, which writes within
     * about 100 ms. */
    {
        char *json = NULL;
        int tries;

        recomp_snapshot_request("key");
        for (tries = 0; tries < 50; tries++) {
            xbox_HostSleepNs(50000000ull);
            free(json);
            json = read_file(OUT_DIR "/profile.json");
            if (json && strstr(json, "\"reason\": \"key\""))
                break;
        }
        CHECK(json && strstr(json, "\"reason\": \"key\""));
        free(json);
    }

    /* Cost: the same call through a pointer the compiler cannot see, with
     * and without the profile around it. */
    {
        recomp_func_t volatile target = sub_00011020;
        const int n = 5000000;
        uint64_t t0, t_prof, t_plain;
        int i;

        t0 = xbox_HostNowNs();
        for (i = 0; i < n; i++) {
            recomp_func_t fn = target;
            PUSH32(esp, 0xDEAD0000u);
            RECOMP_ABI_CALL(VA_EMPTY, fn);
        }
        t_prof = xbox_HostNowNs() - t0;
        t0 = xbox_HostNowNs();
        for (i = 0; i < n; i++) {
            recomp_func_t fn = target;
            PUSH32(esp, 0xDEAD0000u);
            (fn)();
        }
        t_plain = xbox_HostNowNs() - t0;
        CHECK(stat_of(VA_EMPTY).completed == (uint64_t)n);
        printf("OVERHEAD: profiled %.1f M calls/s, plain %.1f M calls/s, %.1f ns per call\n",
               (double)n / ((double)t_prof / 1e9) / 1e6,
               (double)n / ((double)t_plain / 1e9) / 1e6,
               ((double)t_prof - (double)t_plain) / (double)n);
    }

    printf("RESULT: %s (%d failure(s))\n", g_failures ? "FAIL" : "PASS", g_failures);
    return g_failures ? 1 : 0;
}
