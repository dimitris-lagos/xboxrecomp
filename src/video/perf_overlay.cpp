/*
 * Performance overlay (perf_overlay.h).
 *
 * Drawn with Direct2D/DirectWrite on the swap chain's back buffer, after the
 * frame and before Present. The frame time is the interval between Presents.
 * The slower figures come from a sampling thread once a second:
 *   CPU      process time (all threads) over wall time, per cent of the whole
 *            machine (100% = every logical processor busy)
 *   threads  the process's threads (Toolhelp snapshot)
 *   GPU      the "GPU Engine" performance counters Task Manager shows: the
 *            busiest engine type of this process (3D, compute, copy ...)
 *   VRAM     DXGI's local video memory in use by this process, and its budget
 */
#include "perf_overlay.h"
#include "../platform/host_dll.h"   /* optional DLLs on older Windows */

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <d2d1.h>
#include <dwrite.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "../platform/host_thread_name.h"
#include "../platform/recomp_settings.h"

#define HISTORY 240

static ID2D1Factory *s_d2d;
static IDWriteFactory *s_dw;
static IDWriteTextFormat *s_font;
static ID2D1RenderTarget *s_rt;
static ID2D1SolidColorBrush *s_bg, *s_fg, *s_line, *s_grid, *s_warn;
static float s_font_px;

static double s_hist[HISTORY];
static int s_pos, s_count;
static LARGE_INTEGER s_last, s_freq;

/* Written by the sampling thread, read by the presenting one. */
static volatile LONG s_cpu_x10, s_gpu_x10, s_threads, s_vram_mb, s_budget_mb;
static volatile LONG s_sysmem_mb;   /* the process's GPU allocations in system memory */
static IDXGIAdapter3 *s_adapter;
static HANDLE s_sampler;
static volatile LONG s_asked;            /* frames that wanted the figures */

int perf_overlay_enabled(void)
{
    static unsigned seen;
    static int on;
    if (recomp_settings_new(&seen)) {
        const char *e = getenv("RECOMP_PERF_OVERLAY");
        on = e && *e == '1';
    }
    return on;
}

/* ---- sampling thread ----------------------------------------------------- */

static ULONGLONG ft64(FILETIME f)
{
    return ((ULONGLONG)f.dwHighDateTime << 32) | f.dwLowDateTime;
}

/* The GPU counters of this process's engines: the wildcard is expanded to
 * the exact instances once (and again every 30 s, as engines come and go),
 * and only those are collected. Collecting the wildcard itself re-enumerated
 * every GPU engine of every process at each sample. */
#define GPU_MAX 64
typedef struct {
    PDH_HQUERY q;
    PDH_HCOUNTER c[GPU_MAX];
    wchar_t type[GPU_MAX][24];
    int n;
} GpuQuery;

static void gpu_query_build(GpuQuery *g, DWORD pid)
{
    wchar_t pattern[128], *list = NULL, *s;
    DWORD len = 0;

    if (g->q)
        PdhCloseQuery(g->q);
    memset(g, 0, sizeof *g);
    swprintf(pattern, 128, L"\\GPU Engine(pid_%lu_*)\\Utilization Percentage", pid);
    /* Counter paths are localised (a Greek Windows names them in Greek):
     * the English path goes through PdhAddEnglishCounter, whose counter
     * reports the local path that PdhExpandWildCardPath understands. */
    {
        PDH_HQUERY tq = NULL;
        PDH_HCOUNTER tc = NULL;
        DWORD isz = 0;
        if (PdhOpenQueryW(NULL, 0, &tq) == ERROR_SUCCESS
            && PdhAddEnglishCounterW(tq, pattern, 0, &tc) == ERROR_SUCCESS
            && PdhGetCounterInfoW(tc, FALSE, &isz, NULL) == (PDH_STATUS)PDH_MORE_DATA && isz) {
            PDH_COUNTER_INFO_W *ci = (PDH_COUNTER_INFO_W *)malloc(isz);
            if (ci && PdhGetCounterInfoW(tc, FALSE, &isz, ci) == ERROR_SUCCESS && ci->szFullPath)
                wcsncpy(pattern, ci->szFullPath, 127), pattern[127] = 0;
            free(ci);
        }
        if (tq)
            PdhCloseQuery(tq);
    }
    if (PdhExpandWildCardPathW(NULL, pattern, NULL, &len, 0) != (PDH_STATUS)PDH_MORE_DATA || !len)
        return;
    list = (wchar_t *)malloc(len * sizeof(wchar_t));
    if (!list || PdhExpandWildCardPathW(NULL, pattern, list, &len, 0) != ERROR_SUCCESS
        || PdhOpenQueryW(NULL, 0, &g->q) != ERROR_SUCCESS) {
        free(list);
        g->q = NULL;
        return;
    }
    for (s = list; *s && g->n < GPU_MAX; s += wcslen(s) + 1) {
        const wchar_t *e = wcsstr(s, L"engtype_");
        size_t k = 0;
        if (!e || PdhAddCounterW(g->q, s, 0, &g->c[g->n]) != ERROR_SUCCESS)
            continue;
        for (e += 8; *e && *e != L')' && k < 23; e++)
            g->type[g->n][k++] = *e;
        g->type[g->n][k] = 0;
        g->n++;
    }
    free(list);
    PdhCollectQueryData(g->q);
}

/* The busiest engine type's total for this process (Task Manager's figure). */
static double gpu_query_sample(GpuQuery *g)
{
    double sums[GPU_MAX], best = 0.0;
    int i, j;

    if (!g->q || PdhCollectQueryData(g->q) != ERROR_SUCCESS)
        return -1.0;
    for (i = 0; i < g->n; i++) {
        PDH_FMT_COUNTERVALUE v;
        sums[i] = 0.0;
        if (PdhGetFormattedCounterValue(g->c[i], PDH_FMT_DOUBLE, NULL, &v) != ERROR_SUCCESS
            || v.CStatus != ERROR_SUCCESS)
            continue;
        for (j = 0; j < i; j++)               /* add into the first of its type */
            if (!wcscmp(g->type[j], g->type[i]))
                break;
        sums[j] += v.doubleValue;
    }
    for (i = 0; i < g->n; i++)
        if (sums[i] > best)
            best = sums[i];
    return best > 100.0 ? 100.0 : best;
}

/* Every 2 s: CPU, GPU and VRAM; the thread count every 10 s (a Toolhelp
 * snapshot lists every thread of the system). The thread runs at idle
 * priority and costs well under a millisecond a sample. */
static DWORD WINAPI sampler_proc(void *arg)
{
    GpuQuery gq;
    ULONGLONG last_cpu = 0, last_wall = 0;
    SYSTEM_INFO si;
    DWORD pid = GetCurrentProcessId();
    unsigned tick = 0;
    LONG asked = 0;
    const char *ge = getenv("RECOMP_PERF_OVERLAY_GPU");   /* diagnosis: 0 = no GPU counters */
    int gpu_on = !(ge && *ge == '0');
    (void)arg;

    host_thread_name(GetCurrentThread(), L"perf-overlay");
    GetSystemInfo(&si);
    memset(&gq, 0, sizeof gq);
    for (;; tick++) {
        FILETIME cr, ex, k, u, now;
        ULONGLONG cpu, wall;

        while (s_asked == asked)               /* switched off, or no frames */
            Sleep(500);
        asked = s_asked;
        if (gpu_on && tick % 15 == 0)          /* every 30 s */
            gpu_query_build(&gq, pid);
        Sleep(2000);
        LARGE_INTEGER t0, t1, fq;
        QueryPerformanceCounter(&t0);
        GetProcessTimes(GetCurrentProcess(), &cr, &ex, &k, &u);
        GetSystemTimeAsFileTime(&now);
        cpu = ft64(k) + ft64(u);
        wall = ft64(now);
        if (last_wall && wall > last_wall)
            InterlockedExchange(&s_cpu_x10, (LONG)((cpu - last_cpu) * 1000ull
                                / ((wall - last_wall) * si.dwNumberOfProcessors)));
        last_cpu = cpu; last_wall = wall;

        if (tick % 5 == 0) {
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (snap != INVALID_HANDLE_VALUE) {
                THREADENTRY32 te;
                LONG n = 0;
                te.dwSize = sizeof te;
                if (Thread32First(snap, &te))
                    do {
                        if (te.th32OwnerProcessID == pid)
                            n++;
                    } while (Thread32Next(snap, &te));
                CloseHandle(snap);
                InterlockedExchange(&s_threads, n);
            }
        }
        if (gpu_on) {
            double g = gpu_query_sample(&gq);
            if (g >= 0.0)
                InterlockedExchange(&s_gpu_x10, (LONG)(g * 10.0));
        }
        if (s_adapter) {
            DXGI_QUERY_VIDEO_MEMORY_INFO mi;
            if (SUCCEEDED(s_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi))) {
                InterlockedExchange(&s_vram_mb, (LONG)(mi.CurrentUsage >> 20));
                InterlockedExchange(&s_budget_mb, (LONG)(mi.Budget >> 20));
            }
            if (SUCCEEDED(s_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &mi)))
                InterlockedExchange(&s_sysmem_mb, (LONG)(mi.CurrentUsage >> 20));
        }
        QueryPerformanceCounter(&t1);
        QueryPerformanceFrequency(&fq);
        if (tick % 15 == 1)
            fprintf(stderr, "  [OVERLAY] sample took %.2f ms (%d GPU counters)%c",
                    (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart, gq.n, 10);
    }
}

/* ---- drawing ------------------------------------------------------------ */

static int init_once(ID3D11Device *dev)
{
    static int state;                      /* 0 not yet, 1 ready, -1 failed */
    if (state)
        return state > 0;
    state = -1;
    if (!host_dll_present("d2d1.dll") || !host_dll_present("dwrite.dll"))
        return 0;
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory),
                                 NULL, (void **)&s_d2d)))
        return 0;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   (IUnknown **)&s_dw)))
        return 0;
    {
        IDXGIDevice *dd = NULL;
        IDXGIAdapter *ad = NULL;
        if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&dd))
            && SUCCEEDED(dd->GetAdapter(&ad)))
            ad->QueryInterface(__uuidof(IDXGIAdapter3), (void **)&s_adapter);
        if (ad) ad->Release();
        if (dd) dd->Release();
    }
    QueryPerformanceFrequency(&s_freq);
    s_sampler = CreateThread(NULL, 0, sampler_proc, NULL, 0, NULL);
    if (s_sampler)
        SetThreadPriority(s_sampler, THREAD_PRIORITY_IDLE);
    state = 1;
    return 1;
}

void perf_overlay_release_target(void)
{
    if (s_bg) { s_bg->Release(); s_bg = NULL; }
    if (s_fg) { s_fg->Release(); s_fg = NULL; }
    if (s_line) { s_line->Release(); s_line = NULL; }
    if (s_grid) { s_grid->Release(); s_grid = NULL; }
    if (s_warn) { s_warn->Release(); s_warn = NULL; }
    if (s_font) { s_font->Release(); s_font = NULL; }
    if (s_rt) { s_rt->Release(); s_rt = NULL; }
}

static int make_target(IDXGISwapChain *chain)
{
    IDXGISurface *surf = NULL;
    DXGI_SURFACE_DESC sd;
    D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);

    if (FAILED(chain->GetBuffer(0, __uuidof(IDXGISurface), (void **)&surf)))
        return 0;
    surf->GetDesc(&sd);
    if (FAILED(s_d2d->CreateDxgiSurfaceRenderTarget(surf, &p, &s_rt))) {
        surf->Release();
        return 0;
    }
    surf->Release();
    /* Text size follows the window: 14 px at 1080 lines. */
    s_font_px = (float)sd.Height / 1080.0f * 15.0f;
    if (s_font_px < 11.0f) s_font_px = 11.0f;
    s_dw->CreateTextFormat(L"Consolas", NULL, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
                           DWRITE_FONT_STRETCH_NORMAL, s_font_px, L"en-us", &s_font);
    s_rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.62f), &s_bg);
    s_rt->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.95f, 0.95f, 1.0f), &s_fg);
    s_rt->CreateSolidColorBrush(D2D1::ColorF(0.35f, 0.95f, 0.45f, 1.0f), &s_line);
    s_rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.25f), &s_grid);
    s_rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.45f, 0.3f, 1.0f), &s_warn);
    return s_font && s_bg && s_fg && s_line && s_grid && s_warn;
}

static void text(const wchar_t *s, float x, float y, float w, float h, ID2D1Brush *b)
{
    s_rt->DrawText(s, (UINT32)wcslen(s), s_font, D2D1::RectF(x, y, x + w, y + h), b);
}

void perf_overlay_frame(ID3D11Device *dev, IDXGISwapChain *chain)
{
    LARGE_INTEGER now;
    double ms = 0.0, avg = 0.0, worst = 0.0, scale;
    float x0, y0, gw, gh, lh, pad;
    wchar_t buf[128];
    int i, n;

    if (!perf_overlay_enabled() || !init_once(dev)) {
        s_last.QuadPart = 0;            /* switched on later, that gap is no frame */
        return;
    }
    InterlockedIncrement(&s_asked);
    QueryPerformanceCounter(&now);
    if (s_last.QuadPart) {
        ms = (double)(now.QuadPart - s_last.QuadPart) * 1000.0 / (double)s_freq.QuadPart;
        s_hist[s_pos] = ms;
        s_pos = (s_pos + 1) % HISTORY;
        if (s_count < HISTORY) s_count++;
    }
    s_last = now;
    {
        /* Diagnosis in the log: frames over twice the recent average. */
        static double avg_ms = 0.0, t_acc = 0.0;
        static unsigned spikes, frames;
        if (ms > 0.0) {
            avg_ms = avg_ms ? avg_ms * 0.98 + ms * 0.02 : ms;
            frames++;
            if (ms > avg_ms * 2.0 && ms > 4.0)
                spikes++;
            t_acc += ms;
            if (t_acc >= 10000.0) {
                fprintf(stderr, "  [OVERLAY] %u frames in %.1f s, %u over twice the average;"
                        " GPU memory %ld MB local (budget %ld), %ld MB in system memory;"
                        " GPU busiest engine %.1f %%, process CPU %.1f %%\n",
                        frames, t_acc / 1000.0, spikes, (long)s_vram_mb, (long)s_budget_mb,
                        (long)s_sysmem_mb, s_gpu_x10 / 10.0, s_cpu_x10 / 10.0);
                t_acc = 0.0; frames = spikes = 0;
            }
        }
    }
    if (!s_rt && !make_target(chain)) {
        perf_overlay_release_target();
        return;
    }
    n = s_count;
    for (i = 0; i < n; i++) {
        double v = s_hist[(s_pos - 1 - i + HISTORY) % HISTORY];
        avg += v;
        if (v > worst) worst = v;
    }
    avg = n ? avg / n : 0.0;
    /* The graph's scale: 33.3 ms, or the worst frame shown if longer. */
    scale = worst > 33.4 ? worst : 33.4;
    {
        /* The figures change twice a second, as the mean frame time and
         * rate over that half second: a value redrawn every frame cannot be
         * read. The graph stays per frame, where a spike shows. */
        static double acc_ms, shown_ms, shown_avg, shown_worst;
        static unsigned acc_n;
        acc_ms += ms;
        acc_n++;
        if (acc_ms >= 500.0 || !shown_ms) {
            shown_ms = acc_n ? acc_ms / acc_n : ms;
            shown_avg = avg;
            shown_worst = worst;
            acc_ms = 0.0;
            acc_n = 0;
        }
        ms = shown_ms;
        avg = shown_avg;
        worst = shown_worst;
    }

    pad = s_font_px * 0.5f;
    lh = s_font_px * 1.25f;
    gw = s_font_px * 20.0f;
    gh = s_font_px * 5.0f;
    x0 = pad; y0 = pad;
    s_rt->BeginDraw();
    s_rt->FillRectangle(D2D1::RectF(x0, y0, x0 + gw + pad * 2 + s_font_px * 9.0f,
                                    y0 + gh + pad * 3 + lh * 4), s_bg);
    /* graph with 16.7 / 33.3 ms guides */
    {
        float gx = x0 + pad, gy = y0 + pad;
        float y16 = gy + gh - (float)(16.67 / scale) * gh, y33 = gy + gh - (float)(33.33 / scale) * gh;
        s_rt->DrawLine(D2D1::Point2F(gx, y16), D2D1::Point2F(gx + gw, y16), s_grid, 1.0f);
        s_rt->DrawLine(D2D1::Point2F(gx, y33), D2D1::Point2F(gx + gw, y33), s_grid, 1.0f);
        s_rt->DrawRectangle(D2D1::RectF(gx, gy, gx + gw, gy + gh), s_grid, 1.0f);
        for (i = 1; i < n; i++) {
            double a = s_hist[(s_pos - n + i - 1 + HISTORY) % HISTORY];
            double b = s_hist[(s_pos - n + i + HISTORY) % HISTORY];
            float xa = gx + gw * (float)(i - 1) / (HISTORY - 1);
            float xb = gx + gw * (float)i / (HISTORY - 1);
            float ya = gy + gh - (float)(a / scale) * gh, yb = gy + gh - (float)(b / scale) * gh;
            s_rt->DrawLine(D2D1::Point2F(xa, ya), D2D1::Point2F(xb, yb),
                           b > 34.0 ? s_warn : s_line, 1.5f);
        }
        /* figures beside the graph */
        swprintf(buf, 128, L"%5.2f ms", ms);
        text(buf, gx + gw + pad, gy, s_font_px * 9.0f, lh, s_fg);
        swprintf(buf, 128, L"%5.0f fps", ms > 0.0 ? 1000.0 / ms : 0.0);
        text(buf, gx + gw + pad, gy + lh, s_font_px * 9.0f, lh, s_fg);
        swprintf(buf, 128, L"avg %.1f", avg);
        text(buf, gx + gw + pad, gy + lh * 2, s_font_px * 9.0f, lh, s_fg);
        swprintf(buf, 128, L"max %.1f", worst);
        text(buf, gx + gw + pad, gy + lh * 3, s_font_px * 9.0f, lh, worst > 34.0 ? s_warn : s_fg);
    }
    {
        float ty = y0 + gh + pad * 2;
        float tw = gw + s_font_px * 9.0f;
        swprintf(buf, 128, L"VRAM  %ld / %ld MB", s_vram_mb, s_budget_mb);
        text(buf, x0 + pad, ty, tw, lh, s_fg);
        swprintf(buf, 128, L"GPU   %.1f %%", s_gpu_x10 / 10.0);
        text(buf, x0 + pad, ty + lh, tw, lh, s_fg);
        swprintf(buf, 128, L"CPU   %.1f %%", s_cpu_x10 / 10.0);
        text(buf, x0 + pad, ty + lh * 2, tw, lh, s_fg);
        swprintf(buf, 128, L"Threads %ld", s_threads);
        text(buf, x0 + pad, ty + lh * 3, tw, lh, s_fg);
    }
    if (s_rt->EndDraw() == (HRESULT)D2DERR_RECREATE_TARGET)
        perf_overlay_release_target();
}
