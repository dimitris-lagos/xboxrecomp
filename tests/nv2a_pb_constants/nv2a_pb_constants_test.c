/* SET_TRANSFORM_CONSTANT words through the executor's short path
 * (nv2a_pb_exec_constant_word) and through the general dispatcher
 * (nv2a_pb_exec_method) must land the same constants:
 *
 *   - before the executor's one-time setup the short path declines the word,
 *     so the dispatcher sets up first;
 *   - after it, a constant uploaded either way reads back the same, with
 *     _CONSTANT_LOAD and the auto-increment across rows behaving alike;
 *
 * Then both are timed on a stream of constant words; the times are printed,
 * not checked. Harness as tests/nv2a_ffp_backend, without a back end. */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"

#define MEM_BYTES 0x10000u
static uint8_t s_mem[MEM_BYTES];

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_contig_size = 64u << 20;   /* the runtime's contiguous window (kernel.h) */
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;   /* #189 made the stack placement runtime state */
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
static uint32_t s_fence_va;                           /* the mirrored fence word, if any */
uint32_t xbox_Nv2aFenceWordVa(void) { return s_fence_va; }
int nv2a_pb_dma_walk(void) { return 1; }             /* RECOMP_PB_WALK=dma: 0x0310 is latched */
/* The software-method interrupt (nv2a_swmethod.c, off unless
 * RECOMP_NV2A_SWMETHOD) and the stall snapshot's frame note: not linked here. */
int xbox_Nv2aSwMethodEnabled(void) { return 0; }
int xbox_Nv2aSwMethodRaise(uint32_t subch, uint32_t method, uint32_t param,
                           uint32_t timeout_ms)
{ (void)subch; (void)method; (void)param; (void)timeout_ms; return 0; }
void recomp_snapshot_note_frame(void) {}
unsigned long recomp_snapshot_frames(void) { return 0; }
/* The pipeline's watchdog (host_sampler.c) and the spin rule (host_time.c):
 * not linked here. */
void host_stacks_log(const char *tag, unsigned long focus_tid, int all)
{ (void)tag; (void)focus_tid; (void)all; }
int xbox_HostSpinAllowed(void) { return 1; }
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_Nv2aFrameCounterFlip(void) {}
/* The flip hold (nv2a_flip_hold.c, linked in). No vblank moves here, so the
 * executor never holds a flip; the walk is never inside a pushbuffer CALL. */
int nv2a_pb_scan_in_call(void) { return 0; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
/* The software-method trap (RECOMP_PGRAPH_TRAP): never raised here. */
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }

static volatile uint32_t s_pgraph_400b10;
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset)
{
    return offset == 0x400B10u ? &s_pgraph_400b10 : NULL;
}

#include <time.h>
#include "nv2a_vsh_interp.h"

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern int nv2a_pb_exec_constant_word(uint32_t method, uint32_t param);
extern int nv2a_pb_exec_fast_word(uint32_t method, uint32_t param);
extern uint32_t nv2a_pb_exec_fast_run(uint32_t method, uint32_t step,
                                      const uint32_t *p, uint32_t n);

static int s_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; } } while (0)

static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

static double now_s(void)
{
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void packet(uint32_t method, uint32_t step, const uint32_t *p, uint32_t n, int bulk)
{
    while (n) {
        uint32_t used = bulk ? nv2a_pb_exec_fast_run(method, step, p, n) : 0;
        if (!used) {
            if (!nv2a_pb_exec_fast_word(method, *p))
                nv2a_pb_exec_method(0, method, *p);
            used = 1;
        }
        method += step * used;
        p += used;
        n -= used;
    }
}

static void test_packets(int program, uint32_t slot, uint32_t step)
{
    uint32_t p[32], expected[32][4], gens[2], total[2];
    uint32_t method = program ? 0x0B00 : 0x0B80;
    uint32_t limit = program ? NV2A_VSH_SLOTS : NV2A_VSH_CONSTANTS;
    uint32_t rows = limit - slot < 32 ? limit - slot : 32;
    uint32_t i, mode;
    const uint32_t zero[4] = {0};
    const float fzero[4] = {0};
    for (i = 0; i < 32; i++)
        p[i] = i % 4 == 0 ? 0x7FC00001u : (i % 5 == 0 ? 0 : 0x80000000u + i);
    for (mode = 0; mode < 2; mode++) {
        uint32_t start, begin;
        for (i = 0; i < rows; i++) {
            if (program) nv2a_vsh_set_instruction(slot + i, zero);
            else nv2a_vsh_set_constant(slot + i, fzero);
        }
        nv2a_pb_exec_method(0, program ? 0x1E9C : 0x1EA4, slot);
        start = program ? nv2a_vsh_program_generation() : nv2a_vsh_constant_generation();
        begin = nv2a_vsh_generation();
        packet(method, step, p, 29, mode);
        packet(method, step, p + 29, 3, mode);
        packet(method, 0, p, 1, mode); /* verify the next cursor position */
        gens[mode] = (program ? nv2a_vsh_program_generation() : nv2a_vsh_constant_generation()) - start;
        total[mode] = nv2a_vsh_generation() - begin;
        for (i = 0; i < rows; i++) {
            const void *actual = program ? (const void *)nv2a_vsh_program_memory()[slot + i] :
                                           (const void *)nv2a_vsh_constant(slot + i);
            if (!mode) memcpy(expected[i], actual, sizeof expected[i]);
            else CHECK(memcmp(expected[i], actual, sizeof expected[i]) == 0);
        }
    }
    CHECK(gens[0] == gens[1] && total[0] == total[1]);
    CHECK(gens[0] != 0);
}

static void bench_packets(int program)
{
    uint32_t p[32], i, mode, n = 625000;
    uint32_t method = program ? 0x0B00 : 0x0B80;
    double elapsed[2];
    for (mode = 0; mode < 2; mode++) {
        double start = now_s();
        for (i = 0; i < n; i++) {
            p[0] = i;
            for (uint32_t j = 1; j < 32; j++) p[j] = j + i;
            nv2a_pb_exec_method(0, program ? 0x1E9C : 0x1EA4, 96);
            packet(method, 4, p, 32, mode);
        }
        elapsed[mode] = now_s() - start;
    }
    printf("%s packets: word %.2f ns, run %.2f ns (%.2fx)\n", program ? "program" : "constant",
           elapsed[0] * 1e9 / (n * 32), elapsed[1] * 1e9 / (n * 32), elapsed[0] / elapsed[1]);
}

/* n constant rows from row `at`, values from `base`, one way or the other. */
static void upload(uint32_t at, uint32_t rows, float base, int fast)
{
    uint32_t i;

    nv2a_pb_exec_method(0, 0x1EA4, at);                 /* _CONSTANT_LOAD */
    for (i = 0; i < rows * 4; i++) {
        uint32_t method = 0x0B80u + 4u * (i & 31u);
        uint32_t param = f2u(base + (float)i);
        if (!fast || !nv2a_pb_exec_constant_word(method, param))
            nv2a_pb_exec_method(0, method, param);
    }
}

/* Runtime services nv2a_pb_exec.c reaches (guest memory window, the stall
 * snapshot, the software-method interrupt, host spin policy): not linked
 * here. */
ptrdiff_t g_xbox_mem_offset;     /* set from xbox_GetMemoryOffset in main */

int main(void)
{
    g_xbox_mem_offset = xbox_GetMemoryOffset();
    uint32_t r, k;

    /* Nothing has reached the dispatcher yet: the short path declines. */
    CHECK(nv2a_pb_exec_constant_word(0x0B80, 0) == 0);
    nv2a_pb_exec_method(0, 0x0100, 0);                   /* NOP: the setup runs */

    for (int program = 0; program < 2; program++) {
        test_packets(program, 20, 4);
        test_packets(program, (program ? NV2A_VSH_SLOTS : NV2A_VSH_CONSTANTS) - 2, 0);
        bench_packets(program);
    }

    /* Twelve rows each way -- more than one 32-word method run -- into
     * different places, then the same values compared row by row. */
    upload(100, 12, 1.0f, 1);
    upload(140, 12, 1.0f, 0);
    for (r = 0; r < 12; r++) {
        const float *a = nv2a_vsh_constant(100 + r);
        const float *b = nv2a_vsh_constant(140 + r);
        for (k = 0; k < 4; k++) {
            CHECK(a[k] == b[k]);
            CHECK(a[k] == 1.0f + (float)(r * 4 + k));
        }
    }

    /* Timing: 20 million constant words each way, in 32-word runs from
     * c[96], as D3D uploads its shader constants. */
    {
        const uint32_t n = 20000000u;
        double t0, td, tf;
        uint32_t i;

        t0 = now_s();
        for (i = 0; i < n; i++) {
            if ((i & 127u) == 0)
                nv2a_pb_exec_method(0, 0x1EA4, 96);
            nv2a_pb_exec_method(0, 0x0B80u + 4u * (i & 31u), i);
        }
        td = now_s() - t0;
        t0 = now_s();
        for (i = 0; i < n; i++) {
            uint32_t method = 0x0B80u + 4u * (i & 31u);
            if ((i & 127u) == 0)
                nv2a_pb_exec_method(0, 0x1EA4, 96);
            if (!nv2a_pb_exec_constant_word(method, i))
                nv2a_pb_exec_method(0, method, i);
        }
        tf = now_s() - t0;
        printf("constant words: dispatcher %.2f ns a word, short path %.2f ns a word (%.1fx)\n",
               td * 1e9 / n, tf * 1e9 / n, td / tf);
    }

    if (!s_fail)
        printf("nv2a constant short path: ok\n");
    return s_fail;
}
