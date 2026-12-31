/*
 * apu_openal.c -- the APU's output on OpenAL, for machines where today's
 * path costs too much CPU (RECOMP_APU_HWMIX = auto | 0 | fx | hw).
 *
 *   auto, 0  today's path, unchanged and bit-exact: our VP, the GP running
 *            the title's DSP program, XAudio2. The default; OpenAL is not
 *            even loaded, whatever the host has.
 *   fx       "approximate effects": our VP mix stays, the GP is skipped,
 *            the reverb is OpenAL EFX -- on the card with a hardware OpenAL
 *            device, in software (OpenAL Soft) otherwise -- and the output
 *            goes through OpenAL.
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
 * fx (phase 2, this build) replaces the DSP stage, not the voices; the GP
 * never runs (apu_fx.c: the image and the mapping; apu_fx_stage.c: the
 * runtime; the device part below):
 *   - the loader: with the GP off, its commands are answered here, doing
 *     what the loader's own DSP code does with X and Y memory (code load
 *     clears them, state loads copy from the scratch). DirectSound needs
 *     that: it reads the effects' state back through the GP window
 *     (GetEffectData) to compute the reverb.
 *   - which program: at the image download (loader command 3) the effect
 *     list DirectSound leaves in the scratch is read and every effect's kind
 *     told by a hash of its code; only images made of the XDK effects fx
 *     knows, routed in the shapes it models, are taken. Anything else gives
 *     the GP back before the command is answered: the GP takes it, and
 *     today's DSP stage runs (one [APU-FX] line says why).
 *   - the fold: mcpx_apu_dsp_frame's place. Dry front pair = bins 0/1 plus
 *     the 3D front bins 6/7 at the crosstalk effect's measured level (-3 dB;
 *     its filters are not reproduced); the reverb send = the bin the reverbs
 *     read (bin 10, the I3DL2 send, through the image's splitter).
 *   - the reverb parameters: CommitI3DL2Listener writes DirectSound's
 *     calculation into the reverb's state; fx hashes those words, and on a
 *     change turns them back into I3DL2 values (the inverses are in
 *     apu_fx.h) and those into EFX reverb values.
 *   - the output: the whole of it through OpenAL, the dry pair and the
 *     reverb send as two streams fed in step on one device (one clock, dry
 *     and wet aligned), behind the xa2_* contract so the APU's pacing is
 *     unchanged. XAudio2 is not used in fx, and is loaded at run time
 *     anyway (apu_xaudio2.c), so the program starts where it does not exist.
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
#include "apu_fx.h"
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

#define AL_STOPPED              0x1014
#define AL_INITIAL              0x1011
#define AL_BUFFERS_QUEUED       0x1015
#define AL_FORMAT_MONO8         0x1100
#define AL_FORMAT_MONO16        0x1101
#define AL_FORMAT_MONO_FLOAT32  0x10010     /* AL_EXT_FLOAT32 */

/* EFX (ALC_EXT_EFX), from the Effects Extension Guide */
#define AL_DIRECT_FILTER                0x20005
#define AL_AUXILIARY_SEND_FILTER        0x20006
#define AL_EFFECT_TYPE                  0x8001
#define AL_EFFECT_REVERB                0x0001
#define AL_EFFECT_EAXREVERB             0x8000
#define AL_FILTER_TYPE                  0x8001
#define AL_FILTER_LOWPASS               0x0001
#define AL_LOWPASS_GAIN                 0x0001
#define AL_LOWPASS_GAINHF               0x0002
#define AL_EFFECTSLOT_EFFECT            0x0001
#define AL_EFFECTSLOT_GAIN              0x0002
#define AL_EFFECTSLOT_AUXILIARY_SEND_AUTO 0x0003
#define AL_EFFECTSLOT_NULL              0
#define AL_FILTER_NULL                  0
/* AL_REVERB_* */
#define AL_REVERB_DENSITY               0x0001
#define AL_REVERB_DIFFUSION             0x0002
#define AL_REVERB_GAIN                  0x0003
#define AL_REVERB_GAINHF                0x0004
#define AL_REVERB_DECAY_TIME            0x0005
#define AL_REVERB_DECAY_HFRATIO         0x0006
#define AL_REVERB_REFLECTIONS_GAIN      0x0007
#define AL_REVERB_REFLECTIONS_DELAY     0x0008
#define AL_REVERB_LATE_REVERB_GAIN      0x0009
#define AL_REVERB_LATE_REVERB_DELAY     0x000A
#define AL_REVERB_AIR_ABSORPTION_GAINHF 0x000B
#define AL_REVERB_ROOM_ROLLOFF_FACTOR   0x000C
#define AL_REVERB_DECAY_HFLIMIT         0x000D
/* AL_EAXREVERB_* */
#define AL_EAXREVERB_DENSITY            0x0001
#define AL_EAXREVERB_DIFFUSION          0x0002
#define AL_EAXREVERB_GAIN               0x0003
#define AL_EAXREVERB_GAINHF             0x0004
#define AL_EAXREVERB_GAINLF             0x0005
#define AL_EAXREVERB_DECAY_TIME         0x0006
#define AL_EAXREVERB_DECAY_HFRATIO      0x0007
#define AL_EAXREVERB_DECAY_LFRATIO      0x0008
#define AL_EAXREVERB_REFLECTIONS_GAIN   0x0009
#define AL_EAXREVERB_REFLECTIONS_DELAY  0x000A
#define AL_EAXREVERB_LATE_REVERB_GAIN   0x000C
#define AL_EAXREVERB_LATE_REVERB_DELAY  0x000D
#define AL_EAXREVERB_AIR_ABSORPTION_GAINHF 0x0013
#define AL_EAXREVERB_HFREFERENCE        0x0014
#define AL_EAXREVERB_ROOM_ROLLOFF_FACTOR 0x0016
#define AL_EAXREVERB_DECAY_HFLIMIT      0x0017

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
    void       *(__cdecl *alGetProcAddress)(const char *);
    ALboolean   (__cdecl *alIsExtensionPresent)(const char *);
    void        (__cdecl *alSourcePlayv)(ALsizei, const ALuint *);
    void        (__cdecl *alSourceStopv)(ALsizei, const ALuint *);
    void        (__cdecl *alSource3i)(ALuint, ALenum, ALint, ALint, ALint);
    /* EFX, through alGetProcAddress (fx only) */
    void        (__cdecl *alGenEffects)(ALsizei, ALuint *);
    void        (__cdecl *alDeleteEffects)(ALsizei, const ALuint *);
    void        (__cdecl *alEffecti)(ALuint, ALenum, ALint);
    void        (__cdecl *alEffectf)(ALuint, ALenum, ALfloat);
    void        (__cdecl *alGenFilters)(ALsizei, ALuint *);
    void        (__cdecl *alDeleteFilters)(ALsizei, const ALuint *);
    void        (__cdecl *alFilteri)(ALuint, ALenum, ALint);
    void        (__cdecl *alFilterf)(ALuint, ALenum, ALfloat);
    void        (__cdecl *alGenAuxiliaryEffectSlots)(ALsizei, ALuint *);
    void        (__cdecl *alDeleteAuxiliaryEffectSlots)(ALsizei, const ALuint *);
    void        (__cdecl *alAuxiliaryEffectSloti)(ALuint, ALenum, ALint);
    void        (__cdecl *alAuxiliaryEffectSlotf)(ALuint, ALenum, ALfloat);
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
    AL_PROC(alGetProcAddress);
    AL_PROC(alIsExtensionPresent);
    AL_PROC(alSourcePlayv);
    AL_PROC(alSourceStopv);
    AL_PROC(alSource3i);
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
#define HWMIX_REFILL_MS   30u        /* queued at once when below that */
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
    float     px, pz;          /* the position last sent (group voices) */
    uint32_t  retired;     /* frames of the buffers unqueued, mod ring size */
    uint32_t  last_cbo;    /* what it last reported to the VP */
    uint32_t  seen;        /* VP frame it was last offered in */
    uint32_t  poll;
    uint32_t  cooldown;    /* frames before it may be taken again */
    bool      live;
    bool      adpcm;       /* decoded through io->read_adpcm */
    int       group;       /* the bin a multipass voice places it from, or -1 */
    float     src_gain;    /* a group voice's level into that bin */
    bool      placed;      /* a placer has set its gain and direction */
    bool      due;         /* its poll came in this frame: update the source */
} HwVoice;

static ALCdevice  *s_dev;
/* Sources by kind: a mono voice plays on a mono source (one hardware voice
 * on a card such as the SB Live!), a stereo voice on a stereo source (two). */
static uint32_t s_max_live[2];  /* [0] mono, [1] stereo the device offers */
static uint32_t s_live[2];      /* in use */
static ALCcontext *s_ctx;
static HwVoice s_v[MCPX_HW_MAX_VOICES];
static uint32_t s_frame = 1;
static uint8_t s_stage[HWMIX_STAGE * 4];

/* Group voices taken in this frame and not yet placed (by voice number). */
static uint16_t s_pend[MCPX_HW_MAX_VOICES];
static uint32_t s_npend;
static float s_pan_deg = 90.0f;          /* RECOMP_APU_HWMIX_PAN_DEG */
static uint32_t s_poll_frames = HWMIX_POLL; /* RECOMP_APU_HWMIX_POLL */
static uint32_t s_refill_ms = HWMIX_REFILL_MS; /* RECOMP_APU_HWMIX_REFILL_MS */

/* RECOMP_APU_HWMIX_TIMES=1 (diagnosis): time the OpenAL work for the cost
 * line. Off by default: the clock is read tens of times a VP frame, and
 * where it is a chipset timer (Windows XP) each read costs microseconds. */
static int s_times;

static uint64_t hw_ticks(void)
{
    LARGE_INTEGER t;
    if (!s_times)
        return 0;
    QueryPerformanceCounter(&t);
    return (uint64_t)t.QuadPart;
}

/* A source update is sent only when it is heard: a hardware device turns
 * each one into a driver call (on a Creative card a DirectSound3D buffer
 * call into the kernel), which costs more than the mixing it replaces. */
static bool hw_differs(float a, float b, float rel)
{
    float d = a - b;
    if (d < 0.0f) d = -d;
    return d > rel * (a > b ? a : b) || (a == 0.0f) != (b == 0.0f);
}

static struct {
    uint32_t frames;
    uint64_t on_host;                    /* voice-frames played by OpenAL */
    uint64_t grouped, unplaced;          /* of them: in a group; not placed */
    uint64_t t_poll, t_fill, t_place;    /* QPC ticks in OpenAL work, by kind */
    uint32_t n_pitch, n_gain, n_pos, n_fill; /* source updates and buffers queued */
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
        s_live[h->channels == 2]--;
    }
    memset(h, 0, sizeof(*h));
    h->cooldown = cooldown;
}

static bool fmt_adpcm(const ApuHwVoiceIn *in)
{
    return ((in->fmt & NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE) >> 30)
           == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM;
}

static uint32_t fmt_key(const ApuHwVoiceIn *in, uint32_t *channels, uint32_t *bytes)
{
    /* U8, S16 and ADPCM get here (apu_hwmix_classify); ADPCM is queued
     * decoded, as 16-bit. */
    bool adpcm = fmt_adpcm(in);
    *channels = (in->fmt & NV_PAVS_VOICE_CFG_FMT_STEREO) ? 2u : 1u;
    *bytes = adpcm || (in->fmt & NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE) ? 2u : 1u;
    return (adpcm ? 0x100u : 0u) | *channels << 4 | *bytes;
}

/* One chunk into the staging buffer at frame `at`, in the voice's own
 * channels (a mono source reaches both front speakers unpanned). */
static void hv_stage(HwVoice *h, uint32_t ba, const ApuHwVoiceIo *io,
                     const ApuHwChunk *c, uint32_t at)
{
    uint32_t in_align = h->channels * h->bytes;
    uint8_t *dst = s_stage + at * in_align;

    if (c->silence) {
        memset(dst, h->bytes == 1 ? 0x80 : 0x00, c->frames * in_align);
        return;
    }
    if (h->adpcm) {
        io->read_adpcm(io->ctx, ba, h->channels, c->src, c->frames, (int16_t *)dst);
        return;
    }
    io->read(io->ctx, ba + c->src * in_align, dst, c->frames * in_align);
}

/* Queue what the ring wants ahead of the play position. */
static int hv_fill(HwVoice *h, uint32_t ba, const ApuHwVoiceIo *io)
{
    uint32_t low = h->hz * HWMIX_AHEAD_MS / 1000u
                 + h->hz * s_poll_frames * NUM_SAMPLES_PER_FRAME / 48000u;
    uint32_t target = low + h->hz * s_refill_ms / 1000u;
    ALenum fmt = h->channels == 2 ? (h->bytes == 1 ? AL_FORMAT_STEREO8 : AL_FORMAT_STEREO16)
                                  : (h->bytes == 1 ? AL_FORMAT_MONO8 : AL_FORMAT_MONO16);

    /* Each buffer is a driver call (on a Creative card ~90 us, XP run 34):
     * top up only when below the low mark, then by REFILL_MS at once. */
    if (h->ring.ahead >= low)
        return 1;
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
        s_stat.n_fill++;
        s_al.alBufferData(h->bufs[slot], fmt, s_stage,
                          (ALsizei)(n * h->channels * h->bytes), (ALsizei)h->base_hz);
        s_al.alSourceQueueBuffers(h->src, 1, &h->bufs[slot]);
        h->frames[slot] = n;
        if (s_al.alGetError() != AL_NO_ERROR)
            return 0;
    }
    return 1;
}

static int hv_create(HwVoice *h, const ApuHwVoiceIn *in, uint32_t ba,
                     const ApuHwVoiceIo *io, uint32_t cbo, uint32_t lead,
                     float gain, int group)
{
    uint32_t channels, bytes;

    memset(h, 0, sizeof(*h));
    fmt_key(in, &channels, &bytes);
    if (s_live[channels == 2] >= s_max_live[channels == 2])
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
    s_live[channels == 2]++;
    h->fmt_key = fmt_key(in, &h->channels, &h->bytes);
    h->hz = h->base_hz = apu_hwmix_frequency(in->rate);
    h->pitch = 1.0f;
    h->adpcm = fmt_adpcm(in);
    h->group = group;
    if (group >= 0) {
        /* silent until its placer gives the level and direction */
        h->src_gain = gain;
        gain = 0.0f;
    }
    h->gain = gain;
    for (uint32_t i = 0; i < HWMIX_BUFS; i++)
        h->free_slot[i] = (uint8_t)i;
    h->nfree = HWMIX_BUFS;

    /* Unpanned and unattenuated: the source is the listener's own (a
     * group voice is placed in front until its placer moves it). */
    s_al.alSourcei(h->src, AL_SOURCE_RELATIVE, AL_TRUE);
    s_al.alSource3f(h->src, AL_POSITION, 0.0f, 0.0f, group >= 0 ? -1.0f : 0.0f);
    s_al.alSourcef(h->src, AL_ROLLOFF_FACTOR, 0.0f);
    s_al.alSourcef(h->src, AL_PITCH, 1.0f);
    s_al.alSourcef(h->src, AL_GAIN, gain);

    apu_hwring_init(&h->ring, HWMIX_RING_FRAMES, cbo, in->lbo, in->ebo,
                    (in->fmt & NV_PAVS_VOICE_CFG_FMT_LOOP) != 0, lead);
    h->last_cbo = cbo;
    h->poll = in->voice % s_poll_frames; /* spread the polls over frames */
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

/* RECOMP_APU_HWMIX_LOG=1 (diagnosis): a voice's descriptor when it is
 * refused for a reason other than the last one logged for it, at most 400. */
static void hw_reject_log(const ApuHwVoiceIn *in, ApuHwReject why)
{
    static int on = -1;
    static uint8_t last[MCPX_HW_MAX_VOICES];
    static unsigned lines;
    if (on < 0) {
        const char *e = getenv("RECOMP_APU_HWMIX_LOG");
        on = e && e[0] == '1';
    }
    if (!on || last[in->voice % MCPX_HW_MAX_VOICES] == (uint8_t)why || lines >= 400)
        return;
    last[in->voice % MCPX_HW_MAX_VOICES] = (uint8_t)why;
    lines++;
    fprintf(stderr, "[APU-HWMIX] voice %u %s: fmt %08X misc %08X rate %.4f ea %.3f bins "
            "%u/%03X %u/%03X %u/%03X %u/%03X %u/%03X %u/%03X %u/%03X %u/%03X\n",
            in->voice, apu_hwmix_reject_name(why), in->fmt, in->misc, in->rate, in->ea,
            in->bin[0], in->vol[0] & 0xFFF, in->bin[1], in->vol[1] & 0xFFF, in->bin[2],
            in->vol[2] & 0xFFF, in->bin[3], in->vol[3] & 0xFFF, in->bin[4], in->vol[4] & 0xFFF,
            in->bin[5], in->vol[5] & 0xFFF, in->bin[6], in->vol[6] & 0xFFF, in->bin[7],
            in->vol[7] & 0xFFF);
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
    int group = why == APU_HWV_OK ? apu_hwmix_group_bin(in) : -1;
    uint64_t t0, t1;

    if (why != APU_HWV_OK) {
        hw_reject_log(in, why);
        return hw_reject(h, why);
    }
    if (h->cooldown) {
        h->cooldown--;
        s_stat.reject[APU_HWV_DEVICE]++;
        return 0;
    }
    /* A new start, another format, or the title moved the play offset
     * (SET_VOICE_BUF_CBO): start the source again from where the VP is. */
    if (h->live && (restart || fmt_key(in, &channels, &bytes) != h->fmt_key ||
                    in->cbo != h->last_cbo || h->group != group))
        hv_release(h, 0);
    if (!h->live) {
        if (group >= 0) {
            gain = apu_hwmix_group_gain(in, group);
        } else {
            apu_hwmix_gains(in, &l, &r);
            if (!apu_hwmix_source_gain(l, r, &gain))
                return hw_reject(h, APU_HWV_PAN);
        }
        /* Sources are few on a hardware device (32 on an SB Live!): a voice
         * gets one when it is heard, and keeps it while it plays. */
        if (gain == 0.0f)
            return hw_reject(h, APU_HWV_SILENT);
        if (!hv_create(h, in, ba, io, in->cbo, lead_frames(in), gain, group))
            return hw_reject(h, APU_HWV_DEVICE);
    }

    h->seen = s_frame;
    s_stat.on_host++;
    *ended = false;
    h->due = false;
    if (group >= 0) {
        s_stat.grouped++;
        if (s_npend < MCPX_HW_MAX_VOICES)
            s_pend[s_npend++] = (uint16_t)(in->voice % MCPX_HW_MAX_VOICES);
    }
    if (++h->poll < s_poll_frames) {
        *cbo = h->last_cbo;
        return 1;
    }
    h->poll = 0;
    h->due = true;
    t0 = hw_ticks();

    if (group >= 0) {
        h->src_gain = apu_hwmix_group_gain(in, group);   /* AL_GAIN in al_place */
        gain = h->gain;
    } else {
        apu_hwmix_gains(in, &l, &r);
        if (!apu_hwmix_source_gain(l, r, &gain))
            return hw_reject(h, APU_HWV_PAN);
    }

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
            if (!hv_create(h, in, ba, io, at, 0, group >= 0 ? h->src_gain : gain, group))
                return hw_reject(h, APU_HWV_DEVICE);
            h->seen = s_frame;
            *cbo = at;
            return 1;
        }
        if (hw_differs(p, h->pitch, 0.003f)) {
            s_al.alSourcef(h->src, AL_PITCH, p);
            h->pitch = p;
            s_stat.n_pitch++;
        }
        h->hz = hz;
    }
    if (hw_differs(gain, h->gain, 0.02f)) {      /* ~0.2 dB */
        s_al.alSourcef(h->src, AL_GAIN, gain);
        h->gain = gain;
        s_stat.n_gain++;
    }
    t1 = hw_ticks();
    s_stat.t_poll += t1 - t0;
    hv_fill(h, ba, io);
    s_stat.t_fill += hw_ticks() - t1;
    t0 = hw_ticks();
    if (state != AL_PLAYING) {
        /* It ran dry: play what was just queued. */
        s_stat.starved++;
        s_al.alSourcePlay(h->src);
    }
    s_al.alGetError();
    s_stat.t_poll += hw_ticks() - t0;
    *cbo = h->ring.play_src <= in->ebo ? h->ring.play_src : in->ebo;
    h->last_cbo = *cbo;
    return 1;
}

/* A multipass voice reads `bin`: the group voices taken for it since the
 * last placer of that bin get its level and direction (on their poll
 * frames, and at once when not yet placed). */
static void al_place(const ApuHwVoiceIn *placer, int bin)
{
    float l, r, g, x, z;
    uint32_t i, kept = 0;

    uint64_t t0;
    bool any = false;

    for (i = 0; i < s_npend && !any; i++) {
        const HwVoice *h = &s_v[s_pend[i]];
        any = h->group == bin && h->live && (!h->placed || h->due);
    }
    if (!any) {                         /* nothing to send this frame */
        for (i = 0; i < s_npend; i++)
            if (s_v[s_pend[i]].group != bin)
                s_pend[kept++] = s_pend[i];
        s_npend = kept;
        return;
    }
    t0 = hw_ticks();
    apu_hwmix_place_gains(placer, &l, &r);
    apu_hwmix_pan(l, r, s_pan_deg, &g, &x, &z);
    for (i = 0; i < s_npend; i++) {
        HwVoice *h = &s_v[s_pend[i]];
        float total;
        if (h->group != bin) {
            s_pend[kept++] = s_pend[i];
            continue;
        }
        if (!h->live || (h->placed && !h->due))
            continue;
        total = h->src_gain * g;
        if (total > 1.0f)
            total = 1.0f;
        if (!h->placed || hw_differs(total, h->gain, 0.02f)) {
            s_al.alSourcef(h->src, AL_GAIN, total);
            h->gain = total;
            s_stat.n_gain++;
        }
        /* ~1 degree */
        if (!h->placed || (x - h->px) * (x - h->px) + (z - h->pz) * (z - h->pz) > 3e-4f) {
            s_al.alSource3f(h->src, AL_POSITION, x, 0.0f, z);
            h->px = x;
            h->pz = z;
            s_stat.n_pos++;
        }
        h->placed = true;
    }
    s_npend = kept;
    s_stat.t_place += hw_ticks() - t0;
}

static void al_frame_end(void)
{
    uint32_t live = 0;

    /* Group voices no placer read this frame: not heard (their bin went
     * nowhere in the software mix either). */
    for (uint32_t i = 0; i < s_npend; i++) {
        HwVoice *h = &s_v[s_pend[i]];
        s_stat.unplaced++;
        if (h->live && h->gain != 0.0f) {
            s_al.alSourcef(h->src, AL_GAIN, 0.0f);
            h->gain = 0.0f;
        }
    }
    s_npend = 0;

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
                        " underruns %u; placed by a multipass voice %llu, not placed %llu\n",
                s_stat.created, s_stat.restarts, s_stat.starved, s_stat.underruns,
                (unsigned long long)s_stat.grouped, (unsigned long long)s_stat.unplaced);
        {
            LARGE_INTEGER f;
            double us;
            QueryPerformanceFrequency(&f);
            us = 1e6 / (double)f.QuadPart / (double)s_stat.frames;
            fprintf(stderr, "[APU-HWMIX] host mixer cost per VP frame: source polls %.1f us,"
                            " buffers %.1f us, placement %.1f us; per second %.0f pitch,"
                            " %.0f gain, %.0f position updates, %.0f buffers (poll every %u"
                            " frames)\n",
                    (double)s_stat.t_poll * us, (double)s_stat.t_fill * us,
                    (double)s_stat.t_place * us,
                    s_stat.n_pitch * 1500.0 / s_stat.frames, s_stat.n_gain * 1500.0 / s_stat.frames,
                    s_stat.n_pos * 1500.0 / s_stat.frames, s_stat.n_fill * 1500.0 / s_stat.frames,
                    s_poll_frames);
        }
        memset(&s_stat, 0, sizeof(s_stat));
    }
}

static const ApuHwMixOps s_al_ops = { al_voice, al_place, al_frame_end };

/* ============================================================
 * fx: the reverb on EFX, and the output stream
 *
 * fx sends the whole output through OpenAL: the dry front pair as one
 * streamed stereo source, the reverb send (apu_fx_wet_take) as one streamed
 * mono source whose direct path is muted and whose auxiliary sends feed one
 * or two effect slots holding the reverbs. Both are fed the same buffers in
 * step and started together, so dry and wet share the device's clock, and
 * the stream stands behind the xa2_* contract (xa2_set_backend): the APU's
 * pacing reads this queue as it reads XAudio2's. XAudio2 is then not used at
 * all, which is also what lets fx run where XAudio2 2.8 does not exist.
 * ============================================================ */

#define FXO_BUFS_MAX 8
#define FXO_BUF_MAX  4096

static struct {
    int      on;           /* sources, slots and buffers made */
    int      eax;          /* AL_EFFECT_EAXREVERB, else AL_EFFECT_REVERB */
    int      wet_float;    /* AL_EXT_FLOAT32 for the send */
    unsigned slots;
    ALuint   src[2];       /* 0: dry stereo 16-bit; 1: reverb send, mono */
    ALuint   buf[2][FXO_BUFS_MAX];
    ALuint   freeb[2][FXO_BUFS_MAX];
    int      nfree[2];
    ALuint   slot[APU_FX_MAX_REVERBS], effect[APU_FX_MAX_REVERBS], mute;
    int      nbufs, bsz, fill;
    int16_t  dry[FXO_BUF_MAX][2];
    float    wet[FXO_BUF_MAX], wet_in[FXO_BUF_MAX];
    int16_t  wet16[FXO_BUF_MAX];
    uint64_t retired;      /* dry samples of the buffers taken back */
    unsigned underruns, written;
    int      dry_spell;
    ULONGLONG underrun_logged;
    ApuFxDeviceStats st;
} s_fx;

static int efx_load(void)
{
#define EFX_PROC(name) \
    if (!(*(void **)&s_al.name = s_al.alGetProcAddress(#name))) return 0
    EFX_PROC(alGenEffects);
    EFX_PROC(alDeleteEffects);
    EFX_PROC(alEffecti);
    EFX_PROC(alEffectf);
    EFX_PROC(alGenFilters);
    EFX_PROC(alDeleteFilters);
    EFX_PROC(alFilteri);
    EFX_PROC(alFilterf);
    EFX_PROC(alGenAuxiliaryEffectSlots);
    EFX_PROC(alDeleteAuxiliaryEffectSlots);
    EFX_PROC(alAuxiliaryEffectSloti);
    EFX_PROC(alAuxiliaryEffectSlotf);
#undef EFX_PROC
    return 1;
}

static void fx_set_effect(ALuint fx, const ApuFxEfx *e)
{
    if (s_fx.eax) {
        s_al.alEffectf(fx, AL_EAXREVERB_DENSITY, e->density);
        s_al.alEffectf(fx, AL_EAXREVERB_DIFFUSION, e->diffusion);
        s_al.alEffectf(fx, AL_EAXREVERB_GAIN, e->gain);
        s_al.alEffectf(fx, AL_EAXREVERB_GAINHF, e->gain_hf);
        s_al.alEffectf(fx, AL_EAXREVERB_GAINLF, 1.0f);
        s_al.alEffectf(fx, AL_EAXREVERB_DECAY_TIME, e->decay_time);
        s_al.alEffectf(fx, AL_EAXREVERB_DECAY_HFRATIO, e->decay_hf_ratio);
        s_al.alEffectf(fx, AL_EAXREVERB_DECAY_LFRATIO, 1.0f);
        s_al.alEffectf(fx, AL_EAXREVERB_REFLECTIONS_GAIN, e->reflections_gain);
        s_al.alEffectf(fx, AL_EAXREVERB_REFLECTIONS_DELAY, e->reflections_delay);
        s_al.alEffectf(fx, AL_EAXREVERB_LATE_REVERB_GAIN, e->late_gain);
        s_al.alEffectf(fx, AL_EAXREVERB_LATE_REVERB_DELAY, e->late_delay);
        s_al.alEffectf(fx, AL_EAXREVERB_AIR_ABSORPTION_GAINHF, 1.0f);
        s_al.alEffectf(fx, AL_EAXREVERB_HFREFERENCE, e->hf_reference);
        s_al.alEffectf(fx, AL_EAXREVERB_ROOM_ROLLOFF_FACTOR, 0.0f);
        s_al.alEffecti(fx, AL_EAXREVERB_DECAY_HFLIMIT, e->decay_hf_limit ? AL_TRUE : AL_FALSE);
    } else {
        /* The standard reverb has no HF reference (it is 5000 Hz there). */
        s_al.alEffectf(fx, AL_REVERB_DENSITY, e->density);
        s_al.alEffectf(fx, AL_REVERB_DIFFUSION, e->diffusion);
        s_al.alEffectf(fx, AL_REVERB_GAIN, e->gain);
        s_al.alEffectf(fx, AL_REVERB_GAINHF, e->gain_hf);
        s_al.alEffectf(fx, AL_REVERB_DECAY_TIME, e->decay_time);
        s_al.alEffectf(fx, AL_REVERB_DECAY_HFRATIO, e->decay_hf_ratio);
        s_al.alEffectf(fx, AL_REVERB_REFLECTIONS_GAIN, e->reflections_gain);
        s_al.alEffectf(fx, AL_REVERB_REFLECTIONS_DELAY, e->reflections_delay);
        s_al.alEffectf(fx, AL_REVERB_LATE_REVERB_GAIN, e->late_gain);
        s_al.alEffectf(fx, AL_REVERB_LATE_REVERB_DELAY, e->late_delay);
        s_al.alEffectf(fx, AL_REVERB_AIR_ABSORPTION_GAINHF, 1.0f);
        s_al.alEffectf(fx, AL_REVERB_ROOM_ROLLOFF_FACTOR, 0.0f);
        s_al.alEffecti(fx, AL_REVERB_DECAY_HFLIMIT, e->decay_hf_limit ? AL_TRUE : AL_FALSE);
    }
}

void apu_fx_device_reverb(unsigned k, const ApuFxEfx *e, float gain)
{
    if (!s_fx.on || k >= s_fx.slots)
        return;
    if (e && gain > 0.0f) {
        fx_set_effect(s_fx.effect[k], e);
        /* A slot holds a copy of its effect: load it again after a change. */
        s_al.alAuxiliaryEffectSloti(s_fx.slot[k], AL_EFFECTSLOT_EFFECT, (ALint)s_fx.effect[k]);
        s_al.alAuxiliaryEffectSlotf(s_fx.slot[k], AL_EFFECTSLOT_GAIN, gain);
    } else {
        s_al.alAuxiliaryEffectSlotf(s_fx.slot[k], AL_EFFECTSLOT_GAIN, 0.0f);
    }
    s_al.alGetError();
    s_fx.st.param_sets++;
}

void apu_fx_device_stats(ApuFxDeviceStats *s)
{
    *s = s_fx.st;
    s_fx.st.buffers = s_fx.st.dropped = 0;
    s_fx.st.underruns_dry = s_fx.st.underruns_wet = s_fx.st.param_sets = 0;
}

static int fx_env_int(const char *name, int def, int lo, int hi)
{
    const char *e = getenv(name);
    int v = e && *e ? atoi(e) : def;
    return v < lo ? lo : v > hi ? hi : v;
}

static void fx_close(void)
{
    if (s_fx.src[0] || s_fx.src[1]) {
        s_al.alSourceStopv(2, s_fx.src);
        s_al.alSourcei(s_fx.src[0], AL_BUFFER, 0);
        s_al.alSourcei(s_fx.src[1], AL_BUFFER, 0);
        s_al.alDeleteSources(2, s_fx.src);
    }
    if (s_fx.buf[0][0])
        s_al.alDeleteBuffers(s_fx.nbufs, s_fx.buf[0]);
    if (s_fx.buf[1][0])
        s_al.alDeleteBuffers(s_fx.nbufs, s_fx.buf[1]);
    if (s_al.alDeleteAuxiliaryEffectSlots && s_fx.slot[0]) {
        for (unsigned k = 0; k < s_fx.slots; k++)
            s_al.alAuxiliaryEffectSloti(s_fx.slot[k], AL_EFFECTSLOT_EFFECT, 0);
        s_al.alDeleteAuxiliaryEffectSlots((ALsizei)s_fx.slots, s_fx.slot);
    }
    if (s_al.alDeleteEffects && s_fx.effect[0])
        s_al.alDeleteEffects((ALsizei)s_fx.slots, s_fx.effect);
    if (s_al.alDeleteFilters && s_fx.mute)
        s_al.alDeleteFilters(1, &s_fx.mute);
    if (s_al.alGetError)
        s_al.alGetError();
    memset(&s_fx, 0, sizeof(s_fx));
}

/* The sources, effect slots and buffers fx needs; 0 with the reason. */
static int fx_open(ALint sends, char *why, unsigned n)
{
    memset(&s_fx, 0, sizeof(s_fx));
    if (sends < 1)
        return snprintf(why, n, "the device gives a source no auxiliary send"), 0;
    if (!efx_load())
        return snprintf(why, n, "the EFX entry points are missing"), 0;
    s_al.alGetError();
    s_fx.slots = sends >= 2 ? 2u : 1u;
    s_al.alGenEffects((ALsizei)s_fx.slots, s_fx.effect);
    if (s_al.alGetError() != AL_NO_ERROR) {
        memset(s_fx.effect, 0, sizeof(s_fx.effect));
        fx_close();
        return snprintf(why, n, "no EFX effect objects"), 0;
    }
    s_fx.eax = 1;
    for (unsigned k = 0; k < s_fx.slots; k++)
        s_al.alEffecti(s_fx.effect[k], AL_EFFECT_TYPE, AL_EFFECT_EAXREVERB);
    if (s_al.alGetError() != AL_NO_ERROR) {
        s_fx.eax = 0;
        for (unsigned k = 0; k < s_fx.slots; k++)
            s_al.alEffecti(s_fx.effect[k], AL_EFFECT_TYPE, AL_EFFECT_REVERB);
        if (s_al.alGetError() != AL_NO_ERROR) {
            fx_close();
            return snprintf(why, n, "the device has no reverb effect"), 0;
        }
    }
    s_al.alGenAuxiliaryEffectSlots((ALsizei)s_fx.slots, s_fx.slot);
    if (s_al.alGetError() != AL_NO_ERROR) {
        memset(s_fx.slot, 0, sizeof(s_fx.slot));
        fx_close();
        return snprintf(why, n, "no auxiliary effect slots"), 0;
    }
    for (unsigned k = 0; k < s_fx.slots; k++) {
        s_al.alAuxiliaryEffectSloti(s_fx.slot[k], AL_EFFECTSLOT_AUXILIARY_SEND_AUTO, AL_FALSE);
        s_al.alAuxiliaryEffectSlotf(s_fx.slot[k], AL_EFFECTSLOT_GAIN, 0.0f);
    }
    s_al.alGenFilters(1, &s_fx.mute);
    s_al.alFilteri(s_fx.mute, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
    s_al.alFilterf(s_fx.mute, AL_LOWPASS_GAIN, 0.0f);
    s_al.alFilterf(s_fx.mute, AL_LOWPASS_GAINHF, 0.0f);
    s_al.alGenSources(2, s_fx.src);
    if (s_al.alGetError() != AL_NO_ERROR) {
        memset(s_fx.src, 0, sizeof(s_fx.src));
        fx_close();
        return snprintf(why, n, "no lowpass filter or no two sources"), 0;
    }
    s_fx.bsz = fx_env_int("RECOMP_AUDIO_BUF_SAMPLES", 512, 128, FXO_BUF_MAX);
    s_fx.nbufs = fx_env_int("RECOMP_AUDIO_BUF_COUNT", 6, 2, FXO_BUFS_MAX);
    for (int k = 0; k < 2; k++) {
        s_al.alGenBuffers(s_fx.nbufs, s_fx.buf[k]);
        for (int i = 0; i < s_fx.nbufs; i++)
            s_fx.freeb[k][i] = s_fx.buf[k][i];
        s_fx.nfree[k] = s_fx.nbufs;
        /* Unpanned and unattenuated: the listener's own. */
        s_al.alSourcei(s_fx.src[k], AL_SOURCE_RELATIVE, AL_TRUE);
        s_al.alSource3f(s_fx.src[k], AL_POSITION, 0.0f, 0.0f, 0.0f);
        s_al.alSourcef(s_fx.src[k], AL_ROLLOFF_FACTOR, 0.0f);
        s_al.alSourcef(s_fx.src[k], AL_GAIN, 1.0f);
    }
    /* The send: nothing on the direct path, everything into the slots. */
    s_al.alSourcei(s_fx.src[1], AL_DIRECT_FILTER, (ALint)s_fx.mute);
    for (unsigned k = 0; k < s_fx.slots; k++)
        s_al.alSource3i(s_fx.src[1], AL_AUXILIARY_SEND_FILTER, (ALint)s_fx.slot[k],
                        (ALint)k, AL_FILTER_NULL);
    if (s_al.alGetError() != AL_NO_ERROR) {
        fx_close();
        return snprintf(why, n, "the buffers or the sends could not be set up"), 0;
    }
    s_fx.wet_float = s_al.alIsExtensionPresent("AL_EXT_FLOAT32") != 0;
    s_fx.st.effect = s_fx.eax ? "EAX reverb" : "reverb";
    s_fx.st.wet_format = s_fx.wet_float ? "float32" : "16-bit";
    s_fx.on = 1;
    return 1;
}

static void fxo_reclaim(int k)
{
    ALint p = 0;
    s_al.alGetSourcei(s_fx.src[k], AL_BUFFERS_PROCESSED, &p);
    while (p-- > 0) {
        ALuint b = 0;
        s_al.alSourceUnqueueBuffers(s_fx.src[k], 1, &b);
        if (!b || s_fx.nfree[k] >= s_fx.nbufs)
            break;
        s_fx.freeb[k][s_fx.nfree[k]++] = b;
        if (k == 0)
            s_fx.retired += (uint64_t)s_fx.bsz;
    }
}

static ALint fxo_state(int k)
{
    ALint st = AL_STOPPED;
    s_al.alGetSourcei(s_fx.src[k], AL_SOURCE_STATE, &st);
    return st;
}

static int fxo_init(void)
{
    if (!s_fx.on)
        return 0;
    fprintf(stderr, "[APU-HWMIX] output: OpenAL stream (dry stereo and reverb send,"
                    " %d x %d-sample buffers, send %s, %s), XAudio2 not used\n",
            s_fx.nbufs, s_fx.bsz, s_fx.st.wet_format, s_fx.st.effect);
    return 1;
}

static void fxo_shutdown(void)
{
    /* The sources go with the device (apu_hwmix_backend_shutdown). */
}

static int fxo_is_active(void)
{
    return s_fx.on;
}

static int fxo_submit(const int16_t *samples, int num)
{
    int ok = 1, taken = num < FXO_BUF_MAX ? num : FXO_BUF_MAX, at = 0;

    if (!s_fx.on)
        return 0;
    /* The send for exactly these samples (one EP period at a time). */
    apu_fx_wet_take(s_fx.wet_in, taken);
    while (num > 0) {
        int k = s_fx.bsz - s_fx.fill;
        ALuint b0, b1;
        ALint s0, s1;

        if (k > num)
            k = num;
        memcpy(s_fx.dry[s_fx.fill], samples, (size_t)k * 2 * sizeof(int16_t));
        for (int i = 0; i < k; i++, at++)
            s_fx.wet[s_fx.fill + i] = at < taken ? s_fx.wet_in[at] : 0.0f;
        s_fx.fill += k;
        samples += 2 * k;
        num -= k;
        if (s_fx.fill < s_fx.bsz)
            break;
        s_fx.fill = 0;

        fxo_reclaim(0);
        fxo_reclaim(1);
        if (s_fx.nfree[0] == 0 || s_fx.nfree[1] == 0) {
            ok = 0;
            s_fx.st.dropped++;
            continue;
        }
        b0 = s_fx.freeb[0][--s_fx.nfree[0]];
        b1 = s_fx.freeb[1][--s_fx.nfree[1]];
        s_al.alBufferData(b0, AL_FORMAT_STEREO16, s_fx.dry,
                          s_fx.bsz * 2 * (ALsizei)sizeof(int16_t), 48000);
        if (s_fx.wet_float) {
            s_al.alBufferData(b1, AL_FORMAT_MONO_FLOAT32, s_fx.wet,
                              s_fx.bsz * (ALsizei)sizeof(float), 48000);
        } else {
            for (int i = 0; i < s_fx.bsz; i++) {
                float v = s_fx.wet[i];
                v = v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
                s_fx.wet16[i] = (int16_t)(v * 32767.0f);
            }
            s_al.alBufferData(b1, AL_FORMAT_MONO16, s_fx.wet16,
                              s_fx.bsz * (ALsizei)sizeof(int16_t), 48000);
        }
        s_al.alSourceQueueBuffers(s_fx.src[0], 1, &b0);
        s_al.alSourceQueueBuffers(s_fx.src[1], 1, &b1);
        s_fx.st.buffers++;

        s0 = fxo_state(0);
        s1 = fxo_state(1);
        if (s0 != AL_PLAYING) {
            /* First start, or the stream ran dry: start both at once. */
            if (s1 != AL_PLAYING)
                s_al.alSourcePlayv(2, s_fx.src);
            else
                s_al.alSourcePlay(s_fx.src[0]);
        } else if (s1 != AL_PLAYING) {
            if (s_fx.written)
                s_fx.st.underruns_wet++;
            s_al.alSourcePlay(s_fx.src[1]);
        }
        s_fx.written++;
        if (s_al.alGetError() != AL_NO_ERROR)
            ok = 0;
    }
    return ok;
}

static int fxo_buffer_size(void)
{
    return s_fx.bsz;
}

static int fxo_buffer_count(void)
{
    return s_fx.nbufs;
}

/* As xa2_queued_samples: buffers not yet played plus what is staged; the
 * stream stopping after audio started is one underrun per dry spell. */
static int fxo_queued(void)
{
    ALint q = 0, p = 0;

    if (!s_fx.on)
        return 0;
    s_al.alGetSourcei(s_fx.src[0], AL_BUFFERS_QUEUED, &q);
    s_al.alGetSourcei(s_fx.src[0], AL_BUFFERS_PROCESSED, &p);
    if (s_fx.written > 0 && fxo_state(0) != AL_PLAYING) {
        if (!s_fx.dry_spell) {
            ULONGLONG now = GetTickCount64();
            s_fx.dry_spell = 1;
            s_fx.underruns++;
            s_fx.st.underruns_dry++;
            if (now - s_fx.underrun_logged >= 1000) {
                s_fx.underrun_logged = now;
                fprintf(stderr, "[APU-HWMIX] OpenAL stream underrun x%u\n", s_fx.underruns);
            }
        }
    } else {
        s_fx.dry_spell = 0;
    }
    return (q > p ? q - p : 0) * s_fx.bsz + s_fx.fill;
}

static void fxo_expect_drain(void)
{
    s_fx.dry_spell = 1;
}

static unsigned fxo_underruns(void)
{
    return s_fx.underruns;
}

static uint64_t fxo_samples_played(void)
{
    ALint off = 0, p = 0;

    if (!s_fx.on)
        return 0;
    if (fxo_state(0) == AL_PLAYING) {
        s_al.alGetSourcei(s_fx.src[0], AL_SAMPLE_OFFSET, &off);
        return s_fx.retired + (uint64_t)(off > 0 ? off : 0);
    }
    s_al.alGetSourcei(s_fx.src[0], AL_BUFFERS_PROCESSED, &p);
    return s_fx.retired + (uint64_t)(p > 0 ? p : 0) * (uint64_t)s_fx.bsz;
}

static const Xa2Backend s_fxo_ops = {
    fxo_init, fxo_shutdown, fxo_is_active, fxo_submit, fxo_buffer_size,
    fxo_buffer_count, fxo_queued, fxo_expect_drain, fxo_underruns,
    fxo_samples_played,
};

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
    /* fx: the reverb on EFX, no GP, the output on OpenAL. hw here is the
     * phase 3 preview: unfiltered 2D PCM voices on bins 0/1 go to sources,
     * everything else stays on today's path (VP, GP, XAudio2). */
    ApuHwMixBuild build = { 1, 1, apu_env_on("RECOMP_APU_HWMIX_SOFT") };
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
        /* Mostly mono sources: most voices are mono, and a hardware device
         * splits one pool of voices between the kinds (an SB Live!'s
         * Generic Hardware: 31 mono, or 15 stereo + 1 mono when stereo is
         * asked for first). A few stereo ones for stereo voices and the
         * output stream. Two auxiliary sends: fx feeds up to two reverbs
         * from one source. */
        static const ALint attrs[] = { ALC_MONO_SOURCES, 64, ALC_STEREO_SOURCES, 3,
                                       ALC_MAX_AUXILIARY_SENDS, 2, 0 };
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
    if (path == APU_PATH_FX) {
        char fx_why[160];
        s_al.alDistanceModel(AL_NONE);
        s_al.alGetError();
        if (!fx_open(sends, fx_why, sizeof(fx_why))) {
            fprintf(stderr, "[APU-HWMIX] fx: %s: today's path\n", fx_why);
            apu_hwmix_backend_shutdown();
            return;
        }
        /* The whole output through the stream (xa2_init picks it up), and
         * the GP off until the effects image is judged (apu_fx_stage.c). */
        xa2_set_backend(&s_fxo_ops);
        apu_fx_stage_start(s_fx.slots);
        return;
    }
    if (path != APU_PATH_HW) {
        apu_hwmix_backend_shutdown();
        return;
    }
    s_al.alDistanceModel(AL_NONE);
    s_al.alGetError();
    /* Mono voices on mono sources, stereo ones on stereo sources; keep a
     * stereo source back for the output stream and a mono one for the
     * reverb send. A device that does not say: try-allocate. */
    {
        /* RECOMP_APU_HWMIX_PAN_DEG: the azimuth a hard-left or hard-right
         * group voice is placed at (90 by default; a device whose speakers
         * sit at +-30 degrees pans fully there already). */
        const char *e = getenv("RECOMP_APU_HWMIX_PAN_DEG");
        if (e && atof(e) > 0.0 && atof(e) <= 90.0)
            s_pan_deg = (float)atof(e);
        /* RECOMP_APU_HWMIX_POLL: VP frames between source updates (each
         * 0.67 ms; the queue ahead grows with it) */
        e = getenv("RECOMP_APU_HWMIX_TIMES");
        s_times = e && e[0] == '1';
        e = getenv("RECOMP_APU_HWMIX_POLL");
        if (e && atoi(e) >= 1 && atoi(e) <= 64)
            s_poll_frames = (uint32_t)atoi(e);
        /* RECOMP_APU_HWMIX_REFILL_MS: queued in one buffer when a source runs
         * low (0 = top up at every poll, as before) */
        e = getenv("RECOMP_APU_HWMIX_REFILL_MS");
        if (e && atoi(e) >= 0 && atoi(e) <= 200)
            s_refill_ms = (uint32_t)atoi(e);
    }
    s_max_live[0] = mono > 1 ? (uint32_t)mono - 1u : MCPX_HW_MAX_VOICES;
    s_max_live[1] = stereo > 1 ? (uint32_t)stereo - 1u : stereo == 1 ? 0u : MCPX_HW_MAX_VOICES;
    s_live[0] = s_live[1] = 0;
    fprintf(stderr, "[APU-HWMIX] hw: up to %u mono and %u stereo voices on the device\n",
            s_max_live[0], s_max_live[1]);
    memset(s_v, 0, sizeof(s_v));
    memset(&s_stat, 0, sizeof(s_stat));
    s_frame = 1;
    g_apu_hwmix = &s_al_ops;
}

void apu_hwmix_backend_shutdown(void)
{
    g_apu_hwmix = NULL;
    if (s_fx.on) {
        apu_fx_stage_stop();
        xa2_set_backend(NULL);
        fx_close();
    }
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

/* fx is never chosen here, so the stage never asks the device for these. */
void apu_fx_device_reverb(unsigned slot, const ApuFxEfx *e, float gain)
{
    (void)slot;
    (void)e;
    (void)gain;
}

void apu_fx_device_stats(ApuFxDeviceStats *s)
{
    memset(s, 0, sizeof(*s));
}

#endif
