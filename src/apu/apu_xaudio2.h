/**
 * XAudio2 Audio Output Backend
 */
#ifndef APU_XAUDIO2_H
#define APU_XAUDIO2_H

#include <stdint.h>

/* The device backend behind these functions: XAudio2 on Windows
 * (apu_xaudio2.c), SDL2 on POSIX hosts (apu_sdl2.c). Same contract. */
#if defined(_WIN32)
#define XA2_BACKEND_NAME "XAudio2"
#else
#define XA2_BACKEND_NAME "SDL2"
#endif

/* Initialize the device backend. Returns 1 on success, 0 on failure. */
int xa2_init(void);

/* Shut down XAudio2 and release all resources. */
void xa2_shutdown(void);

/* Returns 1 if XAudio2 is active. */
int xa2_is_active(void);

/* Submit interleaved stereo 16-bit samples. Returns 1 if accepted. */
int xa2_submit_samples(const int16_t *samples, int num_samples);

/* Get the preferred buffer size in samples. */
int xa2_get_buffer_size(void);

/* Number of device buffers the voice may hold. */
int xa2_get_buffer_count(void);

/* Samples handed over and not yet played (queued buffers plus the partly
 * filled one). Also counts underruns: see xa2_underruns. */
int xa2_queued_samples(void);

/* The queue is about to drain on purpose (the frame thread is pausing):
 * the dry spell that follows is not an underrun. */
void xa2_expect_drain(void);

/* RECOMP_AUDIO_BACKEND set again while the title plays (the settings menu):
 * the output fades out, plays to its end, is closed, and the other one opens
 * and fades in. An output that does not open leaves the one that was there.
 * Only on the thread that submits, between two periods and with no lock held
 * that the title may want: a change takes a tenth to half a second, no change
 * one compare. Returns 1 after a change: the buffers have other sizes (read
 * the pacing marks again) and xa2_samples_played starts at 0. The OpenAL
 * output of RECOMP_APU_HWMIX=fx stays as it is. */
int xa2_follow_settings(void);

/* Pacing marks in samples for count buffers of buf_samples, fed one period
 * (period samples) at a time. A period is submitted only while queued <
 * high, so high is capped where that period could fill a buffer the voice
 * has no slot for: queued + period must stay below (count + 1) buffers
 * (count on the voice, one staging). Exact in samples, so buffer sizes that
 * are not multiples of the period work too. low is half of high. */
static inline void xa2_pacing_marks(int buf_samples, int count, int period,
                                    int *low, int *high)
{
    int h = buf_samples * count;
    int cap = buf_samples * (count + 1) - period;
    if (h > cap) h = cap;
    if (h < 1) h = 1;
    *high = h;
    *low = h / 2;
}

/* Times the voice ran dry after audio started ([XA2] underrun x%u). */
unsigned xa2_underruns(void);

/* Samples the device has consumed since init: XAudio2's SamplesPlayed, or
 * on SDL2 everything queued minus what is still queued. Read against the
 * wall clock this is the host-side starvation measure: while the device
 * plays, it advances 48000 a second; whatever it falls behind is silence
 * the device inserted (an underrun the WAV tap, which records submissions,
 * cannot see). */
uint64_t xa2_samples_played(void);

/* Another output behind the same contract, on Windows: while one is set
 * (before xa2_init), every xa2_* function above hands over to it. The
 * OpenAL output of RECOMP_APU_HWMIX=fx (apu_openal.c) is one. NULL: XAudio2. */
typedef struct Xa2Backend {
    int      (*init)(void);
    void     (*shutdown)(void);
    int      (*is_active)(void);
    int      (*submit)(const int16_t *samples, int num_samples);
    int      (*buffer_size)(void);
    int      (*buffer_count)(void);
    int      (*queued)(void);
    void     (*expect_drain)(void);
    unsigned (*underruns)(void);
    uint64_t (*samples_played)(void);
} Xa2Backend;

#if defined(_WIN32)
void xa2_set_backend(const Xa2Backend *b);

/* waveOut (apu_waveout.c): what xa2_init turns to where XAudio2 is missing. */
extern const Xa2Backend g_waveout_backend;
#endif

#endif /* APU_XAUDIO2_H */
