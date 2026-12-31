/*
 * apu_hwmix.h -- the APU's voices on the sound card's own mixer
 * (RECOMP_APU_HWMIX, back end in apu_openal.c).
 *
 * The voice processor stays the source of truth: the title programs the
 * APU's registers and the voice descriptors in guest memory exactly as on
 * the console, and apu_vp.c keeps parsing them, stepping the envelopes and
 * writing back the play offset (CBO) and the notifiers the title reads.
 * What changes for a voice the back end takes is the data path only: its
 * samples are not fetched, resampled, filtered and mixed into the bins on
 * the CPU; they are queued on an OpenAL source and the device does the
 * pitch, the volume and the mix (on the card, with a hardware OpenAL
 * device). Nothing here hooks the title's DirectSound.
 *
 * This header holds the pieces with no device behind them -- the switch,
 * which devices count as hardware, which voices can be taken, the parameter
 * conversions, the ring that feeds a source -- so they can be tested
 * without a sound card (tests/apu_hwmix). See the design note in
 * apu_openal.c.
 */
#ifndef APU_HWMIX_H
#define APU_HWMIX_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================
 * The switch: RECOMP_APU_HWMIX = auto | 0 | fx | hw
 * ============================================================ */

typedef enum ApuHwMixMode {
    APU_HWMIX_AUTO = 0, /* auto (the default) and 0: today's path */
    APU_HWMIX_FX,       /* our VP mix; the reverb on OpenAL EFX, no GP */
    APU_HWMIX_HW        /* voices on hardware OpenAL sources, reverb on EFX */
} ApuHwMixMode;

/* The path a run takes. */
typedef enum ApuHwMixPath {
    APU_PATH_TODAY = 0, /* VP, GP (the title's DSP program), XAudio2 */
    APU_PATH_FX,
    APU_PATH_HW
} ApuHwMixPath;

/* Unset, empty, "auto", "0" or "off": auto. "fx", "hw": those. Anything
 * else: auto, and *unknown is set (when given) so the caller can say so. */
ApuHwMixMode apu_hwmix_parse_mode(const char *s, int *unknown);

/* Whether an OpenAL device mixes on the card, from its name as the
 * enumeration gives it. Creative's native drivers (ct_oal.dll) name their
 * devices after the card ("SB X-Fi Audio [...]", "SB Audigy ...", "SB Live!
 * ..."): hardware. "Generic Hardware" is Creative's wrapper over
 * DirectSound3D (wrap_oal.dll), which mixes on the card where DirectSound3D
 * does, before Vista (SB Live!, nForce2 SoundStorm, other DS3D cards); from
 * Vista on DirectSound3D is software, and so is that device. "Generic
 * Software", OpenAL Soft and anything else (AC'97 and onboard codecs have
 * no hardware mixing): software. */
int apu_hwmix_device_is_hardware(const char *name, int vista_or_later);

/* What the host offers: the device the back end opened (a hardware one
 * if any is listed, else the default; RECOMP_APU_HWMIX_DEVICE names one). */
typedef struct ApuHwMixCaps {
    int library;    /* OpenAL32.dll loaded and its entry points found */
    int device;     /* a device was opened */
    int hardware;   /* ... and it mixes on the card */
    int efx;        /* ... and it has ALC_EXT_EFX (effect slots, reverb) */
} ApuHwMixCaps;

/* What this build implements: fx and hw arrive in later phases. */
typedef struct ApuHwMixBuild {
    int fx;
    int hw;
    int hw_on_software; /* RECOMP_APU_HWMIX_SOFT=1: hw on a software device,
                           to develop the mapping without a hardware card */
} ApuHwMixBuild;

/* The path for a mode, with every fallback, and one line for the log in
 * why[n] saying which path and why. hw needs a hardware device (or the
 * development override) and falls back to fx without one; fx needs a
 * device with EFX; either falls back to today's path without OpenAL or
 * where this build does not implement it yet. auto never leaves today's
 * path, whatever the host has. */
ApuHwMixPath apu_hwmix_choose(ApuHwMixMode mode, const ApuHwMixCaps *caps,
                              const ApuHwMixBuild *build, char *why, unsigned n);

/* ============================================================
 * Which voices the host mixer can take
 * ============================================================ */

/* One voice as the VP sees it this frame: raw descriptor words plus what
 * apu_vp.c has already worked out (the envelope, the pitch). */
typedef struct ApuHwVoiceIn {
    uint16_t voice;          /* 0..255; below 64 are the 3D (HRTF) voices */
    uint32_t fmt;            /* NV_PAVS_VOICE_CFG_FMT */
    uint32_t misc;           /* NV_PAVS_VOICE_CFG_MISC (filter mode) */
    uint8_t  bin[8];         /* the voice's eight mixbins */
    uint16_t vol[8];         /* their 12-bit attenuations (0xFFF = silent) */
    const uint8_t *submix_headroom;  /* per bin, 32 entries */
    float    ea;             /* amplitude envelope, 0..1 */
    float    rate;           /* output / source ratio, as voice_process uses */
    uint32_t cbo, lbo, ebo;  /* play, loop start and last frame (inclusive) */
    bool     muted;          /* solo/mute diagnostics: leave to software */
    bool     no_peq;         /* the VP leaves the parametric EQ out (RECOMP_APU_PEQ=0) */
    uint8_t  list;           /* the voice list it is on: 0 2D, 1 3D, 2 multipass */
    uint8_t  hrtf_headroom;  /* a 3D voice's headroom on its four HRTF submixes */
    uint32_t mp_bins;        /* bins a multipass voice read in the last frame */
} ApuHwVoiceIn;

typedef enum ApuHwReject {
    APU_HWV_OK = 0,
    APU_HWV_3D,          /* a 3D voice: HRTF submixes (phase 2) */
    APU_HWV_MULTIPASS,   /* reads a mixbin, not memory */
    APU_HWV_STREAM,      /* SSL packet stream (phase 2) */
    APU_HWV_FORMAT,      /* ADPCM, 24/32-bit or an odd block layout */
    APU_HWV_FILTER,      /* DLS2 lowpass or parametric EQ active */
    APU_HWV_BINS,        /* sends to a bin other than front left/right */
    APU_HWV_PITCH,       /* source rate outside 100..200000 Hz */
    APU_HWV_LOOP,        /* loop or end offsets the ring cannot follow */
    APU_HWV_MUTED,
    APU_HWV_PAN,         /* left and right levels differ (phase 2) */
    APU_HWV_DEVICE,      /* no source free (all in use, refused, cooling down) */
    APU_HWV_SILENT,      /* not yet on a source and silent: not worth one */
    APU_HWV_REJECT_COUNT
} ApuHwReject;

const char *apu_hwmix_reject_name(ApuHwReject r);

/* Takes a 2D voice that plays 8-bit unsigned or 16-bit signed PCM, or
 * ADPCM (mono, or interleaved stereo), from a buffer in memory, with no
 * filter (the EQ does not count when the VP leaves it out), routed either
 * only to mixbins 0 and 1 (front left and right), mono to either or both,
 * stereo left to 0 and right to 1 -- or, on the multipass list, only to one
 * bin a multipass voice read in the last frame (a "group": the sounds a
 * multipass voice places, as DirectSound's 3D voices are built; see
 * apu_hwmix_group_bin). Everything else stays on the software mix, and a
 * voice can move between the two at a frame boundary. The level check
 * (apu_hwmix_source_gain) comes on top of this for a front-pair voice. */
ApuHwReject apu_hwmix_classify(const ApuHwVoiceIn *in);

/* The bin a voice on the multipass list sends all its audible volumes to,
 * when that is one bin above 1 that a multipass voice read in the last frame
 * (in->mp_bins); -1 otherwise. */
int apu_hwmix_group_bin(const ApuHwVoiceIn *in);

/* The level a group voice puts into its bin: ea * 10^(-vol/1280) /
 * 2^headroom, summed over the volumes routed there. */
float apu_hwmix_group_gain(const ApuHwVoiceIn *in, int bin);

/* Where a multipass voice puts what it reads, as the front pair hears it:
 * bins 0/1 at full level, the 3D front bins 6/7 through the crosstalk level
 * (APU_HWMIX_XTALK_GAIN, as apu_fx's fold). A 3D voice's first four
 * volumes use the HRTF headroom. The rear pair and the centre are not in
 * the stereo output (as in the fold). */
void apu_hwmix_place_gains(const ApuHwVoiceIn *placer, float *left, float *right);

#define APU_HWMIX_XTALK_GAIN 0.70710678f

/* A mono source for a voice heard at levels left/right on the front pair:
 * the gain and a head-relative position (x, z) on the horizontal plane,
 * for a device that pans with equal power (the centre at -3 dB a side):
 * gain = sqrt(l^2 + r^2), azimuth from atan2(r, l), hard left/right at
 * +-max_deg. */
void apu_hwmix_pan(float left, float right, float max_deg, float *gain,
                   float *x, float *z);

/* Linear gains of the voice's left and right output (source channel 0 and
 * 1 for stereo; the one channel to each side for mono): the sum over the
 * audible bins routed there of ea * 10^(-vol/1280) / 2^headroom. Only
 * meaningful for a voice apu_hwmix_classify accepted. */
void apu_hwmix_gains(const ApuHwVoiceIn *in, float *left, float *right);

/* The AL_GAIN of a source that plays the voice as a stereo buffer (a mono
 * voice's channel written to both sides): OpenAL passes a stereo source's
 * channels to the front pair unpanned, so one gain is exact when both
 * sides are at one level. Returns 0 when they differ by more than
 * APU_HWMIX_BALANCE_DB (phase 1 leaves such a voice to software); the gain
 * is clipped to 1 (AL_MAX_GAIN's default). Both silent: gain 0. */
int apu_hwmix_source_gain(float left, float right, float *gain);

#define APU_HWMIX_BALANCE_DB 0.1f

/* The source rate in Hz for the VP's output/source ratio at 48 kHz,
 * rounded; 0 when it is outside 100..200000 Hz. */
uint32_t apu_hwmix_frequency(float rate);

/* AL_PITCH for a source whose buffers were made at base_hz to play at
 * hz. 0 when the ratio is outside APU_HWMIX_PITCH_MIN..MAX, the range
 * every OpenAL device takes (the source is then started again at the new
 * rate). */
float apu_hwmix_pitch(uint32_t hz, uint32_t base_hz);

#define APU_HWMIX_PITCH_MIN 0.5f
#define APU_HWMIX_PITCH_MAX 2.0f

/* ============================================================
 * The ring: a source's queue fed from the voice's memory
 *
 * A voice's frames go to its source in order, written ahead of what the
 * device has played from the voice's source position, which follows the
 * descriptor as the VP would (frames cbo..ebo, then lbo for a looping
 * voice, the end for a one-shot). So the data is read from guest memory
 * shortly before it plays: a title that rewrites a looping buffer behind
 * the play position (a ring of its own) is heard as written. After a
 * one-shot's end only silence follows. The device's play position is
 * turned back into a source position, which is the CBO the title reads; a
 * one-shot whose end has been played is done.
 *
 * Positions are counted modulo `size` frames ("ring frames"); with a queue
 * the size only bounds how far apart writing and playing may get.
 *
 * `lead` frames of silence go in before the first source frame: the
 * software mix is heard as late as the device queue is deep, and a voice
 * that moves to the host mixer starts that much later to stay in step.
 * ============================================================ */

typedef struct ApuHwRing {
    uint32_t size;       /* frames */
    uint32_t play;       /* ring frame of the last play position */
    uint32_t write;      /* ring frame of the next frame to write */
    uint32_t ahead;      /* frames written and not yet played */
    uint32_t lead;       /* silence frames still to write before the source */
    uint32_t lead_ahead; /* of `ahead`, how many are lead silence */
    uint32_t src;        /* source frame of the next frame to write */
    uint32_t play_src;   /* source frame at the play position: the CBO */
    uint32_t lbo, ebo;   /* loop start and last frame (inclusive) */
    bool     loop;
    bool     src_end;    /* a one-shot's last frame has been written */
    bool     done;       /* ... and played */
    uint32_t underruns;  /* the device played past what was written */
} ApuHwRing;

/* Start at source frame cbo. */
void apu_hwring_init(ApuHwRing *r, uint32_t size, uint32_t cbo, uint32_t lbo,
                     uint32_t ebo, bool loop, uint32_t lead);

/* Step a source position n frames: cbo..ebo, then lbo when looping. A
 * one-shot stops at ebo + 1 and sets *ended. */
uint32_t apu_hwring_step(uint32_t pos, uint32_t n, uint32_t lbo, uint32_t ebo,
                         bool loop, bool *ended);

/* The device's play position is at ring frame `cursor`: account for what
 * it played since the last call (wrapping). Returns the frames played. */
uint32_t apu_hwring_played(ApuHwRing *r, uint32_t cursor);

/* One contiguous run to write: `frames` ring frames from ring frame `at`,
 * either source frames from `src` or silence. */
typedef struct ApuHwChunk {
    uint32_t at, frames, src;
    bool     silence;
} ApuHwChunk;

/* The next run that brings the frames ahead of the play position up to
 * `target` (capped at three quarters of the size), split where the ring or
 * the source wraps. Returns 0 when nothing more is wanted. Each chunk
 * returned counts as written. */
int apu_hwring_next(ApuHwRing *r, uint32_t target, ApuHwChunk *c);

/* ============================================================
 * The back end as the VP calls it
 * ============================================================ */

/* How the back end reads a voice's samples: len bytes at linear offset
 * `linear` of the voice's buffer (BA + frame * frame size), through the
 * VP's scatter-gather table. */
typedef struct ApuHwVoiceIo {
    void *ctx;
    void (*read)(void *ctx, uint32_t linear, void *dst, uint32_t len);
    /* An ADPCM voice: n frames from source frame `frame` of the buffer at
     * `ba`, decoded as the VP decodes them, to 16-bit (channels
     * interleaved). */
    void (*read_adpcm)(void *ctx, uint32_t ba, uint32_t channels, uint32_t frame,
                       uint32_t n, int16_t *dst);
} ApuHwVoiceIo;

typedef struct ApuHwMixOps {
    /* An active, unpaused voice the VP is about to render. restart: the
     * title started it again since the last frame (VOICE_ON). Returns 1
     * when the host mixer plays it: the VP renders nothing for it this
     * frame, stores *cbo as its play offset and, with *ended, turns the
     * one-shot voice off as its own end would. Returns 0 to leave it to
     * the software mix (a source it had is released). */
    int  (*voice)(const ApuHwVoiceIn *in, uint32_t ba, bool restart,
                  const ApuHwVoiceIo *io, uint32_t *cbo, bool *ended);
    /* A multipass voice is about to read `bin`: it places the group voices
     * the host mixer took since the last placer of that bin (their level
     * and direction follow its volumes). */
    void (*place)(const ApuHwVoiceIn *placer, int bin);
    /* End of a VP frame: a voice not offered in it (off, paused, gone from
     * the lists) stops on the host mixer too. */
    void (*frame_end)(void);
} ApuHwMixOps;

/* NULL unless RECOMP_APU_HWMIX chose the hw path (defined in apu_vp.c,
 * set by apu_hwmix_backend_init before the frame thread starts). */
extern const ApuHwMixOps *g_apu_hwmix;

/* Read RECOMP_APU_HWMIX, open OpenAL if the mode wants it, log the path
 * and set g_apu_hwmix. auto/0 load nothing (and unset prints nothing):
 * today's path exactly. */
void apu_hwmix_backend_init(void);
/* After the frame thread has stopped. */
void apu_hwmix_backend_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* APU_HWMIX_H */
