/*
 * host_sampler.c - sampling profile of every host thread (see host_sampler.h)
 *
 * Output, one record per line:
 *   # xboxrecomp host samples 2
 *   period_ms <ms> seconds <s> dropped <n>
 *   module <base> <size> <path>              (hex base and size)
 *   thread <index> <tid> <samples> <name>
 *   sample <thread index> <address> <count>  (hex address)
 *   stack <us> <thread index> <pc> <pc>...   (RECOMP_SAMPLE_STACK; hex pcs,
 *                                             innermost first)
 *   mark <us> <tag>                          (host_sampler_mark)
 *   spike <us> <reason>                      (a spike file: what set it off)
 * Times are microseconds since sampling began.
 *
 * Spike mode (RECOMP_SAMPLE_SPIKE_MS and/or RECOMP_SAMPLE_LOW_FPS): sampling
 * runs for the whole session, the stack timeline and the marks are rings of
 * the last ~minute, and a frame over the limit (or a second under the fps)
 * writes <out>-spike-NN.txt with the stacks and flips of the seconds around
 * it, a few seconds after it, for sample_report.py --stalls. The stacked
 * threads' innermost frames there are its "sample" lines.
 */

#include "host_sampler.h"

#ifdef _WIN32

#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2        /* K32EnumProcessModules: no psapi.lib */
#endif
#include <windows.h>
#include <timeapi.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SAMPLER_MAX_THREADS 256
#define SAMPLER_TABLE_BITS  20                  /* 1M (thread, address) pairs */
#define SAMPLER_TABLE_SIZE  (1u << SAMPLER_TABLE_BITS)
#define SAMPLER_STACK_DEPTH 16
#define SAMPLER_STACKS      (1u << 17)          /* timeline entries kept */
#define SAMPLER_MARKS       (1u << 18)

typedef struct {
    uint64_t addr;
    uint32_t thread;          /* index + 1; 0 = empty */
    uint32_t count;
} SampleEntry;

typedef struct {
    DWORD tid;
    HANDLE h;
    uint32_t samples;
    int stack;                /* its name matches RECOMP_SAMPLE_STACK */
    char name[128];
} SampledThread;

typedef struct {
    uint64_t us;
    uint16_t thread;
    uint8_t n, pad;
    uint64_t pc[SAMPLER_STACK_DEPTH];
} StackSample;

typedef struct {
    uint64_t us;
    uint32_t tag;
} SampleMark;

static SampleEntry *s_table;
static SampledThread s_thr[SAMPLER_MAX_THREADS];
static int s_nthr;
static uint64_t s_dropped;
static char s_out[MAX_PATH];
static char s_stack_name[64];
static DWORD s_period_ms = 2, s_secs = 60, s_delay_s;
static StackSample *s_stacks;
static uint32_t s_nstacks;
static SampleMark *s_marks;
static volatile LONG s_nmarks;
static volatile LONG s_running;     /* between the first sample and the write */
static LARGE_INTEGER s_t0, s_freq;
/* Spike mode: rings, and a file per spike. */
static int s_ring;
static DWORD s_spike_ms, s_low_fps, s_spike_before_s = 8, s_spike_after_s = 3, s_spike_max = 40;
static volatile LONG s_spike_pending;
static uint64_t s_spike_us, s_spike_last_us;
static char s_spike_why[96];
static unsigned s_spikes;

static uint64_t sampler_now_us(void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (uint64_t)((t.QuadPart - s_t0.QuadPart) * 1000000 / s_freq.QuadPart);
}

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

/* Whether the name contains one of the comma-separated texts in list. */
static int name_listed(const char *name, const char *list)
{
    while (*list) {
        const char *end = strchr(list, ',');
        size_t n = end ? (size_t)(end - list) : strlen(list);
        if (n) {
            const char *p;
            for (p = name; *p; p++)
                if (strncmp(p, list, n) == 0)
                    return 1;
        }
        if (!end)
            break;
        list = end + 1;
    }
    return 0;
}

static void sampler_thread_name(int t)
{
    typedef HRESULT (WINAPI *get_desc_fn)(HANDLE, PWSTR *);
    static get_desc_fn get_desc;
    static int looked_up;
    PWSTR desc = NULL;

    if (!looked_up) {
        get_desc = (get_desc_fn)(void (*)(void))
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription");
        looked_up = 1;
    }
    s_thr[t].name[0] = 0;
    if (get_desc && SUCCEEDED(get_desc(s_thr[t].h, &desc)) && desc) {
        WideCharToMultiByte(CP_UTF8, 0, desc, -1, s_thr[t].name, sizeof s_thr[t].name, NULL, NULL);
        LocalFree(desc);
    }
    if (!s_thr[t].name[0]) {
        /* No thread names before Windows 10 (Windows XP): the thread's start
         * address instead, "exe+<offset>" as the build's map has it, so
         * RECOMP_SAMPLE_STACK can still pick a thread. */
        typedef LONG (WINAPI *query_fn)(HANDLE, int, PVOID, ULONG, PULONG);
        static query_fn query;
        static int q_looked;
        uintptr_t start = 0, exe = (uintptr_t)GetModuleHandleW(NULL);
        HANDLE h;

        if (!q_looked) {
            query = (query_fn)(void (*)(void))
                GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread");
            q_looked = 1;
        }
        h = query ? OpenThread(THREAD_QUERY_INFORMATION, FALSE, s_thr[t].tid) : NULL;
        if (h) {
            if (query(h, 9 /* ThreadQuerySetWin32StartAddress */, &start, sizeof start, NULL) >= 0
                    && start >= exe && start - exe < 0x10000000u)
                snprintf(s_thr[t].name, sizeof s_thr[t].name, "exe+%X", (unsigned)(start - exe));
            CloseHandle(h);
        }
    }
    s_thr[t].stack = name_listed(s_thr[t].name, s_stack_name);
}

/* Opens the process's threads not seen yet (not this one), and reads every
 * thread's name again: a thread is often named after it starts. */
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
    for (i = 0; i < s_nthr; i++)
        sampler_thread_name(i);
}

#ifdef _MSC_VER
#if defined(_M_X64) || defined(_M_AMD64)
/* The return addresses above a stopped thread's context, walked from a copy
 * of its registers after it runs again: unwinding while it is stopped could
 * wait on a lock it holds (the loader's function tables). Its stack may
 * change meanwhile -- a thread blocked in a wait, which is what a stall
 * shows, does not move -- so a bad read just ends the walk. */
static int sampler_unwind(CONTEXT *c, uint64_t *pc, int max)
{
    int n = 0;
    __try {
        while (n < max && c->Rip) {
            DWORD64 base = 0, frame = 0;
            PVOID hd = NULL;
            PRUNTIME_FUNCTION fe;
            pc[n++] = c->Rip;
            fe = RtlLookupFunctionEntry(c->Rip, &base, NULL);
            if (fe) {
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c->Rip, fe, c, &hd, &frame, NULL);
            } else {
                c->Rip = *(DWORD64 *)c->Rsp;       /* a leaf: the return address */
                c->Rsp += 8;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}
#elif defined(_M_IX86)
/* x86 has no unwind tables to consult, so the walk follows the EBP frame
 * chain instead: each frame keeps the caller's frame pointer at [fp] and
 * the return address at [fp + 4]. Only aligned, above-the-current reads
 * are taken, inside the stack's committed pages: code built without frame
 * pointers leaves any value in EBP, and reading through it raised hundreds
 * of faults a session, each logged as a crash. The SEH clause stays for a
 * stack that goes away meanwhile. */
static int sampler_unwind(CONTEXT *c, uint64_t *pc, int max)
{
    int n = 0;
    DWORD p = c->Eip, fp = c->Ebp, top;
    MEMORY_BASIC_INFORMATION mi;

    if (!VirtualQuery((LPCVOID)(ULONG_PTR)c->Esp, &mi, sizeof mi))
        return 0;
    top = (DWORD)(ULONG_PTR)mi.BaseAddress + (DWORD)mi.RegionSize;
    __try {
        while (n < max && p) {
            DWORD next;
            pc[n++] = p;
            if (fp < c->Esp || fp > top - 8 || (fp & 3))
                break;
            next = ((DWORD *)fp)[0];
            if (next <= fp)
                break;
            p = ((DWORD *)fp)[1];
            fp = next;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}
#endif
#endif

static void sampler_write(DWORD seconds)
{
    HMODULE mods[512];
    DWORD need = 0, m;
    FILE *f = fopen(s_out, "w");
    uint32_t i, k, nmarks;
    int t;

    if (!f) {
        fprintf(stderr, "[SAMPLE] cannot write %s\n", s_out);
        return;
    }
    fprintf(f, "# xboxrecomp host samples 2\n");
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
        sampler_thread_name(t);
        fprintf(f, "thread %d %lu %u %s\n", t, (unsigned long)s_thr[t].tid, s_thr[t].samples,
                s_thr[t].name[0] ? s_thr[t].name : "-");
    }
    for (i = 0; i < SAMPLER_TABLE_SIZE; i++)
        if (s_table[i].thread)
            fprintf(f, "sample %u %llx %u\n", s_table[i].thread - 1,
                    (unsigned long long)s_table[i].addr, s_table[i].count);
    for (i = 0; s_stacks && i < s_nstacks && i < SAMPLER_STACKS; i++) {
        const StackSample *s = &s_stacks[i];
        fprintf(f, "stack %llu %u", (unsigned long long)s->us, s->thread);
        for (k = 0; k < s->n; k++)
            fprintf(f, " %llx", (unsigned long long)s->pc[k]);
        fputc('\n', f);
    }
    nmarks = (uint32_t)s_nmarks;
    for (i = 0; s_marks && i < nmarks && i < SAMPLER_MARKS; i++)
        fprintf(f, "mark %llu %u\n", (unsigned long long)s_marks[i].us, s_marks[i].tag);
    fclose(f);
    fprintf(stderr, "[SAMPLE] %lu s of samples from %d threads written to %s (%u stacks, %u marks)\n",
            (unsigned long)seconds, s_nthr, s_out, s_nstacks, nmarks);
}

/* Spike mode: the window around s_spike_us into <out>-spike-NN.txt. Runs
 * on the sampler thread, so the stack ring does not move meanwhile; marks
 * may (a flip or two), which only adds flips at the window's end. */
static void sampler_write_spike(void)
{
    HMODULE mods[512];
    DWORD need = 0, m;
    char path[MAX_PATH + 32];
    const char *dot = strrchr(s_out, '.');
    uint64_t lo = s_spike_us > (uint64_t)s_spike_before_s * 1000000 ?
                  s_spike_us - (uint64_t)s_spike_before_s * 1000000 : 0;
    uint64_t hi = s_spike_us + (uint64_t)s_spike_after_s * 1000000;
    uint32_t i, k, first, n, nm, mfirst, written = 0;
    FILE *f;
    int t;

    if (dot && !strchr(dot, '\\') && !strchr(dot, '/'))
        snprintf(path, sizeof path, "%.*s-spike-%02u%s", (int)(dot - s_out), s_out, s_spikes, dot);
    else
        snprintf(path, sizeof path, "%s-spike-%02u", s_out, s_spikes);
    f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[SAMPLE] cannot write %s\n", path);
        return;
    }
    fprintf(f, "# xboxrecomp host samples 2\n");
    fprintf(f, "period_ms %lu seconds %lu dropped %llu\n", (unsigned long)s_period_ms,
            (unsigned long)(s_spike_before_s + s_spike_after_s), (unsigned long long)s_dropped);
    fprintf(f, "spike %llu %s\n", (unsigned long long)s_spike_us, s_spike_why);
    if (K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need)) {
        for (m = 0; m < need / sizeof(HMODULE) && m < 512; m++) {
            MODULEINFO mi;
            char mp[MAX_PATH];
            if (K32GetModuleInformation(GetCurrentProcess(), mods[m], &mi, sizeof mi) &&
                GetModuleFileNameA(mods[m], mp, sizeof mp))
                fprintf(f, "module %llx %lx %s\n", (unsigned long long)(uintptr_t)mi.lpBaseOfDll,
                        (unsigned long)mi.SizeOfImage, mp);
        }
    }
    for (t = 0; t < s_nthr; t++)
        fprintf(f, "thread %d %lu %u %s\n", t, (unsigned long)s_thr[t].tid, s_thr[t].samples,
                s_thr[t].name[0] ? s_thr[t].name : "-");
    n = s_nstacks < SAMPLER_STACKS ? s_nstacks : SAMPLER_STACKS;
    first = s_nstacks - n;
    for (i = 0; s_stacks && i < n; i++) {
        const StackSample *s = &s_stacks[(first + i) % SAMPLER_STACKS];
        if (s->us < lo || s->us > hi || !s->n)
            continue;
        fprintf(f, "sample %u %llx 1\n", s->thread, (unsigned long long)s->pc[0]);
        fprintf(f, "stack %llu %u", (unsigned long long)s->us, s->thread);
        for (k = 0; k < s->n; k++)
            fprintf(f, " %llx", (unsigned long long)s->pc[k]);
        fputc('\n', f);
        written++;
    }
    nm = (uint32_t)s_nmarks;
    n = nm < SAMPLER_MARKS ? nm : SAMPLER_MARKS;
    mfirst = nm - n;
    for (i = 0; s_marks && i < n; i++) {
        const SampleMark *mk = &s_marks[(mfirst + i) % SAMPLER_MARKS];
        if (mk->us >= lo && mk->us <= hi)
            fprintf(f, "mark %llu %u\n", (unsigned long long)mk->us, mk->tag);
    }
    fclose(f);
    fprintf(stderr, "[SAMPLE] spike %u (%s) at %.1f s: %u stacks of %lu s around it in %s\n",
            s_spikes, s_spike_why, s_spike_us / 1e6, written,
            (unsigned long)(s_spike_before_s + s_spike_after_s), path);
}

/* Called for every flip (spike_log): sets off a spike file in spike mode. */
void host_sampler_frame(double ms)
{
    static uint64_t w0;
    static uint32_t wn;
    uint64_t now;
    char why[96];

    if (!s_ring || !s_running || s_spikes >= s_spike_max)
        return;
    now = sampler_now_us();
    why[0] = 0;
    if (s_spike_ms && ms >= s_spike_ms)
        snprintf(why, sizeof why, "frame %.0f ms", ms);
    if (!w0)
        w0 = now;
    wn++;
    if (now - w0 >= 1000000) {
        double fps = wn * 1e6 / (double)(now - w0);
        if (!why[0] && s_low_fps && fps < s_low_fps)
            snprintf(why, sizeof why, "%.0f fps over %.1f s", fps, (now - w0) / 1e6);
        w0 = now;
        wn = 0;
    }
    /* One file per stretch: the next at least the window's length later. */
    if (!why[0] || s_spike_pending ||
        (s_spike_last_us && now - s_spike_last_us < (uint64_t)(s_spike_before_s + s_spike_after_s) * 1000000))
        return;
    snprintf(s_spike_why, sizeof s_spike_why, "%s", why);
    s_spike_us = now;
    s_spike_last_us = now;
    InterlockedExchange(&s_spike_pending, 1);
}

static DWORD WINAPI sampler_thread(LPVOID arg)
{
    ULONGLONG start, next_refresh = 0, next_write;
    (void)arg;
    Sleep(s_delay_s * 1000);
    timeBeginPeriod(1);
    QueryPerformanceFrequency(&s_freq);
    QueryPerformanceCounter(&s_t0);
    InterlockedExchange(&s_running, 1);
    start = GetTickCount64();
    next_write = start + 30000;
    fprintf(stderr, "[SAMPLE] sampling every %lu ms for %lu s%s%s\n",
            (unsigned long)s_period_ms, (unsigned long)s_secs,
            s_stack_name[0] ? ", stacks of threads named *" : "", s_stack_name);
    while (s_ring || GetTickCount64() - start < (ULONGLONG)s_secs * 1000) {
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
            c.ContextFlags = s_thr[t].stack ? (CONTEXT_CONTROL | CONTEXT_INTEGER) : CONTEXT_CONTROL;
            if (GetThreadContext(s_thr[t].h, &c))
#if defined(_M_X64) || defined(_M_AMD64)
                addr = c.Rip;
#elif defined(_M_IX86)
                addr = c.Eip;
#endif
            ResumeThread(s_thr[t].h);
            if (!addr)
                continue;
            sampler_add((uint32_t)t, addr);
            s_thr[t].samples++;
#ifdef _MSC_VER
            if (s_thr[t].stack && s_stacks && (s_ring || s_nstacks < SAMPLER_STACKS)) {
                StackSample *s = &s_stacks[s_nstacks++ % SAMPLER_STACKS];
                s->us = sampler_now_us();
                s->thread = (uint16_t)t;
                s->n = (uint8_t)sampler_unwind(&c, s->pc, SAMPLER_STACK_DEPTH);
            }
#endif
        }
        /* What there is so far, every 30 s: a run closed before the window
         * ends keeps its samples. */
        if (!s_ring && GetTickCount64() >= next_write) {
            sampler_write((DWORD)((GetTickCount64() - start) / 1000));
            next_write = GetTickCount64() + 30000;
        }
        if (s_ring && s_spike_pending &&
            sampler_now_us() >= s_spike_us + (uint64_t)s_spike_after_s * 1000000) {
            s_spikes++;
            sampler_write_spike();
            InterlockedExchange(&s_spike_pending, 0);
        }
        Sleep(s_period_ms);
    }
    InterlockedExchange(&s_running, 0);
    timeEndPeriod(1);
    sampler_write(s_secs);
    return 0;
}

void host_sampler_mark(uint32_t tag)
{
    LONG i;
    if (!s_marks || !s_running)
        return;
    i = InterlockedIncrement(&s_nmarks) - 1;
    if (s_ring || i < (LONG)SAMPLER_MARKS) {
        SampleMark *mk = &s_marks[(uint32_t)i % SAMPLER_MARKS];
        mk->us = sampler_now_us();
        mk->tag = tag;
    }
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
    if ((v = getenv("RECOMP_SAMPLE_STACK")) && *v)
        snprintf(s_stack_name, sizeof s_stack_name, "%s", v);
    if ((v = getenv("RECOMP_SAMPLE_SPIKE_MS")) && *v)
        s_spike_ms = (DWORD)strtoul(v, NULL, 10);
    if ((v = getenv("RECOMP_SAMPLE_LOW_FPS")) && *v)
        s_low_fps = (DWORD)strtoul(v, NULL, 10);
    if ((v = getenv("RECOMP_SAMPLE_SPIKE_FILES")) && *v)
        s_spike_max = (DWORD)strtoul(v, NULL, 10);
    s_ring = (s_spike_ms || s_low_fps) && s_stack_name[0];
    s_table = (SampleEntry *)calloc(SAMPLER_TABLE_SIZE, sizeof(SampleEntry));
    if (!s_table)
        return;
    s_marks = (SampleMark *)calloc(SAMPLER_MARKS, sizeof(SampleMark));
    if (s_stack_name[0])
        s_stacks = (StackSample *)calloc(SAMPLER_STACKS, sizeof(StackSample));
    h = CreateThread(NULL, 0, sampler_thread, NULL, 0, NULL);
    if (h) {
        SetThreadPriority(h, THREAD_PRIORITY_HIGHEST);
        CloseHandle(h);
    }
}

#ifdef _MSC_VER
/* "module+0xoffset" for a code address, or the bare address. */
static void stacks_where(uint64_t pc, char *out, size_t n)
{
    HMODULE m = NULL;
    char path[MAX_PATH];
    const char *base;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)(uintptr_t)pc, &m) && m &&
        GetModuleFileNameA(m, path, sizeof path)) {
        base = strrchr(path, '\\');
        base = base ? base + 1 : path;
        snprintf(out, n, "%s+0x%llx", base, (unsigned long long)(pc - (uint64_t)(uintptr_t)m));
    } else {
        snprintf(out, n, "0x%llx", (unsigned long long)pc);
    }
}
#endif

void host_stacks_log(const char *tag, unsigned long focus_tid, int all)
{
#ifdef _MSC_VER
#define STACKS_MAX_THREADS 256
#define STACKS_DEPTH       24
    static struct {
        DWORD tid;
        HANDLE h;
        CONTEXT c;
        int ok, n;
        uint64_t pc[STACKS_DEPTH];
        char name[64];
    } t[STACKS_MAX_THREADS];
    static volatile LONG busy;
    typedef HRESULT (WINAPI *get_desc_fn)(HANDLE, PWSTR *);
    get_desc_fn get_desc;
    DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
    HANDLE snap;
    THREADENTRY32 te;
    int nt = 0, i, k;

    if (InterlockedExchange(&busy, 1))
        return;                         /* one dump at a time */
    get_desc = (get_desc_fn)(void (*)(void))
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription");
    snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        InterlockedExchange(&busy, 0);
        return;
    }
    te.dwSize = sizeof te;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID == pid && te.th32ThreadID != self &&
                (all || te.th32ThreadID == (DWORD)focus_tid) && nt < STACKS_MAX_THREADS) {
                t[nt].tid = te.th32ThreadID;
                t[nt].h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                     THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
                if (t[nt].h)
                    nt++;
            }
            te.dwSize = sizeof te;
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    /* Names first: GetThreadDescription allocates, which must not happen
     * while a thread that may hold the heap's lock is stopped. */
    for (i = 0; i < nt; i++) {
        PWSTR desc = NULL;
        t[i].name[0] = 0;
        if (get_desc && SUCCEEDED(get_desc(t[i].h, &desc)) && desc) {
            WideCharToMultiByte(CP_UTF8, 0, desc, -1, t[i].name, sizeof t[i].name, NULL, NULL);
            LocalFree(desc);
        }
    }
    /* Registers: each thread stopped in turn, only to copy them. */
    for (i = 0; i < nt; i++) {
        t[i].ok = 0;
        if (SuspendThread(t[i].h) == (DWORD)-1)
            continue;
        t[i].c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        t[i].ok = GetThreadContext(t[i].h, &t[i].c) ? 1 : 0;
        ResumeThread(t[i].h);
    }
    /* The walks, from the copies (sampler_unwind): a thread blocked in a
     * wait, which is what a stall shows, has not moved meanwhile. */
    for (i = 0; i < nt; i++)
        t[i].n = t[i].ok ? sampler_unwind(&t[i].c, t[i].pc, STACKS_DEPTH) : 0;
    for (i = 0; i < nt; i++) {
        char line[2048], where[96];
        int len = snprintf(line, sizeof line, "  [STACKS] %s %s tid %lu:", tag,
                           t[i].name[0] ? t[i].name : "-", (unsigned long)t[i].tid);
        for (k = 0; k < t[i].n && len < (int)sizeof line - 100; k++) {
            stacks_where(t[i].pc[k], where, sizeof where);
            len += snprintf(line + len, sizeof line - (size_t)len, " %s", where);
        }
        if (!t[i].ok)
            snprintf(line + len, sizeof line - (size_t)len, " (registers not read)");
        fprintf(stderr, "%s\n", line);
        CloseHandle(t[i].h);
    }
    fflush(stderr);
    InterlockedExchange(&busy, 0);
#undef STACKS_MAX_THREADS
#undef STACKS_DEPTH
#else
    (void)tag; (void)focus_tid; (void)all;
#endif
}

#else

void host_stacks_log(const char *tag, unsigned long focus_tid, int all)
{
    (void)tag; (void)focus_tid; (void)all;
}

void host_sampler_start_from_env(void)
{
}

void host_sampler_mark(uint32_t tag)
{
    (void)tag;
}

void host_sampler_frame(double ms)
{
    (void)ms;
}

#endif
