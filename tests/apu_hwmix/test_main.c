/* The host mixer's device-independent half (RECOMP_APU_HWMIX, apu_hwmix.c)
 * on synthetic voices, without a sound card:
 *   - the switch: auto and 0 are today's path whatever the host has; fx
 *     and hw with every fallback (no OpenAL, no EFX, no hardware device,
 *     not built yet), and a reason for each;
 *   - which device names count as hardware (Creative's native devices on
 *     any Windows, "Generic Hardware" only before Vista);
 *   - which voices phase 1 takes, and why it leaves the others to software;
 *   - the level, pitch and frequency conversions;
 *   - the ring: source positions through loops and ends, the lead, the
 *     play position turned back into CBO, underruns, the cap.
 *
 * Run with: ctest --test-dir <build> */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "apu_hwmix.h"
#include "apu_regs.h"

static int s_failures;

int apu_fx_tests(void);   /* test_fx.c */

#define CHECK(cond, ...) do { if (!(cond)) { \
    fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); s_failures++; } } while (0)

static void switch_parses_and_defaults_to_today(void)
{
    int unknown;
    CHECK(apu_hwmix_parse_mode(NULL, &unknown) == APU_HWMIX_AUTO && !unknown, "unset");
    CHECK(apu_hwmix_parse_mode("", &unknown) == APU_HWMIX_AUTO && !unknown, "empty");
    CHECK(apu_hwmix_parse_mode("auto", &unknown) == APU_HWMIX_AUTO && !unknown, "auto");
    CHECK(apu_hwmix_parse_mode("0", &unknown) == APU_HWMIX_AUTO && !unknown, "0");
    CHECK(apu_hwmix_parse_mode("Off", &unknown) == APU_HWMIX_AUTO && !unknown, "Off");
    CHECK(apu_hwmix_parse_mode("fx", &unknown) == APU_HWMIX_FX && !unknown, "fx");
    CHECK(apu_hwmix_parse_mode("HW", &unknown) == APU_HWMIX_HW && !unknown, "HW");
    CHECK(apu_hwmix_parse_mode("1", &unknown) == APU_HWMIX_AUTO && unknown,
          "1 is not a value: auto, reported");
    CHECK(apu_hwmix_parse_mode("hwx", &unknown) == APU_HWMIX_AUTO && unknown, "hwx");
    CHECK(apu_hwmix_parse_mode("yes", NULL) == APU_HWMIX_AUTO, "without the flag");
}

static void hardware_devices_by_name(void)
{
    static const struct { const char *name; int xp, vista; } t[] = {
        { "SB X-Fi Audio [0001]",                    1, 1 },
        { "SB Audigy 2 ZS Audio [D400]",              1, 1 },
        { "SB Live! 5.1",                             1, 1 },
        { "Generic Hardware",                         1, 0 },
        { "Generic Software",                         0, 0 },
        { "Generic Software on Speakers (Sound Card)", 0, 0 },
        { "OpenAL Soft on Speakers (Realtek Audio)",  0, 0 },
        { "Realtek AC97 Audio",                       0, 0 },
        { "",                                         0, 0 },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        CHECK(apu_hwmix_device_is_hardware(t[i].name, 0) == t[i].xp,
              "'%s' before Vista", t[i].name);
        CHECK(apu_hwmix_device_is_hardware(t[i].name, 1) == t[i].vista,
              "'%s' on Vista and later", t[i].name);
    }
    CHECK(!apu_hwmix_device_is_hardware(NULL, 0), "no name");
}

static ApuHwMixPath path_of(ApuHwMixMode mode, ApuHwMixCaps caps, ApuHwMixBuild build,
                            const char *expect_in_why)
{
    char why[256];
    ApuHwMixPath p;
    memset(why, 0, sizeof(why));
    p = apu_hwmix_choose(mode, &caps, &build, why, sizeof(why));
    CHECK(why[0] != 0, "no reason given");
    CHECK(!expect_in_why || strstr(why, expect_in_why),
          "reason '%s' does not say '%s'", why, expect_in_why);
    return p;
}

static void choice_follows_mode_device_and_build(void)
{
    const ApuHwMixCaps none = { 0, 0, 0, 0 }, lib = { 1, 0, 0, 0 },
                       sw_plain = { 1, 1, 0, 0 }, sw = { 1, 1, 0, 1 },
                       hw = { 1, 1, 1, 1 }, hw_plain = { 1, 1, 1, 0 };
    const ApuHwMixBuild phase1 = { 0, 0, 0 }, all = { 1, 1, 0 },
                        preview = { 0, 1, 0 }, preview_soft = { 0, 1, 1 };
    char small[8];

    /* auto never leaves today's path, whatever the host and the build. */
    CHECK(path_of(APU_HWMIX_AUTO, hw, all, "auto") == APU_PATH_TODAY, "auto, hardware");
    CHECK(path_of(APU_HWMIX_AUTO, none, all, "today") == APU_PATH_TODAY, "auto, nothing");

    /* No OpenAL, no device: today's path for fx and hw alike. */
    CHECK(path_of(APU_HWMIX_FX, none, all, "no OpenAL library") == APU_PATH_TODAY, "fx, none");
    CHECK(path_of(APU_HWMIX_HW, none, all, "no OpenAL library") == APU_PATH_TODAY, "hw, none");
    CHECK(path_of(APU_HWMIX_HW, lib, all, "no OpenAL device") == APU_PATH_TODAY, "hw, lib");

    /* Everything built. */
    CHECK(path_of(APU_HWMIX_FX, sw, all, "approximate effects") == APU_PATH_FX, "fx, software");
    CHECK(path_of(APU_HWMIX_FX, hw, all, NULL) == APU_PATH_FX, "fx, hardware");
    CHECK(path_of(APU_HWMIX_FX, sw_plain, all, "no EFX") == APU_PATH_TODAY, "fx without EFX");
    CHECK(path_of(APU_HWMIX_HW, hw, all, "card mixing") == APU_PATH_HW, "hw, hardware");
    CHECK(path_of(APU_HWMIX_HW, sw, all, "falls back to fx") == APU_PATH_FX,
          "hw on a software device falls back to fx");
    CHECK(path_of(APU_HWMIX_HW, sw_plain, all, "no EFX") == APU_PATH_TODAY,
          "hw falls back to fx, which needs EFX");
    CHECK(path_of(APU_HWMIX_HW, hw_plain, all, NULL) == APU_PATH_HW,
          "hw on hardware without EFX (an EAX 2 card): voices still mix there");

    /* Phase 1: neither is built; both say so and stay on today's path. */
    CHECK(path_of(APU_HWMIX_FX, sw, phase1, "not in this build") == APU_PATH_TODAY, "fx, phase 1");
    CHECK(path_of(APU_HWMIX_HW, hw, phase1, "not in this build") == APU_PATH_TODAY, "hw, phase 1");

    /* The hw preview: hardware only, unless the development override. */
    CHECK(path_of(APU_HWMIX_HW, hw, preview, "card mixing") == APU_PATH_HW, "preview, hardware");
    CHECK(path_of(APU_HWMIX_HW, sw, preview, "no OpenAL device mixes in hardware")
          == APU_PATH_TODAY, "preview, software: fx is not built");
    CHECK(path_of(APU_HWMIX_HW, sw, preview_soft, "RECOMP_APU_HWMIX_SOFT") == APU_PATH_HW,
          "preview forced onto a software device");
    CHECK(path_of(APU_HWMIX_FX, sw, preview_soft, NULL) == APU_PATH_TODAY,
          "the override does not make fx");

    /* No caps, no build, a short or missing reason buffer. */
    CHECK(apu_hwmix_choose(APU_HWMIX_HW, NULL, NULL, small, sizeof(small)) == APU_PATH_TODAY,
          "no caps");
    CHECK(strlen(small) == sizeof(small) - 1, "a short reason buffer is filled and ended");
    CHECK(apu_hwmix_choose(APU_HWMIX_HW, &hw, &all, NULL, 0) == APU_PATH_HW, "no buffer");
}

static const uint8_t s_headroom0[NUM_MIXBINS] = { 0 };

/* A 2D voice phase 1 takes: mono 16-bit PCM, bins 0 and 1 at full level. */
static ApuHwVoiceIn base_voice(void)
{
    ApuHwVoiceIn in;
    memset(&in, 0, sizeof(in));
    in.voice = 100;
    in.fmt = ((uint32_t)NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 << 30) |
             (NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16 << 28);
    for (int b = 0; b < 8; b++) {
        in.bin[b] = (uint8_t)(b < 2 ? b : 20 + b);
        in.vol[b] = b < 2 ? 0 : 0xFFF;
    }
    in.submix_headroom = s_headroom0;
    in.ea = 1.0f;
    in.rate = 1.0f;
    in.ebo = 1000;
    return in;
}

static void voices_phase_one_takes(void)
{
    ApuHwVoiceIn in = base_voice();
    const uint32_t stereo = NV_PAVS_VOICE_CFG_FMT_STEREO;

    CHECK(apu_hwmix_classify(&in) == APU_HWV_OK, "mono S16 on bins 0/1");
    in.fmt = NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_U8 << 28;          /* B8 container */
    CHECK(apu_hwmix_classify(&in) == APU_HWV_OK, "mono U8");

    in = base_voice(); in.voice = 63;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_3D, "voice 63 is a 3D voice");
    in = base_voice(); in.fmt |= NV_PAVS_VOICE_CFG_FMT_MULTIPASS;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_MULTIPASS, "multipass");
    in = base_voice(); in.fmt |= NV_PAVS_VOICE_CFG_FMT_DATA_TYPE;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_STREAM, "stream");
    in = base_voice();
    in.fmt = ((uint32_t)NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM << 30) |
             (NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24 << 28);
    CHECK(apu_hwmix_classify(&in) == APU_HWV_OK, "ADPCM, mono");
    in.fmt = ((uint32_t)NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B32 << 30) |
             (NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24 << 28);
    CHECK(apu_hwmix_classify(&in) == APU_HWV_FORMAT, "24 bits in 32");
    in = base_voice(); in.fmt |= 1u << 16;                        /* 2 per block */
    CHECK(apu_hwmix_classify(&in) == APU_HWV_FORMAT, "mono, two samples a block");

    /* Stereo: interleaved (two samples a block), left to 0, right to 1. */
    in = base_voice(); in.fmt |= stereo;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_FORMAT, "stereo, one sample a block");
    in.fmt |= 1u << 16;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_OK, "stereo S16");
    in.bin[0] = 1; in.bin[1] = 0;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_BINS, "stereo with the sides swapped");

    /* Filters, by the VP's rules for 2D voices. */
    in = base_voice(); in.misc = 1u << 16;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_FILTER, "mono DLS2");
    in.misc = 2u << 16;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_FILTER, "mono EQ");
    in.no_peq = true;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_OK, "mono EQ the VP leaves out");
    in.misc = 3u << 16;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_FILTER, "mono DLS2 with the EQ left out");
    in.no_peq = false; in.misc = 2u << 16;
    in.fmt |= stereo | (1u << 16);
    CHECK(apu_hwmix_classify(&in) == APU_HWV_OK, "stereo mode 2: no filter applies");
    in.misc = 1u << 16;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_FILTER, "stereo DLS2");

    /* Routing: a silent send does not count, an audible one does. */
    in = base_voice(); in.bin[2] = 2;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_OK, "silent send to the center");
    in.vol[2] = 0x100;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_BINS, "audible send to the center");
    in = base_voice(); in.bin[1] = 0;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_OK, "mono, both volumes to the left");

    in = base_voice(); in.rate = 1000.0f;                         /* 48 Hz */
    CHECK(apu_hwmix_classify(&in) == APU_HWV_PITCH, "48 Hz");
    in.rate = 0.0f;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_PITCH, "rate 0");
    in = base_voice(); in.cbo = 1001;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_LOOP, "play offset past the end");
    in = base_voice(); in.fmt |= NV_PAVS_VOICE_CFG_FMT_LOOP; in.lbo = 1001;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_LOOP, "loop start past the end");
    in = base_voice(); in.muted = true;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_MUTED, "muted");

    CHECK(!strcmp(apu_hwmix_reject_name(APU_HWV_BINS), "bins") &&
          !strcmp(apu_hwmix_reject_name(APU_HWV_SILENT), "silent") &&
          !strcmp(apu_hwmix_reject_name(APU_HWV_REJECT_COUNT), "?"), "reject names");
}

/* A sound DirectSound builds as a 3D voice: a source on the multipass list
 * into bin 31, then a multipass voice that reads bin 31 and places it. */
static void groups_and_placement(void)
{
    ApuHwVoiceIn in = base_voice(), p;
    uint8_t headroom[NUM_MIXBINS] = { 0 };
    float l, r, g, x, z;

    in.bin[0] = 31; in.bin[1] = 31; in.vol[1] = 0xFFF;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_BINS, "bin 31 off the multipass list");
    in.list = 2;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_BINS, "bin 31 no multipass voice read");
    in.mp_bins = 1u << 31;
    CHECK(apu_hwmix_classify(&in) == APU_HWV_OK && apu_hwmix_group_bin(&in) == 31,
          "a group voice of bin 31");
    in.bin[1] = 10; in.vol[1] = 0x100;
    CHECK(apu_hwmix_group_bin(&in) == -1 && apu_hwmix_classify(&in) == APU_HWV_BINS,
          "also an audible send elsewhere");
    in.bin[1] = 31; in.vol[1] = 0xFFF;
    headroom[31] = 1; in.submix_headroom = headroom; in.vol[0] = 384; in.ea = 0.5f;
    g = apu_hwmix_group_gain(&in, 31);
    CHECK(fabsf(g - 0.25f * 0.501187f) < 1e-4f, "group level %f", g);

    /* The placer: a 3D voice, HRTF submixes 6, 8, 7, 9, a send to bin 10. */
    memset(&p, 0, sizeof(p));
    p.voice = 24; p.list = 2; p.ea = 1.0f; p.submix_headroom = s_headroom0;
    p.bin[0] = 6; p.bin[1] = 8; p.bin[2] = 7; p.bin[3] = 9; p.bin[4] = 10;
    p.vol[0] = 0; p.vol[1] = 0xFFF; p.vol[2] = 384; p.vol[3] = 0xFFF; p.vol[4] = 0;
    for (int b = 5; b < 8; b++) { p.bin[b] = (uint8_t)(b - 5); p.vol[b] = 0xFFF; }
    p.hrtf_headroom = 1;
    apu_hwmix_place_gains(&p, &l, &r);
    CHECK(fabsf(l - 0.5f * APU_HWMIX_XTALK_GAIN) < 1e-5f &&
          fabsf(r - 0.5f * APU_HWMIX_XTALK_GAIN * 0.501187f) < 1e-4f,
          "placer front pair %f %f", l, r);

    apu_hwmix_pan(0.5f, 0.5f, 90.0f, &g, &x, &z);
    CHECK(fabsf(g - 0.70710678f) < 1e-5f && fabsf(x) < 1e-5f && fabsf(z + 1.0f) < 1e-5f,
          "centre: %f (%f, %f)", g, x, z);
    apu_hwmix_pan(0.5f, 0.0f, 90.0f, &g, &x, &z);
    CHECK(fabsf(g - 0.5f) < 1e-6f && fabsf(x + 1.0f) < 1e-5f && fabsf(z) < 1e-5f,
          "hard left: %f (%f, %f)", g, x, z);
    apu_hwmix_pan(0.0f, 0.3f, 30.0f, &g, &x, &z);
    CHECK(fabsf(x - 0.5f) < 1e-5f, "hard right at 30 degrees: x %f", x);
    apu_hwmix_pan(0.0f, 0.0f, 90.0f, &g, &x, &z);
    CHECK(g == 0.0f && z == -1.0f, "silent");
}

static void levels_and_rates(void)
{
    ApuHwVoiceIn in = base_voice();
    uint8_t headroom[NUM_MIXBINS] = { 0 };
    float l, r, g;

    apu_hwmix_gains(&in, &l, &r);
    CHECK(fabsf(l - 1.0f) < 1e-6f && fabsf(r - 1.0f) < 1e-6f, "full: %f %f", l, r);

    /* 6 dB is 384 in 1/64 dB; headroom 1 halves; the envelope scales. */
    in.vol[0] = 384;
    in.vol[1] = 384;
    headroom[1] = 1;
    in.submix_headroom = headroom;
    in.ea = 0.5f;
    apu_hwmix_gains(&in, &l, &r);
    CHECK(fabsf(l - 0.5f * 0.501187f) < 1e-4f, "left %f", l);
    CHECK(fabsf(r - 0.25f * 0.501187f) < 1e-4f, "right %f", r);

    /* Both volumes of a mono voice to bin 0: they add. */
    in = base_voice(); in.bin[1] = 0;
    apu_hwmix_gains(&in, &l, &r);
    CHECK(fabsf(l - 2.0f) < 1e-6f && r == 0.0f, "summed %f %f", l, r);

    CHECK(apu_hwmix_source_gain(0.5f, 0.5f, &g) && fabsf(g - 0.5f) < 1e-6f, "balanced");
    CHECK(apu_hwmix_source_gain(0.5f, 0.5f * 0.995f, &g), "within 0.1 dB");
    CHECK(!apu_hwmix_source_gain(0.5f, 0.4f, &g), "panned");
    CHECK(!apu_hwmix_source_gain(0.5f, 0.0f, &g), "one side only");
    CHECK(apu_hwmix_source_gain(0.0f, 0.0f, &g) && g == 0.0f, "silent");
    CHECK(apu_hwmix_source_gain(1.5f, 1.5f, &g) && g == 1.0f, "clipped to 1: %f", g);

    CHECK(apu_hwmix_frequency(1.0f) == 48000, "rate 1");
    CHECK(apu_hwmix_frequency(48000.0f / 44100.0f) == 44100, "44.1 kHz");
    CHECK(apu_hwmix_frequency(0.2f) == 0, "240 kHz is out of range");
    CHECK(apu_hwmix_frequency(480.0f) == 100, "100 Hz is in range");
    CHECK(apu_hwmix_frequency(-1.0f) == 0, "negative rate");

    CHECK(fabsf(apu_hwmix_pitch(44100, 44100) - 1.0f) < 1e-6f, "pitch 1");
    CHECK(fabsf(apu_hwmix_pitch(30000, 48000) - 0.625f) < 1e-6f, "pitch 0.625");
    CHECK(apu_hwmix_pitch(100000, 44100) == 0.0f, "past 2: start again");
    CHECK(apu_hwmix_pitch(20000, 48000) == 0.0f, "below 0.5: start again");
    CHECK(apu_hwmix_pitch(0, 48000) == 0.0f, "no rate");
}

static void source_positions_step_like_the_vp(void)
{
    bool ended = false;
    /* Loop 2..9: 8, 9, then 2, 3, 4 -- five frames on from 8 is 5. */
    CHECK(apu_hwring_step(8, 5, 2, 9, true, &ended) == 5 && !ended, "loop wrap");
    CHECK(apu_hwring_step(8, 5 + 8 * 1000, 2, 9, true, &ended) == 5 && !ended,
          "whole loops change nothing");
    CHECK(apu_hwring_step(3, 0, 2, 9, true, &ended) == 3, "no step");
    CHECK(apu_hwring_step(8, 1, 2, 9, false, &ended) == 9 && !ended, "one-shot, last frame");
    CHECK(apu_hwring_step(8, 2, 2, 9, false, &ended) == 10 && ended, "one-shot, past the end");
    ended = false;
    CHECK(apu_hwring_step(12, 1, 2, 9, true, &ended) == 3 && !ended,
          "a loop whose end moved below the position goes to its start");
}

static void ring_fills_and_reports_positions(void)
{
    ApuHwRing r;
    ApuHwChunk c;

    /* Looping 0..9 with three frames of lead. */
    apu_hwring_init(&r, 64, 0, 0, 9, true, 3);
    CHECK(apu_hwring_next(&r, 20, &c) && c.silence && c.at == 0 && c.frames == 3, "lead");
    CHECK(apu_hwring_next(&r, 20, &c) && !c.silence && c.at == 3 && c.src == 0 &&
          c.frames == 10, "first pass: at %u src %u n %u", c.at, c.src, c.frames);
    CHECK(apu_hwring_next(&r, 20, &c) && !c.silence && c.at == 13 && c.src == 0 &&
          c.frames == 7, "second pass: at %u src %u n %u", c.at, c.src, c.frames);
    CHECK(!apu_hwring_next(&r, 20, &c), "full at the target");
    CHECK(r.ahead == 20, "ahead %u", r.ahead);

    CHECK(apu_hwring_played(&r, 5) == 5 && r.play_src == 2, "lead then two: %u", r.play_src);
    CHECK(apu_hwring_played(&r, 20) == 15 && r.play_src == 7, "through the loop: %u",
          r.play_src);
    CHECK(r.ahead == 0 && r.underruns == 0, "ahead %u underruns %u", r.ahead, r.underruns);

    /* One-shot 0..9: the end, then silence; done once the end has played. */
    apu_hwring_init(&r, 64, 0, 0, 9, false, 0);
    CHECK(apu_hwring_next(&r, 16, &c) && !c.silence && c.frames == 10, "one-shot data");
    CHECK(r.src_end, "the end was written");
    CHECK(apu_hwring_next(&r, 16, &c) && c.silence && c.frames == 6, "silence after");
    apu_hwring_played(&r, 9);
    CHECK(!r.done && r.play_src == 9, "nine played: done %d at %u", r.done, r.play_src);
    apu_hwring_played(&r, 10);
    CHECK(r.done, "ten played: done");

    /* The position went past what was written: an underrun, and writing
     * carries on from where the position is. */
    apu_hwring_init(&r, 64, 0, 0, 99, true, 0);
    apu_hwring_next(&r, 8, &c);
    apu_hwring_played(&r, 20);
    CHECK(r.underruns == 1 && r.ahead == 0 && r.write == 20,
          "underruns %u ahead %u write %u", r.underruns, r.ahead, r.write);
    CHECK(r.play_src == 8, "the source position counts what was written: %u", r.play_src);

    /* At most three quarters of the ring ahead. */
    apu_hwring_init(&r, 64, 0, 0, 999, true, 0);
    while (apu_hwring_next(&r, 1000, &c)) {}
    CHECK(r.ahead == 48, "capped at %u", r.ahead);

    /* Runs split at the ring's end. */
    apu_hwring_init(&r, 16, 0, 0, 99, true, 0);
    apu_hwring_next(&r, 12, &c);
    apu_hwring_played(&r, 12);
    CHECK(apu_hwring_next(&r, 12, &c) && c.at == 12 && c.frames == 4 && c.src == 12,
          "to the ring's end: at %u n %u src %u", c.at, c.frames, c.src);
    CHECK(apu_hwring_next(&r, 12, &c) && c.at == 0 && c.frames == 8 && c.src == 16,
          "from its start: at %u n %u src %u", c.at, c.frames, c.src);

    /* The title moves a loop's end below what is being written. */
    apu_hwring_init(&r, 64, 0, 4, 99, true, 0);
    apu_hwring_next(&r, 40, &c);
    r.ebo = 30;
    apu_hwring_played(&r, 40);
    CHECK(apu_hwring_next(&r, 8, &c) && !c.silence && c.src == 4,
          "continues at the loop start: src %u", c.src);
}

int main(void)
{
    switch_parses_and_defaults_to_today();
    hardware_devices_by_name();
    choice_follows_mode_device_and_build();
    voices_phase_one_takes();
    groups_and_placement();
    levels_and_rates();
    source_positions_step_like_the_vp();
    ring_fills_and_reports_positions();
    s_failures += apu_fx_tests();

    if (s_failures) {
        fprintf(stderr, "%d check(s) failed\n", s_failures);
        return 1;
    }
    puts("PASS: RECOMP_APU_HWMIX auto/0 stay on today's path, fx and hw fall back "
         "as planned and say why; hardware OpenAL devices are told apart; the hw preview takes unfiltered 2D PCM voices on bins 0/1 and "
         "names why it leaves the rest; levels, rates and pitch convert; the ring "
         "follows loops and ends and reports the play position as CBO; fx reads "
         "the loader commands, the effect list, the routing and the I3DL2 reverb "
         "back from synthetic state and maps it to EFX.");
    return 0;
}
