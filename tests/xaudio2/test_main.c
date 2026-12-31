/* Windows only: the XAudio2 backend is COM and Windows-only; POSIX hosts use the SDL2
 * backend in apu_sdl.c.
 */
#if defined(_WIN32)
/* Windows SDK only; no audio device required.
 * cmake -S tests/xaudio2 -B build/xaudio2-test
 * cmake --build build/xaudio2-test --config Debug
 * ctest --test-dir build/xaudio2-test -C Debug --output-on-failure
 */
#define COBJMACROS
#include <windows.h>
#include <xaudio2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static HRESULT com_result, create_result, master_result, source_result;
static HRESULT start_result, submit_result;
static int com_refs, releases, master_destroys, source_destroys, failures;
static IXAudio2 engine;
static IXAudio2MasteringVoice master;
static IXAudio2SourceVoice source;
static IXAudio2MasteringVoiceVtbl master_vtable;
static IXAudio2SourceVoiceVtbl source_vtable;
static const BYTE *queued[8];
static BYTE snapshots[8][4096 * 4];
static UINT32 queued_bytes[8], queue_count;
static UINT32 max_queue = 3;   /* the buffer count the backend was given */
/* What XAudio2 was given, in order. */
static short taken[16384][2];
static int taken_n;
static int drains;             /* the device plays: a look at the queue finds a buffer less */

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #test); failures++; \
} } while (0)

static HRESULT fake_com_init(void)
{
    if (SUCCEEDED(com_result)) com_refs++;
    return com_result;
}

static HRESULT fake_create(IXAudio2 **out)
{
    if (SUCCEEDED(create_result)) *out = &engine;
    return create_result;
}

static HRESULT fake_master(IXAudio2MasteringVoice **out)
{
    if (SUCCEEDED(master_result)) *out = &master;
    return master_result;
}

static HRESULT fake_source(IXAudio2SourceVoice **out)
{
    if (SUCCEEDED(source_result)) *out = &source;
    return source_result;
}

static void STDMETHODCALLTYPE destroy_master(IXAudio2MasteringVoice *voice)
{
    CHECK(voice == &master);
    master_destroys++;
}

static void STDMETHODCALLTYPE destroy_source(IXAudio2SourceVoice *voice)
{
    CHECK(voice == &source);
    source_destroys++;
    queue_count = 0;
}

static void check_queued(void)
{
    for (UINT32 i = 0; i < queue_count; i++)
        CHECK(memcmp(queued[i], snapshots[i], queued_bytes[i]) == 0);
}

static void fake_state(XAUDIO2_VOICE_STATE *state)
{
    memset(state, 0, sizeof(*state));
    state->BuffersQueued = queue_count;
    if (drains && queue_count) {            /* the oldest one is played by the next look */
        queue_count--;
        memmove((void *)queued, queued + 1, sizeof queued - sizeof queued[0]);
        memmove(queued_bytes, queued_bytes + 1, sizeof queued_bytes - sizeof queued_bytes[0]);
        memmove(snapshots, snapshots + 1, sizeof snapshots - sizeof snapshots[0]);
    }
}

static HRESULT fake_submit(const XAUDIO2_BUFFER *buffer)
{
    check_queued();
    if (FAILED(submit_result)) return submit_result;
    CHECK(queue_count < max_queue);
    if (queue_count >= max_queue) return E_FAIL;
    queued[queue_count] = buffer->pAudioData;
    queued_bytes[queue_count] = buffer->AudioBytes;
    memcpy(snapshots[queue_count], buffer->pAudioData, buffer->AudioBytes);
    if (taken_n + (int)buffer->AudioBytes / 4 <= 16384) {
        memcpy(taken[taken_n], buffer->pAudioData, buffer->AudioBytes);
        taken_n += (int)buffer->AudioBytes / 4;
    }
    queue_count++;
    return S_OK;
}

/* Replace only external APIs; compile the real backend, including its ring. */
#define CoInitializeEx(...) fake_com_init()
#define CoUninitialize() ((void)--com_refs)
#define XAudio2Create(out, ...) fake_create(out)

/* Whether this system has XAudio2 (the backend's library look-up). */
static int have_library = 1;
static HMODULE xa2_library(void) { return have_library ? (HMODULE)&have_library : NULL; }
#undef IXAudio2_CreateMasteringVoice
#define IXAudio2_CreateMasteringVoice(engine, out, ...) fake_master(out)
#undef IXAudio2_CreateSourceVoice
#define IXAudio2_CreateSourceVoice(engine, out, ...) fake_source(out)
#undef IXAudio2_Release
#define IXAudio2_Release(...) ((void)++releases)
#undef IXAudio2SourceVoice_Start
#define IXAudio2SourceVoice_Start(...) start_result
#undef IXAudio2SourceVoice_Stop
#define IXAudio2SourceVoice_Stop(...) ((void)0)
#undef IXAudio2SourceVoice_FlushSourceBuffers
#define IXAudio2SourceVoice_FlushSourceBuffers(...) ((void)0)
#undef IXAudio2SourceVoice_GetState
#define IXAudio2SourceVoice_GetState(source, state, ...) fake_state(state)
#undef IXAudio2SourceVoice_SubmitSourceBuffer
#define IXAudio2SourceVoice_SubmitSourceBuffer(source, buffer, ...) fake_submit(buffer)
#include "../../src/apu/apu_xaudio2.c"
#include "../../src/platform/recomp_settings.c"

/* waveOut's place behind the same contract: 4 buffers of 256, played one at a
 * time when `drains` is set. */
static int wo_open, wo_opens, wo_closes, wo_fails, wo_held, wo_calls;
static int16_t wo_first[256][2], wo_final[2];
static int  wo_init_(void)     { if (wo_fails) return 0; wo_opens++; wo_held = wo_calls = 0; return wo_open = 1; }
static void wo_shutdown_(void) { wo_open = 0; wo_closes++; }
static int  wo_active_(void)   { return wo_open; }
static int  wo_submit_(const int16_t *s, int n)
{
    CHECK(wo_open && wo_held + n <= 5 * 256);
    if (!wo_calls++ && n == 256) memcpy(wo_first, s, sizeof wo_first);
    memcpy(wo_final, s + 2 * (n - 1), sizeof wo_final);
    wo_held += n;
    return 1;
}
static int  wo_size_(void)     { return 256; }
static int  wo_count_(void)    { return 4; }
static int  wo_queued_(void)   { int q = wo_held; if (drains && wo_held >= 256) wo_held -= 256; return q; }
static void wo_drain_(void)    {}
static unsigned wo_dry_(void)  { return 0; }
static uint64_t wo_played_(void) { return 0; }
const Xa2Backend g_waveout_backend = { wo_init_, wo_shutdown_, wo_active_, wo_submit_, wo_size_,
                                       wo_count_, wo_queued_, wo_drain_, wo_dry_, wo_played_ };

/* xa2_init reads the buffer variables on each call. */
static void put_env(const char *assignment)
{
    _putenv(assignment);
}

static void reset(void)
{
    /* Fake resources are static, so even a broken cleanup can be reset. */
    g_xa2 = NULL;
    g_xa2_master = NULL;
    g_xa2_source = NULL;
    g_xa2_initialized = 0;
    g_xa2_fill = 0;
    g_xa2_underruns = 0;
    g_xa2_dry = 0;
    com_refs = releases = master_destroys = source_destroys = 0;
    queue_count = 0;
    com_result = create_result = master_result = source_result = S_OK;
    start_result = submit_result = S_OK;
}

static void check_init_failures(HRESULT com_hr)
{
    HRESULT *stages[] = { &create_result, &master_result, &source_result, &start_result };
    for (int stage = 0; stage < 4; stage++) {
        reset();
        com_result = com_hr;
        *stages[stage] = E_FAIL;
        CHECK(xa2_init() == 0);
        CHECK(!xa2_is_active());
        CHECK(com_refs == 0);
        CHECK(releases == (stage >= 1));
        CHECK(master_destroys == (stage >= 2));
        CHECK(source_destroys == (stage >= 3));
        CHECK(!g_xa2 && !g_xa2_master && !g_xa2_source);
        xa2_shutdown();
        CHECK(releases == (stage >= 1));
    }
}

static void change_output(const char *assignment)
{
    put_env(assignment);
    recomp_settings_changed();
}

/* RECOMP_AUDIO_BACKEND set again while the title plays. */
static void check_follow(void)
{
    int16_t tone[256][2];
    int i, big = 0;

    for (i = 0; i < 256; i++) tone[i][0] = 8000, tone[i][1] = -8000;
    put_env("RECOMP_AUDIO_BACKEND=auto");
    put_env("RECOMP_AUDIO_BUF_SAMPLES=512");
    put_env("RECOMP_AUDIO_BUF_COUNT=6");
    reset();
    max_queue = 6;
    recomp_settings_changed();
    CHECK(xa2_init() == 1);
    CHECK(xa2_follow_settings() == 0);              /* the start's value */
    taken_n = 0;
    for (i = 0; i < 9; i++) CHECK(xa2_submit_samples(&tone[0][0], 256) == 1);
    recomp_settings_changed();                      /* some other setting */
    CHECK(xa2_follow_settings() == 0 && !wo_opens && xa2_queued_samples() == 9 * 256);

    /* To waveOut: faded out to the last buffer, closed, the other one open. */
    drains = 1;
    change_output("RECOMP_AUDIO_BACKEND=waveout");
    CHECK(xa2_follow_settings() == 1);
    CHECK(source_destroys == 1 && master_destroys == 1 && releases == 1 && queue_count == 0);
    CHECK(wo_opens == 1 && xa2_is_active() && xa2_get_buffer_size() == 256 && xa2_get_buffer_count() == 4);
    CHECK(taken_n == 6 * 512);                      /* 9 periods, the fade, silence to a whole buffer, one more */
    for (i = 1; i < taken_n; i++) {
        if (abs(taken[i][0] - taken[i - 1][0]) > 40 || abs(taken[i][1] - taken[i - 1][1]) > 40) big++;
    }
    CHECK(big == 0 && taken[9 * 256 - 1][0] == 8000 && taken[10 * 256 - 1][0] == 0 && taken[taken_n - 1][0] == 0);
    CHECK(xa2_follow_settings() == 0);
    CHECK(xa2_submit_samples(&tone[0][0], 256) == 1 && xa2_submit_samples(&tone[0][0], 256) == 1);
    CHECK(wo_first[0][0] == 0 && wo_first[255][0] > 7900 && wo_first[128][1] == -4000 && wo_final[0] == 8000);

    /* Back, while XAudio2 does not open: waveOut stays. */
    create_result = E_FAIL;
    change_output("RECOMP_AUDIO_BACKEND=auto");
    CHECK(xa2_follow_settings() == 1);
    CHECK(wo_final[0] == 0 && wo_closes == 1 && wo_opens == 2 && xa2_get_buffer_count() == 4 && xa2_is_active());
    CHECK(xa2_follow_settings() == 0);              /* one try a change */

    /* Neither opens: no output, and the next change tries again. */
    wo_fails = 1;
    recomp_settings_changed();
    CHECK(xa2_follow_settings() == 1 && !xa2_is_active());
    CHECK(xa2_submit_samples(&tone[0][0], 256) == 0 && xa2_queued_samples() == 0);
    create_result = S_OK;
    CHECK(xa2_follow_settings() == 0);
    recomp_settings_changed();
    CHECK(xa2_follow_settings() == 1 && xa2_is_active() && xa2_get_buffer_size() == 512);
    wo_fails = 0;

    /* A device that takes nothing any more holds a change up only so long. */
    drains = 0;
    for (i = 0; i < 12; i++) xa2_submit_samples(&tone[0][0], 256);
    {
        ULONGLONG t = GetTickCount64();
        change_output("RECOMP_AUDIO_BACKEND=waveout");
        max_queue = 100;                            /* what cannot be placed is dropped, not a fault here */
        CHECK(xa2_follow_settings() == 1 && GetTickCount64() - t < 1500);
        max_queue = 6;
    }
    /* A system without XAudio2 has waveOut whatever is chosen. */
    have_library = 0;
    change_output("RECOMP_AUDIO_BACKEND=auto");
    CHECK(xa2_follow_settings() == 0 && wo_open);
    have_library = 1;
    xa2_shutdown();
    g_xa2_alt = NULL;
    put_env("RECOMP_AUDIO_BACKEND=");
    max_queue = 8;
}

int main(void)
{
    master_vtable.DestroyVoice = destroy_master;
    source_vtable.DestroyVoice = destroy_source;
    master.lpVtbl = &master_vtable;
    source.lpVtbl = &source_vtable;
    /* The ring cases below were written for 3 x 1024; pin them there. The
     * defaults and the override are checked at the end. */
    put_env("RECOMP_AUDIO_BUF_SAMPLES=1024");
    put_env("RECOMP_AUDIO_BUF_COUNT=3");
    check_init_failures(S_OK);
    check_init_failures(S_FALSE);
    check_init_failures(RPC_E_CHANGED_MODE);
    reset();
    com_result = E_FAIL;
    CHECK(xa2_init() == 0 && !xa2_is_active() && com_refs == 0);

    reset();
    CHECK(xa2_init() == 1 && xa2_is_active());
    CHECK(xa2_init() == 1 && com_refs == 1);
    int16_t samples[1024][2];
    memset(samples, 1, sizeof(samples));
    CHECK(xa2_submit_samples(&samples[0][0], 1024) == 1);
    submit_result = E_FAIL;
    for (int i = 0; i < 3; i++) {
        memset(samples, 2 + i, sizeof(samples));
        CHECK(xa2_submit_samples(&samples[0][0], 1024) == 0);
        CHECK(g_xa2_next_buf == 1 && g_xa2_frames_written == 1);
        check_queued();
    }
    submit_result = S_OK;
    CHECK(xa2_submit_samples(&samples[0][0], 1024) == 1);
    CHECK(xa2_submit_samples(&samples[0][0], 1024) == 1);
    CHECK(xa2_submit_samples(&samples[0][0], 1024) == 0);
    CHECK(g_xa2_frames_written == 3);
    check_queued();
    /* Complete the oldest buffer, then wrap the ring into that free slot. */
    for (UINT32 i = 0; i < 2; i++) {
        queued[i] = queued[i + 1];
        queued_bytes[i] = queued_bytes[i + 1];
        memcpy(snapshots[i], snapshots[i + 1], queued_bytes[i]);
    }
    queue_count--;
    memset(samples, 9, sizeof(samples));
    CHECK(xa2_submit_samples(&samples[0][0], 1024) == 1);
    check_queued();
    xa2_shutdown();
    CHECK(!xa2_is_active() && releases == 1);
    CHECK(master_destroys == 1 && source_destroys == 1);
    xa2_shutdown();
    CHECK(releases == 1 && master_destroys == 1 && source_destroys == 1);

    /* The monitor hands over one 256-sample EP period at a time. Periods
     * accumulate in the device buffer: nothing is queued until it is full,
     * and then it holds the periods in order. */
    reset();
    CHECK(xa2_init() == 1);
    {
        int16_t period[256][2];
        for (int p = 0; p < 4; p++) {
            memset(period, 0x10 + p, sizeof(period));
            CHECK(xa2_submit_samples(&period[0][0], 256) == 1);
            CHECK(queue_count == (p == 3 ? 1u : 0u));
        }
        CHECK(queued_bytes[0] == 1024 * 4);
        for (int p = 0; p < 4; p++)
            CHECK(snapshots[0][p * 1024] == 0x10 + p
                  && snapshots[0][p * 1024 + 1023] == 0x10 + p);
        CHECK(g_xa2_next_buf == 1 && g_xa2_fill == 0);
    }
    xa2_shutdown();

    /* Buffer size and count: defaults 512 x 6, overrides reach the
     * submitted buffers and the queue limit, out-of-range values clamp. */
    {
        struct { const char *samples, *count; UINT32 want_s, want_n; } c[] = {
            { "RECOMP_AUDIO_BUF_SAMPLES=",     "RECOMP_AUDIO_BUF_COUNT=",   512, 6 },
            { "RECOMP_AUDIO_BUF_SAMPLES=256",  "RECOMP_AUDIO_BUF_COUNT=6",  256, 6 },
            { "RECOMP_AUDIO_BUF_SAMPLES=9999", "RECOMP_AUDIO_BUF_COUNT=1", 4096, 2 },
            { "RECOMP_AUDIO_BUF_SAMPLES=16",   "RECOMP_AUDIO_BUF_COUNT=99", 128, 8 },
        };
        static int16_t period[256][2];
        for (int k = 0; k < 4; k++) {
            put_env(c[k].samples);
            put_env(c[k].count);
            reset();
            max_queue = c[k].want_n;
            CHECK(xa2_init() == 1);
            CHECK(xa2_get_buffer_size() == (int)c[k].want_s);
            /* Fill every buffer and one more: exactly want_n get queued,
             * each want_s samples long. */
            for (UINT32 i = 0; i < (c[k].want_n + 1) * c[k].want_s / 128; i++)
                xa2_submit_samples(&period[0][0], 128);
            CHECK(queue_count == c[k].want_n);
            CHECK(queued_bytes[0] == c[k].want_s * 4);
            xa2_shutdown();
        }
        max_queue = 8;
    }

    /* Pacing contract (apu_core.c mcpx_apu_pace_step): submitting one
     * period only while xa2_queued_samples() < high (count * size) never
     * finds the voice full, so no staged buffer is ever dropped. The fake
     * voice completes its oldest buffer every third period. Then a voice
     * that runs dry after audio started is one underrun per dry spell. */
    {
        static int16_t period[256][2];
        int high, refused = 0;
        put_env("RECOMP_AUDIO_BUF_SAMPLES=");
        put_env("RECOMP_AUDIO_BUF_COUNT=");
        reset();
        max_queue = 6;
        CHECK(xa2_init() == 1);
        {
            int low;
            xa2_pacing_marks(xa2_get_buffer_size(), xa2_get_buffer_count(),
                             256, &low, &high);
            CHECK(high == 3072 && low == 1536);
        }
        for (int step = 0; step < 300; step++) {
            /* The voice starts playing once the queue has filled (a
             * pre-roll); before that, a fake that drains faster than the
             * first periods arrive runs dry by construction. */
            if (step >= 8 && step % 3 == 2 && queue_count > 0) { /* one played */
                for (UINT32 i = 0; i + 1 < queue_count; i++) {
                    queued[i] = queued[i + 1];
                    queued_bytes[i] = queued_bytes[i + 1];
                    memcpy(snapshots[i], snapshots[i + 1], queued_bytes[i]);
                }
                queue_count--;
            }
            if (xa2_queued_samples() < high
                    && !xa2_submit_samples(&period[0][0], 256))
                refused++;
        }
        CHECK(refused == 0);
        CHECK(xa2_underruns() == 0);
        check_queued();                     /* no queued buffer overwritten */
        queue_count = 0;                                     /* ran dry */
        xa2_queued_samples();
        xa2_queued_samples();
        CHECK(xa2_underruns() == 1);
        {
            int staged = xa2_queued_samples();    /* the partly filled buffer */
            xa2_submit_samples(&period[0][0], 256);
            xa2_submit_samples(&period[0][0], 256);          /* refilled */
            CHECK(xa2_queued_samples() == staged + 512);
        }
        queue_count = 0;
        xa2_queued_samples();
        CHECK(xa2_underruns() == 2);
        /* A pause drains the queue on purpose: not an underrun. Audio
         * after the pause runs dry as before. */
        xa2_submit_samples(&period[0][0], 256);
        xa2_submit_samples(&period[0][0], 256);
        xa2_queued_samples();
        xa2_expect_drain();
        queue_count = 0;
        xa2_queued_samples();
        CHECK(xa2_underruns() == 2);
        xa2_submit_samples(&period[0][0], 256);
        xa2_submit_samples(&period[0][0], 256);
        CHECK(xa2_queued_samples() > 0);
        queue_count = 0;
        xa2_queued_samples();
        CHECK(xa2_underruns() == 3);
        xa2_shutdown();
        max_queue = 8;
    }

    /* Buffers that are not multiples of the 256-sample period: the marks
     * are exact in samples, and pacing a voice that plays at the device
     * rate (in 32-sample steps, starting once the pacer first waits) never
     * drops or overwrites a buffer. 320 x 3 keeps the voice fed; 128 x 2
     * holds one period, so it refills only when empty (underruns, but no
     * loss). */
    {
        struct { const char *s, *n; int b, cnt, low, high, fed; } c[] = {
            { "RECOMP_AUDIO_BUF_SAMPLES=320", "RECOMP_AUDIO_BUF_COUNT=3", 320, 3, 480, 960, 1 },
            { "RECOMP_AUDIO_BUF_SAMPLES=128", "RECOMP_AUDIO_BUF_COUNT=2", 128, 2,  64, 128, 0 },
        };
        static int16_t period[256][2];
        for (int k = 0; k < 2; k++) {
            int low, high, refused = 0, started = 0, credit = 0, submits = 0;
            put_env(c[k].s);
            put_env(c[k].n);
            reset();
            max_queue = (UINT32)c[k].cnt;
            CHECK(xa2_init() == 1);
            xa2_pacing_marks(xa2_get_buffer_size(), xa2_get_buffer_count(),
                             256, &low, &high);
            if (low != c[k].low || high != c[k].high) {
                printf("FAIL: %d x %d marks %d..%d, want %d..%d\n",
                       c[k].cnt, c[k].b, low, high, c[k].low, c[k].high);
                failures++;
            }
            for (int step = 0; step < 20000; step++) {
                if (started) {
                    credit += 32;
                    while (credit >= c[k].b && queue_count > 0) {
                        for (UINT32 i = 0; i + 1 < queue_count; i++) {
                            queued[i] = queued[i + 1];
                            queued_bytes[i] = queued_bytes[i + 1];
                            memcpy(snapshots[i], snapshots[i + 1], queued_bytes[i]);
                        }
                        queue_count--;
                        credit -= c[k].b;
                    }
                    if (queue_count == 0) credit = 0;
                }
                if (xa2_queued_samples() < high) {
                    if (!xa2_submit_samples(&period[0][0], 256)) refused++;
                    submits++;
                } else {
                    started = 1;
                }
            }
            printf("pacing %d x %d: marks %d..%d samples, %d periods, "
                   "%d refused, %u underruns\n", c[k].cnt, c[k].b, low, high,
                   submits, refused, xa2_underruns());
            CHECK(refused == 0);
            check_queued();
            CHECK(submits > 20000 * 32 / 256 - 8);   /* kept the device rate */
            if (c[k].fed) CHECK(xa2_underruns() == 0);
            xa2_shutdown();
        }
        max_queue = 8;
    }

    check_follow();

    /* The init line names the sizes (last, since stderr is redirected). */
    {
        char line[512] = "";
        FILE *f;
        put_env("RECOMP_AUDIO_BUF_SAMPLES=256");
        put_env("RECOMP_AUDIO_BUF_COUNT=5");
        reset();
        max_queue = 5;
        fflush(stderr);
        if (freopen("xa2_init_line.txt", "w", stderr)) {
            xa2_init();
            fflush(stderr);
            xa2_shutdown();
            fclose(stderr);
            f = fopen("xa2_init_line.txt", "r");
            if (f) { if (!fgets(line, sizeof line, f)) line[0] = 0; fclose(f); }
            if (!strstr(line, "5 x 256-sample buffers")) {
                printf("FAIL: init line does not name 5 x 256: %s\n", line);
                failures++;
            }
        }
    }

    printf("XAudio2 regression: %d failures\n", failures);
    return failures ? 1 : 0;
}

#else
#include <stdio.h>
int main(void) { printf("xaudio2: Windows-only, skipped\n"); return 77; }
#endif
