/*
 * Incident capture: one folder of evidence per thing that went wrong
 * (recomp_incident.h).
 *
 * Troubleshooting used to start with "it crashed" and end with a rebuild that
 * logged more, a rerun, and a wait for the problem to come back; the run log
 * of the failed session was often overwritten by then. The pieces existed --
 * guest thread snapshots, GPU target dumps, an audio tap -- but each behind
 * its own switch, written to its own place, and none on a crash. Here they
 * are pulled together: subsystems register a collector, and an incident runs
 * all of them into one folder named after the moment and the reason.
 */
#include "recomp_incident.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#include <dbghelp.h>

#define MAX_COLLECTORS 8
#define KEEP_FOLDERS   10       /* older incident folders are removed at start */
#define MAX_PER_RUN    20
#define REASON_GAP_MS  30000    /* one incident per reason in this time */
/* After any incident: the dump itself holds the game for seconds, which
 * the snapshot watcher would take for a stall. A crash or a lost device
 * still opens its own. */
#define QUIET_MS       20000

static volatile LONG s_init;
static volatile int s_on;
static char s_base[400];
static CRITICAL_SECTION s_lock;
static xbox_incident_fn s_fn[MAX_COLLECTORS];
static volatile LONG s_nfn;
static int s_count;
static struct { char reason[24]; ULONGLONG at; } s_last[16];
static char s_dir[600];
static ULONGLONG s_quiet_until;

typedef BOOL (WINAPI *minidump_fn)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
                                   PMINIDUMP_EXCEPTION_INFORMATION,
                                   PMINIDUMP_USER_STREAM_INFORMATION,
                                   PMINIDUMP_CALLBACK_INFORMATION);
static minidump_fn s_minidump;

/* Removes a folder and what it holds (incident folders are one level deep). */
static void remove_folder(const char *dir)
{
    char pat[700], path[700];
    WIN32_FIND_DATAA fd;
    HANDLE h;

    snprintf(pat, sizeof pat, "%s\\*", dir);
    h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, ".."))
                continue;
            snprintf(path, sizeof path, "%s\\%s", dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                remove_folder(path);
            else
                DeleteFileA(path);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(dir);
}

static int cmp_names(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

/* Keeps the KEEP_FOLDERS newest folders (names start with the time). */
static void prune(void)
{
    static char names[256][64];
    char pat[460], path[700];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    int n = 0, i;

    snprintf(pat, sizeof pat, "%s\\*", s_base);
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != '.'
            && strlen(fd.cFileName) < sizeof names[0] && n < 256)
            snprintf(names[n++], sizeof names[0], "%s", fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    qsort(names, (size_t)n, sizeof names[0], cmp_names);
    for (i = 0; i + KEEP_FOLDERS < n; i++) {
        snprintf(path, sizeof path, "%s\\%s", s_base, names[i]);
        remove_folder(path);
    }
}

/* A crash: the incident (its collectors ask for a guest snapshot, which the
 * snapshot thread takes while this one waits), then a minidump of this
 * process with the faulting thread's context. The search goes on, so the
 * process still ends the way it would have. */
static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep)
{
    static volatile LONG once;
    const char *dir;

    if (InterlockedExchange(&once, 1))
        return EXCEPTION_CONTINUE_SEARCH;
    fprintf(stderr, "[INCIDENT] unhandled exception 0x%08lX at %p\n",
            (unsigned long)ep->ExceptionRecord->ExceptionCode,
            ep->ExceptionRecord->ExceptionAddress);
    fflush(stderr);
    dir = xbox_Incident("crash");
    if (dir && s_minidump) {
        char path[700];
        HANDLE f;
        snprintf(path, sizeof path, "%s\\crash.dmp", dir);
        f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f != INVALID_HANDLE_VALUE) {
            MINIDUMP_EXCEPTION_INFORMATION mei;
            mei.ThreadId = GetCurrentThreadId();
            mei.ExceptionPointers = ep;
            mei.ClientPointers = FALSE;
            s_minidump(GetCurrentProcess(), GetCurrentProcessId(), f,
                       (MINIDUMP_TYPE)(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory
                                       | MiniDumpWithUnloadedModules | MiniDumpWithProcessThreadData),
                       &mei, NULL, NULL);
            CloseHandle(f);
            fprintf(stderr, "[INCIDENT] minidump -> %s\n", path);
        }
        Sleep(1500);                    /* the snapshot thread's turn */
    }
    fflush(stderr);
    recomp_log_flush();
    return EXCEPTION_CONTINUE_SEARCH;
}

int xbox_IncidentWanted(void)
{
    const char *dir = getenv("RECOMP_INCIDENT_DIR"), *off = getenv("RECOMP_INCIDENT");
    return dir && *dir && !(off && *off == '0');
}

static void turn_on(void)
{
    static int ready;

    if (!ready) {
        HMODULE dbghelp;
        ready = 1;
        snprintf(s_base, sizeof s_base, "%s", getenv("RECOMP_INCIDENT_DIR"));
        CreateDirectoryA(s_base, NULL);
        prune();
        /* Loaded now: a crash is no time to load a library. */
        dbghelp = LoadLibraryA("dbghelp.dll");
        if (dbghelp)
            s_minidump = (minidump_fn)(void *)GetProcAddress(dbghelp, "MiniDumpWriteDump");
        SetUnhandledExceptionFilter(crash_filter);
    }
    s_on = 1;
    fprintf(stderr, "[INCIDENT] on: a crash, a stall, a lost GPU device or F10 writes a folder "
                    "of evidence to %s (the %d newest are kept)\n", s_base, KEEP_FOLDERS);
    fflush(stderr);
}

void xbox_IncidentInit(void)
{
    if (InterlockedCompareExchange(&s_init, 1, 0) != 0)
        return;
    InitializeCriticalSection(&s_lock);
    if (xbox_IncidentWanted())
        turn_on();
}

void xbox_IncidentFollow(void)
{
    int want = xbox_IncidentWanted();

    xbox_IncidentInit();
    if (want && !s_on) {
        turn_on();
    } else if (!want && s_on) {
        s_on = 0;
        fprintf(stderr, "[INCIDENT] off\n");
    }
}

int xbox_IncidentOn(void)
{
    xbox_IncidentInit();
    return s_on;
}

void xbox_IncidentRegister(xbox_incident_fn fn)
{
    LONG i;
    xbox_IncidentInit();
    i = InterlockedIncrement(&s_nfn) - 1;
    if (i < MAX_COLLECTORS)
        s_fn[i] = fn;
}

const char *xbox_Incident(const char *reason)
{
    ULONGLONG now = GetTickCount64();
    SYSTEMTIME st;
    int i, slot = -1, n;
    char tag[24];

    xbox_IncidentInit();
    if (!s_on || !reason)
        return NULL;
    for (i = 0, n = 0; reason[i] && n < (int)sizeof tag - 1; i++) {
        char ch = reason[i];
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-')
            tag[n++] = ch;
    }
    tag[n] = 0;
    EnterCriticalSection(&s_lock);
    if (s_count >= MAX_PER_RUN
        || (now < s_quiet_until && strcmp(tag, "crash") && strcmp(tag, "gpu-lost"))) {
        LeaveCriticalSection(&s_lock);
        return NULL;
    }
    for (i = 0; i < 16; i++) {
        if (!strcmp(s_last[i].reason, tag)) {
            if (now - s_last[i].at < REASON_GAP_MS) {
                LeaveCriticalSection(&s_lock);
                return NULL;
            }
            slot = i;
            break;
        }
        if (slot < 0 && !s_last[i].reason[0])
            slot = i;
    }
    if (slot >= 0) {
        snprintf(s_last[slot].reason, sizeof s_last[slot].reason, "%s", tag);
        s_last[slot].at = now;
    }
    s_count++;
    s_quiet_until = now + QUIET_MS;
    GetLocalTime(&st);
    snprintf(s_dir, sizeof s_dir, "%s\\%04u%02u%02u-%02u%02u%02u-%s", s_base, st.wYear, st.wMonth,
             st.wDay, st.wHour, st.wMinute, st.wSecond, tag[0] ? tag : "x");
    CreateDirectoryA(s_dir, NULL);
    fprintf(stderr, "[INCIDENT] %s -> %s\n", reason, s_dir);
    fflush(stderr);
    n = (int)s_nfn;
    for (i = 0; i < n && i < MAX_COLLECTORS; i++)
        if (s_fn[i])
            s_fn[i](s_dir, tag);
    LeaveCriticalSection(&s_lock);
    return s_dir;
}

#else  /* not Windows: off */

void xbox_IncidentInit(void) {}
int xbox_IncidentOn(void) { return 0; }
int xbox_IncidentWanted(void) { return 0; }
void xbox_IncidentFollow(void) {}
void xbox_IncidentRegister(xbox_incident_fn fn) { (void)fn; }
const char *xbox_Incident(const char *reason) { (void)reason; return NULL; }

#endif
