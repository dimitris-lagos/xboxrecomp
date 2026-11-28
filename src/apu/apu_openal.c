/*
 * apu_openal.c -- the APU's output on OpenAL, for machines where today's
 * path costs too much CPU (RECOMP_APU_HWMIX = auto | 0 | fx | hw).
 *
 *   auto, 0  today's path, unchanged and bit-exact: our VP, the GP running
 *            the title's DSP program, XAudio2. The default; OpenAL is not
 *            even loaded, whatever the host has.
 *   fx       "approximate effects" (phase 2): our VP mix stays, the GP is
 *            skipped and the reverb is OpenAL EFX -- on the card with a
 *            hardware OpenAL device, in software (OpenAL Soft) otherwise.
 *   hw       "card mixing" (phase 3): voices on the card's OpenAL sources,
 *            as many as it has, the rest mixed by our VP into one stream,
 *            the reverb on EFX. Without a hardware device it falls back to
 *            fx. It needs EFX too: voices mixed on the card never reach the
 *            bins the GP reverbs.
 * Every fallback ends in today's path, and one [APU-HWMIX] line says which
 * path a run takes and why (apu_hwmix_choose).
 *
 * OpenAL is not part of the build: OpenAL32.dll (Creative's router with
 * ct_oal.dll / wrap_oal.dll, or OpenAL Soft) is loaded at run time and the
 * few entry points and constants used here are declared below from the
 * OpenAL 1.1 and EFX specifications.
 *
 * Cards: Creative's native OpenAL (Audigy, X-Fi: 64-128 hardware voices,
 * EFX with EAX 4/5 class reverb) names its devices after the card. Cards
 * with hardware DirectSound3D on XP (SB Live!, ~32 voices, EAX 2; nForce2
 * SoundStorm; others) are reached through Creative's "Generic Hardware"
 * device over DirectSound3D: few voices, so more of them overflow into the
 * software stream, and a plainer reverb (EAX 2: one late reverb with fewer
 * controls than EFX's EAX reverb; no per-source EFX filters). From Vista on
 * DirectSound3D is software, and so is "Generic Hardware". AC'97 and
 * onboard codecs have no hardware mixing: fx (OpenAL Soft) at most.
 *
 * Where fx and hw plug in
 * -----------------------
 * The source of truth stays the APU: the registers and the voice
 * descriptors in guest memory, as the title programs them. Nothing hooks the
 * title's DirectSound.
 *
 * fx (phase 2) replaces the DSP stage, not the voices:
 *   - apu_core.c se_frame: mcpx_apu_vp_frame fills the 32 mixbins as today;
 *     mcpx_apu_dsp_frame (apu_dsp.c) is where the GP runs (apu_gp.c) or the
 *     speaker mixdown folds the bins. fx takes that place: the speaker bins
 *     fold to the front pair as dsp_mixdown does, and the reverb send bins
 *     (the I3DL2 send, bin 10, and the 3D voices' room sends) go, as a
 *     stream, to an OpenAL source whose only output is an EFX auxiliary
 *     effect slot holding an EAX reverb (dry gain 0, wet through the slot).
 *     The dry front pair keeps going to XAudio2 -- or, on XP, which has no
 *     XAudio2 2.8, to a second OpenAL stream on the same device so dry and
 *     wet share one clock.
 *   - which program: the GP's P memory after DownloadEffectsImage, hashed;
 *     fx only takes the stock XDK effects image it knows (I3DL2 reverb,
 *     crosstalk, mixer). Anything else keeps the GP.
 *   - the reverb parameters: DirectSound computes the I3DL2 listener's
 *     DSP parameters on the CPU and writes them into the reverb effect's
 *     state in GP X memory (the image descriptor's per-effect state offset;
 *     Forza's loader puts its state at X:$80). fx reads that state block
 *     when it changes (a hash of the block) and maps it back to I3DL2
 *     (room, room HF, decay time and HF ratio, reflections and their delay,
 *     reverb and its delay, diffusion, density), then I3DL2 to EFX EAX
 *     reverb, whose parameters are a superset. The inverse of DirectSound's
 *     calculation is to be derived from captures of known presets
 *     (RECOMP_APU_GP_MEMDUMP) and from the title's own code only.
 *   - the crosstalk effect (bins 6-9) becomes a plain fold to the front
 *     pair; its cancellation is not reproduced.
 *
 * hw (phase 3) replaces the voices' data path, per voice:
 *   - apu_vp.c voice_process: after the envelopes and the pitch, the VP
 *     offers the voice to g_apu_hwmix->voice. A voice taken is not rendered
 *     there; its play offset (CBO), its end and the notifier that goes with
 *     it come back from its source, and the VP stores them as its own fetch
 *     would. mcpx_apu_vp_frame calls g_apu_hwmix->frame_end once a frame, to
 *     stop the sources of voices that left the lists.
 *   - the overflow: every voice not taken is mixed by the VP into the bins
 *     as today and leaves through fx's path.
 *   - choosing voices: a voice gets a source when it is heard and keeps it
 *     while it plays (no flipping); a voice that left one is not retaken for
 *     HWMIX_COOLDOWN frames. Later: 3D and loud voices first.
 *   - per-voice I3DL2 (FCB: direct and reflected one-pole lowpass) maps to
 *     an EFX lowpass on the direct path and on the source's send to the
 *     reverb slot; HRTF voices to AL_POSITION with the device's own panning
 *     (the title's HRIRs are not used).
 *
 * The hw preview in this build
 * ----------------------------
 * hw here is a preview of phase 3, taken only when asked for: the
 * unfiltered 2D PCM voices on bins 0/1 (apu_hwmix_classify) go to sources,
 * everything else stays on today's path (VP, GP, XAudio2). On a software
 * device it needs RECOMP_APU_HWMIX_SOFT=1 (development only: it saves no
 * CPU). Each voice taken is one source with a queue of stereo buffers,
 * filled about 40 ms ahead of what has played from the voice's position
 * (apu_hwring_* in apu_hwmix.c); a mono voice's channel goes to both sides,
 * so the source reaches the front pair unpanned and AL_GAIN is the level.
 *
 * Maps 1:1: the sample data (8-bit unsigned, 16-bit signed, copied through
 * the VP's scatter-gather table just before it plays); the pitch (buffers
 * at the voice's rate, AL_PITCH within 0.5..2, a new start past that);
 * loops and ends (CBO..EBO then LBO or the end, as the VP's fetch; a
 * one-shot that has played out is turned off by the VP); the level (bins 0
 * and 1, their volumes, headroom and the amplitude envelope in one AL_GAIN).
 *
 * Approximate: the CBO the title reads moves in steps of HWMIX_POLL VP
 * frames (256 samples, 5.3 ms), and envelopes and pitch reach the device at
 * that rate (the VP ramps volume within a frame); a voice starts after as
 * much silence as XAudio2 has queued, to stay in step with the software mix,
 * and reports the device's position, which trails the software path's; a
 * title's write within ~40 ms ahead of the play position of a looping
 * buffer is heard on the next pass; a gain above 1 is clipped to 1; a
 * source that ran dry loses that time; a voice handed back to the software
 * mix restarts from the device's position (a gap about the queue's depth).
 * Phase 3 still has to make updates event-driven rather than polled.
 *
 * Stays on today's path: 3D voices, multipass, SSL streams, ADPCM, 24/32-
 * bit, the DLS2 lowpass and the EQ, sends to any bin but 0/1, panned voices
 * (left and right levels apart), pitches outside 100..200000 Hz, muted
 * voices, silent voices not yet on a source, and any voice the device has no
 * source for (ALC_STEREO_SOURCES, less one kept for the overflow stream).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "apu.h"
#include "apu_hwmix.h"
#include "apu_regs.h"

#if defined(_WIN32)

#include <windows.h>
#include <versionhelpers.h>

#include "apu_xaudio2.h"

/* ============================================================
 * OpenAL 1.1 / ALC / EFX: the parts used here, declared from the
 * specification (all entry points are cdecl on Windows)
 * ============================================================ */

typedef int          ALint;
typedef unsigned int ALuint;
typedef int          ALsizei;
typedef int          ALenum;
typedef float        ALfloat;
typedef char         ALboolean;
typedef struct ALCdevice_  ALCdevice;
typedef struct ALCcontext_ ALCcontext;

#define AL_FALSE                0
#define AL_TRUE                 1
#define AL_NONE                 0
#define AL_NO_ERROR             0
#define AL_SOURCE_RELATIVE      0x202
#define AL_PITCH                0x1003
#define AL_POSITION             0x1004
#define AL_BUFFER               0x1009
#define AL_GAIN                 0x100A
#define AL_SOURCE_STATE         0x1010
#define AL_PLAYING              0x1012
#define AL_BUFFERS_PROCESSED    0x1016
#define AL_ROLLOFF_FACTOR       0x1021
#define AL_SAMPLE_OFFSET        0x1025
#define AL_FORMAT_STEREO8       0x1102
#define AL_FORMAT_STEREO16      0x1103
#define AL_VENDOR               0xB001
#define AL_VERSION              0xB002
#define AL_RENDERER             0xB003

#define ALC_DEVICE_SPECIFIER        0x1005
#define ALC_MONO_SOURCES            0x1010
#define ALC_STEREO_SOURCES          0x1011
#define ALC_ALL_DEVICES_SPECIFIER   0x1013
#define ALC_MAX_AUXILIARY_SENDS     0x20003     /* ALC_EXT_EFX */

static struct {
    HMODULE lib;
    ALCdevice  *(__cdecl *alcOpenDevice)(const char *);
    ALboolean   (__cdecl *alcCloseDevice)(ALCdevice *);
    ALCcontext *(__cdecl *alcCreateContext)(ALCdevice *, const ALint *);
    void        (__cdecl *alcDestroyContext)(ALCcontext *);
    ALboolean   (__cdecl *alcMakeContextCurrent)(ALCcontext *);
    const char *(__cdecl *alcGetString)(ALCdevice *, ALenum);
    ALboolean   (__cdecl *alcIsExtensionPresent)(ALCdevice *, const char *);
    void        (__cdecl *alcGetIntegerv)(ALCdevice *, ALenum, ALsizei, ALint *);
    const char *(__cdecl *alGetString)(ALenum);
    ALenum      (__cdecl *alGetError)(void);
    void        (__cdecl *alDistanceModel)(ALenum);
    void        (__cdecl *alGenSources)(ALsizei, ALuint *);
    void        (__cdecl *alDeleteSources)(ALsizei, const ALuint *);
    void        (__cdecl *alSourcef)(ALuint, ALenum, ALfloat);
    void        (__cdecl *alSource3f)(ALuint, ALenum, ALfloat, ALfloat, ALfloat);
    void        (__cdecl *alSourcei)(ALuint, ALenum, ALint);
    void        (__cdecl *alGetSourcei)(ALuint, ALenum, ALint *);
    void        (__cdecl *alSourcePlay)(ALuint);
    void        (__cdecl *alSourceStop)(ALuint);
    void        (__cdecl *alSourceQueueBuffers)(ALuint, ALsizei, const ALuint *);
    void        (__cdecl *alSourceUnqueueBuffers)(ALuint, ALsizei, ALuint *);
    void        (__cdecl *alGenBuffers)(ALsizei, ALuint *);
    void        (__cdecl *alDeleteBuffers)(ALsizei, const ALuint *);
    void        (__cdecl *alBufferData)(ALuint, ALenum, const void *, ALsizei, ALsizei);
} s_al;

static int al_load(void)
{
    s_al.lib = LoadLibraryA("OpenAL32.dll");
    if (!s_al.lib)
        return 0;
#define AL_PROC(name) \
    if (!(*(FARPROC *)&s_al.name = GetProcAddress(s_al.lib, #name))) goto missing
    AL_PROC(alcOpenDevice);
    AL_PROC(alcCloseDevice);
    AL_PROC(alcCreateContext);
    AL_PROC(alcDestroyContext);
    AL_PROC(alcMakeContextCurrent);
    AL_PROC(alcGetString);
    AL_PROC(alcIsExtensionPresent);
    AL_PROC(alcGetIntegerv);
    AL_PROC(alGetString);
    AL_PROC(alGetError);
    AL_PROC(alDistanceModel);
    AL_PROC(alGenSources);
    AL_PROC(alDeleteSources);
    AL_PROC(alSourcef);
    AL_PROC(alSource3f);
    AL_PROC(alSourcei);
    AL_PROC(alGetSourcei);
    AL_PROC(alSourcePlay);
    AL_PROC(alSourceStop);
    AL_PROC(alSourceQueueBuffers);
    AL_PROC(alSourceUnqueueBuffers);
    AL_PROC(alGenBuffers);
    AL_PROC(alDeleteBuffers);
    AL_PROC(alBufferData);
#undef AL_PROC
    return 1;
missing:
    FreeLibrary(s_al.lib);
    memset(&s_al, 0, sizeof(s_al));
    return 0;
}

/* ============================================================
 * Voices on sources
 * ============================================================ */

#define HWMIX_RING_FRAMES (1u << 24) /* position modulus (see ApuHwRing) */
#define HWMIX_BUFS        16u        /* buffers per source */
#define HWMIX_STAGE       4096u      /* frames per buffer at most */
#define HWMIX_AHEAD_MS    40u        /* queued ahead of the play position */
#define HWMIX_POLL        8u         /* VP frames between source updates */
#define HWMIX_COOLDOWN    150u       /* VP frames before a voice is retaken */
#define HWMIX_STAT_FRAMES 15000u     /* an [APU-HWMIX] line every 10 s */

typedef struct HwVoice {
    ALuint    src;
    ALuint    bufs[HWMIX_BUFS];
    uint32_t  frames[HWMIX_BUFS];  /* frames queued in each buffer */
    uint8_t   free_slot[HWMIX_BUFS];
    uint32_t  nfree;
    ApuHwRing ring;
    uint32_t  fmt_key;     /* channels and sample size it was made for */
    uint32_t  channels, bytes;
    uint32_t  base_hz, hz;
    float     gain, pitch;
    uint32_t  retired;     /* frames of the buffers unqueued, mod ring size */
    uint32_t  last_cbo;    /* what it last reported to the VP */
    uint32_t  seen;        /* VP frame it was last offered in */
    uint32_t  poll;
    uint32_t  cooldown;    /* frames before it may be taken again */
    bool      live;
} HwVoice;

static ALCdevice  *s_dev;
static uint32_t s_max_live;     /* sources the device offers (stereo) */
static uint32_t s_live;         /* sources in use */
static ALCcontext *s_ctx;
static HwVoice s_v[MCPX_HW_MAX_VOICES];
static uint32_t s_frame = 1;
static uint8_t s_raw[HWMIX_STAGE * 4];      /* frame thread only */
static uint8_t s_stage[HWMIX_STAGE * 4];

static struct {
    uint32_t frames;
    uint64_t on_host;                    /* voice-frames played by OpenAL */
    uint64_t reject[APU_HWV_REJECT_COUNT];
    uint32_t peak, created, restarts, starved, underruns;
} s_stat;

static void hv_release(HwVoice *h, uint32_t cooldown)
{
    if (h->live) {
        s_al.alSourceStop(h->src);
        s_al.alSourcei(h->src, AL_BUFFER, 0);
        s_al.alDeleteSources(1, &h->src);
        s_al.alDeleteBuffers(HWMIX_BUFS, h->bufs);
        s_al.alGetError();
        s_stat.underruns += h->ring.underruns;
        s_live--;
    }
    memset(h, 0, sizeof(*h));
    h->cooldown = cooldown;
}

static uint32_t fmt_key(const ApuHwVoiceIn *in, uint32_t *channels, uint32_t *bytes)
{
    /* Only U8 and S16 get here (apu_hwmix_classify). */
    *channels = (in->fmt & NV_PAVS_VOICE_CFG_FMT_STEREO) ? 2u : 1u;
    *bytes = (in->fmt & NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE) ? 2u : 1u;
    return *channels << 4 | *bytes;
}

/* One chunk into the staging buffer at frame `at`, as stereo. */
static void hv_stage(HwVoice *h, uint32_t ba, const ApuHwVoiceIo *io,
                     const ApuHwChunk *c, uint32_t at)
{
    uint32_t in_align = h->channels * h->bytes;
    uint8_t *dst = s_stage + at * 2u * h->bytes;

    if (c->silence) {
        memset(dst, h->bytes == 1 ? 0x80 : 0x00, c->frames * 2u * h->bytes);
        return;
    }
    if (h->channels == 2) {
        io->read(io->ctx, ba + c->src * in_align, dst, c->frames * in_align);
        return;
    }
    io->read(io->ctx, ba + c->src * in_align, s_raw, c->frames * in_align);
    if (h->bytes == 1) {
        for (uint32_t i = 0; i < c->frames; i++)
            dst[2 * i] = dst[2 * i + 1] = s_raw[i];
    } else {
        const uint16_t *s = (const uint16_t *)s_raw;
        uint16_t *d = (uint16_t *)dst;
        for (uint32_t i = 0; i < c->frames; i++)
            d[2 * i] = d[2 * i + 1] = s[i];
    }
}

/* Queue what the ring wants ahead of the play position. */
static int hv_fill(HwVoice *h, uint32_t ba, const ApuHwVoiceIo *io)
{
    uint32_t target = h->hz * HWMIX_AHEAD_MS / 1000u
                    + h->hz * HWMIX_POLL * NUM_SAMPLES_PER_FRAME / 48000u;
    ALenum fmt = h->bytes == 1 ? AL_FORMAT_STEREO8 : AL_FORMAT_STEREO16;

    while (h->nfree > 0) {
        ApuHwChunk c;
        uint32_t n = 0, t = h->ring.ahead + HWMIX_STAGE, slot;
        if (t > target)
            t = target;
        while (apu_hwring_next(&h->ring, t, &c)) {
            hv_stage(h, ba, io, &c, n);
            n += c.frames;
        }
        if (n == 0)
            break;
        slot = h->free_slot[--h->nfree];
        s_al.alBufferData(h->bufs[slot], fmt, s_stage,
                          (ALsizei)(n * 2u * h->bytes), (ALsizei)h->base_hz);
        s_al.alSourceQueueBuffers(h->src, 1, &h->bufs[slot]);
        h->frames[slot] = n;
        if (s_al.alGetError() != AL_NO_ERROR)
            return 0;
    }
    return 1;
}

static int hv_create(HwVoice *h, const ApuHwVoiceIn *in, uint32_t ba,
                     const ApuHwVoiceIo *io, uint32_t cbo, uint32_t lead,
                     float gain)
{
    memset(h, 0, sizeof(*h));
    if (s_live >= s_max_live)
        return 0;                       /* the device's sources are taken */
    s_al.alGetError();
    s_al.alGenSources(1, &h->src);
    if (s_al.alGetError() != AL_NO_ERROR)
        return 0;
    s_al.alGenBuffers(HWMIX_BUFS, h->bufs);
    if (s_al.alGetError() != AL_NO_ERROR) {
        s_al.alDeleteSources(1, &h->src);
        return 0;
    }
    h->live = true;
    s_live++;
    h->fmt_key = fmt_key(in, &h->channels, &h->bytes);
    h->hz = h->base_hz = apu_hwmix_frequency(in->rate);
    h->pitch = 1.0f;
    h->gain = gain;
    for (uint32_t i = 0; i < HWMIX_BUFS; i++)
        h->free_slot[i] = (uint8_t)i;
    h->nfree = HWMIX_BUFS;

    /* Unpanned and unattenuated: the source is the listener's own. */
    s_al.alSourcei(h->src, AL_SOURCE_RELATIVE, AL_TRUE);
    s_al.alSource3f(h->src, AL_POSITION, 0.0f, 0.0f, 0.0f);
    s_al.alSourcef(h->src, AL_ROLLOFF_FACTOR, 0.0f);
    s_al.alSourcef(h->src, AL_PITCH, 1.0f);
    s_al.alSourcef(h->src, AL_GAIN, gain);

    apu_hwring_init(&h->ring, HWMIX_RING_FRAMES, cbo, in->lbo, in->ebo,
                    (in->fmt & NV_PAVS_VOICE_CFG_FMT_LOOP) != 0, lead);
    h->last_cbo = cbo;
    h->poll = in->voice % HWMIX_POLL;    /* spread the polls over frames */
    if (!hv_fill(h, ba, io)) {
        hv_release(h, HWMIX_COOLDOWN);
        return 0;
    }
    s_al.alSourcePlay(h->src);
    if (s_al.alGetError() != AL_NO_ERROR) {
        hv_release(h, HWMIX_COOLDOWN);
        return 0;
    }
    s_stat.created++;
    return 1;
}

/* Lead silence: as many source frames as the software path has queued. */
static uint32_t lead_frames(const ApuHwVoiceIn *in)
{
    int q = xa2_is_active() ? xa2_queued_samples() : 0;
    return q > 0 ? (uint32_t)((uint64_t)q * apu_hwmix_frequency(in->rate) / 48000u) : 0;
}

static int hw_reject(HwVoice *h, ApuHwReject why)
{
    s_stat.reject[why]++;
    if (h->live)
        hv_release(h, HWMIX_COOLDOWN);
    return 0;
}

static int al_voice(const ApuHwVoiceIn *in, uint32_t ba, bool restart,
                    const ApuHwVoiceIo *io, uint32_t *cbo, bool *ended)
{
    HwVoice *h = &s_v[in->voice % MCPX_HW_MAX_VOICES];
    ApuHwReject why = apu_hwmix_classify(in);
    uint32_t channels, bytes, hz;
    ALint processed = 0, offset = 0, state = AL_PLAYING;
    float l, r, gain;

    if (why != APU_HWV_OK)
        return hw_reject(h, why);
    if (h->cooldown) {
        h->cooldown--;
        s_stat.reject[APU_HWV_DEVICE]++;
        return 0;
    }
    /* A new start, another format, or the title moved the play offset
     * (SET_VOICE_BUF_CBO): start the source again from where the VP is. */
    if (h->live && (restart || fmt_key(in, &channels, &bytes) != h->fmt_key ||
                    in->cbo != h->last_cbo))
        hv_release(h, 0);
    if (!h->live) {
        apu_hwmix_gains(in, &l, &r);
        if (!apu_hwmix_source_gain(l, r, &gain))
            return hw_reject(h, APU_HWV_PAN);
        /* Sources are few on a hardware device (32 on an SB Live!): a voice
         * gets one when it is heard, and keeps it while it plays. */
        if (gain == 0.0f)
            return hw_reject(h, APU_HWV_SILENT);
        if (!hv_create(h, in, ba, io, in->cbo, lead_frames(in), gain))
            return hw_reject(h, APU_HWV_DEVICE);
    }

    h->seen = s_frame;
    s_stat.on_host++;
    *ended = false;
    if (++h->poll < HWMIX_POLL) {
        *cbo = h->last_cbo;
        return 1;
    }
    h->poll = 0;

    apu_hwmix_gains(in, &l, &r);
    if (!apu_hwmix_source_gain(l, r, &gain))
        return hw_reject(h, APU_HWV_PAN);

    /* What played: the buffers it finished, then the offset into the
     * first one still queued. */
    s_al.alGetSourcei(h->src, AL_BUFFERS_PROCESSED, &processed);
    while (processed-- > 0) {
        ALuint b = 0;
        s_al.alSourceUnqueueBuffers(h->src, 1, &b);
        for (uint32_t i = 0; i < HWMIX_BUFS; i++)
            if (h->bufs[i] == b) {
                h->retired = (h->retired + h->frames[i]) % HWMIX_RING_FRAMES;
                h->free_slot[h->nfree++] = (uint8_t)i;
                break;
            }
    }
    s_al.alGetSourcei(h->src, AL_SAMPLE_OFFSET, &offset);
    s_al.alGetSourcei(h->src, AL_SOURCE_STATE, &state);
    s_al.alGetError();
    apu_hwring_played(&h->ring, (h->retired + (uint32_t)offset) % HWMIX_RING_FRAMES);
    if (h->ring.done) {
        hv_release(h, 0);
        *cbo = in->ebo;
        *ended = true;
        return 1;
    }

    hz = apu_hwmix_frequency(in->rate);
    if (hz != h->hz) {
        float p = apu_hwmix_pitch(hz, h->base_hz);
        if (p == 0.0f) {
            /* Past what AL_PITCH takes: again at the new rate, from here. */
            uint32_t at = h->ring.play_src <= in->ebo ? h->ring.play_src : in->ebo;
            hv_release(h, 0);
            s_stat.restarts++;
            if (!hv_create(h, in, ba, io, at, 0, gain))
                return hw_reject(h, APU_HWV_DEVICE);
            h->seen = s_frame;
            *cbo = at;
            return 1;
        }
        s_al.alSourcef(h->src, AL_PITCH, p);
        h->hz = hz;
        h->pitch = p;
    }
    if (gain != h->gain) {
        s_al.alSourcef(h->src, AL_GAIN, gain);
        h->gain = gain;
    }
    hv_fill(h, ba, io);
    if (state != AL_PLAYING) {
        /* It ran dry: play what was just queued. */
        s_stat.starved++;
        s_al.alSourcePlay(h->src);
    }
    s_al.alGetError();
    *cbo = h->ring.play_src <= in->ebo ? h->ring.play_src : in->ebo;
    h->last_cbo = *cbo;
    return 1;
}

static void al_frame_end(void)
{
    uint32_t live = 0;

    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        HwVoice *h = &s_v[v];
        if (!h->live) {
            /* Cooling down counts frames the voice is not on the lists too. */
            if (h->cooldown && h->seen != s_frame)
                h->cooldown--;
            continue;
        }
        if (h->seen != s_frame)
            hv_release(h, 0);
        else
            live++;
    }
    if (live > s_stat.peak)
        s_stat.peak = live;
    s_frame++;

    if (++s_stat.frames >= HWMIX_STAT_FRAMES) {
        uint64_t sw = 0;
        for (int r = 1; r < APU_HWV_REJECT_COUNT; r++)
            sw += s_stat.reject[r];
        fprintf(stderr, "[APU-HWMIX] voice frames: %llu on OpenAL (at most %u voices"
                        " at once), %llu software:",
                (unsigned long long)s_stat.on_host, s_stat.peak,
                (unsigned long long)sw);
        for (int r = 1; r < APU_HWV_REJECT_COUNT; r++)
            if (s_stat.reject[r])
                fprintf(stderr, " %s=%llu", apu_hwmix_reject_name((ApuHwReject)r),
                        (unsigned long long)s_stat.reject[r]);
        fprintf(stderr, "; sources made %u, pitch restarts %u, ran dry %u,"
                        " underruns %u\n",
                s_stat.created, s_stat.restarts, s_stat.starved, s_stat.underruns);
        memset(&s_stat, 0, sizeof(s_stat));
    }
}

static const ApuHwMixOps s_al_ops = { al_voice, al_frame_end };

/* ============================================================
 * Device
 * ============================================================ */

/* The device list: every output (ALC_ENUMERATE_ALL_EXT) when the library
 * has it, the plain device names otherwise. NUL-separated, ends in two. */
static const char *al_device_list(void)
{
    if (s_al.alcIsExtensionPresent(NULL, "ALC_ENUMERATE_ALL_EXT"))
        return s_al.alcGetString(NULL, ALC_ALL_DEVICES_SPECIFIER);
    return s_al.alcGetString(NULL, ALC_DEVICE_SPECIFIER);
}

/* A hardware device if one is listed, else the default device;
 * RECOMP_APU_HWMIX_DEVICE=<name, as the log lists it> opens that one. */
static ALCdevice *al_open(int vista)
{
    const char *list = al_device_list(), *want = getenv("RECOMP_APU_HWMIX_DEVICE");
    const char *p;

    fprintf(stderr, "[APU-HWMIX] OpenAL devices:");
    for (p = list; p && *p; p += strlen(p) + 1)
        fprintf(stderr, " '%s'%s", p,
                apu_hwmix_device_is_hardware(p, vista) ? " (hardware)" : "");
    fprintf(stderr, "%s\n", list && *list ? "" : " none");

    if (want && *want)
        return s_al.alcOpenDevice(want);
    for (p = list; p && *p; p += strlen(p) + 1)
        if (apu_hwmix_device_is_hardware(p, vista))
            return s_al.alcOpenDevice(p);
    return s_al.alcOpenDevice(NULL);
}

void apu_hwmix_backend_init(void)
{
    const char *e = getenv("RECOMP_APU_HWMIX");
    ApuHwMixCaps caps = { 0, 0, 0, 0 };
    /* fx arrives in phase 2. hw here is the phase 3 preview: unfiltered 2D
     * PCM voices on bins 0/1 go to sources, everything else stays on
     * today's path (VP, GP, XAudio2). */
    ApuHwMixBuild build = { 0, 1, apu_env_on("RECOMP_APU_HWMIX_SOFT") };
    const char *name = "";
    char why[256];
    int unknown, vista = IsWindowsVistaOrGreater() ? 1 : 0;
    ApuHwMixMode mode;
    ApuHwMixPath path;
    ALint mono = 0, stereo = 0, sends = 0;

    g_apu_hwmix = NULL;
    if (!e || !*e)
        return;                         /* unset: nothing loaded, no line */
    mode = apu_hwmix_parse_mode(e, &unknown);
    if (unknown)
        fprintf(stderr, "[APU-HWMIX] RECOMP_APU_HWMIX=%s not understood"
                        " (auto, 0, fx or hw); auto\n", e);

    /* auto and 0 load nothing: today's path whatever the host has. */
    if (mode != APU_HWMIX_AUTO && al_load()) {
        caps.library = 1;
        s_dev = al_open(vista);
    }
    if (s_dev) {
        /* Stereo sources: every voice hw takes is played as one. */
        static const ALint attrs[] = { ALC_STEREO_SOURCES, 64, ALC_MONO_SOURCES, 32, 0 };
        s_ctx = s_al.alcCreateContext(s_dev, attrs);
        if (!s_ctx)
            s_ctx = s_al.alcCreateContext(s_dev, NULL);
        if (s_ctx && s_al.alcMakeContextCurrent(s_ctx)) {
            caps.device = 1;
            name = s_al.alcGetString(s_dev, ALC_DEVICE_SPECIFIER);
            caps.hardware = apu_hwmix_device_is_hardware(name, vista);
            caps.efx = s_al.alcIsExtensionPresent(s_dev, "ALC_EXT_EFX") != 0;
            s_al.alcGetIntegerv(s_dev, ALC_MONO_SOURCES, 1, &mono);
            s_al.alcGetIntegerv(s_dev, ALC_STEREO_SOURCES, 1, &stereo);
            if (caps.efx)
                s_al.alcGetIntegerv(s_dev, ALC_MAX_AUXILIARY_SENDS, 1, &sends);
            fprintf(stderr, "[APU-HWMIX] opened '%s' (%s, %s, OpenAL %s): %s,"
                            " sources %d stereo %d mono, EFX %s (%d sends)\n",
                    name ? name : "", s_al.alGetString(AL_VENDOR),
                    s_al.alGetString(AL_RENDERER), s_al.alGetString(AL_VERSION),
                    caps.hardware ? "hardware" : "software", stereo, mono,
                    caps.efx ? "yes" : "no", sends);
        }
    }

    path = apu_hwmix_choose(mode, &caps, &build, why, sizeof(why));
    fprintf(stderr, "[APU-HWMIX] %s\n", why);
    if (path != APU_PATH_HW) {
        apu_hwmix_backend_shutdown();
        return;
    }
    s_al.alDistanceModel(AL_NONE);
    s_al.alGetError();
    /* Every voice is a stereo source; keep one back for the overflow
     * stream (phase 3). A device that does not say: try-allocate. */
    s_max_live = stereo > 1 ? (uint32_t)stereo - 1u : MCPX_HW_MAX_VOICES;
    s_live = 0;
    memset(s_v, 0, sizeof(s_v));
    memset(&s_stat, 0, sizeof(s_stat));
    s_frame = 1;
    g_apu_hwmix = &s_al_ops;
}

void apu_hwmix_backend_shutdown(void)
{
    g_apu_hwmix = NULL;
    if (s_ctx) {
        for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++)
            hv_release(&s_v[v], 0);
        s_al.alcMakeContextCurrent(NULL);
        s_al.alcDestroyContext(s_ctx);
    }
    s_ctx = NULL;
    if (s_dev)
        s_al.alcCloseDevice(s_dev);
    s_dev = NULL;
    if (s_al.lib)
        FreeLibrary(s_al.lib);
    memset(&s_al, 0, sizeof(s_al));
}

#else /* !_WIN32 */

/* OpenAL on POSIX hosts would load libopenal the same way; not done yet. */
void apu_hwmix_backend_init(void)
{
    const char *e = getenv("RECOMP_APU_HWMIX");
    g_apu_hwmix = NULL;
    if (e && *e && apu_hwmix_parse_mode(e, NULL) != APU_HWMIX_AUTO)
        fprintf(stderr, "[APU-HWMIX] no OpenAL back end on this platform yet:"
                        " today's path\n");
}

void apu_hwmix_backend_shutdown(void)
{
    g_apu_hwmix = NULL;
}

#endif
