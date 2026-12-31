/* When a GP or EP leaves reset, its boot ROM copies 0x800 words from scratch
 * into P memory. The copy used to happen once, while P was empty, so a title
 * that reset a DSP to run another program kept the first one.
 *
 * Runs the real memory layout on the synthetic XBE from tools/conformance:
 * the DSP windows, the scratch pages and their scatter-gather table are where
 * a title has them. mcpx_apu_dsp_ack_poll is the frame thread's pass.
 *
 * A test program is real DSP56300 code: it writes its number to X:$0 and
 * waits, so X:$0 names the program the core last started. */
#include "apu_state.h"
#include "apu_gp.h"
#include "apu_shim.h"
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "apu.h"
#include "platform/recomp_settings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The runtime links against the title's dispatch; nothing here calls it. */
void *recomp_lookup(unsigned long address) { (void)address; abort(); }
void *recomp_lookup_manual(unsigned long address) { (void)address; abort(); }

#define BOOT_WORDS 0x800u
#define DOORBELL   0x204u       /* the scratch word the driver puts a command in */
#define LOADED     0x171u       /* a P word the driver's loader puts code in */
#define HELD       0u
#define RUNNING    (NV_PAPU_GPRST_GPRST | NV_PAPU_GPRST_GPDSPRST)

typedef struct {
    const char *name;
    uint32_t window, table_reg;
    uint32_t table, scratch;            /* guest addresses in the contiguous window */
} Dsp;

static Dsp gp = { "GP", 0xFE830000u, NV_PAPU_GPSADDR, 0, 0 };
static Dsp ep = { "EP", 0xFE850000u, NV_PAPU_EPSADDR, 0, 0 };
static MCPXAPUState *apu;
static int failures;

static volatile uint32_t *guest(uint32_t va)
{
    return (volatile uint32_t *)XBOX_HOST_ADDR(va);
}

static void check(int ok, const Dsp *p, const char *what)
{
    printf("  %s: %-62s %s\n", p->name, what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static uint32_t program_word(uint32_t number, uint32_t i)
{
    if (i == 0) return 0x2C0000u | number << 8;     /* move #number,a1 */
    if (i == 1) return 0x540000u;                   /* move a1,x:$0 */
    if (i < 0x40) return 0x000086u;                 /* wait */
    return number << 16 | i;
}

static void put_words(const Dsp *p, uint32_t number, uint32_t from, uint32_t to)
{
    for (uint32_t i = from; i < to; i++)
        guest(p->scratch)[i] = program_word(number, i);
}

static void put_program(const Dsp *p, uint32_t number)
{
    put_words(p, number, 0, BOOT_WORDS);
}

static int p_holds(const Dsp *p, uint32_t number)
{
    for (uint32_t i = 0; i < BOOT_WORDS; i++)
        if (guest(p->window + NV_PAPU_GPPMEM)[i] != program_word(number, i))
            return 0;
    return 1;
}

static void set_reset(const Dsp *p, uint32_t value)
{
    *guest(p->window + NV_PAPU_GPRST) = value;
}

static void pass(void) { mcpx_apu_dsp_ack_poll(apu); }

static float bins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME], out[2][NUM_SAMPLES_PER_FRAME];

static int gp_frame(void) { return mcpx_apu_gp_frame(apu, bins, out); }

static int gp_frame_on_its_thread(void)
{
    return mcpx_apu_gp_submit(apu, bins) && mcpx_apu_gp_collect(out);
}

static uint32_t gp_started(void) { return *guest(gp.window + NV_PAPU_GPXMEM); }

/* Held in reset, P and scratch empty, the scratch table in place. */
static void fresh(const Dsp *p)
{
    uint32_t i;

    set_reset(p, HELD);
    for (i = 0; i < BOOT_WORDS; i++)
        guest(p->window + NV_PAPU_GPPMEM)[i] = guest(p->scratch)[i] = 0;
    apu->regs[p->table_reg] = p->table - XBOX_CONTIG_BASE;
    pass();
}

static void run_program(const Dsp *p, uint32_t number)
{
    fresh(p);
    put_program(p, number);
    set_reset(p, RUNNING);
    pass();
}

/* ---- neither DSP modelled ------------------------------------------------ */

static void first_program_is_there_before_the_release(const Dsp *p)
{
    fresh(p);
    put_program(p, 1);
    pass();
    check(p_holds(p, 1), p, "the first program is in P before the release");
}

static void release_loads_another_program(const Dsp *p)
{
    run_program(p, 1);

    set_reset(p, HELD);
    put_program(p, 2);
    pass();
    check(p_holds(p, 1), p, "a DSP held in reset keeps what P holds");
    set_reset(p, RUNNING);
    pass();
    check(p_holds(p, 2), p, "the release loads the program scratch holds now");
}

static void running_dsp_is_left_alone(const Dsp *p)
{
    run_program(p, 1);

    put_program(p, 2);
    pass();
    check(p_holds(p, 1), p, "scratch written while it runs is not loaded");
}

static void half_written_program_is_completed(const Dsp *p)
{
    fresh(p);
    put_words(p, 1, 0, 0x100);
    pass();

    put_words(p, 1, 0x100, BOOT_WORDS);
    set_reset(p, RUNNING);
    pass();
    check(p_holds(p, 1), p, "a program seen half written is whole after the release");
}

static void one_reset_bit_is_not_a_release(const Dsp *p)
{
    run_program(p, 1);

    set_reset(p, HELD);
    put_program(p, 2);
    pass();
    set_reset(p, NV_PAPU_GPRST_GPRST);
    pass();
    check(p_holds(p, 1), p, "with the DSP bit still clear nothing is loaded");
    set_reset(p, RUNNING);
    pass();
    check(p_holds(p, 2), p, "the second bit releases it");
}

static void release_without_a_table_leaves_p(const Dsp *p)
{
    run_program(p, 1);

    set_reset(p, HELD);
    apu->regs[p->table_reg] = 0;
    pass();
    set_reset(p, RUNNING);
    pass();
    check(p_holds(p, 1), p, "without a scratch table P stays as it is");
}

static void dsps_are_independent(const Dsp *p, const Dsp *other)
{
    run_program(p, 1);
    run_program(other, 1);

    put_program(p, 2);
    set_reset(other, HELD);
    pass();
    set_reset(other, RUNNING);
    pass();
    check(p_holds(p, 1), p, "the other DSP's release does not load this one");
}

static void trapped_release_loads_too(void)
{
    run_program(&gp, 1);

    mcpx_apu_dsp_gprst_write(HELD);
    put_program(&gp, 2);
    pass();
    check(p_holds(&gp, 1), &gp, "a trapped hold counts before the window word");
    mcpx_apu_dsp_gprst_write(RUNNING);
    pass();
    check(p_holds(&gp, 2), &gp, "a trapped release loads the program");
}

static void new_instance_starts_afresh(void)
{
    mcpx_apu_dsp_gprst_write(HELD);
    mcpx_apu_dsp_init(apu);
    run_program(&gp, 1);
    set_reset(&gp, HELD);
    put_program(&gp, 2);
    pass();
    set_reset(&gp, RUNNING);
    pass();
    check(p_holds(&gp, 2), &gp, "a new instance forgets the last trapped write");

    mcpx_apu_dsp_finalize(apu);
    mcpx_apu_dsp_init(apu);
    put_program(&gp, 3);
    pass();
    check(p_holds(&gp, 3), &gp, "a release before a new instance's first pass counts");
    mcpx_apu_dsp_finalize(apu);
}

/* ---- the GP on its core --------------------------------------------------- */

static void modelled_gp_restarts_in_the_new_program(void)
{
    run_program(&gp, 1);
    check(gp_frame() && gp_started() == 1, &gp, "the core starts the first program");

    set_reset(&gp, HELD);
    put_program(&gp, 2);
    pass();
    check(!gp_frame(), &gp, "held in reset it runs no frame");
    set_reset(&gp, RUNNING);
    pass();
    check(gp_frame() && p_holds(&gp, 2) && gp_started() == 2, &gp,
          "released, the core starts the second program");

    *guest(gp.window + NV_PAPU_GPXMEM) = 0;
    check(gp_frame() && gp_started() == 0, &gp,
          "a reset both threads saw starts it once");
}

static void modelled_gp_does_not_miss_a_reset_between_its_frames(void)
{
    run_program(&gp, 3);
    gp_frame();

    set_reset(&gp, HELD);
    put_program(&gp, 4);
    pass();
    set_reset(&gp, RUNNING);
    pass();
    check(p_holds(&gp, 3), &gp, "the frame thread leaves P to the running core");
    check(gp_frame() && p_holds(&gp, 4) && gp_started() == 4, &gp,
          "a reset over before the core's next frame restarts it");
}

static void modelled_gp_sees_a_hold_before_the_frame_thread(void)
{
    run_program(&gp, 7);
    gp_frame();

    set_reset(&gp, HELD);
    put_program(&gp, 8);
    check(!gp_frame(), &gp, "a hold stops it at its next frame");
    set_reset(&gp, RUNNING);
    pass();
    check(gp_frame() && p_holds(&gp, 8) && gp_started() == 8, &gp,
          "a reset only the core saw restarts it in the new program");
}

static void modelled_gp_starts_once_per_release(void)
{
    run_program(&gp, 5);
    gp_frame();

    *guest(gp.window + NV_PAPU_GPXMEM) = 0;
    put_program(&gp, 6);
    pass();
    check(gp_frame() && p_holds(&gp, 5) && gp_started() == 0, &gp,
          "without a reset the core goes on where it was");
}

/* The program in scratch, a command in the doorbell and the release, all
 * before the frame thread's first pass, with the doorbell stub on. */
static void modelled_gp_gets_its_first_command(void)
{
    int i, frames = 0;

    apu->regs[gp.table_reg] = gp.table - XBOX_CONTIG_BASE;
    put_program(&gp, 1);
    guest(gp.scratch)[DOORBELL] = 3;
    set_reset(&gp, RUNNING);
    pass();
    check(guest(gp.scratch)[DOORBELL] == 3, &gp, "the stub leaves the first command to it");
    check(gp_frame_on_its_thread() && gp_started() == 1, &gp, "its first frame starts the program");

    guest(gp.window + NV_PAPU_GPPMEM)[LOADED] = 0x123456;
    *guest(gp.window + NV_PAPU_GPXMEM) = 0;
    for (i = 0; i < 100; i++) {
        pass();
        frames += gp_frame_on_its_thread();
    }
    check(frames == 100 && gp_started() == 0, &gp, "it is not started again");
    check(guest(gp.window + NV_PAPU_GPPMEM)[LOADED] == 0x123456, &gp,
          "code its loader put into P stays");
}

/* ---- the effects turned off and on while it plays -------------------------- */

/* A frame as the frame thread runs it, a signal on bin 6 only: the plain
 * mixdown hears it on the left, this program's front pair does not. *ran is
 * set when the GP ran the frame. Returns the biggest step between samples. */
static int play_frame(int *first, int *last, int *ran)
{
    volatile uint32_t *mix = guest(gp.window + NV_PAPU_GPMIXBUF);
    static int before;
    int i, step = 0, off = (apu->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;

    for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++) bins[6][i] = 0.5f;
    mix[6 * NUM_SAMPLES_PER_FRAME] = 0x555;
    pass();
    mcpx_apu_dsp_frame(apu, bins);
    mcpx_apu_dsp_flush(apu);
    *ran = mix[6 * NUM_SAMPLES_PER_FRAME] != 0x555;
    for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        int v = apu->monitor.frame_buf[off + i][0];
        if (abs(v - before) > step) step = abs(v - before);
        before = v;
    }
    *first = apu->monitor.frame_buf[off][0];
    *last = before;
    apu->ep_frame_div++;
    return step;
}

static void effects(const char *v)
{
#ifdef _WIN32
    _putenv_s("RECOMP_APU_GP", v);
#else
    setenv("RECOMP_APU_GP", v, 1);
#endif
    recomp_settings_changed();
}

static void effects_follow_the_setting(int threaded)
{
    const int plain = (int)(0.5f * 32767.0f);
    int i, a, b, ran, n, step = 0;

    printf(" the GP %s:\n", threaded ? "on its own thread" : "on the frame thread");
    mcpx_apu_dsp_init(apu);
    run_program(&gp, 1);
    guest(gp.scratch)[DOORBELL] = 0;
    for (i = n = 0; i < 40; i++) play_frame(&a, &b, &ran), n += ran && !a && !b;
    check(n == 40 && mcpx_apu_effects_switchable(), &gp, "on: every frame is the GP's");
    recomp_settings_changed();
    play_frame(&a, &b, &ran);
    check(ran && !b, &gp, "another setting changes nothing");

    effects("0");
    for (i = 0; i < 64; i++) {
        int s = play_frame(&a, &b, &ran);
        if (s > step) step = s;
    }
    check(b == plain && step <= plain / (64 * 32) + 2, &gp, "off: fades to the plain mixdown without a step");
    for (i = n = step = 0; i < 640; i++) {
        int s = play_frame(&a, &b, &ran);
        if (s > step) step = s;
        n += ran;
    }
    check(n >= 9 && n <= 11 && !step, &gp, "  the GP then runs one frame in 64");
    guest(gp.scratch)[DOORBELL] = 3;
    for (i = n = 0; i < 20; i++) play_frame(&a, &b, &ran), n += ran;
    check(n == 20 && guest(gp.scratch)[DOORBELL] == 3, &gp, "  every frame while a command waits for it");
    guest(gp.scratch)[DOORBELL] = 0;
    play_frame(&a, &b, &ran);
    set_reset(&gp, HELD);
    put_program(&gp, 2);
    pass();
    set_reset(&gp, RUNNING);
    play_frame(&a, &b, &ran);
    check(gp_started() == 2 && b == plain, &gp, "  a reset reaches it at once");

    effects("1");
    for (i = n = 0; i < 750; i++) play_frame(&a, &b, &ran), n += ran && b == plain;
    check(n == 750, &gp, "on: it warms up unheard");
    for (i = step = 0; i < 64; i++) {
        int s = play_frame(&a, &b, &ran);
        if (s > step) step = s;
    }
    check(!b && step <= plain / (64 * 32) + 2, &gp, "  then fades in without a step");
    effects("0");
    for (i = 0; i < 20; i++) play_frame(&a, &b, &ran);
    effects("1");
    for (i = step = 0; i < 20; i++) {
        int s = play_frame(&a, &b, &ran);
        if (s > step) step = s;
    }
    check(!b && step <= plain / (64 * 32) + 2, &gp, "changed back in the middle of the fade: it turns round");
    mcpx_apu_dsp_finalize(apu);
}

/* --------------------------------------------------------------------------- */

static unsigned char *load_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    unsigned char *buf;
    long n;

    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    rewind(f);
    buf = malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(buf);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return buf;
}

static int place(Dsp *p)
{
    p->table = xbox_ContiguousAlloc(0x1000, 4096);
    p->scratch = xbox_ContiguousAlloc(BOOT_WORDS * 4u, 4096);
    if (!p->table || !p->scratch)
        return 0;
    for (uint32_t k = 0; k < BOOT_WORDS * 4u / 0x1000u; k++)
        guest(p->table)[k * 2u] = p->scratch - XBOX_CONTIG_BASE + k * 0x1000u;
    return 1;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "stub";
    const char *path = argc > 2 ? argv[2] : "tools/conformance/test.xbe";
    const Dsp *const dsps[] = { &gp, &ep };
    size_t xbe_len = 0;
    unsigned char *xbe = load_file(path, &xbe_len);

    setvbuf(stdout, NULL, _IONBF, 0);
    if (!xbe) {
        printf("cannot read %s -- run: python tools/conformance/mkxbe.py\n", path);
        return 2;
    }
    apu = calloc(1, sizeof *apu);
    if (!apu || !xbox_MemoryLayoutInit(xbe, xbe_len) || !place(&gp) || !place(&ep)) {
        puts("no memory layout");
        return 2;
    }
    g_apu_ram_ptr = (uint8_t *)(uintptr_t)xbox_GetMemoryOffset();
    apu->ram_ptr = g_apu_ram_ptr;

    if (!strcmp(mode, "switch")) {
        effects_follow_the_setting(!getenv("RECOMP_APU_GP_THREAD"));
    } else if (!strcmp(mode, "start")) {
        modelled_gp_gets_its_first_command();
    } else if (!strcmp(mode, "gp")) {
        modelled_gp_restarts_in_the_new_program();
        modelled_gp_does_not_miss_a_reset_between_its_frames();
        modelled_gp_sees_a_hold_before_the_frame_thread();
        modelled_gp_starts_once_per_release();
    } else {
        for (int k = 0; k < 2; k++) {
            first_program_is_there_before_the_release(dsps[k]);
            release_loads_another_program(dsps[k]);
            running_dsp_is_left_alone(dsps[k]);
            half_written_program_is_completed(dsps[k]);
            one_reset_bit_is_not_a_release(dsps[k]);
            release_without_a_table_leaves_p(dsps[k]);
            dsps_are_independent(dsps[k], dsps[1 - k]);
        }
        trapped_release_loads_too();
        new_instance_starts_afresh();
    }

    xbox_MemoryLayoutShutdown();
    free(apu);
    free(xbe);
    printf("apu_dsp_boot: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
