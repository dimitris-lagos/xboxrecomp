/**
 * XAudio2 Audio Output Backend
 *
 * Provides low-latency audio output via XAudio2 (Win7+).
 * Called from the APU monitor frame to submit mixed samples.
 * Falls back gracefully if XAudio2 is unavailable.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "apu_xaudio2.h"
#include "../platform/recomp_settings.h"

/* The XAudio2 backend is Windows-only. On POSIX hosts apu_sdl2.c provides
 * the same xa2_* functions over SDL2. */
#if defined(_WIN32)

#define COBJMACROS
#include <windows.h>
#include <xaudio2.h>

#pragma comment(lib, "ole32.lib")

/* XAudio2 2.8 comes with Windows 8 and later. It is loaded when it is first
 * needed, not linked, so the program also starts where it is missing
 * (Windows XP and 7, where the output goes to waveOut, or with
 * RECOMP_APU_HWMIX=fx to OpenAL): xaudio2_8.dll, as linked before, else
 * xaudio2_9.dll. */
#if !defined(XAudio2Create)          /* tests/xaudio2 puts a fake in */
typedef HRESULT (__stdcall *Xa2CreateFn)(IXAudio2 **, UINT32, XAUDIO2_PROCESSOR);

static HMODULE xa2_library(void)
{
    static HMODULE lib;

    if (!lib)
        lib = LoadLibraryA("xaudio2_8.dll");
    if (!lib)
        lib = LoadLibraryA("xaudio2_9.dll");
    return lib;
}

static HRESULT xa2_create(IXAudio2 **out, UINT32 flags, XAUDIO2_PROCESSOR proc)
{
    static Xa2CreateFn create;

    if (!create) {
        HMODULE lib = xa2_library();

        if (!lib) {
            fprintf(stderr, "[XA2] no xaudio2_8.dll or xaudio2_9.dll (XAudio2 needs"
                            " Windows 8 or later)\n");
            return E_FAIL;
        }
        create = (Xa2CreateFn)(void *)GetProcAddress(lib, "XAudio2Create");
        if (!create)
            return E_FAIL;
    }
    return create(out, flags, proc);
}
#define XAudio2Create xa2_create
#endif

/* RECOMP_AUDIO_BACKEND=waveout, or no XAudio2 on this system. */
static int xa2_use_waveout(void)
{
    const char *e = getenv("RECOMP_AUDIO_BACKEND");

    if (e && !_stricmp(e, "waveout"))
        return 1;
    return xa2_library() == NULL;
}

/* Another device behind this contract (xa2_set_backend): every xa2_*
 * function hands over to it while it is set. */
static const Xa2Backend *g_xa2_alt;

void xa2_set_backend(const Xa2Backend *b)
{
    g_xa2_alt = b;
}

#define XA2_SAMPLE_RATE   48000
#define XA2_CHANNELS      2
/* Device buffer size and count. Defaults 512 x 6 (10.7 ms each, 64 ms
 * worst case queued); RECOMP_AUDIO_BUF_SAMPLES and RECOMP_AUDIO_BUF_COUNT
 * override them at xa2_init, clamped to the static storage below.
 *
 * Six, not four. In borderless fullscreen each Present blocks until the
 * display's vblank, and with 4 x 512 (43 ms) that jitter took the queue to
 * the low mark, and the pacer then rendered ahead to refill it (measured
 * before v0.18.0's per-frame pacing). The voices' play cursors then ran ahead of a title's own
 * DirectSound stream writes and read its buffer before it was written: Def
 * Jam: Fight for NY crackled all through its opening scene (about 400 such
 * holes in 330 s), with no underrun reported. At 6 x 512 the queue stays
 * between the marks and gets one period per period: 5 holes, as in a
 * window. 64 ms is also the depth the backend had before device pacing. */
#define XA2_BUF_SAMPLES_DEFAULT 512
#define XA2_NUM_BUFS_DEFAULT    6
#define XA2_BUF_SAMPLES_MIN     128
#define XA2_BUF_SAMPLES_MAX     4096
#define XA2_NUM_BUFS_MIN        2
#define XA2_NUM_BUFS_MAX        8

static int g_xa2_buf_samples = XA2_BUF_SAMPLES_DEFAULT;
static int g_xa2_num_bufs    = XA2_NUM_BUFS_DEFAULT;
#define XA2_BUF_SAMPLES g_xa2_buf_samples
#define XA2_NUM_BUFS    g_xa2_num_bufs

static int xa2_env_int(const char *name, int def, int lo, int hi)
{
    const char *e = getenv(name);
    int v;
    if (!e || !*e) return def;
    v = atoi(e);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return v;
}

static IXAudio2               *g_xa2 = NULL;
static IXAudio2MasteringVoice *g_xa2_master = NULL;
static IXAudio2SourceVoice    *g_xa2_source = NULL;
/* One slot more than can be queued: with every buffer on the voice, the
 * next one is staged in a slot the voice does not hold. With only
 * XA2_NUM_BUFS slots the staging buffer was the oldest queued one, and
 * filling it overwrote audio the device had not played yet. */
#define XA2_RING (XA2_NUM_BUFS + 1)
static int16_t                 g_xa2_bufs[XA2_NUM_BUFS_MAX + 1][XA2_BUF_SAMPLES_MAX][2];
static int                     g_xa2_next_buf = 0;
static int                     g_xa2_fill = 0;  /* samples staged in bufs[next_buf] */
static unsigned  g_xa2_underruns;
static int       g_xa2_dry;
static ULONGLONG g_xa2_underrun_logged;
static int                     g_xa2_initialized = 0;
static int                     g_xa2_frames_written = 0;

static int xa2_open(int waveout)
{
    HRESULT hr;
    int com_initialized;
    WAVEFORMATEX wfx = { 0 };

    if (waveout) {
        if (!g_waveout_backend.init()) return 0;
        g_xa2_alt = &g_waveout_backend;
        return 1;
    }

    g_xa2_buf_samples = xa2_env_int("RECOMP_AUDIO_BUF_SAMPLES",
                                    XA2_BUF_SAMPLES_DEFAULT,
                                    XA2_BUF_SAMPLES_MIN, XA2_BUF_SAMPLES_MAX);
    g_xa2_num_bufs = xa2_env_int("RECOMP_AUDIO_BUF_COUNT", XA2_NUM_BUFS_DEFAULT,
                                 XA2_NUM_BUFS_MIN, XA2_NUM_BUFS_MAX);

    hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
        fprintf(stderr, "[XA2] CoInitializeEx failed: 0x%08lX\n", hr);
        return 0;
    }
    com_initialized = SUCCEEDED(hr);

    hr = XAudio2Create(&g_xa2, 0, XAUDIO2_DEFAULT_PROCESSOR);
    if (FAILED(hr) || !g_xa2) {
        fprintf(stderr, "[XA2] XAudio2Create failed: 0x%08lX\n", hr);
        goto fail;
    }

    hr = IXAudio2_CreateMasteringVoice(g_xa2, &g_xa2_master,
        XA2_CHANNELS, XA2_SAMPLE_RATE, 0, NULL, NULL, 0);
    if (FAILED(hr)) {
        fprintf(stderr, "[XA2] CreateMasteringVoice failed: 0x%08lX\n", hr);
        goto fail;
    }

    wfx.wFormatTag      = WAVE_FORMAT_PCM;
    wfx.nChannels       = XA2_CHANNELS;
    wfx.nSamplesPerSec  = XA2_SAMPLE_RATE;
    wfx.wBitsPerSample  = 16;
    wfx.nBlockAlign     = XA2_CHANNELS * 2;
    wfx.nAvgBytesPerSec = XA2_SAMPLE_RATE * wfx.nBlockAlign;

    hr = IXAudio2_CreateSourceVoice(g_xa2, &g_xa2_source,
        &wfx, 0, XAUDIO2_DEFAULT_FREQ_RATIO, NULL, NULL, NULL);
    if (FAILED(hr)) {
        fprintf(stderr, "[XA2] CreateSourceVoice failed: 0x%08lX\n", hr);
        goto fail;
    }

    hr = IXAudio2SourceVoice_Start(g_xa2_source, 0, XAUDIO2_COMMIT_NOW);
    if (FAILED(hr)) {
        fprintf(stderr, "[XA2] Start failed: 0x%08lX\n", hr);
        goto fail;
    }

    g_xa2_next_buf = 0;
    g_xa2_fill = 0;
    g_xa2_dry = 0;
    g_xa2_initialized = 1;
    g_xa2_frames_written = 0;

    fprintf(stderr, "[XA2] XAudio2 initialized (%d Hz stereo 16-bit, %d x %d-sample buffers, %.1f ms queued max)\n",
            XA2_SAMPLE_RATE, XA2_NUM_BUFS, XA2_BUF_SAMPLES,
            1000.0 * XA2_NUM_BUFS * XA2_BUF_SAMPLES / XA2_SAMPLE_RATE);
    return 1;

fail:
    xa2_shutdown();
    /* Failed initialization still runs on the COM-initializing thread. */
    if (com_initialized) CoUninitialize();
    return 0;
}

int xa2_init(void)
{
    if (g_xa2_alt) return g_xa2_alt->init();
    if (g_xa2_initialized) return 1;
    return xa2_open(xa2_use_waveout());
}

void xa2_shutdown(void)
{
    if (g_xa2_alt) {
        g_xa2_alt->shutdown();
        return;
    }
    if (g_xa2_source) {
        IXAudio2SourceVoice_Stop(g_xa2_source, 0, XAUDIO2_COMMIT_NOW);
        IXAudio2SourceVoice_FlushSourceBuffers(g_xa2_source);
        g_xa2_source->lpVtbl->DestroyVoice(g_xa2_source);
        g_xa2_source = NULL;
    }
    if (g_xa2_master) {
        g_xa2_master->lpVtbl->DestroyVoice(g_xa2_master);
        g_xa2_master = NULL;
    }
    if (g_xa2) {
        IXAudio2_Release(g_xa2);
        g_xa2 = NULL;
    }

    if (g_xa2_initialized)
        fprintf(stderr, "[XA2] Shut down (%d frames written)\n", g_xa2_frames_written);
    g_xa2_initialized = 0;
}

int xa2_is_active(void)
{
    if (g_xa2_alt) return g_xa2_alt->is_active();
    return g_xa2_initialized;
}

/* Hand mixed samples to XAudio2. Called from the APU frame thread with one
 * EP period (256 samples) at a time. Samples accumulate in the current device
 * buffer, which is submitted when full, so a call shorter than a buffer is
 * kept, not padded or dropped. Returns 1 if every sample was accepted; 0 if
 * the voice already had every buffer queued when one filled, in which case
 * that buffer is discarded (pacing by queue depth is what prevents it). */
static int xa2_hand_over(const int16_t *samples, int num_samples)
{
    XAUDIO2_VOICE_STATE state;
    XAUDIO2_BUFFER xbuf;
    int idx, n, ok = 1;
    HRESULT hr;

    if (g_xa2_alt) return g_xa2_alt->submit(samples, num_samples);
    if (!g_xa2_initialized || !g_xa2_source) return 0;

    while (num_samples > 0) {
        idx = g_xa2_next_buf;
        n = XA2_BUF_SAMPLES - g_xa2_fill;
        if (n > num_samples) n = num_samples;
        memcpy(g_xa2_bufs[idx][g_xa2_fill], samples,
               n * XA2_CHANNELS * sizeof(int16_t));
        g_xa2_fill += n;
        samples += n * XA2_CHANNELS;
        num_samples -= n;
        if (g_xa2_fill < XA2_BUF_SAMPLES)
            break;

        g_xa2_fill = 0;
        IXAudio2SourceVoice_GetState(g_xa2_source, &state,
                                     XAUDIO2_VOICE_NOSAMPLESPLAYED);
        if ((int)state.BuffersQueued >= XA2_NUM_BUFS) { ok = 0; continue; }

        memset(&xbuf, 0, sizeof(xbuf));
        xbuf.AudioBytes = XA2_BUF_SAMPLES * XA2_CHANNELS * sizeof(int16_t);
        xbuf.pAudioData = (const BYTE *)g_xa2_bufs[idx];
        hr = IXAudio2SourceVoice_SubmitSourceBuffer(g_xa2_source, &xbuf, NULL);
        if (FAILED(hr)) { ok = 0; continue; }

        g_xa2_next_buf = (idx + 1) % XA2_RING;
        g_xa2_frames_written++;
    }
    return ok;
}

/* ---- another output while the title plays --------------------------------- */

#define XA2_FADE 256                /* samples: 5.3 ms */
static int16_t g_xa2_last[2];       /* the last sample pair handed over */
static int     g_xa2_rise;          /* samples left of an opened output's fade-in */
static int     g_xa2_lost;          /* a change left no output: try again at the next */

int xa2_submit_samples(const int16_t *samples, int num_samples)
{
    int ok = 1;

    if (num_samples > 0) {
        g_xa2_last[0] = samples[2 * (num_samples - 1)];
        g_xa2_last[1] = samples[2 * (num_samples - 1) + 1];
    }
    if (g_xa2_rise > 0 && num_samples > 0) {
        int16_t part[XA2_FADE][2];
        int i, n = num_samples < g_xa2_rise ? num_samples : g_xa2_rise;

        for (i = 0; i < n; i++) {
            int up = XA2_FADE - g_xa2_rise + i;
            part[i][0] = (int16_t)(samples[2 * i] * up / XA2_FADE);
            part[i][1] = (int16_t)(samples[2 * i + 1] * up / XA2_FADE);
        }
        g_xa2_rise -= n;
        ok = xa2_hand_over(&part[0][0], n);
        samples += 2 * n;
        num_samples -= n;
    }
    return num_samples > 0 ? xa2_hand_over(samples, num_samples) && ok : ok;
}

/* Waits until the queue holds at most `most` samples; the device may have
 * stopped taking any. */
static void xa2_wait_queue(int most, ULONGLONG until)
{
    for (;;) {
        xa2_expect_drain();
        if (xa2_queued_samples() <= most || GetTickCount64() >= until)
            return;
        Sleep(1);
    }
}

static void xa2_fade_out(void)
{
    static const int16_t silence[XA2_BUF_SAMPLES_MAX][2];
    int16_t part[XA2_FADE][2];
    ULONGLONG until = GetTickCount64() + 400;
    int size = xa2_get_buffer_size(), room = size * xa2_get_buffer_count(), i, n;

    for (i = 0; i < XA2_FADE; i++) {
        part[i][0] = (int16_t)(g_xa2_last[0] * (XA2_FADE - 1 - i) / XA2_FADE);
        part[i][1] = (int16_t)(g_xa2_last[1] * (XA2_FADE - 1 - i) / XA2_FADE);
    }
    xa2_wait_queue(room > XA2_FADE ? room - XA2_FADE : 0, until);
    xa2_hand_over(&part[0][0], XA2_FADE);
    /* The buffer being filled goes out full, and one of silence after it:
     * closing cuts what the system still holds. */
    n = (size - xa2_queued_samples() % size) % size;
    xa2_wait_queue(room > n ? room - n : 0, until);
    xa2_hand_over(&silence[0][0], n);
    xa2_wait_queue(room > size ? room - size : 0, until);
    xa2_hand_over(&silence[0][0], size);
    xa2_wait_queue(0, until);
}

int xa2_follow_settings(void)
{
    static unsigned seen;
    int waveout, was = g_xa2_alt == &g_waveout_backend;

    if (!recomp_settings_new(&seen))
        return 0;
    waveout = xa2_use_waveout();
    if (g_xa2_lost) {
        if (!xa2_open(waveout) && !xa2_open(!waveout))
            return 0;
        g_xa2_lost = 0;
        g_xa2_rise = XA2_FADE;
        return 1;
    }
    if (waveout == was || (g_xa2_alt && !was) || !xa2_is_active())
        return 0;
    xa2_fade_out();
    xa2_shutdown();
    g_xa2_alt = NULL;
    if (!xa2_open(waveout) && !xa2_open(was)) {
        g_xa2_lost = 1;
        fprintf(stderr, "[AUDIO] neither output opens: no sound until the setting changes\n");
    }
    g_xa2_rise = XA2_FADE;
    fprintf(stderr, "[AUDIO] output now %s\n", g_xa2_lost ? "none" : g_xa2_alt ? "waveOut" : "XAudio2");
    return 1;
}

int xa2_get_buffer_size(void)
{
    if (g_xa2_alt) return g_xa2_alt->buffer_size();
    return XA2_BUF_SAMPLES;
}

int xa2_get_buffer_count(void)
{
    if (g_xa2_alt) return g_xa2_alt->buffer_count();
    return XA2_NUM_BUFS;
}

/* Samples handed over and not yet played: the buffers the voice still
 * holds plus what is staged in the next one. Also the underrun detector:
 * the voice running dry after audio has started is one underrun, counted
 * once per dry spell and reported at most once a second. A drain announced
 * by xa2_expect_drain (the frame thread pausing) is not one. */
int xa2_queued_samples(void)
{
    XAUDIO2_VOICE_STATE state;

    if (g_xa2_alt) return g_xa2_alt->queued();
    if (!g_xa2_initialized || !g_xa2_source) return 0;
    IXAudio2SourceVoice_GetState(g_xa2_source, &state,
                                 XAUDIO2_VOICE_NOSAMPLESPLAYED);
    if (state.BuffersQueued == 0 && g_xa2_frames_written > 0) {
        if (!g_xa2_dry) {
            ULONGLONG now = GetTickCount64();
            g_xa2_dry = 1;
            g_xa2_underruns++;
            if (now - g_xa2_underrun_logged >= 1000) {
                g_xa2_underrun_logged = now;
                fprintf(stderr, "[XA2] underrun x%u\n", g_xa2_underruns);
            }
        }
    } else {
        g_xa2_dry = 0;
    }
    return (int)state.BuffersQueued * XA2_BUF_SAMPLES + g_xa2_fill;
}

/* Mark the coming dry spell as already seen; the first call that finds
 * buffers queued again clears it, so later dry spells count as before. */
void xa2_expect_drain(void)
{
    if (g_xa2_alt) {
        g_xa2_alt->expect_drain();
        return;
    }
    g_xa2_dry = 1;
}

unsigned xa2_underruns(void)
{
    if (g_xa2_alt) return g_xa2_alt->underruns();
    return g_xa2_underruns;
}

uint64_t xa2_samples_played(void)
{
    XAUDIO2_VOICE_STATE state;

    if (g_xa2_alt) return g_xa2_alt->samples_played();
    if (!g_xa2_initialized || !g_xa2_source) return 0;
    IXAudio2SourceVoice_GetState(g_xa2_source, &state, 0);
    return state.SamplesPlayed;
}

#else /* !_WIN32: apu_sdl2.c implements the same contract over SDL2 */

/* ISO C wants at least one declaration in a translation unit. */
typedef int apu_xaudio2_posix_unused;

#endif /* _WIN32 */
