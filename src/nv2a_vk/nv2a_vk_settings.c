/* Settings kept in a file (nv2a_vk_settings.h). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "../video/host_window.h"
#include "nv2a_vk.h"
#include "nv2a_vk_present.h"
#include "nv2a_vk_settings.h"
#include "nv2a_capture.h"
#include "nv2a_backend_services.h"
#include "platform/xr_settings.h"
#if defined(_WIN32) && defined(XBOXRECOMP_IMGUI)
#include "nv2a_vk_panel.h"
#endif

static int s_wide = 1;                  /* the console's setting, at the start: on */
static volatile int s_menu_opened;

static int  scale_is(void)       { return nv2a_vk_scale_is(); }
static void scale_set(int v)     { nv2a_vk_scale(v); }
static int  aspect_is(void)      { return (int)nv2a_vk_aspect_is(); }
static void aspect_set(int v)    { nv2a_vk_aspect((Nv2aVkAspect)v); }
static int  wide_is(void)        { return s_wide; }
static void wide_set(int v)      { s_wide = v; }
static int  full_is(void)        { return xbox_FramebufferWindowFullscreen(-1) != 0; }
static void full_set(int v)      { xbox_FramebufferWindowFullscreen(v); }

static int  menu_opened_is(void)  { return s_menu_opened; }
static void menu_opened_set(int v) { s_menu_opened = v; }

static int log2_of(int n)
{
    int v = 0;

    while (n > 1 << v)
        v++;
    return v;
}

static int aa_is(void)
{
    int n = log2_of(nv2a_vk_samples_is());

    return n && nv2a_vk_shade_samples_is() ? n + 3 : n;
}

static void aa_set(int v)
{
    nv2a_vk_samples(1 << (v > 3 ? v - 3 : v));
    nv2a_vk_shade_samples(v > 3);
}

static int  alpha_test_aa_is(void) { return (int)nv2a_vk_alpha_test_aa_is(); }
static void alpha_test_aa_set(int v) { nv2a_vk_alpha_test_aa((Nv2aVkAlphaTestAa)v); }
static int  filter_is(void)      { return !nv2a_vk_present_filter_is(); }
static void filter_set(int v)    { nv2a_vk_present_filter(!v); }
static int  aniso_is(void)       { return log2_of(nv2a_vk_anisotropy_is()); }
static void aniso_set(int v)     { nv2a_vk_anisotropy(1 << v); }
static int  exact_depth_is(void)  { return nv2a_vk_exact_depth_is(); }
static void exact_depth_set(int v) { nv2a_vk_exact_depth(v); }
static int  sharp_2d_is(void)    { return nv2a_vk_sharp_2d_is(); }
static void sharp_2d_set(int v)  { nv2a_vk_sharp_2d(v); }
static int  overscan_is(void)    { return (int)nv2a_vk_present_overscan_is(); }
static void overscan_set(int v)  { nv2a_vk_present_overscan((unsigned)v); }
static int  interval_is(void)    { return (int)nv2a_pb_flip_interval(); }
static void interval_set(int v)  { nv2a_pb_flip_interval_set((unsigned)v); }

#if defined(_WIN32) && defined(XBOXRECOMP_IMGUI)
static int  panel_is(void)       { return nv2a_vk_panel_mode(); }
static void panel_set(int v)     { nv2a_vk_panel_set(v); }
#else
static int  panel_is(void)       { return 0; }
static void panel_set(int v)     { (void)v; }
#endif

static const char *const kCaptureFrames[] = { "1", "10", "30", "60", "120", "240", "480", NULL };
static const char *const kCaptureEvery[] = { "1", "2", "5", "10", "30", "60", NULL };

/* The value's place in the list; one set otherwise (RECOMP_FRAME_CAPTURE_FRAMES)
 * shows as the largest below it. */
static int listed(const char *const *values, int n)
{
    int i = 0;

    while (values[i + 1] && atoi(values[i + 1]) <= n)
        i++;
    return i;
}

static int  capture_frames_is(void) { return listed(kCaptureFrames, nv2a_capture_frames()); }
static void capture_frames_set(int v)
{
    nv2a_capture_span(atoi(kCaptureFrames[v]), nv2a_capture_every());
}
static int  capture_every_is(void) { return listed(kCaptureEvery, nv2a_capture_every()); }
static void capture_every_set(int v)
{
    nv2a_capture_span(nv2a_capture_frames(), atoi(kCaptureEvery[v]));
}

/* Each setting's words, as settings.ini and its environment variable take them, and the
 * same values as a player reads them (none: the words). */
static const char *const kScale[] = {
    "fit", "1", "2", "3", "4", NULL };
static const char *const kScaleSays[] = {
    "Fit the window", "1x", "2x", "3x", "4x", NULL };
static const char *const kAa[] = {
    "off", "msaa2", "msaa4", "msaa8", "ssaa2", "ssaa4", "ssaa8", NULL };
static const char *const kAaSays[] = {
    "Off", "MSAA 2x", "MSAA 4x", "MSAA 8x", "SSAA 2x", "SSAA 4x", "SSAA 8x", NULL };
static const char *const kAlphaTestAa[] = {
    "pixel", "soft", "sharp", "sample", NULL };
static const char *const kAlphaTestAaSays[] = {
    "Per pixel (as the console)", "Alpha to coverage, soft", "Alpha to coverage, sharp",
    "Per sample", NULL };
static const char *const kAniso[] = {
    "title", "2", "4", "8", "16", NULL };
static const char *const kAnisoSays[] = {
    "Off", "2x", "4x", "8x", "16x", NULL };
static const char *const kAspect[] = {
    "auto", "4:3", "16:9", NULL };
static const char *const kAspectSays[] = {
    "Auto", "4:3", "16:9", NULL };
static const char *const kOff[] = {
    "off", "on", NULL };
static const char *const kOffSays[] = {
    "Off", "On", NULL };
static const char *const kFilter[] = {
    "point", "linear", NULL };
static const char *const kFilterSays[] = {
    "Nearest", "Linear", NULL };
static const char *const kSmooth[] = {
    "off", "fxaa", "smaa", NULL };
static const char *const kSmoothSays[] = {
    "Off", "FXAA", "SMAA", NULL };
static const char *const kVsync[] = {
    "mailbox", "fifo", "adaptive", "immediate", NULL };
static const char *const kVsyncSays[] = {
    "Mailbox", "Fifo", "Adaptive", "Off", NULL };
static const char *const kPanel[] = {
    "off", "line", "graph", "full", NULL };
static const char *const kPanelSays[] = {
    "Off", "Line", "Frame graph", "All graphs", NULL };
static const char *const kCaptureFramesSays[] = {
    "1 frame", "10 frames", "30 frames", "60 frames", "120 frames", "240 frames", "480 frames",
    NULL };
static const char *const kCaptureEverySays[] = {
    "Frame", "2nd frame", "5th frame", "10th frame", "30th frame", "60th frame", NULL };
static const char *const kInterval[] = {
    "0", "1", "2", "3", NULL };
static const char *const kIntervalSays[] = {
    "As the game asks", "60 fps", "30 fps", "20 fps", NULL };
/* Percent at each edge, in tenths. */
static const char *const kOverscan[] = {
    "0", "0.1", "0.2", "0.3", "0.4", "0.5", "0.6", "0.7", "0.8", "0.9", "1", "1.1", "1.2",
    "1.3", "1.4", "1.5", "1.6", "1.7", "1.8", "1.9", "2", "2.1", "2.2", "2.3", "2.4", "2.5",
    "2.6", "2.7", "2.8", "2.9", "3", "3.1", "3.2", "3.3", "3.4", "3.5", "3.6", "3.7", "3.8",
    "3.9", "4", "4.1", "4.2", "4.3", "4.4", "4.5", "4.6", "4.7", "4.8", "4.9", "5", NULL };
static const char *const kOverscanSays[] = {
    "Off", "0.1%", "0.2%", "0.3%", "0.4%", "0.5%", "0.6%", "0.7%", "0.8%", "0.9%", "1%", "1.1%",
    "1.2%", "1.3%", "1.4%", "1.5%", "1.6%", "1.7%", "1.8%", "1.9%", "2%", "2.1%", "2.2%",
    "2.3%", "2.4%", "2.5%", "2.6%", "2.7%", "2.8%", "2.9%", "3%", "3.1%", "3.2%", "3.3%",
    "3.4%", "3.5%", "3.6%", "3.7%", "3.8%", "3.9%", "4%", "4.1%", "4.2%", "4.3%", "4.4%",
    "4.5%", "4.6%", "4.7%", "4.8%", "4.9%", "5%", NULL };
static const char *const kOpened[] = {
    "no", "key", "pad", NULL };

/* Where its environment variable is read: here, when the renderer starts
 * (nv2a_vk_settings_env()), or by the runtime's own code, which runs without the
 * renderer too (the window, the console's video setting, the flip interval, frame
 * capture). Either way only the words above. */
enum { ENV_HERE = 1, ENV_RUNTIME = 2 };

static const struct {
    const char *name, *env;
    int where;                          /* ENV_* */
    const char *const *values, *const *says;
    int  (*is)(void);
    void (*set)(int value);
    int player;                         /* with no file yet, and its Defaults; +1, 0: as built in */
    unsigned hidden;                    /* values not offered to a player (bits) */
    int group;                          /* starts a group of the Basic tab's rows */
    const char *label, *tip;
} k[NV2A_VK_SETTINGS] = {
    { "scale", "RECOMP_NV2A_VK_SCALE", ENV_HERE, kScale, kScaleSays, scale_is, scale_set,
      3 + 1, 1u << 0, 1,                /* 3x; fit the window is not offered */
      "Internal resolution",
      "How many times as wide and high as the game's own its pictures are drawn." },
    { "antialiasing", "RECOMP_NV2A_VK_AA", ENV_HERE, kAa, kAaSays, aa_is, aa_set,
      0, 1u << 3 | 1u << 6, 1,          /* MSAA 8x, SSAA 8x not offered */
      "Antialiasing",
      "Of the game's 3D scenes.\n"
      "MSAA: several samples of each pixel, for smooth edges.\n"
      "SSAA: each of them shaded too, for smooth and sharp textures; much slower." },
    { "alpha_test_aa", "RECOMP_NV2A_VK_ALPHA_TEST_AA", ENV_HERE, kAlphaTestAa, kAlphaTestAaSays,
      alpha_test_aa_is, alpha_test_aa_set, 0, 0, 0,
      "Cut-out edges",
      "Of leaves, fences and wires cut out of a texture, with MSAA or SSAA.\n"
      "Per pixel: the game's test once for a pixel, as on the console.\n"
      "Alpha to coverage, soft: as many samples as alpha says, so as faint as the texture.\n"
      "Alpha to coverage, sharp: an edge a pixel wide, where the game's test has it.\n"
      "Per sample: the game's test for each sample." },
    { "anisotropy", "RECOMP_NV2A_VK_ANISO", ENV_HERE, kAniso, kAnisoSays, aniso_is, aniso_set,
      4 + 1, 0, 1,                      /* 16x */
      "Anisotropic filtering",
      "Keeps textures sharp at a slant. Off: as the game asks for." },
    { "aspect", "RECOMP_NV2A_VK_ASPECT", ENV_HERE, kAspect, kAspectSays, aspect_is, aspect_set,
      0, 0, 0,
      "Aspect ratio",
      "Auto: 16:9 when the game set a widescreen mode, else 4:3." },
    { "widescreen", "RECOMP_VIDEO_WIDESCREEN", ENV_RUNTIME, kOff, kOffSays, wide_is, wide_set,
      0, 0, 0,
      "Widescreen",
      "The console's widescreen setting, for games that offer it. From the next start." },
    { "filter", "RECOMP_PRESENT_FILTER", ENV_HERE, kFilter, kFilterSays, filter_is, filter_set,
      0, 0, 0,
      "Scaling to the window",
      "How a picture that is not the window's size is fitted to it." },
    { "vsync", "RECOMP_PRESENT_VSYNC", ENV_HERE, kVsync, kVsyncSays, nv2a_vk_present_vsync_is,
      nv2a_vk_present_vsync, 0, 0, 0,
      "Vsync",
      "Mailbox: no tearing, and the display never holds the game up.\n"
      "Fifo: no tearing, and each picture has a refresh of its own. The most even.\n"
      "Adaptive: as fifo, but a late picture is shown at once and may tear.\n"
      "Off: at once, and may tear." },
    { "fullscreen", "RECOMP_FULLSCREEN", ENV_RUNTIME, kOff, kOffSays, full_is, full_set, 0, 0, 1,
      "Fullscreen", "F11 or Alt+Enter." },
    { "panel", "RECOMP_NV2A_VK_PANEL", ENV_HERE, kPanel, kPanelSays, panel_is, panel_set, 0, 0, 0,
      "Performance panel", "F10 goes round them." },
    { "capture_frames", "RECOMP_FRAME_CAPTURE_FRAMES", ENV_RUNTIME, kCaptureFrames,
      kCaptureFramesSays, capture_frames_is, capture_frames_set, 0, 0, 0,
      "Capture saves",
      "How many frames F8 saves, from the next flip on, into one file for nv2a-replay." },
    { "capture_every", "RECOMP_FRAME_CAPTURE_EVERY", ENV_RUNTIME, kCaptureEvery,
      kCaptureEverySays, capture_every_is, capture_every_set, 0, 0, 0,
      "One in every",
      "The gap between the frames saved: 10 frames one in every 30 is 9 seconds of a game "
      "at 30 fps. Each one after a gap starts with the state again." },
    { "flip_interval", "RECOMP_FLIP_INTERVAL", ENV_RUNTIME, kInterval, kIntervalSays,
      interval_is, interval_set, 0, 0, 0,
      "Frame rate",
      "Each frame is shown for this many screen refreshes, whatever the game asks the "
      "console for: 60 fps runs a game that asks for 30 at up to 60, 30 fps one that asks "
      "for 60 at up to 30. A game that times itself by counting frames then runs fast or "
      "slow." },
    { "exact_depth", "RECOMP_NV2A_VK_EXACT_DEPTH", ENV_HERE, kOff, kOffSays, exact_depth_is,
      exact_depth_set, 0, 0, 0,
      "Exact depth",
      "Works out depth in double precision, for surfaces so close together that the "
      "graphics card's own precision makes them flicker through each other. Costs GPU time."
      "\nOnly on cards with double precision and fragment shader barycentrics." },
    { "sharp_2d", "RECOMP_NV2A_VK_SHARP_2D", ENV_HERE, kOff, kOffSays, sharp_2d_is, sharp_2d_set,
      0, 0, 0,
      "Sharp 2D",
      "At a scale of 2 or more, text, icons and menus drawn one texel to a game pixel look "
      "as at 1x, only larger: sharp, without the faint lines a smoothed edge takes in from "
      "what lies next to it in the game's picture (another letter, another icon)." },
    { "edge_smoothing", "RECOMP_PRESENT_SMOOTHING", ENV_HERE, kSmooth, kSmoothSays,
      nv2a_vk_present_smooth_is, nv2a_vk_present_smooth, 1 + 1, 0, 0,     /* fxaa */
      "Edge smoothing",
      "Of the finished picture, text and menus too, before it is fitted to the window; with "
      "any antialiasing or none. It only sees the pixels: much cheaper than MSAA, but thin "
      "lines still break up and shimmer.\n"
      "FXAA: the cheapest, and softens textures and text a little.\n"
      "SMAA: finds the shape of each edge, and leaves the rest sharper." },
    { "overscan", "RECOMP_NV2A_VK_OVERSCAN", ENV_HERE, kOverscan, kOverscanSays, overscan_is,
      overscan_set, 0, 0, 0,
      "Overscan crop",
      "Leaves out this much of the picture at each edge, as a TV of the time did, and "
      "enlarges the rest: the same share of the width and of the height, so nothing is "
      "stretched. For black bands a game leaves at the edges." },
    { "menu_opened", NULL, 0, kOpened, NULL, menu_opened_is, menu_opened_set, 0, 0, 0,
      NULL, NULL } };

static SRWLOCK s_lock = SRWLOCK_INIT;
#define SECTION "video"
static int s_saved[NV2A_VK_SETTINGS];   /* the file's value, and one more; 0: none */
static int s_full, s_panel, s_windowed; /* as last seen */
static int s_start[NV2A_VK_SETTINGS];   /* before the first file was read */
static int s_started;

/* As s_saved; 0: what is built in. */
static int player(int which) { return k[which].player; }

static int valid(int which) { return which >= 0 && which < NV2A_VK_SETTINGS; }

const char *nv2a_vk_setting_name(int which) { return valid(which) ? k[which].name : NULL; }
const char *nv2a_vk_setting_label(int which) { return valid(which) ? k[which].label : NULL; }
const char *nv2a_vk_setting_tip(int which) { return valid(which) ? k[which].tip : NULL; }

const char *nv2a_vk_setting_value_label(int which, int value)
{
    const char *word = nv2a_vk_setting_value(which, value);

    return word && k[which].says ? k[which].says[value] : word;
}

int nv2a_vk_setting_offered(int which, int value)
{
    return valid(which) && !(value >= 0 && value < 32 && (k[which].hidden >> value & 1));
}

const int nv2a_vk_basic_rows[NV2A_VK_BASIC_ROWS] = {
    NV2A_VK_SET_FULLSCREEN, NV2A_VK_SET_WIDESCREEN, NV2A_VK_SET_VSYNC,
    NV2A_VK_SET_SCALE, NV2A_VK_SET_SHARP_2D,
    NV2A_VK_SET_AA, NV2A_VK_SET_ALPHA_TEST_AA, NV2A_VK_SET_SMOOTH,
    NV2A_VK_SET_ANISO, NV2A_VK_SET_EXACT_DEPTH };

const int nv2a_vk_advanced_rows[NV2A_VK_ADVANCED_ROWS] = {
    NV2A_VK_SET_ASPECT, NV2A_VK_SET_OVERSCAN, NV2A_VK_SET_FILTER, NV2A_VK_SET_FLIP_INTERVAL,
    NV2A_VK_SET_PANEL, NV2A_VK_SET_CAPTURE_FRAMES, NV2A_VK_SET_CAPTURE_EVERY };

int nv2a_vk_basic_group_starts(int which) { return valid(which) && k[which].group; }

const char *nv2a_vk_setting_value(int which, int value)
{
    int i;

    if (!valid(which) || value < 0)
        return NULL;
    for (i = 0; k[which].values[i]; i++)
        if (i == value)
            return k[which].values[i];
    return NULL;
}

int nv2a_vk_setting_is(int which) { return valid(which) ? k[which].is() : 0; }

/* Its environment variable's value, of the words above; -1: not set, or not one of
 * them, which is said once. */
static int env_value(int which)
{
    static volatile LONG said[NV2A_VK_SETTINGS];
    const char *e = k[which].env ? getenv(k[which].env) : NULL;
    int v;

    if (!e || !*e)
        return -1;
    for (v = 0; k[which].values[v]; v++)
        if (strcmp(e, k[which].values[v]) == 0)
            return v;
    if (!InterlockedExchange(&said[which], 1)) {
        fprintf(stderr, "[NV2A-VK] %s=%s ignored: it takes", k[which].env, e);
        for (v = 0; k[which].values[v]; v++)
            fprintf(stderr, " %s", k[which].values[v]);
        fputc('\n', stderr);
    }
    return -1;
}

const char *nv2a_vk_setting_forced(int which)
{
    const char *e;

    if (!valid(which) || !k[which].env)
        return NULL;
    if (k[which].where == ENV_HERE)
        return env_value(which) >= 0 ? k[which].env : NULL;
    e = getenv(k[which].env);           /* the runtime's own reader says if it is wrong */
    return e && *e ? k[which].env : NULL;
}

void nv2a_vk_settings_env(void)
{
    int i, v;

    for (i = 0; i < NV2A_VK_SETTINGS; i++)
        if (k[i].where == ENV_HERE && (v = env_value(i)) >= 0)
            k[i].set(v);
}

/* With the lock: its section of settings.ini, in the table's order. */
static void save(void)
{
    int i;

    if (!nv2a_vk_settings_kept())
        return;
    for (i = 0; i < NV2A_VK_SETTINGS; i++)
        xr_settings_set(SECTION, k[i].name, NULL);
    for (i = 0; i < NV2A_VK_SETTINGS; i++)
        if (s_saved[i])
            xr_settings_set(SECTION, k[i].name, k[i].values[s_saved[i] - 1]);
    xr_settings_write();
}

static void keep(int which, int value)
{
    AcquireSRWLockExclusive(&s_lock);
    if (s_saved[which] != value + 1) {
        s_saved[which] = value + 1;
        save();
    }
    ReleaseSRWLockExclusive(&s_lock);
}

void nv2a_vk_setting_choose(int which, int value)
{
    if (!nv2a_vk_setting_value(which, value))
        return;
    k[which].set(value);
    keep(which, value);
}

void nv2a_vk_setting_default(int which)
{
    if (!valid(which))
        return;
    k[which].set(nv2a_vk_setting_default_is(which));
    if (which == NV2A_VK_SET_PANEL)
        s_panel = panel_is();           /* or the poll saves it again */
    if (which == NV2A_VK_SET_FULLSCREEN)
        s_full = full_is();
    AcquireSRWLockExclusive(&s_lock);
    if (s_saved[which] != player(which)) {
        s_saved[which] = player(which);
        save();
    }
    ReleaseSRWLockExclusive(&s_lock);
}

int nv2a_vk_settings_kept(void) { return xr_settings_path()[0] != 0; }

int nv2a_vk_setting_default_is(int which)
{
    if (!valid(which))
        return 0;
    return player(which) && !nv2a_vk_setting_forced(which) ? player(which) - 1 : s_start[which];
}

/* What settings.ini (xr_settings.h) has now; without its section, the player's
 * defaults; without a file at all, what is built in. */
static void apply(void)
{
    char value[64];
    int i, v, kept = nv2a_vk_settings_kept(), has = xr_settings_has(SECTION);

    AcquireSRWLockExclusive(&s_lock);
    memset(s_saved, 0, sizeof s_saved);
    s_wide = 1;                         /* widescreen unless chosen off */
    for (i = 0; kept && i < NV2A_VK_SETTINGS; i++)
        if (!has)
            s_saved[i] = player(i);
        else if (xr_setting_get(SECTION, k[i].name, value, sizeof value))
            for (v = 0; k[i].values[v]; v++)
                if (strcmp(value, k[i].values[v]) == 0)
                    s_saved[i] = v + 1;
    ReleaseSRWLockExclusive(&s_lock);
    for (i = 0; !s_started && i < NV2A_VK_SETTINGS; i++)
        s_start[i] = k[i].is();
    s_started = 1;
    for (i = 0; i < NV2A_VK_SETTINGS; i++)
        if (s_saved[i] && i != NV2A_VK_SET_FULLSCREEN && !nv2a_vk_setting_forced(i))
            k[i].set(s_saved[i] - 1);
    if (!nv2a_vk_setting_forced(NV2A_VK_SET_WIDESCREEN))
        xbox_SetVideoWidescreen(s_wide);
    s_full = full_is();
    s_panel = panel_is();
    s_windowed = 0;
}

void nv2a_vk_settings_load_from(const char *path)
{
    xr_settings_use(path);
    apply();
}

static void escaped(FILE *f, const char *s)
{
    for (; *s; s++)
        if (*s == '\n')
            fputs("\\n", f);
        else
            fputc(*s, f);
}

void nv2a_vk_settings_describe(FILE *f)
{
    int i, v;

    xr_settings_read();                 /* the files before settings.ini moved in */
    nv2a_vk_settings_env();
    nv2a_vk_settings_load_from(NULL);   /* the defaults, as with no file */
    fputs("xr-settings 1\n", f);
    for (i = 0; i < NV2A_VK_BASIC_ROWS; i++) {
        int which = nv2a_vk_basic_rows[i];
        const char *forced = nv2a_vk_setting_forced(which);

        if (nv2a_vk_basic_group_starts(which))
            fputs("group\n", f);
        fprintf(f, "setting\t%s\t%s\t%s\t%s\t", k[which].name, forced ? forced : "-",
                k[which].values[nv2a_vk_setting_default_is(which)], player(which) ? "first" : "-");
        escaped(f, k[which].label);
        fputc('\t', f);
        escaped(f, k[which].tip);
        for (v = 0; k[which].values[v]; v++)
            if (nv2a_vk_setting_offered(which, v))
                fprintf(f, "\t%s=%s", k[which].values[v], nv2a_vk_setting_value_label(which, v));
        fputc('\n', f);
    }
    fflush(f);
}

void nv2a_vk_settings_load(void)
{
    xr_settings_read();
    apply();
}

void nv2a_vk_settings_window(void)
{
    if (s_saved[NV2A_VK_SET_FULLSCREEN] && !nv2a_vk_setting_forced(NV2A_VK_SET_FULLSCREEN))
        full_set(s_saved[NV2A_VK_SET_FULLSCREEN] - 1);
    s_full = full_is();
    s_windowed = 1;
}

void nv2a_vk_settings_poll(void)
{
    int full = full_is(), panel = panel_is();

    if (!s_windowed)
        return;
    if (full != s_full)
        keep(NV2A_VK_SET_FULLSCREEN, full);
    if (panel != s_panel)
        keep(NV2A_VK_SET_PANEL, panel);
    s_full = full;
    s_panel = panel;
}
