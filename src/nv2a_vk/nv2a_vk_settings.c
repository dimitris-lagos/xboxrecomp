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
#include "nv2a_vk_upscale.h"
#include "nv2a_capture.h"
#include "nv2a_backend_services.h"
#include "platform/host_log.h"
#include "platform/xr_settings.h"
#if defined(XBOXRECOMP_IMGUI)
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
static int  edge_bleeding_is(void) { return nv2a_vk_fix_edge_bleeding_is(); }
static void edge_bleeding_set(int v) { nv2a_vk_fix_edge_bleeding(v); }
static int  upscale_is(void)     { return nv2a_vk_texture_upscale_is(); }
static void upscale_set(int v)   { nv2a_vk_texture_upscale(v); }

#define MODE(word, label, mode, says) mode,
static const int kUpscalerMode[] = { 0, NV2A_VK_UPSCALERS(MODE) };
#undef MODE

static int upscaler_is(void)
{
    int mode = nv2a_vk_upscaler_is(), v = (int)(sizeof kUpscalerMode / sizeof kUpscalerMode[0]);

    while (--v > 0 && kUpscalerMode[v] != mode)
        ;
    return v;
}

static void upscaler_set(int v)  { nv2a_vk_upscaler(kUpscalerMode[v]); }
static const char *const kPercent[] = { "67", "59", "50", "33", NULL };
static const char *const kPercentSays[] = {
    "67% (quality)", "59% (balanced)", "50% (performance)", "33% (ultra performance)", NULL };

static int percent_is(void)
{
    int is = nv2a_vk_upscale_percent_is(), v;

    for (v = 0; kPercent[v]; v++)
        if (atoi(kPercent[v]) == is)
            return v;
    return 0;
}

static void percent_set(int v)   { nv2a_vk_upscale_percent(atoi(kPercent[v])); }
static int  overscan_is(void)    { return (int)nv2a_vk_present_overscan_is(); }
static void overscan_set(int v)  { nv2a_vk_present_overscan((unsigned)v); }
static int  interval_is(void)    { return (int)nv2a_pb_flip_interval(); }
static void interval_set(int v)  { nv2a_pb_flip_interval_set((unsigned)v); }

#if defined(XBOXRECOMP_IMGUI)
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
    "fit", "1", "2", "3", "4", "5", NULL };
static const char *const kScaleSays[] = {
    "Fit the window", "1x", "2x", "3x", "4x", "5x", NULL };
static const char *const kAa[] = {
    "off", "msaa2", "msaa4", "msaa8", "ssaa2", "ssaa4", "ssaa8", NULL };
static const char *const kAaSays[] = {
    "Off", "MSAA 2x", "MSAA 4x", "MSAA 8x", "SSAA 2x", "SSAA 4x", "SSAA 8x", NULL };
static const char *const kAlphaTestAa[] = {
    "pixel", "soft", "sharp", "sample", NULL };
static const char *const kAlphaTestAaSays[] = {
    "Off", "Alpha to coverage (soft)", "Alpha to coverage (sharp)", "Supersampling", NULL };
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
#define WORD(word, label, mode, says) word,
#define LABEL(word, label, mode, says) label,
static const char *const kUpscaler[] = {
    "off", NV2A_VK_UPSCALERS(WORD) NULL };
static const char *const kUpscalerSays[] = {
    "Off", NV2A_VK_UPSCALERS(LABEL) NULL };
#undef WORD
#undef LABEL
static const char *const kVsync[] = {
    "mailbox", "fifo", "adaptive", "immediate", NULL };
static const char *const kVsyncSays[] = {
    "Mailbox", "FIFO", "Adaptive", "Off", NULL };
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
    "Off", "60 fps", "30 fps", "20 fps", NULL };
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

/* A player's default, where it is not what is built in; a mobile GPU keeps to the
 * console's picture. */
#if defined(__ANDROID__)
#define PLAYER(v) 0
#else
#define PLAYER(v) ((v) + 1)
#endif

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
      PLAYER(3), 1u << 0, 1,            /* 3x; fit the window is not offered */
      "Internal resolution",
      "Renders the game at a multiple of its original resolution. Higher is sharper, but needs "
      "a faster graphics card." },
    { "antialiasing", "RECOMP_NV2A_VK_AA", ENV_HERE, kAa, kAaSays, aa_is, aa_set,
      0, 1u << 3 | 1u << 6, 0,          /* MSAA 8x, SSAA 8x not offered */
      "Antialiasing",
      "Smooths jagged edges in 3D scenes.\n"
      "MSAA: smooths the edges of objects.\n"
      "SSAA: smooths textures too. Best quality, but much slower." },
    { "alpha_test_aa", "RECOMP_NV2A_VK_ALPHA_TEST_AA", ENV_HERE, kAlphaTestAa, kAlphaTestAaSays,
      alpha_test_aa_is, alpha_test_aa_set, 0, 0, 0,
      "Transparency antialiasing",
      "Smooths see-through textures such as leaves, fences and wires. Needs MSAA or SSAA.\n"
      "Alpha to coverage (soft): smoothest, but thin details can fade.\n"
      "Alpha to coverage (sharp): smooth, and keeps thin details clear.\n"
      "Supersampling: tests every sample." },
    { "anisotropy", "RECOMP_NV2A_VK_ANISO", ENV_HERE, kAniso, kAnisoSays, aniso_is, aniso_set,
      PLAYER(4), 0, 1,                  /* 16x */
      "Anisotropic filtering",
      "Keeps roads, floors and other angled surfaces sharp in the distance.\n"
      "Off: uses the game's own filtering." },
    { "aspect", "RECOMP_NV2A_VK_ASPECT", ENV_HERE, kAspect, kAspectSays, aspect_is, aspect_set,
      0, 0, 0,
      "Aspect ratio",
      "Auto: 16:9 if the game is running in widescreen, otherwise 4:3." },
    { "widescreen", "RECOMP_VIDEO_WIDESCREEN", ENV_RUNTIME, kOff, kOffSays, wide_is, wide_set,
      0, 0, 0,
      "Widescreen",
      "Runs the game in 16:9, if it supports widescreen." },
    { "filter", "RECOMP_PRESENT_FILTER", ENV_HERE, kFilter, kFilterSays, filter_is, filter_set,
      0, 0, 0,
      "Scaling filter",
      "How the image is resized to fit the screen.\n"
      "Nearest: sharp, blocky pixels.\n"
      "Linear: smooth." },
    { "vsync", "RECOMP_PRESENT_VSYNC", ENV_HERE, kVsync, kVsyncSays, nv2a_vk_present_vsync_is,
      nv2a_vk_present_vsync, 0, 0, 0,
      "Vsync",
      "Prevents screen tearing.\n"
      "Mailbox: no tearing, low input lag.\n"
      "FIFO: standard vsync. No tearing, smoothest motion.\n"
      "Adaptive: like FIFO, but may tear when the frame rate drops.\n"
      "Off: may tear." },
    { "fullscreen", "RECOMP_FULLSCREEN", ENV_RUNTIME, kOff, kOffSays, full_is, full_set, 0, 0, 1,
      "Fullscreen", "Shortcut: F11 or Alt+Enter." },
    { "panel", "RECOMP_NV2A_VK_PANEL", ENV_HERE, kPanel, kPanelSays, panel_is, panel_set, 0, 0, 0,
      "Performance overlay", "Shows the frame rate and frame times. Shortcut: F10." },
    { "capture_frames", "RECOMP_FRAME_CAPTURE_FRAMES", ENV_RUNTIME, kCaptureFrames,
      kCaptureFramesSays, capture_frames_is, capture_frames_set, 0, 0, 0,
      "Capture length",
      "Number of frames saved in each capture." },
    { "capture_every", "RECOMP_FRAME_CAPTURE_EVERY", ENV_RUNTIME, kCaptureEvery,
      kCaptureEverySays, capture_every_is, capture_every_set, 0, 0, 0,
      "Capture every",
      "Skips frames between the saved ones, to cover a longer time." },
    { "flip_interval", "RECOMP_FLIP_INTERVAL", ENV_RUNTIME, kInterval, kIntervalSays,
      interval_is, interval_set, 0, 0, 0,
      "Frame rate override",
      "Replaces the game's own frame rate limit. Some games will run too fast or too slow.\n"
      "Resets when you quit the game." },
    { "fix_edge_bleeding", "RECOMP_NV2A_VK_FIX_EDGE_BLEEDING", ENV_HERE, kOff, kOffSays,
      edge_bleeding_is, edge_bleeding_set, 0, 0, 0,
      "Fix edge bleeding",
      "Removes faint lines around text and icons at 2x internal resolution or higher." },
    { "edge_smoothing", "RECOMP_PRESENT_SMOOTHING", ENV_HERE, kSmooth, kSmoothSays,
      nv2a_vk_present_smooth_is, nv2a_vk_present_smooth, PLAYER(1), 0, 0, /* fxaa */
      "Post-process antialiasing",
      "Smooths jagged edges in the final image, including menus and text. Faster than MSAA, "
      "and can be combined with it.\n"
      "FXAA: fastest, slightly blurry.\n"
      "SMAA: sharper than FXAA." },
    { "overscan", "RECOMP_NV2A_VK_OVERSCAN", ENV_HERE, kOverscan, kOverscanSays, overscan_is,
      overscan_set, 0, 0, 0,
      "Overscan crop",
      "Crops the edges of the image, like an old TV. Use it to hide black borders." },
    { "texture_upscale", "RECOMP_NV2A_VK_TEXTURE_UPSCALE", ENV_HERE, kOff, kOffSays, upscale_is,
      upscale_set, 0, 0, 0,
      "Upscaled textures",
      "Experimental. Uses sharper, 2x versions of the game's textures. Create them in the "
      "launcher's Textures tab first.\n"
      "Uses up to 1 GB of video memory. Shortcut: F7." },
    { "upscaling", "RECOMP_NV2A_VK_UPSCALE", ENV_RUNTIME, kUpscaler, kUpscalerSays, upscaler_is,
      upscaler_set, 0, 0, 0,            /* read by scene_start(), which takes "plain" too */
      "Upscaling",
      "Draws 3D scenes at the internal resolution and makes them as large as the window, with "
      "smooth edges. Menus and text stay sharp.\n"
      "Antialiasing is off while this is on. Falls back to Off if your graphics card does not "
      "support it." },
    { "upscale_percent", "RECOMP_NV2A_VK_UPSCALE_PERCENT", ENV_HERE, kPercent, kPercentSays,
      percent_is, percent_set, 0, 0, 0,
      "Upscaling quality",
      "With upscaling, how much of the resolution 3D scenes are drawn at before they are made "
      "as large as it. Never below the game's original resolution." },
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

/* A developer option (F1) lasts until the title ends: it is not written, and one an
 * older version wrote is not read, and goes at the next change that is saved. */
static int kept(int which)
{
    return which != NV2A_VK_SET_FLIP_INTERVAL && which != NV2A_VK_SET_CAPTURE_FRAMES
        && which != NV2A_VK_SET_CAPTURE_EVERY;
}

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
    NV2A_VK_SET_SCALE, NV2A_VK_SET_UPSCALER, NV2A_VK_SET_AA, NV2A_VK_SET_ALPHA_TEST_AA,
    NV2A_VK_SET_SMOOTH,
    NV2A_VK_SET_ANISO };

const int nv2a_vk_advanced_rows[NV2A_VK_ADVANCED_ROWS] = {
    NV2A_VK_SET_ASPECT, NV2A_VK_SET_OVERSCAN, NV2A_VK_SET_FILTER, NV2A_VK_SET_TEXTURE_UPSCALE,
    NV2A_VK_SET_EDGE_BLEEDING, NV2A_VK_SET_PANEL };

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
        xbox_HostLog("[NV2A-VK] %s=%s ignored: it takes", k[which].env, e);
        for (v = 0; k[which].values[v]; v++)
            xbox_HostLog(" %s", k[which].values[v]);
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
    if (!kept(which))
        return;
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
    int i, v, file = nv2a_vk_settings_kept(), has = xr_settings_has(SECTION);

    AcquireSRWLockExclusive(&s_lock);
    memset(s_saved, 0, sizeof s_saved);
    s_wide = 1;                         /* widescreen unless chosen off */
    for (i = 0; file && i < NV2A_VK_SETTINGS; i++)
        if (!kept(i))
            continue;
        else if (!has)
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
