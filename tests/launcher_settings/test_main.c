/*
 * The settings window's rows, without a window: which settings are listed, in
 * which order and under which heading, as the choices change; and the
 * Graphics API list of this build (CMakeLists.txt builds one test per set of
 * back ends).
 */
#include "../../src/video/launcher_win32.c"
#include "nv2a_d3d9.h"
#include "../../src/nv2a_vk/host/nv2a_vk_host.h"
#include "nv2a_gl.h"

/* The Controller tab and the log are not part of this. */
void launcher_pad_load(const char *ini) { (void)ini; }
int launcher_pad_height(int width, int dpi) { (void)width; (void)dpi; return 0; }
void launcher_pad_create(HWND parent, HFONT font, int x, int y, int width, int dpi)
{ (void)parent; (void)font; (void)x; (void)y; (void)width; (void)dpi; }
void launcher_pad_show(int on) { (void)on; }
int launcher_pad_command(HWND hwnd, WPARAM wp, LPARAM lp) { (void)hwnd; (void)wp; (void)lp; return 0; }
int launcher_pad_timer(HWND hwnd, WPARAM id) { (void)hwnd; (void)id; return 0; }
void launcher_pad_save(const char *ini) { (void)ini; }
void launcher_pad_model_load(const char *ini) { (void)ini; }
void recomp_log_reload(void) {}
int recomp_log_to_file(const char *path, int append) { (void)path; (void)append; return 1; }
void recomp_exit_hook_run(const char *why) { (void)why; }
void xbox_cache_leave(void) {}

static int s_failed;
#define CHECK(c) do { if (!(c)) { s_failed++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

enum { TOP = 10, ROW = 100, HEAD = 7 };

/* The page as text, top to bottom: "# heading" and keys, one space between. */
static const char *page_text(int page, int all)
{
    static char out[2048];
    int bottom[PAGE_COUNT], y, i, rows = 0, heads = 0;

    layout_rows(TOP, ROW, HEAD, all, bottom);
    out[0] = 0;
    for (y = TOP; y < bottom[page]; ) {
        int step = 0;
        for (i = 0; i < HEAD_COUNT; i++)
            if (s_head_y[i] == y && head_page(i) == page) {
                strcat(out, "# ");
                strcat(out, i < SECTION_COUNT ? s_sections[i].title : "Game");
                strcat(out, " ");
                step = HEAD;
                heads++;
            }
        if (!step)
            for (i = 0; i < ALL_COUNT; i++)
                if (setting_at(i)->y == y && setting_at(i)->page == page) {
                    strcat(out, setting_at(i)->key);
                    strcat(out, " ");
                    step += ROW;
                    rows++;
                }
        if (step != HEAD && step != ROW) {      /* a gap, or two rows on one line */
            strcat(out, "<broken>");
            break;
        }
        y += step;
    }
    CHECK(bottom[page] == TOP + rows * ROW + heads * HEAD);
    return out;
}

/* The text from a heading to the next one. */
static const char *section_text(const char *page, const char *heading)
{
    static char out[512];
    const char *a = strstr(page, heading), *b;
    if (!a)
        return "";
    a += strlen(heading) + 1;
    b = strchr(a, '#');
    snprintf(out, sizeof out, "%.*s", (int)(b ? b - a : (long)strlen(a)), a);
    return out;
}

static void choose(const char *key, const char *value)
{
    int i = find_setting(key, 0, ALL_COUNT), k;
    CHECK(i >= 0);
    for (k = 0; i >= 0 && k < setting_at(i)->count; k++)
        if (!strcmp(setting_at(i)->values[k], value)) {
            setting_at(i)->sel = k;
            return;
        }
    CHECK(!"no such value");
}

/* The list's values for a host with and without the two libraries. */
static const char *apis(int have_d3d11, int have_vulkan)
{
    static char v[64];
    int i;

    fill_backends(have_d3d11, have_vulkan);
    for (v[0] = 0, i = 0; i < s_set[S_API].count; i++)
        strcat(strcat(v, s_set[S_API].values[i]), " ");
    return v;
}

static void api_list(void)
{
    char v[64];

#if defined(XBOXRECOMP_NV2A_GL) && defined(XBOXRECOMP_NV2A_D3D9)
    const char *with = "d3d11 d3d9 gl ", *without = "d3d9 gl ";
#elif defined(XBOXRECOMP_NV2A_GL)
    const char *with = "d3d11 gl ", *without = "gl ";
#elif defined(XBOXRECOMP_NV2A_D3D9)
    const char *with = "d3d11 d3d9 ", *without = "d3d9 ";
#else
    const char *with = "d3d11 ", *without = "d3d11 ";      /* never an empty list */
#endif
    CHECK(!strcmp(apis(0, 0), without));
    CHECK(!strcmp(apis(1, 0), with));

    /* Vulkan: after Direct3D 11, in a build and on a host that have it. */
#if defined(XBOXRECOMP_NV2A_VK)
    snprintf(v, sizeof v, "d3d11 vk %s", with + strlen("d3d11 "));
#else
    snprintf(v, sizeof v, "%s", with);
#endif
    CHECK(!strcmp(apis(1, 1), v));

    /* The Low PC preset asks for Direct3D 9 and keeps the choice without it. */
    s_set[S_API].sel = 0;
    select_low_pc();
    /* The pipeline is on in every preset and in the default; the Direct3D 9
     * and OpenGL back ends turn it off by themselves. */
    CHECK(!strcmp(s_low_pc[S_PIPELINE], "1") && !strcmp(s_high[S_PIPELINE], "1") &&
          !strcmp(s_default[S_PIPELINE], "1") && !strcmp(run_value(S_PIPELINE), "1"));
#if defined(XBOXRECOMP_NV2A_D3D9)
    CHECK(!strcmp(s_set[S_API].values[s_set[S_API].sel], "d3d9"));
#else
    CHECK(!strcmp(s_set[S_API].values[s_set[S_API].sel], "d3d11"));
#endif

    /* A left-out back end's calls: nothing registered, nothing presented. */
#if !defined(XBOXRECOMP_NV2A_GL)
    _putenv_s("RECOMP_NV2A_BACKEND", "gl");
    CHECK(!nv2a_gl_install_from_env() && !nv2a_gl_presenting());
#endif
#if !defined(XBOXRECOMP_NV2A_D3D9)
    _putenv_s("RECOMP_NV2A_BACKEND", "d3d9");
    CHECK(!nv2a_d3d9_install_from_env() && !nv2a_d3d9_presenting());
#endif
#if !defined(XBOXRECOMP_NV2A_VK)
    _putenv_s("RECOMP_NV2A_BACKEND", "vk");
    CHECK(!nv2a_vk_install_from_env() && !nv2a_vk_presenting());
#endif
}

/* Each back end's rows: only what it acts on (the RECOMP_* variables its own
 * source reads). What the title and the window do is there with all of them. */
static void backend_rows(void)
{
    static const struct { const char *api, *image, *timing, *diag, *tests; } of[] = {
        { "d3d11", "antialiasing anisotropic atest_lod tex_cache ", "framerate vsync shader_precache ",
          "perf_overlay spike_log ", "pb_pipeline pb_upload_run " },
#if defined(NV2A_VK_FSR)
        { "vk", "antialiasing edge_smoothing upscaling anisotropic ", "framerate vsync ", "",
#else
        { "vk", "antialiasing edge_smoothing anisotropic ", "framerate vsync ", "",
#endif
          "pb_pipeline pb_upload_run " },
        { "gl", "", "framerate ", "", "pb_upload_run " },
        { "d3d9", "", "framerate ", "", "pb_upload_run " },
    };
    char want[256];
    int i, k;

    fill_backends(1, 1);
    for (i = 0; i < 4; i++) {
        for (k = 0; k < s_set[S_API].count && strcmp(s_set[S_API].values[k], of[i].api); k++)
            ;
        if (k == s_set[S_API].count)
            continue;                               /* not in this build */
        s_set[S_API].sel = k;
        CHECK(!strcmp(section_text(page_text(PAGE_VIDEO, 0), "# Display"),
                      "api resolution aspect display "));
        CHECK(!strcmp(section_text(page_text(PAGE_VIDEO, 0), "# Image quality"), of[i].image));
        CHECK(!strcmp(section_text(page_text(PAGE_VIDEO, 0), "# Timing"), of[i].timing));
        snprintf(want, sizeof want, "log_all run_log log_graphics log_audio log_system log_game "
                 "%sincidents sampler audio_host debug_window ", of[i].diag);
        CHECK(!strcmp(section_text(page_text(PAGE_DIAG, 0), "# Logging and profiling"), want));
        CHECK(!strcmp(section_text(page_text(PAGE_DIAG, 0), "# Experiments"), of[i].tests));
    }
    s_set[S_API].sel = 0;

#if defined(NV2A_VK_FSR)
    CHECK(!strcmp(s_set[S_UPSCALE].values[1], "fsr") && strstr(s_set[S_UPSCALE].names[1], "3.1"));
    CHECK(!strcmp(s_set[S_UPSCALE].values[2], "fsr4") && strstr(s_set[S_UPSCALE].names[2], "4.1"));
    CHECK(s_set[S_UPSCALE].count == 3);
#endif
    CHECK(one_of("a|bc", "a") && one_of("a|bc", "bc"));
    CHECK(!one_of("a|bc", "b") && !one_of("a|bc", "c") && !one_of("ab", "a"));
}

/* Settings the title leaves out: no row, no heading of their own, the title's
 * value whatever the ini and the preset say, and the ini left alone. */
static void hidden_settings(void)
{
    char dir[MAX_PATH], v[32];

    GetTempPathA(sizeof dir, dir);
    snprintf(s_ini, sizeof s_ini, "%slauncher_settings_%lu.ini", dir, GetCurrentProcessId());
    WritePrivateProfileStringA("graphics", "framerate", "unlocked", s_ini);
    WritePrivateProfileStringA("graphics", "aspect", "16:9", s_ini);
    WritePrivateProfileStringA("graphics", "audio_dsp", "off", s_ini);

    CHECK(!recomp_launcher_hide_setting("nothing", "30"));
    CHECK(!recomp_launcher_hide_setting("framerate", "31"));
    CHECK(!recomp_launcher_hide_setting("cars", "0"));                /* the title's own */
    CHECK(strstr(page_text(PAGE_VIDEO, 0), " framerate ") != NULL);

    CHECK(recomp_launcher_hide_setting("framerate", "30"));
    CHECK(recomp_launcher_hide_setting("vsync", "on"));
    CHECK(recomp_launcher_hide_setting("shader_precache", "on"));
    CHECK(recomp_launcher_hide_setting("audio_dsp", "on"));
    load();
    CHECK(s_set[S_FPS].sel == 0 && s_set[S_ASPECT].sel == 1 && s_set[S_AUDIO].sel == 1);
    choose("engine", "0");
    CHECK(!strstr(page_text(PAGE_VIDEO, 0), "# Timing"));
    CHECK(!strstr(page_text(PAGE_VIDEO, 1), "framerate"));
    CHECK(!strcmp(section_text(page_text(PAGE_VIDEO, 0), "# Audio"),
                  "engine audio_mix distance audio_output "));       /* its engine follows it */

    select_low_pc();
    CHECK(s_set[S_FPS].sel == 0 && s_set[S_AUDIO].sel == 1 && s_set[S_ASPECT].sel == 0);
    save();
    GetPrivateProfileStringA("graphics", "framerate", "", v, sizeof v, s_ini);
    CHECK(!strcmp(v, "unlocked"));
    GetPrivateProfileStringA("graphics", "aspect", "", v, sizeof v, s_ini);
    CHECK(!strcmp(v, "4:3"));
    DeleteFileA(s_ini);
}

/* A back end the title leaves out is listed only where no other can start. */
static void hidden_backends(void)
{
    CHECK(!recomp_launcher_hide_backend("nothing") && !recomp_launcher_hide_backend(NULL));
#if defined(XBOXRECOMP_NV2A_GL)
    CHECK(strstr(apis(1, 1), "gl ") != NULL);
    CHECK(recomp_launcher_hide_backend("gl"));
    CHECK(!strstr(apis(1, 1), "gl ") && !strncmp(apis(1, 1), "d3d11 ", 6));
#if defined(XBOXRECOMP_NV2A_D3D9)
    CHECK(!strcmp(apis(0, 0), "d3d9 "));
    CHECK(recomp_launcher_hide_backend("d3d9"));
    CHECK(!strcmp(apis(0, 0), "d3d9 gl "));
#else
    CHECK(!strcmp(apis(0, 0), "gl "));
#endif
    fill_backends(1, 1);
    s_set[S_API].sel = 0;
    select_low_pc();                        /* asks for Direct3D 9: keeps the choice */
    CHECK(!strcmp(s_set[S_API].values[s_set[S_API].sel], "d3d11"));
#else
    CHECK(!recomp_launcher_hide_backend("gl"));
#endif
}

/* High quality: the picture's settings with the large texture cache, and
 * nothing of the window, the pace or the title's settings it has no value for. */
static void high_quality(void)
{
    static const char *const names[] = { "First", "Second" };
    static const char *const values[] = { "0", "1" };
    int fps, res;

    CHECK(recomp_launcher_add_title_setting("Detail", "detail", "T_DETAIL", names, values, 2));
    CHECK(recomp_launcher_add_title_setting("Other", "other", "T_OTHER", names, values, 2));
    CHECK(recomp_launcher_set_title_high("detail", "1"));
    CHECK(!recomp_launcher_set_title_high("detail", "2") && !recomp_launcher_set_title_high("none", "1"));
    fill_backends(1, 1);
    select_low_pc();
    choose("other", "1");
    s_set[S_FPS].sel = 1;
    fps = s_set[S_FPS].sel;
    res = s_set[S_RES].sel;
    CHECK(!strcmp(s_set[S_TEXCACHE].values[s_set[S_TEXCACHE].sel], "2048"));
    select_preset(0);
    CHECK(!strcmp(s_set[S_TEXCACHE].values[s_set[S_TEXCACHE].sel], "2048"));
    select_preset(2);
    CHECK(!strcmp(s_set[S_API].values[s_set[S_API].sel], "d3d11"));
    CHECK(!strcmp(s_set[S_TEXCACHE].values[s_set[S_TEXCACHE].sel], "8192"));
    CHECK(!strcmp(s_set[S_AA].values[s_set[S_AA].sel], "ssaa2"));
    CHECK(!strcmp(s_set[S_ANISO].values[s_set[S_ANISO].sel], "16"));
    CHECK(s_set[S_FPS].sel == fps && s_set[S_RES].sel == res);
    CHECK(setting_at(S_COUNT)->sel == 1 && setting_at(S_COUNT + 1)->sel == 1);
    select_preset(1);
    CHECK(!strcmp(s_set[S_TEXCACHE].values[s_set[S_TEXCACHE].sel], "2048"));
    CHECK(setting_at(S_COUNT)->sel == 0);
    s_tset_n = 0;
    memset(s_tset, 0, sizeof s_tset);
}

/* No ini and nothing in the environment: the best this host can show, and no
 * logging. A saved choice and then the environment go before that. */
static void defaults(void)
{
    static const char *const names[] = { "First", "Second" };
    static const char *const values[] = { "", "1" };
    char dir[MAX_PATH];
    int i;

    GetTempPathA(sizeof dir, dir);
    snprintf(s_ini, sizeof s_ini, "%slauncher_defaults_%lu.ini", dir, GetCurrentProcessId());
    CHECK(recomp_launcher_add_title_setting("Detail", "detail", "T_DETAIL", names, values, 2));
    CHECK(recomp_launcher_add_title_setting("Other", "other", "T_OTHER", names, values, 2));
    CHECK(recomp_launcher_set_title_default("detail", "1"));
    CHECK(!recomp_launcher_set_title_default("detail", "2") && !recomp_launcher_set_title_default("none", "1"));
    fill_resolutions();
    fill_backends(1, 1);
    _putenv_s("RECOMP_NV2A_BACKEND", "");
    load_settings();
    CHECK(!strcmp(run_value(S_API), "d3d11") && !strcmp(run_value(S_RES), desktop_size()));
    CHECK(!strcmp(run_value(S_DISPLAY), "borderless") && !strcmp(run_value(S_FPS), "unlocked"));
    CHECK(!strcmp(run_value(S_AA), "ssaa2") && !strcmp(run_value(S_ANISO), "16"));
    CHECK(s_set[S_PRESET].sel == 2 && preset_now() == 2);
    CHECK(setting_at(S_COUNT)->sel == 1 && setting_at(S_COUNT + 1)->sel == 0);
    for (i = S_RUN_LOG; i <= S_DEBUG_WIN; i++)
        CHECK(!strcmp(run_value(i), "off"));
    CHECK(!strcmp(run_value(S_LOG_ALL), "off"));

    _putenv_s("RECOMP_NV2A_D3D11_ANISO", "4");
    _putenv_s("RECOMP_NV2A_D3D11_VSYNC", "0");
    WritePrivateProfileStringA("graphics", "vsync", "on", s_ini);
    WritePrivateProfileStringA("game", "detail", "", s_ini);
    load_settings();
    CHECK(!strcmp(run_value(S_ANISO), "4") && !strcmp(run_value(S_VSYNC), "on"));
    CHECK(setting_at(S_COUNT)->sel == 0);       /* saved as empty is a choice */
    DeleteFileA(s_ini);
    _putenv_s("RECOMP_NV2A_D3D11_ANISO", "");
    _putenv_s("RECOMP_NV2A_D3D11_VSYNC", "");
    s_tset_n = 0;
    memset(s_tset, 0, sizeof s_tset);
}

/* To the right is more: "Off" stands before "On", and sizes and rates rise. What a list
 * holds without a choice is then not its first entry. */
static void test_lists_rise(void)
{
    static const struct { const char *key, *own; } of[] = {
        { "upscaling_quality", "67" }, { "vsync", "on" }, { "shader_precache", "on" },
        { "log_all", "on" }, { "run_log", "on" }, { "incidents", "on" }, { "pb_upload_run", "1" },
    };
    int i, k;

    for (i = 0; i < S_COUNT; i++) {
        const Setting *s = &s_set[i];
        for (k = 1; k < s->count; k++) {
            CHECK(strcmp(s->values[k], "off"));
            CHECK(i == S_RES || !atoi(s->values[k]) || atoi(s->values[k]) > atoi(s->values[k - 1]) || i == S_ASPECT);
        }
        CHECK(!s->log_off || !strcmp(s->values[s->log_off - 1], "off"));
    }
    for (i = 0; i < (int)(sizeof of / sizeof of[0]); i++) {
        const Setting *s = &s_set[find_setting(of[i].key, 0, S_COUNT)];
        CHECK(!strcmp(s->values[s->own], of[i].own));
    }
}

int main(void)
{
    static const char *const names[] = { "First", "Second" };
    static const char *const values[] = { "0", "1" };
    const char *audio = "# Audio";

    setvbuf(stdout, NULL, _IONBF, 0);
    test_lists_rise();
    api_list();
    backend_rows();
    high_quality();
    defaults();

    /* The runtime alone: the effects' engine only with the effects on. */
    choose("audio_dsp", "off");
    CHECK(!strcmp(section_text(page_text(PAGE_VIDEO, 0), audio), "audio_dsp audio_output "));
    choose("audio_dsp", "on");
    CHECK(!strcmp(section_text(page_text(PAGE_VIDEO, 0), audio), "audio_dsp audio_mix audio_output "));
    CHECK(!strstr(page_text(PAGE_VIDEO, 0), "# Game"));
    CHECK(!strncmp(page_text(PAGE_VIDEO, 0), "preset # Display api ", 21));

    /* A title with a sound engine of its own. */
    CHECK(recomp_launcher_add_title_setting("Cars", "cars", "T_CARS", names, values, 2));
    CHECK(recomp_launcher_add_title_setting("Distance", "distance", "T_DIST", names, values, 2));
    CHECK(recomp_launcher_add_title_setting("Engine", "engine", "T_ENGINE", names, values, 2));
    CHECK(recomp_launcher_add_title_setting("Effects", "effects", "T_FX", names, values, 2));
    CHECK(recomp_launcher_add_title_log("Sound log", "sound_log", "T_LOG", names, values, 2));
    CHECK(!strcmp(section_text(page_text(PAGE_VIDEO, 0), "# Game"), "cars distance engine effects "));

    CHECK(recomp_launcher_place_title_setting("engine", "audio_dsp"));
    CHECK(recomp_launcher_place_title_setting("effects", "audio_dsp"));
    CHECK(recomp_launcher_place_title_setting("distance", "audio_output"));
    CHECK(recomp_launcher_show_only_with("audio_dsp", "engine", "0"));
    CHECK(recomp_launcher_show_only_with("effects", "engine", "1"));
    CHECK(recomp_launcher_show_only_with("audio_host", "engine", "0"));
    CHECK(!recomp_launcher_place_title_setting("engine", "nothing"));
    CHECK(!recomp_launcher_place_title_setting("audio_dsp", "audio_output"));    /* not the title's */
    CHECK(recomp_launcher_show_only_with("effects", "engine", "2|1"));
    CHECK(!recomp_launcher_show_only_with("effects", "engine", "2"));
    CHECK(!recomp_launcher_show_only_with("effects", "effects", "1"));
    CHECK(!recomp_launcher_show_only_with("nothing", "engine", "1"));

    choose("engine", "0");
    CHECK(!strcmp(section_text(page_text(PAGE_VIDEO, 0), audio),
                  "engine audio_dsp audio_mix distance audio_output "));
    CHECK(strstr(page_text(PAGE_DIAG, 0), " audio_host ") != NULL);
    choose("audio_dsp", "off");
    CHECK(!strcmp(section_text(page_text(PAGE_VIDEO, 0), audio),
                  "engine audio_dsp distance audio_output "));

    /* The other engine: the effects' engine goes with the effects, although
     * they are on, and the choices behind the hidden rows stay. */
    choose("audio_dsp", "on");
    choose("audio_mix", "fx");
    choose("engine", "1");
    CHECK(!strcmp(section_text(page_text(PAGE_VIDEO, 0), audio),
                  "engine effects distance audio_output "));
    CHECK(!strstr(page_text(PAGE_DIAG, 0), "audio_host"));
    CHECK(s_set[S_AUDIO].sel == 1 && s_set[S_AUDIO_MIX].sel == 1);
    CHECK(!strcmp(section_text(page_text(PAGE_VIDEO, 0), "# Game"), "cars "));
    CHECK(!strcmp(section_text(page_text(PAGE_DIAG, 0), "# Game"), "sound_log "));

    /* The tallest page the window is made for has every row. */
    CHECK(!strcmp(section_text(page_text(PAGE_VIDEO, 1), audio),
                  "engine effects audio_dsp audio_mix distance audio_output "));

    /* Settings that depend on each other stay reachable. */
    CHECK(recomp_launcher_show_only_with("cars", "sound_log", "0"));
    CHECK(recomp_launcher_show_only_with("sound_log", "cars", "0"));
    CHECK(strstr(page_text(PAGE_VIDEO, 0), "# Game cars ") != NULL);

    hidden_settings();
    hidden_backends();

    printf(s_failed ? "%d checks failed\n" : "ok\n", s_failed);
    return s_failed != 0;
}
