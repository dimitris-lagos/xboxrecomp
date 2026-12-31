/* Diagnostics turned on and off while the title runs, as the settings menu
 * does it (xbox_DiagnosticsFollowSettings): everything is off at the start,
 * and a guest thread is already running when it comes on. */
#include "kernel.h"
#include "recomp_incident.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *recomp_lookup(unsigned long address) { (void)address; abort(); }
void *recomp_lookup_manual(unsigned long address) { (void)address; abort(); }

static int g_failures;
static volatile LONG g_stop, g_collected;
static DWORD g_tid;

static void check(int ok, const char *what)
{
    printf("  %s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

static DWORD WINAPI guest(LPVOID unused)
{
    (void)unused;
    g_tid = GetCurrentThreadId();
    xbox_SnapshotRegisterThread("early-guest");
    xbox_SnapshotKernelEnter(255);
    xbox_SnapshotGuestEnter();
    while (!g_stop) {
        xbox_SnapshotKernelEnter(99);
        Sleep(5);
        xbox_SnapshotKernelLeave();
    }
    xbox_SnapshotGuestLeave();
    xbox_SnapshotKernelLeave();
    return 0;
}

static void collect(const char *dir, const char *reason)
{
    (void)dir; (void)reason;
    InterlockedIncrement(&g_collected);
}

static int window_there(int want)
{
    int i, there = !want;
    for (i = 0; i < 100 && there != want; i++) {
        Sleep(50);
        there = FindWindowA("xboxrecomp_debug_window", NULL) != NULL;
    }
    return there;
}

static int incidents(int want)
{
    int i;
    for (i = 0; i < 100 && xbox_IncidentOn() != want; i++)
        Sleep(20);
    return xbox_IncidentOn();
}

static const XBOX_THREAD_VIEW *find_guest(void)
{
    static XBOX_THREAD_VIEW v[32];
    int n = xbox_SnapshotThreads(v, 32), i;
    for (i = 0; i < n; i++)
        if (v[i].tid == g_tid)
            return &v[i];
    return NULL;
}

int main(void)
{
    const XBOX_THREAD_VIEW *v;
    const char *dir;
    char path[700];
    HANDLE th;
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    _putenv_s("RECOMP_SNAPSHOT", "");
    _putenv_s("RECOMP_DEBUG_WINDOW", "0");
    _putenv_s("RECOMP_INCIDENT", "0");
    _putenv_s("RECOMP_INCIDENT_DIR", "follow_incidents");
    puts("diagnostics that follow the settings menu:");
    th = CreateThread(NULL, 0, guest, NULL, 0, NULL);
    Sleep(100);
    xbox_IncidentRegister(collect);
    check(!xbox_SnapshotOn() && !xbox_IncidentOn() && !xbox_Incident("early"), "all off at the start");
    check(!find_guest(), "no thread is registered");

    _putenv_s("RECOMP_INCIDENT", "1");
    xbox_DiagnosticsFollowSettings();
    check(incidents(1) == 1, "incidents come on");
    for (i = 0; i < 100 && !(xbox_SnapshotOn() && find_guest()); i++)
        Sleep(20);
    v = find_guest();
    check(v != NULL, "the guest thread that was there before is registered");
    check(v && !strcmp(v->role, "early-guest"), "  by its name");
    dir = xbox_Incident("f10");
    check(dir && g_collected == 1, "an incident runs the collectors");
    if (dir) {
        snprintf(path, sizeof path, "%s\\snapshot-001-incident.json", dir);
        for (i = 0; i < 40 && GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES; i++)
            Sleep(50);
        check(GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES, "  the threads' snapshot is in its folder");
    }
    _putenv_s("RECOMP_INCIDENT", "0");
    xbox_DiagnosticsFollowSettings();
    check(incidents(0) == 0 && !xbox_Incident("manual"), "incidents go off");

    _putenv_s("RECOMP_DEBUG_WINDOW", "1");
    xbox_DiagnosticsFollowSettings();
    if (!window_there(1)) {
        puts("  SKIP: the debug window did not open (no desktop?)");
    } else {
        check(1, "the debug window opens");
        SendMessageA(FindWindowA("xboxrecomp_debug_window", NULL), WM_CLOSE, 0, 0);
        check(window_there(0) == 0, "closed by hand");
        xbox_DiagnosticsFollowSettings();
        Sleep(300);
        check(!FindWindowA("xboxrecomp_debug_window", NULL), "  it stays closed when other settings change");
        _putenv_s("RECOMP_DEBUG_WINDOW", "0");
        xbox_DiagnosticsFollowSettings();
        Sleep(100);
        _putenv_s("RECOMP_DEBUG_WINDOW", "1");
        xbox_DiagnosticsFollowSettings();
        check(window_there(1) == 1, "turned off and on it opens again");
        _putenv_s("RECOMP_DEBUG_WINDOW", "0");
        xbox_DiagnosticsFollowSettings();
        check(window_there(0) == 0, "turned off it closes");
        for (i = 0; i < 10; i++) {              /* sooner than a window can follow */
            _putenv_s("RECOMP_DEBUG_WINDOW", i & 1 ? "0" : "1");
            xbox_DiagnosticsFollowSettings();
            Sleep(i * 3);
        }
        check(window_there(0) == 0, "after ten quick changes it is as the last one says");
    }
    InterlockedExchange(&g_stop, 1);
    check(WaitForSingleObject(th, 5000) == WAIT_OBJECT_0, "the guest thread ran on through all of it");
    printf("RESULT: %s (%d failure(s))\n", g_failures ? "FAIL" : "PASS", g_failures);
    return g_failures ? 1 : 0;
}
