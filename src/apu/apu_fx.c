/*
 * apu_fx.c -- device-independent half of the "approximate effects" path
 * (RECOMP_APU_HWMIX=fx): the loader's commands, the effects image, the
 * routing, the I3DL2 reverb's parameters and the fold. No device, no guest
 * memory: apu_fx_stage.c drives these, tests/apu_hwmix checks them. See
 * apu_fx.h for where the behaviour comes from.
 */
#include "apu_fx.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* The GP window as the CPU sees it: DirectSound's descriptor holds X and P
 * addresses there (one 32-bit word per DSP word). */
#define GP_WINDOW_X 0xFE830000u
#define GP_WINDOW_P 0xFE83A000u
#define GP_P_WORDS  0x1000u

/* ============================================================
 * The loader's command block
 * ============================================================ */

int apu_fx_read_cmd(const ApuFxScratch *s, ApuFxCmd *c)
{
    return s->read(s->ctx, APU_FX_CMD_BLOCK + 0x0, &c->dsp_off) &&
           s->read(s->ctx, APU_FX_CMD_BLOCK + 0x4, &c->code_words) &&
           s->read(s->ctx, APU_FX_CMD_BLOCK + 0x8, &c->src) &&
           s->read(s->ctx, APU_FX_CMD_BLOCK + 0xC, &c->words) &&
           s->read(s->ctx, APU_FX_CMD_BLOCK + 0x10, &c->bits);
}

int apu_fx_loader_command(const ApuFxScratch *s, const ApuFxCmd *c,
                          uint32_t *x, uint32_t x_words,
                          uint32_t *y, uint32_t y_words)
{
    uint32_t i, at, w;

    if (c->bits & APU_FX_CMD_LOAD_CODE) {
        /* As the loader does before a new program: X from $80 up and all
         * of Y to zero. */
        if (x_words > APU_FX_STATE_X)
            memset(x + APU_FX_STATE_X, 0, (x_words - APU_FX_STATE_X) * sizeof(*x));
        memset(y, 0, y_words * sizeof(*y));
    }
    if (!(c->bits & APU_FX_CMD_LOAD_STATE))
        return 0;
    at = APU_FX_STATE_X + (c->dsp_off & 0xFFFFFF);
    if (at > x_words || c->words > x_words - at)
        return -1;
    for (i = 0; i < c->words; i++) {
        if (!s->read(s->ctx, c->src + i * 4u, &w))
            return -1;
        x[at + i] = w & 0xFFFFFF;           /* the DMA moves 24 bits */
    }
    return (int)c->words;
}

/* ============================================================
 * The image
 * ============================================================ */

static const char *const s_type_names[APU_FXT_COUNT] = {
    "unknown", "splitter", "i3dl2", "mixer", "xtalk", "meter", "voice",
};

const char *apu_fx_type_name(ApuFxType t)
{
    return (unsigned)t < APU_FXT_COUNT ? s_type_names[t] : "?";
}

uint32_t apu_fx_hash(const uint32_t *w, uint32_t n)
{
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) {
        h ^= w[i] & 0xFFFFFF;
        h *= 16777619u;
    }
    return h;
}

/* The XDK 5849 effect programs, by the hash of their code without the
 * two-word chaining tail and by their length. Seen in a title's image
 * downloaded through DownloadEffectsImage; the kinds follow from each
 * program's state layout (dsfxparm.h) and from where the image routes it. */
static const struct { uint32_t hash, words; ApuFxType type; } s_known[] = {
    { 0xAFA95132u,   36, APU_FXT_SPLITTER },
    { 0x6B53EF21u, 1211, APU_FXT_I3DL2 },
    { 0x48E73BA3u,   42, APU_FXT_MIXER },
    { 0x6F58CECCu,  116, APU_FXT_XTALK },
    { 0x7DCAFEDEu,   39, APU_FXT_METER },
    { 0x63F0216Bu,  124, APU_FXT_VOICE },
};

ApuFxType apu_fx_type_of(uint32_t code_hash, uint32_t code_words)
{
    for (size_t i = 0; i < sizeof(s_known) / sizeof(s_known[0]); i++)
        if (s_known[i].hash == code_hash && s_known[i].words == code_words)
            return s_known[i].type;
    return APU_FXT_UNKNOWN;
}

#define WHY(...) (snprintf(why, n, __VA_ARGS__), 0)

int apu_fx_parse_image(const ApuFxScratch *s, const ApuFxCmd *load,
                       ApuFxImage *img, char *why, unsigned n)
{
    static uint32_t code[GP_P_WORDS];
    uint32_t desc, count, i, k, e[8];
    char sink[8];

    if (!why || n == 0) {
        why = sink;
        n = sizeof(sink);
    }
    memset(img, 0, sizeof(*img));
    if (load->code_words == 0 || load->code_words > GP_P_WORDS - APU_FX_CODE_P)
        return WHY("code length %u words is out of range", load->code_words);
    desc = APU_FX_CODE_AT + (load->code_words + load->words) * 4u;
    if (!s->read(s->ctx, desc, &count))
        return WHY("the effect list at scratch +0x%X is not mapped", desc);
    if (count == 0 || count > APU_FX_MAX_EFFECTS)
        return WHY("%u effects in the image (1..%u expected)", count, APU_FX_MAX_EFFECTS);
    img->count = count;
    img->code_words = load->code_words;
    img->signature = 2166136261u;
    for (i = 0; i < count; i++) {
        ApuFxEffect *f = &img->fx[i];
        uint32_t p, cw, at;

        for (k = 0; k < 8; k++)
            if (!s->read(s->ctx, desc + 8 + i * 32 + k * 4, &e[k]))
                return WHY("effect %u's entry is not mapped", i);
        if (e[0] < GP_WINDOW_P || (e[0] - GP_WINDOW_P) % 4 ||
            e[2] < GP_WINDOW_X || (e[2] - GP_WINDOW_X) % 4 || e[1] % 4 || e[3] % 4)
            return WHY("effect %u's code or state is not in the GP window", i);
        p = (e[0] - GP_WINDOW_P) / 4;
        cw = e[1] / 4;
        /* Only the body has to be in the image: the last program's two-word
         * tail (load the next state) is a one-word return there, so its
         * length runs one word past the image's end. */
        if (p < APU_FX_CODE_P || cw < 3 ||
            p + cw - 2 > APU_FX_CODE_P + load->code_words)
            return WHY("effect %u's code (P:$%04X, %u words) is outside the image", i, p, cw);
        f->code_p = p;
        f->code_words = cw;
        f->x = (e[2] - GP_WINDOW_X) / 4;
        f->words = e[3] / 4;
        at = APU_FX_CODE_AT + (p - APU_FX_CODE_P) * 4;
        for (k = 0; k + 2 < cw; k++)
            if (!s->read(s->ctx, at + k * 4, &code[k]))
                return WHY("effect %u's code is not mapped", i);
        f->hash = apu_fx_hash(code, cw - 2);
        f->type = apu_fx_type_of(f->hash, cw);
        {
            uint32_t sig[3] = { (uint32_t)f->type, cw, f->words };
            for (k = 0; k < 3; k++) {
                img->signature ^= sig[k];
                img->signature *= 16777619u;
            }
        }
    }
    why[0] = 0;
    return 1;
}

/* ============================================================
 * Routing
 * ============================================================ */

int apu_fx_bin_of(uint32_t ptr)
{
    ptr &= 0xFFFFFF;
    if (ptr >= 0x1400 && ptr < 0x1800 && (ptr - 0x1400) % 32 == 0)
        return (int)((ptr - 0x1400) / 32);
    if (ptr >= 0x0C00 && ptr < 0x1000 && (ptr - 0x0C00) % 32 == 0)
        return (int)((ptr - 0x0C00) / 32);
    return -1;
}

static float s23(uint32_t w)
{
    int32_t v = (int32_t)(w << 8) >> 8;
    return (float)v / 8388608.0f;
}

/* The words of effect i's state, or NULL when they are not all in X. */
static const uint32_t *fx_state(const ApuFxImage *img, uint32_t i,
                                const uint32_t *x, uint32_t x_words, uint32_t need)
{
    const ApuFxEffect *f = &img->fx[i];
    if (f->words < need || f->x > x_words || need > x_words - f->x)
        return NULL;
    return x + f->x;
}

/* State word offsets (after the five header words: scratch offset and
 * length, Y offset and length, flags). */
enum {
    SPL_IN = 5, SPL_OUT = 6, SPL_COUNT = 14, SPL_GAIN = 15, SPL_WORDS = 23,
    MIX_IN = 5, MIX_OUT = 7, MIX_GAIN = 8, MIX_WORDS = 10,
    XT_IN = 5, XT_OUT = 9, XT_WORDS = 13,
    RV_IN = 5, RV_OUT = 7,
    VOICE_OUT = 6, VOICE_WORDS = 7,
};

#define SPEAKER_BINS 10   /* 0-5 speakers, 6-9 the 3D (crosstalk) speakers */

int apu_fx_route(const ApuFxImage *img, const uint32_t *x, uint32_t x_words,
                 ApuFxRoute *r, char *why, unsigned n)
{
    uint32_t i, j, k, rv_i[APU_FX_MAX_REVERBS];
    int xtalk = -1, rv_out[APU_FX_MAX_REVERBS][2];
    char sink[8];

    if (!why || n == 0) {
        why = sink;
        n = sizeof(sink);
    }
    memset(r, 0, sizeof(*r));
    r->src_bin = -1;

    /* Every effect a known kind, its state where the routing reads it. */
    for (i = 0; i < img->count; i++) {
        static const uint32_t need[APU_FXT_COUNT] = {
            0, SPL_WORDS, APU_FX_I3DL2_WORDS, MIX_WORDS, XT_WORDS, 0, VOICE_WORDS,
        };
        ApuFxType t = img->fx[i].type;
        if (t == APU_FXT_UNKNOWN)
            return WHY("effect %u is not a known effect program (code %08X, %u words)",
                       i, img->fx[i].hash, img->fx[i].code_words);
        if (!fx_state(img, i, x, x_words, need[t]))
            return WHY("effect %u (%s) has no state in X memory", i, apu_fx_type_name(t));
        if (t == APU_FXT_I3DL2) {
            if (r->reverbs == APU_FX_MAX_REVERBS)
                return WHY("more than %u I3DL2 reverbs", APU_FX_MAX_REVERBS);
            rv_i[r->reverbs++] = i;
        } else if (t == APU_FXT_XTALK) {
            if (xtalk >= 0)
                return WHY("two crosstalk effects");
            xtalk = (int)i;
        }
    }
    if (r->reverbs == 0)
        return WHY("no I3DL2 reverb in the image");

    /* The crosstalk effect: 3D front pair into the front pair (its rear
     * pair goes to the rear speakers, which the stereo output leaves out). */
    if (xtalk >= 0) {
        const uint32_t *st = x + img->fx[xtalk].x;
        if (apu_fx_bin_of(st[XT_IN]) != 6 || apu_fx_bin_of(st[XT_IN + 1]) != 7 ||
            apu_fx_bin_of(st[XT_OUT]) != 0 || apu_fx_bin_of(st[XT_OUT + 1]) != 1)
            return WHY("the crosstalk effect is not routed 6/7 -> 0/1");
        r->xtalk = APU_FX_XTALK_GAIN;
    }

    for (k = 0; k < r->reverbs; k++) {
        const ApuFxEffect *rv = &img->fx[rv_i[k]];
        const uint32_t *st = x + rv->x;
        int in = apu_fx_bin_of(st[RV_IN]), src = in, found = 0;
        float in_gain = 1.0f, out_gain[2];

        if (in < 0)
            return WHY("reverb %u reads no mixbin", k);
        /* Through a splitter? */
        for (i = 0; i < img->count; i++) {
            const uint32_t *sp;
            uint32_t cnt;
            if (img->fx[i].type != APU_FXT_SPLITTER)
                continue;
            sp = x + img->fx[i].x;
            cnt = sp[SPL_COUNT] & 0xFFFFFF;
            if (cnt > 8)
                cnt = 8;
            for (j = 0; j < cnt; j++)
                if (apu_fx_bin_of(sp[SPL_OUT + j]) == in) {
                    if (found++)
                        return WHY("reverb %u's input bin %d has two splitters", k, in);
                    src = apu_fx_bin_of(sp[SPL_IN]);
                    in_gain = s23(sp[SPL_GAIN + j]);
                }
        }
        if (src < 0)
            return WHY("reverb %u's splitter reads no mixbin", k);
        if (r->src_bin >= 0 && r->src_bin != src)
            return WHY("the reverbs reverberate different bins (%d, %d)", r->src_bin, src);
        r->src_bin = src;

        /* Its front outputs: directly on 0/1, or through a mixer into 6/7
         * and the crosstalk effect. */
        for (j = 0; j < 2; j++) {
            int o = apu_fx_bin_of(st[RV_OUT + j]), m = o, mixers = 0;
            float g = 1.0f;
            uint32_t gx = 0;
            if (o < 0)
                return WHY("reverb %u's front output %u is on no mixbin", k, j);
            rv_out[k][j] = o;
            for (i = 0; i < img->count; i++) {
                const uint32_t *mx;
                if (img->fx[i].type != APU_FXT_MIXER)
                    continue;
                mx = x + img->fx[i].x;
                for (uint32_t q = 0; q < 2; q++)
                    if (apu_fx_bin_of(mx[MIX_IN + q]) == o) {
                        mixers++;
                        m = apu_fx_bin_of(mx[MIX_OUT]);
                        g = s23(mx[MIX_GAIN + q]);
                        gx = img->fx[i].x + MIX_GAIN + q;
                    }
            }
            if (mixers > 1)
                return WHY("reverb %u's output bin %d feeds two mixers", k, o);
            r->gain_x[k][j] = gx;
            if (m == (int)j)
                out_gain[j] = g, r->gain_k[k][j] = in_gain;
            else if (m == 6 + (int)j && r->xtalk > 0.0f)
                out_gain[j] = g * r->xtalk, r->gain_k[k][j] = in_gain * r->xtalk;
            else
                return WHY("reverb %u's %s output reaches bin %d, not the front %s",
                           k, j ? "right" : "left", m, j ? "right" : "left");
        }
        r->rv_x[k] = rv->x;
        r->rv_gain[k] = in_gain * 0.5f * (out_gain[0] + out_gain[1]);
    }

    /* Nothing that is not modelled may write a speaker bin. */
    for (i = 0; i < img->count; i++) {
        const uint32_t *st = x + img->fx[i].x;
        switch (img->fx[i].type) {
        case APU_FXT_SPLITTER: {
            uint32_t cnt = st[SPL_COUNT] & 0xFFFFFF;
            for (j = 0; j < cnt && j < 8; j++) {
                int b = apu_fx_bin_of(st[SPL_OUT + j]);
                if (b >= 0 && b < SPEAKER_BINS)
                    return WHY("splitter %u writes speaker bin %d", i, b);
            }
            break;
        }
        case APU_FXT_MIXER: {
            int b = apu_fx_bin_of(st[MIX_OUT]);
            if (b < 0 || b >= SPEAKER_BINS)
                break;
            for (j = 0; j < 2; j++) {
                int in = apu_fx_bin_of(st[MIX_IN + j]), ours = in < 0;
                for (k = 0; k < r->reverbs && !ours; k++) {
                    const uint32_t *rs = x + img->fx[rv_i[k]].x;
                    for (uint32_t q = 0; q < 4 && !ours; q++)
                        ours = apu_fx_bin_of(rs[RV_OUT + q]) == in;
                }
                if (!ours)
                    return WHY("mixer %u adds bin %d, not a reverb output, to speaker bin %d",
                               i, in, b);
            }
            break;
        }
        case APU_FXT_I3DL2:
            for (j = 4; j < 35; j++) {
                int b = apu_fx_bin_of(st[RV_OUT + j]);
                if (b >= 0 && b < SPEAKER_BINS)
                    return WHY("reverb at X:$%04X writes speaker bin %d from output %u",
                               img->fx[i].x, b, j);
            }
            break;
        case APU_FXT_VOICE: {
            int b = apu_fx_bin_of(st[VOICE_OUT]);
            if (b >= 0 && (b < SPEAKER_BINS || b == r->src_bin))
                return WHY("voice effect %u writes bin %d", i, b);
            break;
        }
        default:
            break;
        }
    }
    (void)rv_out;
    why[0] = 0;
    return 1;
}

int apu_fx_route_gains(ApuFxRoute *r, const uint32_t *x)
{
    float g[APU_FX_MAX_REVERBS];
    int changed = 0;
    for (uint32_t k = 0; k < r->reverbs; k++) {
        g[k] = 0.0f;
        for (uint32_t j = 0; j < 2; j++)
            g[k] += r->gain_k[k][j] * (r->gain_x[k][j] ? s23(x[r->gain_x[k][j]]) : 1.0f);
        g[k] *= 0.5f;
        if (fabsf(g[k] - r->rv_gain[k]) > 0.03f * fmaxf(r->rv_gain[k], 1e-3f)) /* ~0.25 dB */
            changed = 1;
    }
    /* Kept until a change is big enough, so a slow drift still adds up. */
    for (uint32_t k = 0; changed && k < r->reverbs; k++)
        r->rv_gain[k] = g[k];
    return changed;
}

/* ============================================================
 * The I3DL2 reverb's parameters
 * ============================================================ */

enum {
    RVW_LINE12_LEN   = 0x43,   /* DelayLines[12].dwLength */
    RVW_REFL_DELAY   = 0x46,   /* dwReflectionsInputDelay[0] */
    RVW_SHORT_DELAY  = 0x4B,   /* dwShortReverbInputDelay */
    RVW_LONG_FB      = 0x58,   /* dwLongReverbFeedbackDelay */
    RVW_CROSSFEED    = 0x62,   /* dwLongReverbCrossfeedGain */
    RVW_REFL_GAIN    = 0x63,   /* dwReflectionsOutputGain[0] */
    RVW_LONG_GAIN    = 0x68,   /* dwLongReverbOutputGain */
    RVW_INPUT_POLE   = 0x6B,   /* IIR[0].dwCoefficients[0] */
    RVW_DECAY_POLE   = 0x83,   /* IIR[8].dwCoefficients[0] */
    RVW_DECAY_GAIN   = 0x84,   /* IIR[8].dwCoefficients[1] */
};

#define RV_RATE      24000.0     /* the reverb's own rate */
#define REFL0_GAIN   0.57        /* DirectSound's first reflection tap gain */

static double u23(uint32_t w)
{
    return (double)(w & 0xFFFFFF) / 8388608.0;   /* 0..1 (0x800000 is 1) */
}

/* The power gain at w (radians a sample) of y = b x + a y[-1], relative to
 * its gain at DC. */
static double pole_power_at(double a, double w)
{
    double num = (1.0 - a) * (1.0 - a);
    double den = 1.0 - 2.0 * a * cos(w) + a * a;
    return den > 0.0 ? num / den : 1.0;
}

static double mb_of(double lin)
{
    return lin > 0.0 ? 2000.0 * log10(lin) : -10000.0;
}

void apu_fx_i3dl2_from_state(const uint32_t *st, ApuFxI3dl2 *o)
{
    const double pi = 3.14159265358979323846;
    uint32_t refl = st[RVW_REFL_DELAY] & 0xFFFFFF;
    uint32_t rev = st[RVW_SHORT_DELAY] & 0xFFFFFF;
    uint32_t lfb = (st[RVW_LONG_FB] & 0xFFFFFF) >> 2;
    uint32_t cap = st[RVW_LINE12_LEN] & 0xFFFFFF;
    double a, b, gl, lf, hf, t, ratio, room_hf, size, k, dens;

    o->reflections_delay = (float)((refl >> 2) / RV_RATE);
    o->reverb_delay = (float)((rev >= refl ? (rev - refl) >> 2 : 0) / RV_RATE);
    o->reflections_mb = (float)mb_of((st[RVW_REFL_GAIN] & 0xFFFFFF) / (REFL0_GAIN * 65536.0));
    o->reverb_mb = (float)mb_of((st[RVW_LONG_GAIN] & 0xFFFFFF) / 65536.0);
    if (o->reflections_mb < -10000.0f) o->reflections_mb = -10000.0f;
    if (o->reverb_mb < -10000.0f) o->reverb_mb = -10000.0f;
    o->diffusion = (float)(100.0 * (st[RVW_CROSSFEED] & 0xFFFFFF) / (0.2 * 8388608.0));
    if (o->diffusion > 100.0f) o->diffusion = 100.0f;

    /* Room HF: the input lowpass at the HF reference, 48 kHz. */
    a = u23(st[RVW_INPUT_POLE]);
    room_hf = a > 0.0 ? 1000.0 * log10(pole_power_at(a, 2.0 * pi * APU_FX_HF_REFERENCE / 48000.0))
                      : 0.0;
    o->room_hf_mb = (float)(room_hf < -10000.0 ? -10000.0 : room_hf);

    /* Decay time and HF ratio: the long reverb's loop filter. */
    a = u23(st[RVW_DECAY_POLE]);
    b = u23(st[RVW_DECAY_GAIN]);
    t = 20.0;
    ratio = 1.0;
    if (a < 1.0 && lfb > 0) {
        gl = b / (1.0 - a);
        if (gl <= 0.0) {
            t = 0.1;
        } else if (gl < 1.0) {
            lf = 2000.0 * log10(gl);                 /* mB per pass, < 0 */
            t = -6000.0 * (lfb / RV_RATE) / lf;
            hf = lf + 1000.0 * log10(pole_power_at(a, 2.0 * pi * APU_FX_HF_REFERENCE / RV_RATE));
            ratio = hf < 0.0 ? lf / hf : 1.0;
        }
    }
    o->decay_time = (float)(t > 20.0 ? 20.0 : t < 0.1 ? 0.1 : t);
    o->decay_hf_ratio = (float)(ratio > 1.0 ? 1.0 : ratio < 0.1 ? 0.1 : ratio);

    /* Density from the room size, where the long delay still encodes it. */
    dens = 100.0;
    k = lfb / RV_RATE;
    if (k < 0.999 && lfb < cap && o->decay_time > 1.0f) {
        size = 0.8 + 1.7 * k;
        if (size > 1.001) {
            dens = 100.0 * (2.0 - size / (5.0 * (o->decay_time - 1.0)));
            dens = dens < 0.0 ? 0.0 : dens > 100.0 ? 100.0 : dens;
        }
    }
    o->density = (float)dens;
}

uint32_t apu_fx_i3dl2_state_hash(const uint32_t *st)
{
    return apu_fx_hash(st + APU_FX_I3DL2_PARAMS, APU_FX_I3DL2_WORDS - APU_FX_I3DL2_PARAMS);
}

static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

static float lin_of_mb(float mb)
{
    return mb <= -10000.0f ? 0.0f : powf(10.0f, mb / 2000.0f);
}

void apu_fx_efx_from_i3dl2(const ApuFxI3dl2 *in, ApuFxEfx *o)
{
    o->density = clampf(in->density / 100.0f, 0.0f, 1.0f);
    o->diffusion = clampf(in->diffusion / 100.0f, 0.0f, 1.0f);
    o->gain = 1.0f;
    o->gain_hf = clampf(lin_of_mb(in->room_hf_mb), 0.0f, 1.0f);
    o->decay_time = clampf(in->decay_time, 0.1f, 20.0f);
    o->decay_hf_ratio = clampf(in->decay_hf_ratio, 0.1f, 2.0f);
    o->reflections_gain = clampf(lin_of_mb(in->reflections_mb), 0.0f, 3.16f);
    o->reflections_delay = clampf(in->reflections_delay, 0.0f, 0.3f);
    o->late_gain = clampf(lin_of_mb(in->reverb_mb), 0.0f, 10.0f);
    o->late_delay = clampf(in->reverb_delay, 0.0f, 0.1f);
    o->hf_reference = APU_FX_HF_REFERENCE;
    o->decay_hf_limit = 0;                  /* I3DL2 has no such limit */
}

static int near(float a, float b)
{
    return fabsf(a - b) <= 1e-3f * (1.0f + fabsf(a));
}

int apu_fx_efx_same(const ApuFxEfx *a, const ApuFxEfx *b)
{
    return near(a->density, b->density) && near(a->diffusion, b->diffusion) &&
           near(a->gain, b->gain) && near(a->gain_hf, b->gain_hf) &&
           near(a->decay_time, b->decay_time) &&
           near(a->decay_hf_ratio, b->decay_hf_ratio) &&
           near(a->reflections_gain, b->reflections_gain) &&
           near(a->reflections_delay, b->reflections_delay) &&
           near(a->late_gain, b->late_gain) && near(a->late_delay, b->late_delay) &&
           near(a->hf_reference, b->hf_reference) &&
           a->decay_hf_limit == b->decay_hf_limit;
}

/* ============================================================
 * The fold
 * ============================================================ */

void apu_fx_fold(const ApuFxRoute *r, ApuFxXtalk *x,
                 float bins[APU_FX_BINS][APU_FX_FRAME],
                 float out[2][APU_FX_FRAME], float wet[APU_FX_FRAME])
{
    int src = r->src_bin;

    for (int i = 0; i < APU_FX_FRAME; i++) {
        float a = 0.0f, b = 0.0f;
        if (r->xtalk > 0.0f) {
            a = bins[6][i];
            b = bins[7][i];
            apu_fx_xtalk(x, &a, &b);
        }
        out[0][i] = bins[0][i] + a;
        out[1][i] = bins[1][i] + b;
        wet[i] = src >= 0 && src < APU_FX_BINS ? bins[src][i] : 0.0f;
    }
}
