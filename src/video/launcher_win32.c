/*
 * Settings window shown before a title starts (launcher.h).
 *
 * A Win32 window with visual styles, the title on a dark band, and three
 * tabs: Video and audio, one label and one drop-down list (CBS_DROPDOWNLIST)
 * per setting under section headings; Controller (launcher_pad_win32.c); and
 * Diagnostics, the same kind of lists for logging, profiling and debugging
 * aids (the runtime's, then the title's own under "Game").
 * Play and Exit buttons on a band below. The settings are read from and saved to an
 * ini file ([graphics] and [controller] sections); the graphics ones are
 * applied as environment variables through _putenv_s, which updates both the
 * CRT's copy that getenv reads and the process environment, and the input
 * layer reads [controller] from the file named by RECOMP_SETTINGS.
 */
#include "launcher.h"
#include "launcher_pad.h"

#include <windows.h>
#include <commctrl.h>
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
} Setting;

enum { PAGE_VIDEO, PAGE_PAD, PAGE_DIAG, PAGE_COUNT };

/* Visual styles (Common Controls 6): without them every control is drawn
 * the Windows 95 way. */
#if defined(_MSC_VER)
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls'" \
                        " version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df'" \
                        " language='*'\"")
#endif

enum { S_API, S_RES, S_ASPECT, S_DISPLAY, S_AA, S_ANISO, S_ATEST, S_SNAP, S_FPS, S_VSYNC, S_AUDIO,
       S_OVERLAY, S_SPIKES, S_INCIDENT, S_SAMPLE, S_AUDIO_HOST, S_DEBUG_WIN, S_PIPELINE, S_COUNT };

/* The pages' sections: a heading above the setting it names. */
static const struct { int first; const char *title; } s_sections[] = {
    { S_API, "Display" }, { S_AA, "Image quality" }, { S_FPS, "Timing" },
    { S_AUDIO, "Audio" }, { S_OVERLAY, "Logging and profiling" }, { S_PIPELINE, "Experiments" },
};
#define SECTION_COUNT ((int)(sizeof s_sections / sizeof s_sections[0]))

static Setting s_set[S_COUNT] = {
    { "Graphics API", "api", { "Direct3D 11" }, { "d3d11" }, 1, 0, NULL },
    { "Resolution", "resolution", { 0 }, { 0 }, 0, 0, NULL },
    /* 16:9 tells the title the console is set to widescreen (its EEPROM video
     * setting), so a title that supports it draws a 16:9 picture, which the
     * window then shows at 16:9. A title without widescreen support keeps
     * drawing 4:3 and is shown stretched. */
    { "Aspect ratio", "aspect", { "4:3 (original)", "16:9 widescreen (titles that support it)" },
      { "4:3", "16:9" }, 2, 0, NULL },
    { "Display mode", "display", { "Windowed", "Fullscreen (borderless)" },
      { "windowed", "borderless" }, 2, 0, NULL },
    { "Anti-aliasing", "antialiasing", { "Off", "SSAA 4x (2x2 supersampling)" },
      { "off", "ssaa2" }, 2, 0, NULL },
    { "Anisotropic filtering", "anisotropic", { "Off", "2x", "4x", "8x", "16x" },
      { "0", "2", "4", "8", "16" }, 5, 0, NULL },
    /* RECOMP_NV2A_D3D11_ATEST_LOD: the mip level of alpha-tested textures
     * (fences, crowds, road markings) per screen pixel, or as coarse as the
     * console's 480-line picture (steadier fine wires, but distant cut-outs
     * look unloaded at high resolutions). */
    { "Cut-out textures", "atest_lod",
      { "Sharp (screen resolution)", "Console (480-line, steadier fences)" },
      { "screen", "console" }, 2, 0, NULL },
    /* RECOMP_NV2A_D3D11_QUAD_EDGE: 2D quads (HUD, text) sampled no nearer
     * their edges than the console's pixel centres; without it a high
     * resolution filters in the next gauge or glyph of a texture atlas
     * along the quad's edge (a thin line beside the gauge or text). */
    { "HUD and text edges", "hud_edges",
      { "Clean (as on the console)", "Unclamped (may show thin lines)" },
      { "on", "off" }, 2, 0, NULL },
    { "Frame rate", "framerate", { "30 FPS (original)", "Unlocked" },
      { "30", "unlocked" }, 2, 0, NULL },
    { "VSync", "vsync", { "On", "Off" }, { "on", "off" }, 2, 0, NULL },
    { "Audio effects (DSP)", "audio_dsp", { "Off (plain mix)", "On - reverb (experimental)" },
      { "off", "on" }, 2, 0, NULL },
    { "Performance overlay", "perf_overlay",
      { "Off", "On (frame time, VRAM, GPU, CPU, threads)" }, { "off", "on" }, 2, 0, NULL, PAGE_DIAG },
    /* Diagnosis: every frame over twice the average goes to the run log
     * with what the renderer did for it, and a [PERF] line of where the
     * frame time went (RECOMP_NV2A_D3D11_SPIKES). */
    { "Frame-time log", "spike_log",
      { "Off", "On (spikes and [PERF] lines in the run log)" }, { "off", "on" }, 2, 0, NULL,
      PAGE_DIAG },
    /* RECOMP_INCIDENT (recomp_incident.h): a crash, a stall, a lost GPU
     * device or F10 writes a folder of evidence (minidump, guest threads,
     * GPU targets, the last 30 s of audio) under RECOMP_INCIDENT_DIR. */
    { "Troubleshooting capture", "incidents",
      { "On (crash, stall, GPU loss, F10)", "Off" }, { "on", "off" }, 2, 0, NULL, PAGE_DIAG },
    /* RECOMP_SAMPLE (host_sampler.h): samples every host thread every 2 ms
     * (RECOMP_SAMPLE_DELAY_S / _SECS / _STACK / _OUT choose when and what).
     * It suspends the threads it samples: 1-2 % of the frame while on. */
    { "Sampling profiler", "sampler",
      { "Off", "On (costs 1-2 % while it samples)" }, { "off", "on" }, 2, 0, NULL, PAGE_DIAG },
    /* RECOMP_AUDIO_HOST: [AUDIO-HOST] lines, what the title mixed against
     * what the sound card played, and queue underruns. */
    { "Audio output log", "audio_host",
      { "Off", "On (written to the run log)" }, { "off", "on" }, 2, 0, NULL, PAGE_DIAG },
    /* RECOMP_DEBUG_WINDOW: a second window with the guest's threads and
     * the renderer's state. */
    { "Debug window", "debug_window", { "Off", "On" }, { "off", "on" }, 2, 0, NULL, PAGE_DIAG },
    /* RECOMP_PB_PIPELINE (nv2a_pb_exec.c): the pushbuffer is decoded on one
     * thread and handed to D3D11 on another; "alternate" switches every
     * second for an A/B in one run ([PIPE] lines). */
    { "Executor pipeline", "pb_pipeline",
      { "Off", "On (decode and submit on two threads)", "Alternate every second (A/B)" },
      { "0", "1", "alt" }, 3, 0, NULL, PAGE_DIAG },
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

static int add_title_setting(int page, const char *label, const char *key, const char *env,
                             const char *const *names, const char *const *values, int count)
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
    s_tset_env[s_tset_n++] = env;
    return 1;
}

int recomp_launcher_add_title_setting(const char *label, const char *key, const char *env,
                                      const char *const *names, const char *const *values,
                                      int count)
{
    return add_title_setting(PAGE_VIDEO, label, key, env, names, values, count);
}

int recomp_launcher_add_title_diagnostic(const char *label, const char *key, const char *env,
                                         const char *const *names, const char *const *values,
                                         int count)
{
    return add_title_setting(PAGE_DIAG, label, key, env, names, values, count);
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

/* The saved choice, else what the environment already asks for, else the
 * first entry (for the resolution: the desktop's own size if listed). */
static void load(void)
{
    int i, k;
    for (i = 0; i < S_COUNT; i++) {
        Setting *s = &s_set[i];
        char v[64] = "";
        GetPrivateProfileStringA("graphics", s->key, "", v, sizeof v, s_ini);
        if (!*v) {
            const char *e = NULL;
            if (i == S_RES) e = getenv("RECOMP_RESOLUTION");
            if (i == S_VSYNC && (e = getenv("RECOMP_NV2A_D3D11_VSYNC")) != NULL)
                e = *e == '0' ? "off" : "on";
            if (i == S_FPS && getenv("FZ_TIME_STEP")) e = "unlocked";
            if (i == S_SPIKES && (e = getenv("RECOMP_NV2A_D3D11_SPIKES")) != NULL)
                e = *e == '1' ? "on" : "off";
            if (i == S_ASPECT && (e = getenv("RECOMP_WIDESCREEN")) != NULL)
                e = *e == '1' ? "16:9" : "4:3";
            if (i == S_INCIDENT && (e = getenv("RECOMP_INCIDENT")) != NULL)
                e = *e == '0' ? "off" : "on";
            if (i == S_SNAP && (e = getenv("RECOMP_NV2A_D3D11_QUAD_EDGE")) != NULL)
                e = *e == '0' ? "off" : "on";
            if (i == S_ATEST && (e = getenv("RECOMP_NV2A_D3D11_ATEST_LOD")) != NULL)
                e = _stricmp(e, "console") ? "screen" : "console";
            if (i == S_OVERLAY && (e = getenv("RECOMP_PERF_OVERLAY")) != NULL)
                e = *e && *e != '0' ? "on" : "off";
            if (i == S_SAMPLE && (e = getenv("RECOMP_SAMPLE")) != NULL)
                e = atoi(e) > 0 ? "on" : "off";
            if (i == S_AUDIO_HOST && (e = getenv("RECOMP_AUDIO_HOST")) != NULL)
                e = *e && *e != '0' ? "on" : "off";
            if (i == S_DEBUG_WIN && (e = getenv("RECOMP_DEBUG_WINDOW")) != NULL)
                e = *e && *e != '0' ? "on" : "off";
            if (i == S_PIPELINE && (e = getenv("RECOMP_PB_PIPELINE")) != NULL)
                e = *e == 'a' ? "alt" : *e == '1' ? "1" : "0";
            if (i == S_RES && !e) {
                static char desk[16];
                snprintf(desk, sizeof desk, "%dx%d", GetSystemMetrics(SM_CXSCREEN),
                         GetSystemMetrics(SM_CYSCREEN));
                e = desk;
            }
            if (e)
                snprintf(v, sizeof v, "%s", e);
        }
        s->sel = 0;
        for (k = 0; k < s->count; k++)
            if (!_stricmp(s->values[k], v))
                s->sel = k;
    }
    for (i = 0; i < s_tset_n; i++) {
        Setting *s = &s_tset[i];
        char v[64] = "";
        GetPrivateProfileStringA("game", s->key, "", v, sizeof v, s_ini);
        if (!*v) {
            const char *e = getenv(s_tset_env[i]);
            if (e)
                snprintf(v, sizeof v, "%s", e);
        }
        s->sel = 0;
        for (k = 0; k < s->count; k++)
            if (!_stricmp(s->values[k], v))
                s->sel = k;
    }
    launcher_pad_load(s_ini);
}

static void save(void)
{
    int i;
    for (i = 0; i < S_COUNT; i++)
        WritePrivateProfileStringA("graphics", s_set[i].key,
                                   s_set[i].values[s_set[i].sel], s_ini);
    for (i = 0; i < s_tset_n; i++)
        WritePrivateProfileStringA("game", s_tset[i].key,
                                   s_tset[i].values[s_tset[i].sel], s_ini);
}

static void apply(void)
{
    const char *res = s_set[S_RES].values[s_set[S_RES].sel];
    int unlocked = s_set[S_FPS].sel == 1;

    _putenv_s("RECOMP_SETTINGS", s_ini);      /* the input layer reads [controller] */
    _putenv_s("RECOMP_NV2A_BACKEND", s_set[S_API].values[s_set[S_API].sel]);
    _putenv_s("RECOMP_RESOLUTION", res);
    _putenv_s("RECOMP_WIDESCREEN", s_set[S_ASPECT].sel == 1 ? "1" : "0");
    _putenv_s("RECOMP_FULLSCREEN", s_set[S_DISPLAY].sel == 1 ? "1" : "0");
    _putenv_s("RECOMP_NV2A_D3D11_SSAA", s_set[S_AA].sel == 1 ? "2" : "1");
    _putenv_s("RECOMP_NV2A_D3D11_ANISO", s_set[S_ANISO].values[s_set[S_ANISO].sel]);
    _putenv_s("RECOMP_NV2A_D3D11_ATEST_LOD", s_set[S_ATEST].values[s_set[S_ATEST].sel]);
    _putenv_s("RECOMP_NV2A_D3D11_QUAD_EDGE", s_set[S_SNAP].sel == 0 ? "1" : "0");
    _putenv_s("RECOMP_NV2A_D3D11_VSYNC", s_set[S_VSYNC].sel == 0 ? "1" : "0");
    _putenv_s("RECOMP_APU_GP", s_set[S_AUDIO].sel == 1 ? "1" : "0");
    _putenv_s("RECOMP_PERF_OVERLAY", s_set[S_OVERLAY].sel == 1 ? "1" : "0");
    _putenv_s("RECOMP_NV2A_D3D11_SPIKES", s_set[S_SPIKES].sel == 1 ? "1" : "0");
    _putenv_s("RECOMP_INCIDENT", s_set[S_INCIDENT].sel == 0 ? "1" : "0");
    _putenv_s("RECOMP_SAMPLE", s_set[S_SAMPLE].sel == 1 ? "1" : "0");
    _putenv_s("RECOMP_AUDIO_HOST", s_set[S_AUDIO_HOST].sel == 1 ? "1" : "0");
    _putenv_s("RECOMP_DEBUG_WINDOW", s_set[S_DEBUG_WIN].sel == 1 ? "1" : "0");
    _putenv_s("RECOMP_PB_PIPELINE", s_set[S_PIPELINE].values[s_set[S_PIPELINE].sel]);
    if (unlocked)
        _putenv_s("RECOMP_FLIP_PACING", "0");
    s_unlocked = unlocked;
    {
        int i;
        for (i = 0; i < s_tset_n; i++) {
            _putenv_s(s_tset_env[i], s_tset[i].values[s_tset[i].sel]);
            fprintf(stderr, "  [LAUNCHER] %s: %s (%s)\n", s_tset[i].label,
                    s_tset[i].values[s_tset[i].sel], s_tset_env[i]);
        }
    }
    fprintf(stderr, "  [LAUNCHER] %s %s %s, %s, AA %s, anisotropic %s, %s, vsync %s (%s)\n",
            s_set[S_API].values[s_set[S_API].sel], res, s_set[S_ASPECT].values[s_set[S_ASPECT].sel],
            s_set[S_DISPLAY].values[s_set[S_DISPLAY].sel], s_set[S_AA].values[s_set[S_AA].sel],
            s_set[S_ANISO].values[s_set[S_ANISO].sel], s_set[S_FPS].values[s_set[S_FPS].sel],
            s_set[S_VSYNC].values[s_set[S_VSYNC].sel], s_ini);
}

#define ID_PLAY 100
#define ID_EXIT 101
#define ID_TABS 102

/* The list pages' controls, each shown while its page's tab is selected. */
#define HEAD_COUNT (SECTION_COUNT + 2)             /* + the title's "Game" on two pages */
static HWND s_gfx_ctl[(S_COUNT + TITLE_SET_MAX) * 2 + HEAD_COUNT * 2];
static int s_gfx_page[(S_COUNT + TITLE_SET_MAX) * 2 + HEAD_COUNT * 2];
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
static HWND s_heads[HEAD_COUNT], s_play, s_exit;
static int s_band_h, s_foot_h, s_pad;
static char s_title[128];

static void show_page(int page)
{
    int i;
    for (i = 0; i < s_gfx_n; i++)
        ShowWindow(s_gfx_ctl[i], s_gfx_page[i] == page ? SW_SHOW : SW_HIDE);
    launcher_pad_show(page == PAGE_PAD);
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

static LRESULT CALLBACK launcher_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    int i;
    switch (msg) {
    case WM_COMMAND:
        if (LOWORD(wp) == ID_PLAY || LOWORD(wp) == ID_EXIT || LOWORD(wp) == IDOK
            || LOWORD(wp) == IDCANCEL) {
            s_result = LOWORD(wp) == ID_PLAY || LOWORD(wp) == IDOK;
            if (s_result) {
                for (i = 0; i < ALL_COUNT; i++)
                    setting_at(i)->sel = (int)SendMessageA(setting_at(i)->combo, CB_GETCURSEL,
                                                           0, 0);
                launcher_pad_save(s_ini);
            }
            DestroyWindow(hwnd);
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
        return (LRESULT)s_br_page;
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
    int dpi = 96, i, k, sec, y, lw, cw, pad, rh, hh, w, h, th, top, page_w, page_h, bw, bh;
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
    s_pad = pad = MulDiv(18, dpi, 96);
    rh = MulDiv(32, dpi, 96);                  /* a setting's row */
    hh = MulDiv(34, dpi, 96);                  /* a section heading's row */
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
        /* the tallest list page: its rows, its section headings, and a
         * "Game" heading where the title has settings on it */
        int ph[PAGE_COUNT] = { 0 }, game[PAGE_COUNT] = { 0 }, p;
        for (i = 0; i < ALL_COUNT; i++)
            ph[setting_at(i)->page] += rh;
        for (k = 0; k < SECTION_COUNT; k++)
            ph[s_set[s_sections[k].first].page] += hh;
        for (i = 0; i < s_tset_n; i++)
            game[s_tset[i].page] = 1;
        for (p = 0; p < PAGE_COUNT; p++)
            if (page_h < ph[p] + hh * game[p])
                page_h = ph[p] + hh * game[p];
    }
    top = s_band_h + pad + th + pad / 2;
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

    w = pad * 2 + page_w;
    h = top + page_h + pad + s_foot_h;
    r.left = 0; r.top = 0; r.right = w; r.bottom = h;
    AdjustWindowRect(&r, WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
    snprintf(caption, sizeof caption, "%s - Settings", s_title);
    hwnd = CreateWindowExA(0, "RecompLauncher", caption,
                           WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN,
                           (GetSystemMetrics(SM_CXSCREEN) - (r.right - r.left)) / 2,
                           (GetSystemMetrics(SM_CYSCREEN) - (r.bottom - r.top)) / 2,
                           r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    if (!hwnd)
        return 1;                          /* no window: start with the settings */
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
        /* Just the tabs: a taller control draws an empty pane below them. */
        if (TabCtrl_GetItemRect(s_tabs, 0, &r))
            SetWindowPos(s_tabs, NULL, 0, 0, page_w, r.bottom + 1, SWP_NOMOVE | SWP_NOZORDER);
    }
    s_gfx_n = 0;
    sec = 0;
    {
        /* The runtime's settings in order, each page's from the top, then
         * the title's, under a "Game" heading on each page that has some. */
        int py[PAGE_COUNT], game_head[PAGE_COUNT] = { 0 }, nhead = 0, p;
        for (p = 0; p < PAGE_COUNT; p++)
            py[p] = top;
        for (i = 0; i < ALL_COUNT; i++) {
            Setting *s = setting_at(i);
            const char *head = NULL;
            HWND l;
            p = s->page;
            y = py[p];
            if (sec < SECTION_COUNT && s_sections[sec].first == i)
                head = s_sections[sec++].title;
            else if (i >= S_COUNT && !game_head[p]) {
                game_head[p] = 1;
                head = "Game";
            }
            if (head && nhead < HEAD_COUNT) {
                HWND line;
                s_heads[nhead] = CreateWindowA("STATIC", head,
                                               WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
                                               pad, y + MulDiv(8, dpi, 96), page_w,
                                               hh - MulDiv(12, dpi, 96), hwnd, NULL,
                                               wc.hInstance, NULL);
                SendMessageA(s_heads[nhead], WM_SETFONT, (WPARAM)s_font_head, TRUE);
                line = CreateWindowA("STATIC", "", WS_CHILD | WS_VISIBLE | SS_ETCHEDHORZ,
                                     pad, y + hh - MulDiv(4, dpi, 96), page_w, 2,
                                     hwnd, NULL, wc.hInstance, NULL);
                s_gfx_page[s_gfx_n] = p;
                s_gfx_ctl[s_gfx_n++] = s_heads[nhead++];
                s_gfx_page[s_gfx_n] = p;
                s_gfx_ctl[s_gfx_n++] = line;
                y += hh;
            }
            l = CreateWindowA("STATIC", s->label, WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
                              pad + MulDiv(10, dpi, 96), y + MulDiv(8, dpi, 96), lw, rh,
                              hwnd, NULL, wc.hInstance, NULL);
            SendMessageA(l, WM_SETFONT, (WPARAM)font, TRUE);
            s->combo = CreateWindowA("COMBOBOX", "", WS_CHILD | WS_VISIBLE | WS_TABSTOP
                                     | WS_VSCROLL | CBS_DROPDOWNLIST,
                                     pad + page_w - cw, y + MulDiv(3, dpi, 96), cw,
                                     MulDiv(300, dpi, 96), hwnd, NULL, wc.hInstance, NULL);
            s_gfx_page[s_gfx_n] = p;
            s_gfx_ctl[s_gfx_n++] = l;
            s_gfx_page[s_gfx_n] = p;
            s_gfx_ctl[s_gfx_n++] = s->combo;
            SendMessageA(s->combo, WM_SETFONT, (WPARAM)font, TRUE);
            for (k = 0; k < s->count; k++)
                SendMessageA(s->combo, CB_ADDSTRING, 0, (LPARAM)s->names[k]);
            SendMessageA(s->combo, CB_SETCURSEL, s->sel, 0);
            if (s->count < 2)
                EnableWindow(s->combo, FALSE);
            py[p] = y + rh;
        }
    }
    launcher_pad_create(hwnd, font, pad, top, page_w, dpi);
    show_page(0);
    {
        int by = h - s_foot_h + (s_foot_h - bh) / 2;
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
        if (!IsDialogMessageA(hwnd, &m)) {
            TranslateMessage(&m);
            DispatchMessageA(&m);
        }
    }
    DeleteObject(font);
    DeleteObject(s_font_title);
    DeleteObject(s_font_head);
    DeleteObject(s_br_band);
    DeleteObject(s_br_foot);
    UnregisterClassA("RecompLauncher", wc.hInstance);
    return s_result;
}

int recomp_launcher_run(const char *title)
{
    const char *skip = getenv("RECOMP_LAUNCHER");

    if (skip && *skip == '0') {
        /* Scripts and tests set the variables themselves. */
        const char *ts = getenv("RECOMP_FLIP_PACING");
        s_unlocked = ts && *ts == '0';
        return 1;
    }
    SetProcessDPIAware();
    ini_path();
    fill_resolutions();
    load();
    if (!show(title))
        return 0;
    save();
    apply();
    return 1;
}

int recomp_launcher_unlocked(void)
{
    return s_unlocked;
}
