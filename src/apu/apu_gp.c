/*
 * MCPX APU Global Processor: runs the title's DSP effects image.
 *
 * The GP is a DSP56300 core (dsp56k.c) with 4K words of X, 2K of Y and 4K of
 * P memory. The host sees those memories through the GP window of the APU
 * (NV_PAPU_GPXMEM / GPYMEM / GPPMEM, plain memory in this port), and so does
 * the core: it runs on the window itself, so parameters DirectSound writes
 * there between frames reach the effect code directly.
 *
 * Memory map as the DSP sees it (XDK DSP samples, io.h):
 *   X:$0000-$0BFF   X RAM
 *   X:$0C00-$0FFF   the 1K mix buffer, read/write
 *   X:$1400-$17FF   the same mix buffer, read view (bins of 32 samples)
 *   X:$FFFF80-...   peripherals
 *   Y:$0000-$07FF   Y RAM;  P:$0000-$0FFF  P RAM
 * The mix buffer is the GPMIXBUF window: the VP's bins of the frame are
 * written there before the GP runs, and the effects leave their output in
 * it (bins 0 and 1 are the front pair).
 *
 * Peripherals used by DirectSound's loader and effects:
 *   $FFFFC4  bit 0 written: the frame is done (halt until the next frame)
 *   $FFFFC5  interrupt status: bit 1 start of frame, bit 7 DMA end of block;
 *            writing ones clears those bits. The loader polls it.
 *   $FFFFD4  DMA next block   $FFFFD5  DMA start block
 *   $FFFFD6  DMA control: actions 1 start, 2 stop, 3 freeze, 4 unfreeze;
 *            reads bit 4 running, bit 3 frozen
 *   $FFFFD7  DMA configuration
 *   $FFFFB0-B3 a timer (count reads 0)
 *
 * DMA moves blocks between DSP memory and the GP scratch (system RAM pages
 * mapped by the GPSADDR scatter-gather table) or the output FIFOs. A block
 * descriptor is seven words in DSP memory: next (bit 14 = end of list,
 * bits 13..0 the next descriptor), control, count, DSP address, scratch
 * offset, scratch base, scratch size - 1. Control: bit 1 DSP -> buffer,
 * bit 4 write the offset back, bits 8..5 buffer (0-3 FIFO, $E circular
 * scratch, $F linear scratch), bits 12..10 format (1: 16-bit, 2/6: 24 bits
 * in 32). DMA addresses: X below $1800, Y at $1800 (minus $1800), P at
 * $2800 (minus $2800).
 *
 * The behaviour of these MCPX peripherals is not in the Motorola manual; it
 * follows the loader's own use of them, with xemu's DSP DMA consulted as a
 * behaviour reference (no code taken).
 */

#include "apu_state.h"
#include "apu_gp.h"
#include "apu.h"                           /* apu_env_on */
#include "../platform/host_thread_name.h"
#include "dsp56k.h"
#include "../kernel/xbox_memory_layout.h"   /* xbox_GetMemoryOffset */

#include <stdio.h>
#include <windows.h>
#include <stdlib.h>
#include <string.h>

#define GP_WINDOW       0xFE830000u
#define GP_X_RAM        0x0C00u
#define GP_Y_RAM        0x0800u
#define GP_P_RAM        0x1000u
#define GP_MIXBUF_WORDS 0x0400u

#define PER_HALT    0xFFFFC4u
#define PER_ISTS    0xFFFFC5u
#define PER_DMA_NB  0xFFFFD4u
#define PER_DMA_SB  0xFFFFD5u
#define PER_DMA_CTL 0xFFFFD6u
#define PER_DMA_CFG 0xFFFFD7u

#define ISTS_FRAME  (1u << 1)
#define ISTS_DMAEOB (1u << 7)
#define DMA_RUNNING (1u << 4)
#define DMA_FROZEN  (1u << 3)

typedef struct {
    MCPXAPUState *apu;
    Dsp56k *core;
    uint8_t *window;
    uint32_t *mixbuf;
    uint32_t periph[128];
    uint32_t ists, dma_next, dma_start, dma_status, dma_config;
    int halted, running;
    uint32_t resets_left;       /* mcpx_apu_dsp_gp_reset_state's count at the last start */
    int was_held;               /* a frame found GPRST held since then */
    unsigned starts;
    unsigned frames, dma_blocks, dma_bad;
    uint64_t instructions;      /* 32 bits wrap after ~190 000 frames */
    unsigned fail[6];          /* bad blocks by cause: desc, interleave, dsp, fifo, scratch, link */
    double run_us;             /* host time in the core, total */
    double dma_us;             /* of which in DMA blocks */
    float bin_peak[8], out_peak; /* since the last levels line */
    unsigned bin_clipped, out_full;
    uint32_t limited, overflowed;  /* the core's counts at the last line */
    double ch_energy[6];       /* output channels, since the last levels line */
    double ch_samples;
} GpState;

static GpState s_gp;

/* mcpx_apu_gp_set_compiled; applied when the core is made. */
static Dsp56kCompiled s_compiled;

void mcpx_apu_gp_set_compiled(int (*fn)(struct Dsp56k *d, int max))
{
    const char *e = getenv("RECOMP_APU_GP_AOT");
    s_compiled = (e && *e == '0') ? NULL : fn;
    if (s_gp.core)
        dsp56k_set_compiled(s_gp.core, s_compiled);
}

/* RECOMP_APU_HWMIX=fx keeps the GP off (apu_fx_stage.c stands in for it)
 * until it gives the GP back. */
static volatile int s_gp_bypass;

void mcpx_apu_gp_set_bypass(int on)
{
    s_gp_bypass = on != 0;
}

static int gp_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_APU_GP");
        on = e && *e == '1';
    }
    return on && !s_gp_bypass;
}

/* RECOMP_APU_GP_FOLD: 1 (default) folds the program's six output channels
 * to stereo, 0 keeps its front pair only (the output before 2026-12-09). */
static int gp_fold_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_APU_GP_FOLD");
        on = !(e && *e == '0');
    }
    return on;
}

/* RECOMP_APU_GP_LFE: the LFE channel's gain in the stereo fold (default
 * 0.7071: the subwoofer's part, which a stereo pair has no other way to
 * play; 0 leaves it out as a film downmix does). */
static float gp_lfe_gain(void)
{
    static float g = -1.0f;
    if (g < 0.0f) {
        const char *e = getenv("RECOMP_APU_GP_LFE");
        g = e && *e ? (float)atof(e) : 0.7071f;
        if (g < 0.0f) g = 0.0f;
    }
    return g;
}

/* ---- scratch and FIFO memory ------------------------------------------- */

static int scratch_addr(uint32_t sge_reg, uint32_t max_reg, uint32_t off, uint32_t *phys)
{
    MCPXAPUState *d = s_gp.apu;
    uint32_t sge = d->regs[sge_reg], page_i = off / TARGET_PAGE_SIZE, page;
    /* A table size of 0 (the register never written here) does not limit. */
    if (!sge || (max_reg && d->regs[max_reg] && page_i > d->regs[max_reg]))
        return 0;
    page = ldl_le_phys(address_space_memory, sge + page_i * 8u);
    /* An entry is the address of a 4K chunk, not necessarily page aligned:
     * DirectSound's effects scratch comes from contiguous memory at any
     * alignment. */
    if (!page)
        return 0;
    *phys = page + off % TARGET_PAGE_SIZE;
    return 1;
}

/* Host address of byte `off` of a scratch or FIFO buffer, for a DMA block's
 * run of words. Resolved word by word, each word read its page's table entry
 * and resolved two physical addresses (the entry, then the byte); a block
 * stays on one or two pages, so
 * the entry and the page's host address are kept for the next word. Only
 * within one block, so nothing the title changes between blocks is missed.
 * RECOMP_APU_GP_DMA_PAGE=0 resolves every word as before (A/B). */
typedef struct {
    uint32_t sge_reg, page_i, page;    /* the table entry last read */
    uint32_t phys_pg;                  /* the physical page last resolved */
    uint8_t *host_pg;                  /* its host address, NULL: byte by byte */
    int have_entry, have_pg;
} GpDmaPages;

static int gp_dma_page_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_APU_GP_DMA_PAGE");
        on = !(e && e[0] == '0');
    }
    return on;
}

static int scratch_addr(uint32_t sge_reg, uint32_t max_reg, uint32_t off, uint32_t *phys);

static uint8_t *gp_dma_host(GpDmaPages *c, uint32_t sge_reg, uint32_t max_reg, uint32_t off)
{
    uint32_t page_i = off / TARGET_PAGE_SIZE, phys;
    if (!gp_dma_page_on())
        return scratch_addr(sge_reg, max_reg, off, &phys) ? mcpx_apu_phys(phys) : NULL;
    if (!c->have_entry || c->sge_reg != sge_reg || c->page_i != page_i) {
        if (!scratch_addr(sge_reg, max_reg, page_i * TARGET_PAGE_SIZE, &c->page)) {
            c->have_entry = 0;
            return NULL;
        }
        c->sge_reg = sge_reg;
        c->page_i = page_i;
        c->have_entry = 1;
    }
    phys = c->page + off % TARGET_PAGE_SIZE;
    if (!c->have_pg || c->phys_pg != (phys >> 12)) {
        c->phys_pg = phys >> 12;
        c->host_pg = mcpx_apu_phys_page(phys & ~0xFFFu);
        c->have_pg = 1;
    }
    return c->host_pg ? c->host_pg + (phys & 0xFFFu) : mcpx_apu_phys(phys);
}

static uint32_t *dsp_word(uint32_t addr)
{
    if (addr < 0x1800) {
        if (addr < GP_X_RAM)
            return dsp56k_mem(s_gp.core, 0) + addr;
        if (addr < 0x1000)
            return s_gp.mixbuf + (addr - 0x0C00);
        if (addr >= 0x1400)
            return s_gp.mixbuf + (addr - 0x1400);
        return NULL;
    }
    if (addr < 0x1800 + GP_Y_RAM)
        return dsp56k_mem(s_gp.core, 1) + (addr - 0x1800);
    if (addr >= 0x2800 && addr < 0x2800 + GP_P_RAM)
        return dsp56k_mem(s_gp.core, 2) + (addr - 0x2800);
    return NULL;
}

/* One DMA block. Returns 0 when the descriptor or a transfer is out of range. */
static int gp_dma_block(uint32_t desc)
{
    uint32_t w[7], i, ctl, count, dsp, off, base, size, buf, fmt, item, dir;
    GpDmaPages pages = { 0 };
    uint8_t *h;
    for (i = 0; i < 7; i++) {
        uint32_t *p = dsp_word(desc + i);
        if (!p)
            return s_gp.fail[0]++, 0;
        w[i] = *p & 0xFFFFFF;
    }
    ctl = w[1]; count = w[2]; dsp = w[3]; off = w[4]; base = w[5]; size = w[6] + 1;
    {
        static int shown;
        if (shown < 24) {
            shown++;
            fprintf(stderr, "[APU-GP] DMA block X:%04X: next %06X ctl %06X count %06X dsp %06X"
                            " off %06X base %06X size-1 %06X\n",
                    desc, w[0], ctl, count, dsp, off, base, w[6]);
        }
    }
    dir = (ctl >> 1) & 1;                 /* 1: DSP -> buffer */
    buf = (ctl >> 5) & 0xF;
    fmt = (ctl >> 10) & 7;
    item = fmt == 1 ? 2 : 4;
    if (ctl & 1)                          /* interleave: not used by the loader */
        return s_gp.fail[1]++, 0;
    for (i = 0; i < count; i++) {
        uint32_t *p = dsp_word(dsp + i), v;
        uint32_t boff = buf == 0xE ? base + (off + i * item) % size : base + off + i * item;
        if (!p)
            return s_gp.fail[2]++, 0;
        if (buf <= 3) {
            /* Output FIFO i: base/end/cur in the GPOF registers, pages via GPFADDR. */
            MCPXAPUState *d = s_gp.apu;
            uint32_t r = NV_PAPU_GPOFBASE0 + buf * 0x10, fb = d->regs[r] & 0xFFFFFF,
                     fe = d->regs[r + 4] & 0xFFFFFF, fc = d->regs[r + 8] & 0xFFFFFF;
            if (!dir || fe <= fb)
                return s_gp.fail[3]++, 0;
            if (fc < fb || fc >= fe)
                fc = fb;
            if ((h = gp_dma_host(&pages, NV_PAPU_GPFADDR, NV_PAPU_GPFMAXSGE, fc)) != NULL) {
                v = *p & 0xFFFFFF;
                if (item == 2)
                    *(uint16_t *)h = (uint16_t)(v >> 8);
                else
                    *(uint32_t *)h = v;
            }
            fc += item;
            if (fc >= fe)
                fc = fb;
            d->regs[r + 8] = fc;
            continue;
        }
        if (buf < 0xE || !(h = gp_dma_host(&pages, NV_PAPU_GPSADDR, NV_PAPU_GPSMAXSGE, boff)))
            return s_gp.fail[4]++, 0;
        if (dir) {
            v = *p & 0xFFFFFF;
            if (item == 2)
                *(uint16_t *)h = (uint16_t)(v >> 8);
            else
                *(uint32_t *)h = v;
        } else if (item == 2) {
            v = *(uint16_t *)h;
            *p = ((uint32_t)(int32_t)(int16_t)v << 8) & 0xFFFFFF;
        } else {
            *p = *(uint32_t *)h & 0xFFFFFF;
        }
        if (dsp >= 0x2800 && !dir)
            dsp56k_invalidate_code(s_gp.core, dsp + i - 0x2800, 1);
    }
    if ((ctl >> 4) & 1) {
        uint32_t *p = dsp_word(desc + 4);
        if (p)
            *p = buf == 0xE ? (off + count * item) % size : off + count * item;
    }
    s_gp.dma_blocks++;
    return 1;
}

static void gp_dma_run(void)
{
    uint32_t next = s_gp.dma_next, guard;
    for (guard = 0; guard < 256; guard++) {
        uint32_t *p = dsp_word(next & 0x3FFF), link;
        if (!p)
            s_gp.fail[5]++;
        if (!p || !gp_dma_block(next & 0x3FFF)) {
            s_gp.dma_bad++;
            break;
        }
        link = *p & 0xFFFFFF;
        if (link & 0x4000)
            break;
        next = link;
    }
    s_gp.ists |= ISTS_DMAEOB;
}

/* ---- recording frames for an offline replay ------------------------------ */

/* RECOMP_APU_GP_RECORD=<file> (diagnosis): GP frames for running the effects
 * program again outside the title, to time the interpreter and to check that
 * a change to it leaves the result bit for bit the same. From frame
 * RECOMP_APU_GP_RECORD_AT (default 30000), RECOMP_APU_GP_RECORD_FRAMES frames
 * (default 200). The file is little-endian 32-bit words: "GPR1" and the X, Y
 * and P sizes; per frame a start record (REC_START, the Dsp56kState, then X,
 * Y and P memory), the bus events in order (REC_READ and REC_WRITE: space,
 * address, value; REC_DELTA after a write that changed DSP memory: a count,
 * then space, address and new value for each word) and an end record
 * (REC_END, instructions, the Dsp56kState, an FNV-1a hash of X, Y and P). */
enum { REC_START = 0x46524D30, REC_READ = 1, REC_WRITE = 2, REC_DELTA = 3, REC_END = 4 };
#define REC_WORDS (GP_X_RAM + GP_Y_RAM + GP_P_RAM)
static struct {
    int on;                 /* -1 until the environment is read */
    FILE *f;
    uint32_t at, frames, done;
    int active;             /* the frame running now is being recorded */
    uint32_t before[REC_WORDS];
} s_rec = { -1 };

static void rec_words(const uint32_t *w, size_t n)
{
    fwrite(w, 4, n, s_rec.f);
}

static void rec_mem_copy(uint32_t *dst)
{
    memcpy(dst, dsp56k_mem(s_gp.core, 0), GP_X_RAM * 4);
    memcpy(dst + GP_X_RAM, dsp56k_mem(s_gp.core, 1), GP_Y_RAM * 4);
    memcpy(dst + GP_X_RAM + GP_Y_RAM, dsp56k_mem(s_gp.core, 2), GP_P_RAM * 4);
}

static void rec_delta(void)
{
    static const uint32_t base[3] = { 0, GP_X_RAM, GP_X_RAM + GP_Y_RAM };
    static const uint32_t size[3] = { GP_X_RAM, GP_Y_RAM, GP_P_RAM };
    static uint32_t out[3 * REC_WORDS];
    uint32_t s, a, n = 0, w[2];
    for (s = 0; s < 3; s++) {
        const uint32_t *m = dsp56k_mem(s_gp.core, (int)s);
        for (a = 0; a < size[s]; a++)
            if (m[a] != s_rec.before[base[s] + a]) {
                out[3 * n] = s;
                out[3 * n + 1] = a;
                out[3 * n + 2] = m[a];
                n++;
            }
    }
    if (!n)
        return;
    w[0] = REC_DELTA;
    w[1] = n;
    rec_words(w, 2);
    rec_words(out, 3 * (size_t)n);
}

static uint32_t rec_hash(void)
{
    static const uint32_t size[3] = { GP_X_RAM, GP_Y_RAM, GP_P_RAM };
    uint32_t h = 2166136261u, s, a;
    for (s = 0; s < 3; s++) {
        const uint32_t *m = dsp56k_mem(s_gp.core, (int)s);
        for (a = 0; a < size[s]; a++) {
            h ^= m[a] & 0xFFFFFF;
            h *= 16777619u;
        }
    }
    return h;
}

static void rec_frame_begin(void)
{
    Dsp56kState st;
    uint32_t tag = REC_START;

    if (s_rec.on < 0) {
        const char *p = getenv("RECOMP_APU_GP_RECORD");
        const char *at = getenv("RECOMP_APU_GP_RECORD_AT");
        const char *n = getenv("RECOMP_APU_GP_RECORD_FRAMES");
        s_rec.on = p && *p;
        s_rec.at = at && *at ? (uint32_t)strtoul(at, NULL, 10) : 30000;
        s_rec.frames = n && *n ? (uint32_t)strtoul(n, NULL, 10) : 200;
        if (s_rec.on) {
            uint32_t h[4] = { 0x31525047u /* "GPR1" */, GP_X_RAM, GP_Y_RAM, GP_P_RAM };
            s_rec.f = fopen(p, "wb");
            if (s_rec.f)
                rec_words(h, 4);
            else
                s_rec.on = 0;
            fprintf(stderr, "[APU-GP] record: %u frames from frame %u to %s%s\n",
                    s_rec.frames, s_rec.at, p, s_rec.f ? "" : " (cannot open)");
        }
    }
    s_rec.active = 0;
    if (!s_rec.on || s_gp.frames < s_rec.at || s_rec.done >= s_rec.frames)
        return;
    dsp56k_get_state(s_gp.core, &st);
    rec_words(&tag, 1);
    fwrite(&st, sizeof st, 1, s_rec.f);
    rec_mem_copy(s_rec.before);
    rec_words(s_rec.before, REC_WORDS);
    s_rec.active = 1;
}

static void rec_frame_end(int instructions)
{
    Dsp56kState st;
    uint32_t w[2];
    if (!s_rec.active)
        return;
    w[0] = REC_END;
    w[1] = (uint32_t)instructions;
    rec_words(w, 2);
    dsp56k_get_state(s_gp.core, &st);
    fwrite(&st, sizeof st, 1, s_rec.f);
    w[0] = rec_hash();
    rec_words(w, 1);
    s_rec.active = 0;
    if (++s_rec.done == s_rec.frames) {
        fclose(s_rec.f);
        s_rec.f = NULL;
        s_rec.on = 0;
        fprintf(stderr, "[APU-GP] record: %u frames written\n", s_rec.done);
    }
}

/* ---- the core's bus ----------------------------------------------------- */

static uint32_t gp_read_raw(int space, uint32_t addr);
static void gp_write_raw(int space, uint32_t addr, uint32_t v);

static uint32_t gp_read(void *opaque, int space, uint32_t addr)
{
    uint32_t v = gp_read_raw(space, addr);
    (void)opaque;
    if (s_rec.active) {
        uint32_t w[4] = { REC_READ, (uint32_t)space, addr, v };
        rec_words(w, 4);
    }
    return v;
}

static void gp_write(void *opaque, int space, uint32_t addr, uint32_t v)
{
    (void)opaque;
    if (s_rec.active) {
        uint32_t w[4] = { REC_WRITE, (uint32_t)space, addr, v & 0xFFFFFF };
        rec_words(w, 4);
        rec_mem_copy(s_rec.before);
    }
    gp_write_raw(space, addr, v);
    if (s_rec.active)
        rec_delta();
}

static uint32_t gp_read_raw(int space, uint32_t addr)
{
    uint32_t *p;
    if (space == 0 && addr >= 0xFFFF80) {
        switch (addr) {
        case PER_ISTS:    return s_gp.ists;
        case PER_DMA_NB:  return s_gp.dma_next;
        case PER_DMA_SB:  return s_gp.dma_start;
        case PER_DMA_CTL: return s_gp.dma_status;
        case PER_DMA_CFG: return s_gp.dma_config;
        case 0xFFFFB3:    return 0;
        default:          return s_gp.periph[addr - 0xFFFF80];
        }
    }
    if (space == 0 && (p = dsp_word(addr)) != NULL)
        return *p & 0xFFFFFF;
    return 0;
}

static void gp_write_raw(int space, uint32_t addr, uint32_t v)
{
    uint32_t *p;
    v &= 0xFFFFFF;
    if (space == 0 && addr >= 0xFFFF80) {
        switch (addr) {
        case PER_HALT:
            /* The DSP halts here until the next frame: stop running it now
             * rather than at the end of the slice, where it spent about a
             * thousand instructions a frame polling for that frame. */
            if (v & 1) {
                s_gp.halted = 1;
                dsp56k_stop(s_gp.core);
            }
            return;
        case PER_ISTS:
            s_gp.ists &= ~v;
            return;
        case PER_DMA_NB:  s_gp.dma_next = v; return;
        case PER_DMA_SB:  s_gp.dma_start = v; return;
        case PER_DMA_CFG: s_gp.dma_config = v; return;
        case PER_DMA_CTL:
            switch (v & 7) {
            case 1: s_gp.dma_status |= DMA_RUNNING;
                    if (!(s_gp.dma_status & DMA_FROZEN)) {
                        LARGE_INTEGER t0, t1, f;
                        QueryPerformanceCounter(&t0);
                        gp_dma_run();
                        QueryPerformanceCounter(&t1);
                        QueryPerformanceFrequency(&f);
                        s_gp.dma_us += (double)(t1.QuadPart - t0.QuadPart) * 1e6 / (double)f.QuadPart;
                    }
                    break;
            case 2: s_gp.dma_status &= ~DMA_RUNNING; break;
            case 3: s_gp.dma_status |= DMA_FROZEN; break;
            case 4: s_gp.dma_status &= ~DMA_FROZEN; break;
            }
            return;
        default:
            s_gp.periph[addr - 0xFFFF80] = v;
            return;
        }
    }
    if (space == 0 && (p = dsp_word(addr)) != NULL)
        *p = v;
}

/* ---- per frame ---------------------------------------------------------- */

static int gp_create(MCPXAPUState *d)
{
    Dsp56kConfig cfg;
    Dsp56kBus bus;
    uint8_t *base = (uint8_t *)xbox_GetMemoryOffset();
    if (!base)
        return 0;
    s_gp.apu = d;
    s_gp.window = (uint8_t *)XBOX_HOST_ADDR(GP_WINDOW);
    s_gp.mixbuf = (uint32_t *)(s_gp.window + NV_PAPU_GPMIXBUF);
    memset(&cfg, 0, sizeof cfg);
    cfg.x_size = GP_X_RAM;
    cfg.y_size = GP_Y_RAM;
    cfg.p_size = GP_P_RAM;
    cfg.x_mem = (uint32_t *)(s_gp.window + NV_PAPU_GPXMEM);
    cfg.y_mem = (uint32_t *)(s_gp.window + NV_PAPU_GPYMEM);
    cfg.p_mem = (uint32_t *)(s_gp.window + NV_PAPU_GPPMEM);
    bus.opaque = &s_gp;
    bus.read = gp_read;
    bus.write = gp_write;
    s_gp.core = dsp56k_create(&cfg, &bus);
    if (s_gp.core && s_compiled)
        dsp56k_set_compiled(s_gp.core, s_compiled);
    /* RECOMP_APU_GP_PROFILE=1 (diagnosis): with the frame line, the busiest
     * P addresses and bus registers of the effects program. */
    if (s_gp.core && apu_env_on("RECOMP_APU_GP_PROFILE"))
        dsp56k_profile(s_gp.core, 1);
    return s_gp.core != NULL;
}

/* RECOMP_APU_GP_MEMDUMP=<dir> (diagnosis): when <dir>/now exists, the GP's
 * P, X and Y memories and the mix buffer are written there (gp_p.bin,
 * gp_x.bin, gp_y.bin, gp_mix.bin: one 24-bit word per uint32) and now is
 * removed. Checked once a second of audio. */
static void gp_memdump_poll(void)
{
    static int checked;
    static const char *dir;
    static const struct { const char *name; int space; uint32_t words; } mem[] = {
        { "p", DSP56K_SPACE_P, GP_P_RAM },
        { "x", DSP56K_SPACE_X, GP_X_RAM },
        { "y", DSP56K_SPACE_Y, GP_Y_RAM },
    };
    char path[1024];
    FILE *f;
    unsigned k;

    if (!checked) {
        checked = 1;
        dir = getenv("RECOMP_APU_GP_MEMDUMP");
    }
    if (!dir || !s_gp.core)
        return;
    snprintf(path, sizeof path, "%s/now", dir);
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES)
        return;
    DeleteFileA(path);
    for (k = 0; k < sizeof mem / sizeof mem[0]; k++) {
        snprintf(path, sizeof path, "%s/gp_%s.bin", dir, mem[k].name);
        if ((f = fopen(path, "wb")) != NULL) {
            fwrite(dsp56k_mem(s_gp.core, mem[k].space), 4, mem[k].words, f);
            fclose(f);
        }
    }
    snprintf(path, sizeof path, "%s/gp_mix.bin", dir);
    if ((f = fopen(path, "wb")) != NULL) {
        fwrite(s_gp.mixbuf, 4, GP_MIXBUF_WORDS, f);
        fclose(f);
    }
    fprintf(stderr, "[APU-GP] memory dumped to %s\n", dir);
}

int mcpx_apu_gp_frame(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                      float out[2][NUM_SAMPLES_PER_FRAME])
{
    int64_t trapped = mcpx_apu_dsp_gprst();
    uint32_t state, rst, b, i;
    int budget;

    if (!gp_enabled())
        return 0;
    if (!s_gp.core && !gp_create(d))
        return 0;
    /* The register shows a hold written since the frame thread's last pass;
     * the frame thread's count, a reset that was over before this frame. */
    state = mcpx_apu_dsp_gp_reset_state();
    rst = trapped >= 0 ? (uint32_t)trapped
                       : *(volatile uint32_t *)(s_gp.window + NV_PAPU_GPRST);
    {
        static uint32_t shown = 0xFFFFFFFFu;
        if (rst != shown) {
            shown = rst;
            fprintf(stderr, "[APU-GP] GPRST 0x%X (%s)\n", rst,
                    trapped >= 0 ? "trapped write" : "window word");
        }
    }
    if ((rst & state & 3) != 3) {
        s_gp.running = 0;
        s_gp.was_held = 1;
        return 0;
    }
    if (s_gp.was_held || state >> 4 != s_gp.resets_left) {
        s_gp.resets_left = state >> 4;
        s_gp.was_held = 0;
        s_gp.running = 0;
        mcpx_apu_dsp_gp_boot(d);
    }
    if (!s_gp.running) {
        /* Leaving reset: the first 0x800 scratch words are in P; the core
         * starts at P:0. */
        uint32_t *pm = dsp56k_mem(s_gp.core, 2);
        if (!(pm[0] & 0xFFFFFF))
            return 0;                     /* nothing loaded yet */
        dsp56k_reset(s_gp.core);
        s_gp.ists = 0;
        s_gp.dma_status = 0;
        s_gp.running = 1;
        /* A title may reset its DSPs all the time. */
        if (s_gp.starts < 8) {
            s_gp.starts++;
            fprintf(stderr, "[APU-GP] GP running (DSP56300 core)\n");
            fprintf(stderr, "[APU-GP] scratch table 0x%08X (max SGE %u), FIFO table 0x%08X (max %u)%c",
                    d->regs[NV_PAPU_GPSADDR], d->regs[NV_PAPU_GPSMAXSGE],
                    d->regs[NV_PAPU_GPFADDR], d->regs[NV_PAPU_GPFMAXSGE], 10);
        }
    }
    for (b = 0; b < NUM_MIXBINS; b++)
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            float f = mixbins[b][i];
            int32_t v;
            /* Level statistics for the periodic line: a bin the voices
             * overfill is clipped here, as the hardware's 24-bit bin is. */
            float a = f < 0.0f ? -f : f;
            if (b < 8 && a > s_gp.bin_peak[b]) s_gp.bin_peak[b] = a;
            if (a > 1.0f) s_gp.bin_clipped++;
            if (f > 1.0f) f = 1.0f;
            if (f < -1.0f) f = -1.0f;
            v = (int32_t)(f * 8388607.0f);
            s_gp.mixbuf[b * NUM_SAMPLES_PER_FRAME + i] = (uint32_t)v & 0xFFFFFF;
        }
    s_gp.ists |= ISTS_FRAME;
    s_gp.halted = 0;
    rec_frame_begin();
    {
        static double tick_us;
        LARGE_INTEGER f;
        if (!tick_us) {
            QueryPerformanceFrequency(&f);
            tick_us = 1e6 / (double)f.QuadPart;
        }
        QueryPerformanceCounter(&f);
        s_gp.run_us -= (double)f.QuadPart * tick_us;
    }
    for (budget = 0; budget < 400000 && !s_gp.halted; ) {
        int n = dsp56k_run(s_gp.core, 2000);
        budget += n;
        if (n == 0 || dsp56k_waiting(s_gp.core))
            break;
    }
    {
        LARGE_INTEGER f, q;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&q);
        s_gp.run_us += (double)q.QuadPart * 1e6 / (double)f.QuadPart;
    }
    rec_frame_end(budget);
    s_gp.instructions += budget;
    s_gp.frames++;
    if (s_gp.frames % 1500 == 0)
        gp_memdump_poll();
    /* The program's output is six channels: it ends each frame by moving
     * mix bins 0-5 (front left, front right, centre, LFE, back left, back
     * right) to the encode processor's input in scratch ($8000-$AFFF, one
     * circular buffer a channel). The EP turns those into the console's
     * output; for a stereo output they fold to two channels here, the
     * centre and back at -3 dB (the usual stereo downmix) and the LFE at
     * gp_lfe_gain(). RECOMP_APU_GP_FOLD=0 keeps the front pair only. */
    if (gp_fold_on()) {
        const float lfe = gp_lfe_gain();
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            float ch[6];
            for (b = 0; b < 6; b++) {
                int32_t v = (int32_t)(s_gp.mixbuf[b * NUM_SAMPLES_PER_FRAME + i] << 8) >> 8;
                ch[b] = (float)v / 8388608.0f;
                s_gp.ch_energy[b] += (double)ch[b] * ch[b];
            }
            out[0][i] = ch[0] + 0.7071f * (ch[2] + ch[4]) + lfe * ch[3];
            out[1][i] = ch[1] + 0.7071f * (ch[2] + ch[5]) + lfe * ch[3];
            if (fabsf(out[0][i]) >= 1.0f || fabsf(out[1][i]) >= 1.0f)
                s_gp.out_full++;
            if (fabsf(out[0][i]) > s_gp.out_peak) s_gp.out_peak = fabsf(out[0][i]);
            if (fabsf(out[1][i]) > s_gp.out_peak) s_gp.out_peak = fabsf(out[1][i]);
        }
        s_gp.ch_samples += NUM_SAMPLES_PER_FRAME;
    } else
    for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        int32_t l = (int32_t)(s_gp.mixbuf[i] << 8) >> 8;
        int32_t r = (int32_t)(s_gp.mixbuf[NUM_SAMPLES_PER_FRAME + i] << 8) >> 8;
        out[0][i] = (float)l / 8388608.0f;
        out[1][i] = (float)r / 8388608.0f;
        if (l >= 0x7FFF00 || l <= -0x7FFF00 || r >= 0x7FFF00 || r <= -0x7FFF00)
            s_gp.out_full++;
        if (fabsf(out[0][i]) > s_gp.out_peak) s_gp.out_peak = fabsf(out[0][i]);
        if (fabsf(out[1][i]) > s_gp.out_peak) s_gp.out_peak = fabsf(out[1][i]);
    }
    if ((s_gp.frames & 0x3FFF) == 1) {
        uint32_t lim, ovf;
        dsp56k_level_counts(s_gp.core, &lim, &ovf);
        fprintf(stderr, "[APU-GP] levels: bin peaks %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f,"
                        " %u bin samples clipped, output peak %.2f, %u output samples at"
                        " full scale; in the DSP %u reads limited to full scale, %u"
                        " overflows; headroom hrtf %u submix %u %u %u %u %u %u %u %u\n",
                s_gp.bin_peak[0], s_gp.bin_peak[1], s_gp.bin_peak[2], s_gp.bin_peak[3],
                s_gp.bin_peak[4], s_gp.bin_peak[5], s_gp.bin_peak[6], s_gp.bin_peak[7],
                s_gp.bin_clipped, s_gp.out_peak, s_gp.out_full,
                lim - s_gp.limited, ovf - s_gp.overflowed, d->vp.hrtf_headroom,
                d->vp.submix_headroom[0], d->vp.submix_headroom[1], d->vp.submix_headroom[2],
                d->vp.submix_headroom[3], d->vp.submix_headroom[4], d->vp.submix_headroom[5],
                d->vp.submix_headroom[6], d->vp.submix_headroom[7]);
        if (s_gp.ch_samples > 0.0) {
            double n = s_gp.ch_samples;
            fprintf(stderr, "[APU-GP] output rms FL %.4f FR %.4f C %.4f LFE %.4f BL %.4f BR %.4f"
                            " (folded to stereo, LFE x%.2f)\n",
                    sqrt(s_gp.ch_energy[0] / n), sqrt(s_gp.ch_energy[1] / n),
                    sqrt(s_gp.ch_energy[2] / n), sqrt(s_gp.ch_energy[3] / n),
                    sqrt(s_gp.ch_energy[4] / n), sqrt(s_gp.ch_energy[5] / n), gp_lfe_gain());
            memset(s_gp.ch_energy, 0, sizeof s_gp.ch_energy);
            s_gp.ch_samples = 0.0;
        }
        memset(s_gp.bin_peak, 0, sizeof s_gp.bin_peak);
        s_gp.out_peak = 0.0f;
        s_gp.bin_clipped = s_gp.out_full = 0;
        s_gp.limited = lim;
        s_gp.overflowed = ovf;
    }
    if ((s_gp.frames & 0x3FFF) == 1) {
        uint32_t n = 0, k, sge = d->regs[NV_PAPU_GPSADDR];
        for (k = 0; sge && k < 1024; k++)
            if (ldl_le_phys(address_space_memory, sge + k * 8u))
                n = k + 1;
        fprintf(stderr, "[APU-GP] scratch table: max SGE %u, entries in use up to %u\n",
                d->regs[NV_PAPU_GPSMAXSGE], n);
    }
    if ((s_gp.frames & 0x3FFF) == 1)
        fprintf(stderr, "[APU-GP] frame %u: %u instructions/frame avg (%.1f us, DMA %.1f us), %u DMA blocks,"
                        " %u bad (desc %u, interleave %u, dsp %u, fifo %u, scratch %u, link %u), %s\n",
                s_gp.frames, (unsigned)(s_gp.instructions / s_gp.frames), s_gp.run_us / s_gp.frames,
                s_gp.dma_us / s_gp.frames,
                s_gp.dma_blocks, s_gp.dma_bad,
                s_gp.fail[0], s_gp.fail[1], s_gp.fail[2], s_gp.fail[3], s_gp.fail[4],
                s_gp.fail[5], s_gp.halted ? "halts" : "NO HALT");
    if ((s_gp.frames & 0x3FFF) == 0)
        dsp56k_profile_report(s_gp.core, stderr, 0x4000, 30);
    return 1;
}

int mcpx_apu_gp_modelled(void)
{
    return gp_enabled();
}

int mcpx_apu_gp_running(void)
{
    return gp_enabled() && s_gp.running;
}

/* Whether the modelled GP owns its doorbell: once its program is in P memory,
 * whether or not it is out of reset yet. The driver loads the program, puts
 * its first command in the doorbell and only then releases GPRST, and the GP
 * reads the command when it starts -- as on the hardware, where nothing else
 * answers it. The acknowledgement stub (apu_dsp.c, for a GP that is not
 * modelled) answered in that gap whenever the driver got there first, and the
 * GP never saw its first command: it then idled at 100 instructions a frame
 * and the output lost its effects (seen once the driver's register writes
 * stopped faulting and it ran that much faster). */
int mcpx_apu_gp_released(void)
{
    const uint32_t *pmem;
    uint8_t *base;
    int i;

    if (!gp_enabled())
        return 0;
    if (s_gp.running)
        return 1;
    base = (uint8_t *)xbox_GetMemoryOffset();
    if (!base)
        return 0;
    pmem = (const uint32_t *)XBOX_HOST_ADDR(GP_WINDOW + NV_PAPU_GPPMEM);
    for (i = 0; i < 8; i++)
        if (pmem[i])
            return 1;                    /* a program is loaded */
    return 0;
}

/* ---- the GP beside the VP ----------------------------------------------- */

/* On the MCPX the GP is its own DSP: it works through one frame's bins while
 * the VP mixes the next. Run on the frame thread, the effects image (about
 * 24000 instructions a frame, roughly two thirds of a frame's time on a
 * current host) and the voices shared one 667 us budget, and a race with
 * many cars overran it: the device ran dry ([AUDIO-HOST] starve, XAudio2
 * underruns) and the gaps were heard as crackling. The worker below runs
 * mcpx_apu_gp_frame on its own thread, one frame behind the VP.
 * RECOMP_APU_GP_THREAD=0 runs it on the frame thread as before. */
static struct {
    int on;                    /* -1 until the environment is read */
    HANDLE thread, go, done;
    MCPXAPUState *d;
    float bins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    float out[2][NUM_SAMPLES_PER_FRAME];
    int ret;
} s_gpw = { -1 };

static DWORD WINAPI gp_worker(void *arg)
{
    (void)arg;
    for (;;) {
        WaitForSingleObject(s_gpw.go, INFINITE);
        s_gpw.ret = mcpx_apu_gp_frame(s_gpw.d, s_gpw.bins, s_gpw.out);
        SetEvent(s_gpw.done);
    }
}

int mcpx_apu_gp_submit(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    if (!gp_enabled())
        return 0;
    if (s_gpw.on < 0) {
        const char *e = getenv("RECOMP_APU_GP_THREAD");
        s_gpw.on = !(e && *e == '0');
        if (s_gpw.on) {
            s_gpw.go = CreateEventA(NULL, FALSE, FALSE, NULL);
            s_gpw.done = CreateEventA(NULL, FALSE, FALSE, NULL);
            if (s_gpw.go && s_gpw.done)
                s_gpw.thread = CreateThread(NULL, 0, gp_worker, NULL, 0, NULL);
            if (s_gpw.thread) {
                SetThreadPriority(s_gpw.thread, GetThreadPriority(GetCurrentThread()));
                host_thread_name(s_gpw.thread, L"mcpx.gp");
            } else {
                s_gpw.on = 0;
                fprintf(stderr, "[APU-GP] no worker thread; the GP runs on the frame thread\n");
            }
        }
    }
    if (!s_gpw.on)
        return 0;
    s_gpw.d = d;
    memcpy(s_gpw.bins, mixbins, sizeof s_gpw.bins);
    SetEvent(s_gpw.go);
    return 1;
}

int mcpx_apu_gp_collect(float out[2][NUM_SAMPLES_PER_FRAME])
{
    WaitForSingleObject(s_gpw.done, INFINITE);
    memcpy(out, s_gpw.out, sizeof s_gpw.out);
    return s_gpw.ret;
}
