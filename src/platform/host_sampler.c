/*
 * host_sampler.c - sampling profile of every host thread (see host_sampler.h)
 *
 * Output, one record per line:
 *   # xboxrecomp host samples 1
 *   period_ms <ms> seconds <s> dropped <n>
 *   module <base> <size> <path>              (hex base and size)
 *   thread <index> <tid> <samples> <name>
 *   sample <thread index> <address> <count>  (hex address)
 */

#include "host_sampler.h"

#ifdef _WIN32

#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2        /* K32EnumProcessModules: no psapi.lib */
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SAMPLER_MAX_THREADS 256
#define SAMPLER_TABLE_BITS  20                  /* 1M (thread, address) pairs */
#define SAMPLER_TABLE_SIZE  (1u << SAMPLER_TABLE_BITS)

typedef struct {
    uint64_t addr;
    uint32_t thread;          /* index + 1; 0 = empty */
    uint32_t count;
} SampleEntry;

typedef struct {
    DWORD tid;
    HANDLE h;
    uint32_t samples;
} SampledThread;

static SampleEntry *s_table;
static SampledThread s_thr[SAMPLER_MAX_THREADS];
static int s_nthr;
static uint64_t s_dropped;
static char s_out[MAX_PATH];
static DWORD s_period_ms = 2, s_secs = 60, s_delay_s;

static void sampler_add(uint32_t t, uint64_t addr)
{
    uint64_t h = (addr ^ ((uint64_t)t << 48)) * 0x9E3779B97F4A7C15ull;
    uint32_t i = (uint32_t)(h >> (64 - SAMPLER_TABLE_BITS)), probe;
    for (probe = 0; probe < 64; probe++) {
        SampleEntry *e = &s_table[(i + probe) & (SAMPLER_TABLE_SIZE - 1)];
        if (e->thread == t + 1 && e->addr == addr) {
            e->count++;
            return;
        }
        if (!e->thread) {
            e->thread = t + 1;
            e->addr = addr;
            e->count = 1;
            return;
        }
    }
    s_dropped++;
}

/* Opens the process's threads not seen yet (not this one). */
static void sampler_refresh_threads(void)
{
    DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te;
    int i;

    if (snap == INVALID_HANDLE_VALUE)
        return;
    te.dwSize = sizeof te;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == self)
                continue;
            for (i = 0; i < s_nthr && s_thr[i].tid != te.th32ThreadID; i++)
                ;
            if (i < s_nthr || s_nthr == SAMPLER_MAX_THREADS)
                continue;
            s_thr[s_nthr].h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                         THREAD_QUERY_LIMITED_INFORMATION, FALSE,
                                         te.th32ThreadID);
            if (s_thr[s_nthr].h) {
                s_thr[s_nthr].tid = te.th32ThreadID;
                s_thr[s_nthr].samples = 0;
                s_nthr++;
            }
            te.dwSize = sizeof te;
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
}

static void sampler_write(DWORD seconds)
{
    typedef HRESULT (WINAPI *get_desc_fn)(HANDLE, PWSTR *);
    get_desc_fn get_desc = (get_desc_fn)(void (*)(void))
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription");
    HMODULE mods[512];
    DWORD need = 0, m;
    FILE *f = fopen(s_out, "w");
    uint32_t i;
    int t;

    if (!f) {
        fprintf(stderr, "[SAMPLE] cannot write %s\n", s_out);
        return;
    }
    fprintf(f, "# xboxrecomp host samples 1\n");
    fprintf(f, "period_ms %lu seconds %lu dropped %llu\n", (unsigned long)s_period_ms,
            (unsigned long)seconds, (unsigned long long)s_dropped);
    if (K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need)) {
        for (m = 0; m < need / sizeof(HMODULE) && m < 512; m++) {
            MODULEINFO mi;
            char path[MAX_PATH];
            if (K32GetModuleInformation(GetCurrentProcess(), mods[m], &mi, sizeof mi) &&
                GetModuleFileNameA(mods[m], path, sizeof path))
                fprintf(f, "module %llx %lx %s\n", (unsigned long long)(uintptr_t)mi.lpBaseOfDll,
                        (unsigned long)mi.SizeOfImage, path);
        }
    }
    for (t = 0; t < s_nthr; t++) {
        PWSTR desc = NULL;
        char name[128] = "";
        if (get_desc && SUCCEEDED(get_desc(s_thr[t].h, &desc)) && desc) {
            WideCharToMultiByte(CP_UTF8, 0, desc, -1, name, sizeof name, NULL, NULL);
            LocalFree(desc);
        }
        fprintf(f, "thread %d %lu %u %s\n", t, (unsigned long)s_thr[t].tid, s_thr[t].samples,
                name[0] ? name : "-");
    }
    for (i = 0; i < SAMPLER_TABLE_SIZE; i++)
        if (s_table[i].thread)
            fprintf(f, "sample %u %llx %u\n", s_table[i].thread - 1,
                    (unsigned long long)s_table[i].addr, s_table[i].count);
    fclose(f);
    fprintf(stderr, "[SAMPLE] %lu s of samples from %d threads written to %s\n",
            (unsigned long)seconds, s_nthr, s_out);
}

static DWORD WINAPI sampler_thread(LPVOID arg)
{
    ULONGLONG start, next_refresh = 0;
    (void)arg;
    Sleep(s_delay_s * 1000);
    timeBeginPeriod(1);
    start = GetTickCount64();
    fprintf(stderr, "[SAMPLE] sampling every %lu ms for %lu s\n",
            (unsigned long)s_period_ms, (unsigned long)s_secs);
    while (GetTickCount64() - start < (ULONGLONG)s_secs * 1000) {
        int t;
        if (GetTickCount64() >= next_refresh) {
            sampler_refresh_threads();
            next_refresh = GetTickCount64() + 1000;
        }
        for (t = 0; t < s_nthr; t++) {
            CONTEXT c;
            uint64_t addr = 0;
            if (SuspendThread(s_thr[t].h) == (DWORD)-1)
                continue;                      /* ended */
            c.ContextFlags = CONTEXT_CONTROL;
            if (GetThreadContext(s_thr[t].h, &c))
                addr = c.Rip;
            ResumeThread(s_thr[t].h);
            if (addr) {
                sampler_add((uint32_t)t, addr);
                s_thr[t].samples++;
            }
        }
        Sleep(s_period_ms);
    }
    timeEndPeriod(1);
    sampler_write(s_secs);
    return 0;
}

void host_sampler_start_from_env(void)
{
    const char *e = getenv("RECOMP_SAMPLE");
    const char *v;
    HANDLE h;

    if (!e || !*e || *e == '0' || s_table)
        return;
    v = getenv("RECOMP_SAMPLE_OUT");
    snprintf(s_out, sizeof s_out, "%s", v && *v ? v : "host_samples.txt");
    if ((v = getenv("RECOMP_SAMPLE_DELAY_S")) && *v)
        s_delay_s = (DWORD)strtoul(v, NULL, 10);
    if ((v = getenv("RECOMP_SAMPLE_SECS")) && *v)
        s_secs = (DWORD)strtoul(v, NULL, 10);
    if ((v = getenv("RECOMP_SAMPLE_PERIOD_MS")) && *v)
        s_period_ms = (DWORD)strtoul(v, NULL, 10) ? (DWORD)strtoul(v, NULL, 10) : 1;
    s_table = (SampleEntry *)calloc(SAMPLER_TABLE_SIZE, sizeof(SampleEntry));
    if (!s_table)
        return;
    h = CreateThread(NULL, 0, sampler_thread, NULL, 0, NULL);
    if (h) {
        SetThreadPriority(h, THREAD_PRIORITY_HIGHEST);
        CloseHandle(h);
    }
}

#else

void host_sampler_start_from_env(void)
{
}

#endif
