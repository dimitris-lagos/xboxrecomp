/* The voice processor against a small fake guest RAM.
 *
 * apu_vp.c is compiled into this file so its static helpers can be called
 * directly. Each check below fails on the code it was written for:
 *   - adpcm_*: the decode buffers held two 36-byte blocks' worth, so a
 *     wider samples-per-block value overran them on the stack (a mono
 *     voice already at two).
 *   - voice_lock_*: VOICE_LOCK took d->lock, which the frame thread holds for
 *     a whole frame of voices, so a title's lock waited out the frame.
 *   - gain_*: a volume change stepped at the frame boundary instead of
 *     ramping across the frame.
 *   - mono_hrtf_*: a mono 3D voice was filtered into two HRTF channels, but
 *     the bin mixer still selected channels using the one-channel source
 *     format and copied the left result into every bin; then it alternated
 *     the ears over DirectSound's FL, BL, FR, BR submix slots, so the left
 *     ear fed both front bins.
 *   - voice_fields_*: voice_set_mask was a plain read-modify-write, so the
 *     frame thread's envelope write could put back a VOICE_OFF's active bit.
 *   - idle_traps_*: each frame trapped on the first idle voice in the list,
 *     so one the title left listed hid every idle voice behind it.
 *   - ssl_*: a stream voice stayed on an empty segment list for good and
 *     replayed a list it had played (RECOMP_APU_SSL_ADVANCE).
 *   - hrtf_keeps_*: each ear's impulse response was divided by the sum of
 *     its own magnitudes, so a near and a far ear came out at one level.
 *   - i3dl2_*: 3D voices had no I3DL2 lowpass, and their room sends took one
 *     ear of the HRTF output.
 *   - peq_*: filter modes 2 and 3 (parametric EQ, and DLS2 plus EQ) left the
 *     EQ out.
 *   - dls2_*: the lowpass scaled its input down by the resonance, so the
 *     whole response fell 3 dB with none and 11 dB at +17 dB.
 *   - voice_fields_*: voice_set_mask was a plain read-modify-write, so the
 *     frame thread's envelope write could put back a VOICE_OFF's active bit.
 *   - fast_level_*: RECOMP_APU_VP_FAST=2 (kept ADPCM blocks, one lowpass pass,
 *     SSE mix, kept voice pages) must mix what level 1 mixes.
 *   - hwmix_*: a voice the host mixer (RECOMP_APU_HWMIX) takes must not be
 *     rendered into the bins too, and must take its offset and end from it.
 *
 *   - pio_free_*: PIO_FREE said "empty" while methods waited behind a trap,
 *     so DirectSound took a voice out of a list before its start had run.
 *   - voice_taken_out_*, self_linked_*: a voice linked to itself.
 *   - starting_voice_*: a voice VOICE_ON had listed but not yet made active
 *     was trapped as idle.
 *   - paused_*, a_pause_*, a_sync_*: methods 0x10C and 0x104 did nothing.
 *   - decay_*, release_*, resampler_*, pitch_*: the envelope laws, the
 *     resampling kernel and the pitch ceiling differed from the console's.
 *
 * Run with: ctest --test-dir <build> */
struct MCPXAPUState;
static void walk_hook(struct MCPXAPUState *d, unsigned v);
#define VP_WALK_HOOK(d, v) walk_hook(d, v)
#include "../../src/apu/apu_vp.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Symbols the VP takes from the rest of the APU. */
MCPXAPUState *g_state;
struct McpxApuDebug g_dbg, g_dbg_cache;
int g_dbg_voice_monitor = -1;
uint64_t g_dbg_muted_voices[4];
uint8_t *g_apu_ram_ptr;

/* The kernel's safe point: runs the interrupt posted to this thread, if any. */
static MCPXAPUState *s_posted_isr;
void xbox_IrqSafePoint(void)
{
    MCPXAPUState *d = s_posted_isr;

    s_posted_isr = NULL;
    if (d) {
        d->regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;
        mcpx_apu_fe_resumed(d);
    }
}

#define RAM_SIZE   0x100000u
#define VOICE_BASE 0x10000u   /* NV_PAPU_VPVADDR */
#define SGE_BASE   0x20000u   /* NV_PAPU_VPSGEADDR */
#define DATA_BASE  0x30000u   /* what SGE entry 0 names */
#define NOTIFIER_BASE 0x50000u   /* NV_PAPU_FENADDR */

/* Called as the walk of the voice lists comes to a voice. */
static void (*s_walk_hook)(MCPXAPUState *d, unsigned v);
static void walk_hook(struct MCPXAPUState *d, unsigned v)
{
    if (s_walk_hook) s_walk_hook(d, v);
}

static uint8_t *s_ram;
static int s_failures;

uint8_t *mcpx_apu_phys(uint64_t addr)
{
    if (addr >= RAM_SIZE) {
        fprintf(stderr, "FAIL: guest access at 0x%llX is outside the fake RAM\n",
                (unsigned long long)addr);
        exit(1);
    }
    return s_ram + addr;
}

uint8_t *mcpx_apu_phys_page(uint32_t pa) { return mcpx_apu_phys(pa & ~0xFFFu); }
const char *mcpx_apu_phys_class(uint64_t addr) { (void)addr; return "fake"; }
int apu_env_on(const char *name) { (void)name; return 0; }
ApuIrqStats apu_irq_stats;

#define CHECK(cond, ...) do { if (!(cond)) { \
    fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); s_failures++; } } while (0)

static void set_voice_reg(uint16_t v, uint32_t reg, uint32_t value)
{
    memcpy(s_ram + VOICE_BASE + v * NV_PAVS_SIZE + reg, &value, 4);
}

/* Voice 0: an ADPCM mono buffer voice whose block holds `blocks` * 36 bytes,
 * the data read through SGE entries 0 and 1. */
static void setup_adpcm_voice(MCPXAPUState *d, unsigned blocks)
{
    uint32_t fmt = (NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM << 30) |
                   (((blocks - 1) & 0x1F) << 16);
    uint32_t sge[4] = { DATA_BASE, 0, DATA_BASE + 0x1000u, 0 };

    memset(s_ram, 0, RAM_SIZE);
    memset(d, 0, sizeof(*d));
    d->regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d->regs[NV_PAPU_VPSGEADDR] = SGE_BASE;
    memcpy(s_ram + SGE_BASE, sge, sizeof(sge));
    set_voice_reg(0, NV_PAVS_VOICE_CFG_FMT, fmt);
    set_voice_reg(0, NV_PAVS_VOICE_PAR_NEXT, 0x1000);         /* EBO */

    /* A block header (predictor 0, step index 20) and varied nibbles. */
    s_ram[DATA_BASE + 2] = 20;
    for (unsigned i = 4; i < 36u * blocks; i++)
        s_ram[DATA_BASE + i] = (uint8_t)(i * 37u + 11u);
}

static void adpcm_wide_block_decodes(void)
{
    static MCPXAPUState d;
    float samples[NUM_SAMPLES_PER_FRAME][2];
    int16_t expect[65 * ADPCM_MAX_BLOCKS * 2];

    for (unsigned blocks = 1; blocks <= ADPCM_MAX_BLOCKS; blocks++) {
        setup_adpcm_voice(&d, blocks);
        adpcm_decode_block(expect, s_ram + DATA_BASE, 36u * blocks, 1);
        memset(samples, 0, sizeof(samples));
        int n = voice_get_samples(&d, 0, samples, NUM_SAMPLES_PER_FRAME);
        CHECK(n == NUM_SAMPLES_PER_FRAME, "%u blocks: %d samples", blocks, n);
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            if (samples[i][0] != int16_to_float(expect[i])) {
                CHECK(0, "%u blocks: sample %d is %f, decoder says %f",
                      blocks, i, samples[i][0], int16_to_float(expect[i]));
                break;
            }
    }
}

static void adpcm_whole_field_fits(void)
{
    /* samples-per-block is 5 bits plus one: the buffers hold every value
     * the descriptor can name, so adpcm_wide_block_decodes covers them all
     * and no voice is ever refused. */
    CHECK(ADPCM_MAX_BLOCKS >= 0x1F + 1, "ADPCM_MAX_BLOCKS %d < 32", ADPCM_MAX_BLOCKS);
}

static MCPXAPUState s_lock_d;
static volatile LONG s_lock_done;

static DWORD WINAPI lock_voice_3(LPVOID arg)
{
    (void)arg;
    voice_lock(&s_lock_d, 3, true);
    InterlockedExchange(&s_lock_done, 1);
    return 0;
}

static int lock_finishes_within(DWORD ms)
{
    HANDLE t;
    DWORD r;

    InterlockedExchange(&s_lock_done, 0);
    t = CreateThread(NULL, 0, lock_voice_3, NULL, 0, NULL);
    r = WaitForSingleObject(t, ms);
    CloseHandle(t);
    return r == WAIT_OBJECT_0 && s_lock_done;
}

static void voice_lock_waits_only_for_its_voice(void)
{
    MCPXAPUState *d = &s_lock_d;
    HANDLE t;

    qemu_mutex_init(&d->lock);
    qemu_cond_init(&d->cond);

    /* The frame thread holds d->lock for a whole frame of voices. */
    qemu_mutex_lock(&d->lock);
    CHECK(lock_finishes_within(1000),
          "VOICE_LOCK waited for d->lock, which the frame holds");
    qemu_mutex_unlock(&d->lock);
    CHECK(is_voice_locked(d, 3), "voice 3 is not locked");
    CHECK(!is_voice_locked(d, 4), "voice 4 is locked");

    /* While the processor mixes voice 3, a lock on it waits for that. */
    voice_lock(d, 3, false);
    voice_spin_lock(d, 3);
    InterlockedExchange(&s_lock_done, 0);
    t = CreateThread(NULL, 0, lock_voice_3, NULL, 0, NULL);
    CHECK(WaitForSingleObject(t, 200) == WAIT_TIMEOUT,
          "VOICE_LOCK did not wait while voice 3 was being mixed");
    voice_spin_unlock(d, 3);
    CHECK(WaitForSingleObject(t, 1000) == WAIT_OBJECT_0,
          "VOICE_LOCK did not finish once voice 3 was mixed");
    CloseHandle(t);
    CHECK(is_voice_locked(d, 3), "voice 3 is not locked");
}

/* Voice 100 (not 3D, so no HRTF) in multipass mode: its input is mixbin 20,
 * held at 1.0, and only bin 1 is audible. Full volume for a frame, then
 * silent: the second frame must fall from the first's level to nothing. */
static void gain_ramps_across_a_frame(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    const uint16_t v = 100;
    const uint32_t vola_silent = 0xFFFFFFFFu;  /* every volume 0xFFF: off */
    const uint32_t vola_full = vola_silent & ~NV_PAVS_VOICE_TAR_VOLA_VOLUME0;

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    set_voice_reg(v, NV_PAVS_VOICE_CFG_FMT,
                  NV_PAVS_VOICE_CFG_FMT_MULTIPASS | (20u << 16));
    set_voice_reg(v, NV_PAVS_VOICE_PAR_STATE,
                  NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);  /* envelopes off: 1.0 */
    set_voice_reg(v, NV_PAVS_VOICE_CFG_VBIN, 1);              /* V0BIN = 1 */
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLB, 0xFFFFFFFFu);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFFu);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        mixbins[20][i] = 1.0f;

    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLA, vola_full);
    voice_process(&d, mixbins, d.vp.sample_buf, v, 0);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        if (mixbins[1][i] != 1.0f) {
            CHECK(0, "frame 1 sample %d is %f, expected the voice's level 1.0",
                  i, mixbins[1][i]);
            break;
        }

    memset(mixbins[1], 0, sizeof(mixbins[1]));
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLA, vola_silent);
    voice_process(&d, mixbins, d.vp.sample_buf, v, 0);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        float expect = 1.0f - (float)(i + 1) / NUM_SAMPLES_PER_FRAME;
        if (fabsf(mixbins[1][i] - expect) > 1e-6f) {
            CHECK(0, "frame 2 sample %d is %f, expected the ramp's %f",
                  i, mixbins[1][i], expect);
            break;
        }
    }
}

/* DirectSound sets the HRTF submixes to front-left, back-left, front-right,
 * back-right (SET_HRTF_SUBMIXES 6, 8, 7, 9): the left ear feeds the first
 * two slots and the right ear the last two. Slots 0 and 2 are audible here. */
static void mono_hrtf_keeps_binaural_channels(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    const uint16_t v = 0;
    const uint32_t vola_slot0 = 0xFFFFFFFFu & ~NV_PAVS_VOICE_TAR_VOLA_VOLUME0;
    const uint32_t volb_slot2 = 0xFFFFFFFFu & ~NV_PAVS_VOICE_TAR_VOLB_VOLUME2;
    HrtfFilter *hrtf;

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    memset(mixbins, 0, sizeof(mixbins));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d.vp.hrtf_submix[0] = 6;
    d.vp.hrtf_submix[1] = 8;
    d.vp.hrtf_submix[2] = 7;
    d.vp.hrtf_submix[3] = 9;

    set_voice_reg(v, NV_PAVS_VOICE_CFG_FMT,
                  NV_PAVS_VOICE_CFG_FMT_MULTIPASS | (20u << 16));
    set_voice_reg(v, NV_PAVS_VOICE_PAR_STATE,
                  NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    set_voice_reg(v, NV_PAVS_VOICE_CFG_HRTF_TARGET, 0);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLA, vola_slot0);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLB, volb_slot2);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFFu);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        mixbins[20][i] = 1.0f;

    hrtf = &d.vp.filters[v].hrtf;
    hrtf->ch[0].hrir_coeff_cur[0] = 1.0f;
    hrtf->ch[0].hrir_coeff_tar[0] = 1.0f;
    hrtf->ch[1].hrir_coeff_cur[0] = -1.0f;
    hrtf->ch[1].hrir_coeff_tar[0] = -1.0f;

    voice_process(&d, mixbins, d.vp.sample_buf, v, 0);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        if (fabsf(mixbins[6][i] - 1.0f) > 1e-6f ||
            fabsf(mixbins[7][i] + 1.0f) > 1e-6f) {
            CHECK(0,
                  "mono HRTF sample %d routed left/right as %f/%f, expected 1/-1",
                  i, mixbins[6][i], mixbins[7][i]);
            break;
        }
    }
}

/* voice_set_mask from two threads on two fields of one word, as the frame
 * thread's envelope and a title's VOICE_OFF share PAR_STATE: each thread
 * counts its own half up, so a write that puts back the other half's old
 * value shows as a count that comes up short. */
#define FIELD_RACE_N 300000
static MCPXAPUState s_race_d;
static volatile LONG s_race_go;

static DWORD WINAPI field_race_thread(LPVOID arg)
{
    uint32_t mask = (uint32_t)(uintptr_t)arg;
    while (!s_race_go)
        ;
    for (int i = 0; i < FIELD_RACE_N; i++) {
        uint32_t n = voice_get_mask(&s_race_d, 5, NV_PAVS_VOICE_PAR_STATE, mask);
        voice_set_mask(&s_race_d, 5, NV_PAVS_VOICE_PAR_STATE, mask, (n + 1) & 0xFFFF);
    }
    return 0;
}

static void voice_fields_survive_concurrent_writes(void)
{
    HANDLE t[2];

    memset(s_ram, 0, RAM_SIZE);
    memset(&s_race_d, 0, sizeof(s_race_d));
    s_race_d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    s_race_go = 0;
    t[0] = CreateThread(NULL, 0, field_race_thread, (LPVOID)(uintptr_t)0x0000FFFFu, 0, NULL);
    t[1] = CreateThread(NULL, 0, field_race_thread, (LPVOID)(uintptr_t)0xFFFF0000u, 0, NULL);
    InterlockedExchange(&s_race_go, 1);
    WaitForMultipleObjects(2, t, TRUE, INFINITE);
    CloseHandle(t[0]);
    CloseHandle(t[1]);

    uint32_t lo = voice_get_mask(&s_race_d, 5, NV_PAVS_VOICE_PAR_STATE, 0x0000FFFFu);
    uint32_t hi = voice_get_mask(&s_race_d, 5, NV_PAVS_VOICE_PAR_STATE, 0xFFFF0000u);
    CHECK(lo == (FIELD_RACE_N & 0xFFFF) && hi == (FIELD_RACE_N & 0xFFFF),
          "a field write lost the other field's update: low %u, high %u, expected %u each",
          lo, hi, FIELD_RACE_N & 0xFFFF);
}

/* Two idle voices left listed (0xF2 then 0xF4, as DirectSound leaves a
 * stopped two-voice stream until its last voice's notice): the front end
 * traps on one per frame, and the ISR resumes it between frames. Each must
 * get its turn; starting from the list head every frame, 0xF4 never did. */
static void idle_traps_take_turns(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    static const uint16_t expect[4] = { 0xF2, 0xF4, 0xF2, 0xF4 };

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_SECTL] = NV_PAPU_SECTL_XCNTMODE_ON;
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d.regs[NV_PAPU_FETFORCE1] = NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE;
    d.regs[NV_PAPU_TVL2D] = 0xF2;
    d.regs[NV_PAPU_TVL3D] = 0xFFFF;
    d.regs[NV_PAPU_TVLMP] = 0xFFFF;
    d.vp.idle_trap_last = 0xFFFF;
    voice_set_mask(&d, 0xF2, NV_PAVS_VOICE_TAR_PITCH_LINK,
                   NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, 0xF4);
    voice_set_mask(&d, 0xF4, NV_PAVS_VOICE_TAR_PITCH_LINK,
                   NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, 0xFFFF);

    for (int f = 0; f < 4; f++) {
        mcpx_apu_vp_frame(&d, mixbins);
        CHECK((d.regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE)
                  == NV_PAPU_FECTL_FEMETHMODE_TRAPPED,
              "frame %d raised no idle-voice trap", f);
        CHECK(d.regs[NV_PAPU_FEDECPARAM] == expect[f],
              "frame %d trapped on voice 0x%X, expected 0x%X",
              f, d.regs[NV_PAPU_FEDECPARAM], expect[f]);
        d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;   /* the ISR resumes */
    }
}

/* Stream voice 1: 16-bit mono, persistent, lists A (page 0) and B (page 1)
 * of one 32-sample segment each. A segment's samples all hold its tag, so
 * the level tells which segment played. */
#define SSL_BASE 0x40000u
static void ssl_segment(unsigned page, unsigned slot, int16_t tag)
{
    uint32_t at = DATA_BASE + slot * 0x100u;
    uint32_t desc[2] = { at, NUM_SAMPLES_PER_FRAME
                             | (NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 << 16) };
    for (unsigned i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        memcpy(s_ram + at + i * 2, &tag, 2);
    memcpy(s_ram + SSL_BASE + page * 8, desc, sizeof(desc));
}

static float ssl_frame(MCPXAPUState *d)
{
    float samples[NUM_SAMPLES_PER_FRAME][2];
    memset(samples, 0, sizeof(samples));
    return voice_get_samples(d, 1, samples, NUM_SAMPLES_PER_FRAME) > 0
         ? samples[0][0] * 32768.0f : 0.0f;
}

static void ssl_set(MCPXAPUState *d, int list, unsigned base, unsigned count)
{
    d->regs[NV_PAPU_FECV] = 1;
    fe_method(d, list ? NV1BA0_PIO_SET_VOICE_SSL_B : NV1BA0_PIO_SET_VOICE_SSL_A,
              (base << 8) | count);
}

/* What DirectSound does when the packet after list B comes late: B plays
 * out with A empty, and the next packet goes in B, the list that finished.
 * The voice must go on to it through the empty A, and must not replay a
 * list it has played. */
static void ssl_empty_list_passes_on(void)
{
    static MCPXAPUState d;

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d.regs[NV_PAPU_VPSSLADDR] = SSL_BASE;
    set_voice_reg(1, NV_PAVS_VOICE_CFG_FMT,
                  NV_PAVS_VOICE_CFG_FMT_DATA_TYPE | NV_PAVS_VOICE_CFG_FMT_PERSIST
                  | (NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16 << 28)
                  | ((uint32_t)NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 << 30));
    ssl_segment(0, 0, 100);
    ssl_segment(1, 1, 200);
    ssl_set(&d, 0, 0, 1);
    ssl_set(&d, 1, 1, 1);

    s_ssl_advance = 1;
    CHECK(ssl_frame(&d) == 100.0f, "list A did not play first");
    CHECK(ssl_frame(&d) == 200.0f, "list B did not play second");
    CHECK(ssl_frame(&d) == 0.0f, "a played list A was replayed");
    CHECK(ssl_frame(&d) == 0.0f, "a played list was replayed");

    ssl_segment(2, 2, 300);             /* the late packet, in list B */
    ssl_set(&d, 1, 2, 1);
    CHECK(ssl_frame(&d) == 300.0f, "the voice stayed on the empty list A");
    CHECK(ssl_frame(&d) == 0.0f, "the late packet was replayed");

    /* xemu's rule, kept as the default: on the empty list for good. */
    memset(&d.vp.ssl, 0, sizeof(d.vp.ssl));
    s_ssl_advance = 0;
    ssl_set(&d, 0, 0, 1);
    ssl_set(&d, 1, 1, 1);
    ssl_frame(&d); ssl_frame(&d);
    ssl_set(&d, 0, 0, 0);
    ssl_set(&d, 1, 2, 1);
    CHECK(ssl_frame(&d) == 0.0f && ssl_frame(&d) == 0.0f,
          "default: the voice left the empty list");
}

/* While the front end is trapped, the hardware decodes no method: the
 * title's wait in the PIO FIFO and run, in order, once the ISR resumes it.
 * Run at once, they raced the ISR's unlinking of the trapped voice (JSRF lost
 * a VOICE_ON's voice that way, and with it its level music). */
static void fe_methods_wait_while_trapped(void)
{
    static MCPXAPUState d;

    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;

    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 3, 4);
    CHECK(d.regs[NV_PAPU_FECV] == 3, "a method did not run on a running front end");

    d.regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 5, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_ANTECEDENT_VOICE, 6, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 7, 4);
    CHECK(d.regs[NV_PAPU_FECV] == 3 && d.regs[NV_PAPU_FEAV] == 0,
          "a method ran while the front end was trapped (FECV %u, FEAV %u)",
          d.regs[NV_PAPU_FECV], d.regs[NV_PAPU_FEAV]);

    /* A FECTL write that leaves it trapped runs nothing. */
    mcpx_apu_fe_resumed(&d);
    CHECK(d.regs[NV_PAPU_FECV] == 3, "the queue ran while still trapped");

    d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;   /* the ISR resumes */
    mcpx_apu_fe_resumed(&d);
    CHECK(d.regs[NV_PAPU_FECV] == 7 && d.regs[NV_PAPU_FEAV] == 6,
          "the queued methods did not run in order on resume (FECV %u, FEAV %u)",
          d.regs[NV_PAPU_FECV], d.regs[NV_PAPU_FEAV]);

    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 9, 4);
    CHECK(d.regs[NV_PAPU_FECV] == 9, "a method after the resume did not run at once");

    /* The ISR's FECTL write stores "running" before mcpx_apu_fe_resumed
     * takes the lock. A method from another thread in between must not run
     * ahead of the ones still queued: it drains them first. */
    d.regs[NV_PAPU_FEAV] = 0;
    d.regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 11, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_ANTECEDENT_VOICE, 12, 4);
    d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;   /* resumed, not yet drained */
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 13, 4);
    CHECK(d.regs[NV_PAPU_FECV] == 13 && d.regs[NV_PAPU_FEAV] == 12,
          "a method between the resume and the drain ran ahead of the queue"
          " (FECV %u, FEAV %u)", d.regs[NV_PAPU_FECV], d.regs[NV_PAPU_FEAV]);
    mcpx_apu_fe_resumed(&d);                              /* the late drain */
    CHECK(d.regs[NV_PAPU_FECV] == 13,
          "the late drain replayed methods already run (FECV %u)",
          d.regs[NV_PAPU_FECV]);
}

static uint16_t link_of(MCPXAPUState *d, uint16_t v)
{
    return (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                                    NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
}

static void link_to(MCPXAPUState *d, uint16_t v, uint16_t next)
{
    voice_set_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                   NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, next);
}

static float s_bins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];

/* 2D list 0x13 -> 0x17 -> 0x20, all idle, with the idle trap on. */
static void three_idle_voices(MCPXAPUState *d)
{
    memset(s_ram, 0, RAM_SIZE);
    memset(d, 0, sizeof(*d));
    d->regs[NV_PAPU_SECTL] = NV_PAPU_SECTL_XCNTMODE_ON | 7;
    d->regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d->regs[NV_PAPU_FENADDR] = NOTIFIER_BASE;
    d->regs[NV_PAPU_FETFORCE1] = NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE;
    d->regs[NV_PAPU_TVL2D] = 0x13;
    d->regs[NV_PAPU_TVL3D] = 0xFFFF;
    d->regs[NV_PAPU_TVLMP] = 0xFFFF;
    d->vp.idle_trap_last = 0xFFFF;
    link_to(d, 0x13, 0x17);
    link_to(d, 0x17, 0x20);
    link_to(d, 0x20, 0xFFFF);
}

/* The list and DirectSound's own order have come apart: 0x13 still links to
 * 0x17, which links to itself. The walk ends there, traps on the 3D list's
 * 0x20 and not on 0x17, and writes nothing into the list. */
static void self_linked_voice_ends_the_walk(void)
{
    static MCPXAPUState d;

    three_idle_voices(&d);
    link_to(&d, 0x17, 0x17);
    d.regs[NV_PAPU_TVL3D] = 0x20;
    d.vp.idle_trap_last = 0x13;
    mcpx_apu_vp_frame(&d, s_bins);
    CHECK(fe_trapped(&d) && d.regs[NV_PAPU_FEDECPARAM] == 0x20,
          "trapped on voice 0x%X, expected 0x20 behind the self-linked 0x17",
          d.regs[NV_PAPU_FEDECPARAM]);
    CHECK(link_of(&d, 0x13) == 0x17, "the walk wrote the title's list");
}

/* The title takes 0x17 out as the walk, which has read the link to it, gets there. */
static void take_out_0x17(MCPXAPUState *d, unsigned v)
{
    if (v != 0x17 || link_of(d, 0x17) == 0x17)
        return;
    if (d->regs[NV_PAPU_TVL2D] == 0x17)
        d->regs[NV_PAPU_TVL2D] = 0x20;
    else
        link_to(d, 0x13, 0x20);
    link_to(d, 0x17, 0x17);
}

/* The voices behind one taken out during the walk stay listed and are walked
 * in the same frame, wherever in the list it was. */
static void voice_taken_out_during_the_walk_loses_none(void)
{
    static MCPXAPUState d;

    for (int at_top = 0; at_top < 2; at_top++) {
        three_idle_voices(&d);
        if (at_top)
            d.regs[NV_PAPU_TVL2D] = 0x17;
        else
            d.vp.idle_trap_last = 0x13;
        s_walk_hook = take_out_0x17;
        mcpx_apu_vp_frame(&d, s_bins);
        s_walk_hook = NULL;
        CHECK((at_top ? d.regs[NV_PAPU_TVL2D] : link_of(&d, 0x13)) == 0x20,
              "0x20 fell off the list (0x17 at its top: %d)", at_top);
        CHECK(d.regs[NV_PAPU_FEDECPARAM] == 0x20,
              "trapped on voice 0x%X, expected 0x20", d.regs[NV_PAPU_FEDECPARAM]);
    }
}

/* Each waiting method takes 4 of the FIFO's 0x80 bytes. */
static void pio_free_counts_waiting_methods(void)
{
    static MCPXAPUState d;

    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    CHECK(mcpx_apu_vp_read(&d, NV1BA0_PIO_FREE, 4) == 0x80, "a running front end is not empty");
    d.regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
    for (unsigned i = 1; i <= 40; i++) {
        unsigned want = i < 32 ? 0x80 - 4 * i : 0, got;
        mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 5, 4);
        got = (unsigned)mcpx_apu_vp_read(&d, NV1BA0_PIO_FREE, 4);
        CHECK(got == want, "PIO_FREE 0x%X with %u methods waiting, expected 0x%X", got, i, want);
    }
    d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;
    mcpx_apu_fe_resumed(&d);
    CHECK(mcpx_apu_vp_read(&d, NV1BA0_PIO_FREE, 4) == 0x80, "not empty after the resume");
}

/* The title waits at DISPATCH for room behind a trap, and the interrupt that
 * resumes the front end is posted to that same thread: a title hung there as
 * its track loaded. */
static void pio_free_wait_runs_the_interrupt(void)
{
    static MCPXAPUState d;
    unsigned reads = 0;

    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d.regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
    for (int i = 0; i < 32; i++)
        mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 5, 4);
    s_posted_isr = &d;
    while (mcpx_apu_vp_read(&d, NV1BA0_PIO_FREE, 4) < 0x40 && ++reads < 1000)
        ;
    CHECK(reads < 1000, "no room after %u reads: the posted interrupt never ran", reads);
    s_posted_isr = NULL;
    d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;
    mcpx_apu_fe_resumed(&d);
}

/* The title starts 0x13 at the top of 0x17 -> 0x20 while the front end is
 * trapped on the idle 0x17. DirectSound takes 0x17 out only once PIO_FREE
 * says the start has run; sooner, 0x13 gets linked to 0x17 and 0x20 is lost. */
static void voice_started_behind_a_trap_loses_none(void)
{
    static MCPXAPUState d;

    three_idle_voices(&d);
    d.regs[NV_PAPU_TVL2D] = 0x17;
    d.regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_ANTECEDENT_VOICE, 0x1FFFF, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_VOICE_ON, 0x13, 4);
    for (int pass = 0; pass < 2; pass++) {          /* the interrupt routine, twice */
        if (mcpx_apu_vp_read(&d, NV1BA0_PIO_FREE, 4) == 0x80 && link_of(&d, 0x17) != 0x17) {
            link_to(&d, 0x13, 0x20);
            link_to(&d, 0x17, 0x17);
        }
        d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;
        mcpx_apu_fe_resumed(&d);
    }
    CHECK(d.regs[NV_PAPU_TVL2D] == 0x13 && link_of(&d, 0x13) == 0x20,
          "top 0x%X, 0x13 links to 0x%X: 0x20 fell off the list",
          d.regs[NV_PAPU_TVL2D], link_of(&d, 0x13));
}

/* A voice inside VOICE_ON is listed and not yet active: no trap for it. */
static void starting_voice_is_not_idle(void)
{
    static MCPXAPUState d;

    three_idle_voices(&d);
    link_to(&d, 0x13, 0xFFFF);
    d.vp.voice_starting[0x13] = 1;
    mcpx_apu_vp_frame(&d, s_bins);
    CHECK(!fe_trapped(&d), "trapped on a voice that is being started");
    d.vp.voice_starting[0x13] = 0;
    mcpx_apu_vp_frame(&d, s_bins);
    CHECK(fe_trapped(&d), "no trap for the voice once it is idle");
}

static unsigned s_walked;
static void count_walked(MCPXAPUState *d, unsigned v) { (void)d; (void)v; s_walked++; }

/* A pause switches the sequencer off: the lists are not walked and trap on
 * nothing until a resume, or SECTL, switches it on. One sent behind a trap
 * holds from the next frame on. */
static void paused_lists_are_not_walked(void)
{
    static MCPXAPUState d;

    three_idle_voices(&d);
    s_walked = 0;
    s_walk_hook = count_walked;
    mcpx_apu_vp_write(&d, NV1BA0_PIO_LIST_PROCESSING, 0, 4);
    CHECK(!mcpx_apu_vp_frame(&d, s_bins) && s_walked == 0, "a paused list was walked");
    CHECK(!fe_trapped(&d), "a paused list trapped");
    CHECK(d.regs[NV_PAPU_SECTL] == 7, "SECTL %08X under a pause", d.regs[NV_PAPU_SECTL]);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_LIST_PROCESSING, 1, 4);
    CHECK(mcpx_apu_vp_frame(&d, s_bins) && s_walked == 3, "a resumed list was not walked");
    CHECK(fe_trapped(&d), "a resumed list did not trap");
    mcpx_apu_vp_write(&d, NV1BA0_PIO_LIST_PROCESSING, 0, 4);
    CHECK(mcpx_apu_seq_on(&d), "the pause ran while trapped");
    d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;     /* not yet drained */
    CHECK(!mcpx_apu_vp_frame(&d, s_bins) && s_walked == 3,
          "the list was walked ahead of the pause behind the trap");
    d.regs[NV_PAPU_SECTL] |= NV_PAPU_SECTL_XCNTMODE_ON;
    CHECK(mcpx_apu_vp_frame(&d, s_bins) && s_walked == 6, "a pause outlived SECTL's start");
    s_walk_hook = NULL;
}

static HANDLE s_pause_start, s_pause_done;
static bool s_done_during_walk;

static DWORD WINAPI pause_lists(LPVOID arg)
{
    WaitForSingleObject(s_pause_start, INFINITE);
    mcpx_apu_vp_write(arg, NV1BA0_PIO_LIST_PROCESSING, 0, 4);
    SetEvent(s_pause_done);
    return 0;
}

static void pause_at_0x17(MCPXAPUState *d, unsigned v)
{
    if (v != 0x17)
        return;
    SetEvent(s_pause_start);
    while (mcpx_apu_seq_on(d))
        SwitchToThread();
    s_done_during_walk = WaitForSingleObject(s_pause_done, 50) == WAIT_OBJECT_0;
}

/* The title's pause returns only when the walk under way has ended, and that
 * walk traps on nothing. */
static void a_pause_waits_for_the_walk(void)
{
    static MCPXAPUState d;
    HANDLE t;

    three_idle_voices(&d);
    s_pause_start = CreateEvent(NULL, TRUE, FALSE, NULL);
    s_pause_done = CreateEvent(NULL, TRUE, FALSE, NULL);
    t = CreateThread(NULL, 0, pause_lists, &d, 0, NULL);
    s_walk_hook = pause_at_0x17;
    mcpx_apu_vp_frame(&d, s_bins);
    s_walk_hook = NULL;
    CHECK(!s_done_during_walk, "the pause was over with the walk still in the lists");
    CHECK(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0, "the pause never returned");
    CHECK(!fe_trapped(&d), "the walk trapped after the pause");
    CloseHandle(t);
    CloseHandle(s_pause_start);
    CloseHandle(s_pause_done);
}

/* A sync behind a trap is done once the methods before it have run. */
static void a_sync_waits_behind_a_trap(void)
{
    static MCPXAPUState d;
    uint8_t *status;

    three_idle_voices(&d);
    status = &s_ram[NOTIFIER_BASE + 15];
    *status = 0x80;
    d.regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
    mcpx_apu_vp_write(&d, NV1BA0_PIO_LIST_PROCESSING, 0, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SYNC, NV1BA0_PIO_SYNC_NOTIFY, 4);
    CHECK(*status == 0x80, "the sync ran while trapped");
    d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;
    mcpx_apu_fe_resumed(&d);
    CHECK(*status == NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS && !mcpx_apu_seq_on(&d),
          "the sync was not done after the resume");
    CHECK(!d.set_irq && !d.regs[NV_PAPU_ISTS], "the sync raised an interrupt");
}

static float step_amplitude(MCPXAPUState *d, uint16_t v)
{
    return voice_step_envelope(
        d, v, NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENVA,
        NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE,
        NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_EALVL,
        NV_PAVS_VOICE_CUR_ECNT_EACOUNT, NV_PAVS_VOICE_PAR_STATE_EACUR);
}

/* Decay and release both fall as exp(-t / (2 rate)), t in frames: decay from
 * full, release from the level held, over rate * 16 frames and one more. */
static void decay_and_release_match_console(void)
{
    static MCPXAPUState d;
    const uint16_t v = 100;
    float level = 0.0f, held = 128.0f / 255.0f * expf(-1.0f);
    int frames;

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    set_voice_reg(v, NV_PAVS_VOICE_CFG_ENVA, 32);
    set_voice_reg(v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE |
                  (NV_PAVS_VOICE_PAR_STATE_EFCUR_DECAY << 28));
    set_voice_reg(v, NV_PAVS_VOICE_CUR_ECNT, 32 * 16);
    for (int t = 0; t <= 64; t++) level = step_amplitude(&d, v);
    CHECK(fabsf(level - expf(-1.0f)) < 0.002f, "decay at frame 64 is %f, expected %f",
          level, expf(-1.0f));

    set_voice_reg(v, NV_PAVS_VOICE_TAR_LFO_ENV, 16);
    set_voice_reg(v, NV_PAVS_VOICE_PAR_OFFSET, 0x80u << 24);
    set_voice_reg(v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE |
                  (NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE << 28));
    set_voice_reg(v, NV_PAVS_VOICE_CUR_ECNT, 16 * 16);
    for (int t = 0; t <= 32; t++) level = step_amplitude(&d, v);
    CHECK(fabsf(level - held) < 0.002f, "release at frame 32 is %f, expected %f", level, held);
    for (frames = 33; frames < 1000 &&
         voice_get_mask(&d, v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_EACUR) ==
             NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE; frames++)
        step_amplitude(&d, v);
    CHECK(frames == 16 * 16 + 1, "release ended after %d frames, expected %d",
          frames, 16 * 16 + 1);
}

/* Halfway between two samples the kernel's weights are -5, 49, -245, 1225,
 * 1225, -245, 49, -5 over 2048; an impulse at half speed comes out as them. */
static void resampler_matches_console(void)
{
    static const float half[8] = { -5, 49, -245, 1225, 1225, -245, 49, -5 };
    float w[8], hist[2][8], pos = 5.0f, src[16][2], out[16][2];
    int n;

    lagrange8_weights(0.5f, w);
    for (int k = 0; k < 8; k++)
        CHECK(fabsf(w[k] - half[k] / 2048.0f) < 1e-6f, "halfway weight %d is %f", k, w[k]);
    memset(hist, 0, sizeof(hist));
    memset(src, 0, sizeof(src));
    src[0][0] = src[0][1] = 1.0f;
    n = resample_run(hist, &pos, (const float (*)[2])src, 9, out, 9, 0.5f, 2, 0);
    CHECK(n == 9, "%d outputs from 9 samples, expected 9", n);
    for (int i = 0; i < n; i++) {
        float expect = (i & 1) ? half[3 - i / 2] / 2048.0f : (i == 0 ? 1.0f : 0.0f);
        CHECK(fabsf(out[i][0] - expect) < 1e-6f && out[i][1] == out[i][0],
              "output %d is %f, expected %f", i, out[i][0], expect);
    }
    CHECK(pos == 0.5f, "position %f after the run, expected 0.5", pos);
    n = resample_run(hist, &pos, (const float (*)[2])src, 0, out, 2, 0.5f, 2, 0);
    CHECK(n == 1, "%d outputs with the source run out, expected 1", n);
}

static void pitch_stops_at_console_ceiling(void)
{
    vp_fast_init();
    CHECK(fabsf(vp_rate(9, 4096.0f) - 0.5f) < 1e-6f, "an octave up is not 2");
    CHECK(fabsf(vp_rate(9, -4096.0f) - 2.0f) < 1e-5f, "an octave down is not 1/2");
    CHECK(fabsf(vp_rate(9, 32767.0f) - 1.0f / 3.8125f) < 1e-6f,
          "the highest pitch's rate is %f", vp_rate(9, 32767.0f));
}

/* A 3D voice in filter mode 3 (I3DL2 only) with poles 0.5 (direct, FCB low
 * word) and 0.25 (reflected, high word), fed a 12 kHz sine: the HRTF submix
 * (slot 0, an identity HRTF) carries the direct path, |H| = (1 - a) /
 * sqrt(1 + a^2) at a quarter of the rate, and the send in slot 4 (bin 10)
 * the reflected path, mono. */
static void i3dl2_filters_both_paths(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    const uint16_t v = 0;
    HrtfFilter *hrtf;
    double sd = 0.0, sr = 0.0;
    int n = 0, count = 0;
    float want_d = 0.5f / sqrtf(1.25f), want_r = 0.75f / sqrtf(1.0625f), got_d, got_r;

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    memset(mixbins, 0, sizeof(mixbins));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d.vp.hrtf_submix[0] = 6;
    d.vp.hrtf_submix[1] = 8;
    d.vp.hrtf_submix[2] = 7;
    d.vp.hrtf_submix[3] = 9;
    set_voice_reg(v, NV_PAVS_VOICE_CFG_FMT,
                  NV_PAVS_VOICE_CFG_FMT_MULTIPASS | (20u << 16));
    set_voice_reg(v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    set_voice_reg(v, NV_PAVS_VOICE_CFG_HRTF_TARGET, 0);
    set_voice_reg(v, NV_PAVS_VOICE_CFG_VBIN, 10u << 21);             /* V4BIN = 10 */
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLA, 0xFFFFFFFFu & ~NV_PAVS_VOICE_TAR_VOLA_VOLUME0);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLB, 0xFFFFFFFFu);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFFu & ~NV_PAVS_VOICE_TAR_VOLC_VOLUME4);
    set_voice_reg(v, NV_PAVS_VOICE_CFG_MISC, 3u << 16);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_FCB, 0x4000u << 16 | 0x8000u);
    hrtf = &d.vp.filters[v].hrtf;
    hrtf->ch[0].hrir_coeff_cur[0] = hrtf->ch[0].hrir_coeff_tar[0] = 1.0f;
    hrtf->ch[1].hrir_coeff_cur[0] = hrtf->ch[1].hrir_coeff_tar[0] = 1.0f;

    for (int f = 0; f < 200; f++) {
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++, n++)
            mixbins[20][i] = 0.25f * sinf(1.5707963f * n);
        memset(mixbins[6], 0, sizeof(mixbins[6]));
        memset(mixbins[10], 0, sizeof(mixbins[10]));
        voice_process(&d, mixbins, d.vp.sample_buf, v, 0);
        if (f >= 100)
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++, count++) {
                sd += (double)mixbins[6][i] * mixbins[6][i];
                sr += (double)mixbins[10][i] * mixbins[10][i];
            }
    }
    got_d = (float)sqrt(sd / count) * 1.4142136f / 0.25f;
    got_r = (float)sqrt(sr / count) * 1.4142136f / 0.25f;
    CHECK(fabsf(got_d - want_d) < 0.03f, "I3DL2 direct path gain %f, expected %f", got_d, want_d);
    CHECK(fabsf(got_r - want_r) < 0.03f, "I3DL2 reflected path gain %f, expected %f", got_r, want_r);
}

/* An entry whose near ear has twice the taps of its far ear (a source to the
 * left): fed a steady 1.0, the left ear must stay four times the right, both
 * at the one HRTF scale. */
static void hrtf_keeps_the_level_between_the_ears(void)
{
    static HrtfFilter f;
    float h[2][HRTF_NUM_TAPS] = { { 0 } };
    float in[HRTF_SAMPLES_PER_FRAME][2], out[HRTF_SAMPLES_PER_FRAME][2];

    h[0][0] = 1.0f; h[0][1] = 1.0f;     /* near ear: gain 2 */
    h[1][0] = 0.5f;                     /* far ear: gain 0.5 */
    hrtf_filter_init(&f);
    hrtf_filter_set_target_params(&f, h, 0.0f);
    for (int i = 0; i < HRTF_SAMPLES_PER_FRAME; i++)
        in[i][0] = in[i][1] = 1.0f;
    for (int n = 0; n < 200; n++)
        hrtf_filter_process(&f, in, out);
    CHECK(fabsf(out[31][0] - 2.0f * HRTF_COEFF_SCALE) < 1e-3f,
          "near ear %f, expected %f", out[31][0], 2.0f * HRTF_COEFF_SCALE);
    CHECK(fabsf(out[31][1] - 0.5f * HRTF_COEFF_SCALE) < 1e-3f,
          "far ear %f, expected %f", out[31][1], 0.5f * HRTF_COEFF_SCALE);
}

/* Voice 100, a mono 2D multipass voice reading mixbin 20, with filter mode
 * `fmode`, coefficients `fca` and `fcb` and EQ width code `qcode`, fed a
 * 0.25 sine at `freq` Hz for 300 frames: its settled peak in bin 1, relative
 * to the input. */
static float filter_gain_at(unsigned fmode, uint32_t fca, uint32_t fcb,
                            unsigned qcode, float freq)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    const uint16_t v = 100;
    float peak = 0.0f;
    int n = 0;

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    memset(mixbins, 0, sizeof(mixbins));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    set_voice_reg(v, NV_PAVS_VOICE_CFG_FMT,
                  NV_PAVS_VOICE_CFG_FMT_MULTIPASS | (20u << 16));
    set_voice_reg(v, NV_PAVS_VOICE_PAR_STATE,
                  NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    set_voice_reg(v, NV_PAVS_VOICE_CFG_VBIN, 1);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLA,
                  0xFFFFFFFFu & ~NV_PAVS_VOICE_TAR_VOLA_VOLUME0);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLB, 0xFFFFFFFFu);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFFu);
    set_voice_reg(v, NV_PAVS_VOICE_CFG_MISC, (fmode << 16) | (qcode << 18));
    set_voice_reg(v, NV_PAVS_VOICE_TAR_FCA, fca);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_FCB, fcb);
    for (int f = 0; f < 300; f++) {
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++, n++)
            mixbins[20][i] = 0.25f * sinf(6.2831853f * freq * n / 48000.0f);
        memset(mixbins[1], 0, sizeof(mixbins[1]));
        voice_process(&d, mixbins, d.vp.sample_buf, v, 0);
        if (f >= 250)
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
                peak = fmaxf(peak, fabsf(mixbins[1][i]));
    }
    return peak / 0.25f;
}

static float peq_gain_at(uint32_t fcb, unsigned qcode, float freq)
{
    return filter_gain_at(2, 0, fcb, qcode, freq);
}

/* The centre code DirectSound computes for `freq`: 4096 * log2(2 sin(pi f / fs)). */
static uint32_t peq_centre(float freq)
{
    return (uint32_t)(int32_t)lrintf(
        4096.0f * log2f(2.0f * sinf(3.14159265f * freq / 48000.0f))) & 0xFFFF;
}

/* DLS2 (filter mode 1): FCA low word the cutoff (the same octave code),
 * high word the resonance 0x8000 * 10^(-dB/20). DLS2 defines the lowpass at
 * 0 dB below the cutoff and the resonance as its gain at the cutoff. */
static void dls2_lowpass_keeps_its_passband(void)
{
    const uint32_t c = peq_centre(450.0f);
    const uint32_t res0 = 0x8000u, res12 = 0x2026u;    /* 0 dB, +12 dB */
    float g;

    g = filter_gain_at(1, res0 << 16 | c, 0, 0, 100.0f);
    CHECK(fabsf(g - 1.0f) < 0.05f, "no resonance, 100 Hz under a 450 Hz cutoff: %f, expected 1", g);
    g = filter_gain_at(1, res0 << 16 | c, 0, 0, 3600.0f);
    CHECK(g < 0.03f, "no resonance, three octaves above the cutoff: %f, expected < 0.03", g);
    g = filter_gain_at(1, res12 << 16 | c, 0, 0, 100.0f);
    CHECK(fabsf(g - 1.0f) < 0.1f, "+12 dB resonance, 100 Hz: %f, expected about 1", g);
    g = filter_gain_at(1, res12 << 16 | c, 0, 0, 450.0f);
    CHECK(g > 3.4f && g < 4.6f, "+12 dB resonance at the cutoff: %f, expected about 4", g);
}

static void peq_band_follows_the_documented_fields(void)
{
    const uint32_t c = peq_centre(1000.0f);
    float g;

    g = peq_gain_at(0x2000u << 16 | c, 0, 1000.0f);
    CHECK(fabsf(g - 2.0f) < 0.06f, "gain 0x2000 at the centre: %f, expected 2", g);
    g = peq_gain_at(0x2000u << 16 | c, 0, 8000.0f);
    CHECK(g < 1.1f, "gain 0x2000 three octaves above the centre: %f, expected near 1", g);
    /* Width code 0 is the narrowest (Q 1), 7 the widest (Q 1/128). */
    CHECK(peq_gain_at(0x2000u << 16 | c, 1, 2000.0f) >
              peq_gain_at(0x2000u << 16 | c, 0, 2000.0f) + 0.1f,
          "width code 1 is not wider than code 0");
    g = peq_gain_at(0x2000u << 16 | c, 7, 4000.0f);
    CHECK(g > 1.8f, "width code 7 two octaves away: %f, expected near 2", g);
    g = peq_gain_at(0x2000u << 16 | c, 7, 250.0f);
    CHECK(g > 1.8f, "width code 7 two octaves below: %f, expected near 2", g);
    /* One scale for both: -8192 (a full cut) to 32767. */
    g = peq_gain_at(0x6000u << 16 | c, 0, 1000.0f);
    CHECK(fabsf(g - 4.0f) < 0.1f, "gain 0x6000 at the centre: %f, expected 4", g);
    /* Cuts run from none at 0xC000 to the deepest at 0xDFFF. */
    g = peq_gain_at(0xC000u << 16 | c, 0, 1000.0f);
    CHECK(fabsf(g - 1.0f) < 0.03f, "gain 0xC000 at the centre: %f, expected 1", g);
    g = peq_gain_at(0xDFFFu << 16 | c, 0, 1000.0f);
    CHECK(g < 0.05f, "gain 0xDFFF at the centre: %f, expected a deep cut", g);
}

/* RECOMP_APU_HWMIX: a voice the host mixer takes is not rendered into the
 * bins; the VP stores the play offset the back end reports and turns the
 * voice off at the end it reports. A voice it gives back is rendered. */
static struct {
    int calls, take, end;
    ApuHwVoiceIn in;
    uint32_t ba;
    bool restart;
} s_hw;

static int fake_hw_voice(const ApuHwVoiceIn *in, uint32_t ba, bool restart,
                         const ApuHwVoiceIo *io, uint32_t *cbo, bool *ended)
{
    int16_t first;
    s_hw.calls++;
    s_hw.in = *in;
    s_hw.ba = ba;
    s_hw.restart = restart;
    io->read(io->ctx, ba, &first, 2);
    CHECK(first == 0x2000, "the back end read %d at BA, expected 0x2000", first);
    if (!s_hw.take)
        return 0;
    *cbo = 7;
    *ended = s_hw.end != 0;
    return 1;
}

static void fake_hw_frame_end(void) {}

static const ApuHwMixOps s_fake_hw = { fake_hw_voice, NULL, fake_hw_frame_end };

static void hwmix_voice_leaves_the_software_mix(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    const uint16_t v = 100;
    uint32_t sge[2] = { DATA_BASE, 0 };
    float sum;

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    memset(&s_hw, 0, sizeof(s_hw));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d.regs[NV_PAPU_VPSGEADDR] = SGE_BASE;
    memcpy(s_ram + SGE_BASE, sge, sizeof(sge));
    for (int i = 0; i < 256; i++) {
        int16_t x = 0x2000;
        memcpy(s_ram + DATA_BASE + 2 * i, &x, 2);
    }
    /* Mono 16-bit PCM, one sample per block, looping over 256 frames. */
    set_voice_reg(v, NV_PAVS_VOICE_CFG_FMT,
                  (NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 << 30) |
                  (NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16 << 28) |
                  NV_PAVS_VOICE_CFG_FMT_LOOP);
    set_voice_reg(v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    set_voice_reg(v, NV_PAVS_VOICE_PAR_NEXT, 255);                /* EBO */
    set_voice_reg(v, NV_PAVS_VOICE_CFG_VBIN, 1u << 5);            /* V0 -> 0, V1 -> 1 */
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLA,
                  0xFFFFFFFFu & ~(NV_PAVS_VOICE_TAR_VOLA_VOLUME0 |
                                  NV_PAVS_VOICE_TAR_VOLA_VOLUME1));
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLB, 0xFFFFFFFFu);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFFu);

    g_apu_hwmix = &s_fake_hw;
    s_hw.take = 1;
    voice_process(&d, mixbins, d.vp.sample_buf, v, 0);
    CHECK(s_hw.calls == 1, "the back end was asked %d times, expected once", s_hw.calls);
    CHECK(s_hw.restart, "the first frame after VOICE_ON is not a restart");
    CHECK(s_hw.ba == 0, "BA %u, expected 0", s_hw.ba);
    CHECK(s_hw.in.ebo == 255 && s_hw.in.cbo == 0 && s_hw.in.voice == v,
          "voice %u cbo %u ebo %u", s_hw.in.voice, s_hw.in.cbo, s_hw.in.ebo);
    CHECK(s_hw.in.bin[0] == 0 && s_hw.in.bin[1] == 1 && s_hw.in.vol[0] == 0 &&
          s_hw.in.vol[1] == 0 && s_hw.in.vol[2] == 0xFFF,
          "routing bins %u/%u vols %u/%u/%u", s_hw.in.bin[0], s_hw.in.bin[1],
          s_hw.in.vol[0], s_hw.in.vol[1], s_hw.in.vol[2]);
    CHECK(fabsf(s_hw.in.rate - 1.0f) < 1e-6f && s_hw.in.ea == 1.0f,
          "rate %f ea %f", s_hw.in.rate, s_hw.in.ea);
    sum = 0.0f;
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        sum += fabsf(mixbins[0][i]) + fabsf(mixbins[1][i]);
    CHECK(sum == 0.0f, "a voice on the host mixer was also mixed in software (%f)", sum);
    CHECK(voice_get_mask(&d, v, NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_CBO) == 7,
          "CBO is not the back end's play offset");

    voice_process(&d, mixbins, d.vp.sample_buf, v, 0);
    CHECK(!s_hw.restart, "a playing voice was reported as restarted");

    /* The back end reports the end: the voice goes off as at its own end. */
    s_hw.end = 1;
    voice_process(&d, mixbins, d.vp.sample_buf, v, 0);
    CHECK(!voice_get_mask(&d, v, NV_PAVS_VOICE_PAR_STATE,
                          NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE),
          "the voice is still active after the back end reported its end");

    /* Given back: rendered in software again, from the stored offset. */
    set_voice_reg(v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    s_hw.take = 0;
    s_hw.end = 0;
    voice_process(&d, mixbins, d.vp.sample_buf, v, 0);
    sum = 0.0f;
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        sum += mixbins[0][i];
    CHECK(sum > 0.0f, "a voice the back end gave back was not mixed in software");
    g_apu_hwmix = NULL;
}

/* Four lowpassed mono ADPCM voices mixed at a VP_FAST level, over blocks that
 * change under the voice halfway (a kept block must not outlive its bytes). */
static void fast_run(int level, float *out, int frames)
{
    static MCPXAPUState d;
    static float mix[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    static float buf[NUM_SAMPLES_PER_FRAME][2];

    if (s_vp_fast < 0) vp_fast_init();
    s_vp_fast = level;
    setup_adpcm_voice(&d, 1);
    for (uint32_t i = 0; i < 0x2000u; i++)
        s_ram[DATA_BASE + i] = (uint8_t)(i * 37u + 11u + (i >> 7));
    for (uint32_t v = 100; v < 104; v++) {
        set_voice_reg((uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                      (NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM << 30) |
                      NV_PAVS_VOICE_CFG_FMT_LOOP);
        set_voice_reg((uint16_t)v, NV_PAVS_VOICE_PAR_NEXT, 0x1000);
        set_voice_reg((uint16_t)v, NV_PAVS_VOICE_CUR_PSL_START, (v - 100) * 36u * 7u);
        set_voice_reg((uint16_t)v, NV_PAVS_VOICE_PAR_STATE,
                      NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE | (3u << 24) | (3u << 28));
        set_voice_reg((uint16_t)v, NV_PAVS_VOICE_CFG_MISC, 1u << 16);
        set_voice_reg((uint16_t)v, NV_PAVS_VOICE_TAR_FCA,
                      0x80000000u | (uint16_t)(-8000 - (int)v * 5));
        set_voice_reg((uint16_t)v, NV_PAVS_VOICE_TAR_VOLA, 0x12301230u);
        set_voice_reg((uint16_t)v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                      (uint32_t)(uint16_t)(-2048 + (int)v) << 16);
    }
    vp_voice_pages(&d);
    for (int n = 0; n < frames; n++) {
        if (n == frames / 2)
            for (uint32_t i = 0; i < 0x2000u; i++)
                s_ram[DATA_BASE + i] ^= (uint8_t)(i * 5u);
        memset(mix, 0, sizeof mix);
        for (uint16_t v = 100; v < 104; v++)
            voice_process(&d, mix, buf, v, 0);
        memcpy(out + n * NUM_SAMPLES_PER_FRAME, mix[0], sizeof mix[0]);
    }
    s_vpage_base = 0xFFFFFFFFu;
    s_vp_fast = -1;
}

static void fast_level_two_mixes_the_same(void)
{
    enum { FRAMES = 400 };
    static float a[FRAMES * NUM_SAMPLES_PER_FRAME], b[FRAMES * NUM_SAMPLES_PER_FRAME];
    float peak = 0.0f, diff = 0.0f;

    fast_run(1, a, FRAMES);
    fast_run(2, b, FRAMES);
    for (int i = 0; i < FRAMES * NUM_SAMPLES_PER_FRAME; i++) {
        peak = fmaxf(peak, fabsf(a[i]));
        diff = fmaxf(diff, fabsf(a[i] - b[i]));
    }
    CHECK(peak > 0.01f, "the voices are silent (%g)", peak);
    CHECK(diff <= peak * 1e-5f, "level 2 differs from level 1 by %g (peak %g)", diff, peak);
}

int main(void)
{
    s_ram = (uint8_t *)calloc(1, RAM_SIZE);
    if (!s_ram) return 2;

    voice_lock_waits_only_for_its_voice();
    adpcm_wide_block_decodes();
    adpcm_whole_field_fits();
    gain_ramps_across_a_frame();
    mono_hrtf_keeps_binaural_channels();
    voice_fields_survive_concurrent_writes();
    idle_traps_take_turns();
    fe_methods_wait_while_trapped();
    self_linked_voice_ends_the_walk();
    voice_taken_out_during_the_walk_loses_none();
    pio_free_counts_waiting_methods();
    pio_free_wait_runs_the_interrupt();
    voice_started_behind_a_trap_loses_none();
    starting_voice_is_not_idle();
    paused_lists_are_not_walked();
    a_pause_waits_for_the_walk();
    a_sync_waits_behind_a_trap();
    decay_and_release_match_console();
    resampler_matches_console();
    pitch_stops_at_console_ceiling();
    ssl_empty_list_passes_on();
    hrtf_keeps_the_level_between_the_ears();
    i3dl2_filters_both_paths();
    peq_band_follows_the_documented_fields();
    dls2_lowpass_keeps_its_passband();
    hwmix_voice_leaves_the_software_mix();
    fast_level_two_mixes_the_same();

    free(s_ram);
    if (s_failures) {
        fprintf(stderr, "%d check(s) failed\n", s_failures);
        return 1;
    }
    puts("PASS: every ADPCM block count the descriptor can name decodes, "
         "VOICE_LOCK waits only for its own voice, and volume "
         "changes ramp across a frame; mono HRTF keeps both output channels "
         "and the level between the ears; I3DL2 filters the direct and "
         "reflected paths; "
         "voice fields survive concurrent writes; "
         "idle-voice traps take turns; "
         "a stream voice passes through an empty segment list; "
         "the parametric EQ follows its documented centre, gain and width; "
         "the DLS2 lowpass keeps 0 dB below its cutoff and its resonance at it; a voice on the host mixer leaves the software mix; "
         "methods wait behind a trap and PIO_FREE counts them; list pauses and "
         "syncs hold; envelopes, resampler and pitch ceiling follow the console.");
    return 0;
}
