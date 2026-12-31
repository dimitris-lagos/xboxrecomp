/*
 * apu_fx_stage.c -- the "approximate effects" DSP stage (RECOMP_APU_HWMIX=fx).
 *
 * With fx the GP never runs: the title's effects image is read instead of
 * executed. What runs here, all on the APU frame thread:
 *
 *   - the loader's commands (apu_fx_doorbell, from the doorbell poll in
 *     apu_dsp.c): what the GP's loader would do with X and Y memory, so
 *     DirectSound finds the effect state it reads back (GetEffectData reads
 *     the state through the GP window; CommitI3DL2Listener computes the
 *     reverb from it). On an image download the image is judged
 *     (apu_fx_parse_image, apu_fx_route): one fx can stand in for keeps the
 *     GP off for the run; any other gives the GP back before the loader's
 *     command is answered, so the GP takes that command itself and today's
 *     path runs (the output stays on OpenAL, apu_openal.c).
 *   - the DSP stage (apu_fx_frame, from mcpx_apu_dsp_frame): the bins folded
 *     to the dry front pair and the reverb send (apu_fx_fold), which goes to
 *     the device with the period (apu_fx_wet_take);
 *   - the reverb parameters: every FX_POLL frames the reverbs' parameter
 *     words in X memory are hashed; a change seen twice in a row is turned
 *     into EFX values and handed to the device (apu_fx_device_reverb);
 *   - one [APU-FX] line every 10 s.
 */
#include "apu_state.h"
#include "apu_gp.h"
#include "apu_fx.h"
#include "../kernel/xbox_memory_layout.h"   /* XBOX_HOST_ADDR */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GP_WINDOW     0xFE830000u
#define GP_X_WORDS    0x0C00u
#define GP_Y_WORDS    0x0800u
#define FX_PERIOD     (8 * APU_FX_FRAME)
#define FX_POLL       16u          /* frames between parameter checks */
#define FX_STAT       15000u       /* frames: 10 s */
#define FX_PARAM_LINES 24u

typedef enum { FX_OFF = 0, FX_WAIT, FX_ON, FX_GP } FxState;

static struct {
    FxState    state;
    unsigned   slots;
    ApuFxImage img;
    ApuFxRoute route;
    uint32_t   seen[APU_FX_MAX_REVERBS], applied[APU_FX_MAX_REVERBS];
    int        have_applied;
    float      wet_scale, trim, level;
    float      wet[FX_PERIOD];
    unsigned   poll, param_lines;
    /* since the last line */
    unsigned   frames, fx_frames, updates, commands;
    unsigned   gain_updates, gains_applied; /* mixer gain changes seen, applied */
    double     dry_e, wet_e;
} s_fx;

static const char *state_name(FxState s)
{
    switch (s) {
    case FX_WAIT: return "waiting for the effects image (GP off, plain mixdown)";
    case FX_ON:   return "reverb on EFX, GP off";
    case FX_GP:   return "the GP runs the image (today's DSP stage), output on OpenAL";
    default:      return "off";
    }
}

void apu_fx_stage_start(unsigned slots)
{
    const char *trim = getenv("RECOMP_APU_FX_WET_DB");

    memset(&s_fx, 0, sizeof(s_fx));
    s_fx.state = FX_WAIT;
    s_fx.slots = slots ? (slots > APU_FX_MAX_REVERBS ? APU_FX_MAX_REVERBS : slots) : 1;
    s_fx.wet_scale = s_fx.level = 1.0f;
    s_fx.trim = trim && *trim ? powf(10.0f, (float)atof(trim) / 20.0f) : 1.0f;
    mcpx_apu_gp_set_bypass(1);
    fprintf(stderr, "[APU-FX] fx: the GP stays off; waiting for the effects image"
                    " (%u effect slot%s, reverb send trim x%.2f)\n",
            s_fx.slots, s_fx.slots == 1 ? "" : "s", s_fx.trim);
}

void apu_fx_stage_stop(void)
{
    if (s_fx.state == FX_WAIT || s_fx.state == FX_ON)
        mcpx_apu_gp_set_bypass(0);
    s_fx.state = FX_OFF;
}

int apu_fx_stage_on(void)
{
    return s_fx.state != FX_OFF;
}

void apu_fx_wet_level(float level)
{
    s_fx.level = level;
}

static void give_gp_back(const char *why)
{
    fprintf(stderr, "[APU-FX] %s: the GP runs the effects image (today's DSP stage);"
                    " the output stays on OpenAL\n", why);
    s_fx.state = FX_GP;
    for (unsigned k = 0; k < APU_FX_MAX_REVERBS; k++)
        apu_fx_device_reverb(k, NULL, 0.0f);
    mcpx_apu_gp_set_bypass(0);
}

void apu_fx_ack_mode(int is_auto)
{
    if (!is_auto && (s_fx.state == FX_WAIT || s_fx.state == FX_ON))
        give_gp_back("RECOMP_APU_DSP_ACK is not auto, so fx cannot see the loader's commands");
}

/* ---- guest memory ------------------------------------------------------- */

/* The GP scratch through its scatter-gather table (NV_PAPU_GPSADDR): 8 bytes
 * an entry, the first word the address of a 4K chunk (any alignment). */
static int scratch_read(void *ctx, uint32_t off, uint32_t *out)
{
    MCPXAPUState *d = ctx;
    uint32_t sge = d->regs[NV_PAPU_GPSADDR], page;

    if (!sge)
        return 0;
    page = ldl_le_phys(address_space_memory, sge + (off / TARGET_PAGE_SIZE) * 8u);
    if (!page)
        return 0;
    *out = ldl_le_phys(address_space_memory, page + off % TARGET_PAGE_SIZE);
    return 1;
}

static uint32_t *gp_mem(uint32_t at)
{
    /* XBOX_HOST_ADDR: on a 32-bit host the window is not at base + VA. */
    return xbox_MemoryLayoutReady() ? (uint32_t *)XBOX_HOST_ADDR(GP_WINDOW + at) : NULL;
}

/* ---- the loader's commands ---------------------------------------------- */

static void log_image(void)
{
    unsigned count[APU_FXT_COUNT] = { 0 };
    char kinds[160];
    int len = 0;

    for (uint32_t i = 0; i < s_fx.img.count; i++)
        count[s_fx.img.fx[i].type]++;
    kinds[0] = 0;
    for (int t = 0; t < APU_FXT_COUNT && len < (int)sizeof(kinds) - 24; t++)
        if (count[t])
            len += snprintf(kinds + len, sizeof(kinds) - len, " %s x%u",
                            apu_fx_type_name((ApuFxType)t), count[t]);
    fprintf(stderr, "[APU-FX] effects image: %u effects (%s), signature %08X\n",
            s_fx.img.count, kinds + (kinds[0] == ' '), s_fx.img.signature);
}

int apu_fx_doorbell(MCPXAPUState *d, uint32_t bits)
{
    ApuFxScratch s = { d, scratch_read };
    ApuFxCmd c;
    uint32_t *x = gp_mem(NV_PAPU_GPXMEM), *y = gp_mem(NV_PAPU_GPYMEM);
    char why[200];

    if (s_fx.state != FX_WAIT && s_fx.state != FX_ON)
        return 1;
    if (!x || !y || !apu_fx_read_cmd(&s, &c)) {
        give_gp_back("the loader's command block cannot be read");
        return 0;
    }
    c.bits = bits;
    s_fx.commands++;
    if (bits & APU_FX_CMD_LOAD_CODE) {
        /* A new image: judge it before answering. */
        if (!apu_fx_parse_image(&s, &c, &s_fx.img, why, sizeof(why))) {
            give_gp_back(why);
            return 0;
        }
        log_image();
        if (apu_fx_loader_command(&s, &c, x, GP_X_WORDS, y, GP_Y_WORDS) < 0) {
            give_gp_back("the image's state does not fit X memory");
            return 0;
        }
        if (!apu_fx_route(&s_fx.img, x, GP_X_WORDS, &s_fx.route, why, sizeof(why))) {
            char line[260];
            snprintf(line, sizeof(line), "the image is not one fx can stand in for (%s)", why);
            give_gp_back(line);
            return 0;
        }
        fprintf(stderr, "[APU-FX] recognised: %u I3DL2 reverb%s on bin %d (X:$%04X%s",
                s_fx.route.reverbs, s_fx.route.reverbs == 1 ? "" : "s",
                s_fx.route.src_bin, s_fx.route.rv_x[0], s_fx.route.reverbs > 1 ? ", " : "");
        if (s_fx.route.reverbs > 1)
            fprintf(stderr, "X:$%04X", s_fx.route.rv_x[1]);
        fprintf(stderr, "), front gain %.3f%s%.3f, 3D bins 6/7 into the front pair at %.3f;"
                        " the GP stays off\n",
                s_fx.route.rv_gain[0], s_fx.route.reverbs > 1 ? " / " : "",
                s_fx.route.reverbs > 1 ? s_fx.route.rv_gain[1] : 0.0f, s_fx.route.xtalk);
        memset(s_fx.seen, 0, sizeof(s_fx.seen));
        s_fx.have_applied = 0;
        s_fx.poll = FX_POLL - 1;            /* read the parameters at once */
        s_fx.state = FX_ON;
        return 1;
    }
    if (apu_fx_loader_command(&s, &c, x, GP_X_WORDS, y, GP_Y_WORDS) < 0) {
        static unsigned shown;
        if (shown++ < 4)
            fprintf(stderr, "[APU-FX] loader command 0x%X: state words out of range"
                            " (X offset 0x%X, %u words); acknowledged\n",
                    bits, c.dsp_off, c.words);
    }
    return 1;
}

/* ---- the reverb parameters ---------------------------------------------- */

static void log_params(unsigned k, const ApuFxI3dl2 *p, const ApuFxEfx *e)
{
    if (s_fx.param_lines >= FX_PARAM_LINES) {
        if (s_fx.param_lines++ == FX_PARAM_LINES)
            fprintf(stderr, "[APU-FX] (further reverb parameter changes counted in the"
                            " 10 s line only)\n");
        return;
    }
    s_fx.param_lines++;
    fprintf(stderr, "[APU-FX] reverb %u (X:$%04X): I3DL2 reflections %.0f mB %.4f s,"
                    " reverb %.0f mB %.4f s, decay %.2f s HF ratio %.2f, room HF %.0f mB,"
                    " diffusion %.0f%%, density %.0f%% -> EFX reflections %.3f, late %.3f,"
                    " gain HF %.3f\n",
            k, s_fx.route.rv_x[k], p->reflections_mb, p->reflections_delay, p->reverb_mb,
            p->reverb_delay, p->decay_time, p->decay_hf_ratio, p->room_hf_mb, p->diffusion,
            p->density, e->reflections_gain, e->late_gain, e->gain_hf);
}

static void apply_params(const uint32_t *x)
{
    ApuFxI3dl2 p[APU_FX_MAX_REVERBS];
    ApuFxEfx e[APU_FX_MAX_REVERBS];
    float g[APU_FX_MAX_REVERBS] = { 0 }, top = 0.0f;
    unsigned n = s_fx.route.reverbs, used, k;

    for (k = 0; k < n; k++) {
        apu_fx_i3dl2_from_state(x + s_fx.route.rv_x[k], &p[k]);
        apu_fx_efx_from_i3dl2(&p[k], &e[k]);
        g[k] = s_fx.route.rv_gain[k] * s_fx.trim;
        log_params(k, &p[k], &e[k]);
    }
    used = n;
    if (n == 2 && (apu_fx_efx_same(&e[0], &e[1]) || s_fx.slots < 2)) {
        /* One slot: the same reverb twice is one at the sum of the gains;
         * two different ones on a device with one slot keep the louder. */
        if (apu_fx_efx_same(&e[0], &e[1])) {
            g[0] += g[1];
        } else if (g[1] * e[1].late_gain > g[0] * e[0].late_gain) {
            e[0] = e[1];
            g[0] = g[1];
        }
        used = 1;
    }
    /* A slot's gain stops at 1: the rest goes on the send itself. */
    for (k = 0; k < used; k++)
        if (g[k] > top)
            top = g[k];
    s_fx.wet_scale = top > 1.0f ? top : 1.0f;
    for (k = 0; k < APU_FX_MAX_REVERBS; k++)
        apu_fx_device_reverb(k, k < used ? &e[k] : NULL,
                             k < used ? g[k] / s_fx.wet_scale : 0.0f);
    s_fx.updates++;
}

static void poll_params(void)
{
    uint32_t *x = gp_mem(NV_PAPU_GPXMEM), h[APU_FX_MAX_REVERBS];
    int changed = 0, stable = 1;

    if (!x)
        return;
    /* The mixers' gains: a title crossfades its two reverbs with them (one
     * word each, so a single read is whole). */
    if (apu_fx_route_gains(&s_fx.route, x))
        changed = 1, s_fx.gain_updates++;
    for (unsigned k = 0; k < s_fx.route.reverbs; k++) {
        h[k] = apu_fx_i3dl2_state_hash(x + s_fx.route.rv_x[k]);
        if (!s_fx.have_applied || h[k] != s_fx.applied[k])
            changed = 1;
        if (h[k] != s_fx.seen[k])
            stable = 0;
        s_fx.seen[k] = h[k];
    }
    /* The CPU writes these words while we read: take a change once two
     * reads agree (or at once, the first time). */
    if (changed && (stable || !s_fx.have_applied || s_fx.gain_updates != s_fx.gains_applied)) {
        s_fx.gains_applied = s_fx.gain_updates;
        apply_params(x);
        memcpy(s_fx.applied, h, sizeof(h));
        s_fx.have_applied = 1;
    }
}

/* ---- the frame ---------------------------------------------------------- */

static void stats_line(void)
{
    ApuFxDeviceStats ds;
    double n = (double)s_fx.fx_frames * APU_FX_FRAME;

    apu_fx_device_stats(&ds);
    fprintf(stderr, "[APU-FX] 10 s: %u frames, %u by fx (%s); %u loader commands,"
                    " %u reverb updates; dry rms %.4f, reverb send rms %.4f (x%.2f);"
                    " OpenAL: %u buffers, %u dropped, underruns dry %u reverb %u,"
                    " %s on %s send\n",
            s_fx.frames, s_fx.fx_frames, state_name(s_fx.state), s_fx.commands,
            s_fx.updates, n > 0 ? sqrt(s_fx.dry_e / (2.0 * n)) : 0.0,
            n > 0 ? sqrt(s_fx.wet_e / n) : 0.0, s_fx.wet_scale * 1.0,
            ds.buffers, ds.dropped, ds.underruns_dry, ds.underruns_wet,
            ds.effect ? ds.effect : "-", ds.wet_format ? ds.wet_format : "-");
    s_fx.frames = s_fx.fx_frames = s_fx.updates = s_fx.commands = 0;
    s_fx.dry_e = s_fx.wet_e = 0.0;
}

int apu_fx_frame(MCPXAPUState *d, float bins[APU_FX_BINS][APU_FX_FRAME],
                 unsigned slice, float out[2][APU_FX_FRAME])
{
    float wet[APU_FX_FRAME];
    int on;

    (void)d;
    if (s_fx.state == FX_OFF)
        return 0;
    s_fx.frames++;
    on = s_fx.state == FX_ON;
    if (on) {
        if (++s_fx.poll >= FX_POLL) {
            s_fx.poll = 0;
            poll_params();
        }
        static ApuFxXtalk xtalk;
        apu_fx_fold(&s_fx.route, &xtalk, bins, out, wet);
        for (int i = 0; i < APU_FX_FRAME; i++) {
            s_fx.dry_e += (double)out[0][i] * out[0][i] + (double)out[1][i] * out[1][i];
            s_fx.wet_e += (double)wet[i] * wet[i];
            s_fx.wet[(slice % 8) * APU_FX_FRAME + i] = wet[i] * s_fx.wet_scale * s_fx.level;
        }
        s_fx.fx_frames++;
    }
    if (s_fx.frames >= FX_STAT)
        stats_line();
    return on;
}

void apu_fx_wet_take(float *dst, int n)
{
    int k = n < FX_PERIOD ? n : FX_PERIOD;
    memcpy(dst, s_fx.wet, k * sizeof(float));
    if (n > k)
        memset(dst + k, 0, (n - k) * sizeof(float));
    memset(s_fx.wet, 0, sizeof(s_fx.wet));
}
