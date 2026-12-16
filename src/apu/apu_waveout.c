/*
 * apu_waveout.c -- waveOut behind the xa2_* contract (apu_xaudio2.h), for
 * Windows systems without XAudio2 2.8 (Windows XP and 7).
 *
 * apu_xaudio2.c selects it when no XAudio2 DLL can be loaded, or with
 * RECOMP_AUDIO_BACKEND=waveout. Everything that plays through xa2_* (the
 * APU's monitor, a title's own software mixer) then has a device whose queue
 * it can pace on.
 *
 * Buffers are handed over whole. One header more than the device may hold is
 * kept, so the one being filled is never one that is still playing.
 */
#if defined(_WIN32)

#include "apu_xaudio2.h"

#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma comment(lib, "winmm.lib")

#define WO_RATE        48000
#define WO_CHANNELS    2
#define WO_BUFS_MAX    16
#define WO_SAMPLES_MAX 4096

static struct {
    HWAVEOUT hwo;
    WAVEHDR  hdr[WO_BUFS_MAX + 1];
    int16_t  pcm[WO_BUFS_MAX + 1][WO_SAMPLES_MAX][WO_CHANNELS];
    int      samples;       /* per buffer */
    int      count;         /* buffers the device may hold */
    int      next;          /* header being filled */
    int      fill;          /* samples in it */
    int      active;
    int      dry;
    unsigned underruns;
    DWORD    underrun_logged;
    uint64_t written;       /* samples handed to the device */
} s_wo;

static int wo_env_int(const char *name, int def, int lo, int hi)
{
    const char *e = getenv(name);
    int v = e && *e ? atoi(e) : def;

    return v < lo ? lo : v > hi ? hi : v;
}

static int wo_buffers_queued(void)
{
    int i, n = 0;

    for (i = 0; i <= s_wo.count; i++)
        n += (s_wo.hdr[i].dwFlags & WHDR_INQUEUE) != 0;
    return n;
}

static void wo_shutdown(void)
{
    int i;

    if (!s_wo.active)
        return;
    s_wo.active = 0;
    waveOutReset(s_wo.hwo);
    for (i = 0; i <= s_wo.count; i++)
        waveOutUnprepareHeader(s_wo.hwo, &s_wo.hdr[i], sizeof s_wo.hdr[i]);
    waveOutClose(s_wo.hwo);
}

static int wo_init(void)
{
    WAVEFORMATEX f = { 0 };
    MMRESULT r;
    int i;

    if (s_wo.active)
        return 1;
    memset(&s_wo, 0, sizeof s_wo);
    /* 8 x 512 samples (85 ms): the system's own mixer may take buffers in
     * steps of 10 ms and more, so a little deeper than XAudio2's queue. */
    s_wo.samples = wo_env_int("RECOMP_AUDIO_BUF_SAMPLES", 512, 128, WO_SAMPLES_MAX);
    s_wo.count   = wo_env_int("RECOMP_AUDIO_BUF_COUNT", 8, 2, WO_BUFS_MAX);

    f.wFormatTag      = WAVE_FORMAT_PCM;
    f.nChannels       = WO_CHANNELS;
    f.nSamplesPerSec  = WO_RATE;
    f.wBitsPerSample  = 16;
    f.nBlockAlign     = WO_CHANNELS * sizeof(int16_t);
    f.nAvgBytesPerSec = WO_RATE * f.nBlockAlign;
    r = waveOutOpen(&s_wo.hwo, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL);
    if (r != MMSYSERR_NOERROR) {
        fprintf(stderr, "[WAVEOUT] waveOutOpen failed (error %u)\n", r);
        return 0;
    }
    s_wo.active = 1;
    for (i = 0; i <= s_wo.count; i++) {
        s_wo.hdr[i].lpData = (LPSTR)s_wo.pcm[i];
        s_wo.hdr[i].dwBufferLength = (DWORD)s_wo.samples * f.nBlockAlign;
        r = waveOutPrepareHeader(s_wo.hwo, &s_wo.hdr[i], sizeof s_wo.hdr[i]);
        if (r != MMSYSERR_NOERROR) {
            fprintf(stderr, "[WAVEOUT] waveOutPrepareHeader failed (error %u)\n", r);
            wo_shutdown();
            return 0;
        }
    }
    fprintf(stderr, "[WAVEOUT] output open (%d Hz stereo 16-bit, %d x %d-sample buffers,"
                    " %.1f ms queued max)\n", WO_RATE, s_wo.count, s_wo.samples,
            1000.0 * s_wo.count * s_wo.samples / WO_RATE);
    return 1;
}

static int wo_is_active(void)
{
    return s_wo.active;
}

/* As xa2_submit_samples: 0 when a full buffer found no free place and was
 * dropped, which pacing by queue depth prevents. */
static int wo_submit(const int16_t *samples, int num_samples)
{
    int ok = 1;

    if (!s_wo.active)
        return 0;
    while (num_samples > 0) {
        WAVEHDR *h = &s_wo.hdr[s_wo.next];
        int n = s_wo.samples - s_wo.fill;

        if (n > num_samples)
            n = num_samples;
        memcpy(s_wo.pcm[s_wo.next][s_wo.fill], samples,
               (size_t)n * WO_CHANNELS * sizeof(int16_t));
        s_wo.fill += n;
        samples += n * WO_CHANNELS;
        num_samples -= n;
        if (s_wo.fill < s_wo.samples)
            break;
        s_wo.fill = 0;
        if (wo_buffers_queued() >= s_wo.count ||
            waveOutWrite(s_wo.hwo, h, sizeof *h) != MMSYSERR_NOERROR) {
            ok = 0;
            continue;
        }
        s_wo.written += (uint64_t)s_wo.samples;
        s_wo.next = (s_wo.next + 1) % (s_wo.count + 1);
    }
    return ok;
}

static int wo_buffer_size(void)
{
    return s_wo.samples;
}

static int wo_buffer_count(void)
{
    return s_wo.count;
}

static int wo_queued(void)
{
    int n;

    if (!s_wo.active)
        return 0;
    n = wo_buffers_queued();
    if (n == 0 && s_wo.written) {
        if (!s_wo.dry) {
            DWORD now = GetTickCount();

            s_wo.dry = 1;
            s_wo.underruns++;
            if (now - s_wo.underrun_logged >= 1000) {
                s_wo.underrun_logged = now;
                fprintf(stderr, "[WAVEOUT] underrun x%u\n", s_wo.underruns);
            }
        }
    } else {
        s_wo.dry = 0;
    }
    return n * s_wo.samples + s_wo.fill;
}

static void wo_expect_drain(void)
{
    s_wo.dry = 1;
}

static unsigned wo_underruns(void)
{
    return s_wo.underruns;
}

/* Counted in whole buffers: waveOutGetPosition wraps, at a point that
 * depends on the driver. */
static uint64_t wo_samples_played(void)
{
    if (!s_wo.active)
        return 0;
    return s_wo.written - (uint64_t)wo_buffers_queued() * (uint64_t)s_wo.samples;
}

const Xa2Backend g_waveout_backend = {
    wo_init, wo_shutdown, wo_is_active, wo_submit, wo_buffer_size,
    wo_buffer_count, wo_queued, wo_expect_drain, wo_underruns, wo_samples_played
};

#else

/* ISO C wants at least one declaration in a translation unit. */
typedef int apu_waveout_posix_unused;

#endif /* _WIN32 */
