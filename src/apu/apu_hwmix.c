/*
 * apu_hwmix.c -- device-independent half of the host-mixer back end
 * (RECOMP_APU_HWMIX): the switch, which devices and voices it can take, the
 * parameter conversions and the ring that feeds a source. No device, no guest
 * memory: apu_openal.c drives these, tests/apu_hwmix checks them.
 */
#include "apu_hwmix.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "apu_regs.h"

/* A register field, shifted down: the mask divided by its lowest bit. */
#define FIELD(word, mask) \
    (((uint32_t)(word) & (uint32_t)(mask)) / \
     ((uint32_t)(mask) & (0u - (uint32_t)(mask))))

/* ============================================================
 * The switch
 * ============================================================ */

static int same_nocase(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return 0;
    }
    return *a == *b;
}

ApuHwMixMode apu_hwmix_parse_mode(const char *s, int *unknown)
{
    if (unknown) *unknown = 0;
    if (!s || !*s || same_nocase(s, "auto") || same_nocase(s, "0") ||
        same_nocase(s, "off"))
        return APU_HWMIX_AUTO;
    if (same_nocase(s, "fx"))
        return APU_HWMIX_FX;
    if (same_nocase(s, "hw"))
        return APU_HWMIX_HW;
    if (unknown) *unknown = 1;
    return APU_HWMIX_AUTO;
}

static int contains_nocase(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < n && hay[i]) {
            char x = hay[i], y = needle[i];
            if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
            if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
            if (x != y) break;
            i++;
        }
        if (i == n)
            return 1;
    }
    return 0;
}

int apu_hwmix_device_is_hardware(const char *name, int vista_or_later)
{
    if (!name || !*name)
        return 0;
    if (contains_nocase(name, "Generic Hardware"))
        return !vista_or_later;
    if (contains_nocase(name, "Software") || contains_nocase(name, "OpenAL Soft"))
        return 0;
    return contains_nocase(name, "X-Fi") || contains_nocase(name, "Audigy") ||
           contains_nocase(name, "SB Live");
}

ApuHwMixPath apu_hwmix_choose(ApuHwMixMode mode, const ApuHwMixCaps *caps,
                              const ApuHwMixBuild *build, char *why, unsigned n)
{
    static const ApuHwMixCaps none = { 0, 0, 0, 0 };
    static const ApuHwMixBuild nothing = { 0, 0, 0 };
    const char *hw_note = "";

    if (!caps) caps = &none;
    if (!build) build = &nothing;
    if (!why || n == 0) {
        static char sink[256];
        why = sink;
        n = sizeof(sink);
    }

    if (mode == APU_HWMIX_AUTO) {
        snprintf(why, n, "auto: today's path (VP, GP, XAudio2)");
        return APU_PATH_TODAY;
    }
    if (!caps->library) {
        snprintf(why, n, "%s: no OpenAL library (OpenAL32.dll): today's path",
                 mode == APU_HWMIX_HW ? "hw" : "fx");
        return APU_PATH_TODAY;
    }
    if (!caps->device) {
        snprintf(why, n, "%s: no OpenAL device could be opened: today's path",
                 mode == APU_HWMIX_HW ? "hw" : "fx");
        return APU_PATH_TODAY;
    }
    if (mode == APU_HWMIX_HW) {
        if (caps->hardware || build->hw_on_software) {
            if (!build->hw) {
                hw_note = "hw is not in this build yet; ";
            } else {
                snprintf(why, n, "hw: %s: card mixing",
                         caps->hardware ? "the OpenAL device mixes in hardware"
                                        : "on a software OpenAL device "
                                          "(RECOMP_APU_HWMIX_SOFT, for testing; "
                                          "it saves no CPU)");
                return APU_PATH_HW;
            }
        } else {
            hw_note = "no OpenAL device mixes in hardware; ";
        }
    }
    /* fx, asked for or as hw's fallback. */
    if (!caps->efx) {
        snprintf(why, n, "%s%s: the OpenAL device has no EFX: today's path",
                 hw_note, mode == APU_HWMIX_HW ? "hw falls back to fx, but fx" : "fx");
        return APU_PATH_TODAY;
    }
    if (!build->fx) {
        snprintf(why, n, "%s%s is not in this build yet: today's path",
                 hw_note, mode == APU_HWMIX_HW ? "hw falls back to fx, which" : "fx");
        return APU_PATH_TODAY;
    }
    snprintf(why, n, "%s%s: approximate effects (EFX reverb, no GP)", hw_note,
             mode == APU_HWMIX_HW ? "hw falls back to fx" : "fx");
    return APU_PATH_FX;
}

/* ============================================================
 * Voices
 * ============================================================ */

static const char *const s_reject_names[APU_HWV_REJECT_COUNT] = {
    "ok", "3d", "multipass", "stream", "format", "filter", "bins", "pitch",
    "loop", "muted", "pan", "device", "silent",
};

const char *apu_hwmix_reject_name(ApuHwReject r)
{
    return (unsigned)r < APU_HWV_REJECT_COUNT ? s_reject_names[r] : "?";
}

static int voice_stereo(const ApuHwVoiceIn *in)
{
    return (in->fmt & NV_PAVS_VOICE_CFG_FMT_STEREO) != 0;
}

ApuHwReject apu_hwmix_classify(const ApuHwVoiceIn *in)
{
    unsigned cs = FIELD(in->fmt, NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE);
    unsigned ss = FIELD(in->fmt, NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE);
    unsigned spb = 1 + FIELD(in->fmt, NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK);
    unsigned fmode = FIELD(in->misc, NV_PAVS_VOICE_CFG_MISC_FMODE);
    int stereo = voice_stereo(in);
    unsigned channels = stereo ? 2u : 1u;

    if (in->muted)
        return APU_HWV_MUTED;
    if (in->voice < MCPX_HW_MAX_3D_VOICES)
        return APU_HWV_3D;
    if (in->fmt & NV_PAVS_VOICE_CFG_FMT_MULTIPASS)
        return APU_HWV_MULTIPASS;
    if (in->fmt & NV_PAVS_VOICE_CFG_FMT_DATA_TYPE)
        return APU_HWV_STREAM;
    /* 8-bit unsigned in bytes or 16-bit signed in words, one frame per
     * block: the VP reads frame n at n * container * samples-per-block,
     * channel c at + c * container, so the frames are packed only when the
     * block holds exactly one sample per channel. */
    /* ADPCM: 36-byte blocks of 64 frames per channel, the block holding
     * one per channel (decoded for the host by io->read_adpcm). */
    if (!((cs == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B8 &&
           ss == NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_U8) ||
          (cs == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 &&
           ss == NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16) ||
          cs == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM) ||
        spb != channels)
        return APU_HWV_FORMAT;
    /* The VP's filter rules for a 2D voice: stereo, mode 1 is the DLS2
     * lowpass (the EQ is mono only); mono, bit 0 the lowpass, bit 1 the EQ
     * (not a filter where the VP leaves the EQ out). */
    if (stereo ? fmode == 1 : (fmode & 1) || ((fmode & 2) && !in->no_peq))
        return APU_HWV_FILTER;
    if (apu_hwmix_group_bin(in) < 0) {
        for (int b = 0; b < 8; b++) {
            if ((in->vol[b] & 0xFFF) == 0xFFF)
                continue;                   /* silent: not routed */
            if (stereo ? in->bin[b] != (b & 1) : in->bin[b] > 1)
                return APU_HWV_BINS;
        }
    }
    if (apu_hwmix_frequency(in->rate) == 0)
        return APU_HWV_PITCH;
    if (in->cbo > in->ebo ||
        ((in->fmt & NV_PAVS_VOICE_CFG_FMT_LOOP) && in->lbo > in->ebo))
        return APU_HWV_LOOP;
    return APU_HWV_OK;
}

static float attenuation(uint16_t vol)
{
    /* Each value worked out once (0 is not a result but for 0xFFF; the APU
     * thread is the only caller). */
    static float table[0x1000];

    vol &= 0xFFF;
    if (vol == 0xFFF)
        return 0.0f;
    if (table[vol] == 0.0f)
        table[vol] = powf(10.0f, vol / (64.0f * -20.0f));
    return table[vol];
}

void apu_hwmix_gains(const ApuHwVoiceIn *in, float *left, float *right)
{
    float g[2] = { 0.0f, 0.0f };

    for (int b = 0; b < 8; b++) {
        unsigned bin = in->bin[b] & 0x1F;
        float hr = in->submix_headroom
                 ? (float)(1u << (in->submix_headroom[bin] & 7)) : 1.0f;
        if (bin > 1)
            continue;
        g[bin] += attenuation(in->vol[b]) / hr;
    }
    *left = in->ea * g[0];
    *right = in->ea * g[1];
}

int apu_hwmix_group_bin(const ApuHwVoiceIn *in)
{
    int bin = -1;

    if (in->list != 2)
        return -1;
    for (int b = 0; b < 8; b++) {
        if ((in->vol[b] & 0xFFF) == 0xFFF)
            continue;
        if (bin >= 0 && (in->bin[b] & 0x1F) != bin)
            return -1;
        bin = in->bin[b] & 0x1F;
    }
    if (bin < 2 || !(in->mp_bins & (1u << bin)))
        return -1;
    return bin;
}

float apu_hwmix_group_gain(const ApuHwVoiceIn *in, int bin)
{
    float g = 0.0f;
    float hr = in->submix_headroom
             ? (float)(1u << (in->submix_headroom[bin & 0x1F] & 7)) : 1.0f;

    for (int b = 0; b < 8; b++)
        if ((int)(in->bin[b] & 0x1F) == bin)
            g += attenuation(in->vol[b]);
    return in->ea * g / hr;
}

void apu_hwmix_place_gains(const ApuHwVoiceIn *p, float *left, float *right)
{
    float g[2] = { 0.0f, 0.0f };

    for (int b = 0; b < 8; b++) {
        unsigned bin = p->bin[b] & 0x1F;
        float hr, k;
        if (bin == 0 || bin == 1)
            k = 1.0f;
        else if (bin == 6 || bin == 7)
            k = APU_HWMIX_XTALK_GAIN;
        else
            continue;
        if (p->voice < MCPX_HW_MAX_3D_VOICES && b < 4)
            hr = (float)(1u << (p->hrtf_headroom & 7));
        else
            hr = p->submix_headroom ? (float)(1u << (p->submix_headroom[bin] & 7)) : 1.0f;
        g[bin & 1] += k * attenuation(p->vol[b]) / hr;
    }
    *left = p->ea * g[0];
    *right = p->ea * g[1];
}

void apu_hwmix_pan(float left, float right, float max_deg, float *gain,
                   float *x, float *z)
{
    const float half_pi = 1.57079633f;
    float phi, az;

    *gain = sqrtf(left * left + right * right);
    if (!(*gain > 0.0f)) {
        *x = 0.0f;
        *z = -1.0f;
        return;
    }
    phi = atan2f(right > 0.0f ? right : 0.0f, left > 0.0f ? left : 0.0f); /* 0..pi/2 */
    az = (phi / half_pi - 0.5f) * 2.0f * max_deg * (half_pi / 90.0f);
    *x = sinf(az);
    *z = -cosf(az);
}

int apu_hwmix_source_gain(float left, float right, float *gain)
{
    float top = left > right ? left : right;
    float low = left > right ? right : left;

    if (!(top > 0.0f)) {
        *gain = 0.0f;
        return 1;
    }
    if (!(low > 0.0f) ||
        20.0f * log10f(top / low) > APU_HWMIX_BALANCE_DB)
        return 0;
    /* Both sides get the mean of the two (they are within 0.1 dB). */
    *gain = 0.5f * (left + right);
    if (*gain > 1.0f)
        *gain = 1.0f;
    return 1;
}

uint32_t apu_hwmix_frequency(float rate)
{
    double f;
    if (!(rate > 0.0f))
        return 0;
    f = floor(48000.0 / (double)rate + 0.5);
    if (f < 100.0 || f > 200000.0)
        return 0;
    return (uint32_t)f;
}

float apu_hwmix_pitch(uint32_t hz, uint32_t base_hz)
{
    float p;
    if (hz == 0 || base_hz == 0)
        return 0.0f;
    p = (float)hz / (float)base_hz;
    if (p < APU_HWMIX_PITCH_MIN || p > APU_HWMIX_PITCH_MAX)
        return 0.0f;
    return p;
}

/* ============================================================
 * The ring
 * ============================================================ */

void apu_hwring_init(ApuHwRing *r, uint32_t size, uint32_t cbo, uint32_t lbo,
                     uint32_t ebo, bool loop, uint32_t lead)
{
    memset(r, 0, sizeof(*r));
    r->size = size;
    r->src = r->play_src = cbo;
    r->lbo = lbo;
    r->ebo = ebo;
    r->loop = loop;
    r->lead = lead;
}

uint32_t apu_hwring_step(uint32_t pos, uint32_t n, uint32_t lbo, uint32_t ebo,
                         bool loop, bool *ended)
{
    for (;;) {
        uint32_t left;
        if (pos > ebo) {
            if (!loop) {
                *ended = true;
                return ebo + 1;
            }
            pos = lbo;
        }
        if (n == 0)
            return pos;
        left = ebo - pos + 1;
        if (n < left)
            return pos + n;
        n -= left;
        if (!loop) {
            *ended = true;
            return ebo + 1;
        }
        pos = lbo;
        n %= ebo - lbo + 1;             /* whole loops change nothing */
    }
}

uint32_t apu_hwring_played(ApuHwRing *r, uint32_t cursor)
{
    uint32_t played, used, lead_used;
    bool ended = false;

    if (r->size == 0)
        return 0;
    cursor %= r->size;
    played = (cursor + r->size - r->play) % r->size;
    used = played < r->ahead ? played : r->ahead;

    lead_used = used < r->lead_ahead ? used : r->lead_ahead;
    r->lead_ahead -= lead_used;
    r->play_src = apu_hwring_step(r->play_src, used - lead_used, r->lbo,
                                  r->ebo, r->loop, &ended);
    if (ended && r->src_end)
        r->done = true;
    r->ahead -= used;
    r->play = cursor;
    if (played > used) {
        /* The device played frames nobody wrote (stale or silent): carry on
         * writing from where it is now. */
        r->underruns++;
        r->write = cursor;
        r->ahead = 0;
        r->lead_ahead = 0;
    }
    return played;
}

int apu_hwring_next(ApuHwRing *r, uint32_t target, ApuHwChunk *c)
{
    /* Three quarters of the ring at most, so a cursor that moved further
     * than was written still reads as an underrun, not as a short step. */
    uint32_t cap = r->size - r->size / 4;
    uint32_t n;

    if (r->size == 0)
        return 0;
    if (target > cap)
        target = cap;
    if (target <= r->ahead)
        return 0;
    n = target - r->ahead;
    if (n > r->size - r->write)
        n = r->size - r->write;

    c->at = r->write;
    c->src = 0;
    if (r->lead) {
        if (n > r->lead) n = r->lead;
        r->lead -= n;
        r->lead_ahead += n;
        c->silence = true;
    } else if (r->src_end) {
        c->silence = true;
    } else {
        bool ended = false;
        if (r->src > r->ebo)            /* the title moved the end below it */
            r->src = apu_hwring_step(r->src, 0, r->lbo, r->ebo, r->loop, &ended);
        if (ended) {
            r->src_end = true;
            c->silence = true;
        } else {
            uint32_t left = r->ebo - r->src + 1;
            if (n > left) n = left;
            c->src = r->src;
            c->silence = false;
            r->src = apu_hwring_step(r->src, n, r->lbo, r->ebo, r->loop, &ended);
            if (ended)
                r->src_end = true;
        }
    }
    c->frames = n;
    r->write = (r->write + n) % r->size;
    r->ahead += n;
    return 1;
}
