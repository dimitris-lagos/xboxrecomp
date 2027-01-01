/*
 * Settings window shown before a title starts (launcher.h).
 *
 * A Win32 window with visual styles, the title on a dark band, and four
 * tabs: Video and audio, one label and one drop-down list (CBS_DROPDOWNLIST)
 * per setting under section headings, only the settings that do something with
 * the other choices (setting_listed); Controller (launcher_pad_win32.c);
 * Diagnostics, the same kind of lists for logging, profiling and debugging
 * aids (the runtime's, then the title's own under "Game"); and Files, the
 * game folder, the save folder copied from the console and the console's key
 * file, each a text box with a Browse button ([paths] section). A title can add
 * a fifth, on which content of another game is imported
 * (launcher_import_win32.c).
 * The same settings while the title runs are launcher_model.h's, at the end.
 * Play and Exit buttons on a band below. The settings are read from and saved to an
 * ini file ([graphics], [paths] and [controller] sections); the graphics ones are
 * applied as environment variables through _putenv_s, which updates both the
 * CRT's copy that getenv reads and the process environment, and the input
 * layer reads [controller] from the file named by RECOMP_SETTINGS.
 */
#include "launcher.h"
#include "launcher_import.h"
#include "launcher_model.h"
#include "launcher_pad.h"
#include "cache_keep.h"
#include "recomp_exit_hook.h"
#include "recomp_log.h"
#include "recomp_settings.h"

#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shlobj.h>
#include <io.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *label, *key;
    const char *names[24];   /* shown */
    const char *values[24];  /* saved in the ini */
    int count, sel;
    HWND combo;
    int page;                /* the tab it is on: PAGE_VIDEO or PAGE_DIAG */
    int log_off;             /* a log or capture: 1 + the entry that turns it off,
                                which "All logging and captures" Off forces */
    const char *low_pc;      /* title-specific preset value, if specified */
    int on;                  /* 1 + the setting it depends on (0: none): listed only
                                while that one is listed and holds on_value */
    const char *on_value;    /* or one of several: "a|b" */
    int before;              /* a title's setting: 1 + the runtime setting it is
                                listed before (0: under "Game") */
    int ctl;                 /* its label in s_gfx_ctl; its list is the next */
    int y;                   /* its row on the page, -1 while it is not listed */
    int hidden;              /* the title has no use for it: never listed, held at
                                sel, and neither read from the ini nor written */
    const char *high;        /* as low_pc, in High quality (NULL: left as it is) */
    const char *def;         /* a title's: its default (NULL: the first entry) */
    int own;                 /* the entry the runtime uses by itself, when nothing is chosen.
                                The lists rise to the right ("Off" first), whatever it is */
    const char *live;        /* the back ends with which a running title takes a new
                                value ("*": all); NULL: it needs a restart */
    int menu;                /* a title's: 1 + its page in the menu (0: menu_page) */
    int boot;                /* the entry the title was started with */
} Setting;

enum { PAGE_VIDEO, PAGE_PAD, PAGE_DIAG, PAGE_FILES, PAGE_IMPORT, PAGE_COUNT };

/* The Files tab: paths the runtime reads from the environment, saved in the
 * ini's [paths] section; empty leaves the variable as it was (a title's own
 * default). */
typedef struct {
    const char *label, *key, *env, *hint;
    int folder;                /* a folder (else a file) */
    const char *must;          /* a file the folder must hold, or NULL */
    char value[MAX_PATH];
    HWND edit, browse;
    char first[MAX_PATH];      /* what the title starts with when none is chosen */
    char boot[MAX_PATH];
} PathSetting;

static PathSetting s_paths[] = {
    { "Game files", "game_dir", "RECOMP_GAME_DIR",
      "The folder that holds the game's default.xbe.", 1, "default.xbe" },
    { "Saves", "save_dir", "RECOMP_SAVE_DIR",
      "Your save folder as copied from the Xbox (it holds UDATA and TDATA). The game plays on it.",
      1, NULL },
    { "Console keys", "keys_file", "RECOMP_XBOX_KEYS",
      "Your console's key file, so the game accepts the saves your Xbox signed.", 0, NULL },
};
#define PATH_COUNT ((int)(sizeof s_paths / sizeof s_paths[0]))

/* Visual styles (Common Controls 6): without them every control is drawn
 * the Windows 95 way. */
#if defined(_MSC_VER)
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls'" \
                        " version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df'" \
                        " language='*'\"")
#endif

enum { S_PRESET, S_API, S_RES, S_ASPECT, S_DISPLAY, S_AA, S_SMOOTH, S_UPSCALE, S_PERCENT, S_ANISO, S_ATEST, S_TEXCACHE, S_FPS, S_VSYNC, S_PRECACHE, S_AUDIO,
       S_AUDIO_MIX, S_AUDIO_OUTPUT,
       S_LOG_ALL, S_RUN_LOG, S_LOG_GFX, S_LOG_AUDIO, S_LOG_SYS, S_LOG_GAME, S_OVERLAY, S_SPIKES,
       S_INCIDENT, S_SAMPLE, S_AUDIO_HOST, S_DEBUG_WIN, S_PIPELINE, S_PACKET_RUN,
       S_COUNT };

/* The pages' sections: a heading above the setting it names. */
static const struct { int first; const char *title; } s_sections[] = {
    { S_API, "Display" }, { S_AA, "Image quality" }, { S_FPS, "Timing" },
    { S_AUDIO, "Audio" }, { S_LOG_ALL, "Logging and profiling" }, { S_PIPELINE, "Experiments" },
};
#define SECTION_COUNT ((int)(sizeof s_sections / sizeof s_sections[0]))

/* What makes the scene larger is an option of the build (src/video/CMakeLists.txt);
 * without one the row belongs to no back end and is not listed. */
#ifdef NV2A_VK_FSR
#define UPSCALE_FSR(x, y) , x, y
#define UPSCALE_FSR_N 2
#else
#define UPSCALE_FSR(x, y)
#define UPSCALE_FSR_N 0
#endif
#ifdef NV2A_VK_DLSS
#define UPSCALE_DLSS(x) , x
#define UPSCALE_DLSS_N 1
#else
#define UPSCALE_DLSS(x)
#define UPSCALE_DLSS_N 0
#endif

/* A row that not every graphics back end acts on names those that do
 * (on_value of S_API): the others would leave it without effect. */
static Setting s_set[S_COUNT] = {
    { "Performance preset", "preset", { "Custom", "Low PC", "High quality" },
      { "custom", "low_pc", "high" }, 3, 0, NULL },
    { "Graphics API", "api", { 0 }, { 0 }, 0, 0, NULL },         /* fill_backends */
    { "Resolution", "resolution", { 0 }, { 0 }, 0, 0, NULL },
    /* 16:9 tells the title the console is set to widescreen (its EEPROM video
     * setting), so a title that supports it draws a 16:9 picture, which the
     * window then shows at 16:9. A title without widescreen support keeps
     * drawing 4:3 and is shown stretched. */
    { "Aspect ratio", "aspect", { "4:3 (original)", "16:9 widescreen" },
      { "4:3", "16:9" }, 2, 0, NULL },
    { "Display mode", "display", { "Windowed", "Fullscreen (borderless)" },
      { "windowed", "borderless" }, 2, 0, NULL },
    { "Anti-aliasing", "antialiasing", { "Off", "SSAA 4x (2x2 supersampling)" },
      { "off", "ssaa2" }, 2, 0, NULL, .on = 1 + S_API, .on_value = "d3d11|vk" },
    /* RECOMP_PRESENT_SMOOTHING (nv2a_vk_smooth.c): of the finished picture,
     * with anti-aliasing or without. */
    { "Edge smoothing", "edge_smoothing",
      { "Off", "FXAA (fastest, slightly softer)", "SMAA (sharper)" },
      { "off", "fxaa", "smaa" }, 3, 0, NULL, .on = 1 + S_API, .on_value = "vk" },
    /* RECOMP_NV2A_VK_UPSCALE (nv2a_vk_upscale.h): the 3D picture, drawn at the
     * resolution above without anti-aliasing, made as large as the window.
     * A card that cannot is said in the run log, and shows it as before (FSR 4
     * and DLSS: with FSR 3.1). */
    { "Upscaling", "upscaling",
      { "Off" UPSCALE_FSR("AMD FSR 3.1", "AMD FSR 4.1 (RX 6000+, slow first use)") UPSCALE_DLSS("NVIDIA DLSS (GeForce RTX)") },
      { "off" UPSCALE_FSR("fsr", "fsr4") UPSCALE_DLSS("dlss") }, 1 + UPSCALE_FSR_N + UPSCALE_DLSS_N, 0, NULL,
      .on = 1 + S_API, .on_value = UPSCALE_FSR_N + UPSCALE_DLSS_N ? "vk" : "none" },
    /* RECOMP_NV2A_VK_UPSCALE_PERCENT: how much of the resolution above is drawn, before it
     * is made that large. */
    { "Upscaling quality", "upscaling_quality",
      { "33% of the resolution (ultra performance)", "50% of the resolution (performance)",
        "59% of the resolution (balanced)", "67% of the resolution (quality)" },
      { "33", "50", "59", "67" }, 4, 0, NULL, .on = 1 + S_UPSCALE,
      .on_value = "fsr|fsr4|dlss", .own = 3 },
    { "Anisotropic filtering", "anisotropic", { "Off", "2x", "4x", "8x", "16x" },
      { "0", "2", "4", "8", "16" }, 5, 0, NULL, .on = 1 + S_API, .on_value = "d3d11|vk" },
    /* RECOMP_NV2A_D3D11_ATEST_LOD: the mip level of alpha-tested textures
     * (fences, crowds, road markings) per screen pixel, or as coarse as the
     * console's 480-line picture (steadier fine wires, but distant cut-outs
     * look unloaded at high resolutions). */
    { "Cut-out textures", "atest_lod",
      { "Sharp (screen resolution)", "Console (480-line, steadier fences)" },
      { "screen", "console" }, 2, 0, NULL, .on = 1 + S_API, .on_value = "d3d11" },
    /* RECOMP_NV2A_D3D11_TEX_CACHE (nv2a_d3d11.c): how many textures the
     * renderer keeps on the GPU. A scene with many cars at high detail can
     * use more than 2048; the renderer then makes hundreds again every frame
     * (the [TEX-CACHE] line counts the evictions). More takes video memory. */
    { "Texture cache", "tex_cache",
      { "2048 textures", "4096 textures", "8192 textures (many cars, more video memory)" },
      { "2048", "4096", "8192" }, 3, 0, NULL, .on = 1 + S_API, .on_value = "d3d11" },
    /* 30 is the console's pace. Any other entry unlocks the game's time step
     * (FZ_TIME_STEP=measured) and caps the presented frames at that rate
     * (RECOMP_FPS_CAP); Uncapped keeps the old value "unlocked". */
    { "Frame rate", "framerate",
      { "30 FPS (original)", "60 FPS", "90 FPS", "120 FPS", "144 FPS", "160 FPS", "180 FPS",
        "Uncapped" },
      { "30", "60", "90", "120", "144", "160", "180", "unlocked" }, 8, 0, NULL },
    /* OpenGL waits for the vertical blank unless RECOMP_NV2A_GL_VSYNC=0
     * (nv2a_gl.c says what that costs an old PC); Direct3D 9 never waits. */
    { "VSync", "vsync", { "Off", "On" }, { "off", "on" }, 2, 0, NULL, .on = 1 + S_API, .on_value = "d3d11|vk", .own = 1 },
    /* RECOMP_SHADER_PRECACHE (nv2a_d3d11.c): at start every shader the disk
     * cache holds is created on the GPU in the background, so an effect seen
     * for the first time in a session (a collision's sparks) does not wait
     * for a file read and the driver's compile mid-race. */
    { "Shader precache", "shader_precache",
      { "Off (loaded when first used)", "On (shaders loaded into GPU memory at start)" },
      { "off", "on" }, 2, 0, NULL, .on = 1 + S_API, .on_value = "d3d11", .own = 1 },
    { "Audio effects (DSP)", "audio_dsp", { "Off (plain mix)", "On - reverb (experimental)" },
      { "off", "on" }, 2, 0, NULL },
    /* RECOMP_APU_HWMIX (apu_openal.c, apu_fx_stage.c): with the effects on,
     * the Xbox's own DSP program (exact), or the reverb done by OpenAL EFX
     * from the parameters the title gave the DSP (approximate, the DSP
     * thread off). Needs an OpenAL32.dll with EFX; without one the DSP runs.
     * Listed only with the effects on. */
    { "Audio effects engine", "audio_mix",
      { "Xbox DSP (exact)", "OpenAL EFX (approximate, less CPU)" },
      { "auto", "fx" }, 2, 0, NULL, PAGE_VIDEO, 0, NULL, 1 + S_AUDIO, "on" },
    { "Audio output", "audio_output", { "Automatic", "WaveOut (Windows XP)" },
      { "auto", "waveout" }, 2, 0, NULL },
    /* The master switch (apply): Off turns off every line of the run log
     * (RECOMP_LOG=0, src/platform/recomp_log.h), so even a script that sends
     * stderr to a file of its own gets nothing, and every log and capture
     * below and of the title (the entries with log_off), and the captures
     * the environment can ask for without a switch here: state snapshots
     * (RECOMP_SNAPSHOT), frame dumps (RECOMP_NV2A_D3D11_DUMP), input records
     * (RECOMP_INPUT_RECORD) and the audio dump (RECOMP_AUDIO_WAV). The
     * switches below keep their choices for when it is On again. */
    { "All logging and captures", "log_all",
      { "Off (nothing is logged or captured)", "On (as chosen below)" }, { "off", "on" }, 2, 0, NULL,
      PAGE_DIAG, .own = 1 },
    /* RECOMP_RUN_LOG: the runtime's messages (stderr) to a file in the temp
     * folder, the previous runs' kept in RECOMP_RUN_LOG_KEEP (run_log_start).
     * Off, nothing is written to disk. A script that redirects stderr itself
     * keeps its own file either way; the line switches below and the master
     * switch decide what goes into it. */
    { "Run log file", "run_log", { "Off", "On (troubleshooting)" }, { "off", "on" }, 2, 0, NULL,
      PAGE_DIAG, 1, .own = 1 },
    /* RECOMP_LOG_<kind> (recomp_log.h): the run log's lines by their tag. */
    { "Graphics log lines", "log_graphics",
      { "Off", "On (renderer, video, frame times)" }, { "off", "on" }, 2, 0, NULL, PAGE_DIAG, 1, .own = 1 },
    { "Audio log lines", "log_audio",
      { "Off", "On (APU, DirectSound, sound card)" }, { "off", "on" }, 2, 0, NULL, PAGE_DIAG, 1, .own = 1 },
    { "System log lines", "log_system",
      { "Off", "On (kernel, files, threads, input)" }, { "off", "on" }, 2, 0, NULL, PAGE_DIAG, 1, .own = 1 },
    { "Game log lines", "log_game",
      { "Off", "On (the title's own code)" }, { "off", "on" }, 2, 0, NULL, PAGE_DIAG, 1, .own = 1 },
    { "Performance overlay", "perf_overlay",
      { "Off", "On (frame time, VRAM, GPU, CPU, threads)" }, { "off", "on" }, 2, 0, NULL, PAGE_DIAG,
      .on = 1 + S_API, .on_value = "d3d11" },
    /* Diagnosis: every frame over twice the average goes to the run log
     * with what the renderer did for it, and a [PERF] line of where the
     * frame time went (RECOMP_NV2A_D3D11_SPIKES). */
    { "Frame-time log", "spike_log",
      { "Off", "On (spikes and [PERF] lines in the run log)" }, { "off", "on" }, 2, 0, NULL,
      PAGE_DIAG, 1, .on = 1 + S_API, .on_value = "d3d11" },
    /* RECOMP_INCIDENT (recomp_incident.h): a crash, a stall, a lost GPU
     * device or F10 writes a folder of evidence (minidump, guest threads,
     * GPU targets, the last 30 s of audio) under RECOMP_INCIDENT_DIR. */
    { "Troubleshooting capture", "incidents",
      { "Off", "On (crash, stall, GPU loss, F10)" }, { "off", "on" }, 2, 0, NULL, PAGE_DIAG, 1, .own = 1 },
    /* RECOMP_SAMPLE (host_sampler.h): samples every host thread every 2 ms
     * (RECOMP_SAMPLE_DELAY_S / _SECS / _STACK / _OUT choose when and what).
     * It suspends the threads it samples: 1-2 % of the frame while on. */
    { "Sampling profiler", "sampler",
      { "Off", "On (costs 1-2 % while it samples)" }, { "off", "on" }, 2, 0, NULL, PAGE_DIAG, 1 },
    /* RECOMP_AUDIO_HOST: [AUDIO-HOST] lines, what the title mixed against
     * what the sound card played, and queue underruns. */
    { "Audio output log", "audio_host",
      { "Off", "On (written to the run log)" }, { "off", "on" }, 2, 0, NULL, PAGE_DIAG, 1 },
    /* RECOMP_DEBUG_WINDOW: a second window with the guest's threads and
     * the renderer's state. */
    { "Debug window", "debug_window", { "Off", "On" }, { "off", "on" }, 2, 0, NULL, PAGE_DIAG },
    /* RECOMP_PB_PIPELINE (nv2a_pb_exec.c): the pushbuffer is decoded on one
     * thread and handed to the renderer on another (OpenGL and Direct3D 9
     * turn it off); "alternate" switches every
     * second for an A/B in one run ([PIPE] lines). */
    { "Executor pipeline", "pb_pipeline",
      { "Off", "On (decode and submit on two threads)", "Alternate every second (A/B)" },
      { "0", "1", "alt" }, 3, 0, NULL, PAGE_DIAG, .on = 1 + S_API, .on_value = "d3d11|vk" },
    { "Batch pushbuffer uploads", "pb_upload_run",
      { "Off", "On (faster)" }, { "0", "1" }, 2, 0, NULL, PAGE_DIAG, .own = 1 },
};

/* The settings used for the old-PC graphics and audio path. */
static const char *const s_low_pc[S_COUNT] = {
    [S_API] = "d3d9", [S_RES] = "640x480", [S_ASPECT] = "4:3",
    [S_DISPLAY] = "windowed", [S_AA] = "off", [S_SMOOTH] = "off", [S_UPSCALE] = "off",
    [S_PERCENT] = "67", [S_ANISO] = "0",
    [S_ATEST] = "console", [S_TEXCACHE] = "2048",
    [S_FPS] = "unlocked", [S_VSYNC] = "off", [S_PRECACHE] = "off",
    [S_AUDIO] = "off", [S_AUDIO_MIX] = "auto", [S_AUDIO_OUTPUT] = "waveout",
    [S_LOG_ALL] = "on", [S_RUN_LOG] = "off", [S_LOG_GFX] = "off",
    [S_LOG_AUDIO] = "off", [S_LOG_SYS] = "off", [S_LOG_GAME] = "off",
    [S_OVERLAY] = "off", [S_SPIKES] = "off", [S_INCIDENT] = "on",
    [S_SAMPLE] = "off", [S_AUDIO_HOST] = "off", [S_DEBUG_WIN] = "off",
    /* Direct3D 9 turns it off by itself; on, for when another API is chosen after this. */
    [S_PIPELINE] = "1", [S_PACKET_RUN] = "1",
};

/* The best picture, on a graphics card that has the memory for it. A title at
 * high detail samples more textures than the smallest cache holds, so the cache
 * goes with it. What is not named here (resolution, window, frame rate, sound,
 * logs) stays as the user has it. */
static const char *const s_high[S_COUNT] = {
    [S_API] = "d3d11", [S_AA] = "ssaa2", [S_ANISO] = "16", [S_ATEST] = "screen",
    [S_TEXCACHE] = "8192", [S_PRECACHE] = "on", [S_PIPELINE] = "1",
};

/* The first start, and "Default" in the settings menu: the best this host can
 * show, on the whole screen, with nothing logged. The Graphics API's first
 * entry is the default, and resolution and aspect ratio are the desktop's
 * (default_value). */
static const char *const s_default[S_COUNT] = {
    [S_PRESET] = "high", [S_DISPLAY] = "borderless", [S_AA] = "ssaa2", [S_SMOOTH] = "smaa",
    [S_UPSCALE] = "off", [S_PERCENT] = "67",
    [S_ANISO] = "16", [S_ATEST] = "screen", [S_TEXCACHE] = "8192", [S_FPS] = "unlocked",
    [S_VSYNC] = "on", [S_PRECACHE] = "on", [S_AUDIO] = "on", [S_AUDIO_MIX] = "auto",
    [S_AUDIO_OUTPUT] = "auto", [S_LOG_ALL] = "off", [S_RUN_LOG] = "off", [S_LOG_GFX] = "off",
    [S_LOG_AUDIO] = "off", [S_LOG_SYS] = "off", [S_LOG_GAME] = "off", [S_OVERLAY] = "off",
    [S_SPIKES] = "off", [S_INCIDENT] = "off", [S_SAMPLE] = "off", [S_AUDIO_HOST] = "off",
    [S_DEBUG_WIN] = "off", [S_PIPELINE] = "1", [S_PACKET_RUN] = "1",
};

/* Setting.live of the runtime's own: who reads the variable again
 * (recomp_settings_new). */
static const char *const s_live[S_COUNT] = {
    [S_PRESET] = "*",
    [S_RES] = "d3d11|vk", [S_AA] = "d3d11|vk", [S_ANISO] = "d3d11|vk", [S_VSYNC] = "d3d11|vk",
    [S_SMOOTH] = "vk", [S_UPSCALE] = "vk", [S_PERCENT] = "vk",
    [S_ATEST] = "d3d11", [S_TEXCACHE] = "d3d11", [S_PRECACHE] = "d3d11", [S_SPIKES] = "d3d11",
    [S_OVERLAY] = "d3d11",
    [S_DISPLAY] = "*", [S_FPS] = "*",
    [S_AUDIO_OUTPUT] = "*",
    [S_LOG_ALL] = "*", [S_RUN_LOG] = "*", [S_LOG_GFX] = "*", [S_LOG_AUDIO] = "*", [S_LOG_SYS] = "*",
    [S_LOG_GAME] = "*", [S_INCIDENT] = "*", [S_SAMPLE] = "*", [S_AUDIO_HOST] = "*", [S_DEBUG_WIN] = "*",
    [S_PIPELINE] = "d3d11|vk", [S_PACKET_RUN] = "*",
};

/* The title's own settings (recomp_launcher_add_title_setting), listed after
 * the runtime's under their own heading and saved in the [game] section. */
#define TITLE_SET_MAX 24
static Setting s_tset[TITLE_SET_MAX];
static const char *s_tset_env[TITLE_SET_MAX];
static int s_tset_n;
#define ALL_COUNT (S_COUNT + s_tset_n)

static Setting *setting_at(int i)
{
    return i < S_COUNT ? &s_set[i] : &s_tset[i - S_COUNT];
}

/* The graphics back ends this build holds, best first (src/video/CMakeLists.txt
 * XBOXRECOMP_NV2A_VK, XBOXRECOMP_NV2A_GL, XBOXRECOMP_NV2A_D3D9). */
static const struct { const char *name, *value; } s_backends[] = {
    { "Direct3D 11", "d3d11" },
#ifdef XBOXRECOMP_NV2A_VK
    { "Vulkan (experimental)", "vk" },
#endif
#ifdef XBOXRECOMP_NV2A_D3D9
    { "Direct3D 9 (slow PCs)", "d3d9" },
#endif
#ifdef XBOXRECOMP_NV2A_GL
    { "OpenGL (experimental)", "gl" },
#endif
};
#define BACKEND_COUNT ((int)(sizeof s_backends / sizeof s_backends[0]))
static int s_backend_hidden[BACKEND_COUNT];     /* recomp_launcher_hide_backend */

int recomp_launcher_hide_backend(const char *value)
{
    int i;

    for (i = 0; value && i < BACKEND_COUNT; i++)
        if (!strcmp(s_backends[i].value, value))
            return s_backend_hidden[i] = 1;
    return 0;
}

/* The Graphics API list: what is built in, can start here and draws the title.
 * Its first entry is the default, and stands in for a saved choice that is not
 * listed: without Direct3D 11 (Windows XP) that is Direct3D 9. A host that can
 * start only what the title hides gets those: a flawed picture, not none. */
static void fill_backends(int have_d3d11, int have_vulkan)
{
    Setting *s = &s_set[S_API];
    int i, all = 0;

again:
    s->count = 0;
    for (i = 0; i < BACKEND_COUNT; i++) {
        if (s_backend_hidden[i] && !all)
            continue;
        if (!have_d3d11 && !strcmp(s_backends[i].value, "d3d11"))
            continue;
        if (!have_vulkan && !strcmp(s_backends[i].value, "vk"))
            continue;
        s->names[s->count] = s_backends[i].name;
        s->values[s->count++] = s_backends[i].value;
    }
    if (!s->count && !all) {
        all = 1;
        goto again;
    }
    if (!s->count) {                        /* never an empty list */
        s->names[0] = s_backends[0].name;
        s->values[s->count++] = s_backends[0].value;
    }
}

/* The index of the setting with this key from `from` up to `to`, or -1. */
static int find_setting(const char *key, int from, int to)
{
    int i;
    for (i = from; key && i < to; i++)
        if (!strcmp(setting_at(i)->key, key))
            return i;
    return -1;
}

int recomp_launcher_place_title_setting(const char *key, const char *before_key)
{
    int i = find_setting(key, S_COUNT, ALL_COUNT), b = find_setting(before_key, 0, S_COUNT);

    if (i < 0 || b < 0)
        return 0;
    setting_at(i)->before = 1 + b;
    setting_at(i)->page = s_set[b].page;
    return 1;
}

/* Whether `value` is one of "a|b|c". */
static int one_of(const char *list, const char *value)
{
    const size_t n = strlen(value);

    while (list) {
        if (!strncmp(list, value, n) && (list[n] == '|' || !list[n]))
            return 1;
        list = strchr(list, '|');
        if (list)
            list++;
    }
    return 0;
}

int recomp_launcher_show_only_with(const char *key, const char *on_key, const char *value)
{
    int i = find_setting(key, S_COUNT, ALL_COUNT), on = find_setting(on_key, S_COUNT, ALL_COUNT), k;
    const Setting *o;

    if (i < 0)
        i = find_setting(key, 0, S_COUNT);
    if (on < 0)
        on = find_setting(on_key, 0, S_COUNT);
    if (i < 0 || on < 0 || i == on || !value)
        return 0;
    o = setting_at(on);
    for (k = 0; k < o->count; k++)
        if (one_of(value, o->values[k]))
            break;
    if (o->count && k == o->count)          /* a list filled at run has none yet */
        return 0;
    setting_at(i)->on = 1 + on;
    setting_at(i)->on_value = value;
    return 1;
}

int recomp_launcher_hide_setting(const char *key, const char *value)
{
    int i = find_setting(key, 0, S_COUNT), k;
    Setting *s;

    if (i < 0 || !value)
        return 0;
    s = &s_set[i];
    for (k = 0; k < s->count; k++)
        if (!strcmp(s->values[k], value)) {
            s->sel = k;
            s->hidden = 1;
            return 1;
        }
    return 0;                               /* or a list that is filled at run */
}

/* The choice in the window, or before it opens the loaded one. */
static int setting_sel(int i)
{
    const Setting *s = setting_at(i);
    return s->combo ? (int)SendMessageA(s->combo, CB_GETCURSEL, 0, 0) : s->sel;
}

/* Whether the setting's row is listed: the one it depends on holds the value
 * it asks for, and is listed itself (or held at that value by the title). */
static int setting_listed(int i)
{
    int n;
    if (setting_at(i)->hidden)
        return 0;
    for (n = 0; n < ALL_COUNT; n++) {
        const Setting *s = setting_at(i);
        int sel;
        if (!s->on)
            return 1;
        i = s->on - 1;
        sel = setting_sel(i);
        if (sel < 0 || sel >= setting_at(i)->count
            || !one_of(s->on_value, setting_at(i)->values[sel]))
            return 0;
    }
    return 1;                              /* they depend on each other: shown */
}

/* Every setting in the order of the pages: the runtime's, each after the
 * title's that are placed before it, then the rest of the title's. */
static int setting_order(int *order)
{
    int n = 0, i, t;
    for (i = 0; i <= S_COUNT; i++) {
        for (t = 0; t < s_tset_n; t++)
            if (s_tset[t].before == (i < S_COUNT ? 1 + i : 0))
                order[n++] = S_COUNT + t;
        if (i < S_COUNT)
            order[n++] = i;
    }
    return n;
}

/* The headings: the sections', then the title's "Game" on the first page and
 * on the Diagnostics page. */
#define HEAD_COUNT (SECTION_COUNT + 2)

static int head_page(int h)
{
    return h < SECTION_COUNT ? s_set[s_sections[h].first].page
         : h == SECTION_COUNT ? PAGE_VIDEO : PAGE_DIAG;
}

/* The heading a setting is listed under, or -1 (the preset, on top). */
static int head_of(int i)
{
    const Setting *s = setting_at(i);
    int at = i < S_COUNT ? i : s->before - 1, k, h = -1;

    if (at < 0)
        return SECTION_COUNT + (s->page == PAGE_DIAG);
    for (k = 0; k < SECTION_COUNT; k++)
        if (s_sections[k].first <= at)
            h = k;
    return h;
}

static int s_head_y[HEAD_COUNT];

/* The rows from `top` down: each listed setting's y (every setting's with
 * `all`), a heading's where its first row is, -1 for what is not listed, and
 * where each page ends. Returns whether a row moved. */
static int layout_rows(int top, int row_h, int head_h, int all, int *bottom)
{
    int order[S_COUNT + TITLE_SET_MAX], head[PAGE_COUNT], n = setting_order(order), k, moved = 0;

    for (k = 0; k < PAGE_COUNT; k++) {
        bottom[k] = top;
        head[k] = -1;
    }
    for (k = 0; k < HEAD_COUNT; k++)
        s_head_y[k] = -1;
    for (k = 0; k < n; k++) {
        Setting *s = setting_at(order[k]);
        int h = head_of(order[k]), p = s->page, y = -1;
        if (all ? !s->hidden : setting_listed(order[k])) {
            if (h != head[p]) {
                head[p] = h;
                s_head_y[h] = bottom[p];
                bottom[p] += head_h;
            }
            y = bottom[p];
            bottom[p] += row_h;
        }
        moved |= y != s->y;
        s->y = y;
    }
    return moved;
}

static void select_value(Setting *s, const char *value)
{
    int k;
    for (k = 0; k < s->count; ++k)
        if (!strcmp(s->values[k], value)) {
            s->sel = k;
            if (s->combo)
                SendMessageA(s->combo, CB_SETCURSEL, k, 0);
            break;
        }
}

/* The desktop's size, and its shape as an aspect ratio of the list. */
static const char *desktop_size(void)
{
    static char desk[24];
    snprintf(desk, sizeof desk, "%dx%d", GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
    return desk;
}

static const char *default_value(int i)
{
    const Setting *s = setting_at(i);
    if (i == S_RES)
        return desktop_size();
    if (i == S_ASPECT)
        return GetSystemMetrics(SM_CXSCREEN) * 3 > GetSystemMetrics(SM_CYSCREEN) * 4 ? "16:9" : "4:3";
    if (i < S_COUNT && s_default[i])
        return s_default[i];
    return s->def ? s->def : s->values[s->own];
}

static void select_low_pc(void)
{
    int i;
    for (i = 1; i < ALL_COUNT; ++i) {
        Setting *s = setting_at(i);
        const char *value = i < S_COUNT ? s_low_pc[i] : s->low_pc;
        if (s->hidden)
            continue;
        if (!value)
            value = s->values[s->log_off ? s->log_off - 1 : s->own];
        select_value(s, value);
    }
}

static void select_high(void)
{
    int i;
    for (i = 1; i < ALL_COUNT; ++i) {
        Setting *s = setting_at(i);
        const char *value = i < S_COUNT ? s_high[i] : s->high;
        if (value && !s->hidden)
            select_value(s, value);
    }
}

/* The values of the chosen preset; Custom leaves every setting alone. */
static void select_preset(int preset)
{
    if (preset == 1)
        select_low_pc();
    else if (preset == 2)
        select_high();
}

/* What was chosen before the first preset of a row of them: each one is laid over that, so to go
 * through the list past a PC's that is too old loses nothing, and Custom is that again. */
static int s_kept[S_COUNT + TITLE_SET_MAX], s_keeps;

static void step_preset(int preset)
{
    int i;

    for (i = 1; i < ALL_COUNT; i++) {
        Setting *s = setting_at(i);

        if (!s_keeps)
            s_kept[i] = setting_sel(i);
        else if (!s->hidden && s_kept[i] >= 0 && s_kept[i] < s->count)
            select_value(s, s->values[s_kept[i]]);
    }
    s_keeps = 1;
    select_preset(preset);
}

static int set_title_preset(const char *key, const char *value, int high)
{
    int i, k;
    for (i = 0; i < s_tset_n; ++i) {
        Setting *s = &s_tset[i];
        if (strcmp(s->key, key))
            continue;
        for (k = 0; k < s->count; ++k)
            if (!strcmp(s->values[k], value)) {
                *(high ? &s->high : &s->low_pc) = s->values[k];
                return 1;
            }
    }
    return 0;
}

int recomp_launcher_set_title_live(const char *key)
{
    const int i = find_setting(key, S_COUNT, ALL_COUNT);
    if (i < 0)
        return 0;
    setting_at(i)->live = "*";
    return 1;
}

int recomp_launcher_set_title_default(const char *key, const char *value)
{
    const int i = find_setting(key, S_COUNT, ALL_COUNT);
    int k;
    for (k = 0; i >= 0 && value && k < setting_at(i)->count; k++)
        if (!strcmp(setting_at(i)->values[k], value)) {
            setting_at(i)->def = setting_at(i)->values[k];
            return 1;
        }
    return 0;
}

int recomp_launcher_set_title_page(const char *key, const char *page)
{
    static const char *const names[MODEL_PAGES] = { "system", "graphics", "audio", "diagnostics" };
    const int i = find_setting(key, S_COUNT, ALL_COUNT);
    int k;
    for (k = 0; i >= 0 && page && k < MODEL_PAGES; k++)
        if (!strcmp(names[k], page)) {
            setting_at(i)->menu = 1 + k;
            return 1;
        }
    return 0;
}

int recomp_launcher_set_title_low_pc(const char *key, const char *value)
{
    return set_title_preset(key, value, 0);
}

int recomp_launcher_set_title_high(const char *key, const char *value)
{
    return set_title_preset(key, value, 1);
}

static int add_title_setting(int page, const char *label, const char *key, const char *env,
                             const char *const *names, const char *const *values, int count,
                             int log_off)
{
    Setting *s;
    int k;

    if (s_tset_n >= TITLE_SET_MAX || !label || !key || !env || !names || !values
        || count < 1 || count > 24)
        return 0;
    s = &s_tset[s_tset_n];
    memset(s, 0, sizeof *s);
    s->label = label;
    s->key = key;
    for (k = 0; k < count; k++) {
        s->names[k] = names[k];
        s->values[k] = values[k];
    }
    s->count = count;
    s->page = page;
    s->log_off = log_off;
    s_tset_env[s_tset_n++] = env;
    return 1;
}

int recomp_launcher_add_title_setting(const char *label, const char *key, const char *env,
                                      const char *const *names, const char *const *values,
                                      int count)
{
    return add_title_setting(PAGE_VIDEO, label, key, env, names, values, count, 0);
}

int recomp_launcher_add_title_diagnostic(const char *label, const char *key, const char *env,
                                         const char *const *names, const char *const *values,
                                         int count)
{
    return add_title_setting(PAGE_DIAG, label, key, env, names, values, count, 0);
}

int recomp_launcher_add_title_log(const char *label, const char *key, const char *env,
                                  const char *const *names, const char *const *values, int count)
{
    return add_title_setting(PAGE_DIAG, label, key, env, names, values, count, 1);
}

static char s_res_names[24][32], s_res_values[24][16];
static char s_ini[MAX_PATH];
static int s_result, s_unlocked;

/* The desktop's display modes (largest first, distinct sizes, at least
 * 640x480), with the title's own 640x480 at the end. */
static void fill_resolutions(void)
{
    DEVMODEA dm;
    DWORD i;
    long rw[24], rh[24];
    int n = 0, k, j;

    for (i = 0; n < 23; i++) {
        ZeroMemory(&dm, sizeof dm);
        dm.dmSize = sizeof dm;
        if (!EnumDisplaySettingsA(NULL, i, &dm))
            break;
        if (dm.dmPelsWidth < 640 || dm.dmPelsHeight <= 480)
            continue;
        for (k = 0; k < n; k++)
            if (rw[k] == (long)dm.dmPelsWidth && rh[k] == (long)dm.dmPelsHeight)
                break;
        if (k == n) {
            rw[n] = (long)dm.dmPelsWidth;
            rh[n] = (long)dm.dmPelsHeight;
            n++;
        }
    }
    for (k = 0; k < n; k++)                    /* largest first */
        for (j = k + 1; j < n; j++)
            if (rw[j] * rh[j] > rw[k] * rh[k]) {
                long tw = rw[k], th = rh[k];
                rw[k] = rw[j]; rh[k] = rh[j]; rw[j] = tw; rh[j] = th;
            }
    rw[n] = 640; rh[n] = 480; n++;
    for (k = 0; k < n; k++) {
        snprintf(s_res_values[k], sizeof s_res_values[k], "%ldx%ld", rw[k], rh[k]);
        snprintf(s_res_names[k], sizeof s_res_names[k], "%ld x %ld%s", rw[k], rh[k],
                 k == n - 1 ? " (original)" : "");
        s_set[S_RES].names[k] = s_res_names[k];
        s_set[S_RES].values[k] = s_res_values[k];
    }
    s_set[S_RES].count = n;
}

static void ini_path(void)
{
    const char *e = getenv("RECOMP_SETTINGS");
    if (e && *e) {
        snprintf(s_ini, sizeof s_ini, "%s", e);
    } else {
        char *slash;
        GetModuleFileNameA(NULL, s_ini, sizeof s_ini);
        slash = strrchr(s_ini, '\\');
        snprintf(slash ? slash + 1 : s_ini, sizeof s_ini - (slash ? (size_t)(slash + 1 - s_ini) : 0),
                 "recomp_settings.ini");
    }
}

/* What the environment asks for, as the value of the list; NULL: nothing. */
static const char *env_value(int i)
{
    static const struct { int set; const char *env, *off, *on; } of[] = {
        { S_DISPLAY, "RECOMP_FULLSCREEN", "windowed", "borderless" },
        { S_VSYNC, "RECOMP_NV2A_D3D11_VSYNC", "off", "on" },
        { S_SPIKES, "RECOMP_NV2A_D3D11_SPIKES", "off", "on" },
        { S_ASPECT, "RECOMP_WIDESCREEN", "4:3", "16:9" },
        { S_INCIDENT, "RECOMP_INCIDENT", "off", "on" },
        { S_AUDIO, "RECOMP_APU_GP", "off", "on" },
        { S_OVERLAY, "RECOMP_PERF_OVERLAY", "off", "on" },
        { S_AUDIO_HOST, "RECOMP_AUDIO_HOST", "off", "on" },
        { S_DEBUG_WIN, "RECOMP_DEBUG_WINDOW", "off", "on" },
        { S_PACKET_RUN, "RECOMP_PB_UPLOAD_RUN", "0", "1" },
        { S_RUN_LOG, "RECOMP_RUN_LOG", "off", "on" },
        { S_PRECACHE, "RECOMP_SHADER_PRECACHE", "off", "on" },
        { S_LOG_ALL, "RECOMP_LOG", "off", "on" },
        { S_LOG_GFX, "RECOMP_LOG_GRAPHICS", "off", "on" },
        { S_LOG_AUDIO, "RECOMP_LOG_AUDIO", "off", "on" },
        { S_LOG_SYS, "RECOMP_LOG_SYSTEM", "off", "on" },
        { S_LOG_GAME, "RECOMP_LOG_GAME", "off", "on" },
    };
    const char *e;
    size_t k;

    if (i >= S_COUNT)
        return getenv(s_tset_env[i - S_COUNT]);
    for (k = 0; k < sizeof of / sizeof of[0]; k++)
        if (of[k].set == i)
            return (e = getenv(of[k].env)) == NULL || !*e ? NULL : *e == '0' ? of[k].off : of[k].on;
    switch (i) {
    case S_API:    return getenv("RECOMP_NV2A_BACKEND");
    case S_RES:    return getenv("RECOMP_RESOLUTION");
    case S_SMOOTH: return getenv("RECOMP_PRESENT_SMOOTHING");
    case S_UPSCALE: return getenv("RECOMP_NV2A_VK_UPSCALE");
    case S_PERCENT: return getenv("RECOMP_NV2A_VK_UPSCALE_PERCENT");
    case S_ANISO:  return getenv("RECOMP_NV2A_D3D11_ANISO");
    case S_FPS:    return getenv("FZ_TIME_STEP") ? "unlocked" : NULL;
    case S_AA:
        return (e = getenv("RECOMP_NV2A_D3D11_SSAA")) != NULL ? atoi(e) >= 2 ? "ssaa2" : "off" : NULL;
    case S_TEXCACHE:
        return (e = getenv("RECOMP_NV2A_D3D11_TEX_CACHE")) == NULL ? NULL
             : atoi(e) >= 8192 ? "8192" : atoi(e) >= 4096 ? "4096" : "2048";
    case S_ATEST:
        return (e = getenv("RECOMP_NV2A_D3D11_ATEST_LOD")) == NULL ? NULL
             : _stricmp(e, "console") ? "screen" : "console";
    case S_SAMPLE:
        return (e = getenv("RECOMP_SAMPLE")) == NULL ? NULL : atoi(e) > 0 ? "on" : "off";
    case S_PIPELINE:
        return (e = getenv("RECOMP_PB_PIPELINE")) == NULL ? NULL : *e == 'a' ? "alt" : *e == '1' ? "1" : "0";
    case S_AUDIO_MIX:
        return (e = getenv("RECOMP_APU_HWMIX")) == NULL ? NULL : _stricmp(e, "fx") ? "auto" : "fx";
    case S_AUDIO_OUTPUT:
        return (e = getenv("RECOMP_AUDIO_BACKEND")) == NULL ? NULL
             : _stricmp(e, "waveout") ? "auto" : "waveout";
    }
    return NULL;
}

static int value_index(const Setting *s, const char *value)
{
    int k;
    for (k = 0; value && k < s->count; k++)
        if (!_stricmp(s->values[k], value))
            return k;
    return -1;
}

/* The saved choice, else what the environment already asks for, else the
 * default. A value the list does not have counts as none. */
static void load_settings(void)
{
    int i;
    for (i = 0; i < ALL_COUNT; i++) {
        Setting *s = setting_at(i);
        char v[MAX_PATH] = "";
        int k;
        if (s->hidden)
            continue;
        GetPrivateProfileStringA(i < S_COUNT ? "graphics" : "game", s->key, "\x01", v, sizeof v, s_ini);
        k = value_index(s, v);
        if (k < 0)
            k = value_index(s, env_value(i));
        if (k < 0)
            k = value_index(s, default_value(i));
        s->sel = k < 0 ? s->own : k;
    }
}

/* saved: the ini's, else the environment's; else what a script runs with. */
static void load_paths(int saved)
{
    int i;
    for (i = 0; i < PATH_COUNT; i++) {
        PathSetting *p = &s_paths[i];
        const char *e = getenv(p->env);
        p->first[0] = 0;
        if (e && *e)
            GetFullPathNameA(e, sizeof p->first, p->first, NULL);
        p->value[0] = 0;
        if (saved)
            GetPrivateProfileStringA("paths", p->key, "", p->value, sizeof p->value, s_ini);
        if (!p->value[0])
            snprintf(p->value, sizeof p->value, "%s", p->first);
    }
}

static void load(void)
{
    load_settings();
    load_paths(1);
    launcher_import_load(s_ini);
    launcher_pad_load(s_ini);
}

/* A path as saved: relative to the working directory when it is on the same
 * drive, so a moved or copied folder keeps working; else as it is. */
void launcher_path_for_ini(const char *v, char *out, size_t n)
{
    char cwd[MAX_PATH], full[MAX_PATH];
    size_t k;
    snprintf(out, n, "%s", v);
    if (!v[0] || !GetCurrentDirectoryA(sizeof cwd, cwd) || !GetFullPathNameA(v, sizeof full, full, NULL)
        || _strnicmp(cwd, full, 2))
        return;
    k = strlen(cwd);
    if (k && cwd[k - 1] == '\\')
        cwd[--k] = 0;
    if (!_strnicmp(full, cwd, k) && (full[k] == '\\' || !full[k])) {
        snprintf(out, n, ".%s", full + k);        /* under the working directory */
        return;
    }
    {
        /* above it: "..\" for each folder of cwd not shared with the path */
        size_t common = 0, i;
        char rel[MAX_PATH] = "";
        for (i = 0; cwd[i] && full[i] && tolower((unsigned char)cwd[i]) == tolower((unsigned char)full[i]); i++)
            if (cwd[i] == '\\')
                common = i;
        if ((!cwd[i] && full[i] == '\\') || (!cwd[i] && !full[i]))
            common = i;
        for (i = common; cwd[i]; i++)
            if (cwd[i] == '\\' && strlen(rel) + 3 < sizeof rel)
                strcat(rel, "..\\");
        snprintf(out, n, "%s%s", rel, full[common] == '\\' ? full + common + 1 : full + common);
    }
}

static void save_path(int i)
{
    char v[MAX_PATH];
    launcher_path_for_ini(s_paths[i].value, v, sizeof v);
    WritePrivateProfileStringA("paths", s_paths[i].key, v, s_ini);
}

static void save_setting(int i)
{
    const Setting *s = setting_at(i);
    if (!s->hidden)
        WritePrivateProfileStringA(i < S_COUNT ? "graphics" : "game", s->key, s->values[s->sel], s_ini);
}

static void save(void)
{
    int i;
    for (i = 0; i < PATH_COUNT; i++)
        save_path(i);
    for (i = 0; i < ALL_COUNT; i++)
        save_setting(i);
}

/* "Run log file": stderr to %TEMP%\<exe name>_last.log (or RECOMP_RUN_LOG_FILE),
 * the previous run's log first copied into RECOMP_RUN_LOG_KEEP (when set) as
 * <its time>.log, the newest 15 kept there. Nothing happens when stderr
 * already goes somewhere (a script's redirection), or with the setting off.
 * The settings menu starts and stops it while the title runs; started again it
 * goes on at the end of this run's file. */
enum { LOG_NONE, LOG_OPEN, LOG_STOPPED, LOG_NOT_OURS };
static int s_log_state;

static int keep_cmp(const void *a, const void *b)
{
    return strcmp((const char *)b, (const char *)a);     /* newest first */
}

static void run_log_start(void)
{
    const char *on = getenv("RECOMP_RUN_LOG"), *e;
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    char path[MAX_PATH], exe[MAX_PATH], *base, *dot;
    WIN32_FILE_ATTRIBUTE_DATA fa;

    if (s_log_state == LOG_NONE && h && h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_UNKNOWN)
        s_log_state = LOG_NOT_OURS;        /* already redirected */
    if (s_log_state == LOG_NOT_OURS)
        return;
    if (!on || *on != '1') {
        if (s_log_state == LOG_OPEN && recomp_log_to_file(NULL, 0))
            s_log_state = LOG_STOPPED;
        return;
    }
    if (s_log_state == LOG_OPEN)
        return;
    if ((e = getenv("RECOMP_RUN_LOG_FILE")) != NULL && *e) {
        snprintf(path, sizeof path, "%s", e);
    } else {
        char tmp[MAX_PATH];
        GetModuleFileNameA(NULL, exe, sizeof exe);
        base = strrchr(exe, '\\');
        base = base ? base + 1 : exe;
        if ((dot = strrchr(base, '.')) != NULL)
            *dot = 0;
        if (!GetTempPathA(sizeof tmp, tmp))
            snprintf(tmp, sizeof tmp, ".\\");
        snprintf(path, sizeof path, "%s%s_last.log", tmp, base);
    }
    e = getenv("RECOMP_RUN_LOG_KEEP");
    if (s_log_state == LOG_NONE && e && *e && GetFileAttributesExA(path, GetFileExInfoStandard, &fa) && fa.nFileSizeLow) {
        SYSTEMTIME st;
        FILETIME lt;
        char dst[MAX_PATH], pat[MAX_PATH];
        static char names[64][MAX_PATH];
        WIN32_FIND_DATAA fd;
        HANDLE fh;
        int n = 0, k;
        CreateDirectoryA(e, NULL);
        FileTimeToLocalFileTime(&fa.ftLastWriteTime, &lt);
        FileTimeToSystemTime(&lt, &st);
        snprintf(dst, sizeof dst, "%s\\%04u%02u%02u-%02u%02u%02u.log", e, st.wYear, st.wMonth, st.wDay,
                 st.wHour, st.wMinute, st.wSecond);
        CopyFileA(path, dst, FALSE);
        snprintf(pat, sizeof pat, "%s\\*.log", e);
        if ((fh = FindFirstFileA(pat, &fd)) != INVALID_HANDLE_VALUE) {
            do {
                if (n < 64)
                    snprintf(names[n++], MAX_PATH, "%s", fd.cFileName);
            } while (FindNextFileA(fh, &fd));
            FindClose(fh);
        }
        qsort(names, (size_t)n, MAX_PATH, keep_cmp);
        for (k = 15; k < n; k++) {
            snprintf(dst, sizeof dst, "%s\\%s", e, names[k]);
            DeleteFileA(dst);
        }
    }
    if (recomp_log_to_file(path, s_log_state == LOG_STOPPED)) {
        s_log_state = LOG_OPEN;
        fprintf(stderr, "  [LAUNCHER] run log %s\n", path);
    }
}

/* The variables as they were set last. Setting one again only when its value
 * is another one keeps what the title and the import page put over it. */
static struct { const char *name; char value[MAX_PATH]; } s_put[96];
static int s_put_n;
static int s_put_note;                     /* only write down what would be set */

static void put(const char *name, const char *value)
{
    int i;
    for (i = 0; i < s_put_n && strcmp(s_put[i].name, name); i++)
        ;
    if (i < s_put_n && !strcmp(s_put[i].value, value))
        return;
    if (i == s_put_n && s_put_n < (int)(sizeof s_put / sizeof s_put[0]))
        s_put[s_put_n++].name = name;
    if (i < s_put_n)
        snprintf(s_put[i].value, sizeof s_put[i].value, "%s", value);
    if (!s_put_note)
        _putenv_s(name, value);
}

static int logging_off(void)
{
    return !strcmp(s_set[S_LOG_ALL].values[s_set[S_LOG_ALL].sel], "off");
}

/* The entry the run gets: with "All logging and captures" Off, every log and
 * capture its Off one. The choices stay for when it is On again. */
static int run_sel(int i)
{
    const Setting *s = setting_at(i);
    return s->log_off && logging_off() ? s->log_off - 1 : s->sel;
}

/* Set while the settings menu applies a change (launcher_model_apply). */
static int s_applying;

/* The entry the variables get. In a run that has started, a setting that takes
 * effect at the next start keeps the one it started with: whoever reads its
 * variable again would otherwise follow it alone (the window a resolution the
 * renderer does not draw at yet). */
static int put_sel(int i)
{
    return s_applying && launcher_model_at_restart(i) ? setting_at(i)->boot : run_sel(i);
}

static const char *run_value(int i)
{
    return setting_at(i)->values[put_sel(i)];
}

static void put_flag(const char *name, int on)
{
    put(name, on ? "1" : "0");
}

/* Every setting as the variable the runtime or the title reads. */
static void put_settings(void)
{
    static char pacing[16];                /* before a frame rate took it away */
    static int pacing_known;
    const int unlocked = put_sel(S_FPS) != 0, log_all = put_sel(S_LOG_ALL) == 1;
    int i;

    if (!log_all) {
        /* The captures without a switch of their own. */
        put("RECOMP_SNAPSHOT", "");
        put("RECOMP_NV2A_D3D11_DUMP", "");
        put("RECOMP_INPUT_RECORD", "");
        put("RECOMP_AUDIO_WAV", "");
    }
    put_flag("RECOMP_LOG", log_all);
    put_flag("RECOMP_LOG_GRAPHICS", put_sel(S_LOG_GFX) == 1);
    put_flag("RECOMP_LOG_AUDIO", put_sel(S_LOG_AUDIO) == 1);
    put_flag("RECOMP_LOG_SYSTEM", put_sel(S_LOG_SYS) == 1);
    put_flag("RECOMP_LOG_GAME", put_sel(S_LOG_GAME) == 1);

    put("RECOMP_SETTINGS", s_ini);         /* the input layer reads [controller] */
    put("RECOMP_NV2A_BACKEND", run_value(S_API));
    put("RECOMP_RESOLUTION", run_value(S_RES));
    put_flag("RECOMP_WIDESCREEN", put_sel(S_ASPECT) == 1);
    put_flag("RECOMP_FULLSCREEN", put_sel(S_DISPLAY) == 1);
    put("RECOMP_NV2A_D3D11_SSAA", put_sel(S_AA) == 1 ? "2" : "1");
    put("RECOMP_PRESENT_SMOOTHING", run_value(S_SMOOTH));
    put("RECOMP_NV2A_VK_UPSCALE", run_value(S_UPSCALE));
    put("RECOMP_NV2A_VK_UPSCALE_PERCENT", run_value(S_PERCENT));
    put("RECOMP_NV2A_D3D11_ANISO", run_value(S_ANISO));
    put("RECOMP_NV2A_D3D11_ATEST_LOD", run_value(S_ATEST));
    put("RECOMP_NV2A_D3D11_TEX_CACHE", run_value(S_TEXCACHE));
    put_flag("RECOMP_NV2A_D3D11_VSYNC", put_sel(S_VSYNC) == 1);
    put_flag("RECOMP_SHADER_PRECACHE", put_sel(S_PRECACHE) == 1);
    put_flag("RECOMP_APU_GP", put_sel(S_AUDIO) == 1);
    /* Its own row is not listed with the effects off, and fx would play them. */
    put("RECOMP_APU_HWMIX", (s_applying ? s_set[S_AUDIO].boot : put_sel(S_AUDIO)) == 1 ? run_value(S_AUDIO_MIX) : "auto");
    put("RECOMP_AUDIO_BACKEND", run_value(S_AUDIO_OUTPUT));
    put_flag("RECOMP_PERF_OVERLAY", put_sel(S_OVERLAY) == 1);
    put_flag("RECOMP_NV2A_D3D11_SPIKES", put_sel(S_SPIKES) == 1);
    put_flag("RECOMP_INCIDENT", put_sel(S_INCIDENT) == 1);
    put_flag("RECOMP_SAMPLE", put_sel(S_SAMPLE) == 1);
    put_flag("RECOMP_AUDIO_HOST", put_sel(S_AUDIO_HOST) == 1);
    put_flag("RECOMP_DEBUG_WINDOW", put_sel(S_DEBUG_WIN) == 1);
    put("RECOMP_PB_PIPELINE", run_value(S_PIPELINE));
    put("RECOMP_PB_UPLOAD_RUN", run_value(S_PACKET_RUN));
    put_flag("RECOMP_RUN_LOG", put_sel(S_RUN_LOG) == 1);

    if (!pacing_known) {
        const char *e = getenv("RECOMP_FLIP_PACING");
        snprintf(pacing, sizeof pacing, "%s", e && *e ? e : "1");
        pacing_known = 1;
    }
    if (unlocked != s_unlocked || unlocked)
        put("RECOMP_FLIP_PACING", unlocked ? "0" : pacing[0] == '0' ? "1" : pacing);
    put("RECOMP_FPS_CAP", unlocked && strcmp(run_value(S_FPS), "unlocked") ? run_value(S_FPS) : "0");
    s_unlocked = unlocked;
    for (i = 0; i < s_tset_n; i++)
        put(s_tset_env[i], run_value(S_COUNT + i));
}

static void apply(void)
{
    int i;

    put_settings();
    recomp_log_reload();
    run_log_start();
    for (i = 0; i < PATH_COUNT; i++)
        if (s_paths[i].value[0])
            _putenv_s(s_paths[i].env, s_paths[i].value);
    for (i = 0; i < s_tset_n; i++)
        fprintf(stderr, "  [LAUNCHER] %s: %s (%s)\n", s_tset[i].label, run_value(S_COUNT + i), s_tset_env[i]);
    launcher_import_apply();               /* over the paths and the title's settings */
    if (!strcmp(run_value(S_API), "vk"))
        fprintf(stderr, "  [LAUNCHER] edge smoothing %s, upscaling %s\n", run_value(S_SMOOTH),
                run_value(S_UPSCALE));
    fprintf(stderr, "  [LAUNCHER] %s %s %s, %s, AA %s, anisotropic %s, %s, vsync %s (%s)\n",
            run_value(S_API), run_value(S_RES), run_value(S_ASPECT), run_value(S_DISPLAY),
            run_value(S_AA), run_value(S_ANISO),
            s_set[S_FPS].hidden ? "the title's own rate" : run_value(S_FPS), run_value(S_VSYNC), s_ini);
}

/* The logs and captures are greyed while "All logging and captures" is Off. */
static void log_switches_enable(void)
{
    int i, on = (int)SendMessageA(s_set[S_LOG_ALL].combo, CB_GETCURSEL, 0, 0) == 1;
    for (i = 0; i < ALL_COUNT; i++) {
        Setting *s = setting_at(i);
        if (s->log_off && s->combo && s->count > 1)
            EnableWindow(s->combo, on);
    }
}

#define ID_PLAY 100
#define ID_EXIT 101
#define ID_TABS 102
#define ID_WITH 103                       /* launcher_import_choice */
#define ID_BROWSE 200                     /* + the path's index */

/* The folder picker opens at the folder the box names. */
static int CALLBACK browse_init(HWND hwnd, UINT msg, LPARAM lp, LPARAM data)
{
    (void)lp;
    if (msg == BFFM_INITIALIZED && data && *(const char *)data)
        SendMessageA(hwnd, BFFM_SETSELECTIONA, TRUE, data);
    return 0;
}

/* The picker, opened at `path`; 1 when one was chosen, which is then in it. */
static int pick_path(HWND owner, char path[MAX_PATH], int folder, const char *title, const char *filter)
{
    char out[MAX_PATH];
    int ok = 0;

    if (folder) {
        BROWSEINFOA bi;
        PIDLIST_ABSOLUTE id;
        ZeroMemory(&bi, sizeof bi);
        bi.hwndOwner = owner;
        bi.lpszTitle = title;
        bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
        bi.lpfn = browse_init;
        bi.lParam = (LPARAM)path;
        if ((id = SHBrowseForFolderA(&bi)) != NULL) {
            ok = SHGetPathFromIDListA(id, out);
            CoTaskMemFree(id);
        }
    } else {
        OPENFILENAMEA of;
        snprintf(out, sizeof out, "%s", path);
        ZeroMemory(&of, sizeof of);
        of.lStructSize = sizeof of;
        of.hwndOwner = owner;
        of.lpstrFilter = filter;
        of.lpstrFile = out;
        of.nMaxFile = sizeof out;
        of.lpstrTitle = title;
        of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
        ok = GetOpenFileNameA(&of);
    }
    if (ok)
        snprintf(path, MAX_PATH, "%s", out);
    return ok;
}

void launcher_browse(HWND owner, HWND edit, int folder, const char *title, const char *filter)
{
    char path[MAX_PATH];

    GetWindowTextA(edit, path, sizeof path);
    if (pick_path(owner, path, folder, title, filter))
        SetWindowTextA(edit, path);
}

static const char s_key_files[] = "Key files (*.txt, *.bin)\0*.txt;*.bin\0All files (*.*)\0*.*\0";

static void browse(HWND owner, int i)
{
    const PathSetting *p = &s_paths[i];

    launcher_browse(owner, p->edit, p->folder, p->hint, s_key_files);
}

/* Whether the path is there and holds what it must; 0 and why if not. */
static int path_ok(const PathSetting *p, const char *v, char *msg, size_t size)
{
    DWORD a;
    char f[MAX_PATH + 32];

    if (!v[0])
        return 1;
    a = GetFileAttributesA(v);
    if (a == INVALID_FILE_ATTRIBUTES || !!(a & FILE_ATTRIBUTE_DIRECTORY) != p->folder) {
        snprintf(msg, size, "%s: %s not found:\n%s", p->label, p->folder ? "folder" : "file", v);
        return 0;
    }
    if (p->must) {
        snprintf(f, sizeof f, "%s\\%s", v, p->must);
        if (GetFileAttributesA(f) == INVALID_FILE_ATTRIBUTES) {
            snprintf(msg, size, "%s: the folder has no %s:\n%s", p->label, p->must, v);
            return 0;
        }
    }
    return 1;
}

/* The Files tab on Play: each box into its setting; 0 (and a message, the
 * tab shown) when a folder lacks the file it must hold or a path is missing. */
static int paths_take(HWND owner)
{
    int i;
    for (i = 0; i < PATH_COUNT; i++) {
        PathSetting *p = &s_paths[i];
        char v[MAX_PATH], msg[MAX_PATH + 160];
        GetWindowTextA(p->edit, v, sizeof v);
        if (!path_ok(p, v, msg, sizeof msg)) {
            MessageBoxA(owner, msg, "Settings", MB_ICONWARNING);
            return 0;
        }
        snprintf(p->value, sizeof p->value, "%s", v);
    }
    return 1;
}

/* The list pages' controls, each shown while its page's tab is selected (page
 * -1: a row that is not listed now). */
#define GFX_MAX ((S_COUNT + TITLE_SET_MAX) * 2 + HEAD_COUNT * 2 + PATH_COUNT * 4 + 3)
static HWND s_gfx_ctl[GFX_MAX];
static int s_gfx_page[GFX_MAX];
static HWND s_files_head, s_hints[PATH_COUNT];
static int s_gfx_n;
static HWND s_tabs;

/* Look: a dark band with the title on top, white pages, section headings in
 * an accent colour, and the buttons on a light band at the bottom. */
#define COL_BAND     RGB(32, 34, 40)
#define COL_BAND_SUB RGB(168, 174, 186)
#define COL_FOOT     RGB(243, 243, 243)
#define COL_RULE     RGB(222, 222, 222)
#define COL_HEAD     RGB(0, 95, 184)
static HFONT s_font_title, s_font_head;
static HBRUSH s_br_band, s_br_foot, s_br_page;
static HWND s_heads[HEAD_COUNT], s_play, s_exit, s_with_import;
static int s_head_ctl[HEAD_COUNT];        /* a heading in s_gfx_ctl; its rule is the next */
static int s_band_h, s_foot_h, s_pad, s_dpi, s_top, s_row_h, s_head_h;
static char s_title[128];

/* The pages sit in a pane between the tabs and the buttons. A screen too
 * short for the tallest page (1024x768, 800x600) gets a shorter window and
 * a pane that scrolls; each page scrolls over its own height. */
static HWND s_pane;
static int s_page_h[PAGE_COUNT], s_scroll, s_page;

static void pane_scroll_to(int pos)
{
    RECT c;
    SCROLLINFO si;
    int max;

    if (!s_pane)
        return;
    GetClientRect(s_pane, &c);
    max = s_page_h[s_page] - (c.bottom - c.top);
    if (pos > max)
        pos = max;
    if (pos < 0)
        pos = 0;
    if (pos != s_scroll) {
        ScrollWindowEx(s_pane, 0, s_scroll - pos, NULL, NULL, NULL, NULL,
                       SW_SCROLLCHILDREN | SW_INVALIDATE | SW_ERASE);
        s_scroll = pos;
    }
    si.cbSize = sizeof si;
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin = 0;
    si.nMax = s_page_h[s_page] - 1;
    si.nPage = (UINT)(c.bottom - c.top);
    si.nPos = s_scroll;
    SetScrollInfo(s_pane, SB_VERT, &si, TRUE);
}

/* A control the keyboard moved to is scrolled into sight. */
static void pane_reveal(HWND ctl)
{
    RECT c, r;

    if (!ctl || !s_pane || !IsChild(s_pane, ctl))
        return;
    GetClientRect(s_pane, &c);
    GetWindowRect(ctl, &r);
    MapWindowPoints(NULL, s_pane, (POINT *)&r, 2);
    if (r.top < s_pad / 2)
        pane_scroll_to(s_scroll + r.top - s_pad / 2);
    else if (r.bottom > c.bottom - s_pad / 2)
        pane_scroll_to(s_scroll + r.bottom - c.bottom + s_pad / 2);
}

/* A label and its list, or a heading and its rule, at row y of the page. */
static void place_pair(int ctl, int page, int y, int dy, int dy_next)
{
    int k;
    for (k = 0; k < 2; k++) {
        HWND w = s_gfx_ctl[ctl + k];
        s_gfx_page[ctl + k] = y < 0 ? -1 : page;
        if (y >= 0) {
            RECT r;
            GetWindowRect(w, &r);
            MapWindowPoints(NULL, s_pane, (POINT *)&r, 2);
            SetWindowPos(w, NULL, r.left, y - s_scroll + (k ? dy_next : dy), 0, 0,
                         SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
        ShowWindow(w, s_gfx_page[ctl + k] == s_page ? SW_SHOW : SW_HIDE);
    }
}

/* Lists the rows the choices call for; the ones below a row that comes or
 * goes move. */
static void place_rows(int always)
{
    int bottom[PAGE_COUNT], i;

    if (!layout_rows(s_top, s_row_h, s_head_h, 0, bottom) && !always)
        return;
    SendMessageA(s_pane, WM_SETREDRAW, FALSE, 0);
    for (i = 0; i < HEAD_COUNT; i++)
        place_pair(s_head_ctl[i], head_page(i), s_head_y[i], MulDiv(8, s_dpi, 96),
                   s_head_h - MulDiv(4, s_dpi, 96));
    for (i = 0; i < ALL_COUNT; i++)
        place_pair(setting_at(i)->ctl, setting_at(i)->page, setting_at(i)->y, MulDiv(8, s_dpi, 96),
                   MulDiv(3, s_dpi, 96));
    s_page_h[PAGE_VIDEO] = bottom[PAGE_VIDEO] + s_pad;
    s_page_h[PAGE_DIAG] = bottom[PAGE_DIAG] + s_pad;
    SendMessageA(s_pane, WM_SETREDRAW, TRUE, 0);
    pane_scroll_to(s_scroll);
    RedrawWindow(s_pane, NULL, NULL, RDW_ERASE | RDW_INVALIDATE | RDW_ALLCHILDREN);
}

static void show_page(int page)
{
    int i;
    pane_scroll_to(0);
    s_page = page;
    for (i = 0; i < s_gfx_n; i++)
        ShowWindow(s_gfx_ctl[i], s_gfx_page[i] == page ? SW_SHOW : SW_HIDE);
    launcher_pad_show(page == PAGE_PAD);
    pane_scroll_to(0);
}

static void paint(HWND hwnd)
{
    PAINTSTRUCT ps;
    RECT c, r;
    HDC dc = BeginPaint(hwnd, &ps);
    HGDIOBJ old;
    HPEN rule;

    GetClientRect(hwnd, &c);
    r = c;
    r.bottom = s_band_h;
    FillRect(dc, &r, s_br_band);
    SetBkMode(dc, TRANSPARENT);
    old = SelectObject(dc, s_font_title);
    SetTextColor(dc, RGB(255, 255, 255));
    r.left = s_pad;
    r.bottom = s_band_h * 62 / 100;
    DrawTextA(dc, s_title, -1, &r, DT_LEFT | DT_BOTTOM | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, (HFONT)SendMessageA(s_play, WM_GETFONT, 0, 0));
    SetTextColor(dc, COL_BAND_SUB);
    r.top = r.bottom + s_pad / 8;
    r.bottom = s_band_h;
    DrawTextA(dc, "Settings", -1, &r, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, old);

    r = c;
    r.top = c.bottom - s_foot_h;
    FillRect(dc, &r, s_br_foot);
    rule = CreatePen(PS_SOLID, 1, COL_RULE);
    old = SelectObject(dc, rule);
    MoveToEx(dc, 0, r.top, NULL);
    LineTo(dc, c.right, r.top);
    SelectObject(dc, old);
    DeleteObject(rule);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK launcher_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

static LRESULT CALLBACK pane_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    RECT c;
    int line = s_pad * 2;

    switch (msg) {
    case WM_VSCROLL:
        GetClientRect(hwnd, &c);
        switch (LOWORD(wp)) {
        case SB_LINEUP:        pane_scroll_to(s_scroll - line); break;
        case SB_LINEDOWN:      pane_scroll_to(s_scroll + line); break;
        case SB_PAGEUP:        pane_scroll_to(s_scroll - c.bottom); break;
        case SB_PAGEDOWN:      pane_scroll_to(s_scroll + c.bottom); break;
        case SB_TOP:           pane_scroll_to(0); break;
        case SB_BOTTOM:        pane_scroll_to(s_page_h[s_page]); break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION: {
            SCROLLINFO si;
            si.cbSize = sizeof si;
            si.fMask = SIF_TRACKPOS;
            GetScrollInfo(hwnd, SB_VERT, &si);
            pane_scroll_to(si.nTrackPos);
            break;
        }
        }
        return 0;
    case WM_MOUSEWHEEL:
        pane_scroll_to(s_scroll - GET_WHEEL_DELTA_WPARAM(wp) * line * 3 / WHEEL_DELTA);
        return 0;
    case WM_COMMAND:
    case WM_TIMER:
    case WM_NOTIFY:
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
        return launcher_proc(hwnd, msg, wp, lp);
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static LRESULT CALLBACK launcher_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    int i;
    switch (msg) {
    case WM_COMMAND:
        if (LOWORD(wp) == ID_PLAY || LOWORD(wp) == ID_EXIT || LOWORD(wp) == IDOK
            || LOWORD(wp) == IDCANCEL) {
            if (!launcher_import_may_leave(hwnd))
                return 0;
            s_result = LOWORD(wp) == ID_PLAY || LOWORD(wp) == IDOK;
            if (s_result && !paths_take(hwnd)) {
                TabCtrl_SetCurSel(s_tabs, PAGE_FILES);
                show_page(PAGE_FILES);
                s_result = 0;
                return 0;
            }
            if (s_result && !launcher_import_take(hwnd)) {
                s_result = 0;
                return 0;
            }
            if (s_result) {
                for (i = 0; i < ALL_COUNT; i++)
                    setting_at(i)->sel = (int)SendMessageA(setting_at(i)->combo, CB_GETCURSEL,
                                                           0, 0);
                launcher_pad_save(s_ini);
            }
            DestroyWindow(hwnd);
            return 0;
        }
        if (HIWORD(wp) == CBN_SELCHANGE) {
            for (i = 0; i < ALL_COUNT; ++i) {
                if ((HWND)lp != setting_at(i)->combo)
                    continue;
                if (i == S_PRESET) {
                    step_preset((int)SendMessageA(s_set[S_PRESET].combo, CB_GETCURSEL, 0, 0));
                } else {
                    s_keeps = 0;
                    SendMessageA(s_set[S_PRESET].combo, CB_SETCURSEL, 0, 0);
                }
                log_switches_enable();
                place_rows(0);
                return 0;
            }
        }
        if (LOWORD(wp) >= ID_BROWSE && LOWORD(wp) < ID_BROWSE + PATH_COUNT) {
            browse(hwnd, LOWORD(wp) - ID_BROWSE);
            return 0;
        }
        launcher_pad_command(hwnd, wp, lp);
        return 0;
    case WM_TIMER:
        launcher_pad_timer(hwnd, wp);
        return 0;
    case WM_NOTIFY:
        if (((LPNMHDR)lp)->idFrom == ID_TABS && ((LPNMHDR)lp)->code == TCN_SELCHANGE)
            show_page(TabCtrl_GetCurSel(s_tabs));
        return 0;
    case WM_PAINT:
        paint(hwnd);
        return 0;
    case WM_CLOSE:
        if (!launcher_import_may_leave(hwnd))
            return 0;
        s_result = 0;
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    case WM_CTLCOLORSTATIC:
        SetBkMode((HDC)wp, TRANSPARENT);
        for (i = 0; i < HEAD_COUNT; i++)
            if (s_heads[i] && (HWND)lp == s_heads[i])
                SetTextColor((HDC)wp, COL_HEAD);
        if ((HWND)lp == s_files_head)
            SetTextColor((HDC)wp, COL_HEAD);
        for (i = 0; i < PATH_COUNT; i++)
            if ((HWND)lp == s_hints[i])
                SetTextColor((HDC)wp, RGB(96, 96, 96));
        return (LRESULT)(s_with_import && (HWND)lp == s_with_import ? s_br_foot : s_br_page);
    case WM_CTLCOLORBTN:
        /* Themed buttons fill their corners with the parent's colour. */
        return (LRESULT)((HWND)lp == s_play || (HWND)lp == s_exit ? s_br_foot : s_br_page);
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

/* The message font, scaled and weighted for the title and the headings. */
static HFONT make_font(const LOGFONTA *base, int percent, int heavy)
{
    LOGFONTA lf = *base;
    lf.lfHeight = lf.lfHeight * percent / 100;
    if (heavy && !_stricmp(lf.lfFaceName, "Segoe UI"))
        snprintf(lf.lfFaceName, sizeof lf.lfFaceName, "Segoe UI Semibold");
    else if (heavy)
        lf.lfWeight = FW_BOLD;
    lf.lfQuality = CLEARTYPE_QUALITY;
    return CreateFontIndirectA(&lf);
}

static int show(const char *title)
{
    WNDCLASSA wc;
    HWND hwnd;
    HFONT font;
    MSG m;
    NONCLIENTMETRICSA ncm;
    RECT r;
    int dpi = 96, i, k, y, lw, cw, pad, rh, hh, w, h, th, top, page_w, page_h, bw, bh, com;
    int pane_y, pane_h, full_h, wy;
    RECT wa;
    HDC dc = GetDC(NULL);
    char caption[256];
    INITCOMMONCONTROLSEX icc;

    if (dc) {
        dpi = GetDeviceCaps(dc, LOGPIXELSY);
        ReleaseDC(NULL, dc);
    }
    icc.dwSize = sizeof icc;
    icc.dwICC = ICC_TAB_CLASSES | ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);
    com = SUCCEEDED(CoInitializeEx(NULL, COINIT_APARTMENTTHREADED));   /* the folder picker */
    s_dpi = dpi;
    s_pad = pad = MulDiv(18, dpi, 96);
    s_row_h = rh = MulDiv(32, dpi, 96);        /* a setting's row */
    s_head_h = hh = MulDiv(34, dpi, 96);       /* a section heading's row */
    lw = MulDiv(170, dpi, 96); cw = MulDiv(300, dpi, 96);
    th = MulDiv(30, dpi, 96);                  /* the tab strip */
    bw = MulDiv(104, dpi, 96); bh = MulDiv(30, dpi, 96);
    s_band_h = MulDiv(72, dpi, 96);
    s_foot_h = bh + pad * 2 - MulDiv(6, dpi, 96);
    page_w = MulDiv(640, dpi, 96);
    if (page_w < lw + cw + pad * 2)
        page_w = lw + cw + pad * 2;
    page_h = launcher_pad_height(page_w, dpi);
    {
        /* the tallest page, the list pages with every row they can have */
        int bottom[PAGE_COUNT], p;
        s_top = top = pad / 2;                 /* a page's first row, in the pane */
        layout_rows(top, rh, hh, 1, bottom);
        bottom[PAGE_FILES] = top + hh + PATH_COUNT * rh * 2;     /* a path's row and its hint */
        bottom[PAGE_PAD] = top + page_h;
        if (launcher_import_on())
            bottom[PAGE_IMPORT] = top + launcher_import_height(dpi);
        for (p = 0; p < PAGE_COUNT; p++) {
            if (page_h < bottom[p] - top)
                page_h = bottom[p] - top;
            s_page_h[p] = bottom[p] + pad;
        }
    }
    pane_y = s_band_h + pad + th;
    full_h = top + page_h + pad;
    ZeroMemory(&ncm, sizeof ncm);
    ncm.cbSize = sizeof ncm;
    SystemParametersInfoA(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0);
    ncm.lfMessageFont.lfQuality = CLEARTYPE_QUALITY;
    font = CreateFontIndirectA(&ncm.lfMessageFont);
    s_font_title = make_font(&ncm.lfMessageFont, 190, 1);
    s_font_head = make_font(&ncm.lfMessageFont, 110, 1);
    s_br_band = CreateSolidBrush(COL_BAND);
    s_br_foot = CreateSolidBrush(COL_FOOT);
    s_br_page = GetSysColorBrush(COLOR_WINDOW);
    snprintf(s_title, sizeof s_title, "%s", title ? title : "Recomp");

    ZeroMemory(&wc, sizeof wc);
    wc.lpfnWndProc = launcher_proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = s_br_page;
    wc.hIcon = LoadIcon(GetModuleHandleA(NULL), MAKEINTRESOURCE(1));
    wc.lpszClassName = "RecompLauncher";
    RegisterClassA(&wc);
    wc.lpfnWndProc = pane_proc;
    wc.hIcon = NULL;
    wc.lpszClassName = "RecompLauncherPane";
    RegisterClassA(&wc);

    /* As tall as the pages need, but no taller than the work area (the
     * screen less the taskbar): then the pane scrolls. */
    if (!SystemParametersInfoA(SPI_GETWORKAREA, 0, &wa, 0)) {
        wa.left = wa.top = 0;
        wa.right = GetSystemMetrics(SM_CXSCREEN);
        wa.bottom = GetSystemMetrics(SM_CYSCREEN);
    }
    w = pad * 2 + page_w;
    r.left = 0; r.top = 0; r.right = w; r.bottom = 0;
    AdjustWindowRect(&r, WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
    pane_h = (wa.bottom - wa.top) - (r.bottom - r.top) - pane_y - s_foot_h;
    if (pane_h < rh * 4)
        pane_h = rh * 4;
    if (pane_h >= full_h)
        pane_h = full_h;
    else
        w += GetSystemMetrics(SM_CXVSCROLL);
    h = pane_y + pane_h + s_foot_h;
    r.left = 0; r.top = 0; r.right = w; r.bottom = h;
    AdjustWindowRect(&r, WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
    wy = wa.top + ((wa.bottom - wa.top) - (r.bottom - r.top)) / 2;
    snprintf(caption, sizeof caption, "%s - Settings", s_title);
    hwnd = CreateWindowExA(0, "RecompLauncher", caption,
                           WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN,
                           wa.left + ((wa.right - wa.left) - (r.right - r.left)) / 2,
                           wy < wa.top ? wa.top : wy,
                           r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    if (!hwnd)
        return 1;                          /* no window: start with the settings */
    s_pane = CreateWindowExA(WS_EX_CONTROLPARENT, "RecompLauncherPane", "",
                             WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_TABSTOP
                             | (pane_h < full_h ? WS_VSCROLL : 0),
                             0, pane_y, w, pane_h, hwnd, NULL, wc.hInstance, NULL);
    if (!s_pane)
        s_pane = hwnd;
    {
        TCITEMA ti;
        s_tabs = CreateWindowA(WC_TABCONTROLA, "", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
                               pad, s_band_h + pad, page_w, th, hwnd, (HMENU)ID_TABS,
                               wc.hInstance, NULL);
        SendMessageA(s_tabs, WM_SETFONT, (WPARAM)font, TRUE);
        ZeroMemory(&ti, sizeof ti);
        ti.mask = TCIF_TEXT;
        ti.pszText = "Video and audio";
        TabCtrl_InsertItem(s_tabs, 0, &ti);
        ti.pszText = "Controller";
        TabCtrl_InsertItem(s_tabs, 1, &ti);
        ti.pszText = "Diagnostics";
        TabCtrl_InsertItem(s_tabs, 2, &ti);
        ti.pszText = "Files";
        TabCtrl_InsertItem(s_tabs, 3, &ti);
        if (launcher_import_on()) {
            ti.pszText = (char *)launcher_import_tab();
            TabCtrl_InsertItem(s_tabs, 4, &ti);
        }
        /* Just the tabs: a taller control draws an empty pane below them. */
        if (TabCtrl_GetItemRect(s_tabs, 0, &r))
            SetWindowPos(s_tabs, NULL, 0, 0, page_w, r.bottom + 1, SWP_NOMOVE | SWP_NOZORDER);
    }
    s_gfx_n = 0;
    s_scroll = s_page = 0;
    {
        /* The headings, then the settings in the pages' order (the keyboard's
         * too); place_rows puts each where it belongs. */
        int order[S_COUNT + TITLE_SET_MAX], n = setting_order(order), o;
        for (k = 0; k < HEAD_COUNT; k++) {
            HWND line;
            s_heads[k] = CreateWindowA("STATIC", k < SECTION_COUNT ? s_sections[k].title : "Game",
                                       WS_CHILD | SS_LEFT | SS_NOPREFIX,
                                       pad, 0, page_w, hh - MulDiv(12, dpi, 96), s_pane, NULL,
                                       wc.hInstance, NULL);
            SendMessageA(s_heads[k], WM_SETFONT, (WPARAM)s_font_head, TRUE);
            line = CreateWindowA("STATIC", "", WS_CHILD | SS_ETCHEDHORZ, pad, 0, page_w, 2,
                                 s_pane, NULL, wc.hInstance, NULL);
            s_head_ctl[k] = s_gfx_n;
            s_gfx_ctl[s_gfx_n++] = s_heads[k];
            s_gfx_ctl[s_gfx_n++] = line;
        }
        for (o = 0; o < n; o++) {
            Setting *s = setting_at(order[o]);
            HWND l = CreateWindowA("STATIC", s->label, WS_CHILD | SS_LEFT | SS_NOPREFIX,
                                   pad + MulDiv(10, dpi, 96), 0, lw, rh,
                                   s_pane, NULL, wc.hInstance, NULL);
            SendMessageA(l, WM_SETFONT, (WPARAM)font, TRUE);
            s->combo = CreateWindowA("COMBOBOX", "", WS_CHILD | WS_TABSTOP
                                     | WS_VSCROLL | CBS_DROPDOWNLIST,
                                     pad + page_w - cw, 0, cw,
                                     MulDiv(300, dpi, 96), s_pane, NULL, wc.hInstance, NULL);
            s->ctl = s_gfx_n;
            s_gfx_ctl[s_gfx_n++] = l;
            s_gfx_ctl[s_gfx_n++] = s->combo;
            SendMessageA(s->combo, WM_SETFONT, (WPARAM)font, TRUE);
            for (k = 0; k < s->count; k++)
                SendMessageA(s->combo, CB_ADDSTRING, 0, (LPARAM)s->names[k]);
            SendMessageA(s->combo, CB_SETCURSEL, s->sel, 0);
            if (s->count < 2)
                EnableWindow(s->combo, FALSE);
        }
        place_rows(1);
    }
    {
        /* The Files tab: a heading, then per path a label, a text box and a
         * Browse button on one row and a line of help under it. */
        int bwid = MulDiv(84, dpi, 96), ew, x0 = pad + MulDiv(10, dpi, 96);
        HWND line;
        y = top;
        s_files_head = CreateWindowA("STATIC", "Files", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
                                     pad, y + MulDiv(8, dpi, 96), page_w, hh - MulDiv(12, dpi, 96),
                                     s_pane, NULL, wc.hInstance, NULL);
        SendMessageA(s_files_head, WM_SETFONT, (WPARAM)s_font_head, TRUE);
        line = CreateWindowA("STATIC", "", WS_CHILD | WS_VISIBLE | SS_ETCHEDHORZ,
                             pad, y + hh - MulDiv(4, dpi, 96), page_w, 2, s_pane, NULL, wc.hInstance, NULL);
        s_gfx_page[s_gfx_n] = PAGE_FILES;
        s_gfx_ctl[s_gfx_n++] = s_files_head;
        s_gfx_page[s_gfx_n] = PAGE_FILES;
        s_gfx_ctl[s_gfx_n++] = line;
        y += hh;
        ew = page_w - (x0 - pad) - MulDiv(120, dpi, 96) - bwid - pad / 2;
        for (i = 0; i < PATH_COUNT; i++) {
            PathSetting *ps = &s_paths[i];
            HWND l = CreateWindowA("STATIC", ps->label, WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
                                   x0, y + MulDiv(8, dpi, 96), MulDiv(120, dpi, 96), rh,
                                   s_pane, NULL, wc.hInstance, NULL);
            ps->edit = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", ps->value,
                                       WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                       x0 + MulDiv(120, dpi, 96), y + MulDiv(3, dpi, 96), ew,
                                       rh - MulDiv(6, dpi, 96), s_pane, NULL, wc.hInstance, NULL);
            ps->browse = CreateWindowA("BUTTON", "Browse...", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                       pad + page_w - bwid, y + MulDiv(3, dpi, 96), bwid,
                                       rh - MulDiv(6, dpi, 96), s_pane, (HMENU)(INT_PTR)(ID_BROWSE + i),
                                       wc.hInstance, NULL);
            s_hints[i] = CreateWindowA("STATIC", ps->hint, WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
                                       x0 + MulDiv(120, dpi, 96), y + rh, page_w - MulDiv(130, dpi, 96),
                                       rh, s_pane, NULL, wc.hInstance, NULL);
            SendMessageA(l, WM_SETFONT, (WPARAM)font, TRUE);
            SendMessageA(ps->edit, WM_SETFONT, (WPARAM)font, TRUE);
            SendMessageA(ps->browse, WM_SETFONT, (WPARAM)font, TRUE);
            SendMessageA(s_hints[i], WM_SETFONT, (WPARAM)font, TRUE);
            s_gfx_page[s_gfx_n] = PAGE_FILES; s_gfx_ctl[s_gfx_n++] = l;
            s_gfx_page[s_gfx_n] = PAGE_FILES; s_gfx_ctl[s_gfx_n++] = ps->edit;
            s_gfx_page[s_gfx_n] = PAGE_FILES; s_gfx_ctl[s_gfx_n++] = ps->browse;
            s_gfx_page[s_gfx_n] = PAGE_FILES; s_gfx_ctl[s_gfx_n++] = s_hints[i];
            y += rh * 2;
        }
    }
    if (launcher_import_on()) {
        HWND l = launcher_import_create(s_pane, font, s_font_head, pad, top, page_w, dpi,
                                        s_paths[0].edit, s_paths[1].edit);
        if (l) {
            s_gfx_page[s_gfx_n] = PAGE_IMPORT;
            s_gfx_ctl[s_gfx_n++] = l;
        }
    }
    log_switches_enable();
    launcher_pad_create(s_pane, font, pad, top, page_w, dpi);
    show_page(0);
    {
        int by = h - s_foot_h + (s_foot_h - bh) / 2;
        s_with_import = launcher_import_choice(hwnd, font, pad, by, w - pad * 3 - bw * 2, bh, ID_WITH);
        s_play = CreateWindowA("BUTTON", "Play", WS_CHILD | WS_VISIBLE | WS_TABSTOP
                               | BS_DEFPUSHBUTTON, w - pad - bw * 2 - pad / 2, by, bw, bh,
                               hwnd, (HMENU)ID_PLAY, wc.hInstance, NULL);
        s_exit = CreateWindowA("BUTTON", "Exit", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                               w - pad - bw, by, bw, bh, hwnd, (HMENU)ID_EXIT,
                               wc.hInstance, NULL);
        SendMessageA(s_play, WM_SETFONT, (WPARAM)font, TRUE);
        SendMessageA(s_exit, WM_SETFONT, (WPARAM)font, TRUE);
        SetFocus(s_play);
    }
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    s_result = 0;
    while (GetMessageA(&m, NULL, 0, 0) > 0) {
        if (m.message == WM_MOUSEWHEEL && s_pane != hwnd) {
            POINT pt;
            HWND at;
            char cls[16];
            pt.x = (short)LOWORD(m.lParam);
            pt.y = (short)HIWORD(m.lParam);
            at = WindowFromPoint(pt);
            if (at && (at == s_pane || IsChild(s_pane, at))
                && !(GetClassNameA(at, cls, sizeof cls) && !_stricmp(cls, "ListBox"))) {
                SendMessageA(s_pane, WM_MOUSEWHEEL, m.wParam, m.lParam);
                continue;
            }
        }
        if (!IsDialogMessageA(hwnd, &m)) {
            TranslateMessage(&m);
            DispatchMessageA(&m);
        }
        if (m.message == WM_KEYDOWN && s_pane != hwnd)
            pane_reveal(GetFocus());
    }
    launcher_import_close();
    s_pane = NULL;
    for (i = 0; i < ALL_COUNT; i++)
        setting_at(i)->combo = NULL;       /* gone: from here on sel is the choice */
    DeleteObject(font);
    DeleteObject(s_font_title);
    DeleteObject(s_font_head);
    DeleteObject(s_br_band);
    DeleteObject(s_br_foot);
    UnregisterClassA("RecompLauncher", wc.hInstance);
    UnregisterClassA("RecompLauncherPane", wc.hInstance);
    if (com)
        CoUninitialize();
    return s_result;
}

static WCHAR *s_first_env;                 /* the environment block at the start */
static int s_ran, s_skipped, s_loaded;

static void keep_first_env(void)
{
    WCHAR *e = GetEnvironmentStringsW(), *p;
    size_t n;

    if (!e)
        return;
    for (p = e; *p; p += wcslen(p) + 1)
        ;
    n = (size_t)(p - e) + 1;
    if ((s_first_env = (WCHAR *)malloc(n * sizeof *s_first_env)) != NULL)
        memcpy(s_first_env, e, n * sizeof *s_first_env);
    FreeEnvironmentStringsW(e);
}

/* The lists that depend on the host; 1 when Direct3D 11 is there. */
static int fill_lists(void)
{
    HMODULE d3d11 = LoadLibraryA("d3d11.dll");
    HMODULE vulkan = LoadLibraryA("vulkan-1.dll");      /* the graphics driver installs it */

    fill_resolutions();
    fill_backends(d3d11 != NULL, vulkan != NULL);
    if (vulkan)
        FreeLibrary(vulkan);
    if (d3d11)
        FreeLibrary(d3d11);
    return d3d11 != NULL;
}

static void note_boot(void)
{
    int i;
    for (i = 0; i < ALL_COUNT; i++)
        setting_at(i)->boot = run_sel(i);
    for (i = 0; i < PATH_COUNT; i++)
        snprintf(s_paths[i].boot, sizeof s_paths[i].boot, "%s", s_paths[i].value);
    s_loaded = 1;
}

/* Started again from the settings menu: the program before this one has the
 * saves, the log and the screen until it is gone. */
static void wait_for_the_one_before(void)
{
    const char *e = getenv("RECOMP_RESTART_PID");
    HANDLE h;

    if (!e || !*e)
        return;
    if ((h = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)strtoul(e, NULL, 10))) != NULL) {
        WaitForSingleObject(h, 15000);
        CloseHandle(h);
    }
    _putenv_s("RECOMP_RESTART_PID", "");
}

int recomp_launcher_run(const char *title)
{
    const char *skip = getenv("RECOMP_LAUNCHER");
    const int saved = skip && !_stricmp(skip, "saved");

    wait_for_the_one_before();
    keep_first_env();
    s_ran = 1;
    if (skip && *skip == '0') {
        /* Scripts and tests set the variables themselves (RECOMP_RUN_LOG=1
         * included: the run log as the window would start it). */
        const char *ts = getenv("RECOMP_FLIP_PACING");
        s_unlocked = ts && *ts == '0';
        s_skipped = 1;
        run_log_start();
        return 1;
    }
    SetProcessDPIAware();
    ini_path();
    {
        const int have_d3d11 = fill_lists();
        load();
        if (!have_d3d11 && !s_set[S_PRESET].hidden && GetFileAttributesA(s_ini) == INVALID_FILE_ATTRIBUTES)
            s_set[S_PRESET].sel = 1;        /* an old PC's first start */
    }
    select_preset(s_set[S_PRESET].sel);
    if (!saved) {
        if (!show(title))
            return 0;
        save();
    }
    apply();
    note_boot();
    return 1;
}

int recomp_launcher_unlocked(void)
{
    return s_unlocked;
}

/* The first environment with RECOMP_LAUNCHER=saved and this process's id. */
static WCHAR *restart_env(void)
{
    static const WCHAR *const ours[] = { L"RECOMP_LAUNCHER=", L"RECOMP_RESTART_PID=" };
    const WCHAR *p;
    WCHAR *out, *q;
    size_t n = 0;
    int k;

    if (!s_first_env)
        return NULL;
    for (p = s_first_env; *p; p += wcslen(p) + 1)
        n += wcslen(p) + 1;
    if ((out = (WCHAR *)malloc((n + 80) * sizeof *out)) == NULL)
        return NULL;
    q = out;
    for (p = s_first_env; *p; p += wcslen(p) + 1) {
        for (k = 0; k < 2 && _wcsnicmp(p, ours[k], wcslen(ours[k])); k++)
            ;
        if (k < 2)
            continue;
        wcscpy(q, p);
        q += wcslen(q) + 1;
    }
    q += swprintf(q, 40, L"RECOMP_LAUNCHER=saved") + 1;
    q += swprintf(q, 40, L"RECOMP_RESTART_PID=%lu", GetCurrentProcessId()) + 1;
    *q = 0;
    return out;
}

void recomp_launcher_restart(void)
{
    WCHAR exe[MAX_PATH], *line = _wcsdup(GetCommandLineW()), *env = restart_env();
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    int ok;

    ZeroMemory(&si, sizeof si);
    ZeroMemory(&pi, sizeof pi);
    si.cb = sizeof si;
    ok = env && line && GetModuleFileNameW(NULL, exe, MAX_PATH)
      && CreateProcessW(exe, line, NULL, NULL, FALSE, CREATE_UNICODE_ENVIRONMENT, env, NULL, &si, &pi);
    free(env);
    free(line);
    if (!ok) {
        fprintf(stderr, "  [LAUNCHER] cannot start again (error %lu)\n", GetLastError());
        return;
    }
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    fprintf(stderr, "  [LAUNCHER] starting again with the saved settings\n");
    xbox_cache_leave();
    recomp_exit_hook_run("restart");
    fflush(stderr);
    /* As when the window is closed (fb_present.c): the title's threads run on. */
    TerminateProcess(GetCurrentProcess(), 0);
}

/* ---- the settings while the title runs (launcher_model.h) ---------------- */

int launcher_model_ready(void)
{
    if (!s_ran)
        return 0;
    launcher_model_look();
    if (!s_loaded) {
        /* No window: a script set the variables, and the saved settings are
         * not what runs. What it left out is what the runtime does by itself
         * (Setting.own). */
        int i;
        ini_path();
        fill_lists();
        for (i = 0; i < ALL_COUNT; i++) {
            Setting *s = setting_at(i);
            const char *e = i == S_FPS ? s_unlocked ? "unlocked" : "30" : env_value(i);
            int k = value_index(s, e);
            if (i == S_FPS && s_unlocked && value_index(s, getenv("RECOMP_FPS_CAP")) > 0)
                k = value_index(s, getenv("RECOMP_FPS_CAP"));
            if (!s->hidden)
                s->sel = k < 0 ? s->own : k;
        }
        load_paths(0);
        s_put_note = 1;
        put_settings();
        s_put_note = 0;
        note_boot();
    }
    launcher_pad_model_load(s_ini);
    return 1;
}

/* The page of the menu a setting is on. */
static int menu_page(int i)
{
    const Setting *s = setting_at(i);

    if (i >= S_COUNT) {
        if (s->menu)
            return s->menu - 1;
        if (!s->before)
            return s->page == PAGE_DIAG ? MODEL_DIAG : MODEL_GRAPHICS;
        i = s->before - 1;
    }
    switch (i) {
    case S_PRESET: case S_TEXCACHE: case S_PRECACHE: case S_PIPELINE: case S_PACKET_RUN:
        return MODEL_SYSTEM;
    case S_AUDIO: case S_AUDIO_MIX: case S_AUDIO_OUTPUT:
        return MODEL_AUDIO;
    }
    return s_set[i].page == PAGE_DIAG ? MODEL_DIAG : MODEL_GRAPHICS;
}

int launcher_model_rows(int page, int *ids, int max)
{
    int order[S_COUNT + TITLE_SET_MAX], n = setting_order(order), k, rows = 0;
    for (k = 0; k < n && rows < max; k++)
        if (!setting_at(order[k])->hidden && menu_page(order[k]) == page)
            ids[rows++] = order[k];
    return rows;
}

const char *launcher_model_label(int id) { return setting_at(id)->label; }
const char *launcher_model_key(int id) { return setting_at(id)->key; }
int launcher_model_count(int id) { return setting_at(id)->count; }
int launcher_model_sel(int id) { return setting_at(id)->sel; }

const char *launcher_model_name(int id, int value)
{
    const Setting *s = setting_at(id);
    return value >= 0 && value < s->count ? s->names[value] : "";
}

const char *launcher_model_instead(int id, const char **why)
{
    const Setting *api = &s_set[S_API];

    if (id != S_TEXCACHE || strcmp(api->values[api->sel], "vk"))
        return NULL;
    *why = "Vulkan keeps every texture the game uses: there is no limit to choose.";
    return "No limit";
}

/* The graphics device has to be made for DLSS (nv2a_vk.c wants_dlss); from FSR to none and
 * back it is the same one. */
static int dlss_waits(void)
{
    const Setting *s = &s_set[S_UPSCALE];

    return !strcmp(s->values[s->sel], "dlss") && strcmp(s->values[s->boot], "dlss");
}

int launcher_model_look(void)
{
    static const char name[] = "RECOMP_NV2A_VK_UPSCALE";
    Setting *s = &s_set[S_UPSCALE];
    char e[16];                             /* the renderer's thread sets it */
    size_t size;
    int i, is, moved;

    if (getenv_s(&size, e, sizeof e, name) || !size)
        return 0;
    is = value_index(s, e);
    for (i = 0; i < s_put_n && strcmp(s_put[i].name, name); i++)
        ;
    if (!s_loaded || i == s_put_n || is < 0 || !strcmp(s_put[i].value, e))
        return 0;
    moved = value_index(s, s_put[i].value) == s->sel;       /* else another is chosen already */
    snprintf(s_put[i].value, sizeof s_put[i].value, "%s", e);
    if (moved)
        s->sel = is;
    return moved;
}

int launcher_model_blocked_by(int id)
{
    const Setting *s = setting_at(id);
    int n;

    /* The scene has one sample while it is made larger (nv2a_vk.c samples_wanted). */
    if (id == S_AA && setting_listed(S_UPSCALE)
        && (dlss_waits() ? s_set[S_UPSCALE].boot : s_set[S_UPSCALE].sel) > 0)
        return S_UPSCALE;

    if (s->log_off && logging_off())
        return S_LOG_ALL;
    if (setting_listed(id))
        return -1;
    /* the first one on the way up that does not hold what is asked for */
    for (n = 0; n < ALL_COUNT && s->on; n++) {
        const Setting *o = setting_at(s->on - 1);
        if (!one_of(s->on_value, o->values[o->sel]))
            return s->on - 1;
        s = o;
    }
    return -1;
}

int launcher_model_enabled(int id)
{
    return setting_at(id)->count > 1 && launcher_model_blocked_by(id) < 0;
}

int launcher_model_at_restart(int id)
{
    const char *live = id < S_COUNT ? s_live[id] : setting_at(id)->live;
    const Setting *api = &s_set[S_API];
    /* The title loads the DSP's program at its start, into a DSP that runs:
     * one that did can be switched off and on again. */
    if (id == S_AUDIO)
        return s_set[S_AUDIO].boot != 1;
    if (id == S_UPSCALE && dlss_waits())
        return 1;
    return !live || (*live != '*' && !one_of(live, api->values[api->boot]));
}

int launcher_model_waits(int id)
{
    return launcher_model_at_restart(id) && setting_listed(id) && run_sel(id) != setting_at(id)->boot;
}

/* The preset the choices make: the one all of whose values are chosen. */
static int preset_now(void)
{
    int p, i;
    for (p = 2; p > 0; p--) {
        for (i = 1; i < ALL_COUNT; i++) {
            const Setting *s = setting_at(i);
            const char *v = p == 2 ? i < S_COUNT ? s_high[i] : s->high : i < S_COUNT ? s_low_pc[i] : s->low_pc;
            if (p == 1 && !v)
                v = s->values[s->log_off ? s->log_off - 1 : s->own];
            if (v && !s->hidden && value_index(s, v) >= 0 && value_index(s, v) != s->sel)
                break;
        }
        if (i == ALL_COUNT)
            return p;
    }
    return 0;
}

void launcher_model_choose(int id, int value)
{
    int i;

    if (value < 0 || value >= setting_at(id)->count || setting_at(id)->hidden)
        return;
    setting_at(id)->sel = value;
    if (id == S_PRESET) {
        step_preset(value);
        for (i = 0; i < ALL_COUNT; i++)
            save_setting(i);
    } else {
        s_keeps = 0;
        s_set[S_PRESET].sel = preset_now();
        save_setting(id);
    }
    save_setting(S_PRESET);
}

void launcher_model_default(int page)
{
    int ids[S_COUNT + TITLE_SET_MAX], n = launcher_model_rows(page, ids, S_COUNT + TITLE_SET_MAX), k;

    for (k = 0; k < n; k++) {
        Setting *s = setting_at(ids[k]);
        const int v = value_index(s, default_value(ids[k]));
        s->sel = v < 0 ? s->own : v;
        save_setting(ids[k]);
    }
    s_keeps = 0;
    s_set[S_PRESET].sel = preset_now();    /* what it is with the other pages' */
    save_setting(S_PRESET);
}

void launcher_model_apply(void)
{
    s_applying = 1;
    put_settings();
    s_applying = 0;
    recomp_log_reload();
    run_log_start();
    recomp_settings_changed();
}

int launcher_model_pending(char *text, size_t size)
{
    int i, n = 0;
    size_t at = 0;

    if (size)
        text[0] = 0;
    for (i = 0; i < ALL_COUNT + PATH_COUNT; i++) {
        const int path = i - ALL_COUNT;
        if (path < 0 ? !launcher_model_waits(i) : !launcher_path_waits(path))
            continue;
        if (at < size)
            at += (size_t)snprintf(text + at, size - at, "%s%s", n ? ", " : "",
                                   path < 0 ? setting_at(i)->label : s_paths[path].label);
        n++;
    }
    {
        int on, waits;
        const char *import = launcher_import_model(&on, &waits);
        if (import && waits) {
            if (at < size)
                snprintf(text + at, size - at, "%s%s", n ? ", " : "", import);
            n++;
        }
    }
    return n;
}

int launcher_path_count(void) { return PATH_COUNT; }
const char *launcher_path_label(int i) { return s_paths[i].label; }
const char *launcher_path_hint(int i) { return s_paths[i].hint; }
const char *launcher_path_value(int i) { return s_paths[i].value; }
int launcher_path_waits(int i) { return _stricmp(s_paths[i].value, s_paths[i].boot) != 0; }

int launcher_path_browse(int i, void *owner, char *path, size_t size)
{
    char v[MAX_PATH];
    int ok;
    const int com = SUCCEEDED(CoInitializeEx(NULL, COINIT_APARTMENTTHREADED));

    snprintf(v, sizeof v, "%s", path);
    ok = pick_path((HWND)owner, v, s_paths[i].folder, s_paths[i].hint, s_key_files);
    if (ok)
        snprintf(path, size, "%s", v);
    if (com)
        CoUninitialize();
    return ok;
}

int launcher_path_set(int i, const char *path, char *error, size_t size)
{
    if (!path_ok(&s_paths[i], path, error, size))
        return 0;
    snprintf(s_paths[i].value, sizeof s_paths[i].value, "%s", path);
    save_path(i);
    return 1;
}

void launcher_path_defaults(void)
{
    int i;
    for (i = 0; i < PATH_COUNT; i++) {
        snprintf(s_paths[i].value, sizeof s_paths[i].value, "%s", s_paths[i].first);
        WritePrivateProfileStringA("paths", s_paths[i].key, "", s_ini);
    }
}
