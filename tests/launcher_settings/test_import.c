/*
 * The import page of the settings window: the lines of a converter, the
 * command line, the settings file, and the page itself against
 * fake_converter.py, in a window that is not shown.
 *
 *   launcher_import <fake_converter.py> <work folder>
 */
#include "../../src/video/launcher_import_win32.c"

static int s_failed, s_browsed;
#define CHECK(c) do { if (!(c)) { s_failed++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

/* The settings window's part. */
void launcher_browse(HWND owner, HWND edit, int folder, const char *title, const char *filter)
{ (void)owner; (void)edit; (void)folder; (void)title; (void)filter; s_browsed++; }
void launcher_path_for_ini(const char *path, char *out, size_t n) { snprintf(out, n, "%s", path); }

static char s_work[MAX_PATH], s_converter[MAX_PATH];

static const char *in_work(const char *name)
{
    static char v[4][MAX_PATH * 2];
    static int k;
    k = (k + 1) % 4;
    snprintf(v[k], sizeof v[k], "%s\\%s", s_work, name);
    return v[k];
}

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

static const char *file_text(const char *path)
{
    static char v[4096];
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(v, 1, sizeof v - 1, f) : 0;
    v[n] = 0;
    if (f)
        fclose(f);
    return v;
}

static void lines(void)
{
    const char *t = "";
    int d = -1, n = -1;

    CHECK(parse_line("progress 3 10 Converting cars: 3 of 10", &d, &n, &t) == LINE_PROGRESS
          && d == 3 && n == 10 && !strcmp(t, "Converting cars: 3 of 10"));
    CHECK(parse_line("progress 12 10 x", &d, &n, &t) == LINE_PROGRESS && d == 10);
    CHECK(parse_line("progress -1 10 x", &d, &n, &t) == LINE_PROGRESS && d == 0);
    CHECK(parse_line("progress 0 10", &d, &n, &t) == LINE_PROGRESS && !*t);
    CHECK(parse_line("progress 1 0 x", &d, &n, &t) == LINE_OTHER);
    CHECK(parse_line("progress 1", &d, &n, &t) == LINE_OTHER);
    CHECK(parse_line("progress one 10 x", &d, &n, &t) == LINE_OTHER);
    CHECK(parse_line("progress 1 10x", &d, &n, &t) == LINE_OTHER);
    CHECK(parse_line("progressive", &d, &n, &t) == LINE_OTHER);
    CHECK(parse_line("", &d, &n, &t) == LINE_OTHER);
    CHECK(parse_line(" error x", &d, &n, &t) == LINE_OTHER);
    CHECK(parse_line("error The drive is full.", &d, &n, &t) == LINE_ERROR && !strcmp(t, "The drive is full."));
    CHECK(parse_line("error", &d, &n, &t) == LINE_ERROR && !*t);
    CHECK(parse_line("note a", &d, &n, &t) == LINE_NOTE && !strcmp(t, "a"));
    CHECK(parse_line("found a b", &d, &n, &t) == LINE_FOUND && !strcmp(t, "a b"));
    CHECK(parse_line("ready D:\\a b", &d, &n, &t) == LINE_READY && !strcmp(t, "D:\\a b"));
}

static void commands(void)
{
    char v[64] = "";

    CHECK(expand(v, sizeof v, "--iso {file} --out {out}", "a b.iso", "", "", "D:\\"));
    CHECK(!strcmp(v, "--iso \"a b.iso\" --out \"D:\\\\\""));
    CHECK(expand(v, sizeof v, " {what}", "", "", "", "") && strstr(v, " {what}"));
    v[0] = 0;
    CHECK(!expand(v, sizeof v, "{file}", "a\" --other \"b", "", "", ""));
    v[0] = 0;
    CHECK(!expand(v, 16, "--iso {file}", "a long name.iso", "", "", ""));
}

/* Runs the page's messages until the control's text begins so, 30 s at most. */
static int wait_text(HWND w, const char *begins)
{
    DWORD start = GetTickCount();
    char v[1024];
    MSG m;

    while (GetTickCount() - start < 30000) {
        while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageA(&m);
        }
        GetWindowTextA(w, v, sizeof v);
        Sleep(5);
        if (!strncmp(v, begins, strlen(begins)))
            return 1;
    }
    printf("waited for \"%s\", it says \"%s\"\n", begins, v);
    return 0;
}

static int alive(DWORD pid)
{
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
    int on = p && WaitForSingleObject(p, 2000) == WAIT_TIMEOUT;
    if (p)
        CloseHandle(p);
    return on;
}

static void press(HWND button)
{
    SendMessageA(s_wnd, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(button), BN_CLICKED), (LPARAM)button);
}

/* Another task for the converter: the file is looked at again. */
static void mode(const char *text)
{
    while (s_kind == RUN_IMPORT && wait_text(s_step, ""))
        ;                                   /* its last line came before its end */
    write_file(in_work("disc.txt"), text);
    SetWindowTextA(s_found, "");
    SetTimer(s_wnd, TIMER_CHECK, 1, NULL);
}

static void started(const char *text, unsigned long *pid)
{
    char v[256];
    mode(text);
    CHECK(wait_text(s_found, "The right file"));
    while (s_kind == RUN_CHECK && wait_text(s_found, ""))
        ;                                   /* until the converter has ended too */
    CHECK(IsWindowEnabled(s_start) && !IsWindowEnabled(s_cancel));
    press(s_start);
    CHECK(!IsWindowEnabled(s_start) && !IsWindowEnabled(s_file_edit) && IsWindowEnabled(s_cancel));
    if (!pid)
        return;
    pid[0] = pid[1] = 0;
    while (wait_text(s_step, "") && s_kind == RUN_IMPORT) {
        GetWindowTextA(s_step, v, sizeof v);
        if (sscanf(v, "%lu %lu", &pid[0], &pid[1]) == 2)
            break;
        Sleep(20);
    }
    CHECK(pid[0] && pid[1] && alive(pid[0]) && alive(pid[1]));
}

static void page(void)
{
    static const char *const env[][2] = { { "T_GAME", "{out}\\game" }, { "T_MB", "128" } };
    static RecompLauncherImport p = {
        .tab = "Import", .intro = "Text.", .file_label = "File", .file_hint = "A file.",
        .file_filter = "All\0*.*\0", .folder_label = "Folder", .folder_hint = "Optional.",
        .arguments = "--file {file} --game {game} --out {out}", .folder_arguments = "--folder {folder}",
        .check_arguments = "--check yes", .out_must = "game\\main.bin", .play_label = "With it",
        .env = env, .env_count = 2,
    };
    static char out[MAX_PATH], saves[MAX_PATH], stop[MAX_PATH];
    char ini[MAX_PATH], v[MAX_PATH * 2], *path = _strdup(getenv("PATH"));
    unsigned long pid[2];
    wchar_t wide[256];
    HWND top, game, usual;

    snprintf(out, sizeof out, "%s", in_work("made here"));
    snprintf(saves, sizeof saves, "%s", in_work("saves of it"));
    snprintf(ini, sizeof ini, "%s", in_work("settings.ini"));
    CHECK(!recomp_launcher_set_import(NULL) && !recomp_launcher_set_import(&p) && !launcher_import_on());
    p.script = s_converter;
    p.out = out;
    p.saves = saves;
    snprintf(stop, sizeof stop, "%s.stop", out);
    DeleteFileA(stop);
    CHECK(recomp_launcher_set_import(&p) && launcher_import_on());

    /* The settings file: what is saved is loaded. */
    launcher_import_load(ini);
    CHECK(!s_file[0] && !s_folder[0] && !s_with);
    snprintf(s_file, sizeof s_file, "%s", in_work("disc.txt"));
    snprintf(s_folder, sizeof s_folder, "%s", "D:\\a pack");
    s_with = 1;
    save_paths();
    s_file[0] = s_folder[0] = 0;
    s_with = 0;
    launcher_import_load(ini);
    CHECK(!strcmp(s_file, in_work("disc.txt")) && !strcmp(s_folder, "D:\\a pack") && s_with);
    s_with = 0;
    s_folder[0] = 0;

    top = CreateWindowA("STATIC", "", WS_OVERLAPPEDWINDOW, 0, 0, 700, 500, NULL, NULL, NULL, NULL);
    game = CreateWindowA("EDIT", "the game", WS_CHILD, 0, 0, 1, 1, top, NULL, NULL, NULL);
    usual = CreateWindowA("EDIT", in_work("usual saves"), WS_CHILD, 0, 0, 1, 1, top, NULL, NULL, NULL);
    CHECK(launcher_import_create(top, NULL, NULL, 0, 0, 640, 96, game, usual) != NULL);
    CHECK(launcher_import_choice(top, NULL, 0, 0, 100, 20, 1) != NULL);
    CHECK(!(GetWindowLongA(s_choice, GWL_STYLE) & WS_VISIBLE));        /* nothing to play with yet */
    CHECK(!IsWindowEnabled(s_start) && !IsWindowEnabled(s_cancel));
    press(s_file_browse);
    press(s_folder_browse);
    CHECK(s_browsed == 2);

    /* What is wrong is said. */
    SetEnvironmentVariableA("PATH", "");
    _putenv_s("PATH", s_work);
    mode("good");
    CHECK(wait_text(s_found, "Python is not installed") && !IsWindowEnabled(s_start) && s_found_wrong);
    _putenv_s("PATH", path);
    mode("wrong");
    CHECK(wait_text(s_found, "This is not the right file.") && s_found_wrong);
    CHECK(wait_text(s_found, "This") && !IsWindowEnabled(s_start));
    mode("broken");
    CHECK(wait_text(s_found, "The converter does not work: Trouble: a traceback") && !IsWindowEnabled(s_start));
    SetWindowTextA(s_file_edit, "");
    CHECK(wait_text(s_found, "Nothing is chosen yet."));

    /* A typed path, with the quotes of "Copy as path", and a folder. */
    mode("good");
    snprintf(v, sizeof v, "\"%s\"", in_work("disc.txt"));
    SetWindowTextA(s_folder_edit, "some folder");
    SetWindowTextA(s_file_edit, v);
    CHECK(!IsWindowEnabled(s_start) && wait_text(s_found, "The right file and a folder"));
    GetWindowTextW(s_found, wide, 256);
    CHECK(wcsstr(wide, L"\x03B1\x03B2\x03B3") != NULL);
    SetWindowTextA(s_folder_edit, "");
    CHECK(wait_text(s_found, "The right file,"));

    /* Failures: Start can be pressed again. */
    started("fail", NULL);
    CHECK(wait_text(s_step, "The drive is full.") && s_step_wrong && SendMessageA(s_bar, PBM_GETPOS, 0, 0) == 4);
    started("crash", NULL);
    CHECK(wait_text(s_step, "The converter stopped: Trouble: a traceback") && s_step_wrong);
    CHECK(IsWindowEnabled(s_start) && IsWindowEnabled(s_file_edit) && !content_there());

    /* Cancel ends the converter and what it started. */
    started("wait", pid);
    CHECK(launcher_import_take(NULL));
    press(s_cancel);
    CHECK(!alive(pid[0]) && !alive(pid[1]));
    CHECK(wait_text(s_step, "Stopped.") && !s_step_wrong && IsWindowEnabled(s_start));
    CHECK(launcher_import_may_leave(NULL));

    /* With a file to ask by: first asked, the second time ended. */
    p.stop_file = stop;
    CHECK(recomp_launcher_set_import(&p));
    started("polite", NULL);
    press(s_cancel);
    CHECK(s_kind == RUN_IMPORT && s_stopping && IsWindowEnabled(s_cancel) && !IsWindowEnabled(s_start));
    CHECK(wait_text(s_cancel, "Stop now") && wait_text(s_step, "Stopping after"));
    CHECK(wait_text(s_step, "Stopped. Start") && !s_step_wrong && wait_text(s_cancel, "Cancel"));
    CHECK(IsWindowEnabled(s_start) && SendMessageA(s_bar, PBM_GETPOS, 0, 0) == 4);
    started("wait", pid);
    press(s_cancel);
    CHECK(alive(pid[0]));
    press(s_cancel);
    CHECK(!alive(pid[0]) && !alive(pid[1]) && wait_text(s_step, "Stopped. Start") && !s_stopping);

    /* The whole way, with more lines than a message queue holds. */
    started("flood", NULL);
    CHECK(wait_text(s_step, "Ready.") && !s_step_wrong);
    GetWindowTextA(s_step, v, sizeof v);
    CHECK(strstr(v, "Something was left out.") != NULL);
    CHECK(SendMessageA(s_bar, PBM_GETPOS, 0, 0) == 10);
    CHECK(GetWindowLongA(s_choice, GWL_STYLE) & WS_VISIBLE);
    CHECK(SendMessageA(s_choice, BM_GETCHECK, 0, 0) == BST_CHECKED);
    CHECK(strstr(file_text(in_work("made here\\game\\main.bin")), "--game the game --out") != NULL);
    CHECK(GetPrivateProfileIntA("import", "play", 0, ini) == 1);

    /* Playing with it: saves of its own, a copy the first time only. */
    CreateDirectoryA(in_work("usual saves"), NULL);
    CreateDirectoryA(in_work("usual saves\\UDATA"), NULL);
    CreateDirectoryA(in_work("usual saves\\UDATA\\deep"), NULL);
    CreateDirectoryA(in_work("usual saves\\snapshots"), NULL);
    write_file(in_work("usual saves\\UDATA\\deep\\save.bin"), "mine");
    CHECK(launcher_import_take(NULL));
    CHECK(!strcmp(file_text(in_work("saves of it\\UDATA\\deep\\save.bin")), "mine"));
    CHECK(GetFileAttributesA(in_work("saves of it\\snapshots")) == INVALID_FILE_ATTRIBUTES);
    write_file(in_work("saves of it\\UDATA\\deep\\save.bin"), "played");
    CHECK(launcher_import_take(NULL));
    CHECK(!strcmp(file_text(in_work("saves of it\\UDATA\\deep\\save.bin")), "played"));
    CHECK(!strcmp(file_text(in_work("usual saves\\UDATA\\deep\\save.bin")), "mine"));
    launcher_import_apply();
    snprintf(v, sizeof v, "%s\\game", out);
    CHECK(getenv("T_GAME") && !strcmp(getenv("T_GAME"), v));
    CHECK(getenv("T_MB") && !strcmp(getenv("T_MB"), "128"));
    CHECK(getenv("RECOMP_SAVE_DIR") && !strcmp(getenv("RECOMP_SAVE_DIR"), saves));

    /* And without it: nothing is set. */
    _putenv_s("T_GAME", "");
    _putenv_s("RECOMP_SAVE_DIR", "");
    SendMessageA(s_choice, BM_SETCHECK, BST_UNCHECKED, 0);
    CHECK(launcher_import_take(NULL));
    launcher_import_apply();
    CHECK(!getenv("T_GAME") && !getenv("RECOMP_SAVE_DIR"));
    CHECK(GetPrivateProfileIntA("import", "play", 1, ini) == 0);

    /* The window closes while it runs. */
    started("wait", pid);
    DestroyWindow(top);
    launcher_import_close();
    CHECK(!alive(pid[0]) && !alive(pid[1]) && !s_wnd);
    free(path);
}

/* The work folder of a run before; only what this test makes in it. */
static void remove_tree(const char *path)
{
    char v[MAX_PATH * 2];
    WIN32_FIND_DATAA fd;
    HANDLE h;

    snprintf(v, sizeof v, "%s\\*", path);
    if ((h = FindFirstFileA(v, &fd)) != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, ".."))
                continue;
            snprintf(v, sizeof v, "%s\\%s", path, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                remove_tree(v);
            else
                DeleteFileA(v);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(path);
}

int main(int argc, char **argv)
{
    static const char *const own[] = { "made here", "saves of it", "usual saves" };
    int k;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc != 3) {
        printf("usage: launcher_import <fake_converter.py> <work folder>\n");
        return 2;
    }
    GetFullPathNameA(argv[1], sizeof s_converter, s_converter, NULL);
    GetFullPathNameA(argv[2], sizeof s_work, s_work, NULL);
    CreateDirectoryA(s_work, NULL);
    for (k = 0; k < 3; k++)
        remove_tree(in_work(own[k]));
    DeleteFileA(in_work("settings.ini"));
    lines();
    commands();
    page();
    printf(s_failed ? "%d checks failed\n" : "ok\n", s_failed);
    return s_failed != 0;
}
