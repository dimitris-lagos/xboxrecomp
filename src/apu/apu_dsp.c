/*
 * MCPX APU DSP (GP/EP) - Stub implementation
 *
 * The DSP Global Processor (GP) and Encode Processor (EP) handle effects
 * processing (reverb, chorus, etc.) and final output encoding. The full
 * DSP is ~3000 lines of DSP56300 emulation code.
 *
 * For initial audio, we bypass the DSP entirely:
 * - VP mixbins are passed directly to the EP output
 * - GP effects processing is skipped
 * - The EP just copies mixbin 0/1 (front L/R) to the monitor buffer
 *
 * This gives us basic voice playback without effects. The DSP can be
 * connected later for reverb, EQ, and other processing.
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2019-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "apu_state.h"
#include "apu_gp.h"
#include "apu_fx.h"
#include "fpconv.h"
#include "../kernel/xbox_memory_layout.h"   /* xbox_GetMemoryOffset */
#include "../platform/recomp_settings.h"

#include <stdlib.h>
#include <string.h>

/* ── DSP command doorbell acknowledgement ────────────────────────────────
 *
 * DirectSound does not stop at creating the device. It hands the audio DSP a
 * command block in guest RAM, writes a command word, and spins until the DSP
 * writes zero back. On real hardware the GP runs a DSP56300 program that does
 * that. Here the DSP is a passthrough stub, so the word never changes and the
 * title hangs inside DirectSound initialisation -- which on Wreckless gates the
 * entire engine, not just audio.
 *
 * RECOMP_APU_DSP_ACK=<addr>[,<addr>...] clears those guest dwords once per APU
 * frame, which is what "the command completed" looks like to the title.
 *
 * RECOMP_APU_DSP_ACK=auto, the default when the variable is unset, finds the
 * doorbell from what the title programs; "0" or "off" turns the ack off.
 * The XDK DSOUND GP program takes its commands through the first page of
 * the GP's scratch space: a 2 KB command FIFO, then a header whose dword at
 * +0x810 is the doorbell the host writes and the DSP program clears (the
 * DSOUND submit of every XDK title seen spins on <block>+0x810). The
 * scratch pages are what NV_PAPU_GPSADDR's scatter-gather table maps -- 8
 * bytes an entry, the physical page in the first dword, as xemu's apu.c
 * scratch_rw walks it -- so the doorbell is SGE[0] + 0x810 wherever the
 * contiguous allocator put the block. A fixed address moves with allocation
 * order (reserving physical page 0 moved one title's by a page); this does
 * not. Wreckless fits too: its doorbell 0x014F8810 is the first page of the
 * scratch its GPSADDR table (0x01504000) maps, not the table itself, which
 * is where the earlier note here looked.
 *
 * ponytail: this is a handshake acknowledgement, not a DSP. It says every
 * command succeeded instantly and computes nothing, so anything whose *result*
 * the title reads back will still be wrong. The real fix is DSP56300 emulation
 * in the GP/EP; this exists so audio init stops blocking everything behind it.
 */
#define APU_DSP_ACK_MAX 8
#define GP_DOORBELL_OFFSET 0x810u
static uint32_t s_dsp_ack[APU_DSP_ACK_MAX];
static int s_dsp_ack_count = -1;
static int s_dsp_ack_auto;                /* =auto: derive from GPSADDR */
static uint32_t s_dsp_ack_auto_page;      /* the page last reported */
static volatile int s_gp_in_reset;        /* last GPRST write held the GP */

static void dsp_ack_init(void)
{
    const char *spec = getenv("RECOMP_APU_DSP_ACK");
    char buf[256], *p, *end;

    s_dsp_ack_count = 0;
    if (!spec || !*spec)
        spec = "auto";                    /* default: derive it */
    if (!strcmp(spec, "0") || !strcmp(spec, "off"))
        return;
    if (!strcmp(spec, "auto")) {
        s_dsp_ack_auto = 1;
        fprintf(stderr, "[APU] DSP doorbell ack: auto (GP scratch page 0"
                        " + 0x%X, from GPSADDR)\n", GP_DOORBELL_OFFSET);
        return;
    }
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (p = buf; *p && s_dsp_ack_count < APU_DSP_ACK_MAX; ) {
        unsigned long v = strtoul(p, &end, 0);
        if (end == p)
            break;
        if (v)
            s_dsp_ack[s_dsp_ack_count++] = (uint32_t)v;
        p = (*end == ',') ? end + 1 : end;
    }
    if (s_dsp_ack_count)
        fprintf(stderr, "[APU] DSP doorbell ack: %d address(es), first 0x%08X\n",
                s_dsp_ack_count, s_dsp_ack[0]);
}

/* How the 32 mixbins become two channels while the GP and EP are stubs.
 *
 * MIXDOWN_SPEAKERS (default): fold the bins DirectSound defines as speaker
 * feeds -- 0..5 front L/R, centre, LFE, back L/R, and 6..9 the same speakers
 * for 3D voices (the XTLK bins) -- to stereo, centre and back at -3 dB, LFE
 * left out, as a stereo downmix does. Bin 10 (the I3DL2 reverb's input) and
 * 11..31 (effect sends) feed GP effects, which only put their output back on
 * the speakers; heard dry they add a second copy of the voice.
 *
 * RECOMP_APU_MIXDOWN_ALL=1: the previous wide fold, even bins left and odd
 * bins right, all 32 of them. RECOMP_APU_MIXDOWN_ALL=0: bins 0 and 1 only. */
enum { MIXDOWN_TWO_BINS, MIXDOWN_EVEN_ODD, MIXDOWN_SPEAKERS };

static int mcpx_apu_mixdown_mode(void)
{
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("RECOMP_APU_MIXDOWN_ALL");
        if (!e || !*e)
            mode = MIXDOWN_SPEAKERS;
        else
            mode = atoi(e) ? MIXDOWN_EVEN_ODD : MIXDOWN_TWO_BINS;
    }
    return mode;
}

/* A voice routed only to effect sends is silent in the speaker mixdown,
 * where on hardware a GP effect would have played it. Say so once. */
static void mcpx_apu_note_send_only(float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    static int shown;
    int b, i;

    if (shown)
        return;
    for (b = 0; b < 10; ++b)
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; i += 8)
            if (mixbins[b][i] != 0.0f)
                return;
    for (b = 10; b < NUM_MIXBINS; ++b)
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; i += 8)
            if (mixbins[b][i] != 0.0f) {
                shown = 1;
                fprintf(stderr, "[APU] signal on effect-send bin %d with every"
                                " speaker bin silent: GP effects are not"
                                " emulated, so it is not heard"
                                " (RECOMP_APU_MIXDOWN_ALL=1 folds every bin)\n", b);
                return;
            }
}

/* GPRST (GP region + 0xFFFC): the GP runs only with both reset bits set, as
 * in xemu's gp_write. Nothing else models the GP, so this is kept for the
 * =auto ack alone. Before the first write the GP counts as running: a title
 * that never touches GPRST keeps its ack. */
static uint32_t s_gprst_last;
static int s_gprst_seen;

/* The last GPRST value the title wrote through the trapped register, or -1
 * when none arrived that way (then the window's own word holds it). */
int64_t mcpx_apu_dsp_gprst(void)
{
    return s_gprst_seen ? (int64_t)s_gprst_last : -1;
}

void mcpx_apu_dsp_gprst_write(uint32_t val)
{
    s_gprst_last = val;
    s_gprst_seen = 1;
    const uint32_t run = NV_PAPU_GPRST_GPRST | NV_PAPU_GPRST_GPDSPRST;
    int held = (val & run) != run;

    if (held != s_gp_in_reset && s_dsp_ack_auto)
        fprintf(stderr, "[APU] GPRST 0x%X: GP %s; DSP doorbell ack %s\n",
                val, held ? "held in reset" : "running",
                held ? "paused" : "resumed");
    s_gp_in_reset = held;
}

/* The doorbell for =auto: SGE[0] of the GP scratch table + 0x810, re-read on
 * every poll, so the slot always lies in the page the table names now. NULL
 * while GPSADDR is unset, the table's first entry names no page, or the GP
 * is held in reset: a title that tears DirectSound down frees the scratch,
 * and a dword cleared there after that would land in whatever reuses the
 * page. */
static uint32_t *dsp_ack_auto_slot(MCPXAPUState *d)
{
    uint32_t sge = qatomic_read(&d->regs[NV_PAPU_GPSADDR]), page;

    if (!sge || s_gp_in_reset)
        return NULL;
    page = *(const uint32_t *)mcpx_apu_phys(sge);
    if (!page || (page & 0xFFF))
        return NULL;                       /* table not filled in yet */
    if (page != s_dsp_ack_auto_page) {
        s_dsp_ack_auto_page = page;
        fprintf(stderr, "[APU] DSP doorbell: GP scratch SGE table 0x%08X maps"
                        " page 0x%08X (%s); doorbell at physical 0x%08X\n",
                sge, page, mcpx_apu_phys_class(page),
                page + GP_DOORBELL_OFFSET);
    }
    return (uint32_t *)(mcpx_apu_phys(page) + GP_DOORBELL_OFFSET);
}

/* ── The DSP boot ROM's program load ─────────────────────────────────────
 *
 * When a GP or EP leaves reset its boot ROM DMAs the first 0x800 words of
 * the DSP's scratch memory (the pages its xSADDR scatter-gather table maps,
 * where the driver put the program) into P memory, as xemu's dsp_bootstrap
 * does. The DSPs do not run here, but their P memory is still read: the
 * GP and EP windows above the trapped registers are plain memory
 * (xbox_memory_layout.c), and XDK 5849 DirectSound's DirectSoundDoWork
 * compares EP P:6 with the 0xCCCCCC its EP image has there, taking anything
 * else for a hung EP (HandleEPHang: both DSPs and the sequencer reset,
 * XGSCNT to 0, a 10 ms stall). With P never loaded, every DoWork reset the
 * audio, and a title calling it from its own audio thread played mostly
 * silence.
 *
 * The reset registers sit in those untrapped windows, so nothing traps the
 * release: the frame thread reads them once a pass and loads when one went
 * from held to running, whatever P holds by then, because a title that resets
 * a DSP may have put another program in scratch. A reset that starts and ends
 * between two passes is missed, and the earlier program stays.
 *
 * P is also loaded while it is still empty and the scratch holds a program,
 * whether or not the DSP is out of reset: mcpx_apu_gp_released takes a program
 * in P as the sign that the modelled GP owns its doorbell, and a title may
 * have released the GP with a command waiting before the first pass here. */
#define DSP_BOOT_WORDS 0x800u
#define DSP_RUN_BITS   (NV_PAPU_GPRST_GPRST | NV_PAPU_GPRST_GPDSPRST)
#define DSP_BOOT_LINES 8u       /* loads reported per DSP */

typedef struct {
    const char *name;
    uint32_t saddr_reg;         /* the scratch table's register */
    uint32_t window;            /* guest address of the DSP's memories */
    int running;                /* its reset register, as the last pass read it */
    unsigned loads;
} DspBoot;

static DspBoot s_gp_boot = { "GP", NV_PAPU_GPSADDR, 0xFE830000u, 0, 0 };
static DspBoot s_ep_boot = { "EP", NV_PAPU_EPSADDR, 0xFE850000u, 0, 0 };

/* What the last pass read of GPRST: its low four bits, and above them how
 * often the GP left reset. One word, because the modelled GP reads it on its
 * own thread. */
static volatile LONG s_gp_reset_state;

uint32_t mcpx_apu_dsp_gp_reset_state(void)
{
    return (uint32_t)s_gp_reset_state;
}

static int dsp_scratch_word(MCPXAPUState *d, uint32_t sge, uint32_t i,
                            uint32_t *out)
{
    uint32_t off = i * 4u;
    uint32_t page = ldl_le_phys(address_space_memory,
                                sge + (off / TARGET_PAGE_SIZE) * 8u);
    (void)d;
    if (!page || (page & (TARGET_PAGE_SIZE - 1)))
        return 0;
    *out = ldl_le_phys(address_space_memory, page + off % TARGET_PAGE_SIZE);
    return 1;
}

static uint32_t *dsp_boot_window(const DspBoot *b, uint32_t at)
{
    return (uint32_t *)XBOX_HOST_ADDR(b->window + at);
}

static void dsp_boot_load(MCPXAPUState *d, DspBoot *b)
{
    uint32_t *pmem = dsp_boot_window(b, NV_PAPU_GPPMEM);
    uint32_t i, w, first, any, sge = qatomic_read(&d->regs[b->saddr_reg]);

    if (!sge || !dsp_scratch_word(d, sge, 0, &first))
        return;
    any = first;
    for (i = 1; i < DSP_BOOT_WORDS && dsp_scratch_word(d, sge, i, &w); i++) {
        pmem[i] = w & 0xFFFFFFu;
        any |= w;
    }
    /* P:0 last: a modelled GP out of reset starts, on its own thread, as soon
     * as that word is not 0 (mcpx_apu_gp_frame). */
    InterlockedExchange((volatile LONG *)pmem, (LONG)(first & 0xFFFFFFu));
    if (!any || b->loads > DSP_BOOT_LINES)
        return;
    if (b->loads++ == DSP_BOOT_LINES)
        fprintf(stderr, "[APU] %s boot: further loads are not reported\n", b->name);
    else
        fprintf(stderr, "[APU] %s boot: %u words of P memory loaded from scratch"
                        " (SGE table 0x%08X)\n", b->name, i, sge);
}

/* P is empty and the scratch holds a program for it. */
static int dsp_boot_first_program(MCPXAPUState *d, const DspBoot *b)
{
    const uint32_t *pmem = dsp_boot_window(b, NV_PAPU_GPPMEM);
    uint32_t i, w, any = 0, sge = qatomic_read(&d->regs[b->saddr_reg]);

    if (!sge)
        return 0;
    for (i = 0; i < 8; i++)
        if (pmem[i])
            return 0;
    for (i = 0; i < 8; i++) {
        if (!dsp_scratch_word(d, sge, i, &w))
            return 0;                        /* table not filled in yet */
        any |= w;
    }
    return any != 0;
}

/* 1 when the DSP left reset since the last pass. */
static int dsp_boot_left_reset(DspBoot *b, uint32_t rst)
{
    int was = b->running;

    b->running = (rst & DSP_RUN_BITS) == DSP_RUN_BITS;
    return b->running && !was;
}

static void dsp_boot_pass(MCPXAPUState *d)
{
    uint32_t rst;
    int left;

    if (!xbox_MemoryLayoutReady())
        return;
    rst = mcpx_apu_dsp_gprst() >= 0 ? (uint32_t)mcpx_apu_dsp_gprst()
          : *(volatile uint32_t *)dsp_boot_window(&s_gp_boot, NV_PAPU_GPRST);
    left = dsp_boot_left_reset(&s_gp_boot, rst);
    /* The modelled GP loads P itself when it restarts (mcpx_apu_gp_frame): it
     * may still be in the old program on its own thread. */
    if ((left && !mcpx_apu_gp_modelled()) || dsp_boot_first_program(d, &s_gp_boot))
        dsp_boot_load(d, &s_gp_boot);
    /* After the load, so that the GP never starts on this release under it. */
    InterlockedExchange(&s_gp_reset_state,
        (LONG)((((mcpx_apu_dsp_gp_reset_state() >> 4) + (uint32_t)left) << 4) | (rst & 0xFu)));

    rst = *(volatile uint32_t *)dsp_boot_window(&s_ep_boot, NV_PAPU_EPRST);
    if (dsp_boot_left_reset(&s_ep_boot, rst) || dsp_boot_first_program(d, &s_ep_boot))
        dsp_boot_load(d, &s_ep_boot);
}

void mcpx_apu_dsp_gp_boot(MCPXAPUState *d)
{
    dsp_boot_load(d, &s_gp_boot);
}

/* RECOMP_APU_GP_DUMP=<dir> (diagnosis): the GP's scratch words, as its
 * scatter-gather table maps them, written to <dir>/gp_scratch_<n>.bin each
 * time the loader's command block (+0x800) holds a command -- the code and
 * state the command names, as the driver left them. */
static void dsp_gp_dump(MCPXAPUState *d)
{
    static int checked, n;
    static const char *dir;
    uint32_t sge = qatomic_read(&d->regs[NV_PAPU_GPSADDR]), i, w;
    char path[1024];
    FILE *f;

    if (!checked) {
        checked = 1;
        dir = getenv("RECOMP_APU_GP_DUMP");
    }
    if (!dir || !sge || n >= 16)
        return;
    snprintf(path, sizeof path, "%s/gp_scratch_%02d.bin", dir, n++);
    if (!(f = fopen(path, "wb")))
        return;
    for (i = 0; i < 0x10000u && dsp_scratch_word(d, sge, i, &w); i++)
        fwrite(&w, 4, 1, f);
    fclose(f);
    fprintf(stderr, "[APU] GP scratch dumped: %s (%u words)\n", path, i);
}

void mcpx_apu_dsp_ack_poll(MCPXAPUState *d)
{
    int i;

    if (s_dsp_ack_count < 0) {
        dsp_ack_init();
        apu_fx_ack_mode(s_dsp_ack_auto);
    }
    if (!d->ram_ptr)
        return;
    dsp_boot_pass(d);
    if (s_dsp_ack_auto && !mcpx_apu_gp_released()) {
        uint32_t *slot = dsp_ack_auto_slot(d);
        if (slot && *slot) {
            static int shown;
            dsp_gp_dump(d);
            /* RECOMP_APU_HWMIX=fx does the loader's work itself, or gives
             * the GP back to take this command (apu_fx_stage.c). */
            if (apu_fx_doorbell(d, *slot)) {
                if (shown++ < 3)
                    fprintf(stderr, "[APU] DSP doorbell (auto): command 0x%08X"
                                    " acknowledged\n", *slot);
                *slot = 0;
            }
        }
    }
    for (i = 0; i < s_dsp_ack_count; i++) {
        uint32_t *slot = (uint32_t *)(d->ram_ptr + s_dsp_ack[i]);
        if (*slot) {
            static int shown[APU_DSP_ACK_MAX];
            if (shown[i]++ < 3)
                fprintf(stderr, "[APU] DSP doorbell 0x%08X: command 0x%08X"
                                " acknowledged\n", s_dsp_ack[i], *slot);
            *slot = 0;
        }
    }
}

static void effects_reset(void);

void mcpx_apu_dsp_init(MCPXAPUState *d)
{
    /* The doorbell ack's state is file-static, so it outlives an instance:
     * a GP the last instance held in reset would leave this one's ack
     * paused, and the RECOMP_APU_DSP_ACK setting would never be read again.
     * Start from what a fresh process has. */
    s_dsp_ack_count = -1;                  /* re-read on the first poll */
    s_dsp_ack_auto = 0;
    s_dsp_ack_auto_page = 0;
    s_gp_in_reset = 0;
    s_gprst_seen = 0;
    /* A DSP the title releases before the first pass has to count as leaving
     * reset, so one the last instance left running does too, and restarts. */
    s_gp_boot.running = s_ep_boot.running = 0;
    s_gp_boot.loads = s_ep_boot.loads = 0;
    effects_reset();

    /* Allocate minimal DSP state for GP and EP.
     * We need these to exist so reset doesn't crash,
     * but they won't actually run DSP programs. */
    d->gp.dsp = (DSPState *)calloc(1, sizeof(DSPState));
    d->ep.dsp = (DSPState *)calloc(1, sizeof(DSPState));

    if (d->gp.dsp) d->gp.dsp->is_gp = true;
    if (d->ep.dsp) d->ep.dsp->is_gp = false;

    d->gp.realtime = false;
    d->ep.realtime = false;

    fprintf(stderr, "[APU] DSP GP/EP initialized (STUBBED - passthrough mode)\n");
}

/* Called after the frame thread is joined. Only mcpx_apu_reset_locked
 * (currently uncalled) reads this state, and it would run on that thread.
 * Safe to call twice. */
void mcpx_apu_dsp_finalize(MCPXAPUState *d)
{
    free(d->gp.dsp);
    free(d->ep.dsp);
    d->gp.dsp = NULL;
    d->ep.dsp = NULL;
}

void mcpx_apu_update_dsp_preference(MCPXAPUState *d)
{
    /* In the real xemu, this reads settings to decide whether
     * GP/EP should run in realtime or cached mode. We ignore it. */
    (void)d;
}

/* RECOMP_APU_BIN_STATS=<seconds>: every that many seconds of output, the RMS
 * of each mixbin that carried signal, to see where a title routes its voices
 * before the mixdown below folds them into two channels. Off by default. */
static void mcpx_apu_bin_stats(float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    static int period = -1;
    static double energy[NUM_MIXBINS];
    static int frames;
    int b, i;

    if (period < 0) {
        const char *e = getenv("RECOMP_APU_BIN_STATS");
        period = (e && *e) ? atoi(e) * 48000 / NUM_SAMPLES_PER_FRAME : 0;
    }
    if (period <= 0)
        return;
    for (b = 0; b < NUM_MIXBINS; ++b)
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; ++i)
            energy[b] += (double)mixbins[b][i] * mixbins[b][i];
    if (++frames < period)
        return;
    {
        char line[1024];
        int n = 0;
        double count = (double)frames * NUM_SAMPLES_PER_FRAME;
        for (b = 0; b < NUM_MIXBINS; ++b) {
            if (energy[b] > 0.0 && n < (int)sizeof line - 32)
                n += snprintf(line + n, sizeof line - n, " %d:%.4f",
                              b, sqrt(energy[b] / count));
            energy[b] = 0.0;
        }
        line[n] = 0;
        fprintf(stderr, "[APU-BIN] rms by bin:%s\n", n ? line : " (silence)");
        frames = 0;
    }
}

static void dsp_mixdown(MCPXAPUState *d,
                        float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME], int off);

/* Which of the period's eight slices the DSP stage wrote since the period
 * was last handed over (mcpx_apu_dsp_slots_take). A slice nobody wrote goes
 * to the device as digital zero. */
static unsigned s_slots_written;

unsigned mcpx_apu_dsp_slots_take(void)
{
    unsigned m = s_slots_written;
    s_slots_written = 0;
    return m;
}

/* The GP's front pair for the frame at `off`, into the period. */
static void gp_out_write(MCPXAPUState *d, float gp_out[2][NUM_SAMPLES_PER_FRAME], int off)
{
    s_slots_written |= 1u << (off / NUM_SAMPLES_PER_FRAME);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        float l = gp_out[0][i], r = gp_out[1][i];
        l = l > 1.0f ? 1.0f : l < -1.0f ? -1.0f : l;
        r = r > 1.0f ? 1.0f : r < -1.0f ? -1.0f : r;
        d->monitor.frame_buf[off + i][0] = (int16_t)(l * 32767.0f);
        d->monitor.frame_buf[off + i][1] = (int16_t)(r * 32767.0f);
    }
}

/* The frame the GP is working on beside the VP (mcpx_apu_gp_submit): where
 * its output goes, and its bins for the mixdown should the GP not run. */
static struct {
    int pending, off;
    float mix0, mix1;       /* effects_mix's level over the frame */
    float bins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
} s_gp_pend;

/* RECOMP_APU_GP while the title plays (the settings menu). Effects that were
 * on at the start can be turned off and on again; the change fades over
 * FX_FADE frames between the effects' output and the plain mixdown.
 *
 * Off, the GP is parked: its program is run only for what the title asks of
 * it -- a command in the doorbell, a reset -- and one frame in FX_IDLE, so the
 * state the title reads back is never old. Its delay lines go stale
 * meanwhile. Turned on, it runs FX_WARM frames unheard before the fade. */
#define FX_FADE 64          /* 43 ms */
#define FX_WARM 750         /* 0.5 s */
#define FX_IDLE 64
static struct {
    unsigned seen;          /* 0: the setting was not read yet */
    int      env, off, warm, idle;
    uint32_t resets;
    float    mix;           /* 1: the effects' output, 0: the plain mixdown */
} s_fxsw = { 0, 0, 0, 0, 0, 0, 1.0f };

static void effects_reset(void)
{
    memset(&s_fxsw, 0, sizeof s_fxsw);
    s_fxsw.mix = 1.0f;
}

int mcpx_apu_effects_switchable(void)
{
    return apu_fx_stage_on() || mcpx_apu_gp_modelled();
}

/* The level at the frame's start and end. Once per frame. */
static void effects_mix(float *m0, float *m1)
{
    if (s_fxsw.seen != g_recomp_settings_number) {
        const char *e = getenv("RECOMP_APU_GP");
        int env = e && *e == '1', first = s_fxsw.seen == 0;

        s_fxsw.seen = g_recomp_settings_number;
        if (!first && env != s_fxsw.env) {
            s_fxsw.off = !env;
            if (env && s_fxsw.mix <= 0.0f)
                s_fxsw.warm = FX_WARM;
            if (mcpx_apu_effects_switchable())
                fprintf(stderr, "[APU] audio effects %s\n", env ? "on" : "off");
        }
        s_fxsw.env = env;
    }
    *m0 = s_fxsw.mix;
    if (s_fxsw.off) {
        if (s_fxsw.mix > 0.0f)
            s_fxsw.mix -= 1.0f / FX_FADE;       /* a power of two: ends at 0 exactly */
    } else if (s_fxsw.mix < 1.0f) {
        if (s_fxsw.warm > 0)
            s_fxsw.warm--;
        else
            s_fxsw.mix += 1.0f / FX_FADE;
    }
    *m1 = s_fxsw.mix;
}

/* Parked: whether the GP has to run this frame all the same. */
static int gp_wanted(MCPXAPUState *d)
{
    uint32_t resets = mcpx_apu_dsp_gp_reset_state();
    const uint32_t *slot = s_dsp_ack_auto ? dsp_ack_auto_slot(d) : NULL;

    if (mcpx_apu_gp_running() && resets == s_fxsw.resets && slot && !*slot
            && ++s_fxsw.idle < FX_IDLE)
        return 0;
    s_fxsw.resets = resets;
    s_fxsw.idle = 0;
    return 1;
}

/* The frame at `off`: the effects' output, the bins mixed down, or both on
 * the way from one to the other. */
static void effects_write(MCPXAPUState *d, float bins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                          float fx_out[2][NUM_SAMPLES_PER_FRAME], int off, float m0, float m1)
{
    int16_t (*o)[2] = &d->monitor.frame_buf[off];
    int16_t plain[NUM_SAMPLES_PER_FRAME][2];

    if (m0 < 1.0f || m1 < 1.0f)
        dsp_mixdown(d, bins, off);
    if (m0 <= 0.0f && m1 <= 0.0f)
        return;
    memcpy(plain, o, sizeof plain);
    gp_out_write(d, fx_out, off);
    if (m0 >= 1.0f && m1 >= 1.0f)
        return;
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        float m = m0 + (m1 - m0) * (float)(i + 1) / NUM_SAMPLES_PER_FRAME;
        for (int c = 0; c < 2; c++)
            o[i][c] = (int16_t)(plain[i][c] + (float)(o[i][c] - plain[i][c]) * m);
    }
}

void mcpx_apu_dsp_flush(MCPXAPUState *d)
{
    float gp_out[2][NUM_SAMPLES_PER_FRAME];
    if (!s_gp_pend.pending)
        return;
    s_gp_pend.pending = 0;
    if (mcpx_apu_gp_collect(gp_out))
        effects_write(d, s_gp_pend.bins, gp_out, s_gp_pend.off, s_gp_pend.mix0, s_gp_pend.mix1);
    else
        dsp_mixdown(d, s_gp_pend.bins, s_gp_pend.off);
}

void mcpx_apu_dsp_frame(MCPXAPUState *d,
                         float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    mcpx_apu_bin_stats(mixbins);

    int off = (d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;
    float gp_out[2][NUM_SAMPLES_PER_FRAME];

    /* The title's effects image on the GP: its front pair is the output.
     * Threaded, the previous frame is collected first and this one runs
     * while the VP mixes the next; mcpx_apu_monitor_frame flushes the last
     * frame of a period before handing the period to the device. */
    if (d->monitor.point != MCPX_APU_DEBUG_MON_VP) {
        float mix0, mix1;

        effects_mix(&mix0, &mix1);
        /* RECOMP_APU_HWMIX=fx: the image's fold and reverb send, no GP. */
        if (apu_fx_stage_on())
            apu_fx_wet_level(mix1);
        if (apu_fx_frame(d, mixbins, (unsigned)(off / NUM_SAMPLES_PER_FRAME), gp_out)) {
            effects_write(d, mixbins, gp_out, off, mix0, mix1);
            return;
        }
        mcpx_apu_dsp_flush(d);
        if (s_fxsw.off && mix0 <= 0.0f && !gp_wanted(d)) {
            dsp_mixdown(d, mixbins, off);
            return;
        }
        if (mcpx_apu_gp_submit(d, mixbins)) {
            s_gp_pend.pending = 1;
            s_gp_pend.mix0 = mix0;
            s_gp_pend.mix1 = mix1;
            s_gp_pend.off = off;
            memcpy(s_gp_pend.bins, mixbins, sizeof s_gp_pend.bins);
            return;
        }
        if (mcpx_apu_gp_frame(d, mixbins, gp_out)) {
            effects_write(d, mixbins, gp_out, off, mix0, mix1);
            return;
        }
    }
    dsp_mixdown(d, mixbins, off);
}

/* No GP program: the bins folded to the front pair here. */
static void dsp_mixdown(MCPXAPUState *d,
                        float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME], int off)
{
    s_slots_written |= 1u << (off / NUM_SAMPLES_PER_FRAME);
    /* Bypass DSP: take mixbin 0 (front-left) and mixbin 1 (front-right)
     * and write them directly to the monitor frame buffer as the final
     * EP output.
     *
     * The Xbox DirectSound typically routes:
     *   Mixbin 0 = Front Left
     *   Mixbin 1 = Front Right
     *   Mixbin 2 = Center (often unused in stereo)
     *   Mixbin 3 = LFE
     *   Mixbin 4-5 = Rear L/R
     *
     * For stereo output, bins 0 and 1 are what we want.
     */
    int mode = mcpx_apu_mixdown_mode();

    if (d->monitor.point != MCPX_APU_DEBUG_MON_VP) {
        if (mode == MIXDOWN_SPEAKERS)
            mcpx_apu_note_send_only(mixbins);
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            /* Bins 2..31 used to be computed and then dropped on the floor.
             * On hardware the GP and EP mix the submixes down; here they are
             * stubs, so thirty of thirty-two bins were discarded every frame
             * with no counter anywhere to say so.
             *
             * Measured on Jet Set Radio Future, one 200 s gameplay run, with
             * a positive control moving beside it:
             *
             *     [APU-BIN] 2D heard=557466 lost=0
             *               3D heard=0      lost=377768
             *               lost by bin: 6,7,8,9,10
             *
             * 557,466 music voice-frames heard and none lost; 377,768 effect
             * voice-frames produced correctly and thrown away. The title's 3D
             * positional voices -- its sound effects -- are routed to bins 6
             * to 10 by the guest's own V0BIN..V3BIN, and music on 2D voices
             * lands in bins 0 and 1, which is why the music was always
             * audible and no effect ever was. Every instrument upstream of
             * this line read healthy.
             *
             * Gating the HRTF submix override was tried first and did not fix
             * it, so the defect is the width of this mixdown and nothing else.
             *
             * Even bins left, odd bins right, which preserves the stereo
             * pairing the guest set up -- bins 6/7 and 8/9 arrive with matched
             * counts. This is not what a real EP does; it is the cheapest
             * mixdown that stops discarding audio.
             *
             * It also sent the centre bin left only, LFE right only, and
             * the I3DL2 reverb input (bin 10) dry to the left: a title that
             * routes its 3D voices to bins 6/7 plus an equal reverb send
             * came out twice as loud on the left. MIXDOWN_SPEAKERS, the
             * default now, keeps the 3D bins and folds only speaker feeds. */
            float left, right;
            if (mode == MIXDOWN_SPEAKERS) {
                const float m3db = 0.70710678f;
                float c = m3db * mixbins[2][i];
                left  = mixbins[0][i] + mixbins[6][i] + c
                      + m3db * (mixbins[4][i] + mixbins[8][i]);
                right = mixbins[1][i] + mixbins[7][i] + c
                      + m3db * (mixbins[5][i] + mixbins[9][i]);
            } else if (mode == MIXDOWN_EVEN_ODD) {
                left = 0.0f;
                right = 0.0f;
                for (int b = 0; b < NUM_MIXBINS; ++b) {
                    if (b & 1) right += mixbins[b][i];
                    else       left  += mixbins[b][i];
                }
            } else {
                left = mixbins[0][i];
                right = mixbins[1][i];
            }
            /* Clamp to [-1, 1] range */
            if (left > 1.0f) left = 1.0f;
            if (left < -1.0f) left = -1.0f;
            if (right > 1.0f) right = 1.0f;
            if (right < -1.0f) right = -1.0f;

            /* Convert to 16-bit and write (not accumulate) into frame buffer.
             * Each of the 8 sub-frames writes its own 32-sample slice. */
            d->monitor.frame_buf[off + i][0] = (int16_t)(left * 32767.0f);
            d->monitor.frame_buf[off + i][1] = (int16_t)(right * 32767.0f);
        }
    }

    g_dbg.gp.cycles = 0;
    g_dbg.ep.cycles = 0;
}
