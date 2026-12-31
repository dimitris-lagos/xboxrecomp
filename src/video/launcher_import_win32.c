/*
 * The settings window's import page (launcher_import.h, launcher.h).
 *
 * One child window with the page's controls. The converter runs in a job
 * object that ends with it, so nothing it starts outlives the window. A worker
 * thread finds Python, starts the converter and posts each line it prints; all
 * state belongs to the window's thread. The same program with check_arguments
 * looks at the inputs whenever they change.
 */
#include "launcher.h"
#include "launcher_import.h"

#include <commctrl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ID_FILE          400
#define ID_FILE_BROWSE   401
#define ID_FOLDER        402
#define ID_FOLDER_BROWSE 403
#define ID_START         404
#define ID_CANCEL        405
#define TIMER_CHECK      1
#define CHECK_AFTER_MS   400                /* the last key of a typed path */
#define WM_RUN_LINE      (WM_APP + 1)       /* run number, a line (freed by the receiver) */
#define WM_RUN_END       (WM_APP + 2)       /* run number, exit code or one of these */
#define END_NO_PYTHON    0x20000001
#define END_NO_START     0x20000002

#define COL_HEAD  RGB(0, 95, 184)
#define COL_HINT  RGB(96, 96, 96)
#define COL_WRONG RGB(176, 32, 32)

enum { RUN_NONE, RUN_CHECK, RUN_IMPORT };
enum { LINE_OTHER, LINE_PROGRESS, LINE_FOUND, LINE_NOTE, LINE_ERROR, LINE_READY };

/* What the worker needs; the window's thread waits for it before it frees this. */
typedef struct {
    HWND to;
    WPARAM number;
    HANDLE job, thread;
    volatile LONG stop;
    char arguments[MAX_PATH * 6];           /* the script and its arguments */
} Run;

static const RecompLauncherImport *s_page;
static char s_out[MAX_PATH], s_saves[MAX_PATH], s_script[MAX_PATH], s_stop_file[MAX_PATH];
static char s_import_ini[MAX_PATH], s_file[MAX_PATH], s_folder[MAX_PATH];
static int s_with;                          /* the choice: play with the content */

static HWND s_wnd, s_choice, s_game_edit, s_saves_edit;
static HWND s_ihead, s_file_edit, s_file_browse, s_folder_edit, s_folder_browse;
static HWND s_ihints[3], s_found, s_start, s_cancel, s_bar, s_step;
static Run *s_run;
static int s_kind;                          /* what s_run does: RUN_* */
static WPARAM s_number;
static int s_inputs_ok, s_found_wrong, s_step_wrong;
static int s_saw_ready, s_saw_error;
static int s_stopping;                      /* stop_file is made: Cancel now ends it at once */
static char s_note[512], s_last[512];
static char s_python[MAX_PATH + 8];         /* the command that starts Python, once found */

int recomp_launcher_set_import(const RecompLauncherImport *p)
{
    if (!p || !p->tab || !p->intro || !p->file_label || !p->file_hint || !p->file_filter
        || (p->folder_label && (!p->folder_hint || !p->folder_arguments)) || !p->script
        || !p->arguments || !p->check_arguments || !p->out || !p->out_must || !p->play_label
        || !p->saves || p->env_count < 0 || (p->env_count && !p->env)
        || !GetFullPathNameA(p->out, sizeof s_out, s_out, NULL)
        || !GetFullPathNameA(p->saves, sizeof s_saves, s_saves, NULL)
        || !GetFullPathNameA(p->script, sizeof s_script, s_script, NULL)
        || (p->stop_file && !GetFullPathNameA(p->stop_file, sizeof s_stop_file, s_stop_file, NULL)))
        return 0;
    s_page = p;
    return 1;
}

int launcher_import_on(void)
{
    return s_page != NULL;
}

const char *launcher_import_tab(void)
{
    return s_page->tab;
}

/* ---------------------------------------------------------------- text */

/* What a line of the converter says; *text is what follows the word. */
static int parse_line(const char *line, int *done, int *total, const char **text)
{
    static const struct { const char *word; int kind; } words[] = {
        { "progress", LINE_PROGRESS }, { "found", LINE_FOUND }, { "note", LINE_NOTE },
        { "error", LINE_ERROR }, { "ready", LINE_READY },
    };
    size_t k, n;

    for (k = 0; k < sizeof words / sizeof words[0]; k++) {
        n = strlen(words[k].word);
        if (strncmp(line, words[k].word, n) || (line[n] && line[n] != ' '))
            continue;
        line += n + (line[n] == ' ');
        if (words[k].kind == LINE_PROGRESS) {
            char *end;
            long d = strtol(line, &end, 10), t;
            if (end == line || *end != ' ')
                return LINE_OTHER;
            line = end + 1;
            t = strtol(line, &end, 10);
            if (end == line || (*end && *end != ' ') || t < 1 || t > 0x7FFFFFF)
                return LINE_OTHER;
            *done = d < 0 ? 0 : (int)(d > t ? t : d);
            *total = (int)t;
            line = end + (*end == ' ');
        }
        *text = line;
        return words[k].kind;
    }
    return LINE_OTHER;
}

/* One path as an argument: a backslash before the closing quote is doubled. */
static int quote(char *out, size_t n, const char *path)
{
    size_t len = strlen(path);
    if (strchr(path, '"'))
        return 0;
    return (size_t)snprintf(out, n, "\"%s%s\"", path, len && path[len - 1] == '\\' ? "\\" : "") < n;
}

/* Adds a template to out, its {names} replaced. 0 when it does not fit. */
static int expand(char *out, size_t n, const char *from, const char *file, const char *folder,
                  const char *game, const char *dest)
{
    const struct { const char *name, *value; } names[] = {
        { "{file}", file }, { "{folder}", folder }, { "{game}", game }, { "{out}", dest },
    };
    size_t at = strlen(out), k;

    while (*from) {
        for (k = 0; k < 4; k++)
            if (!strncmp(from, names[k].name, strlen(names[k].name)))
                break;
        if (k < 4) {
            if (!quote(out + at, n - at, names[k].value))
                return 0;
            at += strlen(out + at);
            from += strlen(names[k].name);
        } else {
            if (at + 2 > n)
                return 0;
            out[at++] = *from++;
            out[at] = 0;
        }
    }
    return 1;
}

/* A box's path, without the quotes Explorer's "Copy as path" puts round it. */
static void box_path(HWND edit, char *out, size_t n)
{
    char v[MAX_PATH + 2] = "", *p = v;
    size_t len;

    if (edit)
        GetWindowTextA(edit, v, sizeof v);
    while (*p == ' ' || *p == '"')
        p++;
    for (len = strlen(p); len && (p[len - 1] == ' ' || p[len - 1] == '"'); len--)
        p[len - 1] = 0;
    snprintf(out, n, "%s", p);
}

/* The converter writes UTF-8. */
static void set_text(HWND w, const char *utf8)
{
    wchar_t v[1024];
    if (!MultiByteToWideChar(CP_UTF8, 0, utf8, -1, v, 1024))
        v[1023] = 0;
    SetWindowTextW(w, v);
}

static void set_found(const char *text, int wrong)
{
    s_found_wrong = wrong;
    set_text(s_found, text);
}

static void set_step(const char *text, int wrong)
{
    s_step_wrong = wrong;
    set_text(s_step, text);
}

/* ---------------------------------------------------------------- the converter */

static void post_line(Run *r, const char *text)
{
    char *copy = _strdup(text);
    while (copy && !PostMessageA(r->to, WM_RUN_LINE, r->number, (LPARAM)copy)) {
        if (r->stop || GetLastError() != ERROR_NOT_ENOUGH_QUOTA) {
            free(copy);
            return;
        }
        Sleep(20);                          /* the queue is full */
    }
}

/* Starts a hidden program of the run's job, what it prints going to `to`. */
static HANDLE start_in_job(Run *r, char *command, HANDLE to)
{
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE nul = CreateFileA("NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &sa, OPEN_EXISTING, 0, NULL);
    PROCESS_INFORMATION pi;
    STARTUPINFOA si;
    BOOL ok;

    ZeroMemory(&si, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nul;
    si.hStdOutput = si.hStdError = to ? to : nul;
    ok = CreateProcessA(NULL, command, NULL, NULL, TRUE,
                        CREATE_NO_WINDOW | CREATE_SUSPENDED | BELOW_NORMAL_PRIORITY_CLASS,
                        NULL, NULL, &si, &pi);
    CloseHandle(nul);
    if (!ok)
        return NULL;
    /* Into the job before it runs: from then on the job's end is its end. */
    if (!AssignProcessToJobObject(r->job, pi.hProcess) || r->stop) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return NULL;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

/* A Python that runs: the one py.exe chooses, else python.exe of the PATH
 * (which can be Windows' stand-in that only names the store: so it is tried). */
static int find_python(Run *r)
{
    static const char *const names[][2] = { { "py.exe", " -3" }, { "python.exe", "" } };
    const char *path = getenv("PATH");
    char found[MAX_PATH], command[MAX_PATH + 96];
    int k;

    if (s_python[0])
        return 1;
    /* Python's install manager would fetch a Python that is not there. */
    SetEnvironmentVariableA("PYTHON_MANAGER_AUTOMATIC_INSTALL", "false");
    for (k = 0; k < 2 && path && *path && !r->stop; k++) {
        DWORD n = SearchPathA(path, names[k][0], NULL, sizeof found, found, NULL), code = 1;
        HANDLE p;
        if (!n || n >= sizeof found)
            continue;
        snprintf(command, sizeof command, "\"%s\"%s -c \"import sys; sys.exit(sys.version_info < (3, 9))\"",
                 found, names[k][1]);
        if ((p = start_in_job(r, command, NULL)) == NULL)
            continue;
        if (WaitForSingleObject(p, 20000) == WAIT_OBJECT_0)
            GetExitCodeProcess(p, &code);
        else
            TerminateProcess(p, 1);
        CloseHandle(p);
        if (!code) {
            snprintf(s_python, sizeof s_python, "\"%s\"%s", found, names[k][1]);
            return 1;
        }
    }
    return 0;
}

static DWORD WINAPI run_thread(void *arg)
{
    Run *r = (Run *)arg;
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE from = NULL, to = NULL, p = NULL;
    DWORD code = END_NO_START, got, i;
    char command[sizeof s_python + sizeof r->arguments], buf[2048], line[1000];
    size_t n = 0;

    if (!find_python(r)) {
        PostMessageA(r->to, WM_RUN_END, r->number, END_NO_PYTHON);
        return 0;
    }
    snprintf(command, sizeof command, "%s %s", s_python, r->arguments);
    if (CreatePipe(&from, &to, &sa, 0)) {
        SetHandleInformation(from, HANDLE_FLAG_INHERIT, 0);
        p = start_in_job(r, command, to);
        CloseHandle(to);
    }
    if (p) {
        while (ReadFile(from, buf, sizeof buf, &got, NULL) && got)
            for (i = 0; i < got; i++) {
                if (buf[i] != '\n') {
                    if (buf[i] != '\r' && n < sizeof line - 1)
                        line[n++] = buf[i];
                    continue;
                }
                line[n] = 0;
                n = 0;
                post_line(r, line);
            }
        if (n) {
            line[n] = 0;
            post_line(r, line);
        }
        WaitForSingleObject(p, INFINITE);
        GetExitCodeProcess(p, &code);
        CloseHandle(p);
    }
    if (from)
        CloseHandle(from);
    PostMessageA(r->to, WM_RUN_END, r->number, (LPARAM)code);
    return 0;
}

/* Ends what runs, and forgets the messages it still has in the queue. */
static void run_stop(void)
{
    Run *r = s_run;

    s_run = NULL;
    s_kind = RUN_NONE;
    s_stopping = 0;
    s_number++;
    if (!r)
        return;
    InterlockedExchange(&r->stop, 1);
    TerminateJobObject(r->job, 1);
    if (WaitForSingleObject(r->thread, 10000) != WAIT_OBJECT_0)
        return;                             /* held in the system: r stays its own */
    CloseHandle(r->thread);
    CloseHandle(r->job);
    free(r);
}

static int run_start(int kind)
{
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit;
    char game[MAX_PATH];
    Run *r;

    run_stop();
    box_path(s_game_edit, game, sizeof game);
    if ((r = (Run *)calloc(1, sizeof *r)) == NULL)
        return 0;
    r->to = s_wnd;
    r->number = s_number;
    if (!quote(r->arguments, sizeof r->arguments, s_script) || !strcat(r->arguments, " ")
        || !expand(r->arguments, sizeof r->arguments, s_page->arguments, s_file, s_folder, game, s_out)
        || (s_folder[0] && s_page->folder_label
            && (!expand(r->arguments, sizeof r->arguments, " ", "", "", "", "")
                || !expand(r->arguments, sizeof r->arguments, s_page->folder_arguments, s_file,
                           s_folder, game, s_out)))
        || (kind == RUN_CHECK
            && (!expand(r->arguments, sizeof r->arguments, " ", "", "", "", "")
                || !expand(r->arguments, sizeof r->arguments, s_page->check_arguments, s_file,
                           s_folder, game, s_out)))) {
        free(r);
        return 0;
    }
    ZeroMemory(&limit, sizeof limit);
    limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    r->job = CreateJobObjectA(NULL, NULL);
    if (r->job && SetInformationJobObject(r->job, JobObjectExtendedLimitInformation, &limit, sizeof limit))
        r->thread = CreateThread(NULL, 0, run_thread, r, 0, NULL);
    if (!r->thread) {
        if (r->job)
            CloseHandle(r->job);
        free(r);
        return 0;
    }
    s_run = r;
    s_kind = kind;
    s_saw_ready = s_saw_error = 0;
    s_note[0] = s_last[0] = 0;
    return 1;
}

/* ---------------------------------------------------------------- the page */

static int content_there(void)
{
    char f[MAX_PATH * 2];
    if (!s_page)
        return 0;
    snprintf(f, sizeof f, "%s\\%s", s_out, s_page->out_must);
    return GetFileAttributesA(f) != INVALID_FILE_ATTRIBUTES;
}

static void save_paths(void)
{
    char v[MAX_PATH];
    if (!s_import_ini[0])
        return;
    launcher_path_for_ini(s_file, v, sizeof v);
    WritePrivateProfileStringA("import", "file", v, s_import_ini);
    launcher_path_for_ini(s_folder, v, sizeof v);
    WritePrivateProfileStringA("import", "folder", v, s_import_ini);
    WritePrivateProfileStringA("import", "play", s_with ? "1" : "0", s_import_ini);
}

void launcher_import_load(const char *ini)
{
    if (!s_page)
        return;
    snprintf(s_import_ini, sizeof s_import_ini, "%s", ini);
    GetPrivateProfileStringA("import", "file", "", s_file, sizeof s_file, ini);
    GetPrivateProfileStringA("import", "folder", "", s_folder, sizeof s_folder, ini);
    s_with = GetPrivateProfileIntA("import", "play", 0, ini) != 0;
}

/* Which controls can be used now. */
static void refresh(void)
{
    const int busy = s_kind == RUN_IMPORT;
    const HWND inputs[] = { s_file_edit, s_file_browse, s_folder_edit, s_folder_browse };
    const HWND focus = GetFocus();
    int k;

    for (k = 0; k < 4; k++)
        if (inputs[k])
            EnableWindow(inputs[k], !busy);
    EnableWindow(s_start, !busy && s_inputs_ok);
    EnableWindow(s_cancel, busy);
    SetWindowTextA(s_cancel, s_stopping ? "Stop now" : "Cancel");
    if (focus && !IsWindowEnabled(focus))   /* the keyboard would be lost with it */
        SetFocus(busy ? s_cancel : s_start);
    if (s_choice)
        ShowWindow(s_choice, content_there() ? SW_SHOW : SW_HIDE);
}

/* The boxes changed, or the page is shown: look at the inputs anew. */
static void check_inputs(void)
{
    char file[MAX_PATH], folder[MAX_PATH];

    if (s_kind == RUN_IMPORT)
        return;
    run_stop();
    box_path(s_file_edit, file, sizeof file);
    box_path(s_folder_edit, folder, sizeof folder);
    snprintf(s_file, sizeof s_file, "%s", file);
    snprintf(s_folder, sizeof s_folder, "%s", folder);
    s_inputs_ok = 0;
    if (GetFileAttributesA(s_script) == INVALID_FILE_ATTRIBUTES)
        set_found("The converter is not installed with this game.", 1);
    else if (!s_file[0])
        set_found("Nothing is chosen yet.", 0);
    else if (!run_start(RUN_CHECK))
        set_found("These paths cannot be used.", 1);
    else
        set_found("Looking at the files...", 0);
    refresh();
}

static void import_start(void)
{
    s_inputs_ok = 0;
    if (!run_start(RUN_IMPORT)) {
        set_step("The converter could not be started.", 1);
    } else {
        save_paths();
        SendMessageA(s_bar, PBM_SETPOS, 0, 0);
        set_step("Starting...", 0);
    }
    refresh();
}

/* Asks the converter to end; 0 when it cannot be asked (again). */
static int ask_to_stop(void)
{
    HANDLE f;

    if (!s_page->stop_file || s_stopping)
        return 0;
    f = CreateFileA(s_stop_file, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return 0;
    CloseHandle(f);
    s_stopping = 1;
    set_step("Stopping after what is at work, which can take some minutes. Stop now loses that part.", 0);
    return 1;
}

static void stopped(void)
{
    s_inputs_ok = 1;
    set_step("Stopped. Start goes on from here.", 0);
}

static void take_line(const char *line)
{
    const char *text = "";
    int done = 0, total = 1, kind = parse_line(line, &done, &total, &text);

    switch (kind) {
    case LINE_PROGRESS:
        if (s_kind != RUN_IMPORT)
            break;
        SendMessageA(s_bar, PBM_SETRANGE32, 0, total);
        SendMessageA(s_bar, PBM_SETPOS, (WPARAM)done, 0);
        if (!s_stopping)
            set_step(text, 0);
        break;
    case LINE_FOUND:
        if (s_kind == RUN_CHECK) {
            s_inputs_ok = 1;
            set_found(text, 0);
        }
        break;
    case LINE_NOTE:
        snprintf(s_note + strlen(s_note), sizeof s_note - strlen(s_note), " %s", text);
        break;
    case LINE_ERROR:
        s_saw_error = 1;
        if (s_kind == RUN_CHECK)
            set_found(text, 1);
        else
            set_step(text, 1);
        break;
    case LINE_READY:
        s_saw_ready = 1;
        break;
    default:
        if (line[0])
            snprintf(s_last, sizeof s_last, "%s", line);
    }
}

static void run_ended(DWORD code)
{
    const int kind = s_kind, stopping = s_stopping;
    char text[1100];

    run_stop();
    if (code == END_NO_PYTHON) {
        set_found("Python is not installed: the import needs Python 3.9 or later, from python.org.", 1);
        s_inputs_ok = 0;
        if (kind == RUN_IMPORT)
            set_step("", 0);
    } else if (kind == RUN_CHECK) {
        if (code || !s_inputs_ok) {
            s_inputs_ok = 0;
            if (!s_saw_error) {
                snprintf(text, sizeof text, "The converter does not work: %s", s_last[0] ? s_last : "it says nothing.");
                set_found(text, 1);
            }
        }
    } else if (!code && s_saw_ready && content_there()) {
        s_with = 1;
        SendMessageA(s_choice, BM_SETCHECK, BST_CHECKED, 0);
        save_paths();
        SendMessageA(s_bar, PBM_SETPOS, (WPARAM)SendMessageA(s_bar, PBM_GETRANGE, FALSE, 0), 0);
        snprintf(text, sizeof text, "Ready. The box beside Play chooses the game with or without it.%s", s_note);
        set_step(text, 0);
        s_inputs_ok = 1;
    } else if (stopping && !s_saw_error) {
        stopped();
    } else {
        if (!s_saw_error) {
            snprintf(text, sizeof text, "The converter stopped: %s", s_last[0] ? s_last : "it says nothing.");
            set_step(text, 1);
        }
        s_inputs_ok = 1;                    /* Start goes on where it stopped */
    }
    refresh();
}

static LRESULT CALLBACK import_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    int k;

    switch (msg) {
    case WM_COMMAND:
        if (HIWORD(wp) == EN_CHANGE && (LOWORD(wp) == ID_FILE || LOWORD(wp) == ID_FOLDER)) {
            s_inputs_ok = 0;
            EnableWindow(s_start, FALSE);
            SetTimer(hwnd, TIMER_CHECK, CHECK_AFTER_MS, NULL);
        } else if (LOWORD(wp) == ID_FILE_BROWSE) {
            launcher_browse(hwnd, s_file_edit, 0, s_page->file_hint, s_page->file_filter);
        } else if (LOWORD(wp) == ID_FOLDER_BROWSE) {
            launcher_browse(hwnd, s_folder_edit, 1, s_page->folder_hint, NULL);
        } else if (LOWORD(wp) == ID_START && s_kind != RUN_IMPORT && s_inputs_ok) {
            import_start();
        } else if (LOWORD(wp) == ID_CANCEL && s_kind == RUN_IMPORT) {
            if (!ask_to_stop()) {
                run_stop();
                stopped();
            }
            refresh();
        }
        return 0;
    case WM_SHOWWINDOW:
        if (wp)
            SetTimer(hwnd, TIMER_CHECK, 1, NULL);
        break;
    case WM_TIMER:
        KillTimer(hwnd, TIMER_CHECK);
        check_inputs();
        return 0;
    case WM_RUN_LINE:
        if (wp == s_number)
            take_line((const char *)lp);
        free((void *)lp);
        return 0;
    case WM_RUN_END:
        if (wp == s_number)
            run_ended((DWORD)lp);
        return 0;
    case WM_CTLCOLORSTATIC: {
        HWND w = (HWND)lp;
        if (w == s_file_edit || w == s_folder_edit)
            break;                          /* a box that is off keeps its grey */
        SetBkMode((HDC)wp, TRANSPARENT);
        if (w == s_ihead)
            SetTextColor((HDC)wp, COL_HEAD);
        for (k = 0; k < 3; k++)
            if (w == s_ihints[k])
                SetTextColor((HDC)wp, COL_HINT);
        if ((w == s_found && s_found_wrong) || (w == s_step && s_step_wrong))
            SetTextColor((HDC)wp, COL_WRONG);
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    }
    case WM_CTLCOLORBTN:
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    case WM_DESTROY:
        run_stop();
        s_wnd = NULL;
        break;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

/* The page from its top: heading, two lines of text, two rows with a hint
 * each, what was found, the buttons, the bar and the present step. */
#define ROW(dpi)  MulDiv(32, dpi, 96)
#define HEAD(dpi) MulDiv(34, dpi, 96)
#define TWO(dpi)  MulDiv(38, dpi, 96)       /* two lines of text */

int launcher_import_height(int dpi)
{
    return HEAD(dpi) + TWO(dpi) + MulDiv(8, dpi, 96) + ROW(dpi) * 4 + TWO(dpi) + ROW(dpi)
         + MulDiv(40, dpi, 96) + TWO(dpi);
}

static HWND add_control(HFONT font, const char *cls, const char *text, DWORD style, int x, int y,
                        int w, int h, int id)
{
    HWND c = CreateWindowExA(strcmp(cls, "EDIT") ? 0 : WS_EX_CLIENTEDGE, cls, text,
                             WS_CHILD | WS_VISIBLE | style, x, y, w, h, s_wnd,
                             (HMENU)(INT_PTR)id, GetModuleHandleA(NULL), NULL);
    SendMessageA(c, WM_SETFONT, (WPARAM)font, TRUE);
    return c;
}

static HWND add_text(HFONT font, const char *text, int x, int y, int w, int h)
{
    return add_control(font, "STATIC", text, SS_LEFT | SS_NOPREFIX, x, y, w, h, 0);
}

HWND launcher_import_create(HWND pane, HFONT font, HFONT head, int x, int y, int width, int dpi,
                            HWND game, HWND saves)
{
    const int in = MulDiv(10, dpi, 96), lw = MulDiv(120, dpi, 96), bw = MulDiv(84, dpi, 96);
    const int up = MulDiv(3, dpi, 96), box = ROW(dpi) - up * 2, gap = MulDiv(9, dpi, 96);
    const int ew = width - in - lw - bw - gap;
    INITCOMMONCONTROLSEX icc = { sizeof icc, ICC_PROGRESS_CLASS };
    WNDCLASSA wc;
    char file[MAX_PATH], folder[MAX_PATH];
    int at = HEAD(dpi);

    if (!s_page)
        return NULL;
    InitCommonControlsEx(&icc);
    ZeroMemory(&wc, sizeof wc);
    wc.lpfnWndProc = import_proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    wc.lpszClassName = "RecompLauncherImport";
    RegisterClassA(&wc);
    s_game_edit = game;
    s_saves_edit = saves;
    s_wnd = CreateWindowExA(WS_EX_CONTROLPARENT, wc.lpszClassName, "", WS_CHILD | WS_CLIPCHILDREN,
                            x, y, width, launcher_import_height(dpi), pane, NULL, wc.hInstance, NULL);
    if (!s_wnd)
        return NULL;
    /* The boxes' own messages come while they are made. */
    snprintf(file, sizeof file, "%s", s_file);
    snprintf(folder, sizeof folder, "%s", s_folder);

    s_ihead = add_text(head, s_page->tab, 0, MulDiv(8, dpi, 96), width, HEAD(dpi) - MulDiv(12, dpi, 96));
    add_control(font, "STATIC", "", SS_ETCHEDHORZ, 0, at - MulDiv(4, dpi, 96), width, 2, 0);
    s_ihints[0] = add_text(font, s_page->intro, in, at + up, width - in, TWO(dpi));
    at += TWO(dpi) + MulDiv(8, dpi, 96);
    add_text(font, s_page->file_label, in, at + MulDiv(8, dpi, 96), lw, ROW(dpi) - MulDiv(8, dpi, 96));
    s_file_edit = add_control(font, "EDIT", file, WS_TABSTOP | ES_AUTOHSCROLL, in + lw, at + up, ew, box, ID_FILE);
    s_file_browse = add_control(font, "BUTTON", "Browse...", WS_TABSTOP, width - bw, at + up, bw, box,
                                ID_FILE_BROWSE);
    s_ihints[1] = add_text(font, s_page->file_hint, in + lw, at + ROW(dpi), width - in - lw, ROW(dpi));
    at += ROW(dpi) * 2;
    if (s_page->folder_label) {
        add_text(font, s_page->folder_label, in, at + MulDiv(8, dpi, 96), lw, ROW(dpi) - MulDiv(8, dpi, 96));
        s_folder_edit = add_control(font, "EDIT", folder, WS_TABSTOP | ES_AUTOHSCROLL, in + lw, at + up, ew,
                                    box, ID_FOLDER);
        s_folder_browse = add_control(font, "BUTTON", "Browse...", WS_TABSTOP, width - bw, at + up, bw, box,
                                      ID_FOLDER_BROWSE);
        s_ihints[2] = add_text(font, s_page->folder_hint, in + lw, at + ROW(dpi), width - in - lw, ROW(dpi));
        at += ROW(dpi) * 2;
    }
    s_found = add_text(font, "", in, at, width - in, TWO(dpi));
    at += TWO(dpi);
    s_start = add_control(font, "BUTTON", "Start", WS_TABSTOP, in, at, MulDiv(104, dpi, 96), box, ID_START);
    s_cancel = add_control(font, "BUTTON", "Cancel", WS_TABSTOP, in + MulDiv(104, dpi, 96) + gap, at,
                           MulDiv(104, dpi, 96), box, ID_CANCEL);
    at += ROW(dpi) + MulDiv(8, dpi, 96);
    s_bar = add_control(font, PROGRESS_CLASSA, "", 0, in, at, width - in, MulDiv(18, dpi, 96), 0);
    at += MulDiv(26, dpi, 96);
    s_step = add_text(font, "", in, at, width - in, TWO(dpi));
    refresh();
    return s_wnd;
}

HWND launcher_import_choice(HWND parent, HFONT font, int x, int y, int w, int h, int id)
{
    if (!s_page)
        return NULL;
    s_choice = CreateWindowA("BUTTON", s_page->play_label, WS_CHILD | WS_TABSTOP | BS_AUTOCHECKBOX,
                             x, y, w, h, parent, (HMENU)(INT_PTR)id, GetModuleHandleA(NULL), NULL);
    SendMessageA(s_choice, WM_SETFONT, (WPARAM)font, TRUE);
    SendMessageA(s_choice, BM_SETCHECK, s_with ? BST_CHECKED : BST_UNCHECKED, 0);
    ShowWindow(s_choice, content_there() ? SW_SHOW : SW_HIDE);
    return s_choice;
}

int launcher_import_may_leave(HWND owner)
{
    return s_kind != RUN_IMPORT
        || MessageBoxA(owner, "The import is still running. Stop it?\n\n"
                       "The next Start goes on where it stopped.", s_page->tab,
                       MB_YESNO | MB_ICONQUESTION) == IDYES;
}

void launcher_import_close(void)
{
    run_stop();
    s_choice = NULL;
}

/* ---------------------------------------------------------------- playing with it */

static int copy_tree(const char *from, const char *to)
{
    char a[MAX_PATH * 2], b[MAX_PATH * 2];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    int ok = 1;

    if (!CreateDirectoryA(to, NULL) && GetLastError() != ERROR_ALREADY_EXISTS)
        return 0;
    snprintf(a, sizeof a, "%s\\*", from);
    if ((h = FindFirstFileA(a, &fd)) == INVALID_HANDLE_VALUE)
        return 0;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, ".."))
            continue;
        snprintf(a, sizeof a, "%s\\%s", from, fd.cFileName);
        snprintf(b, sizeof b, "%s\\%s", to, fd.cFileName);
        ok = fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ? copy_tree(a, b) : CopyFileA(a, b, FALSE);
    } while (ok && FindNextFileA(h, &fd));
    FindClose(h);
    return ok;
}

/* The content's save folder: the first time a copy of what the usual one holds
 * (an Xbox save folder is UDATA and TDATA), under another name until whole. */
static int make_saves(const char *usual)
{
    static const char *const parts[] = { "UDATA", "TDATA" };
    char part[MAX_PATH + 8], a[MAX_PATH * 2], b[MAX_PATH * 2];
    int k;

    if (GetFileAttributesA(s_saves) != INVALID_FILE_ATTRIBUTES)
        return 1;
    snprintf(part, sizeof part, "%s.new", s_saves);
    if (!CreateDirectoryA(part, NULL) && GetLastError() != ERROR_ALREADY_EXISTS)
        return 0;
    for (k = 0; usual[0] && k < 2; k++) {
        snprintf(a, sizeof a, "%s\\%s", usual, parts[k]);
        snprintf(b, sizeof b, "%s\\%s", part, parts[k]);
        if (GetFileAttributesA(a) != INVALID_FILE_ATTRIBUTES && !copy_tree(a, b))
            return 0;
    }
    return MoveFileA(part, s_saves);
}

int launcher_import_take(HWND owner)
{
    char usual[MAX_PATH], msg[MAX_PATH + 96];

    if (!s_page)
        return 1;
    if (s_choice)
        s_with = SendMessageA(s_choice, BM_GETCHECK, 0, 0) == BST_CHECKED;
    save_paths();
    if (!s_with || !content_there())
        return 1;
    box_path(s_saves_edit, usual, sizeof usual);
    if (make_saves(usual))
        return 1;
    snprintf(msg, sizeof msg, "The saves could not be copied to\n%s", s_saves);
    MessageBoxA(owner, msg, s_page->tab, MB_ICONWARNING);
    return 0;
}

void launcher_import_apply(void)
{
    char v[MAX_PATH * 2];
    int k;

    if (!s_page || !s_with || !content_there())
        return;
    for (k = 0; k < s_page->env_count; k++) {
        const char *from = s_page->env[k][1], *at = strstr(from, "{out}");
        if (at)
            snprintf(v, sizeof v, "%.*s%s%s", (int)(at - from), from, s_out, at + 5);
        else
            snprintf(v, sizeof v, "%s", from);
        _putenv_s(s_page->env[k][0], v);
    }
    _putenv_s("RECOMP_SAVE_DIR", s_saves);
    fprintf(stderr, "  [LAUNCHER] %s: on\n", s_page->play_label);
}

/* ---- the same choice while the title runs (launcher_model.h) ------------- */

static int s_with_boot = -1;

const char *launcher_import_model(int *on, int *waits)
{
    if (!s_page || !content_there())
        return NULL;
    if (s_with_boot < 0)
        s_with_boot = s_with;
    *on = s_with;
    *waits = s_with != s_with_boot;
    return s_page->play_label;
}

int launcher_import_model_set(int on, const char *usual_saves)
{
    if (!s_page || !content_there() || (on && !make_saves(usual_saves)))
        return 0;
    s_with = on;
    save_paths();
    return 1;
}
