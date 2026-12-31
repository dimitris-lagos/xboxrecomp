/*
 * apu_fx.h -- "approximate effects" (RECOMP_APU_HWMIX=fx): what the GP's
 * effects image would do, read from the image and its state, without
 * running the GP.
 *
 * The pieces here have no device and no guest memory behind them, so
 * tests/apu_hwmix can check them on synthetic data:
 *   - the loader's command block and what the loader does with it;
 *   - the image's effect list (DirectSound's descriptor after the code and
 *     the state in the GP scratch) and each effect's kind, told by a hash
 *     of its code;
 *   - the routing: which mixbin feeds the I3DL2 reverbs, and how their
 *     outputs and the 3D (crosstalk) bins reach the front pair;
 *   - the reverb's DSP parameters turned back into I3DL2 listener values,
 *     and those into OpenAL EFX reverb values;
 *   - the per-frame fold: bins to the dry front pair and the reverb send.
 * The runtime side is apu_fx_stage.c; the device side apu_openal.c.
 *
 * Where the behaviour comes from: the DSP loader's handling of its command
 * block was read from the loader's own DSP code (the first words of the GP
 * scratch); the image layout and the I3DL2 parameter calculation from the
 * title's DirectSound code (CMcpxGPDspManager::ParseEffectImageInfo /
 * SetEffectData / CommitChanges, CI3DL2Listener::CalculateI3DL2 and its
 * setters, FID-named); the meaning of the I3DL2 and EFX values from the
 * I3DL2 and OpenAL EFX specifications. No code was taken from anywhere.
 */
#ifndef APU_FX_H
#define APU_FX_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APU_FX_BINS        32   /* mixbins */
#define APU_FX_FRAME       32   /* samples per VP frame */
#define APU_FX_MAX_EFFECTS 32
#define APU_FX_MAX_REVERBS 2

/* ============================================================
 * The loader's command block
 *
 * DirectSound talks to the GP's loader (the program the boot ROM puts in P
 * memory) through a block at byte 0x800 of the GP scratch:
 *   +0x800  DSP offset: the state goes to X:$80 + this
 *   +0x804  code length in words (the code is at byte 0x818 of the scratch)
 *   +0x808  byte offset in the scratch of the state words to load
 *   +0x80C  how many state words
 *   +0x810  command bits, the doorbell: bit 0 load the code (and clear X
 *           from $80 and all of Y first), bit 1 load the state; the loader
 *           writes 0 back when done
 * DownloadEffectsImage posts 3 (code and state at X:$80); CommitChanges,
 * after a deferred SetEffectData (the I3DL2 listener), posts 2 for the
 * changed run of state words. The code goes to P:$171.
 * ============================================================ */

#define APU_FX_CMD_BLOCK      0x800u
#define APU_FX_CODE_AT        0x818u   /* byte offset of the code */
#define APU_FX_STATE_X        0x80u    /* X address of state offset 0 */
#define APU_FX_CODE_P         0x171u   /* P address of the code */
#define APU_FX_CMD_LOAD_CODE  1u
#define APU_FX_CMD_LOAD_STATE 2u

/* Reads one 32-bit word of the GP scratch at a byte offset; 0 when the
 * offset is not mapped. */
typedef struct ApuFxScratch {
    void *ctx;
    int (*read)(void *ctx, uint32_t byte_off, uint32_t *out);
} ApuFxScratch;

typedef struct ApuFxCmd {
    uint32_t dsp_off, code_words, src, words, bits;
} ApuFxCmd;

int apu_fx_read_cmd(const ApuFxScratch *s, ApuFxCmd *c);

/* What the loader does with a command, on the GP's X and Y memories (24-bit
 * words in uint32): bit 0 clears X from $80 and all of Y (the code itself is
 * not loaded: nothing runs it), bit 1 copies the state words. Returns the
 * state words copied, or -1 when a word is out of range or unmapped. */
int apu_fx_loader_command(const ApuFxScratch *s, const ApuFxCmd *c,
                          uint32_t *x, uint32_t x_words,
                          uint32_t *y, uint32_t y_words);

/* ============================================================
 * The image: its effects and their kinds
 * ============================================================ */

typedef enum ApuFxType {
    APU_FXT_UNKNOWN = 0,
    APU_FXT_SPLITTER,  /* one bin to up to 8, each with a gain */
    APU_FXT_I3DL2,     /* the I3DL2 reverb (24 kHz), 2 in, 35 out */
    APU_FXT_MIXER,     /* two bins, each with a gain, into one */
    APU_FXT_XTALK,     /* the 4-channel crosstalk canceller (3D bins) */
    APU_FXT_METER,     /* level meter: inputs only */
    APU_FXT_VOICE,     /* voice-chat processing on its own bin */
    APU_FXT_COUNT
} ApuFxType;

const char *apu_fx_type_name(ApuFxType t);

/* FNV-1a over 24-bit words. */
uint32_t apu_fx_hash(const uint32_t *w, uint32_t n);

/* The kind of an effect from the hash of its code (apu_fx_parse_image) and
 * its length in words: the XDK 5849 effect programs seen in a title's
 * image. Anything else is APU_FXT_UNKNOWN. */
ApuFxType apu_fx_type_of(uint32_t code_hash, uint32_t code_words);

typedef struct ApuFxEffect {
    ApuFxType type;
    uint32_t  x;           /* X address of its state */
    uint32_t  words;       /* state words */
    uint32_t  code_p;      /* P address of its entry */
    uint32_t  code_words;
    uint32_t  hash;        /* of its code, without the chaining tail */
} ApuFxEffect;

typedef struct ApuFxImage {
    uint32_t    count;
    uint32_t    code_words;
    uint32_t    signature;   /* every effect's kind and size, for the log */
    ApuFxEffect fx[APU_FX_MAX_EFFECTS];
} ApuFxImage;

/* The descriptor DirectSound leaves in the scratch after the code and the
 * state (ParseEffectImageInfo relocates it in place): a count, the FX
 * scratch size, then per effect eight words -- code (P window address),
 * code bytes, state (X window address), state bytes, Y, Y bytes, scratch,
 * scratch bytes. Each effect's code ends in two words that load the next
 * effect's state address (or return): they are left out of its hash, so
 * every instance of one program hashes the same. Returns 1, or 0 with the
 * reason in why. */
int apu_fx_parse_image(const ApuFxScratch *s, const ApuFxCmd *load,
                       ApuFxImage *img, char *why, unsigned n);

/* ============================================================
 * Routing
 * ============================================================ */

/* The crosstalk canceller's broadband level from the 3D front bins (6, 7) to
 * the front pair, for the paths that can only scale (the reverbs' outputs,
 * voices a sound card mixes). Dry sound goes through apu_fx_xtalk. */
#define APU_FX_XTALK_GAIN 0.70710678f

/* The crosstalk canceller, one frame of the 3D front pair in place. Each side
 * has the other side's output taken away, 11 frames late and through a
 * one-pole low-pass: what that speaker would leak to the wrong ear. A sound
 * in the middle loses 5 dB of bass and gains up to 3 dB at 1-2 kHz, which
 * offsets the head-related filter before it; without it such sounds are dull
 * thuds. Measured from the impulse response of a title's own program. */
#define APU_FX_XTALK_DELAY 11
typedef struct ApuFxXtalk {
    float    y[2][APU_FX_XTALK_DELAY];  /* the outputs of the last frames, a ring */
    float    lp[2];
    unsigned at;
} ApuFxXtalk;
static inline void apu_fx_xtalk(ApuFxXtalk *x, float *l, float *r)
{
    float lp0 = 0.0585f * x->y[1][x->at] + 0.924f * x->lp[0];
    float lp1 = 0.0585f * x->y[0][x->at] + 0.924f * x->lp[1];
    if (lp0 < 1e-20f && lp0 > -1e-20f) lp0 = 0.0f;  /* no denormals */
    if (lp1 < 1e-20f && lp1 > -1e-20f) lp1 = 0.0f;
    x->lp[0] = lp0;
    x->lp[1] = lp1;
    *l -= lp0;
    *r -= lp1;
    x->y[0][x->at] = *l;
    x->y[1][x->at] = *r;
    x->at = x->at + 1 < APU_FX_XTALK_DELAY ? x->at + 1 : 0;
}

typedef struct ApuFxRoute {
    uint32_t reverbs;                   /* I3DL2 effects (1 or 2) */
    uint32_t rv_x[APU_FX_MAX_REVERBS];  /* X address of each one's state */
    float    rv_gain[APU_FX_MAX_REVERBS]; /* input gain x output gain to the front pair */
    int      src_bin;                   /* the bin they all reverberate */
    float    xtalk;                     /* bins 6/7 into the front pair, 0 without */
    /* Per reverb and front side: the X address of the 2x1 mixer gain its
     * output goes through (0: no mixer) and the fixed rest of the path
     * (splitter gain, crosstalk). A title crossfades its reverbs by writing
     * those gains while it runs (SetEffectData), so they are read again. */
    uint32_t gain_x[APU_FX_MAX_REVERBS][2];
    float    gain_k[APU_FX_MAX_REVERBS][2];
} ApuFxRoute;

/* rv_gain from the mixer gains as X memory holds them now; returns 1 when
 * a gain moved by more than about 0.25 dB (each change is device calls). */
int apu_fx_route_gains(ApuFxRoute *r, const uint32_t *x);

/* Works out the routing from the effects' states in X memory, for the
 * shapes the stock effects make: a reverb reads a VP send bin, directly or
 * through a splitter; its front outputs reach the front pair directly, or
 * through a 2x1 mixer into the 3D front bins and the crosstalk effect.
 * Meters and voice effects are left out when nothing they write reaches a
 * speaker bin. Anything else (another kind of effect, a speaker bin written
 * by something not modelled, outputs swapped, reverbs on different bins,
 * no reverb or more than APU_FX_MAX_REVERBS) returns 0 with the reason. */
int apu_fx_route(const ApuFxImage *img, const uint32_t *x, uint32_t x_words,
                 ApuFxRoute *r, char *why, unsigned n);

/* A mixbin pointer as the effects hold it (X:$1400 + 32 b, the read view,
 * or X:$0C00 + 32 b, the read/write view) to its bin; -1 for anything else
 * (the images point unused inputs and outputs at scratch words). */
int apu_fx_bin_of(uint32_t ptr);

/* ============================================================
 * The I3DL2 reverb's parameters
 *
 * DirectSound's CI3DL2Listener::CalculateI3DL2 turns the listener's
 * DSI3DL2LISTENER into the reverb effect's state words (dsfxparm.h's
 * DSFX_I3DL2REVERB_PARAMS layout); these are its inverses, word by word:
 *   reflections delay    = word 0x46 / 4 / 24000 s
 *   reverb delay         = (word 0x4B - word 0x46) / 4 / 24000 s
 *   reflections level    = 2000 log10(word 0x63 / (0.57 * 65536)) mB
 *                          (room + reflections: the room level is folded in)
 *   reverb level         = 2000 log10(word 0x68 / 65536) mB (room + reverb)
 *   diffusion            = word 0x62 / (0.2 * 2^23)
 *   room HF              = the input one-pole lowpass (word 0x6B = its pole,
 *                          s.23) evaluated at the HF reference, 48 kHz
 *   decay time, HF ratio = the long reverb's feedback filter (IIR 8, words
 *                          0x83/0x84 = pole, gain s.23) on its delay (word
 *                          0x58 / 4 samples at 24 kHz): the LF loss per pass
 *                          is -6000 mB x delay / decay time, the HF loss
 *                          that divided by the ratio (the ratio is capped at
 *                          1 by DirectSound)
 *   density              = from the room size the long delay encodes
 *                          (delay = (size - 0.8) / 1.7 s below 1 s; size =
 *                          5 (decay - 1)(2 - density/100)); 100 % when the
 *                          delay is at its cap, where it says nothing
 * Approximate: the HF reference is taken as 5000 Hz (the I3DL2 default; it
 * cannot be told apart from the room HF level in the words), delays are
 * rounded to 4 samples as DirectSound stores them, and levels are truncated
 * integers there.
 * ============================================================ */

#define APU_FX_I3DL2_WORDS  0x88u   /* DSFX_I3DL2REVERB_PARAMS in words */
#define APU_FX_I3DL2_PARAMS 0x46u   /* first word CommitI3DL2Listener writes */
#define APU_FX_HF_REFERENCE 5000.0f

typedef struct ApuFxI3dl2 {
    float reflections_mb;   /* room + reflections */
    float reflections_delay;
    float reverb_mb;        /* room + reverb */
    float reverb_delay;
    float decay_time;
    float decay_hf_ratio;
    float room_hf_mb;
    float diffusion;        /* percent */
    float density;          /* percent */
} ApuFxI3dl2;

/* From the reverb's state words (from the start of its state, at least
 * APU_FX_I3DL2_WORDS). */
void apu_fx_i3dl2_from_state(const uint32_t *st, ApuFxI3dl2 *o);

/* A hash of the words CommitI3DL2Listener writes, to notice changes. */
uint32_t apu_fx_i3dl2_state_hash(const uint32_t *st);

/* The OpenAL EFX reverb (EAX reverb, or the standard reverb's subset) for
 * an I3DL2 listener, per the EFX guide's correspondence: levels in mB to
 * linear amplitude 10^(mB/2000), percentages to 0..1, times as they are,
 * each clamped to EFX's range. The room level is already in the two
 * levels, so the reverb's own gain is 1. */
typedef struct ApuFxEfx {
    float density, diffusion, gain, gain_hf;
    float decay_time, decay_hf_ratio;
    float reflections_gain, reflections_delay;
    float late_gain, late_delay;
    float hf_reference;
    int   decay_hf_limit;
} ApuFxEfx;

void apu_fx_efx_from_i3dl2(const ApuFxI3dl2 *in, ApuFxEfx *o);

/* Whether two EFX settings sound the same (within rounding). */
int apu_fx_efx_same(const ApuFxEfx *a, const ApuFxEfx *b);

/* ============================================================
 * The fold, one frame
 * ============================================================ */

/* The dry front pair as the image leaves it -- bins 0/1 plus the 3D front
 * bins 6/7 through the crosstalk canceller, if it has one (the image's rear pair and centre
 * are not part of its stereo output) -- and the reverb send: the route's
 * source bin, unscaled. */
void apu_fx_fold(const ApuFxRoute *r, ApuFxXtalk *x,
                 float bins[APU_FX_BINS][APU_FX_FRAME],
                 float out[2][APU_FX_FRAME], float wet[APU_FX_FRAME]);

/* ============================================================
 * The runtime (apu_fx_stage.c) and the device (apu_openal.c)
 * ============================================================ */

struct MCPXAPUState;

/* fx was chosen and the device is ready with `slots` effect slots (1 or
 * 2): the GP is kept off and the stage waits for the effects image. */
void apu_fx_stage_start(unsigned slots);
void apu_fx_stage_stop(void);
/* 1 while fx, or the GP it gave the image back to, does the effects. */
int apu_fx_stage_on(void);
/* The reverb send's level, 0..1 (the settings menu's effects switch). */
void apu_fx_wet_level(float level);

/* The DSP loader's doorbell holds `bits` (apu_dsp.c, auto acknowledgement).
 * Returns 1 when the stage has done what the loader would (the caller
 * acknowledges), 0 when the image is not one fx can stand in for: the stage
 * has given the GP back, which takes the command itself. Without fx: 1. */
int apu_fx_doorbell(struct MCPXAPUState *d, uint32_t bits);

/* The doorbell acknowledgement is not "auto" (RECOMP_APU_DSP_ACK): fx cannot
 * see the loader's commands and gives the GP back. */
void apu_fx_ack_mode(int is_auto);

/* One frame of the DSP stage: 1 with the front pair in out when fx stands
 * in for the GP, 0 to leave the frame to today's DSP stage. `slice` is the
 * frame's place in the EP period (0..7). */
int apu_fx_frame(struct MCPXAPUState *d, float bins[APU_FX_BINS][APU_FX_FRAME],
                 unsigned slice, float out[2][APU_FX_FRAME]);

/* The reverb send of the period about to be submitted, scaled for the
 * device, into dst (n samples); the period is cleared after. */
void apu_fx_wet_take(float *dst, int n);

/* The device side: one EFX reverb on effect slot `slot` at `gain` (0: off). */
void apu_fx_device_reverb(unsigned slot, const ApuFxEfx *e, float gain);

typedef struct ApuFxDeviceStats {
    unsigned buffers, dropped, underruns_dry, underruns_wet, param_sets;
    const char *effect;       /* "EAX reverb" or "reverb" */
    const char *wet_format;   /* "float32" or "16-bit" */
} ApuFxDeviceStats;

/* Since the last call (counters reset). */
void apu_fx_device_stats(ApuFxDeviceStats *s);

#ifdef __cplusplus
}
#endif

#endif /* APU_FX_H */
