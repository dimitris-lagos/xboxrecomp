/*
 * The settings menu over a running title (settings_menu.c) on the start
 * window's own settings (launcher_win32.c), driven by a made-up pad: pages,
 * rows that another choice makes grey, values handed over once the player
 * stops, defaults of one page, and the question about the restart.
 * With a folder as argument each page is written there as a picture.
 */
#include "../../src/video/settings_menu.c"
#include "launcher.h"
#include "recomp_settings.h"

/* Not part of this: the controller's page, the log, the cache. */
static int s_pad_value;
void launcher_pad_load(const char *ini) { (void)ini; }
int launcher_pad_height(int width, int dpi) { (void)width; (void)dpi; return 0; }
void launcher_pad_create(HWND parent, HFONT f, int x, int y, int width, int dpi)
{ (void)parent; (void)f; (void)x; (void)y; (void)width; (void)dpi; }
void launcher_pad_show(int on) { (void)on; }
int launcher_pad_command(HWND hwnd, WPARAM wp, LPARAM lp) { (void)hwnd; (void)wp; (void)lp; return 0; }
int launcher_pad_timer(HWND hwnd, WPARAM id) { (void)hwnd; (void)id; return 0; }
void launcher_pad_save(const char *ini) { (void)ini; }
void launcher_pad_model_load(const char *ini) { (void)ini; }
int launcher_pad_model_rows(void) { return 20; }
const char *launcher_pad_model_label(int row) { return row == 2 ? "A" : "Other control"; }
const char *launcher_pad_model_value(int row) { return row == 2 && s_pad_value ? "B / Circle" : "A / Cross"; }
int launcher_pad_model_enabled(int row) { return row != 0; }
void launcher_pad_model_step(int row, int by) { (void)row; s_pad_value += by; }
int launcher_pad_model_capture_row(int row) { return row >= 2 && row < 18; }
int launcher_pad_model_capture(int row) { return launcher_pad_model_capture_row(row); }
static int s_captured;
int launcher_pad_model_captured(int row) { (void)row; return s_captured; }
void launcher_pad_model_default(void) { s_pad_value = 0; }
void recomp_log_reload(void) {}
static char s_log[64];                  /* what was asked of the run log: w, a, or 0 for none */
int recomp_log_to_file(const char *path, int append)
{
    const size_t n = strlen(s_log);
    if (n + 1 < sizeof s_log)
        s_log[n] = !path ? '0' : append ? 'a' : 'w';
    return 1;
}
void recomp_exit_hook_run(const char *why) { (void)why; }
void xbox_cache_leave(void) {}

static int s_failed;
#define CHECK(c) do { if (!(c)) { s_failed++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static int pad(WORD buttons, int analog)
{
    XBOX_GAMEPAD g;
    memset(&g, 0, sizeof g);
    g.wButtons = buttons;
    if (analog >= 0)
        g.bAnalogButtons[analog] = 255;
    return settings_menu_pad(&g);
}

static void hit(WORD buttons, int analog)
{
    CHECK(pad(buttons, analog) == 1);
    pad(0, -1);
}

#define UP    hit(XBOX_GAMEPAD_DPAD_UP, -1)
#define DOWN  hit(XBOX_GAMEPAD_DPAD_DOWN, -1)
#define LEFT  hit(XBOX_GAMEPAD_DPAD_LEFT, -1)
#define RIGHT hit(XBOX_GAMEPAD_DPAD_RIGHT, -1)
#define A     hit(0, XBOX_BUTTON_A)
#define B     hit(0, XBOX_BUTTON_B)
#define X     hit(0, XBOX_BUTTON_X)
#define NEXT  hit(0, XBOX_BUTTON_RTRIGGER)

static int id_of(const char *key)
{
    int ids[ROWS_MAX], p, k, n;
    for (p = 0; p < MODEL_PAGES; p++)
        for (n = launcher_model_rows(p, ids, ROWS_MAX), k = 0; k < n; k++)
            if (!strcmp(launcher_model_key(ids[k]), key))
                return ids[k];
    printf("no setting %s\n", key);
    exit(1);
}

static const char *selected(void)
{
    int ids[ROWS_MAX];
    rows_of(s_page, ids);
    return launcher_model_key(ids[s_row[s_page]]);
}

static void to_row(const char *key)
{
    int k;
    for (k = 0; k < ROWS_MAX && strcmp(selected(), key); k++)
        DOWN;
    CHECK(!strcmp(selected(), key));
}

static const char *name_of(const char *key)
{
    return launcher_model_name(id_of(key), launcher_model_sel(id_of(key)));
}

static void write_picture(const char *dir, const char *name, int w, int h)
{
    SettingsMenuPicture p;
    BITMAPFILEHEADER f;
    BITMAPINFOHEADER b;
    char path[MAX_PATH];
    FILE *out;

    CHECK(settings_menu_picture(w, h, &p));
    CHECK(p.x >= 0 && p.y >= 0 && p.x + p.width <= w && p.y + p.height <= h);
    CHECK((p.pixels[0] >> 24) == PANEL_ALPHA && (p.pixels[0] & 0xFF) <= PANEL_ALPHA);
    if (!dir)
        return;
    memset(&f, 0, sizeof f);
    memset(&b, 0, sizeof b);
    f.bfType = 0x4D42;
    f.bfOffBits = sizeof f + sizeof b;
    b.biSize = sizeof b;
    b.biWidth = p.width;
    b.biHeight = -p.height;
    b.biPlanes = 1;
    b.biBitCount = 32;
    snprintf(path, sizeof path, "%s\\%s-%dx%d.bmp", dir, name, w, h);
    if ((out = fopen(path, "wb")) != NULL) {
        fwrite(&f, sizeof f, 1, out);
        fwrite(&b, sizeof b, 1, out);
        fwrite(p.pixels, 4, (size_t)p.width * p.height, out);
        fclose(out);
    }
}

static int env_is(const char *name, const char *value)
{
    const char *e = getenv(name);
    return e && !strcmp(e, value);
}

/* As the player does it: the row, a direction, and the wait. */
static void upscaling_to(int right, const char *word, const char *ini)
{
    char v[32];

    to_row("upscaling");
    if (right)
        RIGHT;
    else
        LEFT;
    GetPrivateProfileStringA("graphics", "upscaling", "", v, sizeof v, ini);
    CHECK(!strcmp(v, word));
    Sleep(APPLY_AFTER + 50);
    pad(0, -1);
}

/* "Upscaling" in a run with Vulkan: from the saved settings; `script`: started by a script,
 * whose variable wins over the file. */
static int upscaling(int script, const char *dir)
{
    static const char name[] = "RECOMP_NV2A_VK_UPSCALE";
    char ini[MAX_PATH], temp[MAX_PATH], v[32];
    unsigned seen = 0;
    static const char part[] = "RECOMP_NV2A_VK_UPSCALE_PERCENT";
    int row, aa, dlss, percent, res;

    setvbuf(stdout, NULL, _IONBF, 0);
    GetTempPathA(sizeof temp, temp);
    snprintf(ini, sizeof ini, "%ssettings_menu_up_%lu.ini", temp, GetCurrentProcessId());
    _putenv_s("RECOMP_SETTINGS", ini);
    WritePrivateProfileStringA("graphics", "preset", "custom", ini);
    WritePrivateProfileStringA("graphics", "api", "vk", ini);
    WritePrivateProfileStringA("graphics", "upscaling", "fsr", ini);
    WritePrivateProfileStringA("graphics", "antialiasing", "ssaa2", ini);
    if (script) {
        WritePrivateProfileStringA("graphics", "upscaling", "off", ini);
        _putenv_s("RECOMP_LAUNCHER", "0");
        _putenv_s("RECOMP_NV2A_BACKEND", "vk");
        _putenv_s(name, "fsr");
        CHECK(recomp_launcher_run("Test") == 1 && env_is(name, "fsr"));
        CHECK(settings_menu_open(1));
        CHECK(launcher_model_sel(id_of("upscaling")) == 1);
        DeleteFileA(ini);
        printf(s_failed ? "%d checks failed\n" : "ok\n", s_failed);
        return s_failed != 0;
    }
    _putenv_s("RECOMP_LAUNCHER", "saved");
    CHECK(recomp_launcher_run("Test") == 1);
    CHECK(env_is("RECOMP_NV2A_BACKEND", "vk") && env_is(name, "fsr"));
    CHECK(settings_menu_open(1));
    pad(0, -1);
    NEXT;
    row = id_of("upscaling");
    aa = id_of("antialiasing");
    percent = id_of("upscaling_quality");
    res = id_of("resolution");

    dlss = launcher_model_count(row) - 1;
    CHECK(dlss >= 2 && strstr(launcher_model_name(row, dlss), "DLSS") != NULL);
    CHECK(!strcmp(launcher_model_name(row, 0), "Off") && !strcmp(launcher_model_name(row, 1), "AMD FSR 3.1"));
    CHECK(launcher_model_sel(row) == 1 && !launcher_model_at_restart(row));
    CHECK(launcher_model_blocked_by(aa) == row);

    /* Off and on: the file and the variable, at once, and the renderer is told. */
    recomp_settings_new(&seen);
    upscaling_to(0, "off", ini);
    CHECK(env_is(name, "off") && recomp_settings_new(&seen) && launcher_model_enabled(aa));
    upscaling_to(1, "fsr", ini);
    CHECK(env_is(name, "fsr") && recomp_settings_new(&seen) && !launcher_model_enabled(aa));
    CHECK(!launcher_model_waits(row));

    /* The percentage is of the resolution, which stays the player's to choose. */
    CHECK(launcher_model_sel(percent) == 3 && launcher_model_enabled(percent));
    CHECK(env_is(part, "67") && launcher_model_enabled(res));
    launcher_model_choose(percent, 1);
    launcher_model_apply();
    CHECK(env_is(part, "50") && recomp_settings_new(&seen) && !launcher_model_waits(percent));
    CHECK(launcher_model_enabled(res));
    launcher_model_choose(row, 0);
    launcher_model_apply();
    CHECK(launcher_model_enabled(res) && launcher_model_blocked_by(percent) == row);
    launcher_model_choose(row, 1);
    launcher_model_choose(percent, 3);
    launcher_model_apply();
    CHECK(env_is(name, "fsr") && env_is(part, "67") && launcher_model_enabled(res));

    /* The renderer could not: the row says what is on, and that it is so. */
    _putenv_s(name, "off");
    pad(0, -1);
    CHECK(launcher_model_sel(row) == 0 && s_message[0] && launcher_model_enabled(aa));
    write_picture(dir, "Refused", 1920, 1080);
    pad(0, -1);
    CHECK(!launcher_model_look());
    upscaling_to(1, "fsr", ini);                    /* asked for again, told again */
    CHECK(env_is(name, "fsr") && !s_message[0]);
    write_picture(dir, "Upscaling", 1920, 1080);
    /* Another choice is on its way already: that one stays. */
    upscaling_to(0, "off", ini);
    launcher_model_choose(row, 1);
    launcher_model_apply();
    launcher_model_choose(row, 0);
    _putenv_s(name, "off");
    CHECK(!launcher_model_look() && launcher_model_sel(row) == 0);
    launcher_model_apply();
    CHECK(env_is(name, "off"));

    /* DLSS needs a device made for it: until then what the run started with. */
    launcher_model_choose(row, dlss);
    launcher_model_apply();
    CHECK(launcher_model_at_restart(row) && launcher_model_waits(row) && env_is(name, "fsr"));
    CHECK(launcher_model_blocked_by(aa) == row);
    launcher_model_choose(row, 0);
    launcher_model_apply();
    CHECK(!launcher_model_waits(row) && env_is(name, "off"));

    GetPrivateProfileStringA("graphics", "antialiasing", "", v, sizeof v, ini);
    CHECK(!strcmp(v, "ssaa2"));                     /* the choice stays while it is grey */
    DeleteFileA(ini);
    printf(s_failed ? "%d checks failed\n" : "ok\n", s_failed);
    return s_failed != 0;
}

int main(int argc, char **argv)
{
    static const char *const names[] = { "All detail levels (original)", "High detail only" };
    static const char *const values[] = { "original", "high" };
    const char *dir = argc > 1 ? argv[1] : NULL;
    char ini[MAX_PATH], temp[MAX_PATH], v[64];
    SettingsMenuPicture p;
    unsigned seen = 0, number;
    int k;

    if (dir && !strncmp(dir, "--upscaling", 11))
        return upscaling(!strcmp(dir, "--upscaling-script"), argc > 2 ? argv[2] : NULL);
    setvbuf(stdout, NULL, _IONBF, 0);
    SetStdHandle(STD_ERROR_HANDLE, NULL);           /* no script took the messages: the log is ours */
    GetTempPathA(sizeof temp, temp);
    snprintf(ini, sizeof ini, "%ssettings_menu_%lu.ini", temp, GetCurrentProcessId());
    _putenv_s("RECOMP_SETTINGS", ini);
    CHECK(!settings_menu_open(1));                  /* no title has started */
    CHECK(pad(0, XBOX_BUTTON_A) == 0 && !settings_menu_picture(640, 480, &p));

    CHECK(recomp_launcher_add_title_setting("Car models", "car_lod", "T_CAR", names, values, 2));
    CHECK(recomp_launcher_add_title_setting("Track textures", "track_tex", "T_TEX", names, values, 2));
    CHECK(recomp_launcher_set_title_live("car_lod") && !recomp_launcher_set_title_live("none"));
    CHECK(recomp_launcher_set_title_default("car_lod", "high"));
    CHECK(recomp_launcher_set_title_page("track_tex", "system"));
    CHECK(!recomp_launcher_set_title_page("track_tex", "nowhere"));

    /* Started from the saved settings, of which there are none: the defaults. */
    _putenv_s("RECOMP_LAUNCHER", "saved");
    CHECK(recomp_launcher_run("Test") == 1);
    CHECK(!strcmp(getenv("T_CAR"), "high") && !strcmp(getenv("T_TEX"), "original"));
    CHECK(!strcmp(getenv("RECOMP_NV2A_D3D11_ANISO"), "16") && !strcmp(getenv("RECOMP_LOG"), "0"));
    CHECK(recomp_launcher_unlocked());

    /* The button that opened it is still down: nothing until it is up. */
    CHECK(settings_menu_open(1) && settings_menu_is_open() && !settings_menu_open(1));
    pad(0, XBOX_BUTTON_A);
    pad(0, XBOX_BUTTON_A);
    CHECK(!strcmp(name_of("preset"), "High quality"));
    pad(0, -1);
    for (k = 0; k < PAGES; k++) {
        CHECK(s_page == k);
        write_picture(dir, s_page_name[k], 1920, 1080);
        write_picture(dir, s_page_name[k], 640, 480);
        NEXT;
    }
    CHECK(s_page == 0);

    /* Nothing new, nothing drawn; another row, another picture. */
    CHECK(settings_menu_picture(1920, 1080, &p));
    number = p.number;
    CHECK(settings_menu_picture(1920, 1080, &p) && p.number == number);
    DOWN;
    CHECK(settings_menu_picture(1920, 1080, &p) && p.number != number);

    /* A value of the title's: saved at once, handed over when the player
     * stops or moves on, and then once. */
    NEXT;
    to_row("car_lod");
    recomp_settings_new(&seen);
    LEFT;
    GetPrivateProfileStringA("game", "car_lod", "", v, sizeof v, ini);
    CHECK(!strcmp(v, "original") && !strcmp(getenv("T_CAR"), "high") && !recomp_settings_new(&seen));
    Sleep(APPLY_AFTER + 50);
    pad(0, -1);
    CHECK(!strcmp(getenv("T_CAR"), "original") && recomp_settings_new(&seen));
    pad(0, -1);
    CHECK(!recomp_settings_new(&seen));
    CHECK(!launcher_model_waits(id_of("car_lod")));
    CHECK(!strcmp(name_of("preset"), "High quality"));      /* the title gave it no value */

    /* What the title or a script put over a variable stays, if the player
     * chooses something else. */
    _putenv_s("RECOMP_FPS_CAP", "77");
    RIGHT;
    UP;
    CHECK(!strcmp(getenv("RECOMP_FPS_CAP"), "77") && !strcmp(getenv("T_CAR"), "high"));

    /* 30 frames a second and back: the hold of the flips with it. */
    launcher_model_choose(id_of("framerate"), 0);
    launcher_model_apply();
    CHECK(!strcmp(getenv("RECOMP_FLIP_PACING"), "1") && !recomp_launcher_unlocked());
    launcher_model_choose(id_of("framerate"), 1);
    launcher_model_apply();
    CHECK(!strcmp(getenv("RECOMP_FLIP_PACING"), "0") && !strcmp(getenv("RECOMP_FPS_CAP"), "60"));

    /* A back end without them: its rows are grey, cannot be selected, and are
     * said to be so. */
    k = id_of("anisotropic");
    CHECK(launcher_model_enabled(k));
    for (int a = id_of("api"), n = 0; n < launcher_model_count(a); n++)
        if (strstr(launcher_model_name(a, n), "Direct3D 9"))
            launcher_model_choose(a, n);
    CHECK(strstr(name_of("api"), "Direct3D 9") != NULL);
    CHECK(!launcher_model_enabled(k) && launcher_model_blocked_by(k) == id_of("api"));
    CHECK(!strcmp(name_of("anisotropic"), "16x"));          /* the choice stays */
    for (int n = 0; n < 40; n++) {
        DOWN;
        CHECK(strcmp(selected(), "anisotropic") && strcmp(selected(), "antialiasing"));
    }
    CHECK(launcher_model_waits(id_of("api")));
    write_picture(dir, "Grey", 1920, 1080);
    /* The run keeps what it started with where only a restart changes it. */
    snprintf(v, sizeof v, "%s", getenv("RECOMP_WIDESCREEN"));
    launcher_model_choose(id_of("aspect"), !launcher_model_sel(id_of("aspect")));
    launcher_model_apply();
    CHECK(!strcmp(getenv("RECOMP_NV2A_BACKEND"), "d3d11") && !strcmp(getenv("RECOMP_WIDESCREEN"), v));
    CHECK(launcher_model_waits(id_of("aspect")) && !launcher_model_waits(id_of("framerate")));
    launcher_model_choose(id_of("aspect"), !launcher_model_sel(id_of("aspect")));
    CHECK(!launcher_model_waits(id_of("aspect")));
    /* The effects ran at the start: off and on again at once. */
    CHECK(!launcher_model_at_restart(id_of("audio_dsp")) && launcher_model_at_restart(id_of("audio_mix")));

    /* Leaving asks about the restart: once for the same settings. */
    B;
    CHECK(settings_menu_is_open() && s_ask == ASK_RESTART && s_answer == 0);
    write_picture(dir, "Restart", 1920, 1080);
    B;
    CHECK(settings_menu_is_open() && s_ask == ASK_NOTHING);
    B;
    RIGHT;                                                  /* Later */
    CHECK(pad(0, XBOX_BUTTON_A) == 1 && !settings_menu_is_open());
    CHECK(pad(0, XBOX_BUTTON_A) == 1);                      /* still down: not for the title */
    CHECK(pad(0, -1) == 1 && pad(0, -1) == 0);
    CHECK(!settings_menu_restart_wanted());
    CHECK(settings_menu_open(0));
    pad(0, -1);
    B;
    CHECK(!settings_menu_is_open());

    /* The page's defaults, and only the page's. */
    launcher_model_choose(id_of("log_all"), 1);
    CHECK(launcher_model_enabled(id_of("run_log")));
    CHECK(settings_menu_open(0));
    pad(0, -1);
    CHECK(s_page == MODEL_GRAPHICS);
    X;
    CHECK(s_ask == ASK_DEFAULT);
    write_picture(dir, "Default", 640, 480);
    RIGHT;
    A;
    CHECK(!strcmp(name_of("api"), "Direct3D 9 (slow PCs)"));
    X;
    A;
    CHECK(!strcmp(name_of("api"), "Direct3D 11") && launcher_model_enabled(k));
    CHECK(!strncmp(name_of("log_all"), "On", 2));

    /* "All logging and captures" Off makes the logs grey and turns them off. */
    launcher_model_choose(id_of("run_log"), 1);
    launcher_model_choose(id_of("log_all"), 0);
    CHECK(launcher_model_blocked_by(id_of("run_log")) == id_of("log_all"));
    launcher_model_apply();
    CHECK(!strcmp(getenv("RECOMP_RUN_LOG"), "0") && !strncmp(name_of("run_log"), "On", 2));

    /* The run log starts, stops, and goes on in the same file. */
    CHECK(!s_log[0]);
    for (int n = 0; n < 4; n++) {
        launcher_model_choose(id_of("log_all"), !(n & 1));
        launcher_model_apply();
        launcher_model_apply();
    }
    CHECK(!strcmp(s_log, "w0a0"));

    /* A preset sets its rows; one of them changed, it is Custom; changed
     * back, it is the preset again. */
    launcher_model_choose(id_of("preset"), 1);
    CHECK(!strcmp(name_of("tex_cache"), "2048 textures"));
    launcher_model_choose(id_of("preset"), 2);
    CHECK(launcher_model_sel(id_of("tex_cache")) == 2);
    launcher_model_choose(k, 0);
    CHECK(!strcmp(name_of("preset"), "Custom"));
    launcher_model_choose(k, 4);
    CHECK(!strcmp(name_of("preset"), "High quality"));

    /* Past one preset to the next nothing of the player's own is lost, in the file neither, and
     * Custom has it back. */
    {
        const int preset = id_of("preset"), res = id_of("resolution");
        int had, count = launcher_model_count(res), i, same = 1, was[64], ids[64], n = 0, p;
        char now[32];

        for (i = 0; i < count && !strncmp(launcher_model_name(res, i), "640", 3); i++)
            ;
        launcher_model_choose(res, i);
        launcher_model_choose(k, 1);
        had = launcher_model_sel(res);
        for (p = 0; p < 3; p++)
            n += launcher_model_rows(p, ids + n, 64 - n);
        for (i = 0; i < n; i++)
            was[i] = launcher_model_sel(ids[i]);
        launcher_model_choose(preset, 1);
        CHECK(launcher_model_sel(res) != had);
        launcher_model_choose(preset, 2);
        CHECK(launcher_model_sel(res) == had && !strcmp(name_of("preset"), "High quality"));
        launcher_model_choose(preset, 0);
        for (i = 0; i < n; i++)
            same &= ids[i] == preset || launcher_model_sel(ids[i]) == was[i];
        CHECK(same && !strcmp(name_of("preset"), "Custom"));
        GetPrivateProfileStringA("graphics", "resolution", "", now, sizeof now, ini);
        CHECK(strcmp(now, "640x480") != 0);
        launcher_model_choose(preset, 2);
        launcher_model_choose(k, 4);
    }
    /* Vulkan has no limit of textures: no number that is not its own is shown, grey or not. */
    {
        const int api = id_of("api"), was = launcher_model_sel(api), tex = id_of("tex_cache");
        const char *why = NULL;

        CHECK(!launcher_model_instead(tex, &why));
        for (int v = 0; v < launcher_model_count(api); v++) {
            launcher_model_choose(api, v);
            CHECK((strncmp(launcher_model_name(api, v), "Vulkan", 6) == 0) == (launcher_model_instead(tex, &why) != NULL));
        }
        CHECK(why != NULL);
        launcher_model_choose(api, was);
    }

    /* A and Start change no value; left and right do. */
    CHECK(s_page == MODEL_GRAPHICS);
    {
        const int id = id_of(selected()), was = launcher_model_sel(id), n = launcher_model_count(id);

        A;
        hit(XBOX_GAMEPAD_START, -1);
        CHECK(launcher_model_sel(id) == was && !s_changed);
        RIGHT;
        CHECK(launcher_model_sel(id) == (was + 1) % n);
        LEFT;
        CHECK(launcher_model_sel(id) == was);
    }

    /* A control is set by pressing it, and that press is nothing else. */
    while (s_page != PAGE_CONTROLS)
        NEXT;
    CHECK(s_row[PAGE_CONTROLS] == 1);                       /* row 0 is grey */
    DOWN;
    A;
    CHECK(s_capture == 2);
    s_captured = 1;
    pad(0, XBOX_BUTTON_B);
    s_captured = 0;
    pad(0, XBOX_BUTTON_B);
    pad(0, -1);
    CHECK(s_capture < 0 && settings_menu_is_open());

    /* A direction that is held repeats, after a while. */
    k = s_row[PAGE_CONTROLS];
    pad(XBOX_GAMEPAD_DPAD_DOWN, -1);
    pad(XBOX_GAMEPAD_DPAD_DOWN, -1);
    CHECK(s_row[PAGE_CONTROLS] == k + 1);
    Sleep(REPEAT_FIRST + 30);
    pad(XBOX_GAMEPAD_DPAD_DOWN, -1);
    CHECK(s_row[PAGE_CONTROLS] == k + 2);
    pad(0, -1);

    /* A folder without the game's file is refused, and said. */
    NEXT;
    NEXT;
    CHECK(s_page == PAGE_FILES);
    CHECK(!launcher_path_set(0, temp, s_message, sizeof s_message) && strstr(s_message, "default.xbe"));
    CHECK(launcher_path_set(1, temp, s_message, sizeof s_message) && launcher_path_waits(1));
    s_message[0] = 0;

    /* The restart is wanted once. */
    B;
    CHECK(s_ask == ASK_RESTART && s_answer == 1);           /* a race: Later first */
    LEFT;
    A;
    CHECK(settings_menu_restart_wanted() && !settings_menu_restart_wanted());

    DeleteFileA(ini);
    printf(s_failed ? "%d checks failed\n" : "ok\n", s_failed);
    return s_failed != 0;
}
