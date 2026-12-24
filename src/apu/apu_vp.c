/*
 * MCPX APU Voice Processor - Standalone extraction from xemu
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2018-2019 Jannik Vogel
 * Copyright (c) 2019-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include <time.h>
#include "apu_state.h"
#include "apu.h"
#include "fpconv.h"
#include "apu_hwmix.h"

/* #define DEBUG_MCPX */

#ifdef DEBUG_MCPX
#define DPRINTF(fmt, ...) fprintf(stderr, fmt, ## __VA_ARGS__)
#else
#define DPRINTF(fmt, ...) do { } while (0)
#endif

/* RECOMP_APU_SSL_ADVANCE=1: a stream voice passes through an empty segment
 * list to the other one, and a list it has played is empty until the title
 * writes it again.
 *
 * xemu leaves a stream voice whose next list is empty on that list for good,
 * repeating its done notification every frame, and replays a finished list
 * the title has not refilled yet. DirectSound (XDK 5849) refills the list
 * that just finished and expects the voice to go on through an empty one:
 * starved for a moment, it puts the next packet in the other list. Under
 * xemu's rule that packet waited behind the empty list, was played after
 * later segments or replayed, and DirectSound's lists stayed out of step
 * with the voice for the rest of the stream. Burnout 3's attract-mode
 * trailer then dropped 15-40 ms at every packet (every 0.8-1.5 s) from the
 * first starved moment to the end of the movie. With this the stream misses
 * one frame or a few and carries on. Off by default: one title so far. */
static int s_ssl_advance = -1;

static bool apu_ssl_advance(void)
{
    if (s_ssl_advance < 0) {
        const char *e = getenv("RECOMP_APU_SSL_ADVANCE");
        s_ssl_advance = e && *e && strcmp(e, "0");
    }
    return s_ssl_advance != 0;
}

/* ============================================================
 * Voice list register table
 * ============================================================ */

static const struct {
    hwaddr top, current, next;
} voice_list_regs[] = {
    { NV_PAPU_TVL2D, NV_PAPU_CVL2D, NV_PAPU_NVL2D }, /* 2D */
    { NV_PAPU_TVL3D, NV_PAPU_CVL3D, NV_PAPU_NVL3D }, /* 3D */
    { NV_PAPU_TVLMP, NV_PAPU_CVLMP, NV_PAPU_NVLMP }, /* MP */
};

/* ============================================================
 * Notify status helper
 * ============================================================ */

static void set_notify_status(MCPXAPUState *d, uint32_t v, int notifier,
                              int status)
{
    hwaddr notify_offset = d->regs[NV_PAPU_FENADDR];
    notify_offset += 16 * (MCPX_HW_NOTIFIER_BASE_OFFSET +
                           v * MCPX_HW_NOTIFIER_COUNT + notifier);
    notify_offset += 15;

    stb_phys(address_space_memory, notify_offset, (uint8_t)status);
    stb_phys(address_space_memory, notify_offset - 1, 1);

    qatomic_or(&d->regs[NV_PAPU_ISTS],
               NV_PAPU_ISTS_FEVINTSTS | NV_PAPU_ISTS_FENINTSTS);
    d->set_irq = true;
}

/* ============================================================
 * Filter helpers
 * ============================================================ */

static void voice_reset_filters(MCPXAPUState *d, uint16_t v)
{
    assert(v < MCPX_HW_MAX_VOICES);
    memset(&d->vp.filters[v].svf, 0, sizeof(d->vp.filters[v].svf));
    d->vp.filters[v].peq_s1 = d->vp.filters[v].peq_s2 = 0.0f;
    d->vp.filters[v].i3dl2_d = d->vp.filters[v].i3dl2_r = 0.0f;
    d->vp.filters[v].gain_valid = false;     /* a new voice starts at its level */
    hrtf_filter_clear_history(&d->vp.filters[v].hrtf);
    if (d->vp.filters[v].resampler) {
        src_reset(d->vp.filters[v].resampler);
    }
    d->vp.filters[v].rs_have = 0;
    d->vp.filters[v].rs_pos = 0.0f;
}

static bool voice_should_mute(uint16_t v)
{
    bool m = (g_dbg_voice_monitor >= 0) && (v != g_dbg_voice_monitor);
    return m || mcpx_apu_debug_is_muted(v);
}

/* ============================================================
 * Utility functions
 * ============================================================ */

static float clampf(float v, float mn, float mx)
{
    if (v < mn) return mn;
    if (v > mx) return mx;
    return v;
}

static float attenuate_calc(uint16_t vol)
{
    vol &= 0xFFF;
    return (vol == 0xFFF) ? 0.0f : powf(10.0f, vol / (64.0f * -20.0f));
}

/* RECOMP_APU_VP_FAST=0 turns off what follows (on by default; the results
 * are the same either way). A voice frame asked powf for each of its eight
 * bins and for its pitch, and mixed every bin, also those at 0xFFF (silent):
 * on a CPU without fast float (an Athlon XP, x87) that was a large part of
 * the voice processor's time. Now the attenuation comes from a table made
 * with the same expression, the pitch's powf is kept while its argument does
 * not change, and a bin silent at both ends of the frame is not mixed
 * (adding 0 * sample changes nothing).
 *
 * Level 2 (the default; 1 is the above alone): an ADPCM block is decoded once
 * while its bytes stay the same, not again for every frame that reads from
 * it; the lowpass coefficient's powf is kept like the pitch's; a mono voice's
 * lowpass runs once, with its state in locals and without the peak
 * statistics; the bin mix is four samples at a time (SSE). */
static int s_vp_fast = -1;
static float s_atten[4096];

static void vp_fast_init(void)
{
    const char *e = getenv("RECOMP_APU_VP_FAST");
    s_vp_fast = e && e[0] >= '0' && e[0] <= '2' ? e[0] - '0' : 2;
    for (unsigned i = 0; i < 4096; i++)
        s_atten[i] = attenuate_calc((uint16_t)i);
}

static float attenuate(uint16_t vol)
{
    return s_vp_fast > 0 ? s_atten[vol & 0xFFF] : attenuate_calc(vol);
}

/* 1 / 2^(x / 4096), the last argument and result kept per voice. */
static float vp_rate(uint16_t v, float x)
{
    static float last_x[MCPX_HW_MAX_VOICES], last_r[MCPX_HW_MAX_VOICES];
    static uint8_t have[MCPX_HW_MAX_VOICES];
    float r;
    if (s_vp_fast > 0 && have[v] && last_x[v] == x)
        return last_r[v];
    /* A console's voice plays at most 3.8125 source samples per output. */
    r = 1.0f / fminf(powf(2.0f, x / 4096.0f), 3.8125f);
    last_x[v] = x;
    last_r[v] = r;
    have[v] = 1;
    return r;
}

/* The lowpass coefficient of a cutoff code, the last one kept per voice and
 * channel. */
static float vp_lowpass_fc(uint16_t v, int ch, int16_t fc)
{
    static int16_t last[MCPX_HW_MAX_VOICES][2];
    static float last_f[MCPX_HW_MAX_VOICES][2];
    static uint8_t have[MCPX_HW_MAX_VOICES][2];
    float f;
    if (s_vp_fast > 1 && have[v][ch] && last[v][ch] == fc)
        return last_f[v][ch];
    f = clampf(powf(2, fc / 4096.0f), 0.003906f, 1.0f);
    last[v][ch] = fc;
    last_f[v][ch] = f;
    have[v][ch] = 1;
    return f;
}

static inline float vp_flush(float x)
{
    return x < 1e-20f && x > -1e-20f ? 0.0f : x;    /* no denormals */
}

/* run_svf's lowpass over one channel of a frame, the state in locals. */
static void vp_lowpass(sv_filter *sv, float samples[][2], int ch)
{
    float f = sv->f, q = sv->q, h = sv->h, b = sv->b, l = sv->l;
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        float in = samples[i][ch];
        for (int r = 0; r < F_R; r++) {
            h = vp_flush(fminf(fmaxf(in - l - q * b, -1.0f), 1.0f));
            b = b + f * h;
            l = vp_flush(l + f * b);
            in = l;
        }
        samples[i][ch] = in;
    }
    sv->h = h;
    sv->b = vp_flush(b);
    sv->l = l;
    sv->n = l + h;
    sv->p = l - h;
}

#if defined(_M_IX86) || defined(_M_X64) || defined(__SSE__)
#include <xmmintrin.h>
#define VP_SSE 1
#endif

/* out[i] += (g0 + step * (i + 1)) * x[i], a frame. */
static void vp_mix_bin(float *out, const float *x, float g0, float step)
{
#ifdef VP_SSE
    __m128 k = _mm_setr_ps(1.0f, 2.0f, 3.0f, 4.0f);
    const __m128 four = _mm_set1_ps(4.0f), vg = _mm_set1_ps(g0), vs = _mm_set1_ps(step);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i += 4) {
        __m128 g = _mm_add_ps(vg, _mm_mul_ps(vs, k));
        _mm_storeu_ps(out + i, _mm_add_ps(_mm_loadu_ps(out + i),
                                          _mm_mul_ps(g, _mm_loadu_ps(x + i))));
        k = _mm_add_ps(k, four);
    }
#else
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        out[i] += (g0 + step * (i + 1)) * x[i];
#endif
}

/* ============================================================
 * Voice register accessors (read/write voice struct in RAM)
 * ============================================================ */

/* The host pages of the voice array (RECOMP_APU_VP_FAST=2), resolved anew at
 * every VP frame: a voice frame reads some forty fields, and each resolved
 * its guest address. NULL where the page does not resolve as a whole. */
#define VP_VOICE_PAGES (MCPX_HW_MAX_VOICES * NV_PAVS_SIZE / 0x1000u + 1u)
static uint8_t *volatile s_vpage[VP_VOICE_PAGES];
static volatile uint32_t s_vpage_base = 0xFFFFFFFFu;

static void vp_voice_pages(MCPXAPUState *d)
{
    uint32_t base = d->regs[NV_PAPU_VPVADDR];
    if (s_vp_fast < 2)
        return;
    s_vpage_base = 0xFFFFFFFFu;
    if (!base)
        return;
    for (uint32_t i = 0; i < VP_VOICE_PAGES; i++)
        s_vpage[i] = mcpx_apu_phys_page((base & ~0xFFFu) + i * 0x1000u);
    s_vpage_base = base;
}

static uint32_t voice_get_mask(MCPXAPUState *d, uint16_t voice_handle,
                               hwaddr offset, uint32_t mask)
{
    if (s_vpage_base == d->regs[NV_PAPU_VPVADDR]) {
        uint32_t o = (uint32_t)(d->regs[NV_PAPU_VPVADDR] & 0xFFFu)
                   + voice_handle * NV_PAVS_SIZE + (uint32_t)offset;
        uint8_t *pg = o >> 12 < VP_VOICE_PAGES ? s_vpage[o >> 12] : NULL;
        if (pg)
            return (*(volatile uint32_t *)(pg + (o & 0xFFFu)) & mask) >> ctz32(mask);
    }
    hwaddr voice = d->regs[NV_PAPU_VPVADDR] + voice_handle * NV_PAVS_SIZE;
    return (ldl_le_phys(address_space_memory, voice + offset) & mask) >>
           ctz32(mask);
}

/* Atomic per field. The frame thread writes a voice's envelope phase and
 * count while the title's methods (VOICE_OFF, PAUSE, RELEASE) arrive on its
 * own thread and write other fields of the same words. A plain read-modify-
 * write lost one of the two: a VOICE_OFF landing between the frame thread's
 * read and write of PAR_STATE came back active, so the voice played its
 * sample out before it went idle, and DirectSound's StopEx, which waits for
 * the idle-voice trap, waited with it (Burnout 3: 79-929 ms, about once in
 * 5000 stops, the game frozen meanwhile). */
static void voice_set_mask(MCPXAPUState *d, uint16_t voice_handle,
                           hwaddr offset, uint32_t mask, uint32_t val)
{
    hwaddr voice = d->regs[NV_PAPU_VPVADDR] + voice_handle * NV_PAVS_SIZE;
    volatile LONG *p = (volatile LONG *)mcpx_apu_phys(voice + offset);
    LONG old, upd;

    do {
        old = *p;
        upd = (LONG)(((uint32_t)old & ~mask) | ((val << ctz32(mask)) & mask));
    } while (InterlockedCompareExchange(p, upd, old) != old);
}

/* ============================================================
 * Voice off / lock
 * ============================================================ */

static void voice_off(MCPXAPUState *d, uint16_t v)
{
    voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                   NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 0);

    bool stream = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0;
    int notifier = MCPX_HW_NOTIFIER_SSLA_DONE;
    if (stream) {
        assert(v < MCPX_HW_MAX_VOICES);
        assert(d->vp.ssl[v].ssl_index <= 1);
        notifier += d->vp.ssl[v].ssl_index;
    }
    set_notify_status(d, v, notifier, NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
}

/* Per voice, as in xemu. A title's VOICE_LOCK arrives on its own thread while
 * the frame thread holds d->lock across every voice of a frame, so taking
 * d->lock here made each lock wait out the whole frame. The title only has to
 * wait while the voice processor is working on the voice it locks. */
static void voice_spin_lock(MCPXAPUState *d, uint16_t v)
{
    while (InterlockedCompareExchange(&d->vp.voice_spin[v], 1, 0))
        SwitchToThread();
}

static void voice_spin_unlock(MCPXAPUState *d, uint16_t v)
{
    InterlockedExchange(&d->vp.voice_spin[v], 0);
}

static void voice_lock(MCPXAPUState *d, uint16_t v, bool lock)
{
    assert(v < MCPX_HW_MAX_VOICES);
    voice_spin_lock(d, v);
    d->vp.voice_locked[v] = lock;
    voice_spin_unlock(d, v);
    qemu_cond_signal(&d->cond);
}

static bool is_voice_locked(MCPXAPUState *d, uint16_t v)
{
    assert(v < MCPX_HW_MAX_VOICES);
    return d->vp.voice_locked[v] != 0;
}

/* ============================================================
 * HRIR coefficient setter
 * ============================================================ */

static void set_hrir_coeff_tar(MCPXAPUState *d, int channel, int coeff_idx,
                               int8_t value)
{
    /* The taps are sign-magnitude bytes (bit 7 the sign, bits 0-6 the
     * magnitude / 128), not two's complement: read that way, a title's
     * impulse responses decay smoothly and the frontal ones are flat to
     * about 1 kHz and roll off above. Read as two's complement every
     * negative tap became -(128 - magnitude): the responses never decayed,
     * peaked near 1 kHz and kept the top octaves -- thin bass, a honk in
     * the mids and every high tone (an engine's whine) pushed forward.
     * RECOMP_APU_HRIR_SM=0 reads them as two's complement again. */
    static int sm = -1;
    if (sm < 0) {
        const char *e = getenv("RECOMP_APU_HRIR_SM");
        sm = !(e && e[0] == '0');
    }
    int entry = d->vp.hrtf.current_entry;
    float x = int8_to_float(value);
    if (sm && value < 0)
        x = -((uint8_t)value & 0x7F) / 128.0f;
    d->vp.hrtf.entries[entry].hrir[channel][coeff_idx] = x;
}

/* ============================================================
 * Front-End method dispatch
 * ============================================================ */

static void fe_method(MCPXAPUState *d, uint32_t method, uint32_t argument)
{
    unsigned int slot;
    unsigned int selected_handle, list;

    switch (method) {
    case NV1BA0_PIO_VOICE_LOCK:
        voice_lock(d, (uint16_t)d->regs[NV_PAPU_FECV], argument & 1);
        break;

    case NV1BA0_PIO_SET_ANTECEDENT_VOICE:
        d->regs[NV_PAPU_FEAV] = argument;
        break;

    case NV1BA0_PIO_VOICE_ON: {
        selected_handle = argument & NV1BA0_PIO_VOICE_ON_HANDLE;

        bool locked = is_voice_locked(d, (uint16_t)selected_handle);
        if (!locked) voice_lock(d, (uint16_t)selected_handle, true);

        /* Listed below, active only at the end: no idle voice meanwhile. */
        if (selected_handle < MCPX_HW_MAX_VOICES)
            d->vp.voice_starting[selected_handle] = 1;
        list = GET_MASK(d->regs[NV_PAPU_FEAV], NV_PAPU_FEAV_LST);
        if (list != NV1BA0_PIO_SET_ANTECEDENT_VOICE_LIST_INHERIT) {
            unsigned int top_reg = voice_list_regs[list - 1].top;
            voice_set_mask(d, (uint16_t)selected_handle,
                           NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           d->regs[top_reg]);
            d->regs[top_reg] = selected_handle;
        } else {
            unsigned int antecedent_voice =
                GET_MASK(d->regs[NV_PAPU_FEAV], NV_PAPU_FEAV_VALUE);
            assert(antecedent_voice != 0xFFFF);

            uint32_t next_handle = voice_get_mask(
                d, (uint16_t)antecedent_voice, NV_PAVS_VOICE_TAR_PITCH_LINK,
                NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
            voice_set_mask(d, (uint16_t)selected_handle,
                           NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           next_handle);
            voice_set_mask(d, (uint16_t)antecedent_voice,
                           NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           selected_handle);
        }

        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_OFFSET,
                       NV_PAVS_VOICE_PAR_OFFSET_CBO, 0);
        d->vp.ssl[selected_handle].ssl_seg = 0;
        d->vp.ssl[selected_handle].ssl_index = 0;

        unsigned int ea_start = GET_MASK(argument, NV1BA0_PIO_VOICE_ON_ENVA);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EACUR, ea_start);
        if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY) {
            uint16_t delay_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENV0_EA_DELAYTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, delay_time * 16);
        } else if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK) {
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, 0);
        } else if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD) {
            uint16_t hold_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENVA, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, hold_time * 16);
        }

        unsigned int ef_start = GET_MASK(argument, NV1BA0_PIO_VOICE_ON_ENVF);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR, ef_start);
        if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY) {
            uint16_t delay_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENV1, NV_PAVS_VOICE_CFG_ENV0_EA_DELAYTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, delay_time * 16);
        } else if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK) {
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, 0);
        } else if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD) {
            uint16_t hold_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENVF, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, hold_time * 16);
        }

        voice_reset_filters(d, (uint16_t)selected_handle);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 1);
        if (selected_handle < MCPX_HW_MAX_VOICES)
            d->vp.voice_starting[selected_handle] = 0;

        if (!locked) voice_lock(d, (uint16_t)selected_handle, false);
        break;
    }

    case NV1BA0_PIO_VOICE_RELEASE: {
        selected_handle = argument & NV1BA0_PIO_VOICE_ON_HANDLE;

        bool locked = is_voice_locked(d, (uint16_t)selected_handle);
        if (!locked) voice_lock(d, (uint16_t)selected_handle, true);

        uint16_t rr;
        rr = (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
            NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                       NV_PAVS_VOICE_CUR_ECNT_EACOUNT, rr * 16);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EACUR,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE);

        rr = (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
            NV_PAVS_VOICE_CFG_MISC, NV_PAVS_VOICE_CFG_MISC_EF_RELEASERATE);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                       NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, rr * 16);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE);

        if (!locked) voice_lock(d, (uint16_t)selected_handle, false);
        break;
    }

    case NV1BA0_PIO_SYNC:
        /* DirectSound polls this status after it pauses the lists. */
        if (argument == NV1BA0_PIO_SYNC_NOTIFY)
            stb_phys(address_space_memory, d->regs[NV_PAPU_FENADDR] + 15,
                     NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
        break;

    case NV1BA0_PIO_LIST_PROCESSING:
        /* DirectSound takes a voice out of a list by itself between a pause
         * and a resume. The pause is the sequencer's own switch (SECTL goes
         * from 0x0F to 0x07), and any XCNTMODE written on ends it. */
        if (argument == 1) {
            if (!mcpx_apu_seq_on(d))
                qatomic_or(&d->regs[NV_PAPU_SECTL], NV_PAPU_SECTL_XCNTMODE_ON);
        } else if (argument == 0) {
            static unsigned pauses;
            qatomic_and(&d->regs[NV_PAPU_SECTL], ~NV_PAPU_SECTL_XCNTMODE);
            if ((++pauses & (pauses - 1)) == 0)
                fprintf(stderr, "[APU] the title paused its voice lists (%u)\n", pauses);
        }
        break;

    case NV1BA0_PIO_VOICE_OFF:
        voice_off(d, (uint16_t)(argument & NV1BA0_PIO_VOICE_OFF_HANDLE));
        break;

    case NV1BA0_PIO_VOICE_PAUSE:
        voice_set_mask(d, (uint16_t)(argument & NV1BA0_PIO_VOICE_PAUSE_HANDLE),
                       NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_PAUSED,
                       (argument & NV1BA0_PIO_VOICE_PAUSE_ACTION) != 0);
        break;

    case NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY:
        d->vp.hrtf.current_entry =
            GET_MASK(argument, NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY_HANDLE);
        break;

    case NV1BA0_PIO_SET_CURRENT_VOICE:
        d->regs[NV_PAPU_FECV] = argument;
        break;

    case NV1BA0_PIO_SET_VOICE_CFG_VBIN:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_VBIN, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_FMT:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENV0:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENV0, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENVA:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENVA, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENV1:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENV1, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENVF:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENVF, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_MISC:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_MISC, 0xFFFFFFFF, argument);
        break;

    case NV1BA0_PIO_SET_VOICE_TAR_HRTF: {
        int handle = GET_MASK(argument, NV1BA0_PIO_SET_VOICE_TAR_HRTF_HANDLE);
        int current_voice = d->regs[NV_PAPU_FECV];
        voice_set_mask(d, (uint16_t)current_voice,
                       NV_PAVS_VOICE_CFG_HRTF_TARGET,
                       NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE, handle);
        if (current_voice < MCPX_HW_MAX_3D_VOICES &&
            handle != HRTF_NULL_HANDLE) {
            assert(handle < HRTF_ENTRY_COUNT);
            hrtf_filter_set_target_params(&d->vp.filters[current_voice].hrtf,
                                          d->vp.hrtf.entries[handle].hrir,
                                          d->vp.hrtf.entries[handle].itd);
        }
        break;
    }

    case NV1BA0_PIO_SET_VOICE_TAR_VOLA:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_VOLA, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_VOLB:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_VOLB, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_VOLC:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_LFO_ENV:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_LFO_ENV, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_FCA:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_FCA, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_FCB:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_FCB, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_PITCH:
        /* RECOMP_APU_PITCH_LOG=<file>: every pitch a title sets, as
         * "<ms> <voice> <pitch>" lines, to see how smoothly a voice's pitch
         * follows what drives it (an engine's revs). Diagnosis only. */
        {
            static FILE *plog;
            static int pinit;
            if (!pinit) {
                const char *e = getenv("RECOMP_APU_PITCH_LOG");
                pinit = 1;
                if (e && *e && (plog = fopen(e, "w")) != NULL) {
                    setvbuf(plog, NULL, _IOFBF, 1 << 20);
                }
            }
            if (plog) {
                fprintf(plog, "%ld %u %d\n", (long)clock(),
                        (unsigned)d->regs[NV_PAPU_FECV],
                        (int)(int16_t)((argument & NV1BA0_PIO_SET_VOICE_TAR_PITCH_STEP) >> 16));
                {
                    static unsigned lines;
                    if (++lines % 4096 == 0)
                        fflush(plog);       /* runs end with a kill */
                }
            }
        }
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_PITCH_LINK,
                       NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH,
                       (argument & NV1BA0_PIO_SET_VOICE_TAR_PITCH_STEP) >> 16);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_BASE:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CUR_PSL_START,
                       NV_PAVS_VOICE_CUR_PSL_START_BA, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_LBO:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CUR_PSH_SAMPLE,
                       NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_BUF_CBO:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_PAR_OFFSET,
                       NV_PAVS_VOICE_PAR_OFFSET_CBO, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_EBO:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_PAR_NEXT,
                       NV_PAVS_VOICE_PAR_NEXT_EBO, argument);
        break;

    case NV1BA0_PIO_SET_CURRENT_INBUF_SGE:
        d->vp.inbuf_sge_handle = argument & NV1BA0_PIO_SET_CURRENT_INBUF_SGE_HANDLE;
        break;

    case NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET: {
        hwaddr sge_address =
            d->regs[NV_PAPU_VPSGEADDR] + d->vp.inbuf_sge_handle * 8;
        stl_le_phys(address_space_memory, sge_address,
                    argument & NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET_PARAMETER);
        break;
    }

    case NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE:
        d->vp.outbuf_sge_handle =
            argument & NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_HANDLE;
        break;

    case NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET: {
        hwaddr sge_address =
            d->regs[NV_PAPU_VPSGEADDR] + d->vp.outbuf_sge_handle * 8;
        stl_le_phys(address_space_memory, sge_address,
                    argument & NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET_PARAMETER);
        break;
    }

    case NV1BA0_PIO_SET_VOICE_SSL_A: {
        int ssl = 0;
        int current_voice = d->regs[NV_PAPU_FECV];
        assert(current_voice < MCPX_HW_MAX_VOICES);
        d->vp.ssl[current_voice].base[ssl] =
            GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_BASE);
        d->vp.ssl[current_voice].count[ssl] =
            (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_COUNT);
        break;
    }
    case NV1BA0_PIO_SET_VOICE_SSL_B: {
        int ssl = 1;
        int current_voice = d->regs[NV_PAPU_FECV];
        assert(current_voice < MCPX_HW_MAX_VOICES);
        d->vp.ssl[current_voice].base[ssl] =
            GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_BASE);
        d->vp.ssl[current_voice].count[ssl] =
            (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_COUNT);
        break;
    }

    case NV1BA0_PIO_SET_CURRENT_SSL: {
        assert((argument & 0x3f) == 0);
        assert(argument < (MCPX_HW_MAX_SSL_PRDS * NV_PSGE_SIZE));
        d->vp.ssl_base_page = argument;
        break;
    }

    case NV1BA0_PIO_SET_HRTF_SUBMIXES:
        d->vp.hrtf_submix[0] = (uint8_t)((argument >> 0) & 0x1f);
        d->vp.hrtf_submix[1] = (uint8_t)((argument >> 8) & 0x1f);
        d->vp.hrtf_submix[2] = (uint8_t)((argument >> 16) & 0x1f);
        d->vp.hrtf_submix[3] = (uint8_t)((argument >> 24) & 0x1f);
        break;

    case NV1BA0_PIO_SET_HRTF_HEADROOM:
        d->vp.hrtf_headroom = (uint8_t)(argument & NV1BA0_PIO_SET_HRTF_HEADROOM_AMOUNT);
        break;

    case SE2FE_IDLE_VOICE:
        if (d->regs[NV_PAPU_FETFORCE1] & NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE) {
            /* The trapped method, for the ISR. Only a trap writes these: the
             * title's PIO writes run on its own thread while the ISR reads
             * them, and the hardware decodes nothing while trapped. */
            d->regs[NV_PAPU_FEDECMETH] = method;
            d->regs[NV_PAPU_FEDECPARAM] = argument;
            d->regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;
            d->regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
            d->regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FETRAPREASON;
            d->regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FETRAPREASON_REQUESTED;
            /* Latched here, once per trap; update_irq no longer re-derives
             * it from FECTL (see there). */
            qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_FETINTSTS);
            d->set_irq = true;
            apu_irq_stats.traps++;
        }
        break;

    default:
        /* Handle range-based cases that can't use case ranges in MSVC */
        if (method >= NV1BA0_PIO_SET_HRIR && method < NV1BA0_PIO_SET_HRIR_X) {
            assert(d->vp.hrtf.current_entry < HRTF_ENTRY_COUNT);
            slot = (method - NV1BA0_PIO_SET_HRIR) / 4;
            int8_t left0 = (int8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_LEFT0);
            int8_t right0 = (int8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_RIGHT0);
            int8_t left1 = (int8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_LEFT1);
            int8_t right1 = (int8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_RIGHT1);
            int coeff_idx = slot * 2;
            set_hrir_coeff_tar(d, 0, coeff_idx, left0);
            set_hrir_coeff_tar(d, 1, coeff_idx, right0);
            set_hrir_coeff_tar(d, 0, coeff_idx + 1, left1);
            set_hrir_coeff_tar(d, 1, coeff_idx + 1, right1);
        } else if (method == NV1BA0_PIO_SET_HRIR_X) {
            assert(d->vp.hrtf.current_entry < HRTF_ENTRY_COUNT);
            int8_t left30 = (int8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_LEFT30);
            int8_t right30 = (int8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_RIGHT30);
            int16_t itd = (int16_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_ITD);
            set_hrir_coeff_tar(d, 0, 30, left30);
            set_hrir_coeff_tar(d, 1, 30, right30);
            d->vp.hrtf.entries[d->vp.hrtf.current_entry].itd = s6p9_to_float(itd);
        } else if (method >= NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET &&
                   method < NV1BA0_PIO_SET_SSL_SEGMENT_LENGTH + 8 * 64) {
            assert((method & 0x3) == 0);
            hwaddr addr = d->regs[NV_PAPU_VPSSLADDR]
                          + (d->vp.ssl_base_page * 8)
                          + (method - NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET);
            stl_le_phys(address_space_memory, addr, argument);
        } else if (method >= NV1BA0_PIO_SET_SUBMIX_HEADROOM &&
                   method <= NV1BA0_PIO_SET_SUBMIX_HEADROOM + 4 * (NUM_MIXBINS - 1)) {
            assert((method & 3) == 0);
            slot = (method - NV1BA0_PIO_SET_SUBMIX_HEADROOM) / 4;
            d->vp.submix_headroom[slot] =
                (uint8_t)(argument & NV1BA0_PIO_SET_SUBMIX_HEADROOM_AMOUNT);
        } else if ((method >= NV1BA0_PIO_SET_OUTBUF_BA &&
                    method < NV1BA0_PIO_SET_OUTBUF_BA + 32) ||
                   (method >= NV1BA0_PIO_SET_OUTBUF_LEN &&
                    method < NV1BA0_PIO_SET_OUTBUF_LEN + 32)) {
            /* Outbuf base/length - ignore for now */
        } else {
            /* Unknown method - silently ignore */
            DPRINTF("Unknown FE method: 0x%08X arg=0x%08X\n", method, argument);
        }
        break;
    }
}

/* ============================================================
 * VP MMIO read/write (exposed to apu_core.c)
 * ============================================================ */

/* The front end's method queue while it is trapped.
 *
 * On an idle voice the front end traps (SE2FE_IDLE_VOICE) and DirectSound's
 * interrupt routine takes the voice out of its list -- reading the list top
 * or the voice before it and writing the link past it -- then resumes the
 * front end through FECTL. The hardware runs no method meanwhile: the
 * title's methods wait in the PIO FIFO. Here they ran at once, on the
 * title's own thread, beside the routine on another host thread (the
 * console had one CPU, so the two never overlapped there). A VOICE_ON that
 * put a new voice at the top of a list between the routine's read of the
 * top and its write lost the voice: active, in no list, never played. JSRF
 * lost its level music that way: the BGM's ADX stream voice dropped out,
 * the decoder stopped, and after five seconds ADX's stall watchdog closed
 * the stream for good. So while trapped the methods queue, and resuming the
 * front end runs them in order. s_fe_lock makes "trapped? run : queue"
 * one step against the trap being set and the queue being drained. */
#define FE_QUEUE_MAX 4096
static SRWLOCK  s_fe_lock = SRWLOCK_INIT;
static uint32_t s_feq[FE_QUEUE_MAX][2];
static int      s_feq_n;
static unsigned s_feq_total, s_feq_peak;

static bool fe_trapped(MCPXAPUState *d)
{
    return (*(volatile uint32_t *)&d->regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE)
           == NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
}

/* Run the queued methods, in order. Call with s_fe_lock held. */
static void fe_drain(MCPXAPUState *d)
{
    int i;

    for (i = 0; i < s_feq_n; i++)
        fe_method(d, s_feq[i][0], s_feq[i][1]);
    s_feq_n = 0;
}

void mcpx_apu_vp_write(void *opaque, hwaddr addr, uint64_t val,
                        unsigned int size)
{
    MCPXAPUState *d = (MCPXAPUState *)opaque;
    (void)size;

    AcquireSRWLockExclusive(&s_fe_lock);
    /* The FECTL write stores "running" before mcpx_apu_fe_resumed takes the
     * lock. A method that lands in between drains the queue first, so it
     * cannot run ahead of the methods sent before it. */
    if (s_feq_n && !fe_trapped(d))
        fe_drain(d);
    if (fe_trapped(d) && s_feq_n < FE_QUEUE_MAX) {
        s_feq[s_feq_n][0] = (uint32_t)addr;
        s_feq[s_feq_n][1] = (uint32_t)val;
        s_feq_n++;
        s_feq_total++;
        if ((unsigned)s_feq_n > s_feq_peak)
            s_feq_peak = (unsigned)s_feq_n;
    } else {
        if (s_feq_n == FE_QUEUE_MAX) {
            static int warned;
            if (!warned++)
                fprintf(stderr, "[APU] front end trapped with %d methods queued;"
                                " running the rest at once\n", s_feq_n);
        }
        fe_method(d, (uint32_t)addr, (uint32_t)val);
    }
    ReleaseSRWLockExclusive(&s_fe_lock);

    /* A pause returns once the walk under way has ended: DirectSound changes
     * the lists next. Waited for without s_fe_lock, which the walk takes to
     * end. No walk is under way while methods queue. */
    if (addr == NV1BA0_PIO_LIST_PROCESSING)
        while (!mcpx_apu_seq_on(d) && d->vp.walking)
            SwitchToThread();
}

/* PIO_FREE: the bytes free in the PIO FIFO, 4 a method. The methods waiting
 * behind a trap count: DirectSound takes no voice out of a list until this
 * says a start it sent has run. Told "empty" while the start still waited, it
 * took a voice out too soon, the start then linked its own voice to the one
 * taken out, and every voice behind that one was lost. */
#define PIO_FIFO_BYTES 0x80u

/* kernel/kernel.h, declared here as apu_core.c declares the rest. */
extern void xbox_IrqSafePoint(void);

/* The front end's PIO bytes in use. */
static unsigned fe_queued_bytes(MCPXAPUState *d)
{
    unsigned used;

    AcquireSRWLockExclusive(&s_fe_lock);
    if (s_feq_n && !fe_trapped(d))
        fe_drain(d);
    used = 4u * (unsigned)s_feq_n;
    ReleaseSRWLockExclusive(&s_fe_lock);
    return used;
}

uint64_t mcpx_apu_vp_read(void *opaque, hwaddr addr, unsigned int size)
{
    MCPXAPUState *d = (MCPXAPUState *)opaque;
    unsigned used;
    (void)size;

    switch (addr) {
    case NV1BA0_PIO_FREE:
        /* DirectSound reads this at DISPATCH until there is room for its
         * next methods. Behind a trap the room comes from the APU's interrupt
         * routine, which on the console breaks into that loop. Where it has
         * been posted to this thread, the loop has no kernel call to run it
         * at, so it runs here; without it the loop never ends. */
        used = fe_queued_bytes(d);
        if (used) {
            xbox_IrqSafePoint();
            used = fe_queued_bytes(d);
        }
        return used < PIO_FIFO_BYTES ? PIO_FIFO_BYTES - used : 0;
    default:
        break;
    }
    return 0;
}

/* FECTL was written: if the front end runs again, the methods the title
 * sent while it was trapped run now, in order. */
void mcpx_apu_fe_resumed(MCPXAPUState *d)
{
    AcquireSRWLockExclusive(&s_fe_lock);
    if (s_feq_n && !fe_trapped(d))
        fe_drain(d);
    ReleaseSRWLockExclusive(&s_fe_lock);
}

#ifndef VP_WALK_HOOK        /* tests/apu_vp steps in at each voice walked */
#define VP_WALK_HOOK(d, v) ((void)0)
#endif

/* The walk of the voice lists starts, unless the sequencer is off. What the
 * title sent behind a trap runs first: a pause may be in there. */
static bool walk_begin(MCPXAPUState *d)
{
    bool run;

    AcquireSRWLockExclusive(&s_fe_lock);
    if (s_feq_n && !fe_trapped(d))
        fe_drain(d);
    run = mcpx_apu_seq_on(d);
    d->vp.walking = run;
    ReleaseSRWLockExclusive(&s_fe_lock);
    return run;
}

/* The voice `prev` links to, or the list's top if it is none. */
static uint16_t list_after(MCPXAPUState *d, hwaddr top, uint16_t prev)
{
    return prev == 0xFFFF ? (uint16_t)d->regs[top]
        : (uint16_t)voice_get_mask(d, prev, NV_PAVS_VOICE_TAR_PITCH_LINK,
                                   NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
}

/* The walk came to a voice linked to itself. Counted; logged at 1, 2, 4... */
static void walk_fault(unsigned *count, int list, uint16_t v, uint16_t prev,
                       const char *what)
{
    if ((++*count & (*count - 1)) == 0)
        fprintf(stderr, "[APU] list %d: voice %04X after %04X links to itself but %s (%u)\n",
                list, v, prev, what, *count);
}

/* ============================================================
 * SGE data pointer resolution
 * ============================================================ */

static hwaddr get_data_ptr(hwaddr sge_base, unsigned int max_sge, uint32_t addr)
{
    unsigned int entry = addr / TARGET_PAGE_SIZE;
    assert(entry <= max_sge);
    uint32_t prd_address =
        ldl_le_phys(address_space_memory, sge_base + entry * 4 * 2);
    return prd_address + addr % TARGET_PAGE_SIZE;
}

/* ============================================================
 * Envelope processing
 * ============================================================ */

static float voice_step_envelope(MCPXAPUState *d, uint16_t v, uint32_t reg_0,
                           uint32_t reg_a, uint32_t rr_reg, uint32_t rr_mask,
                           uint32_t lvl_reg, uint32_t lvl_mask,
                           uint32_t count_mask, uint32_t cur_mask)
{
    uint8_t cur = (uint8_t)voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask);
    switch (cur) {
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_OFF:
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, 0);
        voice_set_mask(d, v, lvl_reg, lvl_mask, 0xFF);
        return 1.0f;

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        voice_set_mask(d, v, lvl_reg, lvl_mask, 0x00);
        if (count == 0) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
        } else {
            count--;
        }
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        return 0.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        uint16_t attack_rate =
            (uint16_t)voice_get_mask(d, v, reg_0, NV_PAVS_VOICE_CFG_ENV0_EA_ATTACKRATE);
        float value;
        if (attack_rate == 0) {
            value = 255.0f;
        } else {
            if (count <= (uint32_t)(attack_rate * 16)) {
                value = (count * 0xFF) / (float)(attack_rate * 16);
            } else {
                value = 255.0f;
            }
        }
        voice_set_mask(d, v, lvl_reg, lvl_mask, (uint32_t)value);
        if (count == (uint32_t)(attack_rate * 16)) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
            uint16_t hold_time =
                (uint16_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            count = hold_time * 16;
        } else {
            count++;
        }
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        return value / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        voice_set_mask(d, v, lvl_reg, lvl_mask, 0xFF);
        if (count == 0) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
            uint16_t decay_rate =
                (uint16_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_DECAYRATE);
            count = decay_rate * 16;
        } else {
            count--;
        }
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        return 1.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_DECAY: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        uint16_t decay_rate =
            (uint16_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_DECAYRATE);
        uint8_t sustain_level =
            (uint8_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_SUSTAINLEVEL);
        float value;
        if (decay_rate == 0) {
            value = 0.0f;
        } else {
            /* exp(-t / (2 rate)), t in frames since the decay began: the
             * console's law. */
            value = 255.0f * expf(-(float)(decay_rate * 16 - count) /
                                  (2.0f * decay_rate));
        }
        if (value <= (sustain_level + 0.2f) || (value > 255.0f)) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
        } else {
            count--;
            voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
            voice_set_mask(d, v, lvl_reg, lvl_mask, (uint32_t)value);
        }
        return value / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_SUSTAIN: {
        uint8_t sustain_level =
            (uint8_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_SUSTAINLEVEL);
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, 0x00);
        voice_set_mask(d, v, lvl_reg, lvl_mask, sustain_level);
        return sustain_level / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        uint16_t release_rate = (uint16_t)voice_get_mask(d, v, rr_reg, rr_mask);
        if (release_rate == 0) count = 0;
        float value = 0;
        if (count == 0) {
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, ++cur);
        } else {
            /* The decay's law, from the level held at the release. */
            uint8_t lvl = (uint8_t)voice_get_mask(d, v, lvl_reg, lvl_mask);
            value = expf(-(float)(release_rate * 16 - count) /
                         (2.0f * release_rate)) * lvl;
            count--;
            voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        }
        return value / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_FORCE_RELEASE:
        if (count_mask == NV_PAVS_VOICE_CUR_ECNT_EACOUNT) {
            voice_off(d, v);
        }
        return 0.0f;

    default:
        fprintf(stderr, "[APU] Unknown envelope state 0x%x\n", cur);
        return 0.0f;
    }
}

/* ============================================================
 * Per-voice source statistics (RECOMP_APU_TRACE)
 *
 * What each voice fed the mixer over the last second: its format word, where
 * its data was read from and how that address resolved, the amplitude
 * envelope and the first two volumes/bins, plus the RMS and zero-crossing
 * rate of the fetched samples. The zero-crossing rate separates music
 * (~0.1-0.2) from white noise (~0.5) without a spectrum, so a voice that
 * reads garbage shows up by itself.
 *
 * RECOMP_APU_VOICE_DUMP=<voice> also writes that voice's fetched samples,
 * before gain, as raw s16 stereo 48 kHz to RECOMP_APU_VOICE_DUMP_FILE
 * (default voice_dump.raw in the working directory).
 * ============================================================ */

struct VpVoiceStat {
    uint32_t frames, zc;
    double   sq;
    double   outsq[2];      /* what reached the speaker bins 0-9, left/right fed */
    float    last, ea, rate;
    uint32_t addr, fmt;
    uint16_t vol0, vol1;
    uint8_t  bin0, bin1;
    uint16_t vols[8];       /* all eight volumes and bins (RECOMP_APU_VSTAT) */
    uint8_t  bins[8];
    uint8_t  list;          /* voice list (0 2D, 1 3D, 2 MP) and position in the frame */
    uint16_t order;
    uint8_t  fmode;         /* filter mode and the raw filter target words */
    uint8_t  peqq;          /* the EQ's width field, CFG_MISC bits 18-20 */
    uint32_t fca, fcb;
    uint16_t hrtf;          /* 3D voices: the HRTF entry, HRTF_NULL_HANDLE if none */
    const char *cls;
};
static struct VpVoiceStat s_vstat[MCPX_HW_MAX_VOICES];
static const MCPXAPUState *s_vstat_dev; /* for the HRTF entries in the report */
static int s_vstat_on = -1;
static int s_trace_full;            /* RECOMP_APU_TRACE, not RECOMP_APU_VSTAT alone */
static unsigned s_vorder;           /* voices processed so far in this frame */
static int s_vdump_voice = -1;      /* -2: every voice, one file each */
static FILE *s_vdump;
static FILE *s_vdump_all[MCPX_HW_MAX_VOICES];
static uint8_t s_vdump_failed[MCPX_HW_MAX_VOICES]; /* open failed: no retry */
static char s_vdump_prefix[512];
static unsigned s_vstat_frames, s_vstat_secs;

static void vp_stat_init(void)
{
    const char *e;
    /* RECOMP_APU_VSTAT=1: these per-voice lines alone, without the register
     * trace of RECOMP_APU_TRACE (which is too heavy to judge the sound by). */
    s_trace_full = apu_env_on("RECOMP_APU_TRACE");
    s_vstat_on = s_trace_full || apu_env_on("RECOMP_APU_VSTAT");
    e = getenv("RECOMP_APU_VOICE_DUMP");
    if (e && *e) {
        const char *path = getenv("RECOMP_APU_VOICE_DUMP_FILE");
        if (!strcmp(e, "all")) {
            /* RECOMP_APU_VOICE_DUMP=all: <file>.<voice>.raw for each voice
             * that renders anything (voice slots are not stable between
             * runs, so a sound cannot be picked by number in advance). */
            s_vdump_voice = -2;
            snprintf(s_vdump_prefix, sizeof(s_vdump_prefix), "%s",
                     path && *path ? path : "voice_dump");
            fprintf(stderr, "[APU] voice dump: every voice -> %s.<voice>.raw\n",
                    s_vdump_prefix);
            return;
        }
        s_vdump_voice = atoi(e);
        s_vdump = fopen(path && *path ? path : "voice_dump.raw", "wb");
        fprintf(stderr, "[APU] voice dump: voice %d -> %s\n", s_vdump_voice,
                s_vdump ? (path && *path ? path : "voice_dump.raw") : "(open failed)");
    }
}

static void vp_stat_samples(uint32_t v, const float samples[][2], int n,
                            hwaddr first_addr, uint32_t fmt)
{
    struct VpVoiceStat *s = &s_vstat[v];
    if (s_vstat_on < 0) vp_stat_init();
    if (!s_vstat_on && (int)v != s_vdump_voice && s_vdump_voice != -2) return;
    if (n <= 0) return;
    if (s->frames == 0) {
        s->addr = (uint32_t)first_addr;
        s->cls = mcpx_apu_phys_class(first_addr);
        s->fmt = fmt;
    }
    for (int i = 0; i < n; i++) {
        float x = samples[i][0];
        s->sq += (double)x * x;
        if ((x < 0) != (s->last < 0)) s->zc++;
        s->last = x;
    }
    s->frames += (uint32_t)n;
    if (s_vdump_voice == -2 && !s_vdump_all[v] && !s_vdump_failed[v]) {
        char name[600];
        snprintf(name, sizeof(name), "%s.%u.raw", s_vdump_prefix, (unsigned)v);
        s_vdump_all[v] = fopen(name, "wb");
        s_vdump_failed[v] = s_vdump_all[v] == NULL;
    }
    {
        FILE *df = s_vdump_voice == -2 ? s_vdump_all[v]
                 : (int)v == s_vdump_voice ? s_vdump : NULL;
        int16_t out[NUM_SAMPLES_PER_FRAME * 2];
        int m = n < NUM_SAMPLES_PER_FRAME ? n : NUM_SAMPLES_PER_FRAME;
        if (!df)
            return;
        for (int i = 0; i < m; i++) {
            for (int c = 0; c < 2; c++) {
                float x = samples[i][c] * 32767.0f;
                if (x > 32767.0f) x = 32767.0f;
                if (x < -32768.0f) x = -32768.0f;
                out[2 * i + c] = (int16_t)x;
            }
        }
        fwrite(out, sizeof(int16_t) * 2, (size_t)m, df);
    }
}

static void vp_stat_report(void)
{
    if (s_vstat_on <= 0 && s_vdump_voice == -1) return;
    if (++s_vstat_frames % 1500) return;
    /* Flush the dumps once a second, trace or not: a watchdog _exit or a
     * crash skips the stdio buffers. */
    if (s_vdump) fflush(s_vdump);
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++)
        if (s_vdump_all[v]) fflush(s_vdump_all[v]);
    if (s_vstat_on <= 0) return;
    s_vstat_secs++;
    if (s_vstat_dev) {
        /* Every bin's headroom (a right shift when a voice mixes in) and the
         * HRTF submixes' own. */
        char line[400];
        int n = 0;
        for (int b = 0; b < NUM_MIXBINS; b++)
            if (s_vstat_dev->vp.submix_headroom[b])
                n += snprintf(line + n, sizeof(line) - n, " %d:%u", b,
                              s_vstat_dev->vp.submix_headroom[b]);
        line[n] = 0;
        fprintf(stderr, "[APU-VSTAT] t=%us headroom hrtf %u, bins with headroom:%s\n",
                s_vstat_secs, s_vstat_dev->vp.hrtf_headroom, n ? line : " none");
    }
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        struct VpVoiceStat *s = &s_vstat[v];
        if (!s->frames) continue;
        fprintf(stderr, "[APU-VSTAT] t=%us v=%u fmt=%08X stream=%u st=%u ss=%u cs=%u spb=%u"
                " rate=%.3f ea=%.2f vol=%03X/%03X bin=%u/%u addr=%08X %s"
                " frames=%u rms=%.0f zcr=%.2f\n",
                s_vstat_secs, v, s->fmt,
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0),
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_STEREO) != 0),
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE) >> ctz32(NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE)),
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE) >> ctz32(NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE)),
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK) >> ctz32(NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK)),
                s->rate, s->ea, s->vol0, s->vol1, s->bin0, s->bin1, s->addr,
                s->cls ? s->cls : "?", s->frames,
                sqrt(s->sq / s->frames) * 32768.0, (double)s->zc / s->frames);
        fprintf(stderr, "[APU-VSTAT]   v=%u list %u order %u fmode %u q %u fca %08X fcb %08X bins %u:%03X %u:%03X %u:%03X %u:%03X %u:%03X %u:%03X %u:%03X %u:%03X\n",
                v, s->list, s->order, s->fmode, s->peqq, s->fca, s->fcb,
                s->bins[0], s->vols[0], s->bins[1], s->vols[1], s->bins[2], s->vols[2],
                s->bins[3], s->vols[3], s->bins[4], s->vols[4], s->bins[5], s->vols[5],
                s->bins[6], s->vols[6], s->bins[7], s->vols[7]);
        if (v < MCPX_HW_MAX_3D_VOICES && s_vstat_dev && s->hrtf < HRTF_ENTRY_COUNT) {
            /* The entry's impulse responses as the title wrote them: the sum
             * of magnitudes (what the filter divides each ear by) and the
             * gain at a few frequencies, raw. */
            static const float freqs[4] = { 0.0f, 250.0f, 1000.0f, 4000.0f };
            const float (*h)[HRTF_NUM_TAPS] = s_vstat_dev->vp.hrtf.entries[s->hrtf].hrir;
            float l1[2] = { 0, 0 }, g[2][4];
            for (int c = 0; c < 2; c++) {
                for (int k = 0; k < HRTF_NUM_TAPS; k++) l1[c] += fabsf(h[c][k]);
                for (int f = 0; f < 4; f++) {
                    float w = 6.2831853f * freqs[f] / 48000.0f, re = 0, im = 0;
                    for (int k = 0; k < HRTF_NUM_TAPS; k++) {
                        re += h[c][k] * cosf(w * k);
                        im -= h[c][k] * sinf(w * k);
                    }
                    g[c][f] = sqrtf(re * re + im * im);
                }
            }
            fprintf(stderr, "[APU-VSTAT]   v=%u hrtf %u itd %.1f | L sum|h| %.2f gain 0/250/1k/4k %.2f %.2f %.2f %.2f"
                    " | R sum|h| %.2f gain %.2f %.2f %.2f %.2f\n",
                    v, s->hrtf, s_vstat_dev->vp.hrtf.entries[s->hrtf].itd,
                    l1[0], g[0][0], g[0][1], g[0][2], g[0][3],
                    l1[1], g[1][0], g[1][1], g[1][2], g[1][3]);
        }
        fprintf(stderr, "[APU-VSTAT]   v=%u out rms %.0f/%.0f (speaker bins, after volume and HRTF)\n",
                v, sqrt(s->outsq[0] / s->frames) * 32768.0, sqrt(s->outsq[1] / s->frames) * 32768.0);
        s->frames = 0; s->zc = 0; s->sq = 0;
        s->outsq[0] = s->outsq[1] = 0;
    }
}

/* ============================================================
 * Ring monitor (RECOMP_APU_RING)
 *
 * A title that streams compressed audio decodes it on the CPU into a looping
 * PCM buffer voice and keeps writing ahead of the play cursor. If the writer
 * falls behind, the VP plays the previous lap's data again: no digital zero,
 * nothing a check on the mix can see, and only a stutter to the ear.
 *
 * Each looping PCM buffer is split into 1 KB blocks, and the samples the VP
 * fetches are hashed per block as it plays them. When the cursor leaves a
 * block it played whole, that hash is compared with the one from the
 * block's previous play. Once some block of a buffer has played differently
 * on two laps, the buffer is a ring (one loaded once and looped -- a sound
 * effect -- never changes and is never judged). In a ring, a non-silent
 * block that plays exactly as it did one lap before is a stale-lap replay.
 *
 * "lead" is how far ahead of the cursor the writer is: the blocks after the
 * one being entered whose memory has changed since they were last played,
 * in source frames.
 *
 *   [APU-RING] stale v=<voice> blk=<b>/<n> lap=<laps> ms=<wall ms>
 *       first 200 stale-lap replays
 *   [APU-RING] t=<s> v=<voice> bytes=<ring size> entries=<blocks played>
 *       stale=<this second> stale_total=<run> lead_min=<frames> lead_avg=<frames>
 *       once a VP second for each ring that played
 * ============================================================ */

#define RING_BLK      1024u
#define RING_MAX_BLKS 1024u

struct VpRing {
    uint32_t ba, bytes, nblk;
    uint32_t cur;                 /* block being played, ~0: none */
    uint32_t cur_frames;          /* frames of it played so far */
    uint64_t acc;                 /* hash of those frames */
    bool     acc_sound;
    uint32_t laps;
    bool     dynamic;
    uint32_t entries, stale, stale_total;
    uint32_t lead_min, lead_n;
    uint64_t lead_sum;
    uint64_t played[RING_MAX_BLKS];   /* hash of its last whole play */
    uint64_t mem[RING_MAX_BLKS];      /* memory hash when it was last entered */
    uint8_t  seen[RING_MAX_BLKS];     /* bit 0: played, bit 1: mem valid */
};
static struct VpRing *s_ring[MCPX_HW_MAX_VOICES];
static int s_ring_on = -1;
static unsigned s_ring_logged;
static unsigned s_ring_frames, s_ring_secs;

static uint64_t ring_hash_block(MCPXAPUState *d, uint32_t ba, uint32_t off,
                                uint32_t len)
{
    uint64_t h = 0x9E3779B97F4A7C15ull;
    while (len) {
        uint32_t lin = ba + off;
        uint32_t run = TARGET_PAGE_SIZE - lin % TARGET_PAGE_SIZE;
        if (run > len) run = len;
        const uint8_t *p = mcpx_apu_phys(
            get_data_ptr(d->regs[NV_PAPU_VPSGEADDR], 0xFFFFFFFF, lin));
        uint32_t i = 0;
        for (; i + 8 <= run; i += 8) {
            uint64_t w;
            memcpy(&w, p + i, 8);
            h = (h ^ w) * 0x100000001B3ull;
            h ^= h >> 29;
        }
        for (; i < run; i++)
            h = (h ^ p[i]) * 0x100000001B3ull;
        off += run;
        len -= run;
    }
    return h;
}

/* The cursor left block r->cur. */
static void ring_close_block(struct VpRing *r, uint32_t v, uint32_t frames_per_blk)
{
    uint32_t b = r->cur;
    if (b == ~0u || r->cur_frames < frames_per_blk)
        return;                              /* not played whole */
    if (r->seen[b] & 1) {
        if (r->acc != r->played[b]) {
            r->dynamic = true;
        } else if (r->dynamic && r->acc_sound) {
            r->stale++;
            r->stale_total++;
            if (s_ring_logged < 200) {
                s_ring_logged++;
                fprintf(stderr, "[APU-RING] stale v=%u blk=%u/%u lap=%u ms=%llu\n",
                        v, b, r->nblk, r->laps,
                        (unsigned long long)(qemu_clock_get_us(QEMU_CLOCK_REALTIME) / 1000));
            }
        }
    }
    r->played[b] = r->acc;
    r->seen[b] |= 1;
}

/* The VP fetched n frames of a looping PCM buffer voice, the first at
 * offset first; frames are frame_bytes apart in the buffer. */
static void vp_ring_check(MCPXAPUState *d, uint32_t v, uint32_t ba,
                          uint32_t ebo, uint32_t frame_bytes, uint32_t first,
                          const float samples[][2], int n)
{
    struct VpRing *r;
    uint32_t bytes = (ebo + 1) * frame_bytes;
    uint32_t fpb;

    if (s_ring_on < 0)
        s_ring_on = apu_env_on("RECOMP_APU_RING");
    if (!s_ring_on || v >= MCPX_HW_MAX_VOICES || bytes < 2 * RING_BLK ||
        frame_bytes == 0 || RING_BLK % frame_bytes)
        return;
    fpb = RING_BLK / frame_bytes;
    r = s_ring[v];
    if (!r) {
        r = s_ring[v] = calloc(1, sizeof(*r));
        if (!r) return;
        r->ba = ~0u;
    }
    if (r->ba != ba || r->bytes != bytes) {   /* a new buffer on this voice */
        uint32_t keep_total = r->stale_total;
        memset(r, 0, sizeof(*r));
        r->ba = ba;
        r->bytes = bytes;
        r->nblk = bytes / RING_BLK;           /* a partial last block is skipped */
        if (r->nblk > RING_MAX_BLKS) r->nblk = RING_MAX_BLKS;
        r->cur = ~0u;
        r->lead_min = ~0u;
        r->stale_total = keep_total;
    }

    for (int i = 0; i < n; i++) {
        uint32_t b = (first + (uint32_t)i) / fpb;
        if (b != r->cur) {
            ring_close_block(r, v, fpb);
            if (b < r->cur && r->cur != ~0u)
                r->laps++;
            r->cur = b;
            r->cur_frames = 0;
            r->acc = 0x9E3779B97F4A7C15ull;
            r->acc_sound = false;
            if (b < r->nblk) {
                /* Entering b: the writer's lead, then b's memory hash. */
                uint64_t h = ring_hash_block(d, ba, b * RING_BLK, RING_BLK);
                r->entries++;
                if (r->dynamic) {
                    uint32_t k, lead = 0;
                    for (k = 1; k < r->nblk; k++) {
                        uint32_t bb = (b + k) % r->nblk;
                        if (!(r->seen[bb] & 2))
                            break;
                        if (ring_hash_block(d, ba, bb * RING_BLK, RING_BLK) == r->mem[bb])
                            break;
                        lead++;
                    }
                    lead *= fpb;
                    if (lead < r->lead_min) r->lead_min = lead;
                    r->lead_sum += lead;
                    r->lead_n++;
                }
                r->mem[b] = h;
                r->seen[b] |= 2;
            }
        }
        if (b >= r->nblk)
            continue;
        {
            uint32_t w[2];
            memcpy(w, samples[i], sizeof(w));
            r->acc = (r->acc ^ (((uint64_t)w[0] << 32) | w[1])) * 0x100000001B3ull;
            r->acc ^= r->acc >> 29;
            if (w[0] | w[1]) r->acc_sound = true;
            r->cur_frames++;
        }
    }
}

static void vp_ring_report(unsigned secs)
{
    if (s_ring_on <= 0) return;
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        struct VpRing *r = s_ring[v];
        if (!r || !r->entries || !r->dynamic) {
            if (r) r->entries = 0;
            continue;
        }
        fprintf(stderr, "[APU-RING] t=%us v=%u bytes=%u entries=%u stale=%u"
                " stale_total=%u lead_min=%u lead_avg=%llu\n",
                secs, v, r->bytes, r->entries, r->stale, r->stale_total,
                r->lead_n ? r->lead_min : 0,
                (unsigned long long)(r->lead_n ? r->lead_sum / r->lead_n : 0));
        r->entries = 0;
        r->stale = 0;
        r->lead_min = ~0u;
        r->lead_sum = 0;
        r->lead_n = 0;
    }
}

/* ============================================================
 * Sample fetching from voice buffers
 * ============================================================ */

/* The block a voice last decoded (RECOMP_APU_VP_FAST=2): ordinary blocks of
 * one or two channels. A frame takes some 20-30 of a block's 65 samples, so
 * each block was decoded two or three times. Kept by its bytes, so memory
 * that changes is decoded again. */
typedef struct {
    uint32_t raw[2 * 36 / 4];
    int16_t pcm[65 * 2];
    uint8_t size, channels;             /* size 0: empty */
} VpAdpcmBlock;
static VpAdpcmBlock s_adpcm_kept[MCPX_HW_MAX_VOICES];

static const int16_t *vp_adpcm_decode(uint32_t v, const uint32_t *raw, size_t size,
                                      unsigned channels, int16_t *scratch)
{
    VpAdpcmBlock *k = &s_adpcm_kept[v];
    if (s_vp_fast < 2 || size > sizeof k->raw || size != 36u * channels) {
        adpcm_decode_block(scratch, (const uint8_t *)raw, size, (int)channels);
        return scratch;
    }
    if (k->size != size || k->channels != channels || memcmp(k->raw, raw, size) != 0) {
        memcpy(k->raw, raw, size);
        k->size = (uint8_t)size;
        k->channels = (uint8_t)channels;
        adpcm_decode_block(k->pcm, (const uint8_t *)k->raw, size, (int)channels);
    }
    return k->pcm;
}

static int voice_get_samples(MCPXAPUState *d, uint32_t v, float samples[][2],
                       int num_samples_requested)
{
    assert(v < MCPX_HW_MAX_VOICES);
    bool stereo = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_STEREO) != 0;
    unsigned int channels = stereo ? 2 : 1;
    unsigned int sample_size = voice_get_mask(
        d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE);
    unsigned int container_sizes[4] = { 1, 2, 0, 4 };
    unsigned int container_size_index = voice_get_mask(
        d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE);
    unsigned int container_size = container_sizes[container_size_index];
    bool stream = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0;
    bool paused = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_STATE,
                                 NV_PAVS_VOICE_PAR_STATE_PAUSED) != 0;
    bool loop = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                               NV_PAVS_VOICE_CFG_FMT_LOOP) != 0;
    uint32_t ebo = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_NEXT,
                                  NV_PAVS_VOICE_PAR_NEXT_EBO);
    uint32_t cbo = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_OFFSET,
                                  NV_PAVS_VOICE_PAR_OFFSET_CBO);
    uint32_t lbo = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CUR_PSH_SAMPLE,
                                  NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO);
    uint32_t ba = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CUR_PSL_START,
                                 NV_PAVS_VOICE_CUR_PSL_START_BA);
    unsigned int samples_per_block =
        1 + voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                           NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK);
    bool persist = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                  NV_PAVS_VOICE_CFG_FMT_PERSIST) != 0;

    int ssl_index = 0, ssl_seg = 0, page = 0, count = 0;
    int seg_len = 0, seg_cs = 0, seg_spb = 0, seg_s = 0;
    hwaddr segment_offset = 0;
    uint32_t segment_length = 0;
    size_t block_size;

    int adpcm_block_index = -1;
    /* Room for the largest block the MCPX accepts (see the check below). */
    uint32_t adpcm_block[36 * ADPCM_MAX_BLOCKS / 4];
    int16_t adpcm_scratch[65 * ADPCM_MAX_BLOCKS * 2];
    const int16_t *adpcm_decoded = adpcm_scratch;

    voice_set_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_STATE,
                   NV_PAVS_VOICE_PAR_STATE_NEW_VOICE, 0);

    if (paused) return -1;

    if (stream) {
        if (!persist) {
            int eacur = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_STATE,
                                       NV_PAVS_VOICE_PAR_STATE_EACUR);
            if (eacur < NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE) {
                voice_off(d, (uint16_t)v);
                return -1;
            }
        }

        assert(!loop);
        ssl_index = d->vp.ssl[v].ssl_index;
        ssl_seg = d->vp.ssl[v].ssl_seg;
        page = d->vp.ssl[v].base[ssl_index] + ssl_seg;
        count = d->vp.ssl[v].count[ssl_index];

        /* An empty list is passed through like a finished one when the
         * other holds segments the title wrote since it was played
         * (apu_ssl_advance; played lists are emptied below). */
        if (count == 0 && persist && apu_ssl_advance()
                && d->vp.ssl[v].count[ssl_index ^ 1] != 0) {
            set_notify_status(d, v, MCPX_HW_NOTIFIER_SSLA_DONE + ssl_index,
                              NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
            ssl_index ^= 1;
            ssl_seg = 0;
            d->vp.ssl[v].ssl_index = ssl_index;
            d->vp.ssl[v].ssl_seg = 0;
            voice_set_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_OFFSET,
                           NV_PAVS_VOICE_PAR_OFFSET_CBO, 0);
            cbo = 0;
            page = d->vp.ssl[v].base[ssl_index];
            count = d->vp.ssl[v].count[ssl_index];
        }

        if (count == 0) {
            voice_set_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_OFFSET,
                           NV_PAVS_VOICE_PAR_OFFSET_CBO, 0);
            d->vp.ssl[v].ssl_seg = 0;
            if (!persist) {
                d->vp.ssl[v].ssl_index = 0;
                voice_off(d, (uint16_t)v);
            } else {
                set_notify_status(d, v, MCPX_HW_NOTIFIER_SSLA_DONE +
                                  d->vp.ssl[v].ssl_index,
                                  NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
            }
            return -1;
        }

        hwaddr addr = d->regs[NV_PAPU_VPSSLADDR] + page * 8;
        segment_offset = ldl_le_phys(address_space_memory, addr);
        segment_length = ldl_le_phys(address_space_memory, addr + 4);
        assert(segment_offset != 0);
        assert(segment_length != 0);
        seg_len = (segment_length >> 0) & 0xffff;
        seg_cs = (segment_length >> 16) & 3;
        seg_spb = (segment_length >> 18) & 0x1f;
        seg_s = (segment_length >> 23) & 1;
        container_size_index = seg_cs;
        if (seg_cs == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM) {
            sample_size = NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24;
        }
        assert(seg_len > 0);
        ebo = seg_len - 1;
    }

    bool adpcm =
        (container_size_index == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM);

    if (adpcm) {
        /* The block is 36 bytes per channel times the descriptor's 5-bit
         * samples-per-block field, read into the fixed buffers above. A
         * value past what they hold overran the stack. */
        if (samples_per_block > ADPCM_MAX_BLOCKS) {
            static int warned;
            if (!warned++)
                fprintf(stderr, "[APU] voice %u: ADPCM samples per block %u "
                        "is above %d; voice skipped\n",
                        v, samples_per_block, ADPCM_MAX_BLOCKS);
            return -1;
        }
        block_size = 36;
    } else {
        block_size = container_size;
    }
    block_size *= samples_per_block;

    int sample_count = 0;
    hwaddr stat_addr = 0;
    for (; (sample_count < num_samples_requested) && (cbo <= ebo);
         sample_count++, cbo++) {
        if (sample_count == 0 && s_vstat_on != 0) {
            uint32_t lin = adpcm ? (cbo / ADPCM_SAMPLES_PER_BLOCK) * (uint32_t)block_size
                                 : cbo * (uint32_t)block_size;
            stat_addr = stream ? segment_offset + lin
                               : get_data_ptr(d->regs[NV_PAPU_VPSGEADDR],
                                              0xFFFFFFFF, ba + lin);
        }
        if (adpcm) {
            unsigned int block_index = cbo / ADPCM_SAMPLES_PER_BLOCK;
            unsigned int block_position = cbo % ADPCM_SAMPLES_PER_BLOCK;
            if (adpcm_block_index != (int)block_index) {
                uint32_t linear_addr = block_index * (uint32_t)block_size;
                if (stream) {
                    hwaddr addr = segment_offset + linear_addr;
                    memcpy(adpcm_block, mcpx_apu_phys(addr),
                           block_size);
                } else {
                    uint8_t *pg = NULL;
                    linear_addr += ba;
                    if (s_vp_fast > 1
                            && linear_addr % TARGET_PAGE_SIZE + block_size <= TARGET_PAGE_SIZE) {
                        hwaddr addr = get_data_ptr(d->regs[NV_PAPU_VPSGEADDR],
                                                   0xFFFFFFFF, linear_addr);
                        if (((uint32_t)addr & 0xFFFu) + block_size <= 0x1000u
                                && (pg = mcpx_apu_phys_page((uint32_t)addr)) != NULL)
                            memcpy(adpcm_block, pg + ((uint32_t)addr & 0xFFFu), block_size);
                    }
                    for (unsigned int word_index = 0;
                         !pg && word_index < (9 * samples_per_block); word_index++) {
                        hwaddr addr = get_data_ptr(d->regs[NV_PAPU_VPSGEADDR],
                                                   0xFFFFFFFF, linear_addr);
                        adpcm_block[word_index] =
                            ldl_le_phys(address_space_memory, addr);
                        linear_addr += 4;
                    }
                }
                adpcm_decoded = vp_adpcm_decode(v, adpcm_block, block_size, channels,
                                                adpcm_scratch);
                adpcm_block_index = block_index;
            }

            samples[sample_count][0] =
                int16_to_float(adpcm_decoded[block_position * channels]);
            if (stereo) {
                samples[sample_count][1] = int16_to_float(
                    adpcm_decoded[block_position * channels + 1]);
            }
        } else {
            hwaddr addr;
            if (stream) {
                addr = segment_offset + cbo * block_size;
            } else {
                uint32_t linear_addr = ba + cbo * (uint32_t)block_size;
                addr = get_data_ptr(d->regs[NV_PAPU_VPSGEADDR], 0xFFFFFFFF,
                                    linear_addr);
            }

            for (unsigned int channel = 0; channel < channels; channel++) {
                uint32_t ival;
                float fval;
                switch (sample_size) {
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_U8:
                    ival = ldub_phys(address_space_memory, addr);
                    fval = uint8_to_float((uint8_t)(ival & 0xff));
                    break;
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16:
                    ival = lduw_le_phys(address_space_memory, addr);
                    fval = int16_to_float((int16_t)(ival & 0xffff));
                    break;
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24:
                    ival = ldl_le_phys(address_space_memory, addr);
                    fval = int24_to_float(ival);
                    break;
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S32:
                    ival = ldl_le_phys(address_space_memory, addr);
                    fval = int32_to_float(ival);
                    break;
                default:
                    fval = 0.0f;
                    break;
                }
                samples[sample_count][channel] = fval;
                addr += container_size;
            }
        }

        if (!stereo) {
            samples[sample_count][1] = samples[sample_count][0];
        }
    }

    vp_stat_samples(v, samples, sample_count, stat_addr,
                    voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                   0xFFFFFFFF));
    if (!stream && loop && !adpcm && sample_count > 0)
        vp_ring_check(d, v, ba, ebo, (uint32_t)block_size,
                      cbo - (uint32_t)sample_count, samples, sample_count);

    if (cbo >= ebo) {
        if (stream) {
            d->vp.ssl[v].ssl_seg += 1;
            cbo = 0;
            if (d->vp.ssl[v].ssl_seg < d->vp.ssl[v].count[ssl_index]) {
                /* Move to next segment */
            } else {
                int next_index = (ssl_index + 1) % 2;
                if (apu_ssl_advance())
                    d->vp.ssl[v].count[ssl_index] = 0;
                d->vp.ssl[v].ssl_index = next_index;
                d->vp.ssl[v].ssl_seg = 0;
                set_notify_status(d, v, MCPX_HW_NOTIFIER_SSLA_DONE + ssl_index,
                                  NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
            }
        } else {
            if (loop) {
                cbo = lbo;
            } else {
                cbo = ebo;
                voice_off(d, (uint16_t)v);
            }
        }
    }

    voice_set_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_OFFSET,
                   NV_PAVS_VOICE_PAR_OFFSET_CBO, cbo);
    return sample_count;
}

/* ============================================================
 * Voice resampling (8-point Lagrange interpolation, the console's kernel)
 *
 * voice_resample interpolates between source frames at the pitch's ratio,
 * keeping its position and the last eight frames across calls in the
 * voice's filter state.
 * ============================================================ */

/* RECOMP_APU_RESAMPLE=linear interpolates between two samples only, for a
 * host short of CPU; the timing is the same. */
static int vp_resample_linear(void)
{
    static int linear = -1;
    if (linear < 0) {
        const char *e = getenv("RECOMP_APU_RESAMPLE");
        linear = e && !strcmp(e, "linear");
    }
    return linear;
}

/* Weights for the samples at nodes -3..4 of an output at u in [0,1) past
 * node 0: 8-point Lagrange interpolation. */
static void lagrange8_weights(float u, float w[8])
{
    static const float inv[8] = { -1.0f / 5040, 1.0f / 720, -1.0f / 240, 1.0f / 144,
                                  -1.0f / 144, 1.0f / 240, -1.0f / 720, 1.0f / 5040 };
    float pre[9], suf[9];

    pre[0] = suf[8] = 1.0f;
    for (int k = 0; k < 8; k++) pre[k + 1] = pre[k] * (u - (float)(k - 3));
    for (int k = 7; k >= 0; k--) suf[k] = suf[k + 1] * (u - (float)(k - 3));
    for (int k = 0; k < 8; k++) w[k] = pre[k] * suf[k + 1] * inv[k];
}

static inline float dot8(const float *w, const float *x)
{
#ifdef VP_SSE
    __m128 a = _mm_add_ps(_mm_mul_ps(_mm_loadu_ps(w), _mm_loadu_ps(x)),
                          _mm_mul_ps(_mm_loadu_ps(w + 4), _mm_loadu_ps(x + 4)));
    a = _mm_add_ps(a, _mm_movehl_ps(a, a));
    a = _mm_add_ss(a, _mm_shuffle_ps(a, a, 1));
    return _mm_cvtss_f32(a);
#else
    float r = 0.0f;
    for (int k = 0; k < 8; k++) r += w[k] * x[k];
    return r;
#endif
}

/* The most source samples one call takes in: 31 steps at the pitch ceiling
 * (3.8125) and a new voice's pending sample fit. */
#define RS_MAX_SRC (NUM_SAMPLES_PER_FRAME * 4 + 6)

/* Up to n outputs, stepping `step` source samples each, from the history and
 * `got` new source samples, taken in as the outputs reach them. Returns the
 * outputs made: fewer once the source runs out. A mono voice's two channels
 * are the same, so one is worked out. */
static int resample_run(float hist[2][8], float *pos, const float src[][2], int got,
                        float out[][2], int n, float step, int channels, int linear)
{
    float x[2][8 + RS_MAX_SRC], p = *pos;
    int in = 0, o;

    for (int ch = 0; ch < channels; ch++) {
        memcpy(x[ch], hist[ch], sizeof(hist[ch]));
        for (int i = 0; i < got; i++) x[ch][8 + i] = src[i][ch];
    }
    for (o = 0; o < n; o++) {
        float w[8];
        if (p >= 1.0f) {
            int adv = (int)p;
            if (adv > got - in) {           /* the source ran out */
                p -= (float)(got - in);
                in = got;
                break;
            }
            in += adv;
            p -= (float)adv;
        }
        if (p == 0.0f) {                    /* on a sample: no pitch change */
            for (int ch = 0; ch < channels; ch++) out[o][ch] = x[ch][in + 3];
        } else if (linear) {
            for (int ch = 0; ch < channels; ch++)
                out[o][ch] = x[ch][in + 3] + p * (x[ch][in + 4] - x[ch][in + 3]);
        } else {
            lagrange8_weights(p, w);
            for (int ch = 0; ch < channels; ch++) out[o][ch] = dot8(w, x[ch] + in);
        }
        if (channels == 1) out[o][1] = out[o][0];
        p += step;
    }
    for (int ch = 0; ch < 2; ch++)
        memcpy(hist[ch], x[ch < channels ? ch : 0] + in, sizeof(hist[ch]));
    *pos = p;
    return o;
}

static int voice_resample(MCPXAPUState *d, uint16_t v, float samples[][2],
                          int requested_num, float rate)
{
    /* `rate` is the output to source ratio the VP's pitch encodes
     * (libsamplerate's src_ratio): 1.088 for 44.1 kHz material at the 48 kHz
     * frame rate, so each output consumes 1/rate source samples.
     *
     * State per voice: the source samples at nodes -3..4 around the output
     * and the output's position rs_pos past node 0. A new voice starts on
     * silence with one sample pending, so it plays 4 samples late (node 4,
     * the newest, is the one fetched) and fetches, at pitch 1, exactly a
     * frame's samples each frame from where the last frame stopped. One more
     * pending would read a frame ahead by that sample for as long as the
     * voice plays: a voice that loops a 32-sample buffer rewritten every
     * frame (DirectSound plays mixbins back through the GP's scratch) then
     * mixes two frames in each, a click every 32 samples.
     * Source samples arrive from voice_get_samples in the voice's own
     * units; a shortfall (the voice ended or its stream ran dry) returns the
     * outputs that could be made, and keeps what was fetched. */
    MCPXAPUVoiceFilter *f = &d->vp.filters[v];
    float src[RS_MAX_SRC][2];
    const int max_src = RS_MAX_SRC;
    int channels = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                  NV_PAVS_VOICE_CFG_FMT_STEREO) ? 2 : 1;
    float step;
    int need, got, out;

    if (!(rate > 0.0f)) rate = 1.0f;
    step = 1.0f / rate;

    if (!f->rs_have) {
        memset(f->rs_hist, 0, sizeof(f->rs_hist));
        f->rs_pos = 1.0f;
        f->rs_have = 1;
    }

    /* Source samples the next requested_num outputs will step past, exactly:
     * every whole unit the last output's position reaches is a source sample
     * consumed. The last output's own step is left pending in rs_pos for the
     * next call, so nothing fetched here goes unused: fetching floor(rs_pos +
     * n * step) instead over-read by up to one sample a frame, which was
     * dropped, and the music came out 3 % fast. A step larger than the
     * buffer holds makes fewer outputs rather than lose source. */
    for (;;) {
        need = (int)floorf(f->rs_pos + (float)(requested_num - 1) * step);
        if (need <= max_src || requested_num <= 1) break;
        requested_num /= 2;
    }
    if (need > max_src) need = max_src;
    if (need < 0) need = 0;

    got = need > 0 ? voice_get_samples(d, v, src, need) : 0;
    if (got < 0) got = 0;

    out = resample_run(f->rs_hist, &f->rs_pos, (const float (*)[2])src, got,
                       samples, requested_num, step, channels, vp_resample_linear());
    if (out == 0 && got == 0) {
        /* Nothing new and nothing left to interpolate: the voice has stopped
         * or its stream is empty. voice_process treats 0 as an underrun and
         * a negative as the end; the voice's active bit says which. */
        int active = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                    NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
        return active ? 0 : -1;
    }
    return out;
}

/* ============================================================
 * Voice processing (main per-voice function)
 * ============================================================ */

/* A voice's eight mixbins and their target volumes. A 3D voice's first
 * four bins are the HRTF submixes, whatever its descriptor says. */
static void voice_get_routing(MCPXAPUState *d, uint16_t v, int bin[8],
                              uint16_t vol[8])
{
    bin[0] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V0BIN);
    bin[1] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V1BIN);
    bin[2] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V2BIN);
    bin[3] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V3BIN);
    bin[4] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V4BIN);
    bin[5] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V5BIN);
    bin[6] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_V6BIN);
    bin[7] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_V7BIN);

    if (v < MCPX_HW_MAX_3D_VOICES) {
        bin[0] = d->vp.hrtf_submix[0];
        bin[1] = d->vp.hrtf_submix[1];
        bin[2] = d->vp.hrtf_submix[2];
        bin[3] = d->vp.hrtf_submix[3];
    }

    vol[0] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME0);
    vol[1] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME1);
    vol[2] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME2);
    vol[3] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME3);
    vol[4] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME4);
    vol[5] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME5);
    vol[6] = (uint16_t)(voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME6_B11_8) << 8);
    vol[6] |= (uint16_t)(voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME6_B7_4) << 4);
    vol[6] |= (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME6_B3_0);
    vol[7] = (uint16_t)(voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME7_B11_8) << 8);
    vol[7] |= (uint16_t)(voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME7_B7_4) << 4);
    vol[7] |= (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME7_B3_0);
}

/* ============================================================
 * Voices on the host mixer (RECOMP_APU_HWMIX, apu_hwmix.h)
 *
 * NULL unless the switch chose a back end: then a voice it takes is not
 * rendered here; the VP still steps its envelopes and pitch, and stores
 * the play offset and the end the back end reports.
 * ============================================================ */

const ApuHwMixOps *g_apu_hwmix;
static uint8_t s_hw_owned[MCPX_HW_MAX_VOICES];
/* Bins multipass voices read: in this frame so far, and in the last one. */
static uint32_t s_mp_bins_now, s_mp_bins_last;

/* RECOMP_APU_PEQ=0 leaves the parametric EQ out (voice_process). */
static int vp_peq_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_APU_PEQ");
        on = !(e && e[0] == '0');
    }
    return on;
}

/* An ADPCM voice's frames for the host mixer, decoded as
 * voice_get_samples decodes them (64 frames a block of 36 bytes per
 * channel, read through the scatter-gather table). */
static void vp_hw_read_adpcm(void *ctx, uint32_t ba, uint32_t channels, uint32_t frame,
                             uint32_t n, int16_t *dst)
{
    MCPXAPUState *d = (MCPXAPUState *)ctx;
    uint32_t block[9 * 2];
    int16_t pcm[65 * 2];
    uint32_t block_size = 36u * channels, have = 0xFFFFFFFFu;

    while (n--) {
        uint32_t bi = frame / ADPCM_SAMPLES_PER_BLOCK, pos = frame % ADPCM_SAMPLES_PER_BLOCK, c;
        if (bi != have) {
            uint32_t lin = ba + bi * block_size;
            for (uint32_t w = 0; w < 9 * channels; w++, lin += 4)
                block[w] = ldl_le_phys(address_space_memory,
                                       get_data_ptr(d->regs[NV_PAPU_VPSGEADDR], 0xFFFFFFFF, lin));
            adpcm_decode_block(pcm, (uint8_t *)block, block_size, (int)channels);
            have = bi;
        }
        for (c = 0; c < channels; c++)
            *dst++ = pcm[pos * channels + c];
        frame++;
    }
}

/* What a voice looks like to the host mixer this frame. */
static void vp_hw_in(MCPXAPUState *d, uint16_t v, float rate, float ea, int list,
                     ApuHwVoiceIn *in)
{
    int bin[8];

    memset(in, 0, sizeof(*in));
    in->voice = v;
    in->fmt = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFF);
    in->misc = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_MISC, 0xFFFFFFFF);
    voice_get_routing(d, v, bin, in->vol);
    for (int b = 0; b < 8; b++)
        in->bin[b] = (uint8_t)bin[b];
    in->submix_headroom = d->vp.submix_headroom;
    in->hrtf_headroom = (uint8_t)d->vp.hrtf_headroom;
    in->ea = ea;
    in->rate = rate;
    in->no_peq = !vp_peq_on();
    in->list = (uint8_t)list;
    in->mp_bins = s_mp_bins_last;
}

static void vp_hw_read(void *ctx, uint32_t linear, void *dst, uint32_t len)
{
    MCPXAPUState *d = (MCPXAPUState *)ctx;
    uint8_t *out = (uint8_t *)dst;

    while (len) {
        uint32_t room = TARGET_PAGE_SIZE - linear % TARGET_PAGE_SIZE;
        uint32_t n = len < room ? len : room;
        hwaddr a = get_data_ptr(d->regs[NV_PAPU_VPSGEADDR], 0xFFFFFFFF, linear);
        memcpy(out, mcpx_apu_phys(a), n);
        out += n;
        linear += n;
        len -= n;
    }
}

static bool vp_hw_voice(MCPXAPUState *d, uint16_t v, float rate, float ea, int list)
{
    ApuHwVoiceIn in;
    ApuHwVoiceIo io = { d, vp_hw_read, vp_hw_read_adpcm };
    uint32_t cbo = 0;
    bool ended = false;

    /* Most voices are refused for their kind alone: do not collect the rest
     * (bins, volumes, offsets) for those. */
    memset(&in, 0, sizeof(in));
    in.voice = v;
    in.fmt = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFF);
    in.misc = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_MISC, 0xFFFFFFFF);
    in.no_peq = !vp_peq_on();
    in.muted = voice_should_mute(v) || d->monitor.point == MCPX_APU_DEBUG_MON_VP;
    switch (apu_hwmix_classify(&in)) {
    case APU_HWV_MUTED: case APU_HWV_3D: case APU_HWV_MULTIPASS:
    case APU_HWV_STREAM: case APU_HWV_FORMAT: case APU_HWV_FILTER:
        break;                          /* as the back end will find too */
    default:
        vp_hw_in(d, v, rate, ea, list, &in);
        in.muted = false;               /* MUTED was ruled out above */
        break;
    }
    in.cbo = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_CBO);
    in.lbo = voice_get_mask(d, v, NV_PAVS_VOICE_CUR_PSH_SAMPLE,
                            NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO);
    in.ebo = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EBO);

    /* voice_reset_filters (VOICE_ON) clears gain_valid: a new start. */
    if (!g_apu_hwmix->voice(&in,
                            voice_get_mask(d, v, NV_PAVS_VOICE_CUR_PSL_START,
                                           NV_PAVS_VOICE_CUR_PSL_START_BA),
                            !d->vp.filters[v].gain_valid, &io, &cbo, &ended)) {
        if (s_hw_owned[v]) {
            /* Back on the software mix: from the play offset, with fresh
             * resampler and gain state. */
            s_hw_owned[v] = 0;
            voice_reset_filters(d, v);
        }
        return false;
    }
    s_hw_owned[v] = 1;
    d->vp.filters[v].gain_valid = true;
    voice_set_mask(d, v, NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_CBO, cbo);
    if (ended)
        voice_off(d, v);
    return true;
}

/* The per-voice low-pass filter over the last ~11 s, for the periodic line:
 * a resonant setting rings past full scale and is clamped before the voice's
 * volume, which distorts the voice while the bins stay low. APU thread only. */
static struct {
    unsigned frames, voice_frames, clamped;
    float in_peak, out_peak, fc_max, q_min;
    /* All voices: how many a frame mixes, and how far up they are pitched
     * (voice_resample does not band-limit, so above 1 aliases). */
    unsigned mixed, in_frame, most_in_frame, octave_up;
    float step_max;
} s_flt = { 0, 0, 0, 0.0f, 0.0f, 0.0f, 1.0f, 0, 0, 0, 0, 0.0f };

static void voice_process(MCPXAPUState *d,
                          float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                          float sample_buf[NUM_SAMPLES_PER_FRAME][2],
                          uint16_t v, int voice_list)
{
    assert(v < MCPX_HW_MAX_VOICES);
    bool stereo = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_STEREO) != 0;
    unsigned int channels = stereo ? 2 : 1;
    unsigned int output_channels = channels;
    bool paused = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                 NV_PAVS_VOICE_PAR_STATE_PAUSED) != 0;

    struct McpxApuDebugVoice *dbg = &g_dbg.vp.v[v];
    dbg->active = true;
    dbg->stereo = stereo;
    dbg->paused = paused;

    if (paused) return;

    /* Step filter envelope */
    float ef_value = voice_step_envelope(
        d, v, NV_PAVS_VOICE_CFG_ENV1, NV_PAVS_VOICE_CFG_ENVF,
        NV_PAVS_VOICE_CFG_MISC, NV_PAVS_VOICE_CFG_MISC_EF_RELEASERATE,
        NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EFLVL,
        NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, NV_PAVS_VOICE_PAR_STATE_EFCUR);
    if (ef_value < 0.0f) ef_value = 0.0f;
    if (ef_value > 1.0f) ef_value = 1.0f;

    int16_t p = (int16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                                         NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH);
    int8_t ps = (int8_t)voice_get_mask(d, v, NV_PAVS_VOICE_CFG_ENV0,
                                        NV_PAVS_VOICE_CFG_ENV0_EF_PITCHSCALE);
    if (s_vp_fast < 0)
        vp_fast_init();
    float rate = vp_rate(v, p + ps * 32 * ef_value);
    dbg->rate = rate;
    s_flt.mixed++;
    s_flt.in_frame++;
    if (1.0f / rate > s_flt.step_max) s_flt.step_max = 1.0f / rate;
    if (rate < 0.5f) s_flt.octave_up++;

    /* Step amplitude envelope */
    float ea_value = voice_step_envelope(
        d, v, NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENVA,
        NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE,
        NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_EALVL,
        NV_PAVS_VOICE_CUR_ECNT_EACOUNT, NV_PAVS_VOICE_PAR_STATE_EACUR);
    if (ea_value < 0.0f) ea_value = 0.0f;
    if (ea_value > 1.0f) ea_value = 1.0f;

    if (g_apu_hwmix && vp_hw_voice(d, v, rate, ea_value, voice_list))
        return;

    float samples[NUM_SAMPLES_PER_FRAME][2];
    memset(samples, 0, sizeof(samples));

    bool multipass = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                    NV_PAVS_VOICE_CFG_FMT_MULTIPASS) != 0;
    dbg->multipass = multipass;

    if (multipass) {
        /* Read from multipass bin */
        int mp_bin = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                    NV_PAVS_VOICE_CFG_FMT_MULTIPASS_BIN);
        dbg->multipass_bin = (uint8_t)mp_bin;
        s_mp_bins_now |= 1u << (mp_bin & 31);
        if (g_apu_hwmix && g_apu_hwmix->place) {
            /* the group voices the host mixer took follow this voice */
            ApuHwVoiceIn pin;
            vp_hw_in(d, v, rate, ea_value, voice_list, &pin);
            g_apu_hwmix->place(&pin, mp_bin);
        }
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            samples[i][0] = mixbins[mp_bin][i];
            samples[i][1] = mixbins[mp_bin][i];
        }
        /* In the per-voice statistics as address 0xFFFFFF00 + the bin. */
        vp_stat_samples(v, (const float (*)[2])samples, NUM_SAMPLES_PER_FRAME,
                        0xFFFFFF00u | (uint32_t)mp_bin,
                        voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFF));
        bool clear_mix = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                        NV_PAVS_VOICE_CFG_FMT_CLEAR_MIX) != 0;
        if (clear_mix) {
            memset(&mixbins[mp_bin][0], 0, sizeof(mixbins[0]));
        }
    } else {
        int empty = 0;
        for (int sample_count = 0; sample_count < NUM_SAMPLES_PER_FRAME;) {
            int active = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                        NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
            if (!active) return;
            int count = voice_resample(d, v, &samples[sample_count],
                                       NUM_SAMPLES_PER_FRAME - sample_count, rate);
            if (count < 0) break;
            /* An active voice that keeps producing nothing is an underrun,
             * not a reason to spin. Asking it again at once cannot change the
             * answer, and this loop holds d->lock: Burnout 3's vehicle select
             * sat here indefinitely while the title waited in voice_lock. */
            if (count == 0 && ++empty > 4) break;
            sample_count += count;
        }
    }

    int active = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    if (!active) return;

    int bin[8];
    uint16_t vol[8];
    voice_get_routing(d, v, bin, vol);

    for (int i = 0; i < 8; i++) {
        dbg->bin[i] = (uint8_t)bin[i];
        dbg->vol[i] = vol[i];
    }
    if (s_vstat_on > 0) {
        s_vstat[v].ea = ea_value;
        s_vstat[v].rate = rate;
        s_vstat[v].vol0 = vol[0]; s_vstat[v].vol1 = vol[1];
        s_vstat[v].bin0 = (uint8_t)bin[0]; s_vstat[v].bin1 = (uint8_t)bin[1];
        for (int b = 0; b < 8; b++) {
            s_vstat[v].vols[b] = vol[b];
            s_vstat[v].bins[b] = (uint8_t)bin[b];
        }
        s_vstat[v].list = (uint8_t)voice_list;
        s_vstat[v].order = (uint16_t)s_vorder;
        s_vstat[v].fmode = (uint8_t)voice_get_mask(d, v, NV_PAVS_VOICE_CFG_MISC,
                                                   NV_PAVS_VOICE_CFG_MISC_FMODE);
        s_vstat[v].peqq = (uint8_t)((voice_get_mask(d, v, NV_PAVS_VOICE_CFG_MISC,
                                                     0xFFFFFFFF) >> 18) & 7);
        s_vstat[v].fca = voice_get_mask(d, v, NV_PAVS_VOICE_TAR_FCA, 0xFFFFFFFF);
        s_vstat[v].fcb = voice_get_mask(d, v, NV_PAVS_VOICE_TAR_FCB, 0xFFFFFFFF);
        s_vstat[v].hrtf = v < MCPX_HW_MAX_3D_VOICES
            ? (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CFG_HRTF_TARGET,
                                       NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE)
            : HRTF_NULL_HANDLE;
        s_vstat_dev = d;
    }
    s_vorder++;

    if (voice_should_mute(v)) return;

    /* Low-pass filter */
    int fmode = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_MISC,
                               NV_PAVS_VOICE_CFG_MISC_FMODE);
    bool lpf = false;
    if (v < MCPX_HW_MAX_3D_VOICES) {
        lpf = (fmode == 1);
    } else {
        lpf = stereo ? (fmode == 1) : (fmode & 1) != 0;
    }
    /* RECOMP_APU_DLS2=0 leaves the DLS2 lowpass out; =flat keeps it without
     * its resonance (Q 1). Diagnostics: which voice filter colours a sound. */
    static int dls2_mode = -1;
    if (dls2_mode < 0) {
        const char *e = getenv("RECOMP_APU_DLS2");
        dls2_mode = !e ? 1 : e[0] == '0' ? 0 : e[0] == 'f' ? 2 : 1;
    }
    if (dls2_mode == 0)
        lpf = false;
    if (lpf) {
        s_flt.voice_frames++;
        for (int ch = 0; ch < 2; ch++) {
            int16_t fc = (int16_t)voice_get_mask(
                d, v, NV_PAVS_VOICE_TAR_FCA + (ch % channels) * 4,
                NV_PAVS_VOICE_TAR_FCA_FC0);
            float fc_f = vp_lowpass_fc(v, ch, fc);
            uint16_t q = (uint16_t)voice_get_mask(
                d, v, NV_PAVS_VOICE_TAR_FCA + (ch % channels) * 4,
                NV_PAVS_VOICE_TAR_FCA_FC1);
            float q_f = clampf(q / (1.0f * 0x8000), 0.079407f, 1.0f);
            if (dls2_mode == 2)
                q_f = 1.0f;
            sv_filter *filter = &d->vp.filters[v].svf[ch];
            setup_svf(filter, fc_f, q_f, F_LP);
            if (fc_f > s_flt.fc_max) s_flt.fc_max = fc_f;
            if (q_f < s_flt.q_min) s_flt.q_min = q_f;
            if (s_vp_fast > 1 && F_R > 0) {
                if (ch == 1 && channels == 1) {    /* the same input and state */
                    sv_filter *l = &d->vp.filters[v].svf[0];
                    filter->h = l->h; filter->b = l->b; filter->l = l->l;
                    filter->n = l->n; filter->p = l->p;
                    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
                        samples[i][1] = samples[i][0];
                } else {
                    vp_lowpass(filter, samples, ch);
                }
                continue;
            }
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                float in = fabsf(samples[i][ch]);
                samples[i][ch] = run_svf(filter, samples[i][ch]);
                {
                    float a = fabsf(samples[i][ch]);
                    if (in > s_flt.in_peak) s_flt.in_peak = in;
                    if (a > s_flt.out_peak) s_flt.out_peak = a;
                    if (a > 1.0f) s_flt.clamped++;
                }
                /* Not clipped here: a resonant lowpass peaks above full
                 * scale before the voice's volume brings it down, and a
                 * title tunes those together. The mixbins are limited where
                 * they meet the DSP. */
            }
        }
    }

    /* Parametric EQ: DSFILTER_MODE_PARAMEQ (2), and the EQ half of
     * DSFILTER_MODE_MULTI (3, after the DLS2 lowpass above), on mono 2D
     * voices. One peaking band: x + g * band, the band normalised to unity
     * at its centre. DirectSound's SetFilter puts the centre in FCB's low
     * word (the same octave code as the DLS2 cutoff: 4096 * log2(2 sin(pi f
     * / 48000))), the gain in its high word and the width in CFG_MISC bits
     * 18-20. As the XDK documents them: the width code n gives Q = 2^-n (0
     * narrowest, 7 widest); 0x0000-0x7FFF boosts and 0xC000-0xDFFF cuts,
     * from none at 0xC000 to the deepest at 0xDFFF; other values do nothing
     * here. XACT documents the two as one signed number, -8192 to 32767, so
     * they share a scale: the deepest cut takes the whole band out (-1 at
     * -8192), which makes 8192 a boost of +1 and 32767 one of +4. The band
     * comes from a trapezoidal state-variable filter, stable at every width.
     * Without it a title that shapes a sound with the EQ -- an engine whose
     * layers are boosted as the revs change -- loses that boost and follows
     * the lowpass alone. RECOMP_APU_PEQ=0 leaves the EQ out. */
    if (vp_peq_on() && v >= MCPX_HW_MAX_3D_VOICES && !stereo && (fmode & 2)) {
        uint32_t fcb = voice_get_mask(d, v, NV_PAVS_VOICE_TAR_FCB, 0xFFFFFFFF);
        uint32_t misc = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_MISC, 0xFFFFFFFF);
        uint16_t gw = (uint16_t)(fcb >> 16);
        float gain = gw < 0x8000 ? gw / 8192.0f
                   : (gw >= 0xC000 && gw < 0xE000) ? -(gw - 0xC000) / 8192.0f : 0.0f;
        if (gain != 0.0f) {
            float half = 0.5f * powf(2.0f, (int16_t)(fcb & 0xFFFF) / 4096.0f);
            float w = asinf(clampf(half, 0.0001f, 0.999f));    /* pi f / 48000 */
            float g = tanf(fminf(w, 1.5f));
            float k = ldexpf(1.0f, (int)((misc >> 18) & 7));    /* 1 / Q */
            float a1 = 1.0f / (1.0f + g * (g + k)), a2 = g * a1, a3 = g * a2;
            MCPXAPUVoiceFilter *pf = &d->vp.filters[v];
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                float x = samples[i][0];
                float v3 = x - pf->peq_s2;
                float v1 = a1 * pf->peq_s1 + a2 * v3;
                float v2 = pf->peq_s2 + a2 * pf->peq_s1 + a3 * v3;
                float y;
                pf->peq_s1 = 2.0f * v1 - pf->peq_s1;
                pf->peq_s2 = 2.0f * v2 - pf->peq_s2;
                y = x + gain * k * v1;     /* not clipped: as the lowpass */
                samples[i][0] = samples[i][1] = y;
            }
        } else {
            d->vp.filters[v].peq_s1 = d->vp.filters[v].peq_s2 = 0.0f;
        }
    }

    /* I3DL2 on 3D voices (filter modes 1-3): a one-pole lowpass on each of a
     * 3D voice's two paths, as DirectSound's I3DL2 source computes them for
     * occlusion and obstruction. The direct path goes through the HRTF to
     * the voice's four HRTF submixes; the reflected path feeds its other
     * mixbins (the room sends), mono -- they took one ear of the HRTF output
     * before, though the HRTF only feeds its own submixes. FCB holds the
     * poles, direct in the low word and reflected in the high word, each
     * a / 65536 for y = (1 - a) x + a y[-1]; 0 leaves the path unfiltered.
     * RECOMP_APU_I3DL2=0 leaves both out (the earlier routing). */
    static int i3dl2_on = -1;
    float send_buf[NUM_SAMPLES_PER_FRAME];
    const float *send = NULL;            /* what a 3D voice's bins 4-7 take */
    if (i3dl2_on < 0) {
        const char *e = getenv("RECOMP_APU_I3DL2");
        i3dl2_on = !(e && e[0] == '0');
    }
    if (i3dl2_on && v < MCPX_HW_MAX_3D_VOICES) {
        MCPXAPUVoiceFilter *pf = &d->vp.filters[v];
        if (fmode != 0) {
            uint32_t fcb = voice_get_mask(d, v, NV_PAVS_VOICE_TAR_FCB, 0xFFFFFFFF);
            float ad = (float)(fcb & 0xFFFF) / 65536.0f;
            float ar = (float)(fcb >> 16) / 65536.0f;
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                float x = samples[i][0];
                pf->i3dl2_d = x + ad * (pf->i3dl2_d - x);
                pf->i3dl2_r = x + ar * (pf->i3dl2_r - x);
                send_buf[i] = pf->i3dl2_r;
                samples[i][0] = samples[i][1] = pf->i3dl2_d;
            }
        } else {
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
                send_buf[i] = samples[i][0];
        }
        send = send_buf;
    }

    /* HRTF processing for 3D voices. RECOMP_APU_HRTF=0 turns it off: it is
     * on by default (xemu's), and so far checked on one title. */
    static int hrtf_on = -1;
    if (hrtf_on < 0) {
        const char *e = getenv("RECOMP_APU_HRTF");
        hrtf_on = !(e && e[0] == '0');
    }
    if (v < MCPX_HW_MAX_3D_VOICES && g_config.audio.hrtf && hrtf_on) {
        uint16_t hrtf_handle =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CFG_HRTF_TARGET,
                                     NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE);
        if (hrtf_handle != HRTF_NULL_HANDLE) {
            hrtf_filter_process(&d->vp.filters[v].hrtf, samples, samples);
            output_channels = 2;
        }
    }

    /* A frame of zeros (after the filters) adds nothing to the bins: a voice
     * playing silence, or a multipass voice whose sources all went to the
     * host mixer (RECOMP_APU_VP_FAST). */
    bool zeros = s_vp_fast > 0 && s_vstat_on <= 0;
    for (int i = 0; zeros && i < NUM_SAMPLES_PER_FRAME; i++)
        if (samples[i][0] != 0.0f || samples[i][1] != 0.0f || (send && send[i] != 0.0f))
            zeros = false;

    /* Mix into bins */
    float chan[2][NUM_SAMPLES_PER_FRAME];
    bool split = s_vp_fast > 1 && s_vstat_on <= 0 && !zeros;
    for (int i = 0; split && i < NUM_SAMPLES_PER_FRAME; i++) {
        chan[0][i] = samples[i][0];
        chan[1][i] = samples[i][1];
    }
    for (int b = 0; b < 8; b++) {
        float g = ea_value;
        float hr;
        if ((v < MCPX_HW_MAX_3D_VOICES) && (b < 4)) {
            hr = (float)(1 << d->vp.hrtf_headroom);
        } else {
            hr = (float)(1 << d->vp.submix_headroom[bin[b]]);
        }
        g *= attenuate(vol[b]) / hr;
        /* The volumes are target registers: the hardware moves the level
         * toward them rather than jumping. Stepping to each frame's level
         * every 32 samples turned a voice whose volume the title changes
         * every frame (an engine that follows the revs) into a buzz at the
         * frame rate. Ramp from the gain the last frame ended on. */
        MCPXAPUVoiceFilter *f = &d->vp.filters[v];
        float g0 = f->gain_valid ? f->gain_prev[b] : g;
        float step = (g - g0) / NUM_SAMPLES_PER_FRAME;
        f->gain_prev[b] = g;
        if (zeros || (g0 == 0.0f && g == 0.0f && s_vp_fast > 0 && s_vstat_on <= 0))
            continue;                   /* silent all frame (RECOMP_APU_VP_FAST) */
        /* A 3D voice's first four bins are its HRTF submixes, which
         * DirectSound sets to front-left, back-left, front-right, back-right
         * (SET_HRTF_SUBMIXES 6, 8, 7, 9): the left ear feeds the first two,
         * the right ear the last two. Alternating them sent the left ear to
         * both front speakers and the right ear to the back pair. */
        int ch = b % output_channels;
        if (v < MCPX_HW_MAX_3D_VOICES && b < 4 && output_channels == 2)
            ch = b >> 1;
        if (split) {
            vp_mix_bin(mixbins[bin[b]], send && b >= 4 ? send : chan[ch], g0, step);
            continue;
        }
        if (send && b >= 4) {
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
                mixbins[bin[b]][i] += (g0 + step * (i + 1)) * send[i];
            continue;
        }
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            mixbins[bin[b]][i] +=
                (g0 + step * (i + 1)) * samples[i][ch];
        }
        if (s_vstat_on > 0 && bin[b] <= 9) {
            /* Speaker feeds (bins 0-9): even left, odd right. */
            double e = 0;
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                float y = (g0 + step * (i + 1)) * samples[i][ch];
                e += (double)y * y;
            }
            s_vstat[v].outsq[bin[b] & 1] += e;
        }
    }
    d->vp.filters[v].gain_valid = true;

    /* VP monitor mix */
    if (d->monitor.point == MCPX_APU_DEBUG_MON_VP) {
        float g = 0.0f;
        for (int b = 0; b < 8; b++) {
            float hr = (float)(1 << d->vp.submix_headroom[bin[b]]);
            float bg = attenuate(vol[b]) / hr;
            if (bg > g) g = bg;
        }
        g *= ea_value;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            sample_buf[i][0] += g * samples[i][0];
            sample_buf[i][1] += g * samples[i][1];
        }
    }

    (void)voice_list;
}

/* ============================================================
 * VP Frame - Process all voice lists
 *
 * Simplified single-threaded version (no worker threads initially)
 * ============================================================ */

/* RECOMP_APU_TRACE: every 60 VP frames, each active voice's play offset and
 * end offset, in samples (CBO and EBO as the VP holds them). A title that
 * times video or game events off a voice's play position follows this
 * clock; set against the flip count it shows whether audio runs fast or
 * slow relative to the frames. */
static unsigned s_pos_frames;

static void vp_trace_positions(MCPXAPUState *d)
{
    if (s_vstat_on < 0)
        vp_stat_init();
    if (!s_trace_full || ++s_pos_frames % 60)
        return;

    for (int list = 0; list < 3; list++) {
        uint32_t h = d->regs[voice_list_regs[list].top];
        for (int i = 0; h != 0xFFFF && i < MCPX_HW_MAX_VOICES; i++) {
            uint16_t v = (uint16_t)h;
            if (voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                               NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE))
                fprintf(stderr, "[APU] voice %u pos=%u/%u\n", (unsigned)v,
                        voice_get_mask(d, v, NV_PAVS_VOICE_PAR_OFFSET,
                                       NV_PAVS_VOICE_PAR_OFFSET_CBO),
                        voice_get_mask(d, v, NV_PAVS_VOICE_PAR_NEXT,
                                       NV_PAVS_VOICE_PAR_NEXT_EBO));
            h = voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                               NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
        }
    }
}

/* False, with nothing done, while the sequencer is off. */
bool mcpx_apu_vp_frame(MCPXAPUState *d,
                        float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    /* Idle voices found by the walk: the first in walk order, and the first
     * after the voice trapped last time. */
    uint16_t first_idle = 0xFFFF, next_idle = 0xFFFF;
    bool past_last = d->vp.idle_trap_last == 0xFFFF;
    bool first_starting = false, next_starting = false;
    static unsigned left_in_walk, self_linked;

    if (!walk_begin(d))
        return false;
    memset(d->vp.sample_buf, 0, sizeof(d->vp.sample_buf));
    if (s_vp_fast < 0)
        vp_fast_init();
    vp_voice_pages(d);
    s_vorder = 0;
    s_mp_bins_last = s_mp_bins_now;
    s_mp_bins_now = 0;

    for (int list = 0; list < 3; list++) {
        hwaddr top, current, next;
        top = voice_list_regs[list].top;
        current = voice_list_regs[list].current;
        next = voice_list_regs[list].next;

        d->regs[current] = d->regs[top];
        uint16_t prev = 0xFFFF;

        for (int i = 0; d->regs[current] != 0xFFFF; i++) {
            if (i >= MCPX_HW_MAX_VOICES) {
                DPRINTF("Voice list contains invalid entry!\n");
                break;
            }

            uint16_t v = (uint16_t)d->regs[current];
            VP_WALK_HOOK(d, v);
            d->regs[next] = voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                               NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
            /* Read before the active bit: VOICE_ON clears it after. */
            bool starting = v < MCPX_HW_MAX_VOICES && d->vp.voice_starting[v];
            bool idle = !voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                        NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);

            /* A voice linked to itself, as DirectSound links one it takes out.
             * If the list has been led past it since, go on from there. If
             * not, the list and DirectSound's own order have come apart: the
             * walk ends here, or it would go round for ever. An idle one is
             * not trapped on, as the title has taken it out already. The
             * list is never written here: it is the title's. */
            if (d->regs[next] == v) {
                uint16_t now = list_after(d, top, prev);

                if (now != v) {
                    walk_fault(&left_in_walk, list, v, prev,
                               "was taken out while the lists were walked");
                    d->regs[current] = now;
                    continue;
                }
                walk_fault(&self_linked, list, v, prev,
                           "is still listed: the voices behind it are lost");
                d->regs[next] = 0xFFFF;
                if (idle)
                    break;
            }

            if (idle) {
                if (first_idle == 0xFFFF) {
                    first_idle = v;
                    first_starting = starting;
                }
                if (past_last && next_idle == 0xFFFF) {
                    next_idle = v;
                    next_starting = starting;
                }
            } else {
                /* Process voice directly (single-threaded) */
                voice_spin_lock(d, v);
                voice_process(d, mixbins, d->vp.sample_buf, v, list);
                voice_spin_unlock(d, v);
            }
            if (v == d->vp.idle_trap_last)
                past_last = true;
            prev = v;
            d->regs[current] = d->regs[next];
        }
    }

    /* One trap at a time: a second idle voice in the same frame would
     * overwrite FEDECPARAM before the ISR has read the first; the rest trap
     * on later frames, once the ISR has resumed the front end. Each frame
     * takes the next idle voice after the one trapped last, wrapping round.
     * Starting from the list head every frame starved the voices behind one
     * the title leaves listed: DirectSound frees a multi-voice stream only on
     * its last voice's notice and ignores the others, and MechAssault spun
     * for ever stopping its menu music (voice 0xF2 trapped every frame, 0xF4
     * never). */
    {
        uint16_t pick = next_idle != 0xFFFF ? next_idle : first_idle;
        /* Under s_fe_lock: a title method is either done before the trap or
         * queued behind it (mcpx_apu_vp_write). The walk ends in the same
         * step, so a title that sees the trap or the pause has the lists to
         * itself. */
        AcquireSRWLockExclusive(&s_fe_lock);
        if (pick != 0xFFFF) {
            /* Not idle: a title's VOICE_ON had listed it and not yet made it
             * active when the walk passed, or has made it active since. No
             * trap then: DirectSound's routine would take a playing voice out
             * of its list, and a buffer stopped later would wait for ever for
             * it to go idle. The voice is walked again next frame. */
            bool started = (next_idle != 0xFFFF ? next_starting : first_starting)
                || voice_get_mask(d, pick, NV_PAVS_VOICE_PAR_STATE,
                                  NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
            /* Stopped during this walk: the title wants no trap now either. */
            if (!fe_trapped(d) && !started && mcpx_apu_seq_on(d)) {
                fe_method(d, SE2FE_IDLE_VOICE, pick);
                d->vp.idle_trap_last = pick;
            }
        }
        d->vp.walking = 0;
        ReleaseSRWLockExclusive(&s_fe_lock);
    }

    if (g_apu_hwmix)
        g_apu_hwmix->frame_end();
    vp_trace_positions(d);
    vp_stat_report();
    if (s_flt.in_frame > s_flt.most_in_frame) s_flt.most_in_frame = s_flt.in_frame;
    s_flt.in_frame = 0;
    if (++s_flt.frames % 16384 == 1) {
        fprintf(stderr, "[APU-VP] low-pass: %u voice frames filtered, input peak %.2f, output"
                        " peak %.2f, %u samples above full scale after the filter; fc max %.3f,"
                        " q min %.3f\n",
                s_flt.voice_frames, s_flt.in_peak, s_flt.out_peak, s_flt.clamped,
                s_flt.fc_max, s_flt.q_min);
        fprintf(stderr, "[APU-VP] voices: %u voice frames mixed, at most %u in a frame;"
                        " %u pitched more than an octave up, highest step %.2f\n",
                s_flt.mixed, s_flt.most_in_frame, s_flt.octave_up, s_flt.step_max);
        s_flt.voice_frames = s_flt.clamped = 0;
        s_flt.in_peak = s_flt.out_peak = s_flt.fc_max = 0.0f;
        s_flt.q_min = 1.0f;
        s_flt.mixed = s_flt.most_in_frame = s_flt.octave_up = 0;
        s_flt.step_max = 0.0f;
    }
    if (s_ring_on > 0 && ++s_ring_frames % 1500 == 0)
        vp_ring_report(++s_ring_secs);

    /* VP monitor output */
    if (d->monitor.point == MCPX_APU_DEBUG_MON_VP) {
        int16_t isamp[NUM_SAMPLES_PER_FRAME * 2];
        src_float_to_short_array((float *)d->vp.sample_buf, isamp,
                                 NUM_SAMPLES_PER_FRAME * 2);
        int off = (d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            d->monitor.frame_buf[off + i][0] += isamp[2 * i];
            d->monitor.frame_buf[off + i][1] += isamp[2 * i + 1];
        }
        memset(d->vp.sample_buf, 0, sizeof(d->vp.sample_buf));
        memset(mixbins, 0, sizeof(float) * NUM_MIXBINS * NUM_SAMPLES_PER_FRAME);
    }
    return true;
}

/* ============================================================
 * VP Init / Finalize / Reset
 * ============================================================ */

void mcpx_apu_vp_init(MCPXAPUState *d)
{
    /* Single-threaded - no worker dispatch needed */
    (void)d;
}

/* Shutdown, after the frame thread has stopped: close the voice dumps, free
 * the ring monitors and clear the statistics, so a new instance reads the
 * switches again and starts from nothing. */
void mcpx_apu_vp_finalize(MCPXAPUState *d)
{
    (void)d;
    if (s_vdump)
        fclose(s_vdump);
    s_vdump = NULL;
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        if (s_vdump_all[v])
            fclose(s_vdump_all[v]);
        s_vdump_all[v] = NULL;
        free(s_ring[v]);
        s_ring[v] = NULL;
    }
    memset(s_vdump_failed, 0, sizeof(s_vdump_failed));
    memset(s_vstat, 0, sizeof(s_vstat));
    s_vstat_on = -1;
    s_vdump_voice = -1;
    s_vstat_frames = s_vstat_secs = s_pos_frames = 0;
    s_ring_on = -1;
    s_ring_logged = 0;
    s_ring_frames = s_ring_secs = 0;
    memset(s_hw_owned, 0, sizeof(s_hw_owned));
}

void mcpx_apu_vp_reset(MCPXAPUState *d)
{
    d->vp.ssl_base_page = 0;
    d->vp.hrtf_headroom = 0;
    memset(d->vp.ssl, 0, sizeof(d->vp.ssl));
    memset(d->vp.hrtf_submix, 0, sizeof(d->vp.hrtf_submix));
    memset(d->vp.submix_headroom, 0, sizeof(d->vp.submix_headroom));
    memset((void *)d->vp.voice_locked, 0, sizeof(d->vp.voice_locked));
    d->vp.idle_trap_last = 0xFFFF;
    for (int v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        hrtf_filter_init(&d->vp.filters[v].hrtf);
    }
}
