/*
 * The NV2A executor's D3D11 back end, phase A. See nv2a_d3d11.h for what it
 * covers and nv2a_gpu_backend.h for the contract.
 *
 * Shape of a draw:
 *   - vertices: the guest bytes of vertices first..first+n-1 as stored,
 *     copied into one dynamic buffer (arrays that share memory, as an
 *     interleaved stream does, are copied once); the vertex shader pulls and
 *     decodes each attribute itself (nv_attr, the same rules as
 *     nv2a_gpu_attr_decode); attributes without an array carry their current
 *     value. Indices are rebased to `first` and expanded to a triangle list
 *     (D3D11 has no fans, quads or polygons).
 *   - transform: a vertex program becomes HLSL through nv2a_vsh_hlsl.c and
 *     is compiled once per distinct program; fixed function and screen-space
 *     batches share one built-in shader driven by a constant buffer.
 *     Either way the shader ends the way the CPU path does: a position in
 *     logical surface pixels, scaled by the anti-aliasing factor, then
 *     mapped to D3D clip space by multiplying back by w so the GPU clips and
 *     interpolates perspective-correctly.
 *   - pixels: stage 0 texel * diffuse (the CPU path's stand-in for the
 *     combiners), alpha test in the shader, blend/depth/stencil as state.
 *   - targets: one B8G8R8A8 texture per guest colour surface and one D24S8
 *     per depth surface, created at first use (a 32-bit linear colour target
 *     starts from what guest memory holds). The flip reads the finished one
 *     back and hands the window a frame.
 *
 * ponytail: vertex bytes copied per draw (not cached while unchanged) and a
 * full constant upload; textures re-hashed once per frame and decoded through the
 * executor's per-texel sampler; one readback per flip. Phase D replaces
 * these (native input formats, buffer and dirty-page caching, a shared
 * texture with the presenter).
 */
#if defined(_WIN32)
#define COBJMACROS
#include <windows.h>
#include "../platform/host_dll.h"   /* optional DLLs on older Windows */
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_5.h>
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_d3d11.h"
#include "nv2a_index_lists.h"         /* NV2A_INDEX_LIST_ENTRIES */
#include "nv2a_index_pack.h"
#include "frame_times.h"
#include "guest_dirty.h"
#include "recomp_incident.h"
#include "nv2a_vsh_hlsl.h"
#include "nv2a_vsh_interp.h"
#include "../platform/host_thread_name.h"
#include "../platform/recomp_log.h"    /* recomp_log_on: who reads the timing */
#include "../platform/recomp_settings.h"
#include "perf_overlay.h"
#include "pvideo_scanout.h"            /* the PVIDEO register layout */
#include "settings_menu.h"
#include "tex_pack.h"                  /* RECOMP_TEX_DUMP_DIR / RECOMP_TEX_PACK */
#include "../nv2a/nv2a_mmio_hook.h"    /* nv2a_hook_pvideo_snapshot / _consume */
#include "../d3d/d3d8_swizzle.h"      /* d3d8_dxt_decode_texel (the BC volume self-test) */

/* Redundant state filter. Every draw used to bind its shaders, constant
 * buffers, views, samplers and fixed-function states again, ten to fifteen
 * context calls, most of them the same objects as the draw before; each call
 * costs runtime and driver work even when nothing changes. The calls below go
 * through a shadow of what is bound and reach the context only when the value
 * differs. D3D11 holds a reference on what is bound, so a cached pointer can
 * not be reused by a new object while it is still bound.
 * Binding a render target unbinds shader views of the same resource (the
 * runtime's hazard rule), so every OMSetRenderTargets forgets the bound views;
 * code outside this file that draws on the context (the present path, the
 * overlay) runs inside be_flip, which forgets everything after it.
 * RECOMP_NV2A_D3D11_STATE_FILTER=0 sends every call (diagnosis). */
/* Frames the CPU may queue ahead of the GPU (IDXGIDevice1 maximum frame
 * latency). One kept the executor waiting in Present for the GPU every frame:
 * 11 % of its time in a race (profile 2026-11-17), while the title's thread
 * waited on the executor, so CPU and GPU never overlapped. Two lets the next
 * frame's commands be translated while the GPU draws this one; three (the
 * D3D default) once starved the desktop compositor when GPU-bound.
 * Default 1: two adds a frame of input delay.
 * RECOMP_NV2A_D3D11_LATENCY=1..3 (default 1); "alt": 1 and 2 by turns, a
 * second each, for an A/B in one run ([PERF] says which). */
static int s_latency = -1, s_latency_alt;

static int latency_get(void)
{
    if (s_latency < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D11_LATENCY");
        s_latency = 1;
        if (e && *e == 'a')
            s_latency_alt = 1;
        else if (e && atoi(e) >= 1 && atoi(e) <= 3)
            s_latency = atoi(e);
    }
    return s_latency;
}

static void latency_set(ID3D11Device *dev, int n)
{
    IDXGIDevice1 *d1 = NULL;
    s_latency = n;
    if (dev && SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice1, (void **)&d1))) {
        IDXGIDevice1_SetMaximumFrameLatency(d1, (UINT)n);
        IDXGIDevice1_Release(d1);
    }
}

#define SC_SLOTS 16
static struct {
    int on;                                   /* -1 unknown, 0 off, 1 on */
    int alt;                                  /* A/B: toggled every [PERF] second */
    int valid;                                /* the shadow matches the context */
    ID3D11VertexShader *vs; ID3D11PixelShader *ps;
    ID3D11InputLayout *il; D3D11_PRIMITIVE_TOPOLOGY topo;
    ID3D11Buffer *ib; DXGI_FORMAT ib_fmt; UINT ib_off;
    ID3D11Buffer *vcb[SC_SLOTS], *pcb[SC_SLOTS];
    ID3D11ShaderResourceView *vsrv[SC_SLOTS], *psrv[SC_SLOTS];
    ID3D11SamplerState *psmp[SC_SLOTS];
    uint16_t vcb_ok, pcb_ok, vsrv_ok, psrv_ok, psmp_ok;   /* slot bits known */
    ID3D11BlendState *bs; FLOAT bf[4]; UINT bmask;
    ID3D11DepthStencilState *dss; UINT sref;
    ID3D11RasterizerState *rs;
    ID3D11RenderTargetView *rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
    ID3D11DepthStencilView *dsv; UINT rt_n;
    uint8_t vs_ok, ps_ok, il_ok, topo_ok, ib_ok, bs_ok, dss_ok, rs_ok, rt_ok;
    uint64_t sent, skipped;
} s_sc = { -1 };

static int sc_on(void)
{
    if (s_sc.on < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D11_STATE_FILTER");
        s_sc.on = !(e && *e == '0');
        s_sc.alt = e && *e == 'a';   /* "alt": on and off by turns, a second each (A/B) */
    }
    return s_sc.on;
}

/* be_draw's same-state path: the context still holds everything the last
 * full draw set up. Anything else that draws or binds on the context (a
 * clear, a blit, a flip, a surface read) ends it. */
static int s_same_ok;

static void sc_forget(void)
{
    s_same_ok = 0;
    s_sc.vs_ok = s_sc.ps_ok = s_sc.il_ok = s_sc.topo_ok = s_sc.ib_ok = 0;
    s_sc.bs_ok = s_sc.dss_ok = s_sc.rs_ok = s_sc.rt_ok = 0;
    s_sc.vcb_ok = s_sc.pcb_ok = s_sc.vsrv_ok = s_sc.psrv_ok = s_sc.psmp_ok = 0;
}

static void sc_vs(ID3D11DeviceContext *c, ID3D11VertexShader *s, ID3D11ClassInstance *const *ci, UINT n)
{
    if (sc_on() && !n && s_sc.vs_ok && s_sc.vs == s) { s_sc.skipped++; return; }
    c->lpVtbl->VSSetShader(c, s, ci, n);
    s_sc.vs = s; s_sc.vs_ok = !n; s_sc.sent++;
}

static void sc_ps(ID3D11DeviceContext *c, ID3D11PixelShader *s, ID3D11ClassInstance *const *ci, UINT n)
{
    if (sc_on() && !n && s_sc.ps_ok && s_sc.ps == s) { s_sc.skipped++; return; }
    c->lpVtbl->PSSetShader(c, s, ci, n);
    s_sc.ps = s; s_sc.ps_ok = !n; s_sc.sent++;
}

static void sc_il(ID3D11DeviceContext *c, ID3D11InputLayout *l)
{
    if (sc_on() && s_sc.il_ok && s_sc.il == l) { s_sc.skipped++; return; }
    c->lpVtbl->IASetInputLayout(c, l);
    s_sc.il = l; s_sc.il_ok = 1; s_sc.sent++;
}

static void sc_topo(ID3D11DeviceContext *c, D3D11_PRIMITIVE_TOPOLOGY t)
{
    if (sc_on() && s_sc.topo_ok && s_sc.topo == t) { s_sc.skipped++; return; }
    c->lpVtbl->IASetPrimitiveTopology(c, t);
    s_sc.topo = t; s_sc.topo_ok = 1; s_sc.sent++;
}

static void sc_ib(ID3D11DeviceContext *c, ID3D11Buffer *b, DXGI_FORMAT f, UINT off)
{
    if (sc_on() && s_sc.ib_ok && s_sc.ib == b && s_sc.ib_fmt == f && s_sc.ib_off == off) {
        s_sc.skipped++;
        return;
    }
    c->lpVtbl->IASetIndexBuffer(c, b, f, off);
    s_sc.ib = b; s_sc.ib_fmt = f; s_sc.ib_off = off; s_sc.ib_ok = 1; s_sc.sent++;
}

static uint16_t sc_note(void **have, uint16_t ok, UINT start, UINT n, void *const *want)
{
    UINT i;
    for (i = 0; i < n && start + i < SC_SLOTS; i++) {
        have[start + i] = want ? want[i] : NULL;
        ok |= (uint16_t)(1u << (start + i));
    }
    return ok;
}

/* The slots of a range that differ from what is bound, as [*lo, *hi) within
 * it; 0 when none does. A range call sends only that span: a texture change
 * of one stage resent all twelve shader-resource slots (a quarter of the
 * submit thread's time in d3d11.dll). RECOMP_NV2A_D3D11_SC_SPAN=0 sends the
 * whole range. */
static int sc_span(void *const *have, uint16_t ok, UINT start, UINT n, void *const *want,
                   UINT *lo, UINT *hi)
{
    static int span = -1;
    UINT i, a = n, b = 0;
    if (span < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D11_SC_SPAN");
        span = !(e && e[0] == '0');
    }
    *lo = 0;
    *hi = n;
    if (!sc_on() || start + n > SC_SLOTS)
        return 1;
    for (i = 0; i < n; i++)
        if (!(ok & (1u << (start + i))) || have[start + i] != (want ? want[i] : NULL)) {
            if (a == n) a = i;
            b = i + 1;
        }
    if (a == n)
        return 0;
    if (span && want) {
        *lo = a;
        *hi = b;
    }
    return 1;
}

#define SC_RANGE(name, call, arr, okf, T)                                            \
static void name(ID3D11DeviceContext *c, UINT start, UINT n, T *const *v)             \
{                                                                                     \
    UINT lo, hi;                                                                      \
    if (!sc_span((void *const *)s_sc.arr, s_sc.okf, start, n, (void *const *)v, &lo, &hi)) { \
        s_sc.skipped++;                                                               \
        return;                                                                       \
    }                                                                                 \
    c->lpVtbl->call(c, start + lo, hi - lo, v ? v + lo : v);                          \
    s_sc.okf = sc_note((void **)s_sc.arr, s_sc.okf, start + lo, hi - lo,              \
                       (void *const *)(v ? v + lo : v));                              \
    s_sc.sent++;                                                                      \
}
SC_RANGE(sc_vcb, VSSetConstantBuffers, vcb, vcb_ok, ID3D11Buffer)
SC_RANGE(sc_pcb, PSSetConstantBuffers, pcb, pcb_ok, ID3D11Buffer)
SC_RANGE(sc_vsrv, VSSetShaderResources, vsrv, vsrv_ok, ID3D11ShaderResourceView)
SC_RANGE(sc_psrv, PSSetShaderResources, psrv, psrv_ok, ID3D11ShaderResourceView)
SC_RANGE(sc_psmp, PSSetSamplers, psmp, psmp_ok, ID3D11SamplerState)
#undef SC_RANGE

static void sc_bs(ID3D11DeviceContext *c, ID3D11BlendState *b, const FLOAT f[4], UINT mask)
{
    static const FLOAT one[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    const FLOAT *ff = f ? f : one;     /* NULL means a factor of all ones */
    if (sc_on() && s_sc.bs_ok && s_sc.bs == b && s_sc.bmask == mask && !memcmp(s_sc.bf, ff, sizeof s_sc.bf)) {
        s_sc.skipped++;
        return;
    }
    c->lpVtbl->OMSetBlendState(c, b, f, mask);
    s_sc.bs = b; s_sc.bmask = mask; memcpy(s_sc.bf, ff, sizeof s_sc.bf); s_sc.bs_ok = 1; s_sc.sent++;
}

static void sc_dss(ID3D11DeviceContext *c, ID3D11DepthStencilState *d, UINT ref)
{
    if (sc_on() && s_sc.dss_ok && s_sc.dss == d && s_sc.sref == ref) { s_sc.skipped++; return; }
    c->lpVtbl->OMSetDepthStencilState(c, d, ref);
    s_sc.dss = d; s_sc.sref = ref; s_sc.dss_ok = 1; s_sc.sent++;
}

static void sc_rs(ID3D11DeviceContext *c, ID3D11RasterizerState *r)
{
    if (sc_on() && s_sc.rs_ok && s_sc.rs == r) { s_sc.skipped++; return; }
    c->lpVtbl->RSSetState(c, r);
    s_sc.rs = r; s_sc.rs_ok = 1; s_sc.sent++;
}

/* The same targets again change nothing, the views bound for reading
 * included: the runtime unbinds those only when a target is bound. (Binding a
 * view of a bound target unbinds the view, never the target, so the targets
 * the shadow holds stay bound.) It was sent for every full draw. */
static void sc_rt(ID3D11DeviceContext *c, UINT n, ID3D11RenderTargetView *const *rtv, ID3D11DepthStencilView *dsv)
{
    UINT i;
    if (sc_on() && s_sc.rt_ok && s_sc.rt_n == n && s_sc.dsv == dsv
            && n <= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT) {
        for (i = 0; i < n && s_sc.rtv[i] == (rtv ? rtv[i] : NULL); i++)
            ;
        if (i == n) {
            s_sc.skipped++;
            return;
        }
    }
    c->lpVtbl->OMSetRenderTargets(c, n, rtv, dsv);
    s_sc.vsrv_ok = s_sc.psrv_ok = 0;   /* the runtime may have unbound views of these */
    s_sc.rt_ok = n <= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
    s_sc.rt_n = n; s_sc.dsv = dsv;
    for (i = 0; i < n && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++)
        s_sc.rtv[i] = rtv ? rtv[i] : NULL;
    s_sc.sent++;
}

#undef ID3D11DeviceContext_VSSetShader
#define ID3D11DeviceContext_VSSetShader(c, s, ci, n)            sc_vs(c, s, ci, n)
#undef ID3D11DeviceContext_PSSetShader
#define ID3D11DeviceContext_PSSetShader(c, s, ci, n)            sc_ps(c, s, ci, n)
#undef ID3D11DeviceContext_IASetInputLayout
#define ID3D11DeviceContext_IASetInputLayout(c, l)              sc_il(c, l)
#undef ID3D11DeviceContext_IASetPrimitiveTopology
#define ID3D11DeviceContext_IASetPrimitiveTopology(c, t)        sc_topo(c, t)
#undef ID3D11DeviceContext_IASetIndexBuffer
#define ID3D11DeviceContext_IASetIndexBuffer(c, b, f, o)        sc_ib(c, b, f, o)
#undef ID3D11DeviceContext_VSSetConstantBuffers
#define ID3D11DeviceContext_VSSetConstantBuffers(c, s, n, v)    sc_vcb(c, s, n, v)
#undef ID3D11DeviceContext_PSSetConstantBuffers
#define ID3D11DeviceContext_PSSetConstantBuffers(c, s, n, v)    sc_pcb(c, s, n, v)
#undef ID3D11DeviceContext_VSSetShaderResources
#define ID3D11DeviceContext_VSSetShaderResources(c, s, n, v)    sc_vsrv(c, s, n, v)
#undef ID3D11DeviceContext_PSSetShaderResources
#define ID3D11DeviceContext_PSSetShaderResources(c, s, n, v)    sc_psrv(c, s, n, v)
#undef ID3D11DeviceContext_PSSetSamplers
#define ID3D11DeviceContext_PSSetSamplers(c, s, n, v)           sc_psmp(c, s, n, v)
#undef ID3D11DeviceContext_OMSetBlendState
#define ID3D11DeviceContext_OMSetBlendState(c, b, f, m)         sc_bs(c, b, f, m)
#undef ID3D11DeviceContext_OMSetDepthStencilState
#define ID3D11DeviceContext_OMSetDepthStencilState(c, d, r)     sc_dss(c, d, r)
#undef ID3D11DeviceContext_RSSetState
#define ID3D11DeviceContext_RSSetState(c, r)                    sc_rs(c, r)
#undef ID3D11DeviceContext_OMSetRenderTargets
#define ID3D11DeviceContext_OMSetRenderTargets(c, n, r, d)      sc_rt(c, n, r, d)

/* The contiguous window's size (kernel.h): 64 MB, 128 MB with a devkit's RAM. */
extern uint32_t g_xbox_contig_size;

extern ptrdiff_t xbox_GetMemoryOffset(void);
/* fb_present.c: hand the window a finished frame. */
extern void xbox_FramebufferWindowPresentPixels(const uint32_t *argb,
                                                uint32_t width, uint32_t height);

static ID3D11Device        *s_dev;
static ID3D11DeviceContext *s_ctx;
static int                  s_failed;      /* device creation failed: CPU path */
static uint32_t             s_frame = 1;   /* flips seen: texture revalidation */
static uint32_t             s_draws, s_dropped, s_programs;
/* Per-flip work, for RECOMP_NV2A_D3D11_STATS=<flips>: what is uploaded to
 * the GPU and how often, which is where the frame time goes. */
static struct {
    uint64_t vb, ib, verts;
    uint64_t vb_inline, vb_outside;   /* copied bytes: no guest address / outside the mirror */
    uint32_t draws, wraps, tex_bc, tex_decoded, tex_bytes, rb_missed;
    uint32_t gpu_frames, rc_spec, rc_interp, rc_wait, vs_compiled, dirty_missed;
    uint32_t tex_clean, tex_written, tex_untracked, tex_failed, const_up, cb_maps;
    uint32_t poly_offset, poly_offset_w;   /* draws with a polygon offset */
    uint32_t tgt_new[2];          /* colour / depth targets created (texture allocations) */
    double t_watch, t_hash, t_decode, t_create, t_upload;   /* texture_get phases, ms */
    double t_map, t_map_max, t_present, t_bedraw;   /* Map (all), slowest Map, Present, be_draw */
    int t_map_line;
    double draw_ms, flip_ms_sum;
    uint64_t mirror_up;
    double vs_ms;
    uint64_t hashed, hashed_cube;
    uint32_t cube_rehash;
    double gpu_ms, gpu_ms_max;
} s_st;

static double qpc_ms(void);
static void shader_time_note(const char *what, double compile_ms, double create_ms);
/* Every Map of the back end, timed: a Map that waits for the GPU (a readback,
 * a buffer still in use) stalls the executor, and the spike log names the
 * slowest one by source line. */
#define map_timed(ctx, res, sub, type, flags, m) map_timed_(ctx, res, sub, type, flags, m, __LINE__)
static int s_time_on = 1;   /* per-draw and per-Map clocks (be_draw_inner) */
static int s_draw_timed;    /* be_draw times the draw for the spike log: one clock */

static HRESULT map_timed_(ID3D11DeviceContext *ctx, ID3D11Resource *res, UINT sub, D3D11_MAP type,
                          UINT flags, D3D11_MAPPED_SUBRESOURCE *m, int line)
{
    static int all = -1;
    double t0, dt;
    HRESULT hr;
    /* A NO_OVERWRITE Map (the vertex and index rings, two a draw) never
     * waits for the GPU by its contract: not timed, its four clock reads a
     * draw were 4% of the submit thread. RECOMP_NV2A_D3D11_MAP_TIME_ALL=1
     * times them too. */
    if (all < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D11_MAP_TIME_ALL");
        all = e && e[0] == '1';
    }
    if (!s_time_on || (type == D3D11_MAP_WRITE_NO_OVERWRITE && !all))
        return ID3D11DeviceContext_Map(ctx, res, sub, type, flags, m);
    t0 = qpc_ms();
    hr = ID3D11DeviceContext_Map(ctx, res, sub, type, flags, m);
    dt = qpc_ms() - t0;
    s_st.t_map += dt;
    if (dt > s_st.t_map_max) {
        s_st.t_map_max = dt;
        s_st.t_map_line = line;
    }
    return hr;
}

/* GPU timeline span of a whole flip, from timestamp queries read GPU_TIMER_N
 * flips later so the read never waits; only with RECOMP_NV2A_D3D11_STATS.
 * It runs from one flip's first command to the next flip's, so it includes
 * the time the GPU sat idle waiting for work: it equals the flip interval
 * whenever the CPU side is the limit, and is not the GPU's busy time. */
#define GPU_TIMER_N 4
static struct { ID3D11Query *disjoint, *begin, *end; int open; } s_gt[GPU_TIMER_N];
static uint32_t s_gt_next;

static void gpu_timer_flip(void)
{
    uint32_t cur = s_gt_next % GPU_TIMER_N, nxt = (s_gt_next + 1) % GPU_TIMER_N;
    D3D11_QUERY_DESC qd;

    if (s_gt[cur].open) {
        ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_gt[cur].end);
        ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_gt[cur].disjoint);
        s_gt[cur].open = 0;
    }
    if (s_gt[nxt].disjoint) {
        /* The slot about to be reused was closed GPU_TIMER_N - 1 flips ago. */
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
        UINT64 t0, t1;
        if (ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)s_gt[nxt].disjoint, &dj, sizeof dj,
                                        D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK
            && ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)s_gt[nxt].begin, &t0, sizeof t0,
                                           D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK
            && ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)s_gt[nxt].end, &t1, sizeof t1,
                                           D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK
            && !dj.Disjoint && dj.Frequency && t1 >= t0) {
            double ms = (double)(t1 - t0) * 1000.0 / (double)dj.Frequency;
            s_st.gpu_ms += ms;
            if (ms > s_st.gpu_ms_max) s_st.gpu_ms_max = ms;
            s_st.gpu_frames++;
        }
    } else {
        ZeroMemory(&qd, sizeof qd);
        qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        if (FAILED(ID3D11Device_CreateQuery(s_dev, &qd, &s_gt[nxt].disjoint)))
            return;
        qd.Query = D3D11_QUERY_TIMESTAMP;
        if (FAILED(ID3D11Device_CreateQuery(s_dev, &qd, &s_gt[nxt].begin))
            || FAILED(ID3D11Device_CreateQuery(s_dev, &qd, &s_gt[nxt].end)))
            return;
    }
    ID3D11DeviceContext_Begin(s_ctx, (ID3D11Asynchronous *)s_gt[nxt].disjoint);
    ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_gt[nxt].begin);
    s_gt[nxt].open = 1;
    s_gt_next++;
}

/* With RECOMP_NV2A_D3D11_SPIKES (diagnosis): the GPU time of each frame's own
 * commands, from just after one Present to just before the next, read
 * FRAME_TIMER_N flips later; frames over 25 ms are logged. Set when the
 * spike log first runs. */
#define FRAME_TIMER_N 6
#define FT_SEGS 48     /* timestamps at render-target switches within a frame */
static int s_spike_on = -1;
static struct {
    ID3D11Query *disjoint, *begin, *end;
    uint32_t flip; double present; int open;
    ID3D11Query *seg[FT_SEGS];
    uint32_t seg_va[FT_SEGS], seg_w[FT_SEGS], seg_h[FT_SEGS], seg_new[FT_SEGS], nseg;
    /* Draw windows: a timestamp every DW_STEP draws and around each draw
     * that made something new (dw_note), with what it made. */
#define DW_MAX  192
#define DW_STEP 32
    ID3D11Query *dw[DW_MAX], *dws[DW_MAX];   /* timestamp, pipeline statistics */
    uint32_t dw_draw[DW_MAX], dw_ev[DW_MAX], ndw, draw0;
    /* The frame's draws, for the longest window's list. */
#define DW_DRAWS 4096
    struct { uint32_t prim, idx, verts, tex0, tex0wh, blend; } rec[DW_DRAWS];
} s_ft[FRAME_TIMER_N];
static void dw_ev_str(uint32_t ev, char *b, size_t n);
static uint32_t s_ft_cur;
/* The GPU time of the frames read back since the last [PERF] line. */
static double s_ft_gpu_sum, s_ft_gpu_max;
static uint32_t s_ft_gpu_n;

/* A render target bound in the open frame: a timestamp before its draws. */
static void frame_timer_seg(uint32_t va, uint32_t pw, uint32_t ph, uint32_t created)
{
    uint32_t i = s_ft_cur % FRAME_TIMER_N, n;
    D3D11_QUERY_DESC qd;

    if (s_spike_on != 1 || s_ft[i].open != 1 || s_ft[i].nseg >= FT_SEGS)
        return;
    n = s_ft[i].nseg;
    if (!s_ft[i].seg[n]) {
        ZeroMemory(&qd, sizeof qd);
        qd.Query = D3D11_QUERY_TIMESTAMP;
        if (FAILED(ID3D11Device_CreateQuery(s_dev, &qd, &s_ft[i].seg[n])))
            return;
    }
    ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_ft[i].seg[n]);
    s_ft[i].seg_va[n] = va; s_ft[i].seg_w[n] = pw; s_ft[i].seg_h[n] = ph;
    s_ft[i].seg_new[n] = created;
    s_ft[i].nseg = n + 1;
}

static void frame_timer(int after_present)
{
    uint32_t i;
    UINT64 t0, t1;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
    D3D11_QUERY_DESC qd;

    if (s_spike_on != 1 || !s_dev)
        return;
    if (!after_present) {
        i = s_ft_cur % FRAME_TIMER_N;
        if (s_ft[i].open == 1 && s_ft[i].ndw && s_ft[i].dws[s_ft[i].ndw - 1])
            ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_ft[i].dws[s_ft[i].ndw - 1]);
        if (s_ft[i].open) {
            ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_ft[i].end);
            ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_ft[i].disjoint);
            s_ft[i].open = 2;
            s_ft[i].flip = s_frame;
            s_ft[i].present = s_st.t_present;
        }
        return;
    }
    i = s_ft_cur % FRAME_TIMER_N;
    if (s_ft[i].open == 2)
        s_ft[i].present = s_st.t_present - s_ft[i].present;   /* this flip's Present */
    i = ++s_ft_cur % FRAME_TIMER_N;
    if (s_ft[i].open == 2
        && ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)s_ft[i].disjoint, &dj, sizeof dj,
                                       D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK
        && ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)s_ft[i].begin, &t0, sizeof t0,
                                       D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK
        && ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)s_ft[i].end, &t1, sizeof t1,
                                       D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK
        && !dj.Disjoint && dj.Frequency && t1 >= t0) {
        double ms = (double)(t1 - t0) * 1000.0 / (double)dj.Frequency;
        s_ft_gpu_sum += ms;
        s_ft_gpu_n++;
        if (ms > s_ft_gpu_max)
            s_ft_gpu_max = ms;
        if (ms > 25.0 || s_ft[i].present > 25.0) {
            /* The segments from each target switch to the next (the last to
             * the frame's end), longest first, at most five. */
            double seg_ms[FT_SEGS];
            UINT64 ts[FT_SEGS + 1];
            uint32_t k, n = s_ft[i].nseg, shown, top = DW_MAX;
            fprintf(stderr, "  [GPUFRAME] flip %u: GPU %.1f ms from its first to its last command, Present %.1f ms;"
                            " %u target switches", s_ft[i].flip, ms, s_ft[i].present, n);
            for (k = 0; k < n; k++)
                if (ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)s_ft[i].seg[k], &ts[k], sizeof ts[k],
                                                D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
                    break;
            if (k == n) {
                ts[n] = t1;
                for (k = 0; k < n; k++)
                    seg_ms[k] = ts[k + 1] >= ts[k] ? (double)(ts[k + 1] - ts[k]) * 1000.0 / (double)dj.Frequency : 0.0;
                fprintf(stderr, ", before the first %.1f ms", n ? (double)(ts[0] - t0) * 1000.0 / (double)dj.Frequency : 0.0);
                for (shown = 0; shown < 5; shown++) {
                    uint32_t best = n;
                    for (k = 0; k < n; k++)
                        if (seg_ms[k] >= 0.0 && (best == n || seg_ms[k] > seg_ms[best])) best = k;
                    if (best == n || seg_ms[best] < 2.0)
                        break;
                    fprintf(stderr, "; #%u 0x%08X %ux%u%s %.1f ms", best, s_ft[i].seg_va[best],
                            s_ft[i].seg_w[best], s_ft[i].seg_h[best],
                            s_ft[i].seg_new[best] ? " (created)" : "", seg_ms[best]);
                    seg_ms[best] = -1.0;
                }
            }
            n = s_ft[i].ndw;
            {
                /* The longest draw windows, at most four: draws (within the
                 * frame) from one window's first to the next one's. */
                static UINT64 dts[DW_MAX + 1];
                static double dms[DW_MAX];
                for (k = 0; k < n; k++)
                    if (ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)s_ft[i].dw[k], &dts[k],
                                                    sizeof dts[k], D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
                        break;
                if (!n || k != n)
                    n = 0;
                dts[n] = t1;
                for (k = 0; k < n; k++)
                    dms[k] = dts[k + 1] >= dts[k] ? (double)(dts[k + 1] - dts[k]) * 1000.0 / (double)dj.Frequency : 0.0;
                fprintf(stderr, "; windows %u", n);
                for (shown = 0; shown < 4; shown++) {
                    uint32_t best = n;
                    char evs[96];
                    D3D11_QUERY_DATA_PIPELINE_STATISTICS ps;
                    for (k = 0; k < n; k++)
                        if (dms[k] >= 0.0 && (best == n || dms[k] > dms[best])) best = k;
                    if (best == n || dms[best] < 2.0)
                        break;
                    if (shown == 0)
                        top = best;
                    dw_ev_str(s_ft[i].dw_ev[best], evs, sizeof evs);
                    if (best + 1 < n)
                        fprintf(stderr, "; draws %u-%u %.1f ms%s", s_ft[i].dw_draw[best],
                                s_ft[i].dw_draw[best + 1] - 1, dms[best], evs);
                    else
                        fprintf(stderr, "; draws %u-end %.1f ms%s", s_ft[i].dw_draw[best], dms[best], evs);
                    /* What the GPU did in it: pixels shaded, primitives sent
                     * to and out of the clipper, vertices shaded. */
                    if (s_ft[i].dws[best]
                        && ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)s_ft[i].dws[best], &ps,
                                                       sizeof ps, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK)
                        fprintf(stderr, " [pixels %.2f M, primitives %llu in %llu out, vertices %llu]",
                                (double)ps.PSInvocations / 1e6, (unsigned long long)ps.CInvocations,
                                (unsigned long long)ps.CPrimitives, (unsigned long long)ps.VSInvocations);
                    dms[best] = -1.0;
                }
            }
            fprintf(stderr, "\n");
            if (top < s_ft[i].ndw) {
                /* The longest window's draws: primitive, indices, vertex
                 * range, stage-0 texture, blend (src dst when on). */
                uint32_t a = s_ft[i].dw_draw[top];
                uint32_t b = top + 1 < s_ft[i].ndw ? s_ft[i].dw_draw[top + 1] : a + DW_STEP;
                fprintf(stderr, "  [GPUFRAME-DRAWS] flip %u:", s_ft[i].flip);
                for (k = a; k < b && k < DW_DRAWS; k++) {
                    fprintf(stderr, " #%u p%u i%u v%u", k, s_ft[i].rec[k].prim, s_ft[i].rec[k].idx,
                            s_ft[i].rec[k].verts);
                    if (s_ft[i].rec[k].tex0)
                        fprintf(stderr, " t%08X/%ux%u", s_ft[i].rec[k].tex0, s_ft[i].rec[k].tex0wh >> 16,
                                s_ft[i].rec[k].tex0wh & 0xFFFF);
                    if (s_ft[i].rec[k].blend & 0x80000000u)
                        fprintf(stderr, " b%X/%X", (s_ft[i].rec[k].blend >> 15) & 0xFFFF,
                                s_ft[i].rec[k].blend & 0x7FFF);
                    fprintf(stderr, ";");
                }
                fprintf(stderr, "\n");
            }
        }
    }
    s_ft[i].nseg = 0;
    s_ft[i].ndw = 0;
    s_ft[i].draw0 = s_st.draws;
    if (!s_ft[i].disjoint) {
        ZeroMemory(&qd, sizeof qd);
        qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        if (FAILED(ID3D11Device_CreateQuery(s_dev, &qd, &s_ft[i].disjoint)))
            return;
        qd.Query = D3D11_QUERY_TIMESTAMP;
        if (FAILED(ID3D11Device_CreateQuery(s_dev, &qd, &s_ft[i].begin))
            || FAILED(ID3D11Device_CreateQuery(s_dev, &qd, &s_ft[i].end)))
            return;
    }
    ID3D11DeviceContext_Begin(s_ctx, (ID3D11Asynchronous *)s_ft[i].disjoint);
    ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_ft[i].begin);
    s_ft[i].open = 1;
}

/* ---- shaders ------------------------------------------------------------ */

/* Shared by every shader: the constant buffers, the vertex inputs (v0..v15,
 * pulled from the guest's own bytes) and what a vertex shader hands the pixel
 * shader. */
static const char s_prelude[] =
    "cbuffer Frame : register(b0) {\n"
    "    float4 nv_vp;      /* aa x, aa y, 2 / target w, 2 / target h */\n"
    "    float4 nv_zs;      /* 1 / depth range */\n"
    "    float4 nv_zb;      /* polygon offset of a w-buffered draw: units, factor */\n"
    "};\n"
    "cbuffer Consts : register(b1) { float4 c[192]; };\n"
    "struct VSIn { uint vid : SV_VertexID; };\n"
    "cbuffer Attrs : register(b7) {\n"
    "    uint4 nv_at[16];   /* byte offset of vertex 0, stride, type | 0x100 with an array\n"
    "                        * (| 0x200: in the memory mirror, t13), size */\n"
    "    float4 nv_cur[16]; /* the current value, for attributes without an array */\n"
    "};\n"
    "Buffer<uint> nv_vb : register(t12);\n"
    "Buffer<uint> nv_mb : register(t13);\n"
    "struct VSOut {\n"
    "    float4 pos : SV_Position;\n"
    "    float4 d0 : COLOR0; float4 d1 : COLOR1; float4 fog : TEXCOORD4;\n"
    "    float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1;\n"
    "    float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3;\n"
    "    float wv : TEXCOORD5;  /* clip w: the depth of a w-buffered draw */\n"
    "};\n"
    /* SET_CONTROL0 Z_PERSPECTIVE (D3DZB_USEW): the depth written is the
     * pixel's w, interpolated perspective-correctly (the varying's default),
     * in the zeta format's units, clamped to SET_CLIP_MIN/MAX or culled
     * outside it, as the depth of a z-buffered pixel is. w spreads the
     * precision evenly over the distance; z/w in its place left far surfaces
     * too close to tell apart and they flickered. nv_zs: x 1 / depth range,
     * y clip min, z clip max, w 1 = cull outside instead of clamp. */
    "#ifdef NV_WDEPTH\n"
    "struct PSOut { float4 c : SV_Target; float d : SV_Depth; };\n"
    "#define NV_PS_T PSOut\n"
    "#define NV_PS_SEM\n"
    "PSOut nv_ps_out(float4 c, VSOut i) {\n"
    "    PSOut o; float w = i.wv;\n"
    /* Polygon offset in the zeta format's units, as the rasterizer adds it
     * to a z-buffered draw: units plus factor times the depth slope (nv_zb.y
     * carries the internal-resolution scale, so the slope is per guest pixel
     * as on the console). */
    "    float b = nv_zb.x + nv_zb.y * max(abs(ddx(w)), abs(ddy(w)));\n"
    "    if (nv_zs.w != 0.0 && !(w >= nv_zs.y && w <= nv_zs.z)) discard;\n"
    "    o.c = c; o.d = saturate((clamp(w, nv_zs.y, nv_zs.z) + b) * nv_zs.x);\n"
    "    return o;\n"
    "}\n"
    "#else\n"
    "#define NV_PS_T float4\n"
    "#define NV_PS_SEM : SV_Target\n"
    "float4 nv_ps_out(float4 c, VSOut i) { return c; }\n"
    "#endif\n"
    /* nv2a_gpu_attr_decode, on the GPU: missing components (0, 0, 0, 1),
     * D3DCOLOR returned as R, G, B, A, unknown types (0, 0, 0, 1). The 16
     * bytes at the element are read as five aligned dwords and shifted into
     * place; every format is then a few ALU ops, which keeps the code (and
     * the compile of every vertex program) small. */
    "uint nv_fs(uint lo, uint hi, uint s) { return s ? (lo >> s) | (hi << (32u - s)) : lo; }\n"
    "float4 nv_attr(uint k, uint vid) {\n"
    "    uint4 d = nv_at[k];\n"
    "    [branch] if (d.z < 0x100u) return nv_cur[k];\n"
    "    uint t = d.z & 0xFFu, a = d.x + vid * d.y, q = a >> 2, s = (a & 3u) * 8u;\n"
    "    uint q0, q1, q2, q3, q4;\n"
    "    [branch] if (d.z & 0x200u) {\n"
    "        q0 = nv_mb.Load(q); q1 = nv_mb.Load(q + 1u); q2 = nv_mb.Load(q + 2u);\n"
    "        q3 = nv_mb.Load(q + 3u); q4 = nv_mb.Load(q + 4u);\n"
    "    } else {\n"
    "        q0 = nv_vb.Load(q); q1 = nv_vb.Load(q + 1u); q2 = nv_vb.Load(q + 2u);\n"
    "        q3 = nv_vb.Load(q + 3u); q4 = nv_vb.Load(q + 4u);\n"
    "    }\n"
    "    uint4 w = uint4(nv_fs(q0, q1, s), nv_fs(q1, q2, s), nv_fs(q2, q3, s), nv_fs(q3, q4, s));\n"
    "    float4 b = (float4)((w.xxxx >> uint4(0, 8, 16, 24)) & 0xFFu);\n"
    "    float4 h = (float4)((int4)(w.xxyy << uint4(16, 0, 16, 0)) >> 16);\n"
    "    int c = (int)w.x;\n"
    "    float4 o;\n"
    "    if (t == 0u) return b.zyxw / 255.0;\n"
    "    if (t == 6u) return float4((float)((c << 21) >> 21) / 1023.0,\n"
    "                               (float)((c << 10) >> 21) / 1023.0, (float)(c >> 22) / 511.0, 1);\n"
    "    if (t == 2u) o = asfloat(w);\n"
    "    else if (t == 4u) o = b / 255.0;\n"
    "    else if (t == 1u) o = h / 32767.0;\n"
    "    else if (t == 5u) o = h;\n"
    "    else return float4(0, 0, 0, 1);\n"
    "    return uint4(0, 1, 2, 3) < min(d.w, 4u) ? o : float4(0, 0, 0, 1);\n"
    "}\n"
    "void nv_inputs(VSIn i, out float4 v[16]) {\n"
    "    [unroll] for (uint k = 0u; k < 16u; k++) v[k] = nv_attr(k, i.vid);\n"
    "}\n"
    /* sw = screen position * w (logical pixels, depth units), w = clip w.
     * screen * w is an affine image of clip space, so the GPU's clipping and
     * perspective interpolation are exact without knowing the viewport. */
    "float4 nv_clip(float3 sw, float w) {\n"
    "    return float4(sw.x * nv_vp.x * nv_vp.z - w, w - sw.y * nv_vp.y * nv_vp.w,\n"
    "                  sw.z * nv_zs.x, w);\n"
    "}\n";

/* The built-in shaders: fixed function / screen space, the pixel shader in
 * its two forms, and the clear. */
static const char s_builtin[] =
    "cbuffer Ffp : register(b2) {\n"
    "    float4 f_m[4];       /* composite matrix rows */\n"
    "    float4 f_off;        /* c[59] */\n"
    "    float4 f_mv[4];      /* model-view rows */\n"
    "    float4 f_amb;        /* scene ambient rgb, material alpha */\n"
    "    uint4  f_flags;      /* lighting, colour material, flip normals, light mask */\n"
    "    uint4  f_attr;       /* colour attr, texcoord attr, has colour, screen space */\n"
    "    float4 f_lamb[8], f_ldif[8], f_ldir[8], f_lpos[8];\n"
    "    float4 f_latt[8];    /* constant, linear, quadratic, range */\n"
    "    uint4  f_tc;         /* any stage with one of the next, normalise */\n"
    "    uint4  f_tg[4];      /* per stage: SET_TEXGEN_S, T, R; texture matrix on */\n"
    "    float4 f_inv[3];     /* the normals' matrix */\n"
    "    float4 f_tm[16];     /* texture matrix rows, four to a stage */\n"
    "};\n"
    "cbuffer Pix : register(b3) {\n"
    "    float4 p_tscale;     /* stage 0 coordinates -> [0,1]; z: its alpha reads 1 */\n"
    "    uint4  p_alpha;      /* enable, func, ref */\n"
    "};\n"
    "cbuffer Clr : register(b4) { float4 cl_color; float4 cl_z; };\n"
    "cbuffer Rc : register(b5) {\n"
    "    uint4  rc_cicw[2], rc_aicw[2], rc_cocw[2], rc_aocw[2];   /* 8 stages each */\n"
    "    float4 rc_f0[8], rc_f1[8];  /* FACTOR0/1 per stage, unpacked */\n"
    "    float4 rc_fc0, rc_fc1;      /* final combiner constants */\n"
    "    float4 rc_fogc;             /* fog colour */\n"
    "    uint4  rc_misc;             /* final0, final1, control, stage program */\n"
    "    float4 rc_ts[4];            /* per stage: coordinates -> [0,1] */\n"
    "    uint4  rc_fog;              /* fog enable, fog mode, shadow compare func,\n"
    "                                   stages whose alpha reads 1 (bit per stage) */\n"
    "    float4 rc_fogp;             /* SET_FOG_PARAMS 0, 1 */\n"
    "};\n"
    "cbuffer RcTest : register(b6) { float4 rt_d0, rt_d1, rt_fog; };\n"
    "Texture2D t0 : register(t0); SamplerState s0 : register(s0);\n"
    "Texture2D t1 : register(t1); SamplerState s1 : register(s1);\n"
    "Texture2D t2 : register(t2); SamplerState s2 : register(s2);\n"
    "Texture2D t3 : register(t3); SamplerState s3 : register(s3);\n"
    "TextureCube q0 : register(t4); TextureCube q1 : register(t5);\n"
    "TextureCube q2 : register(t6); TextureCube q3 : register(t7);\n"
    "Texture3D v0 : register(t8); Texture3D v1 : register(t9);\n"
    "Texture3D v2 : register(t10); Texture3D v3 : register(t11);\n"
    /* The executor's lit_color(), per vertex. */
    "float4 nv_lit(float4 pos, float4 nrm, float4 vc, bool have_vc) {\n"
    "    float3 e, n; float4 o; uint colmat = f_flags.y; int i;\n"
    "    e = float3(dot(f_mv[0].xyz, pos.xyz) + f_mv[0].w, dot(f_mv[1].xyz, pos.xyz) + f_mv[1].w,\n"
    "               dot(f_mv[2].xyz, pos.xyz) + f_mv[2].w);\n"
    "    n = float3(dot(f_mv[0].xyz, nrm.xyz), dot(f_mv[1].xyz, nrm.xyz), dot(f_mv[2].xyz, nrm.xyz));\n"
    "    float len = length(n); if (len > 1e-8) n /= len;\n"
    "    if (f_flags.z && dot(n, e) > 0.0) n = -n;\n"
    "    o.rgb = f_amb.rgb;\n"
    "    [unroll] for (i = 0; i < 8; i++) {\n"
    "        uint kind = (f_flags.w >> (2 * i)) & 3; float3 l; float att = 1.0;\n"
    "        if (kind == 0) continue;\n"
    "        if (kind == 1) l = f_ldir[i].xyz;\n"
    "        else {\n"
    "            l = f_lpos[i].xyz - e; float d = length(l);\n"
    "            if (d > f_latt[i].w && f_latt[i].w > 0.0) continue;\n"
    "            if (d > 1e-8) l /= d;\n"
    "            att = f_latt[i].x + f_latt[i].y * d + f_latt[i].z * d * d;\n"
    "            att = att > 1e-8 ? 1.0 / att : 1.0;\n"
    "        }\n"
    "        float ndl = max(dot(n, l), 0.0);\n"
    "        float3 amb = f_lamb[i].rgb, dif = f_ldif[i].rgb;\n"
    "        if (have_vc && ((colmat >> 2) & 3) == 1) amb *= vc.rgb;\n"
    "        if (have_vc && ((colmat >> 4) & 3) == 1) dif *= vc.rgb;\n"
    "        o.rgb += att * (amb + dif * ndl);\n"
    "    }\n"
    "    o.a = (have_vc && ((colmat >> 4) & 3) == 1) ? vc.a : f_amb.a;\n"
    "    return saturate(o);\n"
    "}\n"
    /* The executor's texture_generation() and texture_matrix(). */
    "void nv_texgen(float4 pos, float4 nrm, inout float4 t[4]) {\n"
    "    float3 u = float3(dot(f_mv[0], pos), dot(f_mv[1], pos), dot(f_mv[2], pos));\n"
    "    float3 n = float3(dot(f_inv[0].xyz, nrm.xyz), dot(f_inv[1].xyz, nrm.xyz), dot(f_inv[2].xyz, nrm.xyz));\n"
    "    float len = length(n); if (f_tc.y && len > 1e-8) n /= len;\n"
    "    len = length(u); if (len > 1e-8) u /= len;\n"
    "    float3 r = u - 2.0 * dot(n, u) * n;\n"
    "    len = 2.0 * length(r + float3(0, 0, 1));\n"
    "    float3 s = float3((len > 1e-8 ? r.xy / max(len, 1e-8) : float2(0, 0)) + 0.5, 0);\n"
    "    [unroll] for (int k = 0; k < 4; k++) {\n"
    "        [unroll] for (int c = 0; c < 3; c++) {\n"
    "            uint m = f_tg[k][c];\n"
    "            if (m == 0x8511) t[k][c] = n[c];\n"
    "            else if (m == 0x8512) t[k][c] = r[c];\n"
    "            else if (m == 0x2402 && c < 2) t[k][c] = s[c];\n"
    "        }\n"
    "        if (f_tg[k].w) {\n"
    "            float4 a = t[k];\n"
    "            t[k] = float4(dot(f_tm[4 * k], a), dot(f_tm[4 * k + 1], a),\n"
    "                          dot(f_tm[4 * k + 2], a), dot(f_tm[4 * k + 3], a));\n"
    "        }\n"
    "    }\n"
    "}\n"
    "VSOut vs_ffp(VSIn i) {\n"
    "    float4 v[16]; VSOut o; nv_inputs(i, v);\n"
    "    float4 col = f_attr.z ? v[f_attr.x] : float4(1, 1, 1, 1);\n"
    "    if (f_attr.w) {\n"
    "        o.pos = nv_clip(v[0].xyz, 1.0); o.wv = 1.0;\n"
    "    } else {\n"
    "        float4 cl = float4(dot(f_m[0], v[0]), dot(f_m[1], v[0]), dot(f_m[2], v[0]), dot(f_m[3], v[0]));\n"
    "        o.pos = nv_clip(cl.xyz + f_off.xyz * cl.w, cl.w); o.wv = cl.w;\n"
    "        if (f_flags.x) col = nv_lit(v[0], v[2], col, f_attr.z != 0);\n"
    "    }\n"
    "    o.d0 = saturate(col); o.d1 = float4(0, 0, 0, 1); o.fog = (float4)0;\n"
    "    float4 t[4]; t[0] = v[f_attr.y]; t[1] = v[10]; t[2] = v[11]; t[3] = v[12];\n"
    "    if (f_tc.x) nv_texgen(v[0], v[2], t);\n"
    "    o.t0 = t[0]; o.t1 = t[1]; o.t2 = t[2]; o.t3 = t[3];\n"
    "    return o;\n"
    "}\n"
    "NV_PS_T ps_main(VSOut i) NV_PS_SEM {\n"
    "    float4 col = i.d0;\n"
    "#ifdef TEXTURED\n"
    "    float4 tx = t0.Sample(s0, i.t0.xy * p_tscale.xy);\n"
    "    if (p_tscale.z != 0.0) tx.a = 1.0;\n"
    "    col *= tx;\n"
    "#endif\n"
    "    if (p_alpha.w) col.a = 1;\n"   /* RECOMP_NV2A_D3D11_OPAQUE: diagnosis */
    "    if (p_alpha.w == 2) col = float4(1, 0, 1, 1);\n"   /* =flat: geometry only */
    "    if (p_alpha.w == 3) col = float4(frac(i.pos.z * 16), frac(i.pos.z * 1024),\n"
    "                                     frac(i.pos.z * 65536), 1);\n"   /* =depth */
    "    if (p_alpha.x) {\n"
    "        int a = (int)(saturate(col.a) * 255.0 + 0.5), r = (int)p_alpha.z; bool ok;\n"
    "        switch (p_alpha.y) {\n"
    "        case 0x200: ok = false; break;  case 0x201: ok = a < r; break;\n"
    "        case 0x202: ok = a == r; break; case 0x203: ok = a <= r; break;\n"
    "        case 0x204: ok = a > r; break;  case 0x205: ok = a != r; break;\n"
    "        case 0x206: ok = a >= r; break; default: ok = true; break;\n"
    "        }\n"
    "        if (!ok) discard;\n"
    "    }\n"
    "    return nv_ps_out(col, i);\n"
    "}\n"
    /* The register combiners, run from the registers as sent: the same rules,
     * in the same order, as nv2a_rc_eval() in src/kernel/nv2a_combiner.c (the
     * CPU path's evaluator); the comments there say where each comes from. */
    /* A specialised program (rc_program) defines RC_SPEC and these as
     * literals, so the compiler folds every decision on them away and the
     * register file R[] lives in registers; the interpreter reads them from
     * the constant buffer. */
    "#ifndef RC_SPEC\n"
    "#define RC_UNROLL\n"
    "#define RC_MISC rc_misc\n"
    "#define RC_FOG rc_fog\n"
    "#define RC_CICW(s) rc_cicw[(s) >> 2][(s) & 3]\n"
    "#define RC_AICW(s) rc_aicw[(s) >> 2][(s) & 3]\n"
    "#define RC_COCW(s) rc_cocw[(s) >> 2][(s) & 3]\n"
    "#define RC_AOCW(s) rc_aocw[(s) >> 2][(s) & 3]\n"
    "#define RC_TSK(k) (rc_ts[k].w != 0.0 ? 3u : (uint)rc_ts[k].z)\n"  /* 2D, cube, volume, shadow */
    "#endif\n"
    "float rc_in(float x, uint b) {\n"
    "    float p = max(x, 0.0); uint m = (b >> 5) & 7;\n"
    "    if (m == 0) return p;            if (m == 1) return 1.0 - saturate(x);\n"
    "    if (m == 2) return 2.0 * p - 1.0; if (m == 3) return -2.0 * p + 1.0;\n"
    "    if (m == 4) return p - 0.5;       if (m == 5) return -p + 0.5;\n"
    "    if (m == 6) return x;             return -x;\n"
    "}\n"
    "float3 rc_out(float3 x, uint m) {\n"
    "    if (m == 0x08) return x - 0.5;  if (m == 0x10) return x * 2.0;\n"
    "    if (m == 0x18) return (x - 0.5) * 2.0; if (m == 0x20) return x * 4.0;\n"
    "    if (m == 0x30) return x * 0.5;  return x;\n"
    "}\n"
    "float3 rc_rgb(float4 R[16], uint b) {\n"
    "    float4 r = R[b & 15]; float3 v = (b & 16) ? r.aaa : r.rgb;\n"
    "    return float3(rc_in(v.x, b), rc_in(v.y, b), rc_in(v.z, b));\n"
    "}\n"
    "float rc_a(float4 R[16], uint b) { float4 r = R[b & 15]; return rc_in((b & 16) ? r.a : r.b, b); }\n"
    "float rc_shcmp(float r, float d, uint fn) {\n"
    "    bool k;\n"
    "    if (fn == 0) k = false; else if (fn == 1) k = r > d; else if (fn == 2) k = r == d;\n"
    "    else if (fn == 3) k = r >= d; else if (fn == 4) k = r < d; else if (fn == 5) k = r != d;\n"
    "    else if (fn == 6) k = r <= d; else k = true;\n"
    "    return k ? 1.0 : 0.0;\n"
    "}\n"
    "float4 rc_stage(uint mode, uint kind, float4 c, float4 ts, Texture2D tx, TextureCube cx,\n"
    "                Texture3D vx, SamplerState sm) {\n"
    "    float q = c.w != 0.0 ? c.w : 1.0;\n"
    "    if (mode == 0) return float4(0, 0, 0, 1);\n"
    /* A shadow map: r (the stage's r/q) compared with the stored depth. With
     * a linear filter the GPU compares each of the four texels and filters
     * the results (percentage-closer filtering); filtering the depths first
     * and comparing once gave a hard edge that crawled as the caster moved,
     * and wrong answers where the depths jump. ts.z: 1 = linear. */
    "    if (kind == 3u && (mode == 1 || mode == 2)) {\n"
    "        float2 uv = c.xy / q * ts.xy; float r = c.z / q * ts.w; uint fn = RC_FOG.z;\n"
    "        if (ts.z < 0.0) return (float4)1.0;\n"     /* F9: shadows off (diagnosis) */
    "        if (ts.z == 0.0) return (float4)rc_shcmp(r, tx.Sample(sm, uv).r, fn);\n"
    "        uint w, h; tx.GetDimensions(w, h);\n"
    /* The four texels are read at their centres through the stage's
     * sampler, so a tap beyond the map takes the title's address mode
     * (border: its border value, usually "lit") instead of repeating the
     * edge texel, which drew the edge's shadow as a wedge across the scene. */
    "        float2 p = uv * float2(w, h) - 0.5, f = frac(p), sz = float2(w, h);\n"
    "        float2 a = (floor(p) + 0.5) / sz, b = (floor(p) + 1.5) / sz;\n"
    "        float s00 = rc_shcmp(r, tx.SampleLevel(sm, float2(a.x, a.y), 0).r, fn);\n"
    "        float s10 = rc_shcmp(r, tx.SampleLevel(sm, float2(b.x, a.y), 0).r, fn);\n"
    "        float s01 = rc_shcmp(r, tx.SampleLevel(sm, float2(a.x, b.y), 0).r, fn);\n"
    "        float s11 = rc_shcmp(r, tx.SampleLevel(sm, float2(b.x, b.y), 0).r, fn);\n"
    "        return (float4)lerp(lerp(s00, s10, f.x), lerp(s01, s11, f.x), f.y);\n"
    "    }\n"
    "    if (mode == 4) return saturate(c);\n"                       /* PASSTHRU */
    "    if (mode == 5) return (float4)0;\n"                         /* CLIPPLANE */
    "    if (kind == 2u) return vx.Sample(sm, float3(c.xy * ts.xy, c.z) / (mode == 2 ? q : 1.0));\n"
    "    if (mode == 3) return kind == 1u ? cx.Sample(sm, c.xyz) : tx.Sample(sm, c.xy * ts.xy);\n"
    "    return tx.Sample(sm, c.xy / q * ts.xy);\n"
    "}\n"
    "float rc_fogf(float d) {\n"
    "    float px = rc_fogp.x, py = rc_fogp.y, f; uint m = RC_FOG.y;\n"
    "    if (!RC_FOG.x) return 1.0;\n"
    "    if (m == 0x800 || m == 0x802) f = px + exp2(d * py * 16.0) - 1.5;\n"
    "    else if (m == 0x801 || m == 0x803) f = px + exp2(-d * d * py * py * 32.0) - 1.5;\n"
    "    else f = px + d * py - 1.0;\n"
    "    if (m == 0x802 || m == 0x803 || m == 0x804) f = abs(f);\n"
    "    if (isnan(f)) f = 1.0;\n"
    "    return saturate(f);\n"
    "}\n"
    "NV_PS_T ps_rc(VSOut i) NV_PS_SEM {\n"
    "    float4 R[16], t[4], o; uint n = min(RC_MISC.z & 0xFF, 8u), fl = RC_MISC.z >> 8, s, k;\n"
    "    uint sp = RC_MISC.w;\n"
    "    t[0] = rc_stage(sp & 31, RC_TSK(0), i.t0, rc_ts[0], t0, q0, v0, s0);\n"
    "    t[1] = rc_stage((sp >> 5) & 31, RC_TSK(1), i.t1, rc_ts[1], t1, q1, v1, s1);\n"
    "    t[2] = rc_stage((sp >> 10) & 31, RC_TSK(2), i.t2, rc_ts[2], t2, q2, v2, s2);\n"
    "    t[3] = rc_stage((sp >> 15) & 31, RC_TSK(3), i.t3, rc_ts[3], t3, q3, v3, s3);\n"
    "    if (RC_FOG.w & 1) t[0].a = 1.0; if (RC_FOG.w & 2) t[1].a = 1.0;\n"
    "    if (RC_FOG.w & 4) t[2].a = 1.0; if (RC_FOG.w & 8) t[3].a = 1.0;\n"
    "    for (k = 0; k < 16; k++) R[k] = (float4)0;\n"
    "    R[3] = float4(rc_fogc.rgb, rc_fogf(i.fog.x));\n"
    "    R[4] = i.d0; R[5] = i.d1;\n"
    "    R[8] = t[0]; R[9] = t[1]; R[10] = t[2]; R[11] = t[3];\n"
    "    R[12].a = (sp & 31) ? t[0].a : 1.0;\n"
    "    RC_UNROLL for (s = 0; s < n; s++) {\n"
    "        uint icw = RC_CICW(s), ocw = RC_COCW(s);\n"
    "        uint aicw = RC_AICW(s), aocw = RC_AOCW(s);\n"
    "        uint f = ocw >> 12, af = aocw >> 12, d;\n"
    "        float3 A, B, C, D, pab, pcd, sm, ab, cd, ms; float aA, aB, aC, aD, qab, qcd, qs; bool mux;\n"
    "        R[1] = rc_f0[(fl & 0x010) ? s : 0]; R[2] = rc_f1[(fl & 0x100) ? s : 0];\n"
    /* LSB mux: the low bit of r0.a as the 8-bit value the hardware holds --
     * rounded, as truncating a float made 127.99999 and 128.0 disagree. */
    "        mux = (fl & 1) ? R[12].a >= 0.5 : (((int)floor(R[12].a * 255.0 + 0.5)) & 1) != 0;\n"
    "        A = rc_rgb(R, (icw >> 24) & 0xFF); B = rc_rgb(R, (icw >> 16) & 0xFF);\n"
    "        C = rc_rgb(R, (icw >> 8) & 0xFF);  D = rc_rgb(R, icw & 0xFF);\n"
    "        aA = rc_a(R, (aicw >> 24) & 0xFF); aB = rc_a(R, (aicw >> 16) & 0xFF);\n"
    "        aC = rc_a(R, (aicw >> 8) & 0xFF);  aD = rc_a(R, aicw & 0xFF);\n"
    "        pab = (f & 2) ? dot(A, B).xxx : A * B;\n"
    "        pcd = (f & 1) ? dot(C, D).xxx : C * D;\n"
    "        sm = (f & 4) ? (mux ? pcd : pab) : pab + pcd;\n"
    "        ab = clamp(rc_out(pab, f & 0x38), -1.0, 1.0);\n"
    "        cd = clamp(rc_out(pcd, f & 0x38), -1.0, 1.0);\n"
    "        ms = clamp(rc_out(sm, f & 0x38), -1.0, 1.0);\n"
    "        qab = aA * aB; qcd = aC * aD; qs = (af & 4) ? (mux ? qcd : qab) : qab + qcd;\n"
    "        qab = clamp(rc_out(qab.xxx, af & 0x38).x, -1.0, 1.0);\n"
    "        qcd = clamp(rc_out(qcd.xxx, af & 0x38).x, -1.0, 1.0);\n"
    "        qs = clamp(rc_out(qs.xxx, af & 0x38).x, -1.0, 1.0);\n"
    "        d = (ocw >> 4) & 15; if (d) { R[d].rgb = ab; if (f & 0x80) R[d].a = ab.b; }\n"
    "        d = ocw & 15;        if (d) { R[d].rgb = cd; if (f & 0x40) R[d].a = cd.b; }\n"
    "        d = (ocw >> 8) & 15; if (d) R[d].rgb = ms;\n"
    "        d = (aocw >> 4) & 15; if (d) R[d].a = qab;\n"
    "        d = aocw & 15;        if (d) R[d].a = qcd;\n"
    "        d = (aocw >> 8) & 15; if (d) R[d].a = qs;\n"
    "        R[0] = (float4)0;\n"
    "    }\n"
    "    if (RC_MISC.x || RC_MISC.y) {\n"
    "        uint f0 = RC_MISC.x, f1 = RC_MISC.y, ff = f1 & 0xFF;\n"
    "        float3 a, b, E, F, A, B, C, D;\n"
    "        R[1] = rc_fc0; R[2] = rc_fc1;\n"
    "        a = (ff & 0x40) ? 1.0 - R[5].rgb : R[5].rgb;\n"
    "        b = (ff & 0x20) ? 1.0 - R[12].rgb : R[12].rgb;\n"
    "        R[14] = float4((ff & 0x80) ? saturate(a + b) : a + b, 0);\n"
    "        E = rc_rgb(R, (f1 >> 24) & 0xFF); F = rc_rgb(R, (f1 >> 16) & 0xFF);\n"
    "        R[15] = float4(E * F, 0);\n"
    "        A = rc_rgb(R, (f0 >> 24) & 0xFF); B = rc_rgb(R, (f0 >> 16) & 0xFF);\n"
    "        C = rc_rgb(R, (f0 >> 8) & 0xFF);  D = rc_rgb(R, f0 & 0xFF);\n"
    "        o = float4(D + C * (1.0 - A) + B * A, rc_a(R, (f1 >> 8) & 0xFF));\n"
    "    } else {\n"
    "        o = R[12];\n"
    "    }\n"
    "    o = saturate(o);\n"
    "    if (p_alpha.x) {\n"
    "        int a = (int)(o.a * 255.0 + 0.5), r = (int)p_alpha.z; bool ok;\n"
    "        switch (p_alpha.y) {\n"
    "        case 0x200: ok = false; break;  case 0x201: ok = a < r; break;\n"
    "        case 0x202: ok = a == r; break; case 0x203: ok = a <= r; break;\n"
    "        case 0x204: ok = a > r; break;  case 0x205: ok = a != r; break;\n"
    "        case 0x206: ok = a >= r; break; default: ok = true; break;\n"
    "        }\n"
    "        if (!ok) discard;\n"
    "    }\n"
    "    return nv_ps_out(o, i);\n"
    "}\n"
    /* The combiner self-test's vertices: one triangle over the target, every
     * interpolant constant (nv2a_d3d11_rc_selftest). */
    "VSOut vs_rctest(uint id : SV_VertexID) {\n"
    "    VSOut o; float2 q = float2((id << 1) & 2, id & 2);\n"
    "    o.pos = float4(q * float2(2, -2) + float2(-1, 1), 0.5, 1); o.wv = 1.0;\n"
    "    o.d0 = rt_d0; o.d1 = rt_d1; o.fog = rt_fog;\n"
    "    o.t0 = o.t1 = o.t2 = o.t3 = float4(0.5, 0.5, 0, 1);\n"
    "    return o;\n"
    "}\n"
    /* A triangle over the whole target; the scissor makes it the clear rect. */
    "float4 vs_clear(uint id : SV_VertexID) : SV_Position {\n"
    "    float2 q = float2((id << 1) & 2, id & 2);\n"
    "    return float4(q * float2(2, -2) + float2(-1, 1), cl_z.x, 1);\n"
    "}\n"
    "float4 ps_clear(float4 p : SV_Position) : SV_Target { return cl_color; }\n"
    /* A texture stretched over the viewport, filtered: scaled copies between
     * the guest's sizes and the internal resolution, and the present. */
    "struct BlOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "BlOut vs_blit(uint id : SV_VertexID) {\n"
    "    BlOut o; float2 q = float2((id << 1) & 2, id & 2);\n"
    "    o.uv = q; o.pos = float4(q * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "    return o;\n"
    "}\n"
    "float4 ps_blit(BlOut i) : SV_Target { return t0.Sample(s0, i.uv); }\n"
    /* A depth buffer to look at: log2 of the depth in 24-bit units over 24,
     * so near and far stay apart (incident captures). */
    "float4 ps_blitz(BlOut i) : SV_Target {\n"
    "    float d = t0.Sample(s0, i.uv).r * 16777215.0, v = saturate(log2(max(d, 1.0)) / 24.0);\n"
    "    return float4(v, v, v, 1);\n"
    "}\n";

/* Constant buffers, laid out as the HLSL above declares them. */
typedef struct { float vp[4], zs[4], zb[4]; } CbFrame;
static CbFrame s_frame_cb;              /* what s_cb_frame holds */
typedef struct {
    float m[4][4], off[4], mv[4][4], amb[4];
    uint32_t flags[4], attr[4];
    float lamb[8][4], ldif[8][4], ldir[8][4], lpos[8][4], latt[8][4];
    uint32_t tc[4], tg[4][4];
    float inv[3][4], tm[16][4];
} CbFfp;
typedef struct { float tscale[4]; uint32_t alpha[4]; } CbPix;
typedef struct { float color[4], z[4]; } CbClear;
typedef struct { uint32_t at[16][4]; float cur[16][4]; } CbAttr;
typedef struct {
    uint32_t cicw[8], aicw[8], cocw[8], aocw[8];
    float f0[8][4], f1[8][4], fc0[4], fc1[4], fogc[4];
    uint32_t misc[4];
    float ts[4][4];
    uint32_t fog[4];
    float fogp[4];
} CbRc;

static ID3D11Buffer *s_cb_frame, *s_cb_consts, *s_cb_ffp, *s_cb_pix, *s_cb_clear, *s_cb_rc, *s_cb_attr;
static int scale_init(int again);
static unsigned s_settings_seen;        /* recomp_settings.h */
static int s_warp;                      /* the device is the software one */
static void gpu_incident(const char *dir, const char *reason);
static void vs_worker_start(int warp);
static void shader_cache_init(void);
static ID3D11VertexShader *s_vs_ffp, *s_vs_clear, *s_vs_blit;
static ID3D11PixelShader  *s_ps_blit, *s_ps_blitz;
static ID3D11SamplerState *s_smp_linear;
static ID3D11PixelShader  *s_ps_plain, *s_ps_tex, *s_ps_clear, *s_ps_rc;
/* The same with the depth written from w (NV_WDEPTH), for w-buffered draws;
 * s_wdepth says the current draw is one (draw_state). */
static ID3D11PixelShader  *s_ps_plain_w, *s_ps_tex_w, *s_ps_rc_w;
static int s_wdepth;
/* The vertex buffer holds guest bytes as stored and is read by the vertex
 * shader as Buffer<uint> (t12), described per attribute in b7; no input
 * layout. Appending to it without a discard while the GPU reads it through a
 * view needs D3D11.1's MapNoOverwriteOnDynamicBufferSRV; without it every
 * draw discards (correct, slower). */
static ID3D11Buffer *s_vb, *s_ib;
static ID3D11ShaderResourceView *s_vb_srv;
/* The GPU-visible guest memory (guest_dirty's window, the contiguous memory
 * vertex arrays live in) mirrored in one GPU buffer, t13: a page is uploaded
 * when a draw needs it and the guest wrote it since (or it never was), so a
 * static vertex buffer crosses the bus once, not every draw. s_mirror_gen
 * holds the page's write generation + 1 at its upload (0: never).
 * RECOMP_NV2A_D3D11_NO_MIRROR=1 copies every draw's bytes as before. */
/* The window's size: 64 MB, or 128 MB when the title runs with a devkit's RAM. */
static size_t s_mirror_bytes;
#define MIRROR_BYTES s_mirror_bytes
static ID3D11Buffer *s_mirror;
static ID3D11ShaderResourceView *s_mirror_srv;
static uint32_t *s_mirror_gen;
static int s_mirror_state;          /* 0 untried, 1 live, -1 off */
/* RECOMP_NV2A_D3D11_VERIFY_DIRTY: what each page held when it was sent. */
static uint8_t *s_mirror_shadow;
static unsigned s_mirror_missed;

/* Bring the mirror up to date for [p, p + n); its byte offset there, or -1
 * when the range is not in the mirrored window. */
static int64_t mirror_range(const uint8_t *p, size_t n)
{
    size_t a, b, off, i, j;

    if (s_mirror_state == 0) {
        const char *e = getenv("RECOMP_NV2A_D3D11_NO_MIRROR");
        D3D11_BUFFER_DESC bd;
        D3D11_SHADER_RESOURCE_VIEW_DESC vd;
        s_mirror_state = -1;
        s_mirror_bytes = guest_dirty_size();
        if (s_mirror_bytes > (128u << 20))
            s_mirror_bytes = 128u << 20;
        if (!(e && *e && *e != '0') && guest_dirty_base() && s_mirror_bytes) {
            ZeroMemory(&bd, sizeof bd);
            bd.ByteWidth = (UINT)MIRROR_BYTES;
            bd.Usage = D3D11_USAGE_DEFAULT;
            bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            ZeroMemory(&vd, sizeof vd);
            vd.Format = DXGI_FORMAT_R32_UINT;
            vd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            vd.Buffer.NumElements = (UINT)(MIRROR_BYTES / 4u);
            s_mirror_gen = (uint32_t *)calloc(MIRROR_BYTES / 4096u, sizeof *s_mirror_gen);
            if (s_mirror_gen
                && SUCCEEDED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_mirror))
                && SUCCEEDED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)s_mirror,
                                                                   &vd, &s_mirror_srv))) {
                s_mirror_state = 1;
                fprintf(stderr, "  [NV2A-D3D11] vertex data read from a GPU mirror of guest memory\n");
                if (getenv("RECOMP_NV2A_D3D11_VERIFY_DIRTY"))
                    s_mirror_shadow = (uint8_t *)malloc(MIRROR_BYTES);
            }
        }
    }
    if (s_mirror_state != 1 || !n || !guest_dirty_page_range(p, n, &a, &b, &off)
        || (b + 1) * 4096u > MIRROR_BYTES)
        return -1;
    for (i = a; i <= b; i = j) {
        if (s_mirror_gen[i] == guest_dirty_page_gen(i) + 1u) {
            /* RECOMP_NV2A_D3D11_VERIFY_DIRTY: a page taken as unwritten is
             * compared with what was sent; a difference is a write the
             * tracking missed, and the GPU would read stale vertices. */
            if (s_mirror_shadow
                && memcmp(s_mirror_shadow + i * 4096u, guest_dirty_base() + i * 4096u, 4096)) {
                /* A write that faulted after the generation was read is no
                 * miss: only a page whose generation still matches is. */
                if (s_mirror_gen[i] == guest_dirty_page_gen(i) + 1u) {
                    const uint32_t *o = (const uint32_t *)(s_mirror_shadow + i * 4096u);
                    const uint32_t *g = (const uint32_t *)(guest_dirty_base() + i * 4096u);
                    unsigned k, first = 0, diff = 0;
                    for (k = 0; k < 1024; k++)
                        if (o[k] != g[k]) { if (!diff++) first = k; }
                    s_st.dirty_missed++;
                    if (++s_mirror_missed <= 20)
                        fprintf(stderr, "  [NV2A-D3D11] MISSED WRITE: mirror page %zu (guest +0x%08zX)"
                                        " changed without a write fault: %u dwords, first +0x%03X"
                                        " %08X -> %08X; watched %u writable %u, flip %u\n", i, i * 4096u,
                                diff, first * 4, o[first], g[first],
                                guest_dirty_page_state(i) & 1u, (guest_dirty_page_state(i) >> 1) & 1u, s_frame);
                }
                s_mirror_gen[i] = 0;                /* send it again */
            } else {
                j = i + 1;
                continue;
            }
        }
        for (j = i; j <= b && s_mirror_gen[j] != guest_dirty_page_gen(j) + 1u; j++)
            ;
        /* Note the generations, then protect, then copy: a write after the
         * protection moves a generation and the page is sent again, one
         * before it is in the copy. */
        {
            D3D11_BOX box;
            size_t k;
            for (k = i; k < j; k++)
                s_mirror_gen[k] = guest_dirty_page_gen(k) + 1u;
            guest_dirty_watch_pages(i, j - 1);
            if (s_mirror_shadow)
                memcpy(s_mirror_shadow + i * 4096u, guest_dirty_base() + i * 4096u,
                       (j - i) * 4096u);
            box.left = (UINT)(i * 4096u); box.right = (UINT)(j * 4096u);
            box.top = 0; box.bottom = 1; box.front = 0; box.back = 1;
            ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)s_mirror, 0, &box,
                                                  guest_dirty_base() + i * 4096u, 0, 0);
            s_st.mirror_up += (uint64_t)(j - i) * 4096u;
        }
    }
    return (int64_t)off;
}
/* How upload_geometry left the draw: triangle lists and strips keep their own
 * topology (D3D's strip alternates winding as the NV2A's does), and a batch
 * whose vertex numbers simply count up (DRAW_ARRAYS) needs no index buffer.
 * Fans, quads and polygons are expanded into a list. */
static D3D11_PRIMITIVE_TOPOLOGY s_draw_topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
static int s_draw_indexed;
static int s_vb_nooverwrite;
static uint32_t s_vb_bytes, s_ib_bytes;
/* The buffers are rings: each draw appends behind the last one (MAP_NO_OVERWRITE)
 * and only a full ring is discarded. Discarding for every draw ran the driver
 * out of renamed copies within a frame of ~400 draws, and Map then waited for
 * the GPU. _pos: bytes in use; _at: where the current draw's data starts. */
static uint32_t s_vb_pos, s_ib_pos, s_vb_at, s_ib_at;
/* What an indexed draw reads, left by upload_geometry: the 32-bit ring s_ib or
 * the named lists' buffer, bound at its start, and the first index in it. */
static ID3D11Buffer *s_draw_ib;
static DXGI_FORMAT s_draw_ib_fmt;
static uint32_t s_draw_ib_first;
/* The lists the title names (Nv2aGpuDraw.index_list), each put there once,
 * whole and counted from its lowest index, and drawn from there until the
 * buffer is full and starts again (turn; 0: it has not started). A name comes
 * back after a million copies, index_gen does not. */
#define LIST_IB_BYTES (8u << 20)
static struct {
    ID3D11Buffer *ib;
    int failed;                         /* no buffer: 32 bits always */
    uint32_t pos, turn;
    struct { uint32_t name, gen, turn, start, runs; } at[NV2A_INDEX_LIST_ENTRIES];
    Nv2aD3d11ListStats st;
} s_lists;

static ID3DBlob *compile(const char *src, size_t len, const char *entry,
                         const char *target, const D3D_SHADER_MACRO *defs);
static ID3DBlob *compile_ex(const char *src, size_t len, const char *entry,
                            const char *target, const D3D_SHADER_MACRO *defs, int cache_only);
static uint64_t shader_key(const char *src, size_t len, const char *entry, const char *target,
                           const D3D_SHADER_MACRO *defs);
static IUnknown *precache_get(uint64_t key, uint32_t srclen, int vertex);
static uint32_t s_precache_hits;     /* programs the render thread took from the precache */

/* ---- specialised combiner programs --------------------------------------
 * ps_rc interprets the combiner registers per pixel: every decision is a
 * branch and the register file an indexed array, which the GPU keeps in
 * memory; in a race that made the GPU the bottleneck. Each configuration in
 * use gets ps_rc compiled with its registers as literals, on a worker thread
 * so a draw never waits for the compiler: until its program is ready the
 * draw runs the interpreter, with the same result. The key holds only what
 * decides the program; values (factors, fog colour, scales) stay in b5.
 * RECOMP_NV2A_D3D11_RC_INTERP=1 keeps the interpreter for everything. */
#define RC_KEY_WORDS 41             /* the last: 1 = depth from w (NV_WDEPTH) */
#define RC_PROGS     1024             /* open addressing, power of two */
typedef struct {
    uint32_t key[RC_KEY_WORDS];
    volatile LONG state;              /* 0 free, 1 queued, 2 ready, 3 failed */
    ID3D11PixelShader *ps;
    int used;                         /* drawn with (render thread only) */
} RcProg;
/* Spike diagnosis: programs taken from the disk cache on the render thread
 * and the time that took (hits and misses), and first draws with a program
 * a worker made. */
static uint32_t s_rc_loaded, s_rc_first;
static double s_rc_load_ms;
static RcProg *s_rcp;
static uint32_t s_rcp_n;
static int s_rcq[RC_PROGS];
static uint32_t s_rcq_head, s_rcq_tail;
static CRITICAL_SECTION s_rcq_lock;
/* Several compilers: a scene seen for the first time asks for dozens of
 * programs at once (a new track: ~35, 30-200 ms each). */
#define RC_WORKERS 4
static HANDLE s_rcw_thread[RC_WORKERS], s_rcw_sem;
static volatile LONG s_rcw_stop;
static int s_rc_pending;            /* rc_program: the draw's program is being compiled */

static void rc_key(const uint32_t cicw[8], const uint32_t aicw[8], const uint32_t cocw[8],
                   const uint32_t aocw[8], const uint32_t misc[4], const uint32_t fog[4],
                   const float ts[4][4], uint32_t k[RC_KEY_WORDS])
{
    uint32_t n = misc[2] & 0xFF, i, shadow = 0;

    if (n > 8) n = 8;
    memset(k, 0, RC_KEY_WORDS * 4);
    for (i = 0; i < n; i++) {         /* stages past n never run */
        k[i] = cicw[i]; k[8 + i] = aicw[i]; k[16 + i] = cocw[i]; k[24 + i] = aocw[i];
    }
    memcpy(&k[32], misc, 16);
    k[36] = fog[0];
    k[37] = fog[0] ? fog[1] : 0;
    for (i = 0; i < 4; i++) {
        uint32_t kind = ts[i][3] != 0.0f ? 3u : (uint32_t)ts[i][2];
        k[39] |= (kind & 3u) << (2 * i);
        shadow |= kind == 3u;
    }
    k[38] = shadow ? fog[2] : 0;
    k[39] |= (fog[3] & 15u) << 8;
}

/* With cache_only, only a program the disk cache holds (else NULL). */
static ID3D11PixelShader *rc_compile(const uint32_t k[RC_KEY_WORDS], int cache_only)
{
    char head[1024];
    char *src;
    size_t hn, n;
    int i, at;
    ID3DBlob *b;
    ID3D11PixelShader *ps = NULL;

    at = snprintf(head, sizeof head,
                  "%s#define RC_SPEC 1\n#define RC_UNROLL [unroll]\n"
                  "static const uint4 RC_MISC = uint4(%uu, %uu, %uu, %uu);\n"
                  "static const uint4 RC_FOG = uint4(%uu, %uu, %uu, %uu);\n"
                  "static const uint RC_TSKS = %uu;\n"
                  "#define RC_TSK(k) ((RC_TSKS >> (2u * (k))) & 3u)\n"
                  "#define RC_CICW(s) RC_K[s]\n#define RC_AICW(s) RC_K[8 + (s)]\n"
                  "#define RC_COCW(s) RC_K[16 + (s)]\n#define RC_AOCW(s) RC_K[24 + (s)]\n"
                  "static const uint RC_K[32] = {",
                  k[40] ? "#define NV_WDEPTH 1\n" : "",
                  k[32], k[33], k[34], k[35], k[36], k[37], k[38], (k[39] >> 8) & 15u, k[39]);
    for (i = 0; i < 32 && at > 0 && at < (int)sizeof head; i++)
        at += snprintf(head + at, sizeof head - at, "%s%uu", i ? ", " : " ", k[i]);
    if (at <= 0 || at >= (int)sizeof head - 8)
        return NULL;
    at += snprintf(head + at, sizeof head - at, " };\n");
    hn = (size_t)at;
    n = hn + sizeof s_prelude - 1 + sizeof s_builtin - 1;
    if (!(src = (char *)malloc(n + 1)))
        return NULL;
    memcpy(src, head, hn);
    memcpy(src + hn, s_prelude, sizeof s_prelude - 1);
    memcpy(src + hn + sizeof s_prelude - 1, s_builtin, sizeof s_builtin);
    /* Created at start by the precache: no file read, no driver compile. */
    if ((ps = (ID3D11PixelShader *)precache_get(shader_key(src, n, "ps_rc", "ps_4_0", NULL),
                                                (uint32_t)n, 0)) != NULL) {
        free(src);
        InterlockedIncrement((volatile LONG *)&s_precache_hits);
        return ps;
    }
    {
        double c0 = qpc_ms(), c1;
        b = compile_ex(src, n, "ps_rc", "ps_4_0", NULL, cache_only);
        free(src);
        if (!b)
            return NULL;
        c1 = qpc_ms();
        if (FAILED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(b),
                                                  ID3D10Blob_GetBufferSize(b), NULL, &ps)))
            ps = NULL;
        shader_time_note(cache_only ? "combiner ps from the disk cache" : "combiner ps",
                         c1 - c0, qpc_ms() - c1);
    }
    ID3D10Blob_Release(b);
    return ps;
}

/* RECOMP_NV2A_D3D11_SPIKES: shader creations that took long, by step. */
static void shader_time_note(const char *what, double compile_ms, double create_ms)
{
    static unsigned seen;
    static int on;
    if (recomp_settings_new(&seen)) {
        const char *e = getenv("RECOMP_NV2A_D3D11_SPIKES");
        on = e && *e == '1';
    }
    if (on && (compile_ms > 20.0 || create_ms > 5.0))
        fprintf(stderr, "  [SHADER] %s at flip %u: D3DCompile %.1f ms, Create %.1f ms%c",
                what, s_frame, compile_ms, create_ms, 10);
}

static DWORD WINAPI rc_worker(LPVOID unused)
{
    host_thread_name(GetCurrentThread(), L"d3d11-rc-compile");
    (void)unused;
    for (;;) {
        int idx = -1;
        WaitForSingleObject(s_rcw_sem, INFINITE);
        if (s_rcw_stop)
            return 0;
        EnterCriticalSection(&s_rcq_lock);
        if (s_rcq_head != s_rcq_tail)
            idx = s_rcq[s_rcq_head++ % RC_PROGS];
        LeaveCriticalSection(&s_rcq_lock);
        if (idx >= 0) {
            RcProg *p = &s_rcp[idx];
            p->ps = rc_compile(p->key, 0);
            InterlockedExchange(&p->state, p->ps ? 2 : 3);
        }
    }
}

/* The specialised program for this configuration, or NULL while it is being
 * compiled (s_rc_pending set: the draw is skipped) or when it cannot be (the
 * caller then binds the interpreter). Interpreting while a program compiled
 * cost tens of times the GPU time per pixel: the first frames of a track
 * never seen before, at a high internal resolution, kept the GPU busy past
 * the driver's 2 s timeout and it reset the device. A vertex program being
 * compiled skips its draws the same way. */
static ID3D11PixelShader *rc_program(const CbRc *r)
{
    static int interp = -1;
    uint32_t k[RC_KEY_WORDS], h = 2166136261u, i, slot;

    s_rc_pending = 0;
    if (interp < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D11_RC_INTERP");
        interp = e && *e && *e != '0';
    }
    if (interp)
        return NULL;
    if (!s_rcp) {
        if (!(s_rcp = (RcProg *)calloc(RC_PROGS, sizeof *s_rcp))
            || !(s_rcw_sem = CreateSemaphoreA(NULL, 0, RC_PROGS + 1, NULL))) {
            free(s_rcp); s_rcp = NULL;
            interp = 1;
            return NULL;
        }
        InitializeCriticalSection(&s_rcq_lock);
        s_rcw_stop = 0;
        for (i = 0; i < RC_WORKERS; i++)
            s_rcw_thread[i] = CreateThread(NULL, 0, rc_worker, NULL, 0, NULL);
        if (!s_rcw_thread[0]) {
            DeleteCriticalSection(&s_rcq_lock);
            CloseHandle(s_rcw_sem); s_rcw_sem = NULL;
            free(s_rcp); s_rcp = NULL;
            interp = 1;
            return NULL;
        }
    }
    rc_key(r->cicw, r->aicw, r->cocw, r->aocw, r->misc, r->fog, r->ts, k);
    k[40] = (uint32_t)s_wdepth;
    for (i = 0; i < RC_KEY_WORDS; i++)
        h = (h ^ k[i]) * 16777619u;
    for (slot = h & (RC_PROGS - 1);; slot = (slot + 1) & (RC_PROGS - 1)) {
        RcProg *p = &s_rcp[slot];
        LONG st = InterlockedCompareExchange(&p->state, 0, 0);
        if (st == 0) {
            if (s_rcp_n >= RC_PROGS * 3 / 4)
                return NULL;          /* full: the interpreter */
            memcpy(p->key, k, sizeof k);
            s_rcp_n++;
            /* Compiled in an earlier session: made here, at once. The
             * interpreter runs tens of times slower per pixel (Forza at
             * 1440p: 2-4 frames a second on it against ~160); at a high
             * internal resolution the draws of a new scene spent 100-400 ms
             * of GPU time in it while their programs were loaded. */
            {
                double l0 = qpc_ms();
                p->ps = rc_compile(k, 1);
                s_rc_load_ms += qpc_ms() - l0;
            }
            if (p->ps) {
                p->state = 2;
                p->used = 1;
                s_rc_loaded++;
                return p->ps;
            }
            p->state = 1;
            EnterCriticalSection(&s_rcq_lock);
            s_rcq[s_rcq_tail++ % RC_PROGS] = (int)slot;
            LeaveCriticalSection(&s_rcq_lock);
            ReleaseSemaphore(s_rcw_sem, 1, NULL);
            s_rc_pending = 1;
            return NULL;
        }
        if (!memcmp(p->key, k, sizeof k)) {
            s_rc_pending = st == 1;
            if (st == 2 && !p->used) {
                p->used = 1;
                s_rc_first++;
            }
            return st == 2 ? p->ps : NULL;
        }
    }
}

static void rc_programs_release(void)
{
    uint32_t i;

    if (!s_rcp)
        return;
    InterlockedExchange(&s_rcw_stop, 1);
    ReleaseSemaphore(s_rcw_sem, RC_WORKERS, NULL);
    for (i = 0; i < RC_WORKERS; i++)
        if (s_rcw_thread[i]) {
            WaitForSingleObject(s_rcw_thread[i], INFINITE);
            CloseHandle(s_rcw_thread[i]); s_rcw_thread[i] = NULL;
        }
    CloseHandle(s_rcw_sem); s_rcw_sem = NULL;
    DeleteCriticalSection(&s_rcq_lock);
    for (i = 0; i < RC_PROGS; i++)
        if (s_rcp[i].ps) ID3D11PixelShader_Release(s_rcp[i].ps);
    free(s_rcp); s_rcp = NULL;
    s_rcp_n = 0;
    s_rcq_head = s_rcq_tail = 0;
}

/* Compiled shaders on disk (RECOMP_SHADER_CACHE=<folder>): a vertex or
 * combiner program the title uses is compiled once ever instead of once per
 * session, so the compile a new effect costs (about 100 ms each) is not paid
 * again. Each file is named by a 64-bit hash of everything that decides the
 * code (target, entry point, flags, macros, source) and repeats the hash and
 * the source length, so a stale or foreign file is recompiled, not used. */
#define SHADER_CACHE_MAGIC 0x31435653u     /* "SVC1" */
static char s_shader_cache[MAX_PATH];

static void shader_cache_init(void)
{
    const char *e = getenv("RECOMP_SHADER_CACHE");
    s_shader_cache[0] = 0;
    if (!e || !*e || strlen(e) + 32 >= sizeof s_shader_cache)
        return;
    strcpy(s_shader_cache, e);
    CreateDirectoryA(s_shader_cache, NULL);
}

static uint64_t fnv64(uint64_t h, const void *p, size_t n)
{
    const unsigned char *b = (const unsigned char *)p;
    while (n--)
        h = (h ^ *b++) * 1099511628211ull;
    return h;
}

static ID3DBlob *shader_cache_load(uint64_t key, uint32_t srclen, char *path)
{
    HANDLE f;
    uint32_t head[4];
    DWORD got, size;
    ID3DBlob *b = NULL;

    snprintf(path, MAX_PATH, "%s\\%016llx.dxbc", s_shader_cache, (unsigned long long)key);
    f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return NULL;
    size = GetFileSize(f, NULL);
    if (size > sizeof head && size < (16u << 20)
        && ReadFile(f, head, sizeof head, &got, NULL) && got == sizeof head
        && head[0] == SHADER_CACHE_MAGIC && head[1] == (uint32_t)key
        && head[2] == (uint32_t)(key >> 32) && head[3] == srclen
        && SUCCEEDED(D3DCreateBlob(size - sizeof head, &b))) {
        if (!ReadFile(f, ID3D10Blob_GetBufferPointer(b), size - sizeof head, &got, NULL)
            || got != size - sizeof head) {
            ID3D10Blob_Release(b);
            b = NULL;
        }
    }
    CloseHandle(f);
    return b;
}

static void shader_cache_store(uint64_t key, uint32_t srclen, const char *path, ID3DBlob *b)
{
    char tmp[MAX_PATH];
    uint32_t head[4] = { SHADER_CACHE_MAGIC, (uint32_t)key, (uint32_t)(key >> 32), srclen };
    HANDLE f;
    DWORD put;
    int ok;

    /* Written beside its name and renamed over it, so a reader on another
     * thread or a crash never sees half a file. */
    snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, (unsigned long)GetCurrentThreadId());
    f = CreateFileA(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return;
    ok = WriteFile(f, head, sizeof head, &put, NULL) && put == sizeof head
         && WriteFile(f, ID3D10Blob_GetBufferPointer(b), (DWORD)ID3D10Blob_GetBufferSize(b),
                      &put, NULL)
         && put == ID3D10Blob_GetBufferSize(b);
    CloseHandle(f);
    if (!ok || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING))
        DeleteFileA(tmp);
}

#define SHADER_FLAGS (D3DCOMPILE_IEEE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL1)

/* The disk cache's name for a shader: a hash of everything that decides its
 * code. */
static uint64_t shader_key(const char *src, size_t len, const char *entry, const char *target,
                           const D3D_SHADER_MACRO *defs)
{
    const UINT flags = SHADER_FLAGS;
    const D3D_SHADER_MACRO *m;
    uint64_t key = fnv64(14695981039346656037ull, target, strlen(target) + 1);
    key = fnv64(key, entry, strlen(entry) + 1);
    key = fnv64(key, &flags, sizeof flags);
    for (m = defs; m && m->Name; m++) {
        key = fnv64(key, m->Name, strlen(m->Name) + 1);
        key = fnv64(key, m->Definition ? m->Definition : "", m->Definition ? strlen(m->Definition) + 1 : 1);
    }
    return fnv64(key, src, len);
}

/* ---- shader precache (RECOMP_SHADER_PRECACHE, default on) -----------------
 * A program first used in a session was taken from the disk cache on the
 * render thread: the file read (a few ms, at times over 100 ms when the file
 * is not in the system's cache) and the driver's own compile, which the
 * first draw with a new shader waits for (up to ~60 ms), held the frame.
 * New effects (a collision's sparks and dust) hitched the race that way.
 * At start a background thread creates every vertex and pixel shader the
 * disk cache holds, so the driver has compiled them before the title asks;
 * the render thread then only looks them up. Until the thread has reached a
 * shader, the old path takes it from disk. */
#define PRECACHE_SLOTS 16384               /* open addressing, power of two */
typedef struct {
    uint64_t key;
    uint32_t srclen;
    int vertex;
    IUnknown *obj;                         /* ID3D11VertexShader or ID3D11PixelShader */
} PrecacheEntry;
static PrecacheEntry *s_pc;
static uint32_t s_pc_n;
static SRWLOCK s_pc_lock = SRWLOCK_INIT;
static HANDLE s_pc_thread;
static volatile LONG s_pc_stop;

/* The program type of a DXBC blob from its code chunk's version token:
 * 0 pixel, 1 vertex, -1 anything else. */
static int dxbc_kind(const uint8_t *b, size_t n)
{
    uint32_t chunks, i, off;

    if (n < 32 || memcmp(b, "DXBC", 4))
        return -1;
    memcpy(&chunks, b + 28, 4);
    for (i = 0; i < chunks && 32 + 4 * (size_t)i + 4 <= n; i++) {
        memcpy(&off, b + 32 + 4 * i, 4);
        if ((size_t)off + 12 <= n && (!memcmp(b + off, "SHDR", 4) || !memcmp(b + off, "SHEX", 4))) {
            uint32_t ver;
            memcpy(&ver, b + off + 8, 4);
            ver >>= 16;
            return ver == 0 ? 0 : ver == 1 ? 1 : -1;
        }
    }
    return -1;
}

static void precache_put(uint64_t key, uint32_t srclen, int vertex, IUnknown *obj)
{
    uint32_t slot;

    AcquireSRWLockExclusive(&s_pc_lock);
    if (s_pc && s_pc_n < PRECACHE_SLOTS * 3 / 4) {
        for (slot = (uint32_t)key & (PRECACHE_SLOTS - 1);; slot = (slot + 1) & (PRECACHE_SLOTS - 1))
            if (!s_pc[slot].obj || s_pc[slot].key == key)
                break;
        if (!s_pc[slot].obj) {
            s_pc[slot].key = key; s_pc[slot].srclen = srclen;
            s_pc[slot].vertex = vertex; s_pc[slot].obj = obj;
            s_pc_n++;
            obj = NULL;
        }
    }
    ReleaseSRWLockExclusive(&s_pc_lock);
    if (obj)
        IUnknown_Release(obj);
}

/* The precached shader for this key, with a reference for the caller. */
static IUnknown *precache_get(uint64_t key, uint32_t srclen, int vertex)
{
    IUnknown *o = NULL;
    uint32_t slot;

    if (!s_pc)
        return NULL;
    AcquireSRWLockShared(&s_pc_lock);
    for (slot = (uint32_t)key & (PRECACHE_SLOTS - 1); s_pc[slot].obj; slot = (slot + 1) & (PRECACHE_SLOTS - 1))
        if (s_pc[slot].key == key) {
            if (s_pc[slot].srclen == srclen && s_pc[slot].vertex == vertex) {
                o = s_pc[slot].obj;
                IUnknown_AddRef(o);
            }
            break;
        }
    ReleaseSRWLockShared(&s_pc_lock);
    return o;
}

static DWORD WINAPI precache_thread(LPVOID unused)
{
    char pattern[MAX_PATH], path[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE fh;
    double t0 = qpc_ms();
    uint32_t nps = 0, nvs = 0, bad = 0;
    uint8_t *buf = NULL;
    size_t cap = 0;

    (void)unused;
    host_thread_name(GetCurrentThread(), L"d3d11-shader-precache");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    snprintf(pattern, sizeof pattern, "%s\\*.dxbc", s_shader_cache);
    fh = FindFirstFileA(pattern, &fd);
    if (fh == INVALID_HANDLE_VALUE)
        return 0;
    do {
        HANDLE f;
        DWORD size, got;
        uint32_t head[4];
        int kind;
        IUnknown *obj = NULL;

        if (s_pc_stop)
            break;
        snprintf(path, sizeof path, "%s\\%s", s_shader_cache, fd.cFileName);
        f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                        FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (f == INVALID_HANDLE_VALUE)
            continue;
        size = GetFileSize(f, NULL);
        if (size > sizeof head && size < (16u << 20) && size > cap) {
            free(buf);
            cap = size;
            buf = (uint8_t *)malloc(cap);
        }
        if (!buf || size <= sizeof head || size >= (16u << 20)
            || !ReadFile(f, buf, size, &got, NULL) || got != size) {
            CloseHandle(f);
            bad++;
            continue;
        }
        CloseHandle(f);
        memcpy(head, buf, sizeof head);
        if (head[0] != SHADER_CACHE_MAGIC) {
            bad++;
            continue;
        }
        kind = dxbc_kind(buf + sizeof head, size - sizeof head);
        if (kind == 0) {
            ID3D11PixelShader *ps = NULL;
            if (SUCCEEDED(ID3D11Device_CreatePixelShader(s_dev, buf + sizeof head, size - sizeof head, NULL, &ps)))
                obj = (IUnknown *)ps, nps++;
        } else if (kind == 1) {
            ID3D11VertexShader *vs = NULL;
            if (SUCCEEDED(ID3D11Device_CreateVertexShader(s_dev, buf + sizeof head, size - sizeof head, NULL, &vs)))
                obj = (IUnknown *)vs, nvs++;
        }
        if (obj)
            precache_put((uint64_t)head[1] | (uint64_t)head[2] << 32, head[3], kind, obj);
        else
            bad++;
    } while (FindNextFileA(fh, &fd));
    FindClose(fh);
    free(buf);
    fprintf(stderr, "  [SHADER-PRECACHE] %u pixel and %u vertex shaders created from the disk cache"
                    " in %.0f ms (%u skipped)\n", nps, nvs, qpc_ms() - t0, bad);
    return 0;
}

/* At start, or when the setting is switched on later (settings_update).
 * Switched off it changes nothing until the next start: what is made is made. */
static void precache_start(void)
{
    const char *e = getenv("RECOMP_SHADER_PRECACHE");
    PrecacheEntry *pc;

    if (!s_shader_cache[0] || (e && *e == '0') || s_pc)
        return;
    if (!(pc = (PrecacheEntry *)calloc(PRECACHE_SLOTS, sizeof *pc)))
        return;
    AcquireSRWLockExclusive(&s_pc_lock);        /* the workers look in it */
    s_pc_n = 0;
    s_pc = pc;
    ReleaseSRWLockExclusive(&s_pc_lock);
    s_pc_stop = 0;
    s_pc_thread = CreateThread(NULL, 0, precache_thread, NULL, 0, NULL);
}

static void precache_release(void)
{
    uint32_t i;

    if (s_pc_thread) {
        InterlockedExchange(&s_pc_stop, 1);
        WaitForSingleObject(s_pc_thread, INFINITE);
        CloseHandle(s_pc_thread);
        s_pc_thread = NULL;
    }
    if (!s_pc)
        return;
    for (i = 0; i < PRECACHE_SLOTS; i++)
        if (s_pc[i].obj)
            IUnknown_Release(s_pc[i].obj);
    free(s_pc);
    s_pc = NULL;
    s_pc_n = 0;
}

/* compile, or with cache_only just the disk cache's copy (NULL when it has
 * none): that costs a file read, so a caller that must not wait for the
 * compiler can still take a program it compiled in an earlier session. */
static ID3DBlob *compile_ex(const char *src, size_t len, const char *entry,
                            const char *target, const D3D_SHADER_MACRO *defs, int cache_only)
{
    ID3DBlob *code = NULL, *err = NULL;
    const UINT flags = SHADER_FLAGS;
    char path[MAX_PATH];
    uint64_t key = 0;
    HRESULT hr;

    if (cache_only && !s_shader_cache[0])
        return NULL;
    if (s_shader_cache[0]) {
        key = shader_key(src, len, entry, target, defs);
        if ((code = shader_cache_load(key, (uint32_t)len, path)) != NULL || cache_only)
            return code;
    }
    /* IEEE strictness: the programs rely on 1/0 = inf and on comparisons
     * deciding NaNs, as the interpreter's C does. */
    hr = D3DCompile(src, len, "nv2a", defs, NULL, entry, target, flags, 0, &code, &err);
    if (SUCCEEDED(hr) && s_shader_cache[0])
        shader_cache_store(key, (uint32_t)len, path, code);
    if (FAILED(hr)) {
        static int shown;
        fprintf(stderr, "  [NV2A-D3D11] shader %s failed: %s\n", entry,
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "?");
        if (shown++ < 1)
            fprintf(stderr, "%s\n", src);
        if (err) ID3D10Blob_Release(err);
        return NULL;
    }
    if (err) ID3D10Blob_Release(err);
    return code;
}

static ID3DBlob *compile(const char *src, size_t len, const char *entry,
                         const char *target, const D3D_SHADER_MACRO *defs)
{
    return compile_ex(src, len, entry, target, defs, 0);
}

static ID3D11Buffer *make_cb(UINT bytes)
{
    D3D11_BUFFER_DESC bd;
    ID3D11Buffer *b = NULL;

    ZeroMemory(&bd, sizeof bd);
    bd.ByteWidth = (bytes + 15u) & ~15u;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &b)))
        return NULL;
    return b;
}

/* What each constant buffer holds: a draw that sends the same bytes again
 * (the frame block, most pixel and combiner blocks) costs no Map. A Map with
 * DISCARD is a driver rename, several microseconds, and draws used to make
 * five or six of them. */
#define CB_SHADOWS 16
static struct { ID3D11Buffer *b; size_t n; uint8_t *data; } s_cbs[CB_SHADOWS];

static void upload(ID3D11Buffer *b, const void *data, size_t bytes)
{
    D3D11_MAPPED_SUBRESOURCE m;
    int i, k = -1;

    for (i = 0; i < CB_SHADOWS; i++) {
        if (s_cbs[i].b == b) { k = i; break; }
        if (k < 0 && !s_cbs[i].b) k = i;
    }
    if (k >= 0 && s_cbs[k].b == b && s_cbs[k].n == bytes && !memcmp(s_cbs[k].data, data, bytes))
        return;
    s_st.cb_maps++;
    if (SUCCEEDED(map_timed(s_ctx, (ID3D11Resource *)b, 0,
                                          D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, data, bytes);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)b, 0);
        if (k >= 0) {
            if (s_cbs[k].b != b || s_cbs[k].n < bytes) {
                free(s_cbs[k].data);
                s_cbs[k].data = (uint8_t *)malloc(bytes);
            }
            s_cbs[k].b = s_cbs[k].data ? b : NULL;
            s_cbs[k].n = bytes;
            if (s_cbs[k].data)
                memcpy(s_cbs[k].data, data, bytes);
        }
    } else if (k >= 0 && s_cbs[k].b == b) {
        s_cbs[k].b = NULL;                      /* unknown contents now */
    }
}

/* The back end's clock, in milliseconds: the per-draw and per-Map timings of
 * the [PERF] and [SPIKE] lines read it about a dozen times a draw. On a CPU
 * with an invariant time-stamp counter it reads the TSC (about 8 ns here,
 * against 19 ns for QueryPerformanceCounter), scaled by a rate measured
 * against QueryPerformanceCounter over the first half second and continuing
 * from its value then; elsewhere, and until then, QueryPerformanceCounter.
 * RECOMP_NV2A_D3D11_QPC=1 keeps QueryPerformanceCounter. */
#if defined(_M_X64) || defined(__x86_64__)
#define QPC_HAVE_TSC 1
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <x86intrin.h>
#endif
#endif

static double qpc_ms(void)
{
    static double f;
    LARGE_INTEGER t;
#ifdef QPC_HAVE_TSC
    /* 0 not decided, 1 calibrating, 2 TSC, 3 QueryPerformanceCounter */
    static volatile LONG mode;
    static uint64_t tsc0, tsc_base;
    static double q0_ms, base_ms, tsc_ms;
    if (mode == 2)
        return base_ms + (double)(__rdtsc() - tsc_base) * tsc_ms;
#endif
    if (!f) {
        LARGE_INTEGER q;
        QueryPerformanceFrequency(&q);
        f = 1000.0 / (double)q.QuadPart;
    }
    QueryPerformanceCounter(&t);
#ifdef QPC_HAVE_TSC
    if (mode == 0) {
        const char *e = getenv("RECOMP_NV2A_D3D11_QPC");
        int r[4] = { 0, 0, 0, 0 };
#if defined(_MSC_VER)
        __cpuid(r, (int)0x80000000);
        if ((unsigned)r[0] >= 0x80000007u)
            __cpuid(r, (int)0x80000007);
        else
            r[3] = 0;
#else
        {
            unsigned a, b, c, d;
            __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000u), "c"(0));
            d = 0;
            if (a >= 0x80000007u)
                __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000007u), "c"(0));
            r[3] = (int)d;
        }
#endif
        if ((e && e[0] == '1') || !((r[3] >> 8) & 1)) {   /* no invariant TSC */
            mode = 3;
        } else {
            tsc0 = __rdtsc();
            q0_ms = (double)t.QuadPart * f;
            mode = 1;
        }
    } else if (mode == 1) {
        double now_ms = (double)t.QuadPart * f;
        uint64_t now_tsc = __rdtsc();
        if (now_ms - q0_ms >= 500.0 && now_tsc > tsc0) {
            tsc_ms = (now_ms - q0_ms) / (double)(now_tsc - tsc0);
            base_ms = now_ms;
            tsc_base = now_tsc;
            MemoryBarrier();
            mode = 2;
        }
    }
#endif
    return (double)t.QuadPart * f;
}

/* A dynamic vertex or index buffer of at least `bytes` (and `floor`), grown
 * by doubling. */
static int ensure_buffer(ID3D11Buffer **b, uint32_t *have, uint32_t bytes, UINT bind,
                         uint32_t floor)
{
    D3D11_BUFFER_DESC bd;
    uint32_t want = *have ? *have : floor;

    if (*b && *have >= bytes)
        return 1;
    while (want < bytes)
        want *= 2;
    if (*b) ID3D11Buffer_Release(*b);
    *b = NULL;
    *have = 0;
    ZeroMemory(&bd, sizeof bd);
    bd.ByteWidth = want;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = bind;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, b)))
        return 0;
    *have = want;
    return 1;
}

/* ---- device ------------------------------------------------------------- */

static int create_builtins(void)
{
    static const D3D_SHADER_MACRO tex_defs[] = { { "TEXTURED", "1" }, { NULL, NULL } };
    char *src;
    size_t n;
    ID3DBlob *vs, *vsc, *ps, *pst, *psc, *psr;
    int ok = 0;

    n = sizeof s_prelude - 1 + sizeof s_builtin - 1;
    src = (char *)malloc(n + 1);
    if (!src)
        return 0;
    memcpy(src, s_prelude, sizeof s_prelude - 1);
    memcpy(src + sizeof s_prelude - 1, s_builtin, sizeof s_builtin);
    vs  = compile(src, n, "vs_ffp", "vs_4_0", NULL);
    vsc = compile(src, n, "vs_clear", "vs_4_0", NULL);
    ps  = compile(src, n, "ps_main", "ps_4_0", NULL);
    pst = compile(src, n, "ps_main", "ps_4_0", tex_defs);
    psc = compile(src, n, "ps_clear", "ps_4_0", NULL);
    {
        ID3DBlob *vbl = compile(src, n, "vs_blit", "vs_4_0", NULL);
        ID3DBlob *pbl = compile(src, n, "ps_blit", "ps_4_0", NULL);
        ID3DBlob *pbz = compile(src, n, "ps_blitz", "ps_4_0", NULL);
        D3D11_SAMPLER_DESC sd;
        if (pbz) {
            ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(pbz),
                                           ID3D10Blob_GetBufferSize(pbz), NULL, &s_ps_blitz);
            ID3D10Blob_Release(pbz);
        }
        if (vbl) {
            ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(vbl),
                                            ID3D10Blob_GetBufferSize(vbl), NULL, &s_vs_blit);
            ID3D10Blob_Release(vbl);
        }
        if (pbl) {
            ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(pbl),
                                           ID3D10Blob_GetBufferSize(pbl), NULL, &s_ps_blit);
            ID3D10Blob_Release(pbl);
        }
        ZeroMemory(&sd, sizeof sd);
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        ID3D11Device_CreateSamplerState(s_dev, &sd, &s_smp_linear);
    }
    psr = compile(src, n, "ps_rc", "ps_4_0", NULL);
    {
        /* The w-buffer variants. Optional: without them w-buffered draws keep
         * z/w (s_wdepth stays 0). */
        static const D3D_SHADER_MACRO w_defs[] = { { "NV_WDEPTH", "1" }, { NULL, NULL } };
        static const D3D_SHADER_MACRO wt_defs[] = { { "NV_WDEPTH", "1" }, { "TEXTURED", "1" },
                                                    { NULL, NULL } };
        ID3DBlob *bw = compile(src, n, "ps_main", "ps_4_0", w_defs);
        ID3DBlob *btw = compile(src, n, "ps_main", "ps_4_0", wt_defs);
        ID3DBlob *brw = compile(src, n, "ps_rc", "ps_4_0", w_defs);
        if (bw && btw && brw
            && SUCCEEDED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(bw),
                         ID3D10Blob_GetBufferSize(bw), NULL, &s_ps_plain_w))
            && SUCCEEDED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(btw),
                         ID3D10Blob_GetBufferSize(btw), NULL, &s_ps_tex_w))
            && SUCCEEDED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(brw),
                         ID3D10Blob_GetBufferSize(brw), NULL, &s_ps_rc_w))) {
            /* all three, or none: s_ps_rc_w gates them */
        } else if (s_ps_rc_w) {
            ID3D11PixelShader_Release(s_ps_rc_w);
            s_ps_rc_w = NULL;
        }
        if (bw) ID3D10Blob_Release(bw);
        if (btw) ID3D10Blob_Release(btw);
        if (brw) ID3D10Blob_Release(brw);
    }
    free(src);
    if (vs && vsc && ps && pst && psc && psr
        && SUCCEEDED(ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(vs),
                     ID3D10Blob_GetBufferSize(vs), NULL, &s_vs_ffp))
        && SUCCEEDED(ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(vsc),
                     ID3D10Blob_GetBufferSize(vsc), NULL, &s_vs_clear))
        && SUCCEEDED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(ps),
                     ID3D10Blob_GetBufferSize(ps), NULL, &s_ps_plain))
        && SUCCEEDED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(pst),
                     ID3D10Blob_GetBufferSize(pst), NULL, &s_ps_tex))
        && SUCCEEDED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(psc),
                     ID3D10Blob_GetBufferSize(psc), NULL, &s_ps_clear))
        && SUCCEEDED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(psr),
                     ID3D10Blob_GetBufferSize(psr), NULL, &s_ps_rc)))
        ok = 1;
    if (vs)  ID3D10Blob_Release(vs);
    if (vsc) ID3D10Blob_Release(vsc);
    if (ps)  ID3D10Blob_Release(ps);
    if (pst) ID3D10Blob_Release(pst);
    if (psc) ID3D10Blob_Release(psc);
    if (psr) ID3D10Blob_Release(psr);
    if (!ok)
        return 0;
    s_cb_frame  = make_cb(sizeof(CbFrame));
    s_cb_consts = make_cb(192 * 16);
    s_cb_ffp    = make_cb(sizeof(CbFfp));
    s_cb_pix    = make_cb(sizeof(CbPix));
    s_cb_clear  = make_cb(sizeof(CbClear));
    s_cb_rc     = make_cb(sizeof(CbRc));
    s_cb_attr   = make_cb(sizeof(CbAttr));
    return s_cb_frame && s_cb_consts && s_cb_ffp && s_cb_pix && s_cb_clear && s_cb_rc
        && s_cb_attr;
}

static void *pack_make(void *arg, const char *name, const uint32_t *px, uint32_t w, uint32_t h,
                       uint32_t slices);
static void pack_drop(void *made);

int nv2a_d3d11_init(int warp)
{
    static const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
    };
    HRESULT hr;

    if (s_dev)
        return 1;
    if (!host_dll_present("d3d11.dll") || !host_dll_present("d3dcompiler_47.dll"))
        return 0;
    hr = D3D11CreateDevice(NULL, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE,
                           NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,   /* the overlay's Direct2D */
                           levels, 3, D3D11_SDK_VERSION, &s_dev, NULL, &s_ctx);
    if (FAILED(hr)) {
        fprintf(stderr, "  [NV2A-D3D11] device creation failed (0x%08lX)\n",
                (unsigned long)hr);
        return 0;
    }
    {
        D3D11_FEATURE_DATA_D3D11_OPTIONS o;
        ZeroMemory(&o, sizeof o);
        s_vb_nooverwrite = SUCCEEDED(ID3D11Device_CheckFeatureSupport(s_dev, D3D11_FEATURE_D3D11_OPTIONS,
                                                                      &o, sizeof o))
                           && o.MapNoOverwriteOnDynamicBufferSRV;
        if (!s_vb_nooverwrite)
            fprintf(stderr, "  [NV2A-D3D11] the driver cannot append to a buffer the GPU is reading:"
                            " vertex data discarded per draw\n");
    }
    recomp_settings_new(&s_settings_seen);      /* what is read from here on is new */
    s_warp = warp;
    scale_init(0);
    if (xbox_IncidentOn())
        xbox_IncidentRegister(gpu_incident);
    shader_cache_init();
    if (!warp)
        precache_start();
    vs_worker_start(warp);
    if (!create_builtins()) {
        fprintf(stderr, "  [NV2A-D3D11] built-in shaders failed\n");
        nv2a_d3d11_shutdown();
        return 0;
    }
    tex_pack_start(pack_make, pack_drop, s_dev);
    fprintf(stderr, "  [NV2A-D3D11] rendering on %s\n", warp ? "WARP" : "the GPU");
    return 1;
}

/* RECOMP_RESOLUTION=<width>x<height> (or just <height>): the internal
 * resolution. Every render target is created at its guest size times
 * height / 480, the console's line count, so a 640x480 frame renders at
 * 1440x1080 for 1080. Clip space does not depend on the target's size, so
 * vertex programs, the fixed-function path and the shaders run unchanged;
 * viewports, scissors and copies between the guest's sizes and the targets
 * are scaled. Unset or <= 480: the guest's own sizes (scale 1). */
static float s_scale = 1.0f;
/* The mip bias of alpha-tested draws (rc_setup). Sub-pixel cut-outs (fence
 * wires) shimmer when the level is picked per internal pixel, so it is
 * picked per output pixel: log2 of the supersampling factor. The console's
 * own level (log2(s_scale), RECOMP_NV2A_D3D11_ATEST_LOD=console) is as coarse
 * as a 480-line picture: at 1440 lines alpha-tested stands and road lines
 * looked unloaded until the car was close. =0 leaves it at 0. */
static float s_atest_lod_bias;

/* RECOMP_NV2A_D3D11_SSAA=2: supersampling anti-aliasing. The targets render
 * at twice the internal resolution on each axis and the present's linear
 * downscale averages each 2x2 block. */
static int s_ssaa = 1;
/* RECOMP_NV2A_D3D11_ANISO=<2..16>: anisotropic filtering for textures the
 * title samples with linear minification and mipmaps. */
static UINT s_aniso;
/* RECOMP_WIDESCREEN=1: the console is set to widescreen (the kernel's EEPROM
 * video setting), so the title draws a 16:9 picture into its 4:3 frame and
 * the present shows it at 16:9. The internal scale then follows the width
 * (output width / 640), so the stretch loses no horizontal detail; the
 * extra lines are averaged away by the present's downscale. */
static int s_widescreen;

/* The scale on each axis. One factor for both (s_scale) has to cover the
 * wider need: at 16:9 the width (output width / 640) while the height needs
 * only output height / 480, so every target had a third more lines than the
 * output can show. And a surface the title anti-aliases itself (twice the
 * width, or the height, of the picture it stands for, filtered down by the
 * title) got the full factor on top of the title's own: Forza's 1280x480
 * race surface rendered 10240x3840 for a 2560x1440 picture with 2x2
 * supersampling, 10.7 samples per output pixel where 4 were asked for. Each
 * target now takes its axis's factor, divided by the surface's own
 * anti-aliasing on that axis (never below the guest's size).
 * RECOMP_NV2A_D3D11_SCALE_AXES=0: one factor, as before. */
static float s_scale_x = 1.0f, s_scale_y = 1.0f;
static int s_scale_axes = 1;
/* The target bound for drawing: its texture size over its guest size, for
 * scissors and the polygon offset's slope (bind_targets). */
static float s_rt_rx = 1.0f, s_rt_ry = 1.0f;

/* again: the settings may have changed (be_flip). Returns whether the scale
 * did; the targets then have to follow (targets_rescale). The console's own
 * widescreen setting is read by the title when it starts, so that one stays. */
static int scale_init(int again)
{
    const char *e = getenv("RECOMP_RESOLUTION"), *x;
    const char *ss = getenv("RECOMP_NV2A_D3D11_SSAA"), *an = getenv("RECOMP_NV2A_D3D11_ANISO");
    const char *at = getenv("RECOMP_NV2A_D3D11_ATEST_LOD");
    const float old = s_scale, old_x = s_scale_x, old_y = s_scale_y, old_lod = s_atest_lod_bias;
    const UINT old_aniso = s_aniso;
    float over = 0.0f, cap;
    int changed;
    long h;

    if (!again) {
        const char *ws = getenv("RECOMP_WIDESCREEN");
        s_widescreen = ws && ws[0] == '1';
    }
    s_scale = s_scale_x = s_scale_y = 1.0f;
    s_scale_axes = 1;
    s_ssaa = 1;
    s_aniso = 0;
    s_atest_lod_bias = 0.0f;

    if (ss && atoi(ss) >= 2)
        s_ssaa = 2;
    if (an) {
        long n = strtol(an, NULL, 10);
        s_aniso = n >= 16 ? 16 : n >= 8 ? 8 : n >= 4 ? 4 : n >= 2 ? 2 : 0;
    }
    if (e && *e) {
        x = strchr(e, 'x');
        h = strtol(x ? x + 1 : e, NULL, 10);
        if (h > 480)
            s_scale = (float)h / 480.0f;
        s_scale_y = s_scale_x = s_scale;
        if (s_widescreen && x) {
            long w = strtol(e, NULL, 10);
            if (w > 640 && (float)w / 640.0f > s_scale)
                s_scale_x = s_scale = (float)w / 640.0f;
        }
    }
    s_scale *= (float)s_ssaa;
    s_scale_x *= (float)s_ssaa;
    s_scale_y *= (float)s_ssaa;
    {
        const char *ax = getenv("RECOMP_NV2A_D3D11_SCALE_AXES");
        if (ax && ax[0] == '0') {
            s_scale_axes = 0;
            s_scale_x = s_scale_y = s_scale;
        }
    }
    /* The largest guest surface (1280 wide) must stay within D3D11's 16384
     * texture limit: x9 is 11520. RECOMP_NV2A_D3D11_SCALE_MAX lowers it. */
    {
        const char *mx = getenv("RECOMP_NV2A_D3D11_SCALE_MAX");
        cap = mx && atof(mx) > 0.0 ? (float)atof(mx) : 9.0f;
        if (s_scale > cap) {
            over = s_scale;
            s_scale = cap;
        }
        if (s_scale_x > cap) s_scale_x = cap;
        if (s_scale_y > cap) s_scale_y = cap;
    }
    if (at && _stricmp(at, "console") == 0)
        s_atest_lod_bias = s_scale > 1.0f ? log2f(s_scale) : 0.0f;
    else if (!(at && at[0] == '0'))
        s_atest_lod_bias = log2f((float)s_ssaa);
    changed = s_scale != old || s_scale_x != old_x || s_scale_y != old_y;
    if (again ? !changed && s_aniso == old_aniso && s_atest_lod_bias == old_lod
              : s_scale == 1.0f && !s_aniso)
        return changed;
    if (over > 0.0f)
        fprintf(stderr, "  [NV2A-D3D11] internal scale %.2f limited to %.2f (GPU memory)%s\n",
                over, cap, s_ssaa > 1 ? "; SSAA reduced" : "");
    fprintf(stderr, "  [NV2A-D3D11] internal resolution: guest sizes x %.3f wide, x %.3f high,"
                    " halved on an axis the title anti-aliases itself%s (RECOMP_RESOLUTION=%s%s%s),"
                    " anisotropic filtering %ux\n",
            s_scale_x, s_scale_y, s_scale_axes ? "" : " -- off (RECOMP_NV2A_D3D11_SCALE_AXES=0)",
            e ? e : "-", s_ssaa > 1 ? ", SSAA 2x2" : "", s_widescreen ? ", 16:9" : "", s_aniso);
    return changed;
}

/* A guest length on one axis of a target (scale s_scale_x or s_scale_y) of
 * a surface the title anti-aliases `aa` times on that axis. */
static uint32_t px_len_axis(uint32_t v, float scale, uint32_t aa)
{
    if (s_scale_axes && aa > 1) {
        scale /= (float)aa;
        if (scale < 1.0f)
            scale = 1.0f;
    }
    return scale == 1.0f ? v : (uint32_t)((float)v * scale + 0.5f);
}

/* A guest length in pixels of the internal resolution. */
static uint32_t px_len(uint32_t v)
{
    return s_scale == 1.0f ? v : (uint32_t)((float)v * s_scale + 0.5f);
}

/* Lazily, on the executor's thread. A device that cannot be made sends the
 * work back to the CPU path for good. */
static int ready(void)
{
    const char *w;

    if (s_dev)
        return 1;
    if (s_failed)
        return 0;
    w = getenv("RECOMP_NV2A_D3D11_WARP");
    if (nv2a_d3d11_init(w && *w && *w != '0'))
        return 1;
    s_failed = 1;
    fprintf(stderr, "  [NV2A-D3D11] falling back to the CPU rasteriser\n");
    nv2a_gpu_backend_register(NULL);
    return 0;
}

/* ---- targets ------------------------------------------------------------ */

#define MAX_TARGETS 64     /* races double-buffer many reflection and shadow targets */

typedef struct {
    uint32_t va, w, h, depth, last_used;
    uint32_t draws, draws_frame;    /* draws into it during frame draws_frame */
    uint32_t pitch, swizzled, bpp, aa;   /* the guest surface's layout, for write-back */
    uint32_t dirty;                 /* drawn since the last write-back */
    uint32_t unread;                /* STATS: draws since its image was last read */
    uint32_t pw, ph;                /* the texture: w, h at the internal resolution */
    uint32_t aax, aay;              /* the title's anti-aliasing the size allows for */
    ID3D11Texture2D *tex;
    ID3D11RenderTargetView *rtv;
    ID3D11DepthStencilView *dsv;
    ID3D11ShaderResourceView *srv;  /* made when a texture stage samples it */
    ID3D11Texture2D *self_tex;      /* a copy, made when a draw into it samples it (self_copy) */
    ID3D11ShaderResourceView *self_srv;
} Target;

static Target s_color[MAX_TARGETS], s_depth[MAX_TARGETS];

/* RECOMP_NV2A_D3D11_STATS: draws whose output nobody used. A colour target's
 * draws count as read when a texture stage samples it, the window presents
 * it or it is written back to guest memory; a colour clear of a target with
 * draws not read since is that many draws discarded, kept per target. (A
 * shadow pass's colour target counts here although its depth is used.) */
static struct { uint32_t va, w, h, n; } s_disc[16];
static uint64_t s_disc_total;

static void disc_note(const Target *c)
{
    int i, k = -1;
    s_disc_total += c->unread;
    for (i = 0; i < 16; i++) {
        if (s_disc[i].va == c->va && s_disc[i].w == c->w) { k = i; break; }
        if (k < 0 && !s_disc[i].n) k = i;
    }
    if (k >= 0) {
        s_disc[k].va = c->va; s_disc[k].w = c->w; s_disc[k].h = c->h;
        s_disc[k].n += c->unread;
    }
}
static uint32_t s_rt_samples;       /* draws that sampled a GPU-drawn surface */
static uint32_t s_self_draws;       /* ... of them, the surface they drew into (self_copy) */
static double s_self_px;            /* pixels copied for those */
static int s_draw_rt;               /* the current draw's texture 0 is one (the flight recorder) */
static int s_draw_rt1;              /* its texture 1 is one */
static Target *s_tt_last;           /* the target target_texture handed out last */
/* While incidents are on: the surfaces drawn on the GPU that the frame's last
 * pass onto a screen-sized target read, by stage (the final composite's
 * scene, bloom and blur); past_record keeps a small copy of each. */
#define POST_IN 4
static Target *s_post_src[POST_IN];
static uint32_t s_post_draw = ~0u;  /* the draw they belong to */
static int s_draw_fb;               /* the current draw's target is screen-sized */
static int s_shadow_off;            /* F9 (diagnosis): every shadow-map lookup lit */
/* Depth-tested draws by zeta format (0 none, 1 Z16, 2 Z24S8) and the clip
 * range they ran under: reported with the flip statistics. */
static int      s_trace_left;       /* draws still to log after a dump */
static const char *s_mid_dir;       /* set by a dump: mid-frame dumps go there */
static uint32_t s_mid_frame;        /* the one frame they are taken in */
static uint32_t write_target_bmp(const Target *t, const char *path);
static void write_target_full(const Target *t, const char *path);
static void dump_draw_textures(const Nv2aGpuDraw *d);
/* capture_frames: presented frames still to record; F10 dumps after them. */
static int s_capture_left, s_capture_then_dump;
static char s_capture_dir[600];      /* where capture_frames writes them */
/* A dump asked for from outside the flip (the end of a capture, an incident
 * of recomp_incident.h on any thread): dump_targets takes it into s_dump_dir. */
static char s_dump_dir[600];
static volatile LONG s_dump_now;
/* The flight recorder (past_write): the last DREC_MAX draws in brief, kept
 * while incidents are on, so the frames an incident writes come with what
 * each of them drew. Allocated when incidents turn out to be on (drec_alloc):
 * at race rates the ring turns over in about a second, so all of it is in
 * use, and none of it is needed without them. */
typedef struct {
    uint32_t frame, target, nidx, verts, vp, tex[4], blend, cmask, sp;
    uint32_t box;                   /* its DrawBox in s_dbox + 1, or 0 */
    uint32_t va0, span0, stride0;   /* attribute 0's array: guest address, bytes, stride */
    int32_t moff0;                  /* where it lies in the GPU mirror, or -1 (copied) */
    uint8_t prim, xf, state, fmt[4];
} DrawRec;
/* A draw whose texture 0 is a surface drawn on the GPU (a screen-space pass)
 * with at most DREC_BOX_VERTS vertices: the range of what its vertex program
 * puts out, run on the CPU -- oPos x, y, w, texture 0 s, t and diffuse alpha,
 * min then max -- and its vertices from s_dvert[vofs]. Few draws have one,
 * so they have a ring of their own; owner is the s_drec slot of the draw, so
 * an entry the ring has since given to a newer draw is not taken for it. */
typedef struct {
    uint32_t owner;
    float box[12];
    uint32_t vofs, nneg;            /* nneg: vertices with oPos.w <= 0 (behind the eye) */
    uint8_t has_verts;              /* its vertices are in s_dvert */
} DrawBox;
#define DREC_BOX_VERTS 512u
#define DREC_ALL_VERTS 16384u       /* RECOMP_NV2A_D3D11_DREC_ALL: every draw up to this */
/* Per vertex: oPos xyzw, texture 0 stuq, diffuse rgba. */
#define DVERT_FLOATS 12u
#define DVERT_MAX (DVERT_FLOATS << 16)      /* whole vertices, so none wraps */
static float *s_dvert;
static uint32_t s_dvert_pos;        /* floats written, ever */
#define DREC_MAX 400000
static DrawRec *s_drec;
static uint32_t s_drec_pos;
#define DBOX_MAX 16384u             /* a few dozen screen-space draws a frame */
static DrawBox *s_dbox;
static uint32_t s_dbox_pos, s_dbox_max;
static int s_drec_all;              /* RECOMP_NV2A_D3D11_DREC_ALL */
static int s_past_on = -1;   /* incidents on: the recorder and the past frames */
static void past_write(const char *dir);
static uint32_t s_zdiag_fmt[4];
static float    s_zdiag_min, s_zdiag_max;
/* The frame the title finished is the surface its last draw before the flip
 * rendered into (Swap presents the back buffer it composed last); the
 * largest surface drawn is not (Forza's race draws its HUD on a 640x480
 * buffer after a 1280x480 one, and clears the 1280x480 one before the
 * flip, once it has resolved it into the 640x480 one). */
static uint32_t s_last_va, s_last_w, s_last_h;

/* `src` stretched (filtered) over the rectangle of `dst`; leaves the
 * pipeline for the next draw to set again, as every draw does. Returns 0
 * when there is nothing to draw with. */
static int s_blit_depth;            /* blit(): the source is a depth buffer (ps_blitz) */
static uint32_t s_blits;

static int blit(ID3D11ShaderResourceView *src, ID3D11RenderTargetView *dst,
                 float x, float y, float w, float h)
{
    D3D11_VIEWPORT vp;
    ID3D11ShaderResourceView *none = NULL;

    if (!s_vs_blit || !s_ps_blit || !src || !dst)
        return 0;
    s_blits++;
    s_same_ok = 0;
    vp.TopLeftX = x; vp.TopLeftY = y; vp.Width = w; vp.Height = h;
    vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &dst, NULL);
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, NULL, 0);
    ID3D11DeviceContext_RSSetState(s_ctx, NULL);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_vs_blit, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_blit_depth && s_ps_blitz ? s_ps_blitz : s_ps_blit, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &src);
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 1, &s_smp_linear);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &none);
    return 1;
}

/* The last PAST_FRAMES presented frames, kept on the GPU at PAST_W x PAST_H
 * while incidents are on (recomp_incident.h): a glitch of one frame is gone
 * by the time F10 is pressed, so an incident writes these -- what was on
 * screen just before -- as past_<flip>.bmp with past_frames.txt. One small
 * blit a frame. 240 frames: at 100+ fps that is the 2 s a player takes to
 * see a glitch and press the key (30 held 0.3 s and missed it). */
#define PAST_FRAMES 240
#define PAST_W 512
#define PAST_H 384
static ID3D11Texture2D *s_past_tex[PAST_FRAMES];
static ID3D11RenderTargetView *s_past_rtv[PAST_FRAMES];
static uint32_t s_past_frame[PAST_FRAMES];
static char s_past_info[PAST_FRAMES][768];
static int s_past_pos, s_past_n;
/* With each: the inputs of its last screen-sized pass (s_post_src), alpha
 * included, at POST_W x POST_H -- what a full-screen effect read. */
#define POST_W 256
#define POST_H 192
static ID3D11Texture2D *s_post_tex[PAST_FRAMES][POST_IN];
static ID3D11RenderTargetView *s_post_rtv[PAST_FRAMES][POST_IN];
static uint32_t s_post_va[PAST_FRAMES][POST_IN];
static int s_post_kept[POST_IN];    /* taken already this frame (before a clear) */

/* A small copy of input `k` of the frame's last screen-sized pass into the
 * ring slot of the frame being drawn. Changes the bound target, viewport
 * and pipeline state (blit). */
static void post_capture(uint32_t k, const Target *p)
{
    s_post_va[s_past_pos][k] = 0;
    if (!p || !p->tex || !p->srv)
        return;
    if (!s_post_tex[s_past_pos][k]) {
        D3D11_TEXTURE2D_DESC td;
        ZeroMemory(&td, sizeof td);
        td.Width = POST_W; td.Height = POST_H; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_post_tex[s_past_pos][k]))
            || FAILED(ID3D11Device_CreateRenderTargetView(s_dev,
                          (ID3D11Resource *)s_post_tex[s_past_pos][k], NULL,
                          &s_post_rtv[s_past_pos][k])))
            return;
    }
    blit(p->srv, s_post_rtv[s_past_pos][k], 0.0f, 0.0f, (float)POST_W, (float)POST_H);
    s_post_va[s_past_pos][k] = p->va;
}

/* And the scene as it grows: after every MID_EVERY-th draw into a target
 * at least 1280 wide, a MID_W x MID_H thumbnail, side by side in one strip
 * per frame (past_<flip>_mid.bmp) -- which group of draws a wrong area
 * appeared in. Taken when the next draw, clear or present begins, which
 * set their own pipeline state afterwards. */
#define MID_EVERY 50
#define MIDS 20
#define MID_W 96
#define MID_H 72
static ID3D11Texture2D *s_mid_tex[PAST_FRAMES];
static ID3D11RenderTargetView *s_mid_rtv[PAST_FRAMES];
static uint32_t s_mid_n[PAST_FRAMES], s_mid_at[PAST_FRAMES][MIDS];
static Target *s_mid_src;           /* to be taken: drew its MID_EVERY-th draw */

/* RECOMP_NV2A_D3D11_MID_FB=1 (diagnosis): the thumbnails follow the
 * 640x480 surfaces (the front buffers) instead of the scene. */
static int mid_fb(void)
{
    static int on = -1;
    if (on < 0)
        on = getenv("RECOMP_NV2A_D3D11_MID_FB") != NULL;
    return on;
}

/* Whether draw count n (1-based) of the scene takes a thumbnail: every
 * MID_EVERY-th, or RECOMP_NV2A_D3D11_MID=<from>:<every> (diagnosis: every
 * <every>-th draw from draw <from> on, to find the one draw that does it). */
static int mid_due(uint32_t n)
{
    static int init;
    static uint32_t from, every = MID_EVERY;
    if (!init) {
        const char *e = getenv("RECOMP_NV2A_D3D11_MID");
        init = 1;
        if (e && *e) {
            char *p;
            from = (uint32_t)strtoul(e, &p, 10);
            if (*p == ':' && strtoul(p + 1, NULL, 10))
                every = (uint32_t)strtoul(p + 1, NULL, 10);
        }
    }
    return n >= from && (n - from) % every == 0;
}

static void mid_take(void)
{
    Target *t = s_mid_src;
    uint32_t n = s_mid_n[s_past_pos];

    s_mid_src = NULL;
    if (!t || !t->tex || n >= MIDS)
        return;
    if (!t->srv && FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)t->tex,
                                                                NULL, &t->srv)))
        return;
    if (!s_mid_tex[s_past_pos]) {
        D3D11_TEXTURE2D_DESC td;
        ZeroMemory(&td, sizeof td);
        td.Width = MID_W * MIDS; td.Height = MID_H; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_mid_tex[s_past_pos]))
            || FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)s_mid_tex[s_past_pos],
                                                          NULL, &s_mid_rtv[s_past_pos])))
            return;
    }
    blit(t->srv, s_mid_rtv[s_past_pos], (float)(n * MID_W), 0.0f, (float)MID_W, (float)MID_H);
    s_mid_at[s_past_pos][n] = t->draws;
    s_mid_n[s_past_pos] = n + 1;
}

/* Guest pixels (w x h, 0xAARRGGBB, `pitch` bytes a row) into `dst`, which
 * is dw x dh: directly when the sizes agree, else through a scratch texture
 * of the guest's size and a blit. Returns 0 when that failed. */
static int upload_scaled(const void *px, uint32_t pitch, uint32_t w, uint32_t h,
                          ID3D11Resource *dst_res, UINT dst_sub, ID3D11RenderTargetView *dst,
                          uint32_t dw, uint32_t dh)
{
    static ID3D11Texture2D *up;
    static ID3D11ShaderResourceView *up_srv;
    static uint32_t uw, uh;
    D3D11_BOX box;

    if (dw == w && dh == h) {
        box.left = 0; box.top = 0; box.front = 0;
        box.right = w; box.bottom = h; box.back = 1;
        ID3D11DeviceContext_UpdateSubresource(s_ctx, dst_res, dst_sub, &box, px, pitch, 0);
        return 1;
    }
    if (!up || uw != w || uh != h) {
        D3D11_TEXTURE2D_DESC td;
        if (up_srv) ID3D11ShaderResourceView_Release(up_srv);
        if (up) ID3D11Texture2D_Release(up);
        up = NULL; up_srv = NULL;
        ZeroMemory(&td, sizeof td);
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &up))
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)up, NULL, &up_srv)))
            return 0;
        uw = w; uh = h;
    }
    ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)up, 0, NULL, px, pitch, 0);
    return blit(up_srv, dst, 0.0f, 0.0f, (float)dw, (float)dh);
}

static void target_release(Target *t)
{
    if (t->self_srv) ID3D11ShaderResourceView_Release(t->self_srv);
    if (t->self_tex) ID3D11Texture2D_Release(t->self_tex);
    if (t->srv) ID3D11ShaderResourceView_Release(t->srv);
    if (t->rtv) ID3D11RenderTargetView_Release(t->rtv);
    if (t->dsv) ID3D11DepthStencilView_Release(t->dsv);
    if (t->tex) ID3D11Texture2D_Release(t->tex);
    memset(t, 0, sizeof *t);
}

/* An empty texture and its view for `t`: pw x ph real pixels, a colour target
 * or a depth buffer (cleared). */
static int target_make(Target *t, int depth, uint32_t pw, uint32_t ph)
{
    D3D11_TEXTURE2D_DESC td;

    ZeroMemory(&td, sizeof td);
    td.Width = pw; td.Height = ph;
    td.MipLevels = 1; td.ArraySize = 1;
    /* Depth is typeless so a later pass can sample it: a shadow map is the
     * depth buffer of the pass that drew it (shadow_texture). */
    td.Format = depth ? DXGI_FORMAT_R24G8_TYPELESS : DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = depth ? D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE
                         : D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &t->tex)))
        return 0;
    if (depth) {
        D3D11_DEPTH_STENCIL_VIEW_DESC dv;
        ZeroMemory(&dv, sizeof dv);
        dv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        if (FAILED(ID3D11Device_CreateDepthStencilView(s_dev, (ID3D11Resource *)t->tex, &dv, &t->dsv)))
            return 0;
        ID3D11DeviceContext_ClearDepthStencilView(s_ctx, t->dsv,
            D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
    } else if (FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)t->tex, NULL, &t->rtv))) {
        return 0;
    }
    t->pw = pw;
    t->ph = ph;
    return 1;
}

/* The target standing for guest surface `va`, at least w x h, for a surface
 * the title anti-aliases aax x aay times (px_len_axis). Growing one keeps
 * what it held (a title narrows and widens the clip on one surface). A depth
 * buffer (set s_depth) has the real size of `pair`, the colour target it is
 * bound with. */
static Target *target_get(Target *set, const Target *pair, uint32_t va, uint32_t w,
                          uint32_t h, const Nv2aGpuSurface *s, uint32_t aax, uint32_t aay)
{
    const int depth = pair != NULL;
    uint32_t pw, ph;
    Target *t = NULL, *old = NULL, fresh;
    int i;

    if (!aax) aax = 1;
    if (!aay) aay = 1;

    if (w > 4096) w = 4096;
    if (h > 4096) h = 4096;
    if (!w || !h)
        return NULL;
    /* A depth target is bound with a colour target of exactly its size, and a
     * title pairs one zeta surface with colour surfaces of several sizes
     * (Forza: 5-7 a frame). Keyed by address alone, every switch released
     * and re-created the texture -- at a high internal resolution hundreds
     * of large allocations a second, until the driver stalled past the GPU
     * timeout. Depth targets are kept per address and size. */
    for (i = 0; i < MAX_TARGETS; i++)
        if (set[i].tex && set[i].va == va
            && (!depth || (set[i].w == w && set[i].h == h
                           && set[i].aax == aax && set[i].aay == aay
                           && set[i].pw == pair->pw && set[i].ph == pair->ph))) { t = &set[i]; break; }
    /* A colour surface the title uses with more than one anti-aliasing mode
     * (Forza draws its 1280x480 race surface 2x1 and also sets it up 2x2)
     * keeps the target it has as long as it is large enough: made for the
     * least anti-aliasing seen on each axis, the largest size, it is made
     * again only to grow. Matching the factors exactly re-made two
     * 5120x2880 targets every frame; taking the most anti-aliasing halved
     * the lines of the 2x1 race picture. */
    if (t && !depth && t->w >= w && t->h >= h && aax >= t->aax && aay >= t->aay) {
        t->last_used = s_frame;
        return t;
    }
    if (t && depth && t->w == w && t->h == h) {
        t->last_used = s_frame;
        return t;
    }
    if (t) {
        old = t;
        if (!depth) {            /* keep the larger of each dimension */
            if (old->w > w) w = old->w;
            if (old->h > h) h = old->h;
            if (old->aax < aax) aax = old->aax;
            if (old->aay < aay) aay = old->aay;
        }
    } else {
        /* A free slot, or the least recently used. */
        t = &set[0];
        for (i = 0; i < MAX_TARGETS; i++) {
            if (!set[i].tex) { t = &set[i]; break; }
            if (set[i].last_used < t->last_used) t = &set[i];
        }
        if (t->tex)
            target_release(t);
    }

    memset(&fresh, 0, sizeof fresh);
    pw = pair ? pair->pw : px_len_axis(w, s_scale_x, aax);
    ph = pair ? pair->ph : px_len_axis(h, s_scale_y, aay);
    if (!target_make(&fresh, depth, pw, ph)) {
        target_release(&fresh);
        return NULL;
    }
    if (!depth) {
        if (old) {
            D3D11_BOX box;
            box.left = 0; box.top = 0; box.front = 0;
            /* An old target made for other anti-aliasing can be larger. */
            box.right = old->pw < pw ? old->pw : pw;
            box.bottom = old->ph < ph ? old->ph : ph;
            box.back = 1;
            ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)fresh.tex, 0,
                0, 0, 0, (ID3D11Resource *)old->tex, 0, &box);
        } else if (s && s->bytes_per_pixel == 4 && !s->swizzled && s->pitch >= w * 4) {
            /* Whatever the title (or the CPU) put there before the first
             * draw: a splash written by the CPU is not lost. */
            const uint8_t *src = (const uint8_t *)xbox_GetMemoryOffset() + va;
            upload_scaled(src, s->pitch, w, h, (ID3D11Resource *)fresh.tex, 0, fresh.rtv, pw, ph);
        }
    }
    if (old)
        target_release(old);
    s_st.tgt_new[depth ? 1 : 0]++;
    fresh.va = va; fresh.w = w; fresh.h = h; fresh.depth = (uint32_t)depth;
    fresh.aax = aax; fresh.aay = aay;
    if (s) {
        fresh.pitch = s->pitch; fresh.swizzled = s->swizzled;
        fresh.bpp = s->bytes_per_pixel; fresh.aa = s->aa_sx > 1 || s->aa_sy > 1;
    }
    fresh.last_used = s_frame;
    *t = fresh;
    return t;
}

static uint32_t surface_w(const Nv2aGpuSurface *s)
{
    if (s->swizzled)
        return s->swz_width;
    return s->bytes_per_pixel ? s->pitch / s->bytes_per_pixel : 0;
}

static uint32_t surface_h(const Nv2aGpuSurface *s)
{
    return s->swizzled ? s->swz_height : s->height;
}

/* RECOMP_NV2A_D3D11_WRITEBACK=1 (phase C experiment): when the title moves
 * on from a colour target it drew into, that target's pixels are written
 * back to guest memory, linear or swizzled as the surface is laid out, so
 * CPU code that reads a rendered image (a livery composited on the GPU and
 * then compressed on the CPU) sees it. 32-bit surfaces without
 * anti-aliasing only. Off by default: it reads back every target. */
static Target *s_wb_prev;

static uint32_t wb_morton(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    uint32_t off = 0, bit = 0, sw = w, sh = h;
    while (sw > 1 || sh > 1) {
        if (sw > 1) { off |= (x & 1u) << bit++; x >>= 1; sw >>= 1; }
        if (sh > 1) { off |= (y & 1u) << bit++; y >>= 1; sh >>= 1; }
    }
    return off;
}

static void writeback_target(Target *r)
{
    static int on = -1;
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
    uint32_t *px, x, y;

    if (on < 0)
        on = getenv("RECOMP_NV2A_D3D11_WRITEBACK") != NULL;
    if (!on || !r || !r->tex || r->depth || !r->dirty || r->bpp != 4 || r->aa)
        return;
    r->dirty = 0;
    r->unread = 0;
    px = (uint32_t *)malloc((size_t)r->w * r->h * 4);
    if (!px)
        return;
    if (nv2a_d3d11_read_surface(r->va, 0, 0, r->w, r->h, px)) {
        for (y = 0; y < r->h; y++)
            for (x = 0; x < r->w; x++) {
                size_t o = r->swizzled ? (size_t)wb_morton(x, y, r->w, r->h) * 4
                                       : (size_t)y * r->pitch + (size_t)x * 4;
                memcpy(mem + r->va + o, &px[(size_t)y * r->w + x], 4);
            }
    }
    free(px);
}

/* Colour and depth targets for a surface, bound, with the viewport. */
static int bind_targets(const Nv2aGpuSurface *s, Target **color, Target **depth)
{
    D3D11_VIEWPORT vp;
    Target *c, *d;
    static const Target *seg_c;
    uint32_t made = s_st.tgt_new[0] + s_st.tgt_new[1];

    c = target_get(s_color, NULL, s->color_va, surface_w(s), surface_h(s), s, s->aa_sx, s->aa_sy);
    if (!c)
        return 0;
    /* A depth target exactly the colour target's size: D3D11 binds them as
     * a pair. Keyed by the zeta address, 0 included, as the CPU path keys
     * its depth buffers. */
    d = target_get(s_depth, c, s->zeta_va, c->w, c->h, NULL, c->aax, c->aay);
    if (!d)
        return 0;
    s_rt_rx = (float)c->pw / (float)c->w;
    s_rt_ry = (float)c->ph / (float)c->h;
    if (c != seg_c || made != s_st.tgt_new[0] + s_st.tgt_new[1]) {
        seg_c = c;
        frame_timer_seg(c->va, c->pw, c->ph, s_st.tgt_new[0] + s_st.tgt_new[1] - made);
    }
    if (s_wb_prev && s_wb_prev != c)
        writeback_target(s_wb_prev);
    s_wb_prev = c;
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &c->rtv, d->dsv);
    vp.TopLeftX = 0; vp.TopLeftY = 0;
    vp.Width = (float)c->pw; vp.Height = (float)c->ph;
    vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    *color = c;
    *depth = d;
    return 1;
}

/* ---- state objects ------------------------------------------------------ */

static D3D11_BLEND blend_factor(uint32_t f, int alpha)
{
    switch (f) {
    case 0x0000: return D3D11_BLEND_ZERO;
    case 0x0001: return D3D11_BLEND_ONE;
    /* The alpha half of D3D11's blend takes no colour factors; the alpha
     * channel of a colour factor is the matching alpha factor. */
    case 0x0300: return alpha ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_SRC_COLOR;
    case 0x0301: return alpha ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_INV_SRC_COLOR;
    case 0x0302: return D3D11_BLEND_SRC_ALPHA;
    case 0x0303: return D3D11_BLEND_INV_SRC_ALPHA;
    case 0x0304: return D3D11_BLEND_DEST_ALPHA;
    case 0x0305: return D3D11_BLEND_INV_DEST_ALPHA;
    case 0x0306: return alpha ? D3D11_BLEND_DEST_ALPHA : D3D11_BLEND_DEST_COLOR;
    case 0x0307: return alpha ? D3D11_BLEND_INV_DEST_ALPHA : D3D11_BLEND_INV_DEST_COLOR;
    case 0x0308: return D3D11_BLEND_SRC_ALPHA_SAT;
    /* Constant colour and constant alpha both go through the blend factor;
     * for constant alpha it is set to (a, a, a, a) -- see draw_state(). */
    case 0x8001: case 0x8003: return D3D11_BLEND_BLEND_FACTOR;
    case 0x8002: case 0x8004: return D3D11_BLEND_INV_BLEND_FACTOR;
    default:     return alpha ? D3D11_BLEND_ZERO : D3D11_BLEND_ONE;
    }
}

static D3D11_BLEND_OP blend_op(uint32_t eq)
{
    switch (eq) {
    case 0x800A: return D3D11_BLEND_OP_SUBTRACT;
    case 0x800B: return D3D11_BLEND_OP_REV_SUBTRACT;
    case 0x8007: return D3D11_BLEND_OP_MIN;
    case 0x8008: return D3D11_BLEND_OP_MAX;
    default:     return D3D11_BLEND_OP_ADD;    /* 0x8006, and the signed adds */
    }
}

static D3D11_COMPARISON_FUNC compare(uint32_t f)
{
    if (f >= 0x200 && f <= 0x207)
        return (D3D11_COMPARISON_FUNC)(D3D11_COMPARISON_NEVER + (f - 0x200));
    return D3D11_COMPARISON_ALWAYS;
}

static D3D11_STENCIL_OP stencil_op(uint32_t op)
{
    switch (op) {
    case 0x0000: return D3D11_STENCIL_OP_ZERO;
    case 0x1E01: return D3D11_STENCIL_OP_REPLACE;
    case 0x1E02: return D3D11_STENCIL_OP_INCR_SAT;
    case 0x1E03: return D3D11_STENCIL_OP_DECR_SAT;
    case 0x150A: return D3D11_STENCIL_OP_INVERT;
    case 0x8507: return D3D11_STENCIL_OP_INCR;
    case 0x8508: return D3D11_STENCIL_OP_DECR;
    default:     return D3D11_STENCIL_OP_KEEP;
    }
}

static UINT8 write_mask(uint32_t nv)
{
    return (UINT8)(((nv >> 16) & 1 ? D3D11_COLOR_WRITE_ENABLE_RED : 0)
                 | ((nv >> 8) & 1 ? D3D11_COLOR_WRITE_ENABLE_GREEN : 0)
                 | (nv & 1 ? D3D11_COLOR_WRITE_ENABLE_BLUE : 0)
                 | ((nv >> 24) & 1 ? D3D11_COLOR_WRITE_ENABLE_ALPHA : 0));
}

/* Small caches of state objects keyed by their description: titles cycle
 * through a handful, and creating one per draw is what D3D11 punishes. */
#define STATE_CACHE 256
static struct { D3D11_BLEND_DESC d; ID3D11BlendState *o; } s_blend[STATE_CACHE];
static struct { D3D11_DEPTH_STENCIL_DESC d; ID3D11DepthStencilState *o; } s_dss[STATE_CACHE];
static struct { D3D11_RASTERIZER_DESC d; ID3D11RasterizerState *o; } s_rast[STATE_CACHE];
static struct { D3D11_SAMPLER_DESC d; ID3D11SamplerState *o; } s_samp[STATE_CACHE];
static int s_nblend, s_ndss, s_nrast, s_nsamp;

#define CACHED_STATE(name, Desc, Obj, arr, n, create)                          \
    static Obj *name(const Desc *d)                                            \
    {                                                                          \
        Obj *o = NULL;                                                         \
        int i;                                                                 \
        for (i = 0; i < n; i++)                                                \
            if (!memcmp(&arr[i].d, d, sizeof *d))                              \
                return arr[i].o;                                               \
        if (FAILED(create(s_dev, d, &o)))                                      \
            return NULL;                                                       \
        if (n == STATE_CACHE) {    /* full: start over, rarely if ever */      \
            for (i = 0; i < n; i++)                                            \
                IUnknown_Release((IUnknown *)arr[i].o);                        \
            n = 0;                                                             \
        }                                                                      \
        arr[n].d = *d;                                                         \
        arr[n].o = o;                                                          \
        n++;                                                                   \
        return o;                                                              \
    }

CACHED_STATE(get_blend, D3D11_BLEND_DESC, ID3D11BlendState, s_blend, s_nblend,
             ID3D11Device_CreateBlendState)
CACHED_STATE(get_dss, D3D11_DEPTH_STENCIL_DESC, ID3D11DepthStencilState, s_dss, s_ndss,
             ID3D11Device_CreateDepthStencilState)
CACHED_STATE(get_rast, D3D11_RASTERIZER_DESC, ID3D11RasterizerState, s_rast, s_nrast,
             ID3D11Device_CreateRasterizerState)
CACHED_STATE(get_samp, D3D11_SAMPLER_DESC, ID3D11SamplerState, s_samp, s_nsamp,
             ID3D11Device_CreateSamplerState)

static void set_scissor(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    D3D11_RECT r;
    r.left = (LONG)x0; r.top = (LONG)y0; r.right = (LONG)x1; r.bottom = (LONG)y1;
    ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &r);
}

/* A scissor in guest pixels on the bound target, at its internal size. */
static void set_scissor_guest(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    set_scissor((uint32_t)((float)x0 * s_rt_rx + 0.5f), (uint32_t)((float)y0 * s_rt_ry + 0.5f),
                (uint32_t)((float)x1 * s_rt_rx + 0.5f), (uint32_t)((float)y1 * s_rt_ry + 0.5f));
}

static void set_raster(int cull_mode, int front_ccw, int depth_clip,
                       int depth_bias, float slope_bias)
{
    D3D11_RASTERIZER_DESC rd;
    ID3D11RasterizerState *o;

    ZeroMemory(&rd, sizeof rd);
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = (D3D11_CULL_MODE)cull_mode;
    rd.FrontCounterClockwise = front_ccw;
    rd.DepthBias = depth_bias;
    rd.SlopeScaledDepthBias = slope_bias;
    /* Near and far planes clip, as the CPU path's near-plane clipper does,
     * unless the title asked for depth to be clamped (SET_ZMIN_MAX_CONTROL):
     * without clipping D3D11 clamps depth to the viewport's range. x and y
     * clip to the target and the scissor cuts to the clip rect. */
    rd.DepthClipEnable = depth_clip ? TRUE : FALSE;
    rd.ScissorEnable = TRUE;
    o = get_rast(&rd);
    ID3D11DeviceContext_RSSetState(s_ctx, o);
}

static int stats_on(void);

/* Blend, depth/stencil and rasteriser state for a draw. Returns 0 when the
 * title culls both faces, which draws nothing. */
static int draw_state(const Nv2aRenderState *r, const Nv2aGpuSurface *s)
{
    static int cull_on = -1;
    D3D11_BLEND_DESC bd;
    D3D11_DEPTH_STENCIL_DESC dd;
    float factor[4];
    int cull = D3D11_CULL_NONE;

    ZeroMemory(&bd, sizeof bd);
    bd.RenderTarget[0].BlendEnable = r->blend_enable ? TRUE : FALSE;
    bd.RenderTarget[0].SrcBlend = blend_factor(r->blend_src, 0);
    bd.RenderTarget[0].DestBlend = blend_factor(r->blend_dst, 0);
    bd.RenderTarget[0].BlendOp = blend_op(r->blend_eq);
    bd.RenderTarget[0].SrcBlendAlpha = blend_factor(r->blend_src, 1);
    bd.RenderTarget[0].DestBlendAlpha = blend_factor(r->blend_dst, 1);
    bd.RenderTarget[0].BlendOpAlpha = blend_op(r->blend_eq);
    if (!r->blend_enable) {
        bd.RenderTarget[0].SrcBlend = bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].BlendOp = bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    }
    bd.RenderTarget[0].RenderTargetWriteMask = write_mask(r->color_mask);
    factor[0] = (float)((r->blend_color >> 16) & 0xFF) / 255.0f;
    factor[1] = (float)((r->blend_color >> 8) & 0xFF) / 255.0f;
    factor[2] = (float)(r->blend_color & 0xFF) / 255.0f;
    factor[3] = (float)(r->blend_color >> 24) / 255.0f;
    if (r->blend_src == 0x8003 || r->blend_src == 0x8004
        || r->blend_dst == 0x8003 || r->blend_dst == 0x8004)
        factor[0] = factor[1] = factor[2] = factor[3];      /* constant alpha */
    ID3D11DeviceContext_OMSetBlendState(s_ctx, get_blend(&bd), factor, 0xFFFFFFFFu);

    ZeroMemory(&dd, sizeof dd);
    /* The CPU path writes depth when the mask is on even with the test off;
     * D3D11 writes only with the test enabled, so that is ALWAYS. */
    dd.DepthEnable = (r->depth_test_enable || r->depth_write) ? TRUE : FALSE;
    dd.DepthFunc = r->depth_test_enable ? compare(r->depth_func) : D3D11_COMPARISON_ALWAYS;
    {
        static int nodepth = -1;                /* RECOMP_NV2A_D3D11_NODEPTH: diagnosis */
        if (nodepth < 0)
            nodepth = getenv("RECOMP_NV2A_D3D11_NODEPTH") != NULL;
        if (nodepth)
            dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    }
    dd.DepthWriteMask = r->depth_write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    dd.StencilEnable = r->stencil_enable ? TRUE : FALSE;
    dd.StencilReadMask = (UINT8)r->stencil_func_mask;
    dd.StencilWriteMask = (UINT8)r->stencil_write_mask;
    dd.FrontFace.StencilFunc = compare(r->stencil_func);
    dd.FrontFace.StencilFailOp = stencil_op(r->stencil_fail);
    dd.FrontFace.StencilDepthFailOp = stencil_op(r->stencil_zfail);
    dd.FrontFace.StencilPassOp = stencil_op(r->stencil_zpass);
    dd.BackFace = dd.FrontFace;
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, get_dss(&dd), r->stencil_ref & 0xFF);

    /* The title's cull state. Shadow passes depend on it: drawing only the
     * back faces into the map keeps the lit side of a body from shadowing
     * itself (with both faces the car showed rings and triangles of its
     * shadow mesh). RECOMP_NV2A_D3D11_CULL=0 draws both faces (diagnosis). */
    if (cull_on < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D11_CULL");
        cull_on = !(e && *e == '0');
    }
    if (cull_on && r->cull_enable) {
        if (r->cull_face == 0x408)                /* GL_FRONT_AND_BACK */
            return 0;
        cull = r->cull_face == 0x404 ? D3D11_CULL_FRONT : D3D11_CULL_BACK;
    }
    /* A w-buffered draw (SET_CONTROL0 Z_PERSPECTIVE) writes its depth from w
     * in the pixel shader, which also applies the clip range: z/w is not its
     * depth, so the rasterizer must not clip on it. */
    {
        static int no_w = -1;              /* RECOMP_NV2A_D3D11_NO_WDEPTH: diagnosis, z/w */
        if (no_w < 0)
            no_w = getenv("RECOMP_NV2A_D3D11_NO_WDEPTH") != NULL;
        s_wdepth = !no_w && r->z_perspective && (r->depth_test_enable || r->depth_write)
                   && s_ps_rc_w;
    }
    /* Polygon offset. The depth target is D24, whose bias unit is 2^-24 of
     * the range; the title's units are steps of its own zeta format, which
     * zmax converts. The slope is measured per pixel, and ours are smaller
     * than the console's by the target's scale (the larger of its two axes',
     * s_rt_rx / s_rt_ry), so the factor grows by that. A
     * w-buffered draw writes its depth in the pixel shader, where the
     * rasterizer's bias does not reach: the shader adds it (nv_zb, in zeta
     * units). */
    {
        int bias = 0;
        float slope = 0.0f, zb_units = 0.0f, zb_factor = 0.0f;
        float zmax = s->zeta_format == 1 ? 65535.0f : 16777215.0f;
        static int no_off = -1;            /* RECOMP_NV2A_D3D11_NO_POLY_OFFSET: diagnosis */

        if (no_off < 0)
            no_off = getenv("RECOMP_NV2A_D3D11_NO_POLY_OFFSET") != NULL;
        if (!no_off && r->poly_offset_fill
                && (r->poly_offset_units != 0.0f || r->poly_offset_factor != 0.0f)) {
            s_st.poly_offset++;
            if (stats_on()) {
                /* The first few distinct settings, for the statistics. */
                static float seen[8][2];
                static int nseen;
                int k;
                for (k = 0; k < nseen; k++)
                    if (seen[k][0] == r->poly_offset_factor && seen[k][1] == r->poly_offset_units)
                        break;
                if (k == nseen && nseen < 8) {
                    seen[nseen][0] = r->poly_offset_factor;
                    seen[nseen][1] = r->poly_offset_units;
                    nseen++;
                    fprintf(stderr, "  [NV2A-D3D11] polygon offset: factor %g units %g%s\n",
                            r->poly_offset_factor, r->poly_offset_units,
                            s_wdepth ? " (w-buffered)" : "");
                }
            }
            if (s_wdepth) {
                zb_units = r->poly_offset_units;
                zb_factor = r->poly_offset_factor * (s_rt_rx > s_rt_ry ? s_rt_rx : s_rt_ry);
                s_st.poly_offset_w++;
            } else {
                double b = (double)r->poly_offset_units * 16777216.0 / zmax;
                bias = (int)(b < 0 ? b - 0.5 : b + 0.5);
                slope = r->poly_offset_factor * (s_rt_rx > s_rt_ry ? s_rt_rx : s_rt_ry);
            }
        }
        if (s_wdepth && (s_frame_cb.zs[1] != r->depth_min || s_frame_cb.zs[2] != r->depth_max
                         || s_frame_cb.zs[3] != (r->depth_clip ? 1.0f : 0.0f)
                         || s_frame_cb.zb[0] != zb_units || s_frame_cb.zb[1] != zb_factor)) {
            s_frame_cb.zs[1] = r->depth_min;
            s_frame_cb.zs[2] = r->depth_max;
            s_frame_cb.zs[3] = r->depth_clip ? 1.0f : 0.0f;
            s_frame_cb.zb[0] = zb_units;
            s_frame_cb.zb[1] = zb_factor;
            upload(s_cb_frame, &s_frame_cb, sizeof s_frame_cb);
        }
        /* Screen y points down on both sides, so GL_CCW (0x901) on the NV2A's
         * surface is counter-clockwise in D3D11's window too. */
        set_raster(cull, r->front_face == 0x901, s_wdepth ? 0 : (int)r->depth_clip,
                   bias, slope);
    }
    return 1;
}

/* ---- textures ----------------------------------------------------------- */

/* A race samples several hundred textures a frame; with fewer entries they
 * evicted each other and ~160 were uploaded again every frame. A scene with
 * many cars at high detail can sample more than 2048 (hundreds of BC
 * textures created again every frame): RECOMP_NV2A_D3D11_TEX_CACHE sets
 * the entries used, 2048 (default), 4096 or 8192 (MAX_TEXTURES). */
#define MAX_TEXTURES 8192
#define TEX_BUCKETS  8192
static int s_tex_max = 2048;
/* Entries given up for a new texture while used in the last 2 frames: the
 * cache is smaller than what the scene samples (the [TEX-CACHE] line). */
static uint32_t s_tex_evict, s_tex_evict_hot;

typedef struct {
    uint32_t offset, color, width, height, pitch, palette, depth, levels;
    uint32_t hash, checked, last_used;
    uint32_t draw;                  /* s_draws when last handed out */
    /* Write signatures of the texture's pages (and its palette's) since the
     * upload, when guest_dirty tracks them: unchanged means not re-read. */
    uint32_t watched;
    uint64_t sig, psig;
    ID3D11Resource *tex;            /* a Texture2D, or a Texture3D for a volume */
    ID3D11ShaderResourceView *srv;
    /* srv is a pack image's (tex_pack.h; tex NULL): a texture of its own size,
     * whose level n + rshift matches the title's level n. */
    uint32_t packed;
    int rshift;
    uint32_t pack_wait;             /* the pack image (tex_pack_find) to come in its place */
} TexEntry;

static TexEntry s_tex[MAX_TEXTURES];
/* Entries by guest address: bucket heads and a chain through s_tex_next,
 * rebuilt after an entry is created or replaced. */
static int16_t s_tex_head[TEX_BUCKETS], s_tex_next[MAX_TEXTURES];
static int s_tex_index_stale = 1;

/* Returns whether the number is another one. */
static int tex_cache_read(void)
{
    const char *e = getenv("RECOMP_NV2A_D3D11_TEX_CACHE");
    const int old = s_tex_max, n = e && *e ? atoi(e) : 2048;
    s_tex_max = n >= 8192 ? 8192 : n >= 4096 ? 4096 : 2048;
    return s_tex_max != old;
}

static void tex_cache_say(void)
{
    fprintf(stderr, "  [TEX-CACHE] %d texture entries (RECOMP_NV2A_D3D11_TEX_CACHE)\n", s_tex_max);
}

static void tex_cache_init(void)
{
    static int done;
    if (done)
        return;
    done = 1;
    tex_cache_read();
    tex_cache_say();
}

/* For the [PERF] line's companion: entries in use, and evictions since the
 * previous call (those of entries used in the last 2 frames apart). */
static int s_chain_tearing;   /* the swap chain was made with ALLOW_TEARING */

static void tex_cache_report(void)
{
    int i, used = 0;
    for (i = 0; i < s_tex_max; i++)
        if (s_tex[i].srv)
            used++;
    fprintf(stderr, "  [TEX-CACHE] %d of %d entries in use; %u evicted since the last line, %u of them"
                    " used in the last 2 frames\n", used, s_tex_max, s_tex_evict, s_tex_evict_hot);
    s_tex_evict = s_tex_evict_hot = 0;
}


static uint32_t tex_bucket(uint32_t offset)
{
    return ((offset >> 7) ^ (offset >> 19)) & (TEX_BUCKETS - 1);
}

static void tex_index_rebuild(void)
{
    int i;

    tex_cache_init();
    memset(s_tex_head, 0xFF, sizeof s_tex_head);
    for (i = 0; i < s_tex_max; i++) {
        uint32_t b;
        if (!s_tex[i].srv)
            continue;
        b = tex_bucket(s_tex[i].offset);
        s_tex_next[i] = s_tex_head[b];
        s_tex_head[b] = (int16_t)i;
    }
    s_tex_index_stale = 0;
}
static uint32_t *s_texels;
static size_t    s_texels_n;

/* Every texture in use is hashed once a frame to see whether the guest
 * changed it: four independent 64-bit lanes, as one FNV chain of 32-bit
 * words was bound by the multiply's latency and took a third of the GPU
 * thread in a race. */
static uint32_t hash_bytes(const uint8_t *p, uint32_t n)
{
    const uint64_t k = 0x100000001B3ull;
    uint64_t a = 0xCBF29CE484222325ull, b = a ^ 1, c = a ^ 2, d = a ^ 3, w[4];
    uint32_t i, t;

    s_st.hashed += n;
    for (i = 0; i + 32 <= n; i += 32) {
        memcpy(w, p + i, 32);
        a = (a ^ w[0]) * k; b = (b ^ w[1]) * k;
        c = (c ^ w[2]) * k; d = (d ^ w[3]) * k;
    }
    for (; i + 4 <= n; i += 4) {
        memcpy(&t, p + i, 4);
        a = (a ^ t) * k;
    }
    for (; i < n; i++)
        a = (a ^ p[i]) * k;
    a ^= b * 31u ^ c * 961u ^ d * 29791u;
    return (uint32_t)(a ^ (a >> 32));
}

static uint32_t texture_hash(const Nv2aGpuTexture *t)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t h = hash_bytes(mem + t->offset, t->bytes);

    /* A palettised texture changes colour when its CLUT does. */
    if (t->palette)
        h ^= hash_bytes(mem + t->palette, 256 * 4) * 31u;
    return h;
}

/* The shader resource for a stage, decoded and uploaded when the guest
 * bytes changed. Checked once per frame: within a frame a texture is taken
 * to be what it was at its first use (render-to-texture is phase C). */
/* Mip levels to create: what the title stored, within what D3D allows. */
static uint32_t mip_levels(const Nv2aGpuTexture *t)
{
    uint32_t n = 1, m = t->width | t->height | (t->depth > 1 ? t->depth : 1);

    while (n < t->levels && (m >> n))
        n++;
    return n;
}

/* DXT textures go to the GPU as they are stored, as BC1-3: the NV2A keeps
 * them in plain block order (no swizzle), level after level, which is what
 * D3D11 takes. A 2D texture whose size is a multiple of the block. 0 when the
 * texture has to be decoded instead. */
static DXGI_FORMAT bc_format(const Nv2aGpuTexture *t)
{
    static int off = -1;

    static int vol = -1;

    if (off < 0)
        off = getenv("RECOMP_NV2A_D3D11_NO_BC") != NULL;
    if (off || t->cube || (t->width & 3) || (t->height & 3))
        return DXGI_FORMAT_UNKNOWN;
    if (t->depth > 1) {
        /* BC volumes (bc_upload_volume) where the device takes them; every
         * D3D10-class device should. Otherwise they are decoded. */
        if (vol < 0) {
            UINT s1 = 0, s3 = 0;
            vol = SUCCEEDED(ID3D11Device_CheckFormatSupport(s_dev, DXGI_FORMAT_BC1_UNORM, &s1))
                  && SUCCEEDED(ID3D11Device_CheckFormatSupport(s_dev, DXGI_FORMAT_BC3_UNORM, &s3))
                  && (s1 & s3 & D3D11_FORMAT_SUPPORT_TEXTURE3D);
        }
        if (!vol)
            return DXGI_FORMAT_UNKNOWN;
    }
    switch (t->color) {
    case 0x0C: return DXGI_FORMAT_BC1_UNORM;      /* DXT1 */
    case 0x0E: return DXGI_FORMAT_BC2_UNORM;      /* DXT2/3 */
    case 0x0F: return DXGI_FORMAT_BC3_UNORM;      /* DXT4/5 */
    default:   return DXGI_FORMAT_UNKNOWN;
    }
}

/* Upload a BC texture's levels straight from guest memory. */
static void bc_upload(ID3D11Resource *tex, const Nv2aGpuTexture *t, uint32_t levels)
{
    const uint8_t *p = (const uint8_t *)xbox_GetMemoryOffset() + t->offset;
    uint32_t block = t->color == 0x0C ? 8u : 16u, lv;

    for (lv = 0; lv < levels; lv++) {
        uint32_t w = t->width >> lv ? t->width >> lv : 1;
        uint32_t h = t->height >> lv ? t->height >> lv : 1;
        uint32_t row = ((w + 3) / 4) * block, rows = (h + 3) / 4;
        ID3D11DeviceContext_UpdateSubresource(s_ctx, tex, lv, NULL, p, row, row * rows);
        p += (size_t)row * rows;
    }
}

/* The same for a volume. The console keeps up to four slices together: each
 * block of a group's first slice is followed by the same block of the
 * others, groups of four slices one after another (the sampler's
 * addressing); D3D wants each slice whole, so the blocks are dealt out to
 * their slices -- a copy per block, no decoding. */
static void bc_upload_volume(ID3D11Resource *tex, const Nv2aGpuTexture *t, uint32_t levels)
{
    static uint8_t *buf;
    static size_t cap;
    const uint8_t *p = (const uint8_t *)xbox_GetMemoryOffset() + t->offset;
    uint32_t block = t->color == 0x0C ? 8u : 16u, lv;

    for (lv = 0; lv < levels; lv++) {
        uint32_t w = t->width >> lv ? t->width >> lv : 1;
        uint32_t h = t->height >> lv ? t->height >> lv : 1;
        uint32_t d = t->depth >> lv ? t->depth >> lv : 1;
        uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, bd = d < 4 ? d : 4;
        uint32_t x, y, z;
        size_t slice = (size_t)bw * bh * block, need = slice * d;
        if (need > cap) {
            uint8_t *n = (uint8_t *)realloc(buf, need);
            if (!n)
                return;
            buf = n;
            cap = need;
        }
        for (z = 0; z < d; z++)
            for (y = 0; y < bh; y++)
                for (x = 0; x < bw; x++)
                    memcpy(buf + z * slice + ((size_t)y * bw + x) * block,
                           p + ((((size_t)(z / bd) * bh + y) * bw + x) * bd + z % bd) * block,
                           block);
        ID3D11DeviceContext_UpdateSubresource(s_ctx, tex, lv, NULL, buf, bw * block, (UINT)slice);
        p += need;
    }
}

/* RECOMP_NV2A_D3D11_VERIFY_DIRTY=1 (diagnosis): hash textures whose pages
 * were not written as well, and count the ones that changed anyway (a write
 * the tracking missed) in the statistics. */
static int verify_dirty(void)
{
    static int on = -1;

    if (on < 0)
        on = getenv("RECOMP_NV2A_D3D11_VERIFY_DIRTY") != NULL;
    return on;
}

/* Textures the decoder cannot read (a format the sampler lacks), so that
 * one is not hashed and decoded again every frame only to fail: while its
 * pages are unwritten, the answer stays "no texture". */
#define MAX_TEX_FAILED 64
static struct { uint32_t offset, color, width, height; uint64_t sig; } s_tex_failed[MAX_TEX_FAILED];
static uint32_t s_tex_failed_n;

static int texture_known_bad(const Nv2aGpuTexture *t, const uint8_t *mem)
{
    uint32_t i;

    for (i = 0; i < s_tex_failed_n && i < MAX_TEX_FAILED; i++)
        if (s_tex_failed[i].offset == t->offset && s_tex_failed[i].color == t->color
            && s_tex_failed[i].width == t->width && s_tex_failed[i].height == t->height)
            return !guest_dirty_changed(mem + t->offset, t->bytes, s_tex_failed[i].sig);
    return 0;
}

static void texture_mark_bad(const Nv2aGpuTexture *t, uint64_t sig, uint32_t watched)
{
    uint32_t i, k;

    if (!watched)
        return;
    for (i = 0; i < s_tex_failed_n && i < MAX_TEX_FAILED; i++)
        if (s_tex_failed[i].offset == t->offset && s_tex_failed[i].color == t->color
            && s_tex_failed[i].width == t->width && s_tex_failed[i].height == t->height)
            break;
    k = i < s_tex_failed_n && i < MAX_TEX_FAILED ? i : s_tex_failed_n++ % MAX_TEX_FAILED;
    s_tex_failed[k].offset = t->offset; s_tex_failed[k].color = t->color;
    s_tex_failed[k].width = t->width; s_tex_failed[k].height = t->height;
    s_tex_failed[k].sig = sig;
}

/* Emptied: its views released, the index to be rebuilt. */
static void tex_slot_free(TexEntry *e)
{
    if (e->srv) ID3D11ShaderResourceView_Release(e->srv);
    if (e->tex) ID3D11Resource_Release(e->tex);
    memset(e, 0, sizeof *e);
    s_tex_index_stale = 1;
}

/* A slot for a new texture, emptied: a free one, else the least recently
 * used -- never the entry of another stage of this same draw: its view is
 * not bound yet, and releasing it here leaves rc_setup a dangling one. */
static TexEntry *tex_slot_take(void)
{
    TexEntry *e = NULL;
    int i;

    tex_cache_init();
    for (i = 0; i < s_tex_max; i++) {
        if (!s_tex[i].srv) { e = &s_tex[i]; break; }
        if (s_tex[i].draw == s_draws && s_tex[i].checked == s_frame)
            continue;
        if (!e || s_tex[i].last_used < e->last_used) e = &s_tex[i];
    }
    if (e && e->srv) {
        s_tex_evict++;
        if (e->last_used + 2 >= s_frame)
            s_tex_evict_hot++;
    }
    if (e)
        tex_slot_free(e);
    return e;
}

/* Pack images made into textures: a streamed texture that comes back (at any
 * address) takes the same view without reading the file again. */
#define MAX_PACKED 1024
static struct { uint32_t id; ID3D11ShaderResourceView *srv; int rshift; } s_packed[MAX_PACKED];
static uint32_t s_packed_n, s_packed_old;

/* The levels below a pack image's first, made from it (*held is freed by the
 * caller once the texture has them); returns how many levels there are, 1 when
 * there is no memory. `depth` slices, all alike, lie one under the other: D3D11
 * halves a volume's depth with its sides, which mixes slices, so slices that
 * differ have no levels. */
static uint32_t pack_levels(const uint32_t *px, uint32_t w, uint32_t h, uint32_t depth,
                            D3D11_SUBRESOURCE_DATA sr[16], uint32_t **held)
{
    uint32_t most = w > h ? w : h, levels = 1, lw = w, lh = h, ld = depth, lv, i, *to;
    const uint32_t *from = px;
    size_t n = 0;

    if (depth > most)
        most = depth;
    while (levels < 16 && (most >> levels)) {
        lw = lw > 1 ? lw / 2 : 1; lh = lh > 1 ? lh / 2 : 1; ld = ld > 1 ? ld / 2 : 1;
        n += (size_t)lw * lh * ld;
        levels++;
    }
    *held = to = (uint32_t *)malloc(n ? n * 4 : 4);
    if (!to)
        return 1;
    for (lv = 1, lw = w, lh = h, ld = depth; lv < levels; lv++) {
        size_t one;
        tex_pack_half(to, from, lw, lh);
        lw = lw > 1 ? lw / 2 : 1; lh = lh > 1 ? lh / 2 : 1; ld = ld > 1 ? ld / 2 : 1;
        one = (size_t)lw * lh;
        for (i = 1; i < ld; i++)
            memcpy(to + i * one, to, one * 4);
        sr[lv].pSysMem = from = to;
        sr[lv].SysMemPitch = lw * 4;
        sr[lv].SysMemSlicePitch = lw * lh * 4;
        to += one * ld;
    }
    return levels;
}

/* A pack image made into a texture, on one of the pack's threads: a D3D11 device
 * may be called from any thread (the context may not), and a texture made with
 * its texels and all its levels costs the thread that draws nothing. */
static void *pack_make(void *arg, const char *name, const uint32_t *px, uint32_t w, uint32_t h,
                       uint32_t slices)
{
    ID3D11Device *dev = (ID3D11Device *)arg;
    ID3D11ShaderResourceView *srv = NULL;
    D3D11_SUBRESOURCE_DATA sr[16];
    uint32_t *held = NULL;

    ZeroMemory(sr, sizeof sr);
    sr[0].pSysMem = px;
    sr[0].SysMemPitch = w * 4;
    if (slices > 1) {
        /* A volume: its slices one under the other, as the dump writes it. Slices
         * that differ (a car's clean and worn livery) keep one level. */
        D3D11_TEXTURE3D_DESC vd;
        ID3D11Texture3D *vol = NULL;
        if (h % slices == 0) {
            const size_t one = (size_t)w * (h / slices);
            uint32_t i = 1;
            while (i < slices && !memcmp(px, px + i * one, one * 4))
                i++;
            ZeroMemory(&vd, sizeof vd);
            vd.Width = w; vd.Height = h / slices; vd.Depth = slices;
            vd.MipLevels = i == slices ? pack_levels(px, w, h / slices, slices, sr, &held) : 1;
            vd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            vd.Usage = D3D11_USAGE_IMMUTABLE;
            vd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            sr[0].SysMemSlicePitch = w * (h / slices) * 4;
            if (SUCCEEDED(ID3D11Device_CreateTexture3D(dev, &vd, sr, &vol))) {
                if (FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)vol, NULL, &srv)))
                    srv = NULL;
                ID3D11Texture3D_Release(vol);   /* the view holds it */
            }
        }
        fprintf(stderr, "  [TEXPACK] %s: %ux%u image, %u slices%s\n", name, w, h, slices,
                srv ? "" : " NOT USABLE (height not a multiple of the slices, or no memory)");
    } else {
        /* Level 0 from the image, the rest made from it. */
        D3D11_TEXTURE2D_DESC td;
        ID3D11Texture2D *tex = NULL;
        ZeroMemory(&td, sizeof td);
        td.Width = w; td.Height = h; td.ArraySize = 1;
        td.MipLevels = pack_levels(px, w, h, 1, sr, &held);
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (SUCCEEDED(ID3D11Device_CreateTexture2D(dev, &td, sr, &tex))) {
            if (FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)tex, NULL, &srv)))
                srv = NULL;
            ID3D11Texture2D_Release(tex);   /* the view holds it */
        }
        fprintf(stderr, "  [TEXPACK] %s: %ux%u image%s\n", name, w, h, srv ? "" : " NOT USABLE");
    }
    free(held);
    return srv;
}

static void pack_drop(void *made)
{
    ID3D11ShaderResourceView_Release((ID3D11ShaderResourceView *)made);
}

/* The pack image's view, or NULL: *wait is then the image that is on its way
 * (0: it cannot be used). */
static ID3D11ShaderResourceView *packed_view(uint32_t id, uint32_t width, uint32_t depth,
                                             int *rshift, uint32_t *wait)
{
    ID3D11ShaderResourceView *srv;
    uint32_t i, iw = 0, ih = 0;
    int shift = 0;

    *wait = 0;
    for (i = 0; i < s_packed_n; i++)
        if (s_packed[i].id == id) {
            *rshift = s_packed[i].rshift;
            return s_packed[i].srv;
        }
    if (tex_pack_request(id, depth) == TEX_PACK_FAILED)
        return NULL;
    srv = (ID3D11ShaderResourceView *)tex_pack_take(id, &iw, &ih);
    if (!srv) {
        *wait = id;
        return NULL;
    }
    if (depth > 1) {
        D3D11_SHADER_RESOURCE_VIEW_DESC vd;
        ID3D11ShaderResourceView_GetDesc(srv, &vd);
        if (vd.Texture3D.MipLevels <= 1)
            width = 0;                  /* no levels: none above the title's */
    }
    while (width && ((uint64_t)width << (shift + 1)) <= (uint64_t)iw * 3u / 2u)
        shift++;                        /* the power of two nearest iw / width */
    /* A full table drops its oldest image; textures using it hold their own
     * reference, and it is read again when it comes back. */
    if (s_packed_n < MAX_PACKED) {
        i = s_packed_n++;
    } else {
        i = s_packed_old++ % MAX_PACKED;
        ID3D11ShaderResourceView_Release(s_packed[i].srv);
    }
    s_packed[i].id = id;
    s_packed[i].srv = srv;
    s_packed[i].rshift = shift;
    *rshift = shift;
    return srv;
}

/* RECOMP_TEX_DUMP_DIR / RECOMP_TEX_PACK, for a 2D or volume texture whose
 * bytes are new to the cache: written out once (a volume's slices one under
 * the other), and the pack's image handed out if it has one that is ready; one
 * on its way is left in *wait. Costs nothing unless one of them is set. */
static ID3D11ShaderResourceView *pack_texture(const Nv2aGpuTexture *t, const uint8_t *mem, int *rshift,
                                              uint32_t *wait)
{
    static uint32_t *px;
    static size_t px_n;
    char name[48];
    uint32_t id;
    int dump = tex_pack_dump_on(), load = tex_pack_load_on();

    uint32_t depth = t->depth > 1 ? t->depth : 1, n;
    int pal;

    if ((!dump && !load) || t->cube)
        return NULL;
    /* Level 0 only: t->bytes runs to the cube-face alignment, past the
     * texture into whatever the title put next, and the smaller levels may
     * still be on their way while level 0 is drawn. */
    n = nv2a_gpu_texture_level0_bytes(t);
    if (!n || n > t->bytes)
        n = t->bytes;
    /* The palette only for the format that reads one (0x0B, 8-bit index):
     * the register keeps the last palette the title set, so for any other
     * format it would tie the name to whatever was drawn before. */
    pal = t->color == 0x0B && t->palette;
    tex_pack_name(name, sizeof name, t->width, t->height, t->color,
                  tex_pack_hash(mem + t->offset, n, pal ? mem + t->palette : NULL,
                                pal ? 256u * 4u : 0u));
    if (dump && !tex_pack_dumped(name)) {
        size_t need = (size_t)t->width * t->height * depth;
        tex_pack_dump_bytes(name, mem + t->offset, n);
        if (need > px_n) {
            uint32_t *p = (uint32_t *)realloc(px, need * 4);
            if (p) { px = p; px_n = need; }
        }
        if (need <= px_n && nv2a_gpu_decode_texture(t, px))
            tex_pack_dump(name, px, t->width, t->height * depth, t->color, t->offset, s_frame);
    }
    id = load ? tex_pack_find(name) : 0;
    return id ? packed_view(id, t->width, depth, rshift, wait) : NULL;
}

/* An entry whose bytes are what they were, used for the first time in this
 * frame. One that still has the title's own texture takes the pack's image here
 * once it has come: nothing else would look at a texture that never changes.
 * Between frames only, so no draw holds the view that is released. */
static TexEntry *tex_entry_same(TexEntry *e)
{
    if (e->pack_wait && tex_pack_state(e->pack_wait) != TEX_PACK_WAITING) {
        int rshift = 0;
        ID3D11ShaderResourceView *rs = packed_view(e->pack_wait, e->width, e->depth, &rshift,
                                                   &e->pack_wait);
        if (rs) {
            ID3D11ShaderResourceView_AddRef(rs);
            ID3D11ShaderResourceView_Release(e->srv);
            if (e->tex) ID3D11Resource_Release(e->tex);
            e->tex = NULL;
            e->srv = rs;
            e->packed = 1;
            e->rshift = rshift;
        }
    }
    e->checked = e->last_used = s_frame; e->draw = s_draws;
    return e;
}

static TexEntry *texture_entry(const Nv2aGpuTexture *t)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    TexEntry *e = NULL;
    uint32_t h, lv, levels = mip_levels(t), watched, pack_wait = 0;
    uint64_t sig = 0, psig = 0;
    DXGI_FORMAT bc = bc_format(t);
    int i;

    if (!t->valid || !t->width || !t->height || t->width > 4096 || t->height > 4096)
        return NULL;
    if (s_tex_index_stale)
        tex_index_rebuild();
    for (i = s_tex_head[tex_bucket(t->offset)]; i >= 0; i = s_tex_next[i]) {
        TexEntry *c = &s_tex[i];
        if (c->srv && c->offset == t->offset && c->color == t->color
            && c->width == t->width && c->height == t->height
            && c->pitch == t->pitch && c->palette == t->palette
            && c->depth == (t->depth ? t->depth : 1) && c->levels == mip_levels(t)) {
            e = c;
            break;
        }
    }
    if (e && e->checked == s_frame) {
        e->last_used = s_frame; e->draw = s_draws;
        return e;
    }
    /* Pages not written since the upload: the texture is what it was. */
    if (e && e->watched && !guest_dirty_changed(mem + t->offset, t->bytes, e->sig)
        && (!t->palette || !guest_dirty_changed(mem + t->palette, 256 * 4, e->psig))) {
        if (!verify_dirty() || texture_hash(t) == e->hash) {
            s_st.tex_clean++;
            return tex_entry_same(e);
        }
        s_st.dirty_missed++;
    }
    if (!e && texture_known_bad(t, mem))
        return NULL;
    /* Watch before reading, so a write while we read shows up next time. */
    {
        double q0 = qpc_ms(), q1;
        watched = guest_dirty_watch(mem + t->offset, t->bytes, &sig)
                  && (!t->palette || guest_dirty_watch(mem + t->palette, 256 * 4, &psig));
        q1 = qpc_ms();
        s_st.t_watch += q1 - q0;
        h = texture_hash(t);
        s_st.t_hash += qpc_ms() - q1;
    }
    if (!watched) s_st.tex_untracked++;
    else if (e) s_st.tex_written++;
    if (e && e->hash == h) {
        e->watched = watched; e->sig = sig; e->psig = psig;
        return tex_entry_same(e);
    }
    /* New bytes: dumped once, and a pack's image in place of the texture, now
     * if it is ready, else in a later frame (tex_entry_same). */
    {
        int rshift = 0;
        ID3D11ShaderResourceView *rs = pack_texture(t, mem, &rshift, &pack_wait);
        if (rs) {
            if (e)
                tex_slot_free(e);
            else
                e = tex_slot_take();
            if (!e)
                return NULL;
            ID3D11ShaderResourceView_AddRef(rs);
            e->srv = rs;
            e->packed = 1;
            e->rshift = rshift;
            e->offset = t->offset; e->color = t->color; e->width = t->width;
            e->height = t->height; e->pitch = t->pitch; e->palette = t->palette;
            e->depth = t->depth > 1 ? t->depth : 1;
            e->levels = levels;
            e->hash = h;
            e->watched = watched; e->sig = sig; e->psig = psig;
            e->checked = e->last_used = s_frame; e->draw = s_draws;
            return e;
        }
        if (e && e->packed) {           /* the bytes moved on from the pack's */
            tex_slot_free(e);
            e = NULL;
        }
    }
    if (bc == DXGI_FORMAT_UNKNOWN) {
        size_t n = (size_t)t->width * t->height * (t->depth ? t->depth : 1);
        if (n > s_texels_n) {
            uint32_t *p = (uint32_t *)realloc(s_texels, n * 4);
            if (!p)
                return NULL;
            s_texels = p;
            s_texels_n = n;
        }
        double q0 = qpc_ms();
        int ok = nv2a_gpu_decode_texture(t, s_texels);
        s_st.t_decode += qpc_ms() - q0;
        if (!ok) {
            s_st.tex_failed++;
            if (!pack_wait)               /* else asked again: the pack's image is to come */
                texture_mark_bad(t, sig, watched);
            return NULL;                  /* a format the sampler lacks */
        }
    }
    if (!e) {
        D3D11_TEXTURE2D_DESC td;
        D3D11_TEXTURE3D_DESC vd;
        HRESULT hr;
        double q0 = qpc_ms();
        e = tex_slot_take();
        if (!e)
            return NULL;
        if (t->depth > 1) {
            ID3D11Texture3D *v = NULL;
            ZeroMemory(&vd, sizeof vd);
            vd.Width = t->width; vd.Height = t->height; vd.Depth = t->depth;
            vd.MipLevels = levels;
            vd.Format = bc != DXGI_FORMAT_UNKNOWN ? bc : DXGI_FORMAT_B8G8R8A8_UNORM;
            vd.Usage = D3D11_USAGE_DEFAULT; vd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            hr = ID3D11Device_CreateTexture3D(s_dev, &vd, NULL, &v);
            e->tex = (ID3D11Resource *)v;
        } else {
            ID3D11Texture2D *f = NULL;
            ZeroMemory(&td, sizeof td);
            td.Width = t->width; td.Height = t->height; td.MipLevels = levels;
            td.ArraySize = 1;
            /* 0xAARRGGBB in memory order, or the DXT blocks as stored. */
            td.Format = bc != DXGI_FORMAT_UNKNOWN ? bc : DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            hr = ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &f);
            e->tex = (ID3D11Resource *)f;
        }
        if (FAILED(hr))
            return NULL;
        if (FAILED(ID3D11Device_CreateShaderResourceView(s_dev, e->tex, NULL, &e->srv))) {
            ID3D11Resource_Release(e->tex);
            e->tex = NULL;
            return NULL;
        }
        e->offset = t->offset; e->color = t->color; e->width = t->width;
        e->height = t->height; e->pitch = t->pitch; e->palette = t->palette;
        e->depth = t->depth > 1 ? t->depth : 1;
        e->levels = levels;
        s_tex_index_stale = 1;
        s_st.t_create += qpc_ms() - q0;
    }
    if (bc != DXGI_FORMAT_UNKNOWN) {
        double q0 = qpc_ms();
        if (t->depth > 1)
            bc_upload_volume(e->tex, t, levels);
        else
            bc_upload(e->tex, t, levels);
        s_st.t_upload += qpc_ms() - q0;
        s_st.tex_bc++; s_st.tex_bytes += t->bytes;
        e->hash = h;
        e->pack_wait = pack_wait;
        e->watched = watched; e->sig = sig; e->psig = psig;
        e->checked = e->last_used = s_frame; e->draw = s_draws;
        return e;
    }
    {
        double q0 = qpc_ms(), qd = 0.0;
        ID3D11DeviceContext_UpdateSubresource(s_ctx, e->tex, 0, NULL, s_texels, t->width * 4,
                                              t->width * t->height * 4);
        s_st.tex_decoded++; s_st.tex_bytes += t->bytes;
        /* The title's own smaller levels, as stored after level 0. */
        for (lv = 1; lv < levels; lv++) {
            uint32_t w = t->width >> lv ? t->width >> lv : 1;
            uint32_t lh = t->height >> lv ? t->height >> lv : 1;
            double d0 = qpc_ms();
            int ok = nv2a_gpu_decode_texture_level(t, lv, s_texels);
            qd += qpc_ms() - d0;
            if (!ok)
                break;
            ID3D11DeviceContext_UpdateSubresource(s_ctx, e->tex, lv, NULL, s_texels, w * 4,
                                                  w * lh * 4);
        }
        s_st.t_decode += qd;
        s_st.t_upload += qpc_ms() - q0 - qd;
    }
    e->hash = h;
    e->pack_wait = pack_wait;
    e->watched = watched; e->sig = sig; e->psig = psig;
    e->checked = e->last_used = s_frame; e->draw = s_draws;
    return e;
}

/* The texture's view; s_tex_rshift says how far a pack image's levels sit
 * from the title's (0 for the title's own texture). */
static int s_tex_rshift;
static ID3D11ShaderResourceView *texture_get(const Nv2aGpuTexture *t)
{
    TexEntry *e = texture_entry(t);

    s_tex_rshift = e ? e->rshift : 0;
    return e ? e->srv : NULL;
}

/* A stage's image can be a colour target: 32-bit colour, two-dimensional. */
static int target_format(const Nv2aGpuTexture *t)
{
    return (t->color == 0x06 || t->color == 0x07 || t->color == 0x12 || t->color == 0x1E)
        && !t->cube && t->width && t->height;
}

/* A draw that samples the surface it draws into. The NV2A reads what the draws
 * before it left there (speed blur: small fans that lay the picture, moved a few
 * pixels, over itself). D3D11 cannot sample a bound target, and guest memory
 * holds nothing of it, so the draw samples a copy, taken before every such draw:
 * the next one may read what this one drew. A title sends dozens in a row, each
 * for a few pixels, and the target may be several times the guest's size, so only
 * the part the draw can reach is copied. */
static uint32_t s_self;                 /* stages of the current draw that do so */

/* A stage that is off, or reads no texel, may keep the target's address from an
 * earlier pass: that costs no copy. */
static uint32_t self_stages(const Nv2aGpuDraw *d, const Target *c)
{
    uint32_t st, mask = 0;

    for (st = 0; st < NV2A_GPU_STAGES; st++) {
        const Nv2aGpuTexture *t = &d->tex[st];
        uint32_t mode;

        if (t->offset != c->va || !t->valid || t->depth > 1 || !target_format(t))
            continue;
        mode = d->combiner && d->combiner_active ? (d->combiner->stage_program >> (st * 5)) & 0x1F
             : !st && d->textured;
        if (mode && mode != 4 && mode != 5)     /* PASSTHRU, CLIPPLANE */
            mask |= 1u << st;
    }
    return mask;
}

/* The part of target c the stages in `mask` can sample, in its pixels, from the
 * coordinates the vertices come out with. 0: not known cheaply, or all of it. */
#define SELF_BOX_VERTS 32u
static int self_box(const Nv2aGpuDraw *d, const Target *c, uint32_t mask, D3D11_BOX *b)
{
    float lo[2] = { 1e9f, 1e9f }, hi[2] = { -1e9f, -1e9f };
    float plo[2] = { 1e9f, 1e9f }, phi[2] = { -1e9f, -1e9f }, grow, texels, pixels;
    uint32_t v, a, st, k, size[2], px[2], from[2], to[2];
    int behind = 0;

    if (d->xf.mode != NV2A_GPU_XF_PROGRAM || d->xf.program_writes_constants || !d->xf.program
        || !d->xf.constants || !d->vertex_count || d->vertex_count > SELF_BOX_VERTS)
        return 0;
    for (st = 0; st < NV2A_GPU_STAGES; st++)
        if ((mask >> st & 1) && d->combiner_active
            && ((d->combiner->stage_program >> (st * 5)) & 0x1F) != 1)
            return 0;                   /* not PROJECT2D: coordinates of another kind */
    for (v = 0; v < d->vertex_count; v++) {
        float in[NV2A_VSH_INPUTS][4];
        Nv2aVshOutput out;

        for (a = 0; a < NV2A_VSH_INPUTS; a++) {
            const Nv2aGpuAttr *at = &d->attr[a];
            if (at->data)
                nv2a_gpu_attr_decode(at->type, at->size, at->data + (size_t)v * at->stride, in[a]);
            else
                memcpy(in[a], at->current, 16);
        }
        if (!nv2a_vsh_run_state(d->xf.program, d->xf.program_start, d->xf.constants,
                                (const float (*)[4])in, &out))
            return 0;
        /* Between vertices that are all in front of the eye (or all behind it)
         * the coordinates stay between the vertices'. 0 is in front: a program
         * that never divided by w. */
        if (out.pos[3] != out.pos[3] || (v && behind != (signbit(out.pos[3]) != 0)))
            return 0;
        behind = signbit(out.pos[3]) != 0;
        for (k = 0; k < 2; k++) {
            if (out.pos[k] < plo[k]) plo[k] = out.pos[k];
            if (out.pos[k] > phi[k]) phi[k] = out.pos[k];
        }
        for (st = 0; st < NV2A_GPU_STAGES; st++) {
            const Nv2aGpuTexture *t = &d->tex[st];
            if (!(mask >> st & 1))
                continue;
            if (!(out.tex[st][3] > 0.0f))
                return 0;
            for (k = 0; k < 2; k++) {
                float x = out.tex[st][k] / out.tex[st][3];
                if (t->normalized)
                    x *= (float)(k ? t->height : t->width);
                if (!(x > -1e6f && x < 1e6f))
                    return 0;
                if (x < lo[k]) lo[k] = x;
                if (x > hi[k]) hi[k] = x;
            }
        }
    }
    /* What the filter reads around a coordinate: more where the picture is made
     * smaller. */
    texels = hi[0] - lo[0] > hi[1] - lo[1] ? hi[0] - lo[0] : hi[1] - lo[1];
    pixels = phi[0] - plo[0] < phi[1] - plo[1] ? phi[0] - plo[0] : phi[1] - plo[1];
    if (!(pixels > 0.0f))
        return 0;
    grow = 2.0f + 2.0f * texels / pixels;
    size[0] = c->w; size[1] = c->h;
    px[0] = c->pw; px[1] = c->ph;
    for (k = 0; k < 2; k++) {
        float scale = (float)px[k] / (float)size[k];
        lo[k] -= grow;
        hi[k] += grow;
        for (st = 0; st < NV2A_GPU_STAGES; st++) {
            uint32_t addr = k ? d->tex[st].addr_v : d->tex[st].addr_u;
            if ((mask >> st & 1) && addr != 3 && addr != 4 && (lo[k] < 0.0f || hi[k] > (float)size[k]))
                return 0;               /* wraps, or is mirrored, to the other side */
        }
        /* Past an edge the edge's own pixels are read. */
        lo[k] = lo[k] < 0.0f ? 0.0f : lo[k] * scale;
        hi[k] = hi[k] < 0.0f ? 0.0f : hi[k] * scale;
        from[k] = lo[k] < (float)(px[k] - 1) ? (uint32_t)lo[k] : px[k] - 1;
        to[k] = hi[k] < (float)(px[k] - 1) ? (uint32_t)hi[k] + 1 : px[k];
        if (to[k] <= from[k])
            to[k] = from[k] + 1;
    }
    b->left = from[0]; b->top = from[1]; b->front = 0;
    b->right = to[0]; b->bottom = to[1]; b->back = 1;
    return 1;
}

/* What the stages in `mask` can read of target c, into its copy. 0: no copy. */
static int self_copy(const Nv2aGpuDraw *d, Target *c, uint32_t mask)
{
    D3D11_BOX b;

    if (!c->self_srv) {
        D3D11_TEXTURE2D_DESC td;

        ID3D11Texture2D_GetDesc(c->tex, &td);
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (!c->self_tex && FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &c->self_tex)))
            return 0;
        if (FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)c->self_tex,
                                                         NULL, &c->self_srv)))
            return 0;
    }
    if (!self_box(d, c, mask, &b)) {
        b.left = 0; b.top = 0; b.front = 0;
        b.right = c->pw; b.bottom = c->ph; b.back = 1;
    }
    ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)c->self_tex, 0,
        b.left, b.top, 0, (ID3D11Resource *)c->tex, 0, &b);
    s_self_draws++;
    s_self_px += (double)(b.right - b.left) * (double)(b.bottom - b.top);
    return 1;
}

/* Render to texture: a stage whose image is a surface this back end drew
 * into samples that target, which holds the pixels; guest memory does not
 * (nothing is written back until a consumer needs it). 32-bit colour
 * formats only, the ones a colour target is created in; of the target the draw
 * itself renders into, the copy self_copy made. Sets the coordinate scale for the target's
 * size, which may exceed the texture's (a target grows with the clip), and
 * tscale[2] when the stage's format has no alpha: the target keeps the alpha
 * the title drew, but the stage must read 1 (texture_get's decoder sets it). */
static ID3D11ShaderResourceView *target_texture(const Nv2aGpuTexture *t,
                                                const Target *bound, float tscale[3])
{
    static int off = -1;
    int i;

    if (!target_format(t))
        return NULL;
    if (off < 0)
        off = getenv("RECOMP_NV2A_D3D11_NO_RTT") != NULL;
    if (off)
        return NULL;
    for (i = 0; i < MAX_TARGETS; i++) {
        Target *r = &s_color[i];
        if (!r->tex || r->va != t->offset || (r == bound && !s_self))
            continue;
        if (r != bound && !r->srv && FAILED(ID3D11Device_CreateShaderResourceView(
                s_dev, (ID3D11Resource *)r->tex, NULL, &r->srv)))
            return NULL;
        tscale[0] = (t->normalized ? (float)t->width : 1.0f) / (float)r->w;
        tscale[1] = (t->normalized ? (float)t->height : 1.0f) / (float)r->h;
        tscale[2] = nv2a_gpu_texture_alpha_is_one(t->color) ? 1.0f : 0.0f;
        r->last_used = s_frame;
        r->unread = 0;
        s_rt_samples++;
        s_tt_last = r;
        return r == bound ? r->self_srv : r->srv;
    }
    return NULL;
}

/* Stage `st` of the current draw read the target target_texture just handed
 * out: on a screen-sized target, the draw becomes the frame's last pass of
 * that kind (s_post_src). */
static void post_note(uint32_t st)
{
    if (s_past_on <= 0 || !s_draw_fb || st >= POST_IN || s_self)
        return;
    if (s_post_draw != s_draws) {
        memset(s_post_src, 0, sizeof s_post_src);
        s_post_draw = s_draws;
    }
    s_post_src[st] = s_tt_last;
}

/* Shadow maps: a stage in a depth texture format (NV097 colour formats
 * 0x2A-0x31, the DEPTH_X8_Y24 / DEPTH_Y16 family) whose image is a depth
 * buffer this back end drew samples that buffer; ps_rc compares the stage's
 * r/q against it (SET_SHADOW_COMPARE_FUNC). Returns NULL for anything else. */
static int is_depth_format(uint32_t color)
{
    return color >= 0x2A && color <= 0x31;
}

/* Shadow-map lookups, found and not (the capture's seq_frames.txt). */
static uint32_t s_shadow_found, s_shadow_missed;

static ID3D11ShaderResourceView *shadow_texture(const Nv2aGpuTexture *t, float ts[2])
{
    int i;

    if (!is_depth_format(t->color) || !t->width || !t->height)
        return NULL;
    for (i = 0; i < MAX_TARGETS; i++) {
        Target *r = &s_depth[i];
        if (!r->tex || r->va != t->offset)
            continue;
        if (!r->srv) {
            D3D11_SHADER_RESOURCE_VIEW_DESC vd;
            ZeroMemory(&vd, sizeof vd);
            vd.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
            vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            vd.Texture2D.MipLevels = 1;
            if (FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)r->tex,
                                                             &vd, &r->srv)))
                return NULL;
        }
        ts[0] = (t->normalized ? (float)t->width : 1.0f) / (float)r->w;
        ts[1] = (t->normalized ? (float)t->height : 1.0f) / (float)r->h;
        r->last_used = s_frame;
        s_shadow_found++;
        return r->srv;
    }
    s_shadow_missed++;
    return NULL;
}

/* Cube textures: a TextureCube per guest cube, level 0. A face the title
 * rendered on the GPU this frame (its reflection pass draws into the faces)
 * is copied from that target; the others are decoded from guest memory when
 * the bytes change. */
#define MAX_CUBES 32

typedef struct {
    uint32_t offset, color, width, pitch, palette, hash, checked, last_used;
    uint32_t watched;               /* as TexEntry: sig is the pages' write signature */
    uint64_t sig;
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
    ID3D11RenderTargetView *rtv[6]; /* a face to draw into, made when needed */
    uint32_t pin;                   /* the draw that reads it: s_cube_pin */
} CubeEntry;

static CubeEntry s_cube[MAX_CUBES];
static uint32_t s_cube_pin;         /* the draw cubes_ready() works for */
#define CUBE_UNREAD 0x9E3779B9u     /* CubeEntry.hash, never a real one: decode */

static void cube_release(CubeEntry *e)
{
    int f;

    for (f = 0; f < 6; f++)
        if (e->rtv[f]) ID3D11RenderTargetView_Release(e->rtv[f]);
    if (e->srv) ID3D11ShaderResourceView_Release(e->srv);
    if (e->tex) ID3D11Texture2D_Release(e->tex);
    memset(e, 0, sizeof *e);
}

/* The texture of cube `e` and its view: faces of n x n pixels, to be drawn into
 * (blit) with `drawn`. */
static int cube_make(CubeEntry *e, uint32_t n, int drawn)
{
    D3D11_TEXTURE2D_DESC td;
    D3D11_SHADER_RESOURCE_VIEW_DESC vd;

    ZeroMemory(&td, sizeof td);
    td.Width = td.Height = n; td.MipLevels = 1; td.ArraySize = 6;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (drawn ? D3D11_BIND_RENDER_TARGET : 0);
    td.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
    ZeroMemory(&vd, sizeof vd);
    vd.Format = td.Format;
    vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
    vd.TextureCube.MipLevels = 1;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &e->tex)))
        return 0;
    if (FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)e->tex, &vd, &e->srv))) {
        ID3D11Texture2D_Release(e->tex);
        e->tex = NULL;
        return 0;
    }
    return 1;
}

/* Face `f` as a render target; NULL when it cannot be one (a cube of the
 * guest's size has no such use: cube_get). */
static ID3D11RenderTargetView *cube_face_rtv(CubeEntry *e, uint32_t f)
{
    if (!e->rtv[f]) {
        D3D11_RENDER_TARGET_VIEW_DESC rd;
        ZeroMemory(&rd, sizeof rd);
        rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        rd.Texture2DArray.FirstArraySlice = f;
        rd.Texture2DArray.ArraySize = 1;
        if (FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)e->tex,
                                                       &rd, &e->rtv[f])))
            e->rtv[f] = NULL;
    }
    return e->rtv[f];
}

/* May draw (blit): only cubes_ready() calls it. */
static ID3D11ShaderResourceView *cube_get(const Nv2aGpuTexture *t)
{
    CubeEntry *e = NULL;
    uint32_t stride, f, h;
    const uint32_t n = px_len(t->width);
    int i, j, filled = 1;

    if (!t->valid || !t->cube || !t->width || t->width != t->height || t->width > 2048)
        return NULL;
    for (i = 0; i < MAX_CUBES; i++)
        if (s_cube[i].srv && s_cube[i].offset == t->offset && s_cube[i].color == t->color
            && s_cube[i].width == t->width && s_cube[i].palette == t->palette) {
            e = &s_cube[i];
            break;
        }
    if (e && e->checked == s_frame) {
        e->last_used = s_frame;
        e->pin = s_cube_pin;
        return e->srv;
    }
    if (!e) {
        /* The one unused for longest, but none of the draw's other stages. */
        for (i = 0; i < MAX_CUBES; i++) {
            if (!s_cube[i].srv) { e = &s_cube[i]; break; }
            if (s_cube[i].pin != s_cube_pin && (!e || s_cube[i].last_used < e->last_used))
                e = &s_cube[i];
        }
        cube_release(e);
        /* Faces the title renders come from targets at the internal
         * resolution: the cube is that size too, on the finer axis. */
        if (!cube_make(e, n, s_scale != 1.0f))
            return NULL;
        e->offset = t->offset; e->color = t->color; e->width = t->width;
        e->pitch = t->pitch; e->palette = t->palette;
        e->hash = CUBE_UNREAD;
    }
    e->pin = s_cube_pin;
    stride = nv2a_gpu_texture_face_stride(t);
    {
        const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
        if (e->watched && !t->palette && !verify_dirty()
            && !guest_dirty_changed(mem + t->offset, t->bytes, e->sig)) {
            h = e->hash;                            /* unwritten: no need to look */
        } else {
            uint64_t before = s_st.hashed;
            e->watched = !t->palette && guest_dirty_watch(mem + t->offset, t->bytes, &e->sig);
            h = texture_hash(t);
            s_st.hashed_cube += s_st.hashed - before;
            s_st.cube_rehash++;
        }
    }
    {
        size_t need = (size_t)t->width * t->height;
        if (need > s_texels_n) {
            uint32_t *p = (uint32_t *)realloc(s_texels, need * 4);
            if (!p)
                return NULL;
            s_texels = p;
            s_texels_n = need;
        }
    }
    for (f = 0; f < 6; f++) {
        uint32_t va = t->offset + f * stride;
        const Target *g = NULL;
        for (j = 0; j < MAX_TARGETS; j++)
            if (s_color[j].tex && s_color[j].va == va && s_color[j].w == t->width
                && s_color[j].h == t->height && s_color[j].last_used + 1 >= s_frame) {
                g = &s_color[j];
                break;
            }
        if (g) {
            ((Target *)g)->unread = 0;       /* STATS: the face is read here */
            /* A target's axes have a scale each (scale_init), a cube's faces
             * are square: at 16:9 a copy left their last quarter unwritten. */
            if (g->pw != n || g->ph != n) {
                if (!g->srv && FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
                                          (ID3D11Resource *)g->tex, NULL, &((Target *)g)->srv)))
                    ((Target *)g)->srv = NULL;
                filled &= blit(g->srv, cube_face_rtv(e, f), 0.0f, 0.0f, (float)n, (float)n);
                continue;
            }
            ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)e->tex, f, 0, 0, 0,
                                                      (ID3D11Resource *)g->tex, 0, NULL);
        } else if (h != e->hash) {
            double q0 = qpc_ms();
            int ok = nv2a_gpu_decode_texture_face(t, f, s_texels);
            s_st.t_decode += qpc_ms() - q0;
            if (ok)
                filled &= upload_scaled(s_texels, t->width * 4, t->width, t->width,
                                        (ID3D11Resource *)e->tex, f,
                                        n != t->width ? cube_face_rtv(e, f) : NULL, n, n);
        }
    }
    e->last_used = s_frame;
    if (!filled) {                  /* a face is missing: all of it again for the next draw */
        e->hash = CUBE_UNREAD;
        e->watched = 0;
        return NULL;
    }
    e->hash = h;
    e->checked = s_frame;
    return e->srv;
}

static D3D11_TEXTURE_ADDRESS_MODE address(uint32_t a, uint32_t border)
{
    switch (a) {
    case 1:  return D3D11_TEXTURE_ADDRESS_WRAP;
    case 2:  return D3D11_TEXTURE_ADDRESS_MIRROR;
    case 4:  return border ? D3D11_TEXTURE_ADDRESS_BORDER : D3D11_TEXTURE_ADDRESS_CLAMP;
    default: return D3D11_TEXTURE_ADDRESS_CLAMP;   /* 3, 5: clamp to edge */
    }
}

/* The level-of-detail bias a title sets in SET_TEXTURE_FILTER (bits 0-12,
 * signed, 8 fraction bits) and the range of levels in SET_TEXTURE_CONTROL0
 * (max bits 6-17, min bits 18-29, 8 fraction bits). A title may ask for
 * sharper levels (-2 on a whole course, say); without the bias its scenery
 * turns to the blurred levels at a quarter of the distance it meant.
 * RECOMP_NV2A_D3D11_TITLE_LOD=1 applies all three. The bias counts from the
 * level D3D11 picks for its own pixels: at the guest's resolution that is the
 * console's, above it a sharper one, and the title's bias comes on top. Off by
 * default, since a sharper picture also shimmers more in the distance. */
static int title_lod(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_NV2A_D3D11_TITLE_LOD");
        on = v && atoi(v) > 0;
    }
    return on;
}

/* rshift: how many levels the bound image has above the title's level 0
 * (s_tex_rshift). lod_bias: added to the mip level the sampler picks (D3D11
 * MipLODBias), over the title's own; max_lod: the coarsest level of the image
 * it may pick. */
static ID3D11SamplerState *sampler_lod_max(const Nv2aGpuTexture *t, int rshift, float lod_bias,
                                           float max_lod)
{
    D3D11_SAMPLER_DESC sd;
    uint32_t mag = (t->filter >> 24) & 0xF, min = (t->filter >> 16) & 0xFF;
    int lmag = mag == 2 || mag == 4, lmin = min == 2 || min == 4 || min == 6;
    int mip = min >= 3 && min <= 6, lmip = min == 5 || min == 6;
    /* A pack image of a texture the title draws from level 0 alone: down to the
     * level of the title's own size, or what the image has finer than that
     * breaks into dots wherever it is drawn smaller. Never coarser than the
     * title's texture. */
    int above = !mip && lmin && rshift > 0;

    ZeroMemory(&sd, sizeof sd);
    /* MIN 1/2 sample level 0 only, 3/4 the nearest level, 5/6 blend two;
     * odd is a nearest texel, even a tent. D3D11's filter bits: MIN linear
     * 0x10, MAG linear 0x4, MIP linear 0x1. */
    sd.Filter = (D3D11_FILTER)((lmin ? 0x10 : 0) | (lmag ? 0x4 : 0) | (lmip || above ? 0x1 : 0));
    sd.AddressU = address(t->addr_u, t->border_color);
    sd.AddressV = address(t->addr_v, t->border_color);
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.BorderColor[0] = (float)((t->border >> 16) & 0xFF) / 255.0f;
    sd.BorderColor[1] = (float)((t->border >> 8) & 0xFF) / 255.0f;
    sd.BorderColor[2] = (float)(t->border & 0xFF) / 255.0f;
    sd.BorderColor[3] = (float)(t->border >> 24) / 255.0f;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    if (mip && title_lod()) {
        float least = (float)((t->control0 >> 18) & 0xFFF) / 256.0f;
        float most = (float)((t->control0 >> 6) & 0xFFF) / 256.0f;
        lod_bias += (float)((int32_t)(t->filter << 19) >> 19) / 256.0f;
        /* The title's largest, 4095/256, is past what D3D11 takes: it would
         * make no sampler. */
        lod_bias = fminf(fmaxf(lod_bias, D3D11_MIP_LOD_BIAS_MIN), D3D11_MIP_LOD_BIAS_MAX);
        /* The range counts the title's levels. One that starts at level 0, or
         * reaches the last, leaves the image's extra levels free there. */
        if (most < (float)(mip_levels(t) - 1) && most + (float)rshift < max_lod)
            max_lod = most + (float)rshift;
        if (least > 0.0f)
            least += (float)rshift;
        sd.MinLOD = least < max_lod ? least : max_lod;
    }
    sd.MaxLOD = mip ? max_lod : above ? fminf((float)rshift, max_lod) : 0.0f;
    sd.MipLODBias = mip ? lod_bias : 0.0f;
    if (s_aniso && lmin && (mip || above)) {
        sd.Filter = D3D11_FILTER_ANISOTROPIC;
        sd.MaxAnisotropy = s_aniso;
    }
    return get_samp(&sd);
}

static ID3D11SamplerState *sampler_for(const Nv2aGpuTexture *t, int rshift)
{
    return sampler_lod_max(t, rshift, 0.0f, D3D11_FLOAT32_MAX);
}

/* Alpha-test coverage across mip levels. A cut-out texture's smaller levels,
 * as a title stores them (box-filtered alpha), keep a different share of
 * texels above the alpha reference than its full-size level: in one measured
 * title a sprite's coverage went 0.45 at level 5, 0.31 at 6, 0.50 at 7 and
 * 0.00 at 8, and a fence's 0.85-0.89 at levels 0-6 and 1.00 (solid) at 7. As
 * a model draws nearer the sampler walks down those levels: the cut-out shows
 * as a block, vanishes, then shows again, and what is seen through a fence
 * changes look with it. The console walks the same levels, at 480 lines
 * further away, where little of it shows. For an alpha-tested draw the level
 * is therefore held at the coarsest one whose coverage stays within half of
 * the smaller of level 0's passing and cut-away shares (at least 0.02): found
 * once per texture, compare function and reference from the stored levels
 * (2D; BC alpha read in place, other formats through the level decoder),
 * kept by address and the first bytes of the data.
 * RECOMP_NV2A_D3D11_ATEST_COVERAGE=0 leaves the levels free, =log prints each
 * decision. The table holds RECOMP_NV2A_D3D11_ATEST_SLOTS entries (a power of
 * two, default 32768): a scene with thousands of alpha-tested textures (a
 * city track) overran the 4096 it had, and every replaced entry measured its
 * texture again on the next draw. s_atc_measured counts the measurements. */
#define ATC_SLOTS_MAX 65536
typedef struct { uint32_t va, key, check0, check1; int8_t level; uint8_t used; } AtcEntry;
static AtcEntry s_atc[ATC_SLOTS_MAX];
static uint32_t s_atc_mask, s_atc_measured;
static int s_atc_on = -1;
static int s_atc_dbg;

static void bc_block_alpha(const uint8_t *b, uint32_t color, uint8_t a[16])
{
    int i;
    if (color == 0x0C) {                       /* DXT1: 1-bit alpha */
        uint32_t c0 = b[0] | (b[1] << 8), c1 = b[2] | (b[3] << 8);
        uint32_t idx = b[4] | (b[5] << 8) | (b[6] << 16) | ((uint32_t)b[7] << 24);
        for (i = 0; i < 16; i++)
            a[i] = (c0 <= c1 && ((idx >> (2 * i)) & 3) == 3) ? 0 : 255;
    } else if (color == 0x0E) {                /* DXT3: 4-bit alpha */
        for (i = 0; i < 16; i++)
            a[i] = (uint8_t)(((b[i / 2] >> ((i & 1) * 4)) & 15) * 17);
    } else {                                   /* DXT5: interpolated alpha */
        uint32_t a0 = b[0], a1 = b[1], pal[8], k;
        uint64_t bits = 0;
        for (k = 0; k < 6; k++)
            bits |= (uint64_t)b[2 + k] << (8 * k);
        pal[0] = a0; pal[1] = a1;
        if (a0 > a1) {
            for (k = 1; k < 7; k++) pal[k + 1] = ((7 - k) * a0 + k * a1) / 7;
        } else {
            for (k = 1; k < 5; k++) pal[k + 1] = ((5 - k) * a0 + k * a1) / 5;
            pal[6] = 0; pal[7] = 255;
        }
        for (i = 0; i < 16; i++)
            a[i] = (uint8_t)pal[(bits >> (3 * i)) & 7];
    }
}

/* -1: no limit; else the coarsest level an alpha-tested draw may use. */
static int atest_max_level(const Nv2aGpuTexture *t, uint32_t func, uint32_t ref)
{
    const uint8_t *base;
    uint32_t block, levels, key, h, lv, slot;
    int bc;
    static uint32_t *argb;                     /* a decoded level (other formats) */
    static size_t argb_n;
    float cov0 = -1.0f;
    int best = -1;
    AtcEntry *e;

    if (s_atc_on < 0) {
        const char *v = getenv("RECOMP_NV2A_D3D11_ATEST_COVERAGE");
        s_atc_on = !(v && v[0] == '0');
        v = getenv("RECOMP_NV2A_D3D11_ATEST_SLOTS");
        s_atc_mask = 32768;
        if (v && atoi(v) > 0) {
            uint32_t n = 1;
            while (n < (uint32_t)atoi(v) && n < ATC_SLOTS_MAX) n <<= 1;
            s_atc_mask = n;
        }
        s_atc_mask--;
    }
    {
        /* RECOMP_NV2A_D3D11_ATEST_COVERAGE=log: why textures were left free. */
        static int dbg = -1, shown;
        if (dbg < 0) {
            const char *v = getenv("RECOMP_NV2A_D3D11_ATEST_COVERAGE");
            dbg = v && !_stricmp(v, "log");
            s_atc_dbg = dbg;
        }
        if (dbg && shown < 80 && t->width >= 16 && t->height >= 16
            && (func != 0x204 && func != 0x206 || t->cube || t->depth > 1
                || mip_levels(t) < 2)) {
            static uint32_t seen[80];
            int k;
            for (k = 0; k < shown && seen[k] != t->offset; k++)
                ;
            if (k == shown) {
                seen[shown++] = t->offset;
                fprintf(stderr, "  [NV2A-D3D11] alpha-tested texture %08X %ux%u fmt %02X func %X"
                                " ref %u levels %u: left free\n", t->offset, t->width, t->height,
                        t->color, func, ref, mip_levels(t));
            }
        }
    }
    if (!s_atc_on || t->cube || t->depth > 1)
        return -1;
    levels = mip_levels(t);
    if (levels < 2)
        return -1;
    bc = bc_format(t) != DXGI_FORMAT_UNKNOWN;
    block = t->color == 0x0C ? 8u : 16u;
    base = (const uint8_t *)xbox_GetMemoryOffset() + t->offset;
    /* Only the passing comparisons a cut-out uses: greater and greater or
     * equal (the shader's 0x204, 0x206). */
    if (func != 0x204 && func != 0x206)
        return -1;
    key = (t->width << 20) ^ (t->height << 8) ^ (t->color << 2) ^ (ref << 12) ^ levels
          ^ (func << 24);
    h = (t->offset * 0x9E3779B1u) ^ key;
    for (slot = 0; slot < 8; slot++) {
        e = &s_atc[(h + slot) & s_atc_mask];
        if (!e->used || (e->va == t->offset && e->key == key))
            break;
    }
    if (slot == 8)
        e = &s_atc[h & s_atc_mask];          /* full: replace */
    {
        uint32_t c0, c1;
        memcpy(&c0, base, 4);
        memcpy(&c1, base + 4, 4);
        if (e->used && e->va == t->offset && e->key == key && e->check0 == c0 && e->check1 == c1)
            return e->level;
        e->va = t->offset; e->key = key; e->check0 = c0; e->check1 = c1; e->used = 1;
        s_atc_measured++;
    }
    for (lv = 0; lv < levels; lv++) {
        uint32_t w = t->width >> lv ? t->width >> lv : 1;
        uint32_t hh = t->height >> lv ? t->height >> lv : 1;
        uint32_t bw = (w + 3) / 4, bh = (hh + 3) / 4, bx, by, pass = 0, total = 0;
        float cov;
        if (!bc) {
            /* Any other format: the level as the upload decodes it. */
            size_t i, n = (size_t)w * hh;
            if (n > argb_n) {
                uint32_t *q = (uint32_t *)realloc(argb, n * sizeof *argb);
                if (!q)
                    break;
                argb = q;
                argb_n = n;
            }
            if (!nv2a_gpu_decode_texture_level(t, lv, argb))
                break;
            for (i = 0; i < n; i++) {
                uint32_t a = argb[i] >> 24;
                pass += func == 0x204 ? a > ref : a >= ref;
            }
            total = (uint32_t)n;
            bh = 0;                            /* no blocks to walk */
        }
        for (by = 0; by < bh; by++)
            for (bx = 0; bx < bw; bx++) {
                uint8_t a[16];
                int i;
                bc_block_alpha(base + (size_t)(by * bw + bx) * block, t->color, a);
                for (i = 0; i < 16; i++) {
                    if ((uint32_t)(i & 3) + bx * 4 >= w || (uint32_t)(i >> 2) + by * 4 >= hh)
                        continue;
                    total++;
                    pass += func == 0x204 ? a[i] > ref : a[i] >= ref;
                }
            }
        if (bc)
            base += (size_t)bw * bh * block;
        cov = total ? (float)pass / (float)total : 0.0f;
        if (s_atc_dbg)
            fprintf(stderr, "%s%.2f", lv ? " " : "  [NV2A-D3D11] coverage per level: ", cov);
        if (lv == 0) {
            cov0 = cov;
            if (cov0 <= 0.0f || cov0 >= 1.0f)
                break;                         /* nothing cut out: no limit */
            best = 0;
            continue;
        }
        {
            /* Half of the smaller of what passes and what is cut away: a
             * fence at 0.85 that turns solid (1.00) has lost all of its
             * holes, and what stood behind it changes look. */
            float side = cov0 < 1.0f - cov0 ? cov0 : 1.0f - cov0;
            float tol = side * 0.5f > 0.02f ? side * 0.5f : 0.02f;
            if (fabsf(cov - cov0) > tol)
                break;
        }
        best = (int)lv;
    }
    if (best == (int)levels - 1)
        best = -1;                             /* every level keeps it */
    e->level = (int8_t)best;
    if (s_atc_dbg)
        fprintf(stderr, " -- %08X %ux%u fmt %02X func %X ref %u: limit %d\n", t->offset,
                t->width, t->height, t->color, func, ref, best);
    {
        static int shown;
        if (best >= 0 && shown < 30) {
            shown++;
            fprintf(stderr, "  [NV2A-D3D11] alpha-tested texture %08X %ux%u fmt %02X func %X ref %u:"
                            " coverage %.2f at level 0, held to levels 0..%d of %u\n",
                    t->offset, t->width, t->height, t->color, func, ref, cov0, best, levels);
        }
    }
    return best;
}

/* ---- vertex programs ---------------------------------------------------- */

#define MAX_PROGRAMS 256

/* state: 0 compiled (vs, or NULL when it failed), 1 queued for the worker.
 * A program first seen in a race (sparks, a damage effect) used to compile
 * on the drawing thread: 100 ms each, a visible freeze. With a hardware
 * device it is compiled on vs_worker instead and its draws are dropped until
 * it is ready (a few frames), as combiner programs fall back meanwhile; the
 * shader cache (RECOMP_SHADER_CACHE) makes that a once-ever cost. WARP (the
 * regression tests) and RECOMP_NV2A_D3D11_VS_ASYNC=0 compile in place. */
static struct {
    uint32_t hash, length;
    ID3D11VertexShader *vs;
    volatile LONG state;
    char *src;
    size_t len;
} s_prog[MAX_PROGRAMS];
static int s_nprog;
static int s_vs_async;
static HANDLE s_vsw_thread, s_vsw_sem;
static volatile LONG s_vsw_stop, s_vsw_pending;
static CRITICAL_SECTION s_vsq_lock;
static int s_vsq[MAX_PROGRAMS], s_vsq_head, s_vsq_tail;
static volatile LONG s_vsw_done;           /* compiled by the worker */
static double s_vsw_ms;                    /* written by the worker only */
/* The program the last draw ran, by its words (program_get). */
static uint32_t s_plast_start, s_plast_len, s_plast_words[NV2A_GPU_PROGRAM_SLOTS][4];
static ID3D11VertexShader *s_plast_vs;
/* What s_cb_consts holds (be_draw). */
static float s_consts_last[192][4];
static int s_consts_have;
static uint32_t s_consts_gen, s_consts_gen_ok;  /* the generation s_consts_last holds */
static double s_consts_gen_bad;                 /* verify: generation equal, data not */

static DWORD WINAPI vs_worker(LPVOID unused)
{
    host_thread_name(GetCurrentThread(), L"d3d11-vs-compile");
    (void)unused;
    for (;;) {
        int idx = -1;
        WaitForSingleObject(s_vsw_sem, INFINITE);
        if (s_vsw_stop)
            return 0;
        EnterCriticalSection(&s_vsq_lock);
        if (s_vsq_head != s_vsq_tail)
            idx = s_vsq[s_vsq_head++ % MAX_PROGRAMS];
        LeaveCriticalSection(&s_vsq_lock);
        if (idx >= 0) {
            ID3D11VertexShader *vs = NULL;
            ID3DBlob *blob;
            LARGE_INTEGER t0, t1, f;
            double c0 = qpc_ms();
            QueryPerformanceCounter(&t0);
            blob = compile(s_prog[idx].src, s_prog[idx].len, "vs_program", "vs_4_0", NULL);
            if (blob) {
                double c1 = qpc_ms();
                if (FAILED(ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(blob),
                                                           ID3D10Blob_GetBufferSize(blob), NULL, &vs)))
                    vs = NULL;
                ID3D10Blob_Release(blob);
                shader_time_note("vertex program", c1 - c0, qpc_ms() - c1);
            }
            QueryPerformanceCounter(&t1);
            QueryPerformanceFrequency(&f);
            s_vsw_ms += (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;
            free(s_prog[idx].src);
            s_prog[idx].src = NULL;
            s_prog[idx].vs = vs;
            if (vs)
                InterlockedIncrement((volatile LONG *)&s_programs);
            InterlockedExchange(&s_prog[idx].state, 0);
            InterlockedIncrement(&s_vsw_done);
            InterlockedDecrement(&s_vsw_pending);
        }
    }
}

static void vs_worker_start(int warp)
{
    const char *e = getenv("RECOMP_NV2A_D3D11_VS_ASYNC");
    s_vs_async = !warp && !(e && *e == '0');
    if (!s_vs_async || s_vsw_thread)
        return;
    InitializeCriticalSection(&s_vsq_lock);
    s_vsw_stop = 0;
    s_vsq_head = s_vsq_tail = 0;
    if (!(s_vsw_sem = CreateSemaphoreA(NULL, 0, MAX_PROGRAMS + 1, NULL))
        || !(s_vsw_thread = CreateThread(NULL, 0, vs_worker, NULL, 0, NULL))) {
        if (s_vsw_sem) CloseHandle(s_vsw_sem);
        s_vsw_sem = NULL;
        DeleteCriticalSection(&s_vsq_lock);
        s_vs_async = 0;
    }
}

static void vs_worker_stop(void)
{
    int i;

    if (!s_vsw_thread)
        return;
    InterlockedExchange(&s_vsw_stop, 1);
    ReleaseSemaphore(s_vsw_sem, 1, NULL);
    WaitForSingleObject(s_vsw_thread, INFINITE);
    CloseHandle(s_vsw_thread); s_vsw_thread = NULL;
    CloseHandle(s_vsw_sem); s_vsw_sem = NULL;
    DeleteCriticalSection(&s_vsq_lock);
    for (i = 0; i < s_nprog; i++) {
        free(s_prog[i].src);
        s_prog[i].src = NULL;
        s_prog[i].state = 0;
    }
    s_vsw_pending = 0;
}

/* The vertex shader for the program at `start`, compiled on first sight. */
static ID3D11VertexShader *program_get(const Nv2aGpuTransform *xf)
{
    static const char tail[] =
        "VSOut vs_program(VSIn i) {\n"
        "    float4 v[16], p, d0, d1, fog, t0, t1, t2, t3; VSOut o;\n"
        "    nv_inputs(i, v);\n"
        "    nv2a_program(v, p, d0, d1, fog, t0, t1, t2, t3);\n"
        /* oPos.w == +0: x, y, z are already surface units (the executor's
         * transform_vertex draws it at w = 1); -0 stays and is clipped. */
        "    if (asuint(p.w) == 0u) p.w = 1.0;\n"
        "    o.pos = nv_clip(p.xyz * p.w, p.w); o.wv = p.w;\n"
        "    o.d0 = saturate(d0); o.d1 = saturate(d1); o.fog = fog;\n"
        "    o.t0 = t0; o.t1 = t1; o.t2 = t2; o.t3 = t3;\n"
        "    return o;\n"
        "}\n";
    static char *src;
    Nv2aVshHlslInfo info;
    ID3DBlob *blob;
    ID3D11VertexShader *vs = NULL;
    size_t cap = 256 * 1024, n, pre = sizeof s_prelude - 1;
    int i;

    /* Consecutive draws nearly always run the program of the one before:
     * compare its words instead of scanning and hashing them again. */
    if (s_plast_vs && xf->program_start == s_plast_start
        && s_plast_start + s_plast_len <= NV2A_GPU_PROGRAM_SLOTS
        && !memcmp(s_plast_words, xf->program[s_plast_start], s_plast_len * 16u))
        return s_plast_vs;
    nv2a_vsh_hlsl_info(xf->program, NV2A_GPU_PROGRAM_SLOTS, xf->program_start, &info);
    if (!info.length)
        return NULL;                            /* no FINAL: nothing to run */
    for (i = 0; i < s_nprog; i++)
        if (s_prog[i].hash == info.hash && s_prog[i].length == info.length && s_prog[i].vs
            && InterlockedCompareExchange(&s_prog[i].state, 0, 0) == 0) {
            s_plast_vs = s_prog[i].vs;
            s_plast_start = xf->program_start;
            s_plast_len = info.length;
            memcpy(s_plast_words, xf->program[s_plast_start], s_plast_len * 16u);
            return s_plast_vs;
        }
    for (i = 0; i < s_nprog; i++)
        if (s_prog[i].hash == info.hash && s_prog[i].length == info.length)
            return InterlockedCompareExchange(&s_prog[i].state, 0, 0) == 0
                   ? s_prog[i].vs : NULL;    /* failed, or still compiling */
    if (!src)
        src = (char *)malloc(cap);
    if (!src)
        return NULL;
    memcpy(src, s_prelude, pre);
    n = nv2a_vsh_hlsl(xf->program, NV2A_GPU_PROGRAM_SLOTS, xf->program_start,
                      src + pre, cap - pre - sizeof tail, &info);
    if (!n)
        return NULL;
    {
        /* Without combiners (phase A) a pixel is texture * diffuse, so a
         * program that never writes oD0 -- the XDK's multisample swap
         * filter, which copies the scene into the front buffer through a
         * texture-only combiner -- must leave diffuse white, as the fixed
         * function path does for a vertex without colour; black there left
         * every race frame black. RECOMP_NV2A_D3D11_D0_BLACK=1 restores
         * black. Phase B (combiners) makes the distinction moot. */
        static int white = -1;
        char *d0;
        if (white < 0)
            white = getenv("RECOMP_NV2A_D3D11_D0_BLACK") == NULL;
        if (white && (d0 = strstr(src + pre, "oD0 = float4(0, 0, 0, 1);")) != NULL)
            memcpy(d0, "oD0 = float4(1, 1, 1, 1);", 25);
    }
    memcpy(src + pre + n, tail, sizeof tail);
    if (info.writes_constants) {
        static int warned;
        if (!warned++)
            fprintf(stderr, "  [NV2A-D3D11] a vertex program writes c[]: not modelled\n");
    }
    if (s_nprog == MAX_PROGRAMS) {          /* full: start over */
        if (InterlockedCompareExchange(&s_vsw_pending, 0, 0))
            return NULL;                    /* not while the worker holds entries */
        s_plast_vs = NULL;
        for (i = 0; i < s_nprog; i++)
            if (s_prog[i].vs) ID3D11VertexShader_Release(s_prog[i].vs);
        s_nprog = 0;
    }
    /* A program compiled in an earlier session is made here, at once: its
     * draws are not dropped for the frames the worker would take. */
    vs = (ID3D11VertexShader *)precache_get(shader_key(src, pre + n + sizeof tail - 1, "vs_program",
                                                       "vs_4_0", NULL),
                                            (uint32_t)(pre + n + sizeof tail - 1), 1);
    if (vs)
        InterlockedIncrement((volatile LONG *)&s_precache_hits);
    blob = !vs && s_vs_async && s_vsw_thread
           ? compile_ex(src, pre + n + sizeof tail - 1, "vs_program", "vs_4_0", NULL, 1) : NULL;
    if (!vs && !blob && s_vs_async && s_vsw_thread) {
        size_t len = pre + n + sizeof tail - 1;
        char *copy = (char *)malloc(len);
        if (copy) {
            memcpy(copy, src, len);
            i = s_nprog++;
            s_prog[i].hash = info.hash;
            s_prog[i].length = info.length;
            s_prog[i].vs = NULL;
            s_prog[i].src = copy;
            s_prog[i].len = len;
            s_prog[i].state = 1;
            InterlockedIncrement(&s_vsw_pending);
            EnterCriticalSection(&s_vsq_lock);
            s_vsq[s_vsq_tail++ % MAX_PROGRAMS] = i;
            LeaveCriticalSection(&s_vsq_lock);
            ReleaseSemaphore(s_vsw_sem, 1, NULL);
            return NULL;
        }
    }
    if (!vs && !blob) {
        LARGE_INTEGER t0, t1, f;
        QueryPerformanceCounter(&t0);
        blob = compile(src, pre + n + sizeof tail - 1, "vs_program", "vs_4_0", NULL);
        QueryPerformanceCounter(&t1);
        QueryPerformanceFrequency(&f);
        s_st.vs_compiled++;
        s_st.vs_ms += (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;
    }
    if (blob) {
        if (FAILED(ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(blob),
                                                   ID3D10Blob_GetBufferSize(blob), NULL, &vs)))
            vs = NULL;
        ID3D10Blob_Release(blob);
    }
    /* A program that failed to compile is remembered too (vs NULL), so it
     * is not recompiled for every batch. */
    s_prog[s_nprog].hash = info.hash;
    s_prog[s_nprog].length = info.length;
    s_prog[s_nprog].vs = vs;
    s_prog[s_nprog].state = 0;
    s_nprog++;
    if (vs)
        s_programs++;
    return vs;
}

/* ---- geometry ----------------------------------------------------------- */

/* The batch's indices as a triangle list, rebased to d->first. Returns the
 * index count (0: nothing to draw -- points and lines are not drawn in
 * phase A, as on the CPU path). `narrow`, a constant where this is inlined:
 * they are in indices16. */
static __forceinline uint32_t expand_indices(const Nv2aGpuDraw *d, uint32_t *out, const int narrow)
{
    const uint32_t *ix = d->indices, f = d->first, n = d->index_count;
    const uint16_t *ix16 = d->indices16;
    uint32_t i, k = 0;

#define IX(a) (narrow ? ix16[a] : ix[a])
#define TRI(a, b, c) (out[k++] = IX(a) - f, out[k++] = IX(b) - f, out[k++] = IX(c) - f)
    switch (d->primitive) {
    case 5:                                           /* triangles */
        for (i = 0; i + 2 < n; i += 3) TRI(i, i + 1, i + 2);
        break;
    case 6:                                           /* triangle strip */
        /* Every other triangle reversed, so all keep the strip's winding. */
        for (i = 0; i + 2 < n; i++) {
            if (i & 1) TRI(i + 1, i, i + 2);
            else       TRI(i, i + 1, i + 2);
        }
        break;
    case 7: case 10:                                  /* fan, polygon */
        for (i = 1; i + 1 < n; i++) TRI(0, i, i + 1);
        break;
    case 8:                                           /* quads */
        for (i = 0; i + 3 < n; i += 4) { TRI(i, i + 1, i + 2); TRI(i, i + 2, i + 3); }
        break;
    case 9:                                           /* quad strip */
        for (i = 0; i + 3 < n; i += 2) { TRI(i, i + 1, i + 3); TRI(i, i + 3, i + 2); }
        break;
    default:
        break;
    }
#undef TRI
#undef IX
    return k;
}

static uint32_t build_indices(const Nv2aGpuDraw *d, uint32_t *out)
{
    return d->indices16 ? expand_indices(d, out, 1) : expand_indices(d, out, 0);
}

/* How many of the first n indices, counted from d->first, go 0, 1, 2 ... */
static uint32_t indices_run(const Nv2aGpuDraw *d, uint32_t n)
{
    const uint32_t f = d->first;
    uint32_t k = 0;

    if (d->indices16)
        for (; k < n && d->indices16[k] - f == k; k++)
            ;
    else
        for (; k < n && d->indices[k] - f == k; k++)
            ;
    return k;
}

/* Map `bytes` at the ring's end, or discard it and start over when they do
 * not fit. Returns the write pointer and sets *at to the offset. */
static void *ring_map(ID3D11Buffer *b, uint32_t have, uint32_t *pos, uint32_t bytes,
                      uint32_t *at)
{
    D3D11_MAPPED_SUBRESOURCE m;
    D3D11_MAP how = D3D11_MAP_WRITE_NO_OVERWRITE;

    if (*pos + bytes > have) {
        how = D3D11_MAP_WRITE_DISCARD;
        *pos = 0;
        s_st.wraps++;
    }
    if (FAILED(map_timed(s_ctx, (ID3D11Resource *)b, 0, how, 0, &m)))
        return NULL;
    *at = *pos;
    return (uint8_t *)m.pData + *pos;
}

/* The draw's indices are a list the title named, triangles or a strip: where
 * it is in s_lists.ib, put there first when it is not. *runs: it goes 0, 1, 2
 * ... and needs none. 0: not from there. */
static int list_at(const Nv2aGpuDraw *d, uint32_t *start, uint32_t *runs)
{
    const uint32_t i = d->index_list % NV2A_INDEX_LIST_ENTRIES, bytes = d->index_count * 2u;

    /* In 16 bits 0xFFFF starts a strip again, and a list of triangles too;
     * here it is a vertex of the title's. */
    if (d->vertex_count > 0xFFFFu)
        return 0;
    if (!s_lists.turn || s_lists.at[i].name != d->index_list || s_lists.at[i].gen != d->index_gen
        || s_lists.at[i].turn != s_lists.turn) {
        D3D11_MAPPED_SUBRESOURCE m;
        uint32_t have = s_lists.ib ? LIST_IB_BYTES : 0, at = s_lists.pos;
        const int again = !s_lists.turn || at + bytes > LIST_IB_BYTES;

        if (s_lists.failed || bytes > LIST_IB_BYTES)
            return 0;
        if (!ensure_buffer(&s_lists.ib, &have, LIST_IB_BYTES, D3D11_BIND_INDEX_BUFFER, LIST_IB_BYTES)) {
            fprintf(stderr, "  [NV2A-D3D11] no buffer for the index lists: 32 bits, copied every draw\n");
            s_lists.failed = 1;
            return 0;
        }
        if (again)
            at = 0;
        /* Failed, nothing has changed: a discard is tried again as one. */
        if (FAILED(map_timed(s_ctx, (ID3D11Resource *)s_lists.ib, 0,
                             again ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m)))
            return 0;
        nv2a_index_lower16(d->indices16, d->index_count, d->first, (uint16_t *)((uint8_t *)m.pData + at));
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_lists.ib, 0);
        if (again) {
            s_lists.turn++;
            s_lists.st.turns++;
        }
        s_lists.pos = at + bytes;
        s_lists.at[i].name = d->index_list;
        s_lists.at[i].gen = d->index_gen;
        s_lists.at[i].turn = s_lists.turn;
        s_lists.at[i].start = at / 2u;
        s_lists.at[i].runs = indices_run(d, d->index_count) == d->index_count;
        s_lists.st.put++;
        s_lists.st.bytes16 += bytes;
    } else {
        s_lists.st.hits++;
    }
    *start = s_lists.at[i].start;
    *runs = s_lists.at[i].runs;
    return 1;
}

/* Bind what upload_geometry wrote: the guest bytes and their description. */
static int bind_vertices(void)
{
    if (!s_vb_srv)
        return 0;
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_VSSetShaderResources(s_ctx, 12, 1, &s_vb_srv);
    if (s_mirror_srv)
        ID3D11DeviceContext_VSSetShaderResources(s_ctx, 13, 1, &s_mirror_srv);
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 7, 1, &s_cb_attr);
    return 1;
}

/* n indices were written to the ring at s_ib_at: this draw reads them. */
static void ring_indices(const Nv2aGpuDraw *d, uint32_t n)
{
    s_ib_pos += n * 4u;
    s_draw_ib = s_ib;
    s_draw_ib_fmt = DXGI_FORMAT_R32_UINT;
    s_draw_ib_first = s_ib_at / 4u;
    s_lists.st.bytes32 += n * 4u;
    if (d->index_list)
        s_lists.st.wide++;
}

static int upload_geometry(const Nv2aGpuDraw *d, uint32_t *nidx)
{
    /* A strip or fan gives up to three indices per index sent. */
    uint32_t ibytes = (d->index_count * 3u + 6u) * 4u, vbytes = 0;
    uint32_t a, b, nr = 0, have_vb = s_vb_bytes, have_ib = s_ib_bytes;
    struct { const uint8_t *lo, *hi; uint32_t off; } r[NV2A_GPU_ATTRS];
    int64_t moff[NV2A_GPU_ATTRS];
    uint8_t *dst;
    uint32_t *idx;
    CbAttr ca;

    /* Arrays in guest memory the GPU mirrors are read there. */
    for (a = 0; a < NV2A_GPU_ATTRS; a++) {
        const Nv2aGpuAttr *t = &d->attr[a];
        size_t n;
        moff[a] = -1;
        if (!t->data || !d->vertex_count || !t->guest_va)
            continue;
        n = (size_t)(d->vertex_count - 1) * t->stride + nv2a_gpu_attr_bytes(t->type, t->size);
        if (t->span && n > t->span)
            n = t->span;
        moff[a] = mirror_range(t->data, n);
    }
    for (a = 0; a < NV2A_GPU_ATTRS; a++) {      /* why bytes are copied (STATS line) */
        const Nv2aGpuAttr *t = &d->attr[a];
        if (t->data && d->vertex_count && moff[a] < 0) {
            uint64_t n = (uint64_t)(d->vertex_count - 1) * t->stride + nv2a_gpu_attr_bytes(t->type, t->size);
            if (t->guest_va) s_st.vb_outside += n; else s_st.vb_inline += n;
        }
    }

    /* The bytes each array covers, dword aligned so the shader's loads keep
     * the guest's alignment; arrays in (nearly) the same memory, as the
     * attributes of an interleaved stream are, share one copy. */
    for (a = 0; a < NV2A_GPU_ATTRS; a++) {
        const Nv2aGpuAttr *t = &d->attr[a];
        const uint8_t *lo, *hi;
        if (!t->data || !d->vertex_count || moff[a] >= 0)
            continue;
        lo = (const uint8_t *)((uintptr_t)t->data & ~(uintptr_t)3);
        hi = t->data + (size_t)(d->vertex_count - 1) * t->stride + nv2a_gpu_attr_bytes(t->type, t->size);
        if (t->span && hi > t->data + t->span)
            hi = t->data + t->span;
        hi = (const uint8_t *)(((uintptr_t)hi + 3) & ~(uintptr_t)3);
        for (b = 0; b < nr; b++)
            if (lo <= r[b].hi + 64 && hi + 64 >= r[b].lo) {
                if (lo < r[b].lo) r[b].lo = lo;
                if (hi > r[b].hi) r[b].hi = hi;
                break;
            }
        if (b == nr) {
            r[nr].lo = lo; r[nr].hi = hi;
            nr++;
        }
    }
    for (b = 0; b < nr; b++) {
        r[b].off = vbytes;
        vbytes += (uint32_t)(r[b].hi - r[b].lo);
    }
    if (!vbytes)
        vbytes = 4;

    if (!ensure_buffer(&s_vb, &s_vb_bytes, vbytes, D3D11_BIND_SHADER_RESOURCE, 64u << 20)
        || !ensure_buffer(&s_ib, &s_ib_bytes, ibytes, D3D11_BIND_INDEX_BUFFER, 16u << 20))
        return 0;
    if (s_vb_bytes != have_vb || !s_vb_srv) {         /* a new buffer: an empty ring */
        D3D11_SHADER_RESOURCE_VIEW_DESC vd;
        s_vb_pos = 0;
        if (s_vb_srv) ID3D11ShaderResourceView_Release(s_vb_srv);
        s_vb_srv = NULL;
        ZeroMemory(&vd, sizeof vd);
        vd.Format = DXGI_FORMAT_R32_UINT;
        vd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        vd.Buffer.FirstElement = 0;
        vd.Buffer.NumElements = s_vb_bytes / 4u;
        if (FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)s_vb, &vd, &s_vb_srv)))
            return 0;
    }
    if (s_ib_bytes != have_ib) s_ib_pos = 0;
    if (d->primitive == 5 || d->primitive == 6) {
        const uint32_t *ix = d->indices, f = d->first;
        const uint16_t *ix16 = d->indices16;
        uint32_t n = d->index_count, k, runs;
        if (d->primitive == 5)
            n -= n % 3;
        if (n < 3)
            return 0;
        s_draw_topo = d->primitive == 5 ? D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST
                                        : D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
        *nidx = n;
        if (d->index_list && ix16 && list_at(d, &s_draw_ib_first, &runs)) {
            s_draw_indexed = !runs;
            s_draw_ib = s_lists.ib;
            s_draw_ib_fmt = DXGI_FORMAT_R16_UINT;
        } else if ((s_draw_indexed = indices_run(d, n) < n) != 0) {
            if ((idx = (uint32_t *)ring_map(s_ib, s_ib_bytes, &s_ib_pos, n * 4u, &s_ib_at)) == NULL)
                return 0;
            if (ix16)
                for (k = 0; k < n; k++)
                    idx[k] = ix16[k] - f;
            else
                for (k = 0; k < n; k++)
                    idx[k] = ix[k] - f;
            ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_ib, 0);
            ring_indices(d, n);
        }
    } else {
        if ((idx = (uint32_t *)ring_map(s_ib, s_ib_bytes, &s_ib_pos, ibytes, &s_ib_at)) == NULL)
            return 0;
        *nidx = build_indices(d, idx);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_ib, 0);
        if (!*nidx)
            return 0;
        ring_indices(d, *nidx);
        s_draw_topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        s_draw_indexed = 1;
    }
    if (!s_vb_nooverwrite)
        s_vb_pos = s_vb_bytes;                        /* forces the discard */
    if ((dst = (uint8_t *)ring_map(s_vb, s_vb_bytes, &s_vb_pos, vbytes, &s_vb_at)) == NULL)
        return 0;
    for (b = 0; b < nr; b++)
        memcpy(dst + r[b].off, r[b].lo, (size_t)(r[b].hi - r[b].lo));
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_vb, 0);
    s_vb_pos += vbytes;
    s_st.vb += vbytes; s_st.ib += s_draw_indexed && s_draw_ib == s_ib ? *nidx * 4u : 0; s_st.verts += d->vertex_count;
    s_st.draws++;

    memset(&ca, 0, sizeof ca);
    for (a = 0; a < NV2A_GPU_ATTRS; a++) {
        const Nv2aGpuAttr *t = &d->attr[a];
        memcpy(ca.cur[a], t->current, 16);
        if (!t->data || !d->vertex_count)
            continue;
        ca.at[a][1] = t->stride;
        ca.at[a][2] = t->type | 0x100u;
        ca.at[a][3] = t->size;
        if (moff[a] >= 0) {
            ca.at[a][0] = (uint32_t)moff[a];
            ca.at[a][2] |= 0x200u;
            continue;
        }
        for (b = 0; b < nr && !(t->data >= r[b].lo && t->data < r[b].hi); b++)
            ;
        ca.at[a][0] = s_vb_at + r[b].off + (uint32_t)(t->data - r[b].lo);
    }
    upload(s_cb_attr, &ca, sizeof ca);
    return 1;
}

/* ---- the interface ------------------------------------------------------ */

static void frame_constants(const Nv2aGpuSurface *s, const Target *c)
{
    CbFrame *f = &s_frame_cb;

    f->vp[0] = (float)s->aa_sx;
    f->vp[1] = (float)s->aa_sy;
    f->vp[2] = 2.0f / (float)c->w;
    f->vp[3] = 2.0f / (float)c->h;
    /* Depth arrives in the zeta format's units (Xbox D3D scales z to the
     * buffer's range): 2^24 - 1 for Z24S8, 2^16 - 1 for Z16. zs[1..3] are the
     * w-buffer's clip range, set per draw (draw_state). */
    f->zs[0] = 1.0f / (s->zeta_format == 1 ? 65535.0f : 16777215.0f);
    upload(s_cb_frame, f, sizeof *f);
}

static void be_clear(const Nv2aGpuSurface *s, const Nv2aRenderState *rs,
                     const Nv2aGpuClear *cl)
{
    D3D11_BLEND_DESC bd;
    D3D11_DEPTH_STENCIL_DESC dd;
    CbClear cc;
    Target *c, *d;
    uint32_t cmask = 0, x1, y1;
    int color = (cl->flags & 0xF0) != 0, z = cl->flags & 1, st = (cl->flags & 2) != 0;

    (void)rs;
    s_same_ok = 0;
    if (!ready())
        return;
    if (s_mid_src)
        mid_take();
    if (!bind_targets(s, &c, &d))
        return;
    if (color && c->unread && stats_on() && cl->x0 == 0 && cl->y0 == 0
        && cl->x1 + 1 >= c->w && cl->y1 + 1 >= c->h) {
        disc_note(c);                       /* a whole-target clear over unread draws */
        c->unread = 0;
    }
    if (s_trace_left > 0)
        fprintf(stderr, "  [D3D11-CLEAR] f%u tgt %08X %ux%u flags %02X rect %u,%u-%u,%u argb %08X "
                        "| draws into it this frame %u\n", s_frame, c->va, c->w, c->h, cl->flags,
                cl->x0, cl->y0, cl->x1, cl->y1, cl->argb,
                c->draws_frame == s_frame ? c->draws : 0);
    {
        /* RECOMP_NV2A_D3D11_KEEP_DRAWN=1 (diagnosis): a colour clear of a
         * target that already took many draws this frame is skipped. */
        static int keep = -1;
        if (keep < 0)
            keep = getenv("RECOMP_NV2A_D3D11_KEEP_DRAWN") != NULL;
        if (keep && (cl->flags & 0xF0) && c->draws_frame == s_frame && c->draws > 50)
            return;
    }
    if (s_mid_dir && s_frame == s_mid_frame && color && c->w >= 1280
        && c->draws_frame == s_frame && c->draws > 100) {
        /* The frame after a dump: the scene as it was finished, before the
         * clear that prepares the next frame wipes it. */
        char path[600];
        snprintf(path, sizeof path, "%s\\mid_f%u_%08X_final%u.bmp", s_mid_dir, s_frame,
                 c->va, c->draws);
        write_target_bmp(c, path);
    }
    if (color && s_past_on > 0) {
        /* A title clears its scene for the next frame before it presents:
         * an input of the last screen-sized pass is kept as it was read. */
        uint32_t k;
        int took = 0;
        if ((mid_fb() ? c->w == 640 && c->h == 480 : c->w >= 1280)
            && c->draws_frame == s_frame && !mid_due(c->draws)) {
            s_mid_src = c;              /* the finished scene, last in its strip */
            mid_take();
            took = 1;
        }
        for (k = 0; k < POST_IN; k++)
            if (s_post_src[k] == c && !s_post_kept[k]) {
                post_capture(k, c);
                s_post_kept[k] = 1;
                took = 1;
            }
        /* With it, its depth buffer (the last slot, when no stage used it):
         * what was nearest where the picture is wrong. */
        if (took && d && d->tex && !s_post_src[POST_IN - 1] && !s_post_kept[POST_IN - 1]) {
            if (!d->srv) {
                D3D11_SHADER_RESOURCE_VIEW_DESC vd;
                ZeroMemory(&vd, sizeof vd);
                vd.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
                vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                vd.Texture2D.MipLevels = 1;
                ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)d->tex, &vd, &d->srv);
            }
            s_blit_depth = 1;
            post_capture(POST_IN - 1, d);
            s_blit_depth = 0;
            s_post_kept[POST_IN - 1] = 1;
        }
        if (took && !bind_targets(s, &c, &d))
            return;
    }
    x1 = cl->x1 < c->w ? cl->x1 : c->w;
    y1 = cl->y1 < c->h ? cl->y1 : c->h;
    if (cl->x0 >= x1 || cl->y0 >= y1)
        return;

    /* A quad over the clear rect through the ordinary pipeline: one path
     * for partial rects, per-channel colour flags and depth or stencil
     * alone, which the Clear*View calls cannot express. */
    memset(&cc, 0, sizeof cc);
    cc.color[0] = (float)((cl->argb >> 16) & 0xFF) / 255.0f;
    cc.color[1] = (float)((cl->argb >> 8) & 0xFF) / 255.0f;
    cc.color[2] = (float)(cl->argb & 0xFF) / 255.0f;
    cc.color[3] = (float)(cl->argb >> 24) / 255.0f;
    cc.z[0] = s->zeta_format == 1 ? (float)(cl->zstencil & 0xFFFF) / 65535.0f
                                  : (float)(cl->zstencil >> 8) / 16777215.0f;
    upload(s_cb_clear, &cc, sizeof cc);

    if (cl->flags & 0x10) cmask |= D3D11_COLOR_WRITE_ENABLE_RED;
    if (cl->flags & 0x20) cmask |= D3D11_COLOR_WRITE_ENABLE_GREEN;
    if (cl->flags & 0x40) cmask |= D3D11_COLOR_WRITE_ENABLE_BLUE;
    if (cl->flags & 0x80) cmask |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
    ZeroMemory(&bd, sizeof bd);
    bd.RenderTarget[0].SrcBlend = bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlend = bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    bd.RenderTarget[0].BlendOp = bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = (UINT8)(color ? cmask : 0);
    ZeroMemory(&dd, sizeof dd);
    dd.DepthEnable = z ? TRUE : FALSE;
    dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    dd.DepthWriteMask = z ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    dd.StencilEnable = st ? TRUE : FALSE;
    dd.StencilReadMask = 0xFF;
    dd.StencilWriteMask = 0xFF;
    dd.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
    dd.FrontFace.StencilFailOp = dd.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_REPLACE;
    dd.FrontFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE;
    dd.BackFace = dd.FrontFace;
    ID3D11DeviceContext_OMSetBlendState(s_ctx, get_blend(&bd), NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, get_dss(&dd),
        s->zeta_format == 1 ? 0u : (cl->zstencil & 0xFF));
    set_raster(D3D11_CULL_NONE, 0, 1, 0, 0.0f);
    set_scissor_guest(cl->x0, cl->y0, x1, y1);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_vs_clear, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 4, 1, &s_cb_clear);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_ps_clear, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 4, 1, &s_cb_clear);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
}

static void ffp_constants(const Nv2aGpuDraw *d)
{
    CbFfp f;
    const uint32_t *regs = d->regs;
    uint32_t i, k;

#define REGF(m) (*(const float *)&regs[(m) / 4])
    memset(&f, 0, sizeof f);
    for (i = 0; i < 4; i++)
        for (k = 0; k < 4; k++) {
            f.m[i][k] = d->xf.composite[4 * i + k];
            f.mv[i][k] = REGF(0x0480 + 4 * (4 * i + k));      /* model-view */
        }
    memcpy(f.off, d->xf.viewport_offset, sizeof f.off);
    f.amb[0] = REGF(0x0A10); f.amb[1] = REGF(0x0A14); f.amb[2] = REGF(0x0A18);
    f.amb[3] = REGF(0x03B4);                                  /* material alpha */
    f.flags[0] = d->xf.lighting;
    f.flags[1] = regs[0x0298 / 4];                            /* colour material */
    f.flags[2] = d->xf.flip_normals;
    f.flags[3] = regs[0x03BC / 4];                            /* light enable mask */
    f.attr[0] = d->xf.color_attr < 16 ? d->xf.color_attr : 3;
    f.attr[1] = d->xf.texcoord_attr < 16 ? d->xf.texcoord_attr : 9;
    f.attr[2] = d->attr[f.attr[0]].data != NULL;
    f.attr[3] = d->xf.mode == NV2A_GPU_XF_SCREEN;
    for (i = 0; i < 8; i++) {
        uint32_t b = 0x1000 + i * 0x80;
        for (k = 0; k < 3; k++) {
            f.lamb[i][k] = REGF(b + 0x00 + 4 * k);
            f.ldif[i][k] = REGF(b + 0x0C + 4 * k);
            f.ldir[i][k] = REGF(b + 0x34 + 4 * k);
            f.lpos[i][k] = REGF(b + 0x5C + 4 * k);
            f.latt[i][k] = REGF(b + 0x68 + 4 * k);
        }
        f.latt[i][3] = REGF(b + 0x24);                        /* range */
    }
    /* Coordinates made from the normal and the view direction (an environment
     * map), and the texture matrices: fixed function only, as the executor
     * has it. Without them a reflection read one texel for the whole mesh. */
    for (i = 0; i < 4 && d->xf.mode == NV2A_GPU_XF_FIXED; i++) {
        for (k = 0; k < 3 && d->attr[0].data && d->attr[2].data; k++) {
            uint32_t mode = regs[(0x03C0 + 16 * i + 4 * k) / 4];
            if (mode == 0x8511 || mode == 0x8512 || (mode == 0x2402 && k < 2))
                f.tg[i][k] = f.tc[0] = mode;
        }
        if (regs[(0x0420 + 4 * i) / 4])                       /* SET_TEXTURE_MATRIX_ENABLE */
            f.tg[i][3] = f.tc[0] = 1;
    }
    if (f.tc[0]) {
        f.tc[1] = regs[0x03A4 / 4];                           /* SET_NORMALIZATION_ENABLE */
        memcpy(f.inv, &regs[0x0580 / 4], sizeof f.inv);
        memcpy(f.tm, &regs[0x06C0 / 4], sizeof f.tm);
    }
#undef REGF
    upload(s_cb_ffp, &f, sizeof f);
}

/* Whether rc_setup() will run the draw's combiners. */
static int rc_runs(const Nv2aGpuDraw *d)
{
    static int off = -1;

    if (off < 0)
        off = getenv("RECOMP_NV2A_D3D11_NO_RC") != NULL;
    return !off && d->combiner && d->combiner_active && s_ps_rc;
}

/* A stage the combiners look up as a cube map, along a direction (CUBEMAP). */
static int rc_cube_stage(const Nv2aGpuDraw *d, int st)
{
    return d->tex[st].cube && ((d->combiner->stage_program >> (st * 5)) & 0x1F) == 3;
}

/* The cube maps the draw's combiners read, by stage, filled for this frame.
 * Filling one may draw into its faces, which takes the targets, shaders and
 * viewport: rc_setup() comes after the draw has set its own and only binds
 * what is here. Returns 1 when that happened and the draw has to set its
 * targets and state again. */
static ID3D11ShaderResourceView *s_cube_srv[4];

static int cubes_ready(const Nv2aGpuDraw *d)
{
    const uint32_t blits = s_blits;
    int st;

    memset(s_cube_srv, 0, sizeof s_cube_srv);
    if (!rc_runs(d))
        return 0;
    s_cube_pin++;
    for (st = 0; st < 4; st++)
        if (d->tex[st].valid && rc_cube_stage(d, st))
            s_cube_srv[st] = cube_get(&d->tex[st]);
    return s_blits != blits;
}

/* The draw is left out after all: its cube maps are filled again for the next
 * one, which may come after the title has drawn more of their faces. */
static void cubes_unread(void)
{
    int i;

    for (i = 0; i < MAX_CUBES; i++)
        if (s_cube[i].pin == s_cube_pin)
            s_cube[i].checked = 0;
}

/* Register combiners (phase B): when the title has programmed them, the
 * pixel shader ps_rc runs them from the raw registers, with texture stages
 * 0-3 bound as the stage program selects them. Stage 0 comes in already
 * resolved (srv0/smp0/ts0); stages 1-3 are looked up the same way here.
 * RECOMP_NV2A_D3D11_NO_RC=1 keeps phase A's texture * diffuse. Returns 1
 * when the combiner shader is bound. */
static int rc_setup(const Nv2aGpuDraw *d, const Target *c, ID3D11ShaderResourceView *srv0,
                    ID3D11SamplerState *smp0, const float ts0[3])
{
    const Nv2aCombiner *rc = d->combiner;
    ID3D11ShaderResourceView *srvs[12] = { NULL };
    ID3D11SamplerState *smps[4] = { NULL, NULL, NULL, NULL };
    CbRc r;
    int st, i;

    if (!rc_runs(d))
        return 0;
    memset(&r, 0, sizeof r);
    memcpy(r.cicw, rc->color_icw, sizeof r.cicw);
    memcpy(r.aicw, rc->alpha_icw, sizeof r.aicw);
    memcpy(r.cocw, rc->color_ocw, sizeof r.cocw);
    memcpy(r.aocw, rc->alpha_ocw, sizeof r.aocw);
    for (i = 0; i < 8; i++) {
        nv2a_rc_unpack(rc->factor0[i], r.f0[i]);
        nv2a_rc_unpack(rc->factor1[i], r.f1[i]);
    }
    nv2a_rc_unpack(rc->final_c0, r.fc0);
    nv2a_rc_unpack(rc->final_c1, r.fc1);
    r.misc[0] = rc->final0; r.misc[1] = rc->final1;
    r.misc[2] = rc->control; r.misc[3] = rc->stage_program;
    {
        /* RECOMP_NV2A_D3D11_STAGE_OFF=<mask> (diagnosis): stages in the mask
         * read as NONE (0,0,0,1), to tell which one paints an artefact. */
        static int mask = -1;
        if (mask < 0) {
            const char *e = getenv("RECOMP_NV2A_D3D11_STAGE_OFF");
            mask = e ? (int)strtoul(e, NULL, 0) : 0;
        }
        for (i = 0; i < 4; i++)
            if (mask & (1 << i))
                r.misc[3] &= ~(0x1Fu << (i * 5));
    }
    if (d->regs) {
        float t;
        r.fog[0] = d->regs[0x02A4 / 4];                  /* SET_FOG_ENABLE */
        r.fog[1] = d->regs[0x029C / 4];                  /* SET_FOG_MODE */
        r.fog[2] = d->regs[0x1E6C / 4];                  /* SET_SHADOW_COMPARE_FUNC */
        nv2a_rc_unpack(d->regs[0x02A8 / 4], r.fogc);     /* SET_FOG_COLOR: R in bits 0-7 */
        t = r.fogc[0]; r.fogc[0] = r.fogc[2]; r.fogc[2] = t;
        memcpy(&r.fogp[0], &d->regs[0x09C0 / 4], 4);     /* SET_FOG_PARAMS */
        memcpy(&r.fogp[1], &d->regs[0x09C4 / 4], 4);
    }
    for (st = 0; st < 4; st++) {
        const Nv2aGpuTexture *t = &d->tex[st];
        ID3D11ShaderResourceView *s;
        float ts[3];
        int rshift;                     /* a pack image's level shift (texture_get) */
        const uint32_t mode = (rc->stage_program >> (st * 5)) & 0x1F;
        const int samples = mode != 4 && mode != 5;     /* PASSTHRU, CLIPPLANE read no texel */

        if (!mode)
            continue;
        if (st == 0 && srv0) {          /* never a cube map's: be_draw_body */
            srvs[0] = srv0; smps[0] = smp0;
            r.ts[0][0] = ts0[0]; r.ts[0][1] = ts0[1];
            if (samples && ts0[2] != 0.0f)
                r.fog[3] |= 1u;
            continue;
        }
        if (!t->valid)
            continue;
        if (rc_cube_stage(d, st)) {
            /* A cube lookup: the TextureCube in slot 4 + st, flagged in ts.z. */
            if ((s = s_cube_srv[st]) != NULL) {      /* cubes_ready */
                srvs[4 + st] = s; smps[st] = sampler_for(t, 0);
                r.ts[st][0] = r.ts[st][1] = r.ts[st][2] = 1.0f;
                /* A face copied from a target has the alpha the title drew.
                 * By the format alone, not by where the faces came from: that
                 * may change from frame to frame, and each value is a program
                 * of its own (rc_program). */
                if (nv2a_gpu_texture_alpha_is_one(t->color))
                    r.fog[3] |= 1u << st;
            }
            continue;
        }
        if (is_depth_format(t->color)) {
            /* A shadow map: the depth buffer it names, compared in ps_rc. */
            if ((s = shadow_texture(t, ts)) != NULL) {
                srvs[st] = s; smps[st] = sampler_for(t, 0);
                {
                    /* Each shadow map's addressing once: taps beyond the map follow it. */
                    static uint32_t seen[8], nseen;
                    uint32_t k2, sig = t->offset ^ (t->addr_u << 28) ^ (t->addr_v << 24)
                                     ^ (t->border_color << 20);
                    for (k2 = 0; k2 < nseen && seen[k2] != sig; k2++)
                        ;
                    if (k2 == nseen && nseen < 8) {
                        seen[nseen++] = sig;
                        fprintf(stderr, "  [NV2A-D3D11] shadow map %08X %ux%u: address u %u v %u, border %s"
                                        " %08X\n", t->offset, t->width, t->height, t->addr_u, t->addr_v,
                                t->border_color ? "colour" : "texels", t->border);
                    }
                }
                uint32_t mag = (t->filter >> 24) & 0xF, min = (t->filter >> 16) & 0xFF;
                static int no_pcf = -1;       /* RECOMP_NV2A_D3D11_NO_PCF: diagnosis */
                if (no_pcf < 0)
                    no_pcf = getenv("RECOMP_NV2A_D3D11_NO_PCF") != NULL;
                r.ts[st][0] = ts[0]; r.ts[st][1] = ts[1];
                /* Linear (MAG 2/4 or MIN 2/4/6): percentage-closer filtered. */
                r.ts[st][2] = !no_pcf && (mag == 2 || mag == 4 || min == 2 || min == 4
                                          || min == 6) ? 1.0f : 0.0f;
                if (s_shadow_off)
                    r.ts[st][2] = -1.0f;
                r.ts[st][3] = t->color >= 0x2C && t->color != 0x2E && t->color != 0x2F
                            ? 1.0f / 65535.0f : 1.0f / 16777215.0f;
            }
            continue;
        }
        if (t->depth > 1) {
            /* A volume: the Texture3D in slot 8 + st, flagged by ts.z = 2. */
            if ((s = texture_get(t)) != NULL) {
                srvs[8 + st] = s; smps[st] = sampler_for(t, s_tex_rshift);
                r.ts[st][0] = r.ts[st][1] = 1.0f; r.ts[st][2] = 2.0f;
            }
            continue;
        }
        if ((s = target_texture(t, c, ts)) != NULL) {
            if (st == 0)
                s_draw_rt = 1;
            else if (st == 1)
                s_draw_rt1 = 1;
            if (samples && ts[2] != 0.0f)
                r.fog[3] |= 1u << st;
            post_note(st);
        }
        rshift = 0;
        if (!s && (s = texture_get(t)) != NULL) {
            rshift = s_tex_rshift;
            ts[0] = t->normalized ? 1.0f : 1.0f / (float)t->width;
            ts[1] = t->normalized ? 1.0f : 1.0f / (float)t->height;
        }
        if (!s)
            continue;
        /* An alpha-tested draw samples at the console's level of detail.
         * The NV2A picks the mip level from the footprint of a guest pixel;
         * at s_scale times its resolution D3D11 picks a sharper level, and
         * thin cut-out detail (a chain-link fence) that the console's
         * coarser levels average below the alpha reference survives as
         * sub-pixel slivers that shimmer as the camera moves. The bias puts
         * the level back where the console's is, so what passes the test
         * is what passes on the console. */
        srvs[st] = s;
        if (d->state->alpha_test_enable) {
            /* ... and no coarser than its alpha coverage holds
             * (atest_max_level). Counted per 10 s for the run log: which
             * cut-outs a title draws from BC data (the only kind measured)
             * and which from other formats. */
            static uint32_t n_lim, n_free, n_other;
            static ULONGLONG next;
            int maxlv = atest_max_level(t, d->state->alpha_func, d->state->alpha_ref & 0xFF);
            if (maxlv >= 0)
                maxlv += rshift;            /* a pack image has more levels above */
            if (maxlv >= 0) n_lim++;
            else if (mip_levels(t) > 1) n_free++;
            else n_other++;
            if (GetTickCount64() >= next) {
                if (next)
                    fprintf(stderr, "  [NV2A-D3D11] alpha-tested texture uses in 10 s: %u held to"
                                    " a level, %u with levels left free, %u with one level;"
                                    " coverage measured %u times (table %u)\n",
                            n_lim, n_free, n_other, s_atc_measured, s_atc_mask + 1);
                s_atc_measured = 0;
                next = GetTickCount64() + 10000;
                n_lim = n_free = n_other = 0;
            }
            smps[st] = sampler_lod_max(t, rshift, s_atest_lod_bias,
                                       maxlv >= 0 ? (float)maxlv : D3D11_FLOAT32_MAX);
        } else {
            smps[st] = sampler_for(t, rshift);
        }
        r.ts[st][0] = ts[0]; r.ts[st][1] = ts[1];
    }
    upload(s_cb_rc, &r, sizeof r);
    {
        ID3D11PixelShader *ps = rc_program(&r);
        if (ps) s_st.rc_spec++; else if (s_rc_pending) s_st.rc_wait++; else s_st.rc_interp++;
        ID3D11DeviceContext_PSSetShader(s_ctx, ps ? ps : s_wdepth ? s_ps_rc_w : s_ps_rc, NULL, 0);
    }
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 5, 1, &s_cb_rc);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 12, srvs);
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 4, smps);
    return 1;
}

/* Program probe (diagnosis, the frame after a RECOMP_NV2A_D3D11_DUMP trigger):
 * run the draw's vertex program on the GPU for its first PROBE_N vertices,
 * capture the raw oPos the HLSL computes (before nv_clip) in a float target,
 * and print it beside the CPU interpreter's oPos for the same inputs. A
 * difference is a translation bug; no difference puts the fault after the
 * program (clip-space conversion, rasteriser state). */
#define PROBE_N 4
static int s_probe_left;

static void probe_program(const Nv2aGpuDraw *d)
{
    static const char tail[] =
        "struct PrOut { float4 pos : SV_Position; float4 p : TEXCOORD0; };\n"
        "PrOut vs_probe(VSIn i) {\n"
        "    float4 v[16], p, d0, d1, fog, t0, t1, t2, t3; PrOut o;\n"
        "    nv_inputs(i, v);\n"
        "    nv2a_program(v, p, d0, d1, fog, t0, t1, t2, t3);\n"
        "    o.pos = float4(-1.0 + (2.0 * i.vid + 1.0) / 4.0, 0, 0.5, 1); o.p = p;\n"
        "    return o;\n"
        "}\n"
        "float4 ps_probe(PrOut i) : SV_Target { return i.p; }\n";
    static char *src;
    static ID3D11Texture2D *rt, *stage;
    static ID3D11RenderTargetView *rtv;
    size_t cap = 256 * 1024, n, pre = sizeof s_prelude - 1;
    Nv2aVshHlslInfo info;
    ID3DBlob *vb = NULL, *pb = NULL;
    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    D3D11_VIEWPORT vp;
    D3D11_MAPPED_SUBRESOURCE m;
    float gpu[PROBE_N][4];
    uint32_t v, a, cnt = d->vertex_count < PROBE_N ? d->vertex_count : PROBE_N;

    if (!src && !(src = (char *)malloc(cap)))
        return;
    if (!rt) {
        D3D11_TEXTURE2D_DESC td;
        ZeroMemory(&td, sizeof td);
        td.Width = PROBE_N; td.Height = 1; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &rt))
            || FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)rt, NULL, &rtv)))
            return;
        td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &stage)))
            return;
    }
    memcpy(src, s_prelude, pre);
    n = nv2a_vsh_hlsl(d->xf.program, NV2A_GPU_PROGRAM_SLOTS, d->xf.program_start,
                      src + pre, cap - pre - sizeof tail, &info);
    if (!n)
        return;
    memcpy(src + pre + n, tail, sizeof tail);
    vb = compile(src, pre + n + sizeof tail - 1, "vs_probe", "vs_5_0", NULL);
    pb = compile(src, pre + n + sizeof tail - 1, "ps_probe", "ps_5_0", NULL);
    if (vb) ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(vb),
                                            ID3D10Blob_GetBufferSize(vb), NULL, &vs);
    if (pb) ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(pb),
                                           ID3D10Blob_GetBufferSize(pb), NULL, &ps);
    if (vs && ps) {
        static const float zero[4] = { 0, 0, 0, 0 };
        ID3D11DeviceContext_ClearRenderTargetView(s_ctx, rtv, zero);
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &rtv, NULL);
        ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFFu);
        ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, NULL, 0);
        ID3D11DeviceContext_RSSetState(s_ctx, NULL);
        vp.TopLeftX = 0; vp.TopLeftY = 0; vp.Width = PROBE_N; vp.Height = 1;
        vp.MinDepth = 0; vp.MaxDepth = 1;
        ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
        set_scissor(0, 0, PROBE_N, 1);
        ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
        bind_vertices();
        ID3D11DeviceContext_VSSetShader(s_ctx, vs, NULL, 0);
        ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 1, 1, &s_cb_consts);
        ID3D11DeviceContext_PSSetShader(s_ctx, ps, NULL, 0);
        ID3D11DeviceContext_Draw(s_ctx, cnt, 0);
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)stage, (ID3D11Resource *)rt);
        memset(gpu, 0, sizeof gpu);
        if (SUCCEEDED(map_timed(s_ctx, (ID3D11Resource *)stage, 0,
                                              D3D11_MAP_READ, 0, &m))) {
            memcpy(gpu, m.pData, sizeof gpu);
            ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)stage, 0);
        }
        for (v = 0; v < cnt; v++) {
            float in[NV2A_VSH_INPUTS][4];
            Nv2aVshOutput out;
            memset(&out, 0, sizeof out);
            for (a = 0; a < NV2A_GPU_ATTRS && a < NV2A_VSH_INPUTS; a++) {
                const Nv2aGpuAttr *at = &d->attr[a];
                if (at->data)
                    nv2a_gpu_attr_decode(at->type, at->size, at->data + (size_t)v * at->stride, in[a]);
                else
                    memcpy(in[a], at->current, 16);
            }
            nv2a_vsh_run((const float (*)[4])in, &out);
            fprintf(stderr, "  [D3D11-PROBE] v%u gpu %g %g %g %g | cpu %g %g %g %g\n", v,
                    gpu[v][0], gpu[v][1], gpu[v][2], gpu[v][3],
                    out.pos[0], out.pos[1], out.pos[2], out.pos[3]);
            fprintf(stderr, "  [D3D11-PROBE]    cpu t0 %g %g %g %g d0 %g %g %g %g\n",
                    out.tex[0][0], out.tex[0][1], out.tex[0][2], out.tex[0][3],
                    out.d0[0], out.d0[1], out.d0[2], out.d0[3]);
        }
        for (a = 0; a < NV2A_GPU_ATTRS; a++)
            if (d->attr[a].data)
                fprintf(stderr, "  [D3D11-PROBE]    v%u type %u size %u stride %u\n", a,
                        d->attr[a].type, d->attr[a].size, d->attr[a].stride);
    } else {
        fprintf(stderr, "  [D3D11-PROBE] probe shaders failed to compile\n");
    }
    if (vs) ID3D11VertexShader_Release(vs);
    if (ps) ID3D11PixelShader_Release(ps);
    if (vb) ID3D10Blob_Release(vb);
    if (pb) ID3D10Blob_Release(pb);
}

static void be_draw_body(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d);

/* GPU memory with the statistics: target textures created per flip, the
 * live targets by kind, and what DXGI says the process uses. */
static void stats_memory(double flips)
{
    static IDXGIAdapter3 *ad3;
    static int tried;
    double cmb = 0.0, dmb = 0.0, big = 0.0;
    unsigned nc = 0, nd = 0, i, big_w = 0, big_h = 0;
    DXGI_QUERY_VIDEO_MEMORY_INFO mi;

    for (i = 0; i < MAX_TARGETS; i++) {
        const Target *t = &s_color[i];
        double mb;
        if (t->tex) {
            mb = (double)t->pw * t->ph * 4.0 / 1048576.0;
            cmb += mb; nc++;
            if (mb > big) { big = mb; big_w = t->pw; big_h = t->ph; }
        }
        t = &s_depth[i];
        if (t->tex) {
            dmb += (double)t->pw * t->ph * 4.0 / 1048576.0; nd++;
        }
    }
    if (!tried) {
        IDXGIDevice *dd = NULL;
        IDXGIAdapter *ad = NULL;
        tried = 1;
        if (SUCCEEDED(ID3D11Device_QueryInterface(s_dev, &IID_IDXGIDevice, (void **)&dd))
            && SUCCEEDED(IDXGIDevice_GetAdapter(dd, &ad)))
            IDXGIAdapter_QueryInterface(ad, &IID_IDXGIAdapter3, (void **)&ad3);
        if (ad) IDXGIAdapter_Release(ad);
        if (dd) IDXGIDevice_Release(dd);
    }
    ZeroMemory(&mi, sizeof mi);
    if (ad3)
        IDXGIAdapter3_QueryVideoMemoryInfo(ad3, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi);
    fprintf(stderr, "  [NV2A-D3D11] memory: targets created per flip %.2f colour, %.2f depth;"
                    " live %u colour %.0f MB (largest %ux%u), %u depth %.0f MB;"
                    " VRAM in use %.0f of %.0f MB budget\n",
            s_st.tgt_new[0] / flips, s_st.tgt_new[1] / flips, nc, cmb, big_w, big_h, nd, dmb,
            mi.CurrentUsage / 1048576.0, mi.Budget / 1048576.0);
}

static int stats_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D11_STATS");
        on = e && atoi(e) > 0;
    }
    return on;
}

/* The flight recorder's entry of the draw in progress, and its output range
 * for a draw that samples a surface drawn on the GPU (DrawRec.box). */
static DrawRec *s_drec_cur;

/* keep: store the vertices whatever they are; else only a draw that has
 * vertices behind the eye keeps them (RECOMP_NV2A_D3D11_DREC_ALL). */
static void drec_box(DrawRec *e, const Nv2aGpuDraw *d, int keep, int tex)
{
    DrawBox *b;
    uint32_t v, a, k;

    if (d->xf.mode != NV2A_GPU_XF_PROGRAM || !d->vertex_count
        || d->vertex_count > (keep ? DREC_BOX_VERTS : DREC_ALL_VERTS))
        return;
    b = &s_dbox[s_dbox_pos];
    b->owner = (uint32_t)(e - s_drec);
    b->nneg = 0;
    b->has_verts = 0;
    for (k = 0; k < 6; k++) {
        b->box[k] = 3.0e38f;
        b->box[6 + k] = -3.0e38f;
    }
    b->vofs = s_dvert_pos;
    for (v = 0; v < d->vertex_count; v++) {
        float in[NV2A_VSH_INPUTS][4], o[6], *dv = &s_dvert[(b->vofs + v * DVERT_FLOATS) % DVERT_MAX];
        Nv2aVshOutput out;
        memset(&out, 0, sizeof out);
        for (a = 0; a < NV2A_GPU_ATTRS && a < NV2A_VSH_INPUTS; a++) {
            const Nv2aGpuAttr *at = &d->attr[a];
            if (at->data)
                nv2a_gpu_attr_decode(at->type, at->size, at->data + (size_t)v * at->stride, in[a]);
            else
                memcpy(in[a], at->current, 16);
        }
        if (!nv2a_vsh_run((const float (*)[4])in, &out))
            return;                 /* no box: the entry is not taken */
        memcpy(dv, out.pos, 16); memcpy(dv + 4, out.tex[tex], 16); memcpy(dv + 8, out.d0, 16);
        if (out.pos[3] <= 0.0f)
            b->nneg++;
        o[0] = out.pos[0]; o[1] = out.pos[1]; o[2] = out.pos[3];
        o[3] = out.tex[tex][0]; o[4] = out.tex[tex][1]; o[5] = out.d0[3];
        for (k = 0; k < 6; k++) {
            if (o[k] < b->box[k]) b->box[k] = o[k];
            if (o[k] > b->box[6 + k]) b->box[6 + k] = o[k];
        }
    }
    if (keep || b->nneg) {
        b->has_verts = 1;
        s_dvert_pos = b->vofs + d->vertex_count * DVERT_FLOATS;
    }
    e->box = s_dbox_pos + 1;
    s_dbox_pos = (s_dbox_pos + 1) % s_dbox_max;
}

/* The box of the draw in recorder slot n, while the box ring still holds it. */
static const DrawBox *drec_box_of(const DrawRec *e, uint32_t n)
{
    const DrawBox *b = e->box ? &s_dbox[e->box - 1] : NULL;
    return b && b->owner == n ? b : NULL;
}

/* The recorder's rings, once incidents turn out to be on: about 28 MB that a
 * run without them never commits. */
static int drec_alloc(void)
{
    const char *e = getenv("RECOMP_NV2A_D3D11_DREC_ALL");

    s_drec_all = e && *e ? atoi(e) : 0;
    /* RECOMP_NV2A_D3D11_DREC_ALL gives most draws a box: one for each. */
    s_dbox_max = s_drec_all > 0 ? DREC_MAX : DBOX_MAX;
    s_drec = (DrawRec *)calloc(DREC_MAX, sizeof *s_drec);
    s_dbox = (DrawBox *)calloc(s_dbox_max, sizeof *s_dbox);
    s_dvert = (float *)calloc(DVERT_MAX, sizeof *s_dvert);
    if (s_drec && s_dbox && s_dvert)
        return 1;
    free(s_drec); free(s_dbox); free(s_dvert);
    s_drec = NULL; s_dbox = NULL; s_dvert = NULL;
    return 0;
}

/* RECOMP_NV2A_D3D11_STATS: where be_draw spends its time, step by step
 * (PROF_* below), and how many draws could join the one before them. */
enum { PROF_XF, PROF_STATE, PROF_GEOM, PROF_FRAME, PROF_DIAG, PROF_TEX, PROF_BIND,
       PROF_RC, PROF_DRAW, PROF_N };
static const char *const s_prof_name[PROF_N] = {
    "transform", "targets+state", "geometry", "frame consts", "diagnostics",
    "texture+pix", "binds", "combiners", "Draw"
};
static int s_prof_on, s_spike_steps = -1;
static double s_prof[PROF_N], s_prof_t;
#define PROF(k) do { if (s_prof_on) { double t_ = qpc_ms(); s_prof[k] += t_ - s_prof_t; \
                                      s_prof_t = t_; } } while (0)

/* Batching candidates: a draw whose register mirror (geometry methods left
 * out), target and constants equal the previous draw's could be merged into
 * it ("same"); one that differs only in the vertex constants could be with
 * per-draw constants ("constants only"). */
static uint32_t s_bk_regs[0x800];
static float s_bk_consts[192][4];
static const void *s_bk_target;
static uint32_t s_bk_prim, s_bk_mode;
static int s_bk_have;
static double s_bk_same, s_bk_same_list, s_bk_consts_only, s_bk_drawn;

static int bk_regs_equal(const uint32_t *regs)
{
    /* Word ranges compared: everything except no-ops and notifies
     * (0x0100-0x013F), program and constant uploads (0x0B00-0x0BFF),
     * vertex data, array offsets and begin/end (0x1500-0x1AFF; the array
     * formats at 0x1760-0x179F are kept), semaphores (0x1D6C-0x1D77) and
     * the constant load pointer (0x1EA4). */
    static const uint16_t r[][2] = {
        { 0x0000, 0x0100 }, { 0x0140, 0x0B00 }, { 0x0C00, 0x1500 }, { 0x1760, 0x17A0 },
        { 0x1B00, 0x1D6C }, { 0x1D78, 0x1EA4 }, { 0x1EA8, 0x2000 }
    };
    int i, eq = 1;
    for (i = 0; i < (int)(sizeof r / sizeof r[0]); i++) {
        size_t w0 = r[i][0] / 4u, n = (size_t)(r[i][1] - r[i][0]) / 4u;
        if (eq && memcmp(&s_bk_regs[w0], &regs[w0], n * 4u))
            eq = 0;
        memcpy(&s_bk_regs[w0], &regs[w0], n * 4u);
    }
    return eq;
}

static void bk_note(const Nv2aGpuDraw *d, const void *target)
{
    int regs_eq, consts_eq = 1;
    if (!d->regs)
        return;
    regs_eq = bk_regs_equal(d->regs);
    if (d->xf.mode == NV2A_GPU_XF_PROGRAM && d->xf.constants) {
        consts_eq = !memcmp(s_bk_consts, d->xf.constants, sizeof s_bk_consts);
        if (!consts_eq)
            memcpy(s_bk_consts, d->xf.constants, sizeof s_bk_consts);
    }
    if (s_bk_have && regs_eq && target == s_bk_target && d->primitive == s_bk_prim
        && d->xf.mode == s_bk_mode) {
        if (consts_eq) {
            s_bk_same++;
            if (d->primitive == 5 || d->primitive == 8)     /* triangles, quads */
                s_bk_same_list++;
        } else {
            s_bk_consts_only++;
        }
    }
    s_bk_have = 1;
    s_bk_target = target;
    s_bk_prim = d->primitive;
    s_bk_mode = d->xf.mode;
    s_bk_drawn++;
}

/* The same-state path. A draw whose state_gen and surface equal those of the
 * last draw that went through be_draw_body in full differs from it only in
 * geometry (Nv2aGpuDraw.state_gen): the vertex program, constants, targets,
 * fixed-function state, textures, samplers and combiners that draw left bound
 * are still right, so only the vertices, indices and the draw call go out.
 * Vertex programs that write constants and the fixed-function paths always
 * go the full way, and so does every draw while a diagnosis that works per
 * draw is on. A texture the CPU rewrites between two such draws is picked up
 * at the next full draw. RECOMP_NV2A_D3D11_SAME_STATE=0 turns it off;
 * =verify takes the full path always and counts in the STATS line the draws
 * that would have been skipped, and those of them whose registers,
 * constants or program did differ (which must be none). */
static int s_same_mode = -1;            /* 0 off, 1 on, 2 verify */
static uint32_t s_same_gen;
static Nv2aGpuSurface s_same_surf;
static Target *s_same_c;
static double s_same_hits, s_same_bad;
static uint32_t s_vf_regs[0x800], s_vf_prog[NV2A_GPU_PROGRAM_SLOTS][4];
static float s_vf_consts[NV2A_GPU_CONSTANTS][4];

static int same_diag_off(void)
{
    /* Diagnoses that look at or alter single draws need every draw. */
    /* The flight recorder (incidents) is not one: be_draw_same records its
     * draws too. With it here the fast path never ran in a normal session,
     * where troubleshooting capture is on. */
    return s_trace_left > 0 || s_mid_dir || s_mid_src || s_probe_left > 0;
}

/* verify: did anything but geometry change since the last full draw? The
 * ranges compared are those the executor's state_method counts. */
static int same_verify(const Nv2aGpuDraw *d, int note)
{
    static const uint16_t r[][2] = {
        { 0x0000, 0x0100 }, { 0x0140, 0x0B00 }, { 0x0C00, 0x1500 }, { 0x1700, 0x1720 },
        { 0x1760, 0x17C8 }, { 0x17CC, 0x17D0 }, { 0x17D4, 0x17FC }, { 0x181C, 0x1880 },
        { 0x1B00, 0x1D6C }, { 0x1D74, 0x1E9C }, { 0x1EA0, 0x1EA4 }, { 0x1EA8, 0x2000 }
    };
    int i, bad = 0;
    for (i = 0; i < (int)(sizeof r / sizeof r[0]); i++) {
        size_t w0 = r[i][0] / 4u, n = (size_t)(r[i][1] - r[i][0]) / 4u;
        if (note && memcmp(&s_vf_regs[w0], &d->regs[w0], n * 4u)) {
            static int shown;
            if (shown++ < 16) {
                size_t k;
                for (k = w0; k < w0 + n && s_vf_regs[k] == d->regs[k]; k++)
                    ;
                fprintf(stderr, "  [NV2A-D3D11] same-state verify: method %04X changed %08X -> %08X"
                                " under one state_gen\n", (unsigned)(k * 4), s_vf_regs[k], d->regs[k]);
            }
            bad = 1;
        }
        memcpy(&s_vf_regs[w0], &d->regs[w0], n * 4u);
    }
    if (note && (memcmp(s_vf_consts, d->xf.constants, sizeof s_vf_consts)
                 || memcmp(s_vf_prog, d->xf.program, sizeof s_vf_prog)))
        bad = 1;
    memcpy(s_vf_consts, d->xf.constants, sizeof s_vf_consts);
    memcpy(s_vf_prog, d->xf.program, sizeof s_vf_prog);
    return bad;
}

static void be_draw_same(const Nv2aGpuDraw *d)
{
    Target *c = s_same_c;
    uint32_t nidx = 0;

    if (!upload_geometry(d, &nidx)) {
        if (nidx) s_dropped++;
        return;
    }
    if (s_self)
        self_copy(d, c, s_self);        /* the copy the stages have bound */
    PROF(PROF_GEOM);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, s_draw_topo);
    if (!bind_vertices())
        return;
    if (s_draw_indexed) {
        /* The place in the buffer as the first index, not as the binding's
         * offset: the binding then stays the same from draw to draw and the
         * state filter drops it (it was sent for every draw). */
        ID3D11DeviceContext_IASetIndexBuffer(s_ctx, s_draw_ib, s_draw_ib_fmt, 0);
        ID3D11DeviceContext_DrawIndexed(s_ctx, nidx, s_draw_ib_first, 0);
    } else {
        ID3D11DeviceContext_Draw(s_ctx, nidx, 0);
    }
    s_draws++;
    s_lists.st.same++;
    if (s_past_on > 0) {
        /* The flight recorder: the full draw before this one with this
         * draw's geometry (all else is the same state by definition). */
        DrawRec *prev = &s_drec[(s_drec_pos + DREC_MAX - 1) % DREC_MAX];
        DrawRec *e = &s_drec[s_drec_pos];
        s_drec_pos = (s_drec_pos + 1) % DREC_MAX;
        if (e != prev)
            *e = *prev;
        e->frame = s_frame; e->target = c->va; e->prim = (uint8_t)d->primitive;
        e->nidx = nidx; e->verts = d->vertex_count;
        e->va0 = d->attr[0].guest_va;
        e->span0 = d->attr[0].span;
        e->box = 0;
    }
    if (s_prof_on) {
        PROF(PROF_DRAW);
        if (stats_on())
            bk_note(d, c);
    }
    if (c->draws_frame != s_frame) { c->draws_frame = s_frame; c->draws = 0; }
    c->draws++;
    c->dirty = 1;
    if (stats_on())
        c->unread++;
}

/* Spike diagnosis (RECOMP_NV2A_D3D11_SPIKES): what a draw made for the first
 * time, from counters before and after it. A one-frame hitch on the GPU
 * timeline or in be_draw that sits on such a draw is a creation or a driver
 * compile at first use; one spread over plain draws is work. */
enum { EV_RC_LOAD = 1, EV_RC_QUEUED = 2, EV_RC_FIRST = 4, EV_VS = 8, EV_STATE = 16,
       EV_TEX = 32, EV_TARGET = 64 };
typedef struct { uint32_t rcn, rcl, rcf, vs, st, tex, tgt; } EvSnap;
static uint32_t s_dw_since, s_dw_force;
static double s_slow_ms;               /* the flip's slowest draw on the CPU */
static double s_slow_prof[PROF_N];     /* and its steps (PROF_*) */
static uint32_t s_slow_draw, s_slow_ev;

static void ev_snap(EvSnap *e)
{
    e->rcn = s_rcp_n; e->rcl = s_rc_loaded; e->rcf = s_rc_first;
    e->vs = s_st.vs_compiled + (uint32_t)s_vsw_done;
    e->st = (uint32_t)(s_nblend + s_ndss + s_nrast + s_nsamp);
    e->tex = s_st.tex_decoded + s_st.tex_bc;
    e->tgt = s_st.tgt_new[0] + s_st.tgt_new[1];
}

static uint32_t ev_since(const EvSnap *a)
{
    EvSnap b;
    uint32_t ev = 0;
    ev_snap(&b);
    if (b.rcl != a->rcl) ev |= EV_RC_LOAD;
    if (b.rcn - a->rcn > b.rcl - a->rcl) ev |= EV_RC_QUEUED;
    if (b.rcf != a->rcf) ev |= EV_RC_FIRST;
    if (b.vs != a->vs) ev |= EV_VS;
    if (b.st != a->st) ev |= EV_STATE;
    if (b.tex != a->tex) ev |= EV_TEX;
    if (b.tgt != a->tgt) ev |= EV_TARGET;
    return ev;
}

static void dw_ev_str(uint32_t ev, char *b, size_t n)
{
    static const char *names[] = { "program from disk cache", "program queued",
                                   "first draw with a compiled program", "vertex program",
                                   "state object", "texture", "target" };
    size_t at = 0;
    int i, any = 0;
    b[0] = 0;
    for (i = 0; i < 7 && at + 4 < n; i++)
        if (ev & (1u << i)) {
            int w = snprintf(b + at, n - at, "%s%s", any ? ", " : " (", names[i]);
            if (w < 0 || (size_t)w >= n - at) break;
            at += (size_t)w;
            any = 1;
        }
    if (any && at + 2 <= n) { b[at++] = ')'; b[at] = 0; }
}

/* A timestamp before this draw when the window is full or the last draw
 * made something (so that draw ends its own window). */
static void dw_note_before(void)
{
    uint32_t i = s_ft_cur % FRAME_TIMER_N, n;
    D3D11_QUERY_DESC qd;

    if (s_ft[i].open != 1 || s_ft[i].ndw >= DW_MAX
        || (s_ft[i].ndw && !s_dw_force && s_dw_since < DW_STEP))
        return;
    n = s_ft[i].ndw;
    if (!s_ft[i].dw[n]) {
        ZeroMemory(&qd, sizeof qd);
        qd.Query = D3D11_QUERY_TIMESTAMP;
        if (FAILED(ID3D11Device_CreateQuery(s_dev, &qd, &s_ft[i].dw[n])))
            return;
    }
    if (n && s_ft[i].dws[n - 1])
        ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_ft[i].dws[n - 1]);
    if (!s_ft[i].dws[n]) {
        ZeroMemory(&qd, sizeof qd);
        qd.Query = D3D11_QUERY_PIPELINE_STATISTICS;
        if (FAILED(ID3D11Device_CreateQuery(s_dev, &qd, &s_ft[i].dws[n])))
            s_ft[i].dws[n] = NULL;
    }
    ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_ft[i].dw[n]);
    if (s_ft[i].dws[n])
        ID3D11DeviceContext_Begin(s_ctx, (ID3D11Asynchronous *)s_ft[i].dws[n]);
    s_ft[i].dw_draw[n] = s_st.draws - s_ft[i].draw0;
    s_ft[i].dw_ev[n] = 0;
    s_ft[i].ndw = n + 1;
    s_dw_since = 0;
    s_dw_force = 0;
}

static void be_draw_body(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d);
static void be_draw_inner(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d);

static void be_draw(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d)
{
    EvSnap e0;
    uint32_t ev, i, at;
    double t0, p0[PROF_N];

    if (s_spike_on != 1) {
        be_draw_inner(s, d);
        return;
    }
    dw_note_before();
    i = s_ft_cur % FRAME_TIMER_N;
    at = s_st.draws - s_ft[i].draw0;
    if (at < DW_DRAWS) {
        s_ft[i].rec[at].prim = d->primitive;
        s_ft[i].rec[at].idx = d->index_count;
        s_ft[i].rec[at].verts = d->vertex_count;
        s_ft[i].rec[at].tex0 = d->tex[0].enabled ? d->tex[0].offset : 0;
        s_ft[i].rec[at].tex0wh = d->tex[0].width << 16 | (d->tex[0].height & 0xFFFF);
        s_ft[i].rec[at].blend = d->state ? (d->state->blend_enable ? 0x80000000u : 0)
                                           | (d->state->blend_src & 0xFFFF) << 15
                                           | (d->state->blend_dst & 0x7FFF) : 0;
    }
    ev_snap(&e0);
    memcpy(p0, s_prof, sizeof p0);
    t0 = qpc_ms();
    s_draw_timed = 1;
    be_draw_inner(s, d);
    s_draw_timed = 0;
    t0 = qpc_ms() - t0;
    if (s_time_on && !s_prof_on)
        s_st.draw_ms += t0;             /* be_draw_inner left it to this clock */
    ev = ev_since(&e0);
    i = s_ft_cur % FRAME_TIMER_N;
    if (ev) {
        if (s_ft[i].open == 1 && s_ft[i].ndw)
            s_ft[i].dw_ev[s_ft[i].ndw - 1] |= ev;
        s_dw_force = 1;
    }
    s_dw_since++;
    if (t0 > s_slow_ms) {
        s_slow_ms = t0;
        s_slow_draw = at;
        s_slow_ev = ev;
        for (i = 0; i < PROF_N; i++)
            s_slow_prof[i] = s_prof[i] - p0[i];
    }
}

static void be_draw_inner(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d)
{
    /* draw_ms feeds the always-on [PERF] and [SPIKE] lines. */
    double t0;
    int same, own;
    /* The steps of each draw (PROF_*): nine more clock reads a draw, 7% of
     * the submit thread with the spike log on. The spike log keeps each
     * draw's total (the slowest draw of a long frame); its steps only with
     * RECOMP_NV2A_D3D11_SPIKE_STEPS=1, or with the stats. */
    if (s_spike_steps < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D11_SPIKE_STEPS");
        s_spike_steps = e && e[0] == '1';
    }
    s_prof_on = stats_on() || (s_spike_on == 1 && s_spike_steps);
    /* draw_ms (the [PERF] line's be_draw): two clock reads a draw, ~5% of
     * the submit thread in a race. Only while someone reads it: the
     * graphics lines of the run log, or the spike and stats diagnoses. */
    s_time_on = s_prof_on || recomp_log_on(RECOMP_LOG_GRAPHICS);
    own = s_time_on && (s_prof_on || !s_draw_timed);
    t0 = own ? qpc_ms() : 0.0;
    s_prof_t = t0;
    if (s_same_mode < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D11_SAME_STATE");
        s_same_mode = !e ? 1 : strcmp(e, "verify") == 0 ? 2 : atoi(e) != 0;
        if (getenv("RECOMP_NV2A_D3D11_PROBE_TEX") || getenv("RECOMP_NV2A_D3D11_SKIP_TEX"))
            s_same_mode = 0;
    }
    same = s_same_mode && s_same_ok && d->state_gen && d->state_gen == s_same_gen
           && d->xf.mode == NV2A_GPU_XF_PROGRAM && !d->xf.program_writes_constants
           && d->regs && d->xf.constants && d->xf.program
           && !memcmp(s, &s_same_surf, sizeof *s) && !same_diag_off();
    if (s_same_mode == 2 && d->regs && d->xf.constants && d->xf.program) {
        if (same_verify(d, same) && same)
            s_same_bad++;
        if (same)
            s_same_hits++;
        same = 0;
    }
    if (same) {
        s_same_hits++;
        be_draw_same(d);
    } else {
        s_same_ok = 0;
        be_draw_body(s, d);
        if (s_same_ok) {
            s_same_gen = d->state_gen;
            s_same_surf = *s;
        }
    }
    if (own)
        s_st.draw_ms += qpc_ms() - t0;
}

static void be_draw_body(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d)
{
    ID3D11VertexShader *vs;
    ID3D11ShaderResourceView *srv = NULL;
    ID3D11SamplerState *smp = NULL;
    ID3D11Buffer *cbs[4];
    CbPix pc;
    Target *c, *dt;
    uint32_t nidx = 0, clip[4];
    int framebuffer;

    if (!ready())
        return;
    if (s_mid_src)
        mid_take();
    s_draw_rt = 0;
    s_draw_rt1 = 0;
    s_tt_last = NULL;
    s_drec_cur = NULL;
    s_rc_pending = 0;
    if (d->xf.mode == NV2A_GPU_XF_PROGRAM) {
        vs = program_get(&d->xf);
        if (!vs) {
            s_dropped++;
            return;
        }
        /* 3 KB a draw, and a title sets most of them once a frame: sent
         * only when different from what the buffer holds. */
        int same_gen = s_consts_have && d->xf.constants_gen_ok && s_consts_gen_ok
                       && d->xf.constants_gen == s_consts_gen;
        if (same_gen && s_same_mode == 2
                && memcmp(s_consts_last, d->xf.constants, sizeof s_consts_last))
            s_consts_gen_bad++;        /* verify: a generation that missed a change */
        if (!same_gen && (!s_consts_have
                          || memcmp(s_consts_last, d->xf.constants, sizeof s_consts_last))) {
            memcpy(s_consts_last, d->xf.constants, sizeof s_consts_last);
            s_consts_have = 1;
            upload(s_cb_consts, d->xf.constants, 192 * 16);
            s_st.const_up++;
        }
        s_consts_gen = d->xf.constants_gen;
        s_consts_gen_ok = d->xf.constants_gen_ok;
    } else {
        vs = s_vs_ffp;
        ffp_constants(d);
    }
    PROF(PROF_XF);
    if (!bind_targets(s, &c, &dt) || !draw_state(d->state, s))
        return;
    PROF(PROF_STATE);
    if (!nv2a_gpu_surface_scissor(s, clip))
        return;
    if (clip[2] > c->w) clip[2] = c->w;
    if (clip[3] > c->h) clip[3] = c->h;
    if (clip[0] >= clip[2] || clip[1] >= clip[3])
        return;
    if (!upload_geometry(d, &nidx)) {
        if (nidx) s_dropped++;
        return;
    }
    PROF(PROF_GEOM);
    frame_constants(s, c);
    PROF(PROF_FRAME);
    /* The frame after a dump: the textures of the scene and the HUD over it,
     * whether or not the draw trace still runs. */
    if (s_mid_dir && c->w >= 640)
        dump_draw_textures(d);
    if (s_past_on > 0) {
        /* The flight recorder: every draw of the last frames, in brief. */
        const Nv2aRenderState *r = d->state;
        DrawRec *e = &s_drec[s_drec_pos];
        uint32_t k;
        s_drec_pos = (s_drec_pos + 1) % DREC_MAX;
        e->frame = s_frame; e->target = c->va; e->prim = (uint8_t)d->primitive;
        e->nidx = nidx; e->verts = d->vertex_count; e->xf = (uint8_t)d->xf.mode;
        e->vp = d->xf.program_start;
        for (k = 0; k < 4; k++) {
            e->tex[k] = d->tex[k].valid ? d->tex[k].offset : 0;
            e->fmt[k] = d->tex[k].valid ? (uint8_t)d->tex[k].color : 0xFF;
        }
        e->state = (r->depth_test_enable ? 1u : 0u) | (r->depth_write ? 2u : 0u)
                 | (r->cull_enable ? 4u : 0u) | (r->blend_enable ? 8u : 0u)
                 | (r->alpha_test_enable ? 16u : 0u) | (r->stencil_enable ? 32u : 0u);
        e->blend = (r->blend_src & 0xFFFF) << 16 | (r->blend_dst & 0xFFFF);
        e->cmask = r->color_mask;
        e->sp = d->combiner ? d->combiner->stage_program : 0;
        e->box = 0;
        e->va0 = d->attr[0].guest_va;
        e->span0 = d->attr[0].span;
        e->stride0 = d->attr[0].stride;
        {
            size_t pa, pb, po;
            e->moff0 = d->attr[0].guest_va && d->attr[0].data && s_mirror_state == 1
                       && guest_dirty_page_range(d->attr[0].data, 1, &pa, &pb, &po) ? 1 : -1;
        }
        s_drec_cur = e;
    }
    if (s_trace_left > 0) {
        /* The frame after a dump, draw by draw: what reaches D3D11. */
        const Nv2aRenderState *r = d->state;
        s_trace_left--;
        fprintf(stderr, "  [D3D11-DRAW] f%u tgt %08X %ux%u aa %ux%u clip %u,%u %ux%u xf %u prim %u "
                        "idx %u tex %u | depth %u/%03X/w%u cull %u cmask %08X blend %u %X/%X "
                        "atest %u | zeta %u %08X | stencil %u f%03X ref %u m%02X w%02X "
                        "op %X/%X/%X | rc %u stages %u sp %05X fmt %02X/%02X/%02X/%02X cube %u%u%u%u\n",
                s_frame, c->va, c->w, c->h, s->aa_sx, s->aa_sy, s->clip_x, s->clip_y,
                s->clip_w, s->clip_h, d->xf.mode, d->primitive, nidx, d->textured,
                r->depth_test_enable, r->depth_func, r->depth_write, r->cull_enable,
                r->color_mask, r->blend_enable, r->blend_src, r->blend_dst,
                r->alpha_test_enable, s->zeta_format, s->zeta_va,
                r->stencil_enable, r->stencil_func, r->stencil_ref, r->stencil_func_mask,
                r->stencil_write_mask, r->stencil_fail, r->stencil_zfail, r->stencil_zpass,
                d->combiner_active, d->combiner ? d->combiner->control & 0xFF : 0,
                d->combiner ? d->combiner->stage_program : 0,
                d->tex[0].valid ? d->tex[0].color : 0xFF, d->tex[1].valid ? d->tex[1].color : 0xFF,
                d->tex[2].valid ? d->tex[2].color : 0xFF, d->tex[3].valid ? d->tex[3].color : 0xFF,
                d->tex[0].cube, d->tex[1].cube, d->tex[2].cube, d->tex[3].cube);
        if (s->win_set)
            fprintf(stderr, "  [D3D11-DRAW]   window clip %u,%u-%u,%u\n",
                    s->win_x0, s->win_y0, s->win_x1, s->win_y1);
        if (r->poly_offset_fill)
            fprintf(stderr, "  [D3D11-DRAW]   polygon offset factor %g units %g%s\n",
                    r->poly_offset_factor, r->poly_offset_units, s_wdepth ? " (w)" : "");
        fprintf(stderr, "  [D3D11-DRAW]   cull face %X front %X shadow func %u\n",
                r->cull_face, r->front_face, d->regs[0x1E6C / 4]);
        fprintf(stderr, "  [D3D11-DRAW]   tex %08X %08X %08X %08X\n",
                d->tex[0].valid ? d->tex[0].offset : 0, d->tex[1].valid ? d->tex[1].offset : 0,
                d->tex[2].valid ? d->tex[2].offset : 0, d->tex[3].valid ? d->tex[3].offset : 0);
        {
            uint32_t k;
            for (k = 0; k < 4; k++)
                if (d->tex[k].valid)
                    fprintf(stderr, "  [D3D11-DRAW]   st%u fmtword %08X ctl0 %08X ctl1 %08X -> %ux%u lv %u "
                                    "pitch %u bytes %u norm %u\n", k, d->tex[k].format_raw,
                            d->tex[k].control0, d->tex[k].control1, d->tex[k].width,
                            d->tex[k].height, d->tex[k].levels, d->tex[k].pitch, d->tex[k].bytes,
                            d->tex[k].normalized);
        }
    }
    {
        /* RECOMP_NV2A_D3D11_PROBE_TEX=<hex address> (diagnosis): in the frame
         * after a dump, probe up to 4 draws whose stage 0 samples that texture
         * instead of the first ones; RECOMP_NV2A_D3D11_SKIP_TEX=<hex> drops
         * every draw that samples it, to see what it paints. "blend" instead
         * of an address matches blended draws that do not write
         * depth (particles), whose textures move between runs; "blend:P:W"
         * narrows that to primitive P and target width W (0 = any). */
        static int init;
        static uint32_t probe_tex, skip_tex, probe_tex_left = 4, want_prim, want_w;
        const Nv2aRenderState *r = d->state;
        int particle = r->blend_enable && !r->depth_write
                       && (!want_prim || d->primitive == want_prim) && (!want_w || c->w == want_w);
        if (!init) {
            const char *e = getenv("RECOMP_NV2A_D3D11_PROBE_TEX"), *k = getenv("RECOMP_NV2A_D3D11_SKIP_TEX");
            probe_tex = e ? (strncmp(e, "blend", 5) ? (uint32_t)strtoul(e, NULL, 16) : 1u) : 0;
            skip_tex = k ? (strncmp(k, "blend", 5) ? (uint32_t)strtoul(k, NULL, 16) : 1u) : 0;
            e = probe_tex == 1u ? e : skip_tex == 1u ? k : NULL;
            if (e && e[5] == ':') {
                want_prim = (uint32_t)strtoul(e + 6, (char **)&e, 10);
                if (*e == ':')
                    want_w = (uint32_t)strtoul(e + 1, NULL, 10);
            }
            init = 1;
            particle = r->blend_enable && !r->depth_write
                       && (!want_prim || d->primitive == want_prim) && (!want_w || c->w == want_w);
        }
#define TEX_MATCH(v) ((v) == 1u ? particle : d->tex[0].valid \
                      && (d->tex[0].offset | 0x80000000u) == ((v) | 0x80000000u))
        if (skip_tex && TEX_MATCH(skip_tex))
            return;
        if (probe_tex && s_trace_left > 0 && probe_tex_left && d->xf.mode == NV2A_GPU_XF_PROGRAM
            && TEX_MATCH(probe_tex)) {
            probe_tex_left--;
            fprintf(stderr, "  [D3D11-PROBE] draw sampling %08X (stage 0 %08X %ux%u fmt %02X)\n", probe_tex,
                    d->tex[0].offset, d->tex[0].width, d->tex[0].height, d->tex[0].color);
            probe_program(d);
            if (!bind_targets(s, &c, &dt) || !draw_state(d->state, s))
                return;
        }
        if (probe_tex)
            s_probe_left = 0;
#undef TEX_MATCH
    }
    if (s_probe_left > 0 && d->xf.mode == NV2A_GPU_XF_PROGRAM && c->w >= 1280) {
        s_probe_left--;
        probe_program(d);
        if (!bind_targets(s, &c, &dt) || !draw_state(d->state, s))
            return;
    }
    if (d->state->depth_test_enable && d->regs) {
        float cmin, cmax;
        memcpy(&cmin, &d->regs[0x0394 / 4], 4);
        memcpy(&cmax, &d->regs[0x0398 / 4], 4);
        s_zdiag_fmt[s->zeta_format & 3]++;
        s_zdiag_min = cmin; s_zdiag_max = cmax;
    }

    PROF(PROF_DIAG);
    /* Not before here: a cube map is filled once a frame, and a draw that is
     * left out must not do it before the title has drawn all its faces. */
    if (cubes_ready(d) && (!bind_targets(s, &c, &dt) || !draw_state(d->state, s)))
        return;
    memset(&pc, 0, sizeof pc);
    /* Only screen-sized linear surfaces can be the back buffer: a title also
     * renders reflections and shadow maps (swizzled or small) after its HUD,
     * for the next frame. */
    framebuffer = !s->swizzled && c->w >= 640 && c->h >= 448;
    if (framebuffer) {
        s_last_va = c->va; s_last_w = c->w; s_last_h = c->h;
    }
    s_draw_fb = framebuffer;
    s_self = self_stages(d, c);
    if (s_self && !self_copy(d, c, s_self))
        s_self = 0;
    if (!d->textured || (d->tex[0].cube && rc_runs(d) && rc_cube_stage(d, 0))) {
        /* no image, or a cube map, which rc_setup binds */
    } else if ((srv = target_texture(&d->tex[0], c, pc.tscale)) != NULL) {
        s_draw_rt = 1;
        post_note(0);
        smp = sampler_for(&d->tex[0], 0);
    } else if (d->tex[0].depth <= 1 && (srv = texture_get(&d->tex[0])) != NULL) {
        smp = sampler_for(&d->tex[0], s_tex_rshift);
        /* Linear textures are addressed in texels, the others in [0,1]. */
        pc.tscale[0] = d->tex[0].normalized ? 1.0f : 1.0f / (float)d->tex[0].width;
        pc.tscale[1] = d->tex[0].normalized ? 1.0f : 1.0f / (float)d->tex[0].height;
    }
    pc.alpha[0] = d->state->alpha_test_enable;
    pc.alpha[1] = d->state->alpha_func;
    pc.alpha[2] = d->state->alpha_ref & 0xFF;
    {
        static int opaque = -1;
        if (opaque < 0) {
            const char *o = getenv("RECOMP_NV2A_D3D11_OPAQUE");
            opaque = !o ? 0 : strcmp(o, "flat") == 0 ? 2 : strcmp(o, "depth") == 0 ? 3
                   : strcmp(o, "flat3d") == 0 ? 4 : 1;
        }
        /* flat3d: magenta only where the title tests depth (3D), so 2D menus
         * stay readable while the scene's coverage shows. */
        pc.alpha[3] = opaque == 4 ? (d->state->depth_test_enable ? 2u : 0u) : (uint32_t)opaque;
    }
    upload(s_cb_pix, &pc, sizeof pc);
    PROF(PROF_TEX);

    set_scissor_guest(clip[0], clip[1], clip[2], clip[3]);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, s_draw_topo);
    if (!bind_vertices())
        return;
    if (s_draw_indexed)
        ID3D11DeviceContext_IASetIndexBuffer(s_ctx, s_draw_ib, s_draw_ib_fmt, 0);
    cbs[0] = s_cb_frame; cbs[1] = s_cb_consts; cbs[2] = s_cb_ffp; cbs[3] = s_cb_pix;
    ID3D11DeviceContext_VSSetShader(s_ctx, vs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 4, cbs);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 4, cbs);
    PROF(PROF_BIND);
    /* The combiner path first: when it runs it binds its own pixel shader,
     * textures 0-11 and samplers 0-3, so the phase A ones are bound only
     * without it. Bound both ways, the two pixel shaders took turns on every
     * draw and the state filter could drop neither. */
    if (!rc_setup(d, c, srv, smp, pc.tscale)) {
        ID3D11DeviceContext_PSSetShader(s_ctx, srv ? (s_wdepth ? s_ps_tex_w : s_ps_tex)
                                                  : (s_wdepth ? s_ps_plain_w : s_ps_plain), NULL, 0);
        if (srv) {
            ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &srv);
            ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 1, &smp);
        }
    }
    if (s_drec_cur) {
        /* RECOMP_NV2A_D3D11_DREC_ALL=<n> (diagnosis, costly): every draw of at
         * least n vertices (1: all) gets its output range too (drec_alloc). */
        static int t1 = -1;             /* RECOMP_NV2A_D3D11_DREC_T1: diagnosis */
        if (t1 < 0)
            t1 = getenv("RECOMP_NV2A_D3D11_DREC_T1") != NULL;
        if (s_draw_rt)
            drec_box(s_drec_cur, d, 1, 0);
        else if (t1 && s_draw_rt1)
            drec_box(s_drec_cur, d, 1, 1);  /* texture 1's coordinates in the box */
        else if (s_drec_all > 0 && d->vertex_count >= (uint32_t)s_drec_all)
            drec_box(s_drec_cur, d, 0, 0);
        s_drec_cur = NULL;
    }
    if (s_rc_pending) {
        cubes_unread();
        return;                 /* its combiner program is being compiled */
    }
    PROF(PROF_RC);
    if (s_draw_indexed)
        ID3D11DeviceContext_DrawIndexed(s_ctx, nidx, s_draw_ib_first, 0);  /* see be_draw_same */
    else
        ID3D11DeviceContext_Draw(s_ctx, nidx, 0);
    s_draws++;
    s_same_ok = 1;
    s_same_c = c;
    if (s_prof_on) {
        PROF(PROF_DRAW);
        if (stats_on())
            bk_note(d, c);
    }
    if (c->draws_frame != s_frame) { c->draws_frame = s_frame; c->draws = 0; }
    c->draws++;
    c->dirty = 1;
    if (stats_on())
        c->unread++;
    if (s_past_on > 0 && (mid_fb() ? c->w == 640 && c->h == 480 : c->w >= 1280)
        && mid_due(c->draws)) {
        /* RECOMP_NV2A_D3D11_MID_TEX=1 (diagnosis): the surface the draw
         * read (its last GPU-drawn texture) instead of the scene. */
        static int tex = -1;
        if (tex < 0)
            tex = getenv("RECOMP_NV2A_D3D11_MID_TEX") != NULL;
        s_mid_src = tex ? s_tt_last : c;
    }
    if (s_mid_dir && s_frame != s_mid_frame)
        s_mid_dir = NULL;                   /* one frame only */
    if (s_mid_dir && c->w >= 1280 && (c->draws == 1 || c->draws % 100 == 0)) {
        /* The scene surface part-way through the frame after a dump, every
         * 100 draws: which stretch of the frame brings a glitch in, and does
         * it hold pixels that are gone by the flip? */
        char path[600];
        uint32_t lit;
        snprintf(path, sizeof path, "%s\\mid_f%u_%08X_after%u.bmp", s_mid_dir, s_frame,
                 c->va, c->draws);
        lit = write_target_bmp(c, path);
        fprintf(stderr, "  [D3D11-MID] f%u %08X after %u draws: %u lit pixels\n",
                s_frame, c->va, c->draws, lit);
    }
}

/* A colour target at the guest's size: itself at scale 1, else filtered
 * down into a scratch texture (dumps, write-back, the window fallback). */
static ID3D11Resource *guest_size_copy(Target *t)
{
    static ID3D11Texture2D *g;
    static ID3D11RenderTargetView *g_rtv;
    static uint32_t gw, gh;

    if (t->pw == t->w && t->ph == t->h)
        return (ID3D11Resource *)t->tex;
    if (!t->srv && FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)t->tex,
                                                                NULL, &t->srv)))
        return NULL;
    if (!g || gw < t->w || gh < t->h) {
        D3D11_TEXTURE2D_DESC td;
        if (g_rtv) ID3D11RenderTargetView_Release(g_rtv);
        if (g) ID3D11Texture2D_Release(g);
        g = NULL; g_rtv = NULL;
        ZeroMemory(&td, sizeof td);
        td.Width = t->w > gw ? t->w : gw; td.Height = t->h > gh ? t->h : gh;
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &g))
            || FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)g, NULL, &g_rtv)))
            return NULL;
        gw = td.Width; gh = td.Height;
    }
    blit(t->srv, g_rtv, 0.0f, 0.0f, (float)t->w, (float)t->h);
    return (ID3D11Resource *)g;
}

int nv2a_d3d11_read_surface(uint32_t color_va, uint32_t x, uint32_t y,
                            uint32_t w, uint32_t h, uint32_t *argb)
{
    ID3D11Resource *src;
    static ID3D11Texture2D *staging;
    static uint32_t sw, sh;
    D3D11_MAPPED_SUBRESOURCE m;
    D3D11_BOX box;
    Target *t = NULL;
    uint32_t r;
    int i;

    if (!s_dev)
        return 0;
    s_same_ok = 0;
    for (i = 0; i < MAX_TARGETS; i++)
        if (s_color[i].tex && s_color[i].va == color_va) { t = &s_color[i]; break; }
    if (!t || !w || !h || x + w > t->w || y + h > t->h)
        return 0;
    if (!staging || sw < w || sh < h) {
        D3D11_TEXTURE2D_DESC td;
        if (staging) ID3D11Texture2D_Release(staging);
        staging = NULL;
        ZeroMemory(&td, sizeof td);
        td.Width = w > sw ? w : sw; td.Height = h > sh ? h : sh;
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &staging)))
            return 0;
        sw = td.Width; sh = td.Height;
    }
    if ((src = guest_size_copy(t)) == NULL)
        return 0;
    box.left = x; box.top = y; box.front = 0;
    box.right = x + w; box.bottom = y + h; box.back = 1;
    ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)staging, 0, 0, 0, 0,
                                              src, 0, &box);
    if (FAILED(map_timed(s_ctx, (ID3D11Resource *)staging, 0,
                                       D3D11_MAP_READ, 0, &m)))
        return 0;
    for (r = 0; r < h; r++)
        memcpy(argb + (size_t)r * w, (const uint8_t *)m.pData + (size_t)r * m.RowPitch,
               (size_t)w * 4);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)staging, 0);
    return 1;
}

/* RECOMP_NV2A_D3D11_DUMP=<dir>: when <dir>\now exists at a flip, write every
 * colour target drawn into during the last frame as <dir>\f<flip>_<va>_<w>x<h>.bmp
 * (alpha dropped), mark the front surface in the name, and delete the
 * trigger. What the GPU holds, which guest memory does not. */
static volatile HWND s_present_hwnd;   /* the window presented to (nv2a_d3d11_set_window) */

/* The incident collector (recomp_incident.h), on the thread that raised it:
 * at the next flip, the last presented frames (past_write) and the targets
 * (nothing, if the device is lost or the flips have stopped). */
static void gpu_incident(const char *dir, const char *reason)
{
    (void)reason;
    snprintf(s_dump_dir, sizeof s_dump_dir, "%s", dir);
    InterlockedExchange(&s_dump_now, 1);
}

static void dump_targets(const Nv2aGpuSurface *front)
{
    static const char *env = (const char *)-1;
    const char *dir;
    char path[600];
    int i;

    if (env == (const char *)-1) {
        env = getenv("RECOMP_NV2A_D3D11_DUMP");
        if (env && *env)
            CreateDirectoryA(env, NULL);
        else
            env = NULL;
    }
    if (InterlockedExchange(&s_dump_now, 0)) {
        dir = s_dump_dir;
        past_write(dir);
    } else {
        /* F10 in the game's window dumps too (F11 and F12 are taken): a glitch seen on screen is
         * gone by the time a trigger file can be made. */
        static SHORT f10_prev, f9_prev;
        SHORT f10 = (SHORT)(GetAsyncKeyState(VK_F10) & 0x8000);
        SHORT f9 = (SHORT)(GetAsyncKeyState(VK_F9) & 0x8000);
        int focus = s_present_hwnd && GetForegroundWindow() == s_present_hwnd;
        int key = f10 && !f10_prev && focus;
        f10_prev = f10;
        /* F9 (diagnosis): shadow-map lookups all lit, and back -- to tell
         * on screen whether a dark artefact is a shadow. */
        if (f9 && !f9_prev && focus) {
            s_shadow_off = !s_shadow_off;
            fprintf(stderr, "  [NV2A-D3D11] F9: shadows %s\n", s_shadow_off ? "OFF" : "on");
        }
        f9_prev = f9;
        /* With incidents on, F10 is one: the last presented frames (what was
         * on screen when the key went down, past_write) and this dump, in its
         * folder beside the other collectors' parts. Without, F10 records the
         * next 30 frames (capture_frames), then asks for this dump
         * (s_dump_now): the dump's files stall the game for seconds and
         * would break the sequence. */
        if (key && !s_capture_left) {
            if (xbox_IncidentOn()) {
                xbox_Incident("f10");
            } else if (env) {
                snprintf(s_capture_dir, sizeof s_capture_dir, "%s", env);
                s_capture_left = 30;
                s_capture_then_dump = 1;
            }
            return;
        }
        if (!env)
            return;
        dir = env;
        /* The trigger file is looked for four times a second, not at every
         * flip: a file system query per frame showed in the profile. */
        static ULONGLONG file_next;
        ULONGLONG now = GetTickCount64();
        if (!key && now < file_next)
            return;
        if (!key)
            file_next = now + 250;
        snprintf(path, sizeof path, "%s\\now", dir);
        if (!key && GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES)
            return;
        DeleteFileA(path);
    }
    s_trace_left = 1500;
    {
        /* RECOMP_NV2A_D3D11_TRACE_FRAMES=<n> (diagnosis): trace the draws of
         * the next n frames and record those frames (seq_*.bmp) into the same
         * folder, so a glitch that comes and goes between frames can be put
         * beside the draws of the very frame it shows in. */
        static int frames = -1;
        if (frames < 0) {
            const char *e = getenv("RECOMP_NV2A_D3D11_TRACE_FRAMES");
            frames = e ? atoi(e) : 0;
        }
        if (frames > 0) {
            s_trace_left = frames * 2000;
            snprintf(s_capture_dir, sizeof s_capture_dir, "%s", dir);
            s_capture_left = frames;
            s_capture_then_dump = 0;
        }
    }
    s_probe_left = 6;
    s_mid_dir = dir;
    s_mid_frame = s_frame;
    for (i = 0; i < MAX_TARGETS; i++) {
        Target *t = &s_color[i];

        if (!t->tex || t->last_used + 1 < s_frame)
            continue;
        snprintf(path, sizeof path, "%s\\f%u_%08X_%ux%u_d%u%s.bmp", dir, s_frame, t->va,
                 t->w, t->h, t->draws_frame + 1 == s_frame ? t->draws : 0,
                 t->va == (front->scanout_va ? front->scanout_va : front->color_va)
                     ? "_front" : "");
        write_target_bmp(t, path);
        if (s_scale > 1.0f && t->w >= 640) {
            snprintf(path, sizeof path, "%s\\f%u_%08X_full.bmp", dir, s_frame, t->va);
            write_target_full(t, path);
        }
    }
    fprintf(stderr, "  [NV2A-D3D11] dumped the targets of flip %u to %s (%u draws, %u dropped "
                    "so far)\n", s_frame, dir, s_draws, s_dropped);
}

/* One target as a 24-bit BMP; returns its pixels that are not black. */
/* 0xAARRGGBB pixels as a 24-bit BMP; `alpha` writes the alpha channel as grey. */
static void write_bmp(const char *path, const uint32_t *px, uint32_t w, uint32_t h, int alpha)
{
    uint8_t hdr[54] = { 'B', 'M' };
    uint32_t row = (w * 3 + 3) & ~3u, v, x, y;
    FILE *f;

    if (w > 4096 || !(f = fopen(path, "wb")))
        return;
    v = 54 + row * h; memcpy(hdr + 2, &v, 4);
    v = 54; memcpy(hdr + 10, &v, 4);
    v = 40; memcpy(hdr + 14, &v, 4);
    memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &h, 4);
    hdr[26] = 1; hdr[28] = 24;
    fwrite(hdr, 1, 54, f);
    for (y = h; y-- > 0;) {
        uint8_t line[3 * 4096 + 4] = { 0 };
        for (x = 0; x < w; x++) {
            uint32_t c = px[(size_t)y * w + x];
            if (alpha)
                line[x * 3] = line[x * 3 + 1] = line[x * 3 + 2] = (uint8_t)(c >> 24);
            else {
                line[x * 3] = (uint8_t)c; line[x * 3 + 1] = (uint8_t)(c >> 8);
                line[x * 3 + 2] = (uint8_t)(c >> 16);
            }
        }
        fwrite(line, 1, row, f);
    }
    fclose(f);
}

static uint32_t write_target_bmp(const Target *t, const char *path)
{
    uint32_t *px, y, lit = 0;

    px = (uint32_t *)malloc((size_t)t->w * t->h * 4);
    if (!px)
        return 0;
    if (!nv2a_d3d11_read_surface(t->va, 0, 0, t->w, t->h, px)) {
        free(px);
        return 0;
    }
    for (y = 0; y < t->w * t->h; y++)
        lit += (px[y] & 0x00FFFFFFu) != 0;
    write_bmp(path, px, t->w, t->h, 0);
    free(px);
    return lit;
}

/* The target at the internal resolution, as the window shows it before the
 * present's scaling: glitches finer than a guest pixel (cracks, slivers)
 * vanish in the guest-size copy. Averaged down by whole k x k blocks to at
 * most 2560 wide (write_bmp's limit is 4096). */
static void write_target_full(const Target *t, const char *path)
{
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE m;
    ID3D11Texture2D *st = NULL;
    uint32_t *px, k, ow, oh, x, y, i, j;

    if (!t->tex)
        return;
    ID3D11Texture2D_GetDesc(t->tex, &td);
    if (td.SampleDesc.Count != 1 || td.Format != DXGI_FORMAT_B8G8R8A8_UNORM)
        return;
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    td.MipLevels = 1;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &st)))
        return;
    ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)st, 0, 0, 0, 0,
                                              (ID3D11Resource *)t->tex, 0, NULL);
    k = (td.Width + 2559) / 2560;
    ow = td.Width / k;
    oh = td.Height / k;
    px = (uint32_t *)malloc((size_t)ow * oh * 4);
    if (px && SUCCEEDED(map_timed(s_ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) {
        for (y = 0; y < oh; y++)
            for (x = 0; x < ow; x++) {
                uint32_t s[4] = { 0, 0, 0, 0 };
                for (j = 0; j < k; j++) {
                    const uint32_t *row = (const uint32_t *)((const uint8_t *)m.pData
                                          + (size_t)(y * k + j) * m.RowPitch) + x * k;
                    for (i = 0; i < k; i++) {
                        s[0] += row[i] & 0xFF; s[1] += (row[i] >> 8) & 0xFF;
                        s[2] += (row[i] >> 16) & 0xFF; s[3] += row[i] >> 24;
                    }
                }
                px[(size_t)y * ow + x] = (s[0] / (k * k)) | (s[1] / (k * k)) << 8
                                       | (s[2] / (k * k)) << 16 | (s[3] / (k * k)) << 24;
            }
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)st, 0);
        write_bmp(path, px, ow, oh, 0);
    }
    free(px);
    ID3D11Texture2D_Release(st);
}

/* The frame after a dump: every distinct texture a scene draw samples, as
 * this back end decodes it (colour and alpha), named by address, format,
 * size and stage, up to 2000. */
static void dump_draw_textures(const Nv2aGpuDraw *d)
{
    static uint32_t seen[2000], nseen, frame;
    uint32_t st, i, *px;
    char path[600];

    if (!s_mid_dir)
        return;
    if (frame != s_frame) { frame = s_frame; nseen = 0; }
    for (st = 0; st < 4; st++) {
        const Nv2aGpuTexture *t = &d->tex[st];
        uint32_t key;
        if (!t->valid || !t->width || !t->height || t->width > 2048 || t->height > 2048)
            continue;
        key = t->offset ^ (t->color << 24);
        for (i = 0; i < nseen && seen[i] != key; i++)
            ;
        if (i < nseen || nseen >= 2000)
            continue;
        seen[nseen++] = key;
        /* A volume's slices are written one under the other. */
        px = (uint32_t *)malloc((size_t)t->width * t->height * (t->depth ? t->depth : 1) * 4);
        if (!px)
            continue;
        if (t->cube ? nv2a_gpu_decode_texture_face(t, 0, px) : nv2a_gpu_decode_texture(t, px)) {
            snprintf(path, sizeof path, "%s\\tex_%08X_fmt%02X_%ux%u_st%u%s%s.bmp", s_mid_dir,
                     t->offset, t->color, t->width, t->height, st, t->normalized ? "" : "_lin",
                     t->cube ? "_cube" : "");
            write_bmp(path, px, t->width, t->height * (t->depth ? t->depth : 1), 0);
            snprintf(path, sizeof path, "%s\\tex_%08X_fmt%02X_%ux%u_st%u%s%s_A.bmp", s_mid_dir,
                     t->offset, t->color, t->width, t->height, st, t->normalized ? "" : "_lin",
                     t->cube ? "_cube" : "");
            write_bmp(path, px, t->width, t->height * (t->depth ? t->depth : 1), 1);
            if (t->bytes && t->bytes <= (16u << 20)) {
                /* The guest bytes as they are, for decoding offline. */
                FILE *f;
                snprintf(path, sizeof path, "%s\\tex_%08X_fmt%02X_%ux%u_st%u_lv%u.bin", s_mid_dir,
                         t->offset, t->color, t->width, t->height, st, t->levels);
                if ((f = fopen(path, "wb")) != NULL) {
                    fwrite((const uint8_t *)xbox_GetMemoryOffset() + t->offset, 1, t->bytes, f);
                    fclose(f);
                }
            }
        }
        free(px);
    }
}

/* The window's copy of a finished frame, without stalling on the frame just
 * drawn: each flip copies the frame into one of READBACK_N staging textures,
 * after first reading the copy that slot holds, made READBACK_N flips ago (so
 * the window shows the frame that late). That read waits only when the GPU
 * is more than READBACK_N frames behind; reading this flip's copy at once
 * made every flip wait until the GPU had drawn the whole frame. Returns 1 and
 * the frame's size when one was read.
 * ponytail: still a CPU round trip; a swap chain on the window removes it. */
#define READBACK_N 3
static struct { ID3D11Texture2D *tex; uint32_t w, h, cw, ch, full; } s_rb[READBACK_N];
static uint32_t s_rb_next;

static int read_frame_async(uint32_t va, uint32_t w, uint32_t h, uint32_t **out,
                            size_t *out_n, uint32_t *ow, uint32_t *oh)
{
    D3D11_MAPPED_SUBRESOURCE m;
    D3D11_BOX box;
    Target *t = NULL;
    uint32_t r, slot = s_rb_next % READBACK_N;
    int i, got = 0;

    if (s_rb[slot].full) {
        HRESULT hr = map_timed(s_ctx, (ID3D11Resource *)s_rb[slot].tex, 0,
                                             D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
            s_st.rb_missed++;               /* the GPU is that far behind: wait */
            hr = map_timed(s_ctx, (ID3D11Resource *)s_rb[slot].tex, 0,
                                         D3D11_MAP_READ, 0, &m);
        }
        s_rb[slot].full = 0;
        if (SUCCEEDED(hr)) {
            uint32_t fw = s_rb[slot].w, fh = s_rb[slot].h;
            if ((size_t)fw * fh > *out_n) {
                free(*out);
                *out_n = 0;
                if ((*out = (uint32_t *)malloc((size_t)fw * fh * 4)) != NULL)
                    *out_n = (size_t)fw * fh;
            }
            if (*out_n >= (size_t)fw * fh) {
                for (r = 0; r < fh; r++)
                    memcpy(*out + (size_t)r * fw, (const uint8_t *)m.pData + (size_t)r * m.RowPitch,
                           (size_t)fw * 4);
                *ow = fw; *oh = fh;
                got = 1;
            }
            ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_rb[slot].tex, 0);
        }
    }
    for (i = 0; i < MAX_TARGETS; i++)
        if (s_color[i].tex && s_color[i].va == va) { t = &s_color[i]; break; }
    if (!t || !w || !h || w > t->w || h > t->h)
        return got;
    if (!s_rb[slot].tex || s_rb[slot].cw < w || s_rb[slot].ch < h) {
        D3D11_TEXTURE2D_DESC td;
        if (s_rb[slot].tex) ID3D11Texture2D_Release(s_rb[slot].tex);
        s_rb[slot].tex = NULL;
        ZeroMemory(&td, sizeof td);
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_rb[slot].tex)))
            return got;
        s_rb[slot].cw = w; s_rb[slot].ch = h;
    }
    box.left = 0; box.top = 0; box.front = 0;
    box.right = w; box.bottom = h; box.back = 1;
    {
        ID3D11Resource *src = guest_size_copy(t);
        if (!src)
            return got;
        ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)s_rb[slot].tex,
                                                  0, 0, 0, 0, src, 0, &box);
    }
    s_rb[slot].w = w; s_rb[slot].h = h; s_rb[slot].full = 1;
    s_rb_next++;
    /* Submit the frame and its copy now: queued, the copy would not be done
     * by the time it is read, however many flips later. */
    ID3D11DeviceContext_Flush(s_ctx);
    return got;
}

/* The frame on the window through a swap chain of this device: the front
 * target, at the internal resolution, filtered into the client area at the
 * guest frame's aspect (black bars), then Present. No readback, no GDI.
 * The window (fb_present.c) hands its handle over with
 * nv2a_d3d11_set_window and stops drawing while nv2a_d3d11_presenting().
 * RECOMP_NV2A_D3D11_PRESENT=0 keeps the old readback; RECOMP_NV2A_D3D11_VSYNC=0
 * presents without waiting for the display (the flip is already paced to
 * the guest's vblank). s_present_hwnd is declared above dump_targets. */
static IDXGISwapChain *s_chain;
static ID3D11RenderTargetView *s_chain_rtv;
static UINT s_chain_w, s_chain_h;
static int s_chain_failed;

void nv2a_d3d11_set_window(void *hwnd)
{
    s_present_hwnd = (HWND)hwnd;
}

int nv2a_d3d11_presenting(void)
{
    return s_chain != NULL;
}

/* ---- the video overlay (PVIDEO) -----------------------------------------
 *
 * Titles play movies through the NV2A's video overlay -- Bink's Xbox player
 * does: a YUY2 image in guest memory, scaled and placed over the scanout,
 * optionally only where the framebuffer holds the colour key. The window's
 * own path draws it on the CPU (fb_present.c fb_overlay, pvideo_scanout.h);
 * presenting through the swap chain skipped that path entirely, so movies
 * stayed black and no bank was ever handed back to the title. Here the bank
 * is uploaded as it is (YUY2 as RGBA texels: Y0 U Y1 V) and a pixel shader
 * does what pvideo_scanout does per pixel -- the same fixed-point stepping,
 * colour key and YUV conversion -- over the overlay's output rectangle. */
static const char s_ov_src[] =
    "Texture2D<float4> ov_yuy : register(t0);\n"
    "Texture2D<float4> ov_frame : register(t1);\n"
    "cbuffer Ov : register(b10) {\n"
    "    float4 ov_st;   /* start s, start t, ds/dx, dt/dy, in source pixels */\n"
    "    float4 ov_sz;   /* output width, height; input width, height */\n"
    "    float4 ov_key;  /* colour key rgb, w 1 = keyed */\n"
    "    float4 ov_fr;   /* the output rectangle in frame uv: x, y, w, h */\n"
    "};\n"
    "struct BlOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "float4 ps_ov(BlOut i) : SV_Target {\n"
    "    float2 o = min(floor(i.uv * ov_sz.xy), ov_sz.xy - 1.0);\n"
    "    float sx = floor(ov_st.x + o.x * ov_st.z), sy = floor(ov_st.y + o.y * ov_st.w);\n"
    "    if (sx >= ov_sz.z || sy >= ov_sz.w) discard;\n"
    "    if (ov_key.w != 0.0) {\n"
    "        uint fw, fh; ov_frame.GetDimensions(fw, fh);\n"
    "        float2 fuv = ov_fr.xy + (o + 0.5) / ov_sz.xy * ov_fr.zw;\n"
    "        float3 f = ov_frame.Load(int3(fuv * float2(fw, fh), 0)).rgb;\n"
    "        if (any(abs(f - ov_key.rgb) > 0.5 / 255.0)) discard;\n"
    "    }\n"
    "    float4 t = ov_yuy.Load(int3((int)sx >> 1, (int)sy, 0)) * 255.0;\n"
    "    float y = (((int)sx & 1) ? t.b : t.r) - 16.0, u = t.g - 128.0, v = t.a - 128.0;\n"
    "    float3 c = floor(float3(298.0 * y + 409.0 * v + 128.0,\n"
    "                            298.0 * y - 100.0 * u - 208.0 * v + 128.0,\n"
    "                            298.0 * y + 516.0 * u + 128.0) / 256.0);\n"
    "    return float4(saturate(c / 255.0), 1.0);\n"
    "}\n";

static ID3D11PixelShader *s_ps_ov;
static ID3D11Buffer *s_cb_ov;
static ID3D11Texture2D *s_ov_tex;
static ID3D11ShaderResourceView *s_ov_srv;
static uint32_t s_ov_tw, s_ov_th;
static uint32_t s_ov_regs[0x1000 / 4];   /* the registers of the frame on screen */
static unsigned s_ov_bank;
static int s_ov_live, s_ov_failed;

/* The pending bank (if any) uploaded and handed back. 1 when a frame is on
 * screen. */
static int overlay_update(void)
{
    uint32_t regs[0x1000 / 4];
    unsigned bank;

    if (s_ov_failed || !nv2a_hook_pvideo_snapshot(regs))
        return 0;
    if ((regs[NV_PVIDEO_STOP / 4] & 1u)
        || (s_ov_live && regs[(NV_PVIDEO_SIZE_IN + s_ov_bank * 4) / 4] == UINT32_MAX)) {
        s_ov_live = 0;
        if (regs[NV_PVIDEO_STOP / 4] & 1u)
            return 0;
    }
    for (bank = 0; bank < 2; bank++) {
#define PV(reg) regs[((reg) + bank * 4u) / 4u]
        uint32_t format = PV(NV_PVIDEO_FORMAT), pitch = format & NV_PVIDEO_FORMAT_PITCH;
        uint32_t iw = PV(NV_PVIDEO_SIZE_IN) & 0x7ff, ih = (PV(NV_PVIDEO_SIZE_IN) >> 16) & 0x7ff;
        uint64_t physical = (uint64_t)PV(NV_PVIDEO_BASE) + PV(NV_PVIDEO_OFFSET);
        uint64_t bytes = (uint64_t)pitch * ih;
        const uint8_t *src;
        D3D11_BOX box;

        if (!(regs[NV_PVIDEO_BUFFER / 4] & (1u << (bank * 4u))))
            continue;
        if (!iw || !ih || (iw & 1u) || pitch < iw * 2u || (pitch & 3u)
            || ((format & NV_PVIDEO_FORMAT_COLOR) >> 16) != 1u
            || (uint64_t)PV(NV_PVIDEO_OFFSET) + bytes > PV(NV_PVIDEO_LIMIT)
            || physical + bytes > g_xbox_contig_size)
            continue;
#undef PV
        if (!s_ov_tex || s_ov_tw != pitch / 4u || s_ov_th != ih) {
            D3D11_TEXTURE2D_DESC td;
            if (s_ov_srv) { ID3D11ShaderResourceView_Release(s_ov_srv); s_ov_srv = NULL; }
            if (s_ov_tex) { ID3D11Texture2D_Release(s_ov_tex); s_ov_tex = NULL; }
            ZeroMemory(&td, sizeof td);
            td.Width = pitch / 4u; td.Height = ih; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_ov_tex))
                || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)s_ov_tex,
                                                                NULL, &s_ov_srv))) {
                s_ov_failed = 1;
                return 0;
            }
            s_ov_tw = pitch / 4u; s_ov_th = ih;
        }
        /* Copied by the call, so the bank can go back to the title at once. */
        src = (const uint8_t *)xbox_GetMemoryOffset() + 0x80000000u + (uint32_t)physical;
        box.left = 0; box.right = pitch / 4u; box.top = 0; box.bottom = ih;
        box.front = 0; box.back = 1;
        ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)s_ov_tex, 0, &box,
                                              src, pitch, 0);
        memcpy(s_ov_regs, regs, sizeof s_ov_regs);
        s_ov_bank = bank;
        s_ov_live = 1;
        nv2a_hook_pvideo_consume(bank);
    }
    return s_ov_live;
}

/* The overlay over the frame just blitted to the swap chain. The frame (lw x
 * lh guest pixels) sits at x, y, w, h in the window; frame_srv is it, for
 * the colour key. */
static void overlay_draw(ID3D11ShaderResourceView *frame_srv, uint32_t lw, uint32_t lh,
                         float x, float y, float w, float h)
{
    struct { float st[4], sz[4], key[4], fr[4]; } cb;
    const uint32_t *regs = s_ov_regs;
    unsigned bank = s_ov_bank;
    uint32_t ox, oy, ow, oh, key;
    D3D11_VIEWPORT vp;
    ID3D11ShaderResourceView *srvs[2], *none[2] = { NULL, NULL };

    if (!overlay_update() || !s_vs_blit || !lw || !lh)
        return;
    if (!s_ps_ov) {
        ID3DBlob *b = compile(s_ov_src, sizeof s_ov_src - 1, "ps_ov", "ps_4_0", NULL);
        D3D11_BUFFER_DESC bd;
        if (b) {
            ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(b),
                                           ID3D10Blob_GetBufferSize(b), NULL, &s_ps_ov);
            ID3D10Blob_Release(b);
        }
        ZeroMemory(&bd, sizeof bd);
        bd.ByteWidth = sizeof cb; bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (!s_ps_ov || FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_cb_ov))) {
            s_ov_failed = 1;
            fprintf(stderr, "  [NV2A-D3D11] video overlay unavailable (shader)\n");
            return;
        }
        fprintf(stderr, "  [NV2A-D3D11] video overlay (PVIDEO) drawn on the GPU\n");
    }
#define PV(reg) regs[((reg) + bank * 4u) / 4u]
    ox = PV(NV_PVIDEO_POINT_OUT) & 0xfff; oy = (PV(NV_PVIDEO_POINT_OUT) >> 16) & 0xfff;
    ow = PV(NV_PVIDEO_SIZE_OUT) & 0xfff; oh = (PV(NV_PVIDEO_SIZE_OUT) >> 16) & 0xfff;
    if (!ow || !oh || ox >= lw || oy >= lh)
        return;
    if (ox + ow > lw) ow = lw - ox;
    if (oy + oh > lh) oh = lh - oy;
    cb.st[0] = (float)((double)((uint64_t)(PV(NV_PVIDEO_POINT_IN) & 0x7fff) << 16) / 1048576.0);
    cb.st[1] = (float)((double)((uint64_t)(PV(NV_PVIDEO_POINT_IN) >> 17) << 17) / 1048576.0);
    cb.st[2] = (float)((double)PV(NV_PVIDEO_DS_DX) / 1048576.0);
    cb.st[3] = (float)((double)PV(NV_PVIDEO_DT_DY) / 1048576.0);
    cb.sz[0] = (float)ow; cb.sz[1] = (float)oh;
    cb.sz[2] = (float)(PV(NV_PVIDEO_SIZE_IN) & 0x7ff);
    cb.sz[3] = (float)((PV(NV_PVIDEO_SIZE_IN) >> 16) & 0x7ff);
    key = regs[NV_PVIDEO_COLOR_KEY / 4];
    cb.key[0] = (float)((key >> 16) & 0xff) / 255.0f;
    cb.key[1] = (float)((key >> 8) & 0xff) / 255.0f;
    cb.key[2] = (float)(key & 0xff) / 255.0f;
    cb.key[3] = (PV(NV_PVIDEO_FORMAT) & NV_PVIDEO_FORMAT_DISPLAY) ? 1.0f : 0.0f;
#undef PV
    cb.fr[0] = (float)ox / lw; cb.fr[1] = (float)oy / lh;
    cb.fr[2] = (float)ow / lw; cb.fr[3] = (float)oh / lh;
    ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)s_cb_ov, 0, NULL, &cb, 0, 0);

    vp.TopLeftX = x + w * cb.fr[0]; vp.TopLeftY = y + h * cb.fr[1];
    vp.Width = w * cb.fr[2]; vp.Height = h * cb.fr[3];
    vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_chain_rtv, NULL);
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, NULL, 0);
    ID3D11DeviceContext_RSSetState(s_ctx, NULL);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_vs_blit, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_ps_ov, NULL, 0);
    srvs[0] = s_ov_srv; srvs[1] = frame_srv;
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 2, srvs);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 10, 1, &s_cb_ov);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 2, none);
}

/* Diagnosis: a file named "frames" in RECOMP_NV2A_D3D11_DUMP saves the next
 * 30 presented frames at the guest's size (seq_<flip>.bmp), back to back.
 * Flicker shows there as pixels that go A, B, A over three frames, which
 * single screenshots a fraction of a second apart cannot tell from motion. */
/* What a frame drew: every colour target with its draw count, and the
 * shadow-map lookups so far -- beside each captured image, so a frame that
 * looks different can be told apart by its passes. */
static void frame_passes(char *buf, size_t size)
{
    int i, n = snprintf(buf, size, "frame %u: shadow maps found %u missed %u (so far);",
                        s_frame, s_shadow_found, s_shadow_missed);
    for (i = 0; i < MAX_TARGETS && n > 0 && (size_t)n < size; i++) {
        const Target *c = &s_color[i];
        if (c->tex && c->draws_frame + 1 == s_frame)
            n += snprintf(buf + n, size - (size_t)n, " %08X %ux%u:%u", c->va, c->w, c->h, c->draws);
    }
}


static void past_record(Target *t)
{
    if (s_past_on < 0) {
        /* RECOMP_NV2A_D3D11_PAST=0 (diagnosis): incidents without the
         * past frames, the draw recorder and the mid-frame copies. */
        const char *e = getenv("RECOMP_NV2A_D3D11_PAST");
        s_past_on = xbox_IncidentOn() && !(e && *e == '0') && drec_alloc();
    }
    if (!s_past_on || !t->srv)
        return;
    if (s_mid_src)
        mid_take();
    if (!s_past_tex[s_past_pos]) {
        D3D11_TEXTURE2D_DESC td;
        ZeroMemory(&td, sizeof td);
        td.Width = PAST_W; td.Height = PAST_H; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_past_tex[s_past_pos]))
            || FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)s_past_tex[s_past_pos],
                                                          NULL, &s_past_rtv[s_past_pos]))) {
            s_past_on = 0;
            return;
        }
    }
    blit(t->srv, s_past_rtv[s_past_pos], 0.0f, 0.0f, (float)PAST_W, (float)PAST_H);
    {
        uint32_t k;
        for (k = 0; k < POST_IN; k++)
            if (!s_post_kept[k])
                post_capture(k, s_post_src[k]);
        memset(s_post_src, 0, sizeof s_post_src);
        memset(s_post_kept, 0, sizeof s_post_kept);
    }
    s_past_frame[s_past_pos] = s_frame;
    frame_passes(s_past_info[s_past_pos], sizeof s_past_info[s_past_pos]);
    s_past_pos = (s_past_pos + 1) % PAST_FRAMES;
    s_mid_n[s_past_pos] = 0;
    if (s_past_n < PAST_FRAMES)
        s_past_n++;
}

/* On the executor's thread (the device's), from dump_targets. */
/* An incident's check of the GPU mirror (mirror_range): every page it holds
 * as current -- uploaded at the page's present write generation -- read back
 * and compared with guest memory. A page that differs is one whose write the
 * tracking missed: the GPU draws vertices the title has since replaced.
 * mirror_check.txt lists them (guest address, dwords changed, the first). */
static void mirror_check(const char *dir)
{
    D3D11_BUFFER_DESC bd;
    D3D11_MAPPED_SUBRESOURCE m;
    ID3D11Buffer *st = NULL;
    char path[600];
    FILE *f;
    size_t i, pages, current = 0, stale = 0;

    if (s_mirror_state != 1 || !s_mirror || !s_mirror_gen)
        return;
    snprintf(path, sizeof path, "%s\\mirror_check.txt", dir);
    if (!(f = fopen(path, "w")))
        return;
    ZeroMemory(&bd, sizeof bd);
    bd.ByteWidth = (UINT)MIRROR_BYTES;
    bd.Usage = D3D11_USAGE_STAGING;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &st))) {
        fprintf(f, "no staging buffer for the read-back\n");
        fclose(f);
        return;
    }
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)st, (ID3D11Resource *)s_mirror);
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) {
        fprintf(f, "read-back failed\n");
        fclose(f);
        ID3D11Buffer_Release(st);
        return;
    }
    fprintf(f, "# GPU mirror against guest memory: pages held as current that differ\n"
               "# guest address, dwords that differ, first difference: offset mirror -> guest\n");
    pages = MIRROR_BYTES / 4096u;
    for (i = 0; i < pages; i++) {
        uint32_t gen = guest_dirty_page_gen(i);
        const uint32_t *o, *g;
        unsigned k, diff = 0, first = 0;
        if (s_mirror_gen[i] != gen + 1u)
            continue;
        current++;
        o = (const uint32_t *)((const uint8_t *)m.pData + i * 4096u);
        g = (const uint32_t *)(guest_dirty_base() + i * 4096u);
        if (!memcmp(o, g, 4096))
            continue;
        for (k = 0; k < 1024; k++)
            if (o[k] != g[k] && !diff++)
                first = k;
        /* A write that lands while this runs moves the generation: not a miss. */
        if (guest_dirty_page_gen(i) != gen)
            continue;
        stale++;
        fprintf(f, "%08zX %u dwords, first +0x%03X %08X -> %08X; watched %u writable %u gen %u\n",
                0x80000000u + i * 4096u, diff, first * 4, o[first], g[first],
                guest_dirty_page_state(i) & 1u, (guest_dirty_page_state(i) >> 1) & 1u, gen);
    }
    fprintf(f, "# %zu pages current, %zu stale\n", current, stale);
    fclose(f);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)st, 0);
    ID3D11Buffer_Release(st);
    fprintf(stderr, "  [NV2A-D3D11] GPU mirror check: %zu pages current, %zu stale (mirror_check.txt)\n",
            current, stale);
}

static void past_write(const char *dir)
{
    static ID3D11Texture2D *st;
    uint32_t *px;
    char path[600];
    FILE *f;
    int k;

    mirror_check(dir);
    if (!s_past_n)
        return;
    if (!st) {
        D3D11_TEXTURE2D_DESC td;
        ZeroMemory(&td, sizeof td);
        td.Width = PAST_W; td.Height = PAST_H; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &st)))
            return;
    }
    px = (uint32_t *)malloc((size_t)PAST_W * PAST_H * 4);
    snprintf(path, sizeof path, "%s\\past_frames.txt", dir);
    f = fopen(path, "w");
    for (k = 0; px && k < s_past_n; k++) {
        int i = (s_past_pos - s_past_n + k + PAST_FRAMES) % PAST_FRAMES;
        D3D11_MAPPED_SUBRESOURCE m;
        uint32_t r;
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)st, (ID3D11Resource *)s_past_tex[i]);
        if (FAILED(map_timed(s_ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m)))
            break;
        for (r = 0; r < PAST_H; r++)
            memcpy(px + (size_t)r * PAST_W, (const uint8_t *)m.pData + (size_t)r * m.RowPitch, PAST_W * 4);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)st, 0);
        snprintf(path, sizeof path, "%s\\past_%06u.bmp", dir, s_past_frame[i]);
        write_bmp(path, px, PAST_W, PAST_H, 0);
        if (f)
            fprintf(f, "%s\n", s_past_info[i]);
        {
            static ID3D11Texture2D *pst;
            uint32_t j;
            if (!pst) {
                D3D11_TEXTURE2D_DESC td;
                ZeroMemory(&td, sizeof td);
                td.Width = POST_W; td.Height = POST_H; td.MipLevels = 1; td.ArraySize = 1;
                td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &pst)))
                    pst = NULL;
            }
            for (j = 0; pst && j < POST_IN; j++) {
                if (!s_post_va[i][j] || !s_post_tex[i][j])
                    continue;
                ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)pst,
                                                 (ID3D11Resource *)s_post_tex[i][j]);
                if (FAILED(map_timed(s_ctx, (ID3D11Resource *)pst, 0, D3D11_MAP_READ, 0, &m)))
                    continue;
                for (r = 0; r < POST_H; r++)
                    memcpy(px + (size_t)r * POST_W, (const uint8_t *)m.pData + (size_t)r * m.RowPitch,
                           POST_W * 4);
                ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)pst, 0);
                snprintf(path, sizeof path, "%s\\past_%06u_in%u_%08X.bmp", dir, s_past_frame[i], j,
                         s_post_va[i][j]);
                write_bmp(path, px, POST_W, POST_H, 0);
                snprintf(path, sizeof path, "%s\\past_%06u_in%u_%08X_A.bmp", dir, s_past_frame[i], j,
                         s_post_va[i][j]);
                write_bmp(path, px, POST_W, POST_H, 1);
            }
        }
        if (s_mid_n[i] && s_mid_tex[i]) {
            /* The scene's growth: one strip, the draw counts in past_frames.txt. */
            static ID3D11Texture2D *mst;
            uint32_t j;
            if (!mst) {
                D3D11_TEXTURE2D_DESC td;
                ZeroMemory(&td, sizeof td);
                td.Width = MID_W * MIDS; td.Height = MID_H; td.MipLevels = 1; td.ArraySize = 1;
                td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &mst)))
                    mst = NULL;
            }
            if (mst) {
                ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)mst, (ID3D11Resource *)s_mid_tex[i]);
                if (SUCCEEDED(map_timed(s_ctx, (ID3D11Resource *)mst, 0, D3D11_MAP_READ, 0, &m))) {
                    for (r = 0; r < MID_H; r++)
                        memcpy(px + (size_t)r * MID_W * MIDS,
                               (const uint8_t *)m.pData + (size_t)r * m.RowPitch, MID_W * MIDS * 4);
                    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)mst, 0);
                    snprintf(path, sizeof path, "%s\\past_%06u_mid.bmp", dir, s_past_frame[i]);
                    write_bmp(path, px, MID_W * MIDS, MID_H, 0);
                    if (f) {
                        fprintf(f, "  mid %06u: after draws", s_past_frame[i]);
                        for (j = 0; j < s_mid_n[i]; j++)
                            fprintf(f, " %u", s_mid_at[i][j]);
                        fprintf(f, "\n");
                    }
                }
            }
        }
    }
    if (f)
        fclose(f);
    free(px);
    /* The recorder's draws for those frames: the draws of flip k are shown
     * by past_<k+1>.bmp (the image is taken after the flip count moves on). */
    snprintf(path, sizeof path, "%s\\past_draws.txt", dir);
    if (s_drec && (f = fopen(path, "w")) != NULL) {
        uint32_t first = s_past_frame[(s_past_pos - s_past_n + PAST_FRAMES) % PAST_FRAMES] - 1, n;
        fprintf(f, "# flip draw: target prim idx verts xf vp | tex0..3 (fmt) | depth-test/write cull "
                   "blend atest stencil | blend src/dst cmask stage-program\n");
        for (n = 0; n < DREC_MAX; n++) {
            const uint32_t slot = (s_drec_pos + n) % DREC_MAX;
            const DrawRec *e = &s_drec[slot];
            const DrawBox *b = drec_box_of(e, slot);
            if (!e->target || e->frame < first)
                continue;
            fprintf(f, "%u %08X p%u i%u v%u xf%u vp%u | %08X(%02X) %08X(%02X) %08X(%02X) %08X(%02X) | "
                       "d%u%u c%u b%u a%u s%u | %X/%X %08X %05X\n",
                    e->frame, e->target, e->prim, e->nidx, e->verts, e->xf, e->vp,
                    e->tex[0], e->fmt[0], e->tex[1], e->fmt[1], e->tex[2], e->fmt[2], e->tex[3], e->fmt[3],
                    e->state & 1, (e->state >> 1) & 1, (e->state >> 2) & 1, (e->state >> 3) & 1,
                    (e->state >> 4) & 1, (e->state >> 5) & 1, e->blend >> 16, e->blend & 0xFFFF,
                    e->cmask, e->sp);
            if (e->va0)
                fprintf(f, "   pos array %08X..%08X stride %u (%s)\n", e->va0, e->va0 + e->span0,
                        e->stride0, e->moff0 >= 0 ? "GPU mirror" : "copied");
            if (b)
                fprintf(f, "   out x %.1f..%.1f y %.1f..%.1f w %g..%g t0 %g..%g, %g..%g d0a %.3f..%.3f"
                           " behind %u\n",
                        b->box[0], b->box[6], b->box[1], b->box[7], b->box[2], b->box[8],
                        b->box[3], b->box[9], b->box[4], b->box[10], b->box[5], b->box[11], b->nneg);
        }
        fclose(f);
        /* Their vertices, as far as the ring still holds them. */
        snprintf(path, sizeof path, "%s\\past_verts.txt", dir);
        if ((f = fopen(path, "w")) != NULL) {
            fprintf(f, "# flip target prim verts, then per vertex: oPos x y z w | tex0 s t r q | diffuse r g b a\n");
            for (n = 0; n < DREC_MAX; n++) {
                const uint32_t slot = (s_drec_pos + n) % DREC_MAX;
                const DrawRec *e = &s_drec[slot];
                const DrawBox *b = drec_box_of(e, slot);
                uint32_t v;
                if (!e->target || e->frame < first || !b || !b->has_verts
                    || s_dvert_pos - b->vofs > DVERT_MAX - e->verts * DVERT_FLOATS)
                    continue;
                fprintf(f, "draw %u %08X p%u v%u\n", e->frame, e->target, e->prim, e->verts);
                for (v = 0; v < e->verts; v++) {
                    const float *p = &s_dvert[(b->vofs + v * DVERT_FLOATS) % DVERT_MAX];
                    fprintf(f, "%g %g %g %g | %g %g %g %g | %.3f %.3f %.3f %.3f\n", p[0], p[1], p[2],
                            p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11]);
                }
            }
            fclose(f);
        }
    }
    fprintf(stderr, "  [NV2A-D3D11] the last %d presented frames -> %s (past_*.bmp, past_draws.txt)\n",
            s_past_n, dir);
}

static void capture_frames(Target *t)
{
    static const char *dir = (const char *)-1;
    static ULONGLONG next;
    char path[600];

    if (dir == (const char *)-1)
        dir = getenv("RECOMP_NV2A_D3D11_DUMP");
    if (!s_capture_left) {
        /* The trigger file in RECOMP_NV2A_D3D11_DUMP; F10 and incidents set
         * s_capture_left and s_capture_dir themselves. */
        ULONGLONG now = GetTickCount64();
        if (!dir || !*dir || now < next)
            return;
        next = now + 250;
        snprintf(path, sizeof path, "%s\\frames", dir);
        if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES)
            return;
        DeleteFileA(path);
        snprintf(s_capture_dir, sizeof s_capture_dir, "%s", dir);
        s_capture_left = 30;
    }
    snprintf(path, sizeof path, "%s\\seq_%06u.bmp", s_capture_dir, s_frame);
    write_target_bmp(t, path);
    {
        FILE *f;
        char info[768];
        snprintf(path, sizeof path, "%s\\seq_frames.txt", s_capture_dir);
        if ((f = fopen(path, "a")) != NULL) {
            frame_passes(info, sizeof info);
            fprintf(f, "%s\n", info);
            fclose(f);
        }
    }
    if (--s_capture_left == 0 && s_capture_then_dump) {
        /* F10: the dump follows the sequence, into the same folder. */
        s_capture_then_dump = 0;
        snprintf(s_dump_dir, sizeof s_dump_dir, "%s", s_capture_dir);
        InterlockedExchange(&s_dump_now, 1);
    }
}

/* ---- the settings menu over the frame, and what it changes -------------- */

/* Few runs need it, so it is made at its first use (depth_blit). */
static const char s_depth_src[] =
    "Texture2D<float4> from : register(t0);\n"
    "float ps_depth(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Depth {\n"
    "    uint w, h; from.GetDimensions(w, h);\n"
    "    return from.Load(int3(min(uint2(uv * float2(w, h)), uint2(w - 1, h - 1)), 0)).r;\n"
    "}\n";
static ID3D11PixelShader *s_ps_depth;
static ID3D11Texture2D *s_menu_tex;
static ID3D11ShaderResourceView *s_menu_srv;
static UINT s_menu_w, s_menu_h;
static unsigned s_menu_number;
static uint32_t *s_seen_px;             /* nv2a_d3d11_read_present */
static uint32_t s_seen_w, s_seen_h;
static int s_vsync = -1;

static void menu_release(void)
{
    if (s_menu_srv) ID3D11ShaderResourceView_Release(s_menu_srv);
    if (s_menu_tex) ID3D11Texture2D_Release(s_menu_tex);
    s_menu_srv = NULL;
    s_menu_tex = NULL;
}

/* settings_menu.h's picture over the finished frame, a pixel of it to each of
 * the window's. */
static void menu_draw(void)
{
    SettingsMenuPicture p;
    D3D11_BLEND_DESC bd;
    D3D11_VIEWPORT vp;
    ID3D11ShaderResourceView *none = NULL;

    if (!settings_menu_picture((int)s_chain_w, (int)s_chain_h, &p)) {
        if (s_menu_tex)
            menu_release();
        return;
    }
    if (!p.pixels || p.width <= 0 || p.height <= 0 || !s_vs_blit || !s_ps_blit)
        return;
    if (!s_menu_srv || s_menu_w != (UINT)p.width || s_menu_h != (UINT)p.height) {
        D3D11_TEXTURE2D_DESC td;
        menu_release();
        ZeroMemory(&td, sizeof td);
        td.Width = (UINT)p.width; td.Height = (UINT)p.height; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_menu_tex))
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)s_menu_tex, NULL,
                                                            &s_menu_srv))) {
            menu_release();
            return;
        }
        s_menu_w = td.Width; s_menu_h = td.Height;
        s_menu_number = p.number - 1;
    }
    if (s_menu_number != p.number) {
        ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)s_menu_tex, 0, NULL, p.pixels,
                                              (UINT)p.width * 4, 0);
        s_menu_number = p.number;
    }
    sc_forget();                        /* the performance overlay drew through Direct2D */
    ZeroMemory(&bd, sizeof bd);
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlend = bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    vp.TopLeftX = (float)p.x; vp.TopLeftY = (float)p.y;
    vp.Width = (float)p.width; vp.Height = (float)p.height;
    vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_chain_rtv, NULL);
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, get_blend(&bd), NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, NULL, 0);
    ID3D11DeviceContext_RSSetState(s_ctx, NULL);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_vs_blit, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_ps_blit, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &s_menu_srv);
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 1, &s_smp_linear);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &none);
}

/* The next presented picture, before the window has it, into argb (tests). */
void nv2a_d3d11_read_present(uint32_t *argb, uint32_t w, uint32_t h)
{
    s_seen_px = argb;
    s_seen_w = w;
    s_seen_h = h;
}

static void present_read(void)
{
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE m;
    ID3D11Texture2D *bb = NULL, *st = NULL;
    uint32_t y;

    if (FAILED(IDXGISwapChain_GetBuffer(s_chain, 0, &IID_ID3D11Texture2D, (void **)&bb)))
        return;
    ID3D11Texture2D_GetDesc(bb, &td);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.MiscFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &st))) {
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)st, (ID3D11Resource *)bb);
        if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) {
            for (y = 0; y < s_seen_h && y < td.Height; y++)
                memcpy(s_seen_px + (size_t)y * s_seen_w, (const uint8_t *)m.pData + (size_t)y * m.RowPitch,
                       (size_t)(s_seen_w < td.Width ? s_seen_w : td.Width) * 4);
            ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)st, 0);
        }
        ID3D11Texture2D_Release(st);
    }
    ID3D11Texture2D_Release(bb);
    s_seen_px = NULL;
}

/* The depth of `src` over all of `dst`, nearest pixels. The stencil stays 0:
 * a shader cannot write one, and titles clear it with the depth. */
static int depth_blit(ID3D11ShaderResourceView *src, const Target *dst)
{
    D3D11_DEPTH_STENCIL_DESC dd;
    D3D11_VIEWPORT vp;
    ID3D11ShaderResourceView *none = NULL;

    if (!s_ps_depth) {
        ID3DBlob *b = compile(s_depth_src, sizeof s_depth_src - 1, "ps_depth", "ps_4_0", NULL);
        if (b) {
            ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(b),
                                           ID3D10Blob_GetBufferSize(b), NULL, &s_ps_depth);
            ID3D10Blob_Release(b);
        }
    }
    if (!s_ps_depth || !s_vs_blit || !src)
        return 0;
    ZeroMemory(&dd, sizeof dd);
    dd.DepthEnable = TRUE;
    dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    vp.TopLeftX = 0.0f; vp.TopLeftY = 0.0f; vp.Width = (float)dst->pw; vp.Height = (float)dst->ph;
    vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, dst->dsv);
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, get_dss(&dd), 0);
    ID3D11DeviceContext_RSSetState(s_ctx, NULL);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_vs_blit, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_ps_depth, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &src);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &none);
    return 1;
}

/* Target `t` made again for the scale there is now, with its picture. A colour
 * target there is no memory for stays as it is, and its depth buffers with it
 * (target_get pairs them by their real size). */
static void target_rescale(Target *t)
{
    const int depth = t->dsv != NULL;
    const uint32_t pw = px_len_axis(t->w, s_scale_x, t->aax), ph = px_len_axis(t->h, s_scale_y, t->aay);
    D3D11_SHADER_RESOURCE_VIEW_DESC vd;
    Target n = *t;

    if (pw == t->pw && ph == t->ph)
        return;
    n.tex = n.self_tex = NULL;
    n.rtv = NULL;
    n.dsv = NULL;
    n.srv = n.self_srv = NULL;
    ZeroMemory(&vd, sizeof vd);
    vd.Format = depth ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS : DXGI_FORMAT_B8G8R8A8_UNORM;
    vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    vd.Texture2D.MipLevels = 1;
    if ((!t->srv && FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)t->tex, &vd,
                                                                 &t->srv)))
        || !target_make(&n, depth, pw, ph)
        || !(depth ? depth_blit(t->srv, &n)
                   : blit(t->srv, n.rtv, 0.0f, 0.0f, (float)pw, (float)ph))) {
        target_release(&n);
        if (depth)                      /* found by its address when sampled: no second one */
            target_release(t);
        return;
    }
    target_release(t);
    *t = n;
}

/* The same for a cube map: a face drawn once is nowhere else. */
static void cube_rescale(CubeEntry *e)
{
    const uint32_t n = px_len(e->width);
    CubeEntry c = *e;
    D3D11_TEXTURE2D_DESC td;
    ID3D11Texture2D *one = NULL;
    ID3D11ShaderResourceView *srv = NULL;
    uint32_t f;
    int ok;

    ID3D11Texture2D_GetDesc(e->tex, &td);
    if (td.Width == n)
        return;
    c.tex = NULL;
    c.srv = NULL;
    memset(c.rtv, 0, sizeof c.rtv);
    td.ArraySize = 1;
    td.MiscFlags = 0;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ok = SUCCEEDED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &one))
         && SUCCEEDED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)one, NULL, &srv))
         && cube_make(&c, n, 1);
    for (f = 0; ok && f < 6; f++) {
        ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)one, 0, 0, 0, 0,
                                                  (ID3D11Resource *)e->tex, f, NULL);
        ok = blit(srv, cube_face_rtv(&c, f), 0.0f, 0.0f, (float)n, (float)n);
    }
    if (srv) ID3D11ShaderResourceView_Release(srv);
    if (one) ID3D11Texture2D_Release(one);
    cube_release(ok ? e : &c);
    if (ok)
        *e = c;
    else
        cube_release(e);                /* read from guest memory when it is next drawn with */
}

/* Every surface at the new scale. The title draws most of them again within a
 * frame, but not all (a thumbnail, a picture of a car), so all keep their
 * contents. */
static void targets_rescale(void)
{
    const double t0 = qpc_ms();
    size_t made = 0;
    int i, set, n = 0;

    for (set = 0; set < 2; set++)
        for (i = 0; i < MAX_TARGETS; i++) {
            Target *t = set ? &s_depth[i] : &s_color[i];
            if (!t->tex)
                continue;
            target_rescale(t);
            n++;
            /* What was released goes when its commands have been sent. */
            if ((made += (size_t)t->pw * t->ph * 4) > (64u << 20)) {
                ID3D11DeviceContext_Flush(s_ctx);
                made = 0;
            }
        }
    for (i = 0; i < MAX_CUBES; i++)
        if (s_cube[i].tex) {
            cube_rescale(&s_cube[i]);
            n++;
        }
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
    ID3D11DeviceContext_Flush(s_ctx);
    fprintf(stderr, "  [NV2A-D3D11] %d surfaces made again at the new scale in %.0f ms\n", n, qpc_ms() - t0);
}

static void spikes_read(void)
{
    const char *e = getenv("RECOMP_NV2A_D3D11_SPIKES");
    const int on = e && *e == '1';
    int i;

    if (s_spike_on == 1 && !on) {
        frame_timer(0);                 /* ends the open frame's queries */
        for (i = 0; i < FRAME_TIMER_N; i++)
            s_ft[i].open = 0;
    }
    s_spike_on = on;
}

static void vsync_read(void)
{
    const char *e = getenv("RECOMP_NV2A_D3D11_VSYNC");
    s_vsync = !(e && e[0] == '0');
}

/* The settings menu changed something: what this back end keeps of it. Between
 * two frames, on the thread that draws; nothing is bound then that the filter
 * or the next draw counts on. */
static void settings_update(void)
{
    int i;

    if (scale_init(1))
        targets_rescale();
    if (tex_cache_read()) {
        tex_cache_say();
        for (i = s_tex_max; i < MAX_TEXTURES; i++)
            if (s_tex[i].srv)
                tex_slot_free(&s_tex[i]);
        s_tex_index_stale = 1;
    }
    vsync_read();
    if (s_spike_on >= 0)
        spikes_read();
    if (!s_warp)
        precache_start();
    if (tex_pack_changed()) {
        /* Every texture is looked at again: it may have an image now, or no
         * longer have one. */
        for (i = 0; i < (int)s_packed_n; i++)
            ID3D11ShaderResourceView_Release(s_packed[i].srv);
        s_packed_n = s_packed_old = 0;
        for (i = 0; i < MAX_TEXTURES; i++)
            if (s_tex[i].srv)
                tex_slot_free(&s_tex[i]);
        s_tex_failed_n = 0;
        tex_pack_start(pack_make, pack_drop, s_dev);
    }
}

static int present_target(Target *t, uint32_t lw, uint32_t lh)
{
    static int on = -1;
    static const float black[4] = { 0, 0, 0, 1 };
    HWND hwnd = s_present_hwnd;
    RECT r;
    UINT cw, ch;
    float x, y, w, h;

    if (on < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D11_PRESENT");
        on = !(e && e[0] == '0');
    }
    if (s_vsync < 0)
        vsync_read();
    if (!on || !hwnd || s_chain_failed || !lw || !lh)
        return 0;
    if (!GetClientRect(hwnd, &r))
        return 0;
    cw = r.right > r.left ? (UINT)(r.right - r.left) : 1;
    ch = r.bottom > r.top ? (UINT)(r.bottom - r.top) : 1;
    if (!s_chain) {
        IDXGIDevice *dd = NULL;
        IDXGIAdapter *ad = NULL;
        IDXGIFactory *f = NULL;
        DXGI_SWAP_CHAIN_DESC sd;
        HRESULT hr = E_FAIL;
        ZeroMemory(&sd, sizeof sd);
        sd.BufferDesc.Width = cw; sd.BufferDesc.Height = ch;
        sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.OutputWindow = hwnd;
        sd.Windowed = TRUE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (SUCCEEDED(ID3D11Device_QueryInterface(s_dev, &IID_IDXGIDevice, (void **)&dd))
            && SUCCEEDED(IDXGIDevice_GetAdapter(dd, &ad))
            && SUCCEEDED(IDXGIAdapter_GetParent(ad, &IID_IDXGIFactory, (void **)&f))) {
            /* VSync off in a window: a flip-model chain presented with
             * interval 0 still waits for the compositor, so the frame rate
             * stopped at the display's refresh rate. Tearing has to be asked
             * for (swap chain flag and Present flag) where the system
             * supports it (Windows 10 1607 and later with a WDDM 2.1+
             * driver); elsewhere it stays as before. The chain has the flag
             * with VSync on too, where it does nothing: switching needs no
             * other chain. */
            static const IID iid_factory5 =
                { 0x7632e1f5, 0xee65, 0x4dca, { 0x87, 0xfd, 0x84, 0xcd, 0x75, 0xf8, 0x83, 0x8d } };
            IDXGIFactory5 *f5 = NULL;
            if (SUCCEEDED(IDXGIFactory_QueryInterface(f, &iid_factory5, (void **)&f5))) {
                BOOL ok = FALSE;
                if (SUCCEEDED(IDXGIFactory5_CheckFeatureSupport(f5, DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                                                &ok, sizeof ok)) && ok) {
                    const char *e = getenv("RECOMP_NV2A_D3D11_TEARING");
                    s_chain_tearing = !(e && e[0] == '0');
                }
                IDXGIFactory5_Release(f5);
            }
            if (s_chain_tearing)
                sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
            hr = IDXGIFactory_CreateSwapChain(f, (IUnknown *)s_dev, &sd, &s_chain);
            IDXGIFactory_MakeWindowAssociation(f, hwnd, DXGI_MWA_NO_ALT_ENTER);
            {
                /* At most one frame queued ahead of the GPU: with an unlocked,
                 * GPU-bound frame rate the default queue of three kept the GPU
                 * so full that the desktop compositor starved and the whole
                 * system stuttered (and input lagged by three frames). */
                IDXGIDevice1 *d1 = NULL;
                if (SUCCEEDED(ID3D11Device_QueryInterface(s_dev, &IID_IDXGIDevice1, (void **)&d1))) {
                    IDXGIDevice1_SetMaximumFrameLatency(d1, (UINT)latency_get());
                    IDXGIDevice1_Release(d1);
                }
            }
        }
        if (f) IDXGIFactory_Release(f);
        if (ad) IDXGIAdapter_Release(ad);
        if (dd) IDXGIDevice_Release(dd);
        if (FAILED(hr)) {
            s_chain = NULL;
            s_chain_failed = 1;
            fprintf(stderr, "  [NV2A-D3D11] no swap chain on the window (0x%08lX): frames go"
                            " through the window's own path\n", (unsigned long)hr);
            return 0;
        }
        s_chain_w = cw; s_chain_h = ch;
        fprintf(stderr, "  [NV2A-D3D11] presenting through a swap chain (%ux%u window, vsync %s%s)\n",
                cw, ch, s_vsync ? "on" : "off",
                s_vsync ? "" : s_chain_tearing ? ", tearing allowed" : ", held to the refresh rate");
    }
    if (cw != s_chain_w || ch != s_chain_h) {
        if (s_chain_rtv) ID3D11RenderTargetView_Release(s_chain_rtv);
        s_chain_rtv = NULL;
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
        perf_overlay_release_target();
        if (FAILED(IDXGISwapChain_ResizeBuffers(s_chain, 0, cw, ch, DXGI_FORMAT_UNKNOWN,
                                                 s_chain_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0)))
            return 0;
        s_chain_w = cw; s_chain_h = ch;
    }
    if (!s_chain_rtv) {
        ID3D11Texture2D *bb = NULL;
        if (FAILED(IDXGISwapChain_GetBuffer(s_chain, 0, &IID_ID3D11Texture2D, (void **)&bb)))
            return 0;
        ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)bb, NULL, &s_chain_rtv);
        ID3D11Texture2D_Release(bb);
        if (!s_chain_rtv)
            return 0;
    }
    if (!t->srv && FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)t->tex,
                                                                NULL, &t->srv)))
        return 0;
    {
        /* The frame's shape on the screen: its own (4:3 for 640x480), or
         * 16:9 for a title drawing widescreen into it (s_widescreen). */
        double aw = s_widescreen ? 16.0 : (double)lw, ah = s_widescreen ? 9.0 : (double)lh;
        if ((double)cw * ah <= (double)ch * aw) {
            w = (float)cw; h = (float)((double)cw * ah / aw);
        } else {
            h = (float)ch; w = (float)((double)ch * aw / ah);
        }
    }
    x = ((float)cw - w) * 0.5f; y = ((float)ch - h) * 0.5f;
    ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_chain_rtv, black);
    capture_frames(t);
    past_record(t);
    blit(t->srv, s_chain_rtv, x, y, w, h);
    overlay_draw(t->srv, lw, lh, x, y, w, h);
    perf_overlay_frame(s_dev, s_chain);
    menu_draw();
    if (s_seen_px)
        present_read();
    frame_timer(0);
    frame_cap_wait();
    {
        double p0 = qpc_ms();
        HRESULT hr = IDXGISwapChain_Present(s_chain, (UINT)s_vsync,
                                            !s_vsync && s_chain_tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
        s_st.t_present += qpc_ms() - p0;
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            /* The driver reset the GPU (a TDR, Event 4101): every later call
             * fails quietly and the window stays black. Not recovered yet;
             * said once so the cause is in the log. */
            static int said;
            if (!said) {
                said = 1;
                fprintf(stderr, "  [NV2A-D3D11] THE GPU DEVICE WAS LOST at flip %u (Present 0x%08lX, "
                                "reason 0x%08lX): the driver reset the GPU; the picture stays black "
                                "until the game is restarted\n", s_frame, (unsigned long)hr,
                        (unsigned long)ID3D11Device_GetDeviceRemovedReason(s_dev));
                xbox_Incident("gpu-lost");
            }
        }
    }
    frame_timer(1);
    return 1;
}

/* RECOMP_NV2A_D3D11_SPIKES=1 (diagnosis): every flip that took over twice
 * the running average is logged with the work done since the previous flip,
 * so a hitch can be put on textures, shaders, targets, the executor or the
 * title's own thread (a long flip with none of these). */
static void spike_log(void)
{
    static double prev, avg, pb0, draw0;
    static uint32_t draws0, dec0, bc0, bytes0, vs0, rc0, tg0, ri0, rw0, frames;
    static double tw0, th0, td0, tc0, tu0, tm0, tp0;
    static uint64_t f0;
    static uint64_t hash0, mir0;
    static uint32_t rl0, rf0, ph0;
    static double rlms0;
    extern double g_nv2a_pb_busy_ms;
    double now, ms;

    if (s_spike_on < 0)
        spikes_read();
    if (!s_spike_on) {
        prev = 0.0;                     /* switched on again, it starts anew */
        frames = 0;
        return;
    }
    now = qpc_ms();
    ms = prev ? now - prev : 0.0;
    prev = now;
    frames++;
    if (ms > 0.0) {
        if (avg > 0.0 && ms > avg * 2.0 && ms > 8.0 && frames > 30)
            fprintf(stderr, "  [SPIKE] flip %u: %.1f ms (avg %.1f): draws %u, textures decoded %u"
                            " BC %u (%.2f MB), hashed %.2f MB, mirror %.2f MB, vs compiled %u,"
                            " combiner programs %u (interpreted draws %u, waiting %u), targets %u, executor %.1f ms, be_draw %.1f ms;"
                            " textures: watch %.1f hash %.1f decode %.1f create %.1f upload %.1f ms;"
                            " Map %.1f ms (slowest %.1f at line %d), Present %.1f ms, write faults %llu\n",
                    s_frame, ms, avg, s_st.draws - draws0, s_st.tex_decoded - dec0,
                    s_st.tex_bc - bc0, (s_st.tex_bytes - bytes0) / 1048576.0,
                    (s_st.hashed - hash0) / 1048576.0, (s_st.mirror_up - mir0) / 1048576.0,
                    (uint32_t)s_vsw_done + s_st.vs_compiled - vs0, s_rcp_n - rc0, s_st.rc_interp - ri0, s_st.rc_wait - rw0,
                    s_st.tgt_new[0] + s_st.tgt_new[1] - tg0, g_nv2a_pb_busy_ms - pb0,
                    s_st.draw_ms - draw0, s_st.t_watch - tw0, s_st.t_hash - th0,
                    s_st.t_decode - td0, s_st.t_create - tc0, s_st.t_upload - tu0,
                    s_st.t_map - tm0, s_st.t_map_max, s_st.t_map_line, s_st.t_present - tp0,
                    (unsigned long long)(guest_dirty_faults() - f0));
        if (avg > 0.0 && ms > avg * 2.0 && ms > 8.0 && frames > 30) {
            char evs[160];
            dw_ev_str(s_slow_ev, evs, sizeof evs);
            fprintf(stderr, "  [SPIKE-DRAW] flip %u: slowest draw #%u %.1f ms on the CPU%s;"
                            " programs from the disk cache %u (%.1f ms with misses),"
                            " first draws with a worker's program %u, shaders from the precache %u\n",
                    s_frame, s_slow_draw, s_slow_ms, evs, s_rc_loaded - rl0,
                    s_rc_load_ms - rlms0, s_rc_first - rf0, s_precache_hits - ph0);
            if (s_slow_ms >= 5.0 && s_prof_on) {
                /* Its steps over 1 ms (be_draw's PROF_* split). */
                int k;
                fprintf(stderr, "  [SPIKE-DRAW] flip %u: draw #%u steps:", s_frame, s_slow_draw);
                for (k = 0; k < PROF_N; k++)
                    if (s_slow_prof[k] >= 1.0)
                        fprintf(stderr, " %s %.1f ms", s_prof_name[k], s_slow_prof[k]);
                fprintf(stderr, "\n");
            }
        }
        avg = avg > 0.0 ? avg * 0.95 + ms * 0.05 : ms;
    }
    s_slow_ms = 0.0;
    s_slow_draw = s_slow_ev = 0;
    rl0 = s_rc_loaded; rf0 = s_rc_first; rlms0 = s_rc_load_ms; ph0 = s_precache_hits;
    {
        /* [PERF]: where the frame time went, per second while the rate is
         * under RECOMP_PERF_LOW fps (default 140), otherwise every 10 s:
         * flip-to-flip time, the GPU time of the frame's commands
         * (timestamps), the executor (pushbuffer to D3D11), its draw
         * submission, Present, and draws per frame. A frame whose GPU time
         * is near its flip time is GPU-bound; one whose executor and GPU
         * times are well under it waits on the title's own CPU work. */
        static double w0, wmax, ex0, dr0, pr0;
        static uint64_t sc_sent0, sc_skip0;
        static uint32_t wn, wd0, quiet;
        static int low = -1;
        double span;
        if (low < 0) {
            const char *e = getenv("RECOMP_PERF_LOW");
            low = e ? atoi(e) : 140;
        }
        if (!w0 || ms <= 0.0) {
            wn = 0; wmax = 0.0;
            w0 = now; ex0 = g_nv2a_pb_busy_ms; dr0 = s_st.draw_ms; pr0 = s_st.t_present; wd0 = s_st.draws;
        }
        wn++;
        if (ms > wmax)
            wmax = ms;
        span = now - w0;
        if (span >= 1000.0) {
            double fps = wn * 1000.0 / span;
            quiet++;
            if (fps < low || quiet >= 10 || s_sc.alt || s_latency_alt) {
                fprintf(stderr, "[PERF] %.0f fps over %.1f s (%s): frame %.2f ms (worst %.1f), GPU %.2f ms"
                                " (worst %.1f, %u frames timed), executor %.2f, be_draw %.2f, Present %.2f ms,"
                                " %u draws per frame; state calls %u sent, %u filtered per frame; latency %d\n",
                        fps, span / 1000.0, fps < low ? "low" : "10 s mark", span / wn, wmax,
                        s_ft_gpu_n ? s_ft_gpu_sum / s_ft_gpu_n : 0.0, s_ft_gpu_max, s_ft_gpu_n,
                        (g_nv2a_pb_busy_ms - ex0) / wn, (s_st.draw_ms - dr0) / wn,
                        (s_st.t_present - pr0) / wn, (s_st.draws - wd0) / wn,
                        (uint32_t)((s_sc.sent - sc_sent0) / wn), (uint32_t)((s_sc.skipped - sc_skip0) / wn),
                        s_latency);
                tex_cache_report();
                quiet = 0;
            }
            w0 = now; wn = 0; wmax = 0.0;
            ex0 = g_nv2a_pb_busy_ms; dr0 = s_st.draw_ms; pr0 = s_st.t_present; wd0 = s_st.draws;
            s_ft_gpu_sum = s_ft_gpu_max = 0.0;
            s_ft_gpu_n = 0;
            sc_sent0 = s_sc.sent; sc_skip0 = s_sc.skipped;
            if (s_sc.alt) {
                s_sc.on = !s_sc.on;
                sc_forget();
            }
            if (s_latency_alt)
                latency_set(s_dev, latency_get() == 1 ? 2 : 1);
        }
    }
    draws0 = s_st.draws; dec0 = s_st.tex_decoded; bc0 = s_st.tex_bc; bytes0 = s_st.tex_bytes;
    hash0 = s_st.hashed; mir0 = s_st.mirror_up; vs0 = (uint32_t)s_vsw_done + s_st.vs_compiled;
    rc0 = s_rcp_n; ri0 = s_st.rc_interp; rw0 = s_st.rc_wait; tg0 = s_st.tgt_new[0] + s_st.tgt_new[1]; pb0 = g_nv2a_pb_busy_ms;
    draw0 = s_st.draw_ms;
    tw0 = s_st.t_watch; th0 = s_st.t_hash; td0 = s_st.t_decode; tc0 = s_st.t_create;
    tu0 = s_st.t_upload;
    tm0 = s_st.t_map; tp0 = s_st.t_present; f0 = guest_dirty_faults();
    s_st.t_map_max = 0.0; s_st.t_map_line = 0;
}

static void be_flip_body(const Nv2aGpuSurface *front);

/* The present path and the overlay draw on the context during a flip: the
 * state filter forgets what it knew before and after. */
static void be_flip(const Nv2aGpuSurface *front)
{
    sc_forget();
    be_flip_body(front);
    if (s_dev && recomp_settings_new(&s_settings_seen))
        settings_update();
    sc_forget();
}

static void be_flip_body(const Nv2aGpuSurface *front)
{
    static uint32_t *full, *frame;
    static size_t full_n, frame_n;
    uint32_t w, h, lw, lh, x, y, sx, sy, va;
    static int largest = -1;

    if (largest < 0)
        largest = getenv("RECOMP_NV2A_D3D11_FRONT_LARGEST") != NULL;
    spike_log();
    s_frame++;
    if (s_lists.st.put && !(s_frame & 0xFFFu))
        fprintf(stderr, "  [NV2A-D3D11] index lists: %u put (%.1f MB), %llu drawn from there, started again %u times,"
                " %u drawn the 32-bit way; 32-bit indices %.1f MB\n", s_lists.st.put,
                s_lists.st.bytes16 / 1048576.0, (unsigned long long)s_lists.st.hits, s_lists.st.turns - 1u,
                s_lists.st.wide, s_lists.st.bytes32 / 1048576.0);
    frame_times_flip();
    if (stats_on()) {
        static double prev;
        double now = qpc_ms();
        if (prev)
            s_st.flip_ms_sum += now - prev;
        prev = now;
    }
    {
        static int every = -1;
        if (every < 0) {
            const char *e = getenv("RECOMP_NV2A_D3D11_STATS");
            every = e ? atoi(e) : 0;
        }
        if (every > 0 && s_dev)
            gpu_timer_flip();
        if (every > 0 && s_frame % (uint32_t)every == 0) {
            static ULONGLONG last;
            static uint64_t faults0;
            static double busy0, vsw_ms0;
            static LONG vsw_done0;
            extern double g_nv2a_pb_busy_ms;
            ULONGLONG now = GetTickCount64();
            double n = (double)every;
            fprintf(stderr, "  [NV2A-D3D11] %.2f flips/s; per flip: %.0f draws, %.0f verts, vb %.1f MB, ib %.1f MB, "
                            "ring wraps %.1f, textures %.1f BC + %.1f decoded (%.1f MB), "
                            "window reads waited %u; GPU flip span %.1f ms (max %.1f); "
                            "combiner draws %.0f specialised + %.0f interpreted (%u programs); "
                            "textures hashed %.1f MB; vertex programs compiled %u (%.0f ms); "
                            "write faults %.0f%s; textures clean %.0f written %.0f untracked %.0f; "
                            "cubes hashed %.1f MB (%.0f); undecodable %.0f; mirror uploads %.2f MB; "
                            "constant uploads %.0f; cb maps %.0f; polygon offset %.1f (w-buffered %.1f); be_draw %.2f ms, pushbuffer %.2f ms of %.2f ms\n",
                    last && now > last ? n * 1000.0 / (double)(now - last) : 0.0,
                    s_st.draws / n, s_st.verts / n, s_st.vb / n / 1048576.0, s_st.ib / n / 1048576.0,
                    s_st.wraps / n, s_st.tex_bc / n, s_st.tex_decoded / n,
                    s_st.tex_bytes / n / 1048576.0, s_st.rb_missed,
                    s_st.gpu_frames ? s_st.gpu_ms / s_st.gpu_frames : 0.0, s_st.gpu_ms_max,
                    s_st.rc_spec / n, s_st.rc_interp / n, s_rcp_n, s_st.hashed / n / 1048576.0,
                    s_st.vs_compiled + (uint32_t)(s_vsw_done - vsw_done0),
                    s_st.vs_ms + (s_vsw_ms - vsw_ms0),
                    (double)(guest_dirty_faults() - faults0) / n,
                    !verify_dirty() ? "" : s_st.dirty_missed ? " -- MISSED WRITES" : " (verified)",
                    s_st.tex_clean / n, s_st.tex_written / n, s_st.tex_untracked / n,
                    s_st.hashed_cube / n / 1048576.0, s_st.cube_rehash / n, s_st.tex_failed / n,
                    s_st.mirror_up / n / 1048576.0, s_st.const_up / n, s_st.cb_maps / n,
                    s_st.poly_offset / n, s_st.poly_offset_w / n,
                    s_st.draw_ms / n, (g_nv2a_pb_busy_ms - busy0) / n, s_st.flip_ms_sum / n);
            fprintf(stderr, "  [NV2A-D3D11] vertex bytes copied per flip: %.2f MB with no guest address"
                            " (inline), %.2f MB outside the mirrored window\n",
                    s_st.vb_inline / n / 1048576.0, s_st.vb_outside / n / 1048576.0);
            {
                /* be_draw step by step (the timing itself adds a little to
                 * each), and the batching candidates (bk_note). */
                char line[512];
                int i, len = 0;
                double tot = 0.0;
                for (i = 0; i < PROF_N; i++)
                    tot += s_prof[i];
                for (i = 0; i < PROF_N; i++)
                    len += snprintf(line + len, sizeof line - (size_t)len, " %s %.3f", s_prof_name[i],
                                    s_prof[i] / n);
                fprintf(stderr, "  [NV2A-D3D11] be_draw per flip, ms:%s (sum %.2f, %.2f us a draw)\n", line,
                        tot / n, s_bk_drawn ? tot * 1000.0 / s_bk_drawn : 0.0);
                fprintf(stderr, "  [NV2A-D3D11] batching per flip: %.0f draws, %.0f same as the previous"
                                " (%.0f of them triangle or quad lists), %.0f differ only in vertex constants;"
                                " same-state path %.0f%s (%.0f differed); constant generation misses %.0f\n",
                        s_bk_drawn / n, s_bk_same / n, s_bk_same_list / n, s_bk_consts_only / n,
                        s_same_hits / n, s_same_mode == 2 ? " would be taken" : " taken", s_same_bad / n,
                        s_consts_gen_bad);
                s_same_hits = s_same_bad = 0.0;
                memset(s_prof, 0, sizeof s_prof);
                s_bk_drawn = s_bk_same = s_bk_same_list = s_bk_consts_only = 0.0;
            }
            {
                /* Work nobody used: draws cleared away unread (s_disc), and
                 * register methods that wrote the value already there. */
                extern uint64_t g_nv2a_pb_methods, g_nv2a_pb_same;
                extern uint32_t g_nv2a_pb_same_by[0x800];
                static uint64_t m0, s0;
                char top[512];
                int i, j, len = 0;
                fprintf(stderr, "  [NV2A-D3D11] unused work per flip: %.0f draws cleared unread;", s_disc_total / n);
                for (i = 0; i < 16; i++)
                    if (s_disc[i].n)
                        fprintf(stderr, " %08X %ux%u %.0f", s_disc[i].va, s_disc[i].w, s_disc[i].h,
                                s_disc[i].n / n);
                fprintf(stderr, "; never read since drawn:");
                for (i = 0; i < MAX_TARGETS; i++)
                    if (s_color[i].tex && s_color[i].unread > 1000)
                        fprintf(stderr, " %08X %ux%u (%u draws)", s_color[i].va, s_color[i].w,
                                s_color[i].h, s_color[i].unread);
                fprintf(stderr, "\n");
                top[0] = 0;
                for (j = 0; j < 10; j++) {           /* the ten most repeated methods */
                    uint32_t best = 0, bk = 0;
                    for (i = 0; i < 0x800; i++)
                        if (g_nv2a_pb_same_by[i] > best) { best = g_nv2a_pb_same_by[i]; bk = (uint32_t)i; }
                    if (!best)
                        break;
                    len += snprintf(top + len, sizeof top - (size_t)len, " %04X:%.0f", bk * 4, best / n);
                    g_nv2a_pb_same_by[bk] = 0;
                    if (len >= (int)sizeof top - 16)
                        break;
                }
                fprintf(stderr, "  [NV2A-D3D11] methods per flip: %.0f, %.0f of them wrote the value already"
                                " held; most repeated:%s\n", (g_nv2a_pb_methods - m0) / n,
                        (g_nv2a_pb_same - s0) / n, top);
                memset(g_nv2a_pb_same_by, 0, sizeof g_nv2a_pb_same_by);
                m0 = g_nv2a_pb_methods; s0 = g_nv2a_pb_same;
                s_disc_total = 0;
                memset(s_disc, 0, sizeof s_disc);
            }
            stats_memory(n);
            busy0 = g_nv2a_pb_busy_ms;
            faults0 = guest_dirty_faults();
            vsw_done0 = s_vsw_done;
            vsw_ms0 = s_vsw_ms;
            memset(&s_st, 0, sizeof s_st);
            last = now;
        }
    }
    if (s_frame % 600 == 0) {
        fprintf(stderr, "  [NV2A-D3D11] last 600 flips: %u draws sampled a surface drawn "
                        "on the GPU (%u the one they drew into, %.1f Mpixel copied for them);"
                        " largest 0x%08X %ux%u; shown 0x%08X%s\n",
                s_rt_samples, s_self_draws, s_self_px / 1e6, front->color_va, front->width, front->height,
                front->scanout_va ? front->scanout_va : s_last_va,
                front->scanout_va ? " (the swap's framebuffer)" : " (last drawn)");
        fprintf(stderr, "  [NV2A-D3D11] depth-tested draws by zeta format: none %u, Z16 %u, "
                        "Z24S8 %u; clip %.1f..%.1f\n", s_zdiag_fmt[0], s_zdiag_fmt[1],
                s_zdiag_fmt[2], s_zdiag_min, s_zdiag_max);
        memset(s_zdiag_fmt, 0, sizeof s_zdiag_fmt);
        s_rt_samples = s_self_draws = 0;
        s_self_px = 0.0;
    }
    if (s_dev)
        dump_targets(front);
    if (!s_dev || !front->color_va)
        return;
    sx = front->aa_sx ? front->aa_sx : 1;
    sy = front->aa_sy ? front->aa_sy : 1;
    w = front->swizzled ? front->swz_width : front->width;
    h = front->swizzled ? front->swz_height : front->height;
    va = front->color_va;
    if (front->scanout_va && !largest) {
        /* The framebuffer the title swapped to, as the display scans it out:
         * a target drawn on the GPU at that address, whole. */
        int i;
        for (i = 0; i < MAX_TARGETS; i++) {
            const Target *t = &s_color[i];
            if (t->tex && t->va == front->scanout_va) {
                va = t->va; w = t->w; h = t->h;
                sx = sy = 1;
                break;
            }
        }
        if (i == MAX_TARGETS)
            va = 0;
    }
    if ((!front->scanout_va || !va) && s_last_va && !largest) {
        /* The last draw's surface, whole; a 2x-wide frame is halved by the
         * window (xbox_FramebufferWindowPresentPixels). */
        va = s_last_va; w = s_last_w; h = s_last_h;
        sx = sy = 1;
    }
    if (!va)
        va = front->color_va;
    {
        int i;
        for (i = 0; i < MAX_TARGETS; i++)
            if (s_color[i].tex && s_color[i].va == va) {
                s_color[i].unread = 0;
                if (present_target(&s_color[i], w / sx, h / sy))
                    return;
                break;
            }
    }
    if (!read_frame_async(va, w, h, &full, &full_n, &w, &h))
        return;
    lw = w / sx; lh = h / sy;
    if (!lw || !lh)
        return;
    if ((size_t)lw * lh > frame_n) {
        free(frame);
        frame_n = 0;
        frame = (uint32_t *)malloc((size_t)lw * lh * 4);
        if (!frame)
            return;
        frame_n = (size_t)lw * lh;
    }
    /* One sample per logical pixel, the top-left one, as the window takes
     * it from an anti-aliased guest surface; a box-filtered resolve on the
     * GPU is phase D. */
    for (y = 0; y < lh; y++)
        for (x = 0; x < lw; x++)
            frame[(size_t)y * lw + x] = full[(size_t)y * sy * w + (size_t)x * sx] | 0xFF000000u;
    xbox_FramebufferWindowPresentPixels(frame, lw, lh);
}

static const Nv2aGpuBackend s_vtbl = {
    be_clear, be_draw, be_flip, nv2a_d3d11_read_surface, NULL,
    NV2A_GPU_NARROW_INDICES, NV2A_GPU_INDEX_LISTS, NV2A_GPU_ANY_THREAD
};

const Nv2aGpuBackend *nv2a_d3d11_backend(void)
{
    return &s_vtbl;
}

int nv2a_d3d11_install_from_env(void)
{
    const char *e = getenv("RECOMP_NV2A_BACKEND");

    if (!e || _stricmp(e, "d3d11") != 0)
        return 0;
    nv2a_gpu_backend_register(&s_vtbl);
    fprintf(stderr, "  [NV2A-D3D11] GPU back end selected (RECOMP_NV2A_BACKEND=d3d11)\n");
    return 1;
}

/* Combiner self-test: `n` random register-combiner configurations, each run
 * once through ps_rc on one pixel and once through nv2a_rc_eval (the CPU
 * path's evaluator) with the same inputs -- diffuse, specular, fog colour and
 * four 1x1 textures. Prints the first mismatches and returns how many
 * configurations differ by more than 2/255 in any channel. */
static uint32_t rct_rand(uint32_t *s)
{
    *s = *s * 1664525u + 1013904223u;
    return *s >> 8;
}

static uint32_t rct_input(uint32_t *s, int final_extra)
{
    static const uint8_t regs[] = { 0, 1, 2, 3, 4, 5, 8, 9, 10, 11, 12, 13, 14, 15 };
    uint32_t r = regs[rct_rand(s) % (final_extra ? 14 : 12)];
    return r | ((rct_rand(s) & 1) << 4) | ((rct_rand(s) % 8) << 5);
}

static uint32_t rct_output_regs(uint32_t *s)
{
    static const uint8_t dst[] = { 0, 4, 5, 8, 9, 10, 11, 12, 13 };
    return dst[rct_rand(s) % 9];
}

typedef struct {
    ID3D11Texture2D *tex[4], *rt, *stage;
    ID3D11ShaderResourceView *srv[4];
    ID3D11RenderTargetView *rtv;
    ID3D11SamplerState *smp[4];
    ID3D11VertexShader *vs;
    ID3D11Buffer *cbt;
} RcTestRes;

/* Configurations the self-test also runs as specialised programs, each
 * compiled on the spot. */
#define RC_SELFTEST_SPEC 150

/* One configuration through ps_rc on one pixel: the interpreter, or (spec)
 * the configuration's specialised program. */
static void rct_gpu(const Nv2aCombiner *rc, const float v0[4], const float v1[4],
                const float fog[4], const uint32_t texel[4], const RcTestRes *x,
                int spec, float gpu[4])
{
    CbRc r;
    CbPix pc;
    D3D11_VIEWPORT vp;
    D3D11_MAPPED_SUBRESOURCE m;
    ID3D11PixelShader *ps = NULL;
    float vin[12];
    uint32_t j;

    memset(&r, 0, sizeof r);
    memcpy(r.cicw, rc->color_icw, sizeof r.cicw); memcpy(r.aicw, rc->alpha_icw, sizeof r.aicw);
    memcpy(r.cocw, rc->color_ocw, sizeof r.cocw); memcpy(r.aocw, rc->alpha_ocw, sizeof r.aocw);
    for (j = 0; j < 8; j++) { nv2a_rc_unpack(rc->factor0[j], r.f0[j]); nv2a_rc_unpack(rc->factor1[j], r.f1[j]); }
    nv2a_rc_unpack(rc->final_c0, r.fc0); nv2a_rc_unpack(rc->final_c1, r.fc1);
    memcpy(r.fogc, fog, 12);
    r.misc[0] = rc->final0; r.misc[1] = rc->final1; r.misc[2] = rc->control; r.misc[3] = rc->stage_program;
    for (j = 0; j < 4; j++) { r.ts[j][0] = r.ts[j][1] = 1.0f; }
    if (spec) {
        uint32_t key[RC_KEY_WORDS];
        rc_key(r.cicw, r.aicw, r.cocw, r.aocw, r.misc, r.fog, r.ts, key);
        if (!(ps = rc_compile(key, 0))) {
            gpu[0] = gpu[1] = gpu[2] = gpu[3] = -1.0f;    /* reported as a difference */
            return;
        }
    }
    upload(s_cb_rc, &r, sizeof r);
    memset(&pc, 0, sizeof pc);
    upload(s_cb_pix, &pc, sizeof pc);
    memcpy(vin, v0, 16); memcpy(vin + 4, v1, 16);
    vin[8] = vin[9] = vin[10] = vin[11] = 0.0f;
    upload(x->cbt, vin, 48);
    for (j = 0; j < 4; j++)
        ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)x->tex[j], 0, NULL, &texel[j], 4, 0);

    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &x->rtv, NULL);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, NULL, 0);
    set_raster(D3D11_CULL_NONE, 0, 1, 0, 0.0f);
    set_scissor(0, 0, 1, 1);
    vp.TopLeftX = vp.TopLeftY = 0; vp.Width = vp.Height = 1; vp.MinDepth = 0; vp.MaxDepth = 1;
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, x->vs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 6, 1, &x->cbt);
    ID3D11DeviceContext_PSSetShader(s_ctx, ps ? ps : s_ps_rc, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 3, 1, &s_cb_pix);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 5, 1, &s_cb_rc);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 4, x->srv);
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 4, x->smp);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)x->stage, (ID3D11Resource *)x->rt);
    memset(gpu, 0, 16);
    if (SUCCEEDED(map_timed(s_ctx, (ID3D11Resource *)x->stage, 0, D3D11_MAP_READ, 0, &m))) {
        memcpy(gpu, m.pData, 16);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)x->stage, 0);
    }
    if (ps)
        ID3D11PixelShader_Release(ps);
}

/* Every attribute format and size, at every byte alignment and with a stride
 * that is not a multiple of 4, pulled through upload_geometry and nv_attr and
 * compared with nv2a_gpu_attr_decode. Returns the mismatches, -1 if not run. */
int nv2a_d3d11_attr_selftest(uint32_t seed, int verbose)
{
    static const char tail[] =
        "struct AtOut { float4 pos : SV_Position; float4 v : TEXCOORD0; };\n"
        "AtOut vs_attrtest(VSIn i) {\n"
        "    float4 v[16]; AtOut o; nv_inputs(i, v);\n"
        "    o.pos = float4(-1.0 + (2.0 * i.vid + 1.0) / 8.0, 0, 0.5, 1); o.v = v[3];\n"
        "    return o;\n"
        "}\n"
        "float4 ps_attrtest(AtOut i) : SV_Target { return i.v; }\n";
    static const uint32_t types[] = { 0, 1, 2, 4, 5, 6, 3 };
    enum { NV = 8 };
    uint8_t bytes[4 + NV * 23 + 32];
    uint32_t ix[3] = { 0, 1, 2 }, sd = seed ? seed : 1, nidx, ti, size, al, v, k;
    char *src;
    size_t len = sizeof s_prelude - 1 + sizeof tail - 1;
    ID3DBlob *vb, *pb;
    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    ID3D11Texture2D *rt = NULL, *stage = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    D3D11_TEXTURE2D_DESC td;
    D3D11_VIEWPORT vp;
    Nv2aGpuDraw d;
    int bad = 0;

    if (!ready() || !(src = (char *)malloc(len + 1)))
        return -1;
    memcpy(src, s_prelude, sizeof s_prelude - 1);
    memcpy(src + sizeof s_prelude - 1, tail, sizeof tail);
    vb = compile(src, len, "vs_attrtest", "vs_4_0", NULL);
    pb = compile(src, len, "ps_attrtest", "ps_4_0", NULL);
    free(src);
    if (vb) ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(vb),
                                            ID3D10Blob_GetBufferSize(vb), NULL, &vs);
    if (pb) ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(pb),
                                           ID3D10Blob_GetBufferSize(pb), NULL, &ps);
    if (vb) ID3D10Blob_Release(vb);
    if (pb) ID3D10Blob_Release(pb);
    ZeroMemory(&td, sizeof td);
    td.Width = NV; td.Height = 1; td.MipLevels = td.ArraySize = 1; td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &rt);
    if (rt) ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)rt, NULL, &rtv);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &stage);
    if (!vs || !ps || !rtv || !stage) {
        bad = -1;
        goto out;
    }
    for (ti = 0; ti < sizeof types / sizeof types[0]; ti++)
        for (size = 1; size <= 4; size++)
            for (al = 0; al < 4; al++) {
                float gpu[NV][4];
                D3D11_MAPPED_SUBRESOURCE m;
                static const float zero[4] = { 0, 0, 0, 0 };
                uint32_t stride = 4u * size + 3u;     /* odd: every alignment */
                for (k = 0; k < sizeof bytes; k++) {
                    sd = sd * 1103515245u + 12345u;
                    bytes[k] = (uint8_t)(sd >> 16);
                }
                /* Floats: finite values only, so a NaN cannot hide a match. */
                if (types[ti] == 2)
                    for (v = 0; v < NV; v++)
                        for (k = 0; k < size; k++)
                            bytes[al + v * stride + 4 * k + 3] &= 0x3F;
                memset(&d, 0, sizeof d);
                d.primitive = 5; d.indices = ix; d.index_count = 3; d.vertex_count = NV;
                for (k = 0; k < NV2A_GPU_ATTRS; k++)
                    d.attr[k].current[3] = 1.0f;
                d.attr[3].type = types[ti]; d.attr[3].size = size; d.attr[3].stride = stride;
                d.attr[3].data = bytes + al; d.attr[3].span = NV * stride;
                d.attr[0].current[0] = 7.0f;          /* an attribute without an array */
                if (!upload_geometry(&d, &nidx) || !bind_vertices()) {
                    bad = -1;
                    goto out;
                }
                ID3D11DeviceContext_ClearRenderTargetView(s_ctx, rtv, zero);
                ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &rtv, NULL);
                ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFFu);
                ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, NULL, 0);
                ID3D11DeviceContext_RSSetState(s_ctx, NULL);
                vp.TopLeftX = 0; vp.TopLeftY = 0; vp.Width = NV; vp.Height = 1;
                vp.MinDepth = 0; vp.MaxDepth = 1;
                ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
                set_scissor(0, 0, NV, 1);
                ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
                ID3D11DeviceContext_VSSetShader(s_ctx, vs, NULL, 0);
                ID3D11DeviceContext_PSSetShader(s_ctx, ps, NULL, 0);
                ID3D11DeviceContext_Draw(s_ctx, NV, 0);
                ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)stage, (ID3D11Resource *)rt);
                if (FAILED(map_timed(s_ctx, (ID3D11Resource *)stage, 0, D3D11_MAP_READ, 0, &m))) {
                    bad = -1;
                    goto out;
                }
                memcpy(gpu, m.pData, sizeof gpu);
                ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)stage, 0);
                for (v = 0; v < NV; v++) {
                    float cpu[4];
                    int diff = 0;
                    nv2a_gpu_attr_decode(types[ti], size, bytes + al + v * stride, cpu);
                    for (k = 0; k < 4; k++) {
                        float e = cpu[k] - gpu[v][k], mag = cpu[k] < 0 ? -cpu[k] : cpu[k];
                        if ((e < 0 ? -e : e) > 1e-6f * (mag > 1.0f ? mag : 1.0f))
                            diff = 1;
                    }
                    if (diff && bad++ < verbose)
                        fprintf(stderr, "  [ATTR-SELFTEST] type %u size %u align %u v%u: cpu %g %g %g %g"
                                        " gpu %g %g %g %g\n", types[ti], size, al, v, cpu[0], cpu[1],
                                cpu[2], cpu[3], gpu[v][0], gpu[v][1], gpu[v][2], gpu[v][3]);
                }
            }
out:
    if (vs) ID3D11VertexShader_Release(vs);
    if (ps) ID3D11PixelShader_Release(ps);
    if (rtv) ID3D11RenderTargetView_Release(rtv);
    if (rt) ID3D11Texture2D_Release(rt);
    if (stage) ID3D11Texture2D_Release(stage);
    return bad;
}

int nv2a_d3d11_rc_selftest(int n, uint32_t seed, int verbose)
{
    static const uint8_t maps[] = { 0x00, 0x08, 0x10, 0x18, 0x20, 0x30 };
    D3D11_TEXTURE2D_DESC td;
    ID3D11Texture2D *tex[4] = { 0 }, *rt = NULL, *stage = NULL;
    ID3D11ShaderResourceView *srv[4] = { 0 };
    ID3D11RenderTargetView *rtv = NULL;
    ID3D11SamplerState *smp[4] = { 0 };
    ID3D11VertexShader *vs = NULL;
    ID3D11Buffer *cbt = NULL;
    RcTestRes rs;
    ID3DBlob *blob;
    D3D11_SAMPLER_DESC sd;
    D3D11_VIEWPORT vp;
    char *src;
    size_t len;
    int i, bad = -1, k;
    uint32_t s = seed ? seed : 1;

    if (!ready() || !s_ps_rc)
        return -1;
    len = sizeof s_prelude - 1 + sizeof s_builtin - 1;
    if (!(src = (char *)malloc(len + 1)))
        return -1;
    memcpy(src, s_prelude, sizeof s_prelude - 1);
    memcpy(src + sizeof s_prelude - 1, s_builtin, sizeof s_builtin);
    blob = compile(src, len, "vs_rctest", "vs_4_0", NULL);
    free(src);
    if (!blob)
        return -1;
    ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(blob),
                                    ID3D10Blob_GetBufferSize(blob), NULL, &vs);
    ID3D10Blob_Release(blob);
    ZeroMemory(&td, sizeof td);
    td.Width = td.Height = 1; td.MipLevels = td.ArraySize = 1; td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    for (i = 0; i < 4; i++) {
        ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &tex[i]);
        if (tex[i]) ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)tex[i], NULL, &srv[i]);
    }
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &rt);
    if (rt) ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)rt, NULL, &rtv);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &stage);
    ZeroMemory(&sd, sizeof sd);
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    for (i = 0; i < 4; i++)
        ID3D11Device_CreateSamplerState(s_dev, &sd, &smp[i]);
    cbt = make_cb(48);
    for (i = 0; i < 4; i++) { rs.tex[i] = tex[i]; rs.srv[i] = srv[i]; rs.smp[i] = smp[i]; }
    rs.rt = rt; rs.stage = stage; rs.rtv = rtv; rs.vs = vs; rs.cbt = cbt;
    if (!vs || !srv[3] || !rtv || !stage || !smp[3] || !cbt)
        goto out;

    bad = 0;
    for (k = 0; k < n; k++) {
        Nv2aCombiner rc;
        CbRc r;
        CbPix pc;
        float v0[4], v1[4], fogc[4], fog[4], t[4][4], cpu[4], gpu[4], vin[12];
        uint32_t texel[4], st, fogw, j;
        D3D11_MAPPED_SUBRESOURCE m;
        float worst = 0.0f;

        memset(&rc, 0, sizeof rc);
        rc.control = (1 + rct_rand(&s) % 8) | ((rct_rand(&s) & 1) ? 0x100u : 0)
                   | ((rct_rand(&s) & 1) ? 0x1000u : 0) | ((rct_rand(&s) & 1) ? 0x10000u : 0);
        for (st = 0; st < 8; st++) {
            rc.color_icw[st] = rct_input(&s, 0) << 24 | rct_input(&s, 0) << 16
                             | rct_input(&s, 0) << 8 | rct_input(&s, 0);
            rc.alpha_icw[st] = rct_input(&s, 0) << 24 | rct_input(&s, 0) << 16
                             | rct_input(&s, 0) << 8 | rct_input(&s, 0);
            rc.color_ocw[st] = rct_output_regs(&s) | rct_output_regs(&s) << 4
                             | rct_output_regs(&s) << 8
                             | (uint32_t)((rct_rand(&s) & 7) | maps[rct_rand(&s) % 6]
                                          | (rct_rand(&s) & 0xC0)) << 12;
            rc.alpha_ocw[st] = rct_output_regs(&s) | rct_output_regs(&s) << 4
                             | rct_output_regs(&s) << 8
                             | (uint32_t)((rct_rand(&s) & 4) | maps[rct_rand(&s) % 6]) << 12;
            rc.factor0[st] = rct_rand(&s) << 8 | (rct_rand(&s) & 0xFF);
            rc.factor1[st] = rct_rand(&s) << 8 | (rct_rand(&s) & 0xFF);
        }
        if (rct_rand(&s) & 3) {
            rc.final0 = rct_input(&s, 1) << 24 | rct_input(&s, 1) << 16
                      | rct_input(&s, 1) << 8 | rct_input(&s, 1);
            rc.final1 = rct_input(&s, 1) << 24 | rct_input(&s, 1) << 16
                      | rct_input(&s, 1) << 8 | (rct_rand(&s) & 0xE0);
        }
        rc.final_c0 = rct_rand(&s) << 8 | (rct_rand(&s) & 0xFF);
        rc.final_c1 = rct_rand(&s) << 8 | (rct_rand(&s) & 0xFF);
        rc.stage_program = 1 | 1 << 5 | 1 << 10 | 1 << 15;     /* all four 2D */
        for (j = 0; j < 4; j++) {
            v0[j] = (float)(rct_rand(&s) % 256) / 255.0f;
            v1[j] = (float)(rct_rand(&s) % 256) / 255.0f;
            texel[j] = rct_rand(&s) << 8 | (rct_rand(&s) & 0xFF);
            nv2a_rc_unpack(texel[j], t[j]);
        }
        fogw = rct_rand(&s) << 8 | (rct_rand(&s) & 0xFF);
        nv2a_rc_unpack(fogw, fogc);
        fog[0] = fogc[2]; fog[1] = fogc[1]; fog[2] = fogc[0]; fog[3] = 1.0f;  /* R in bits 0-7 */
        nv2a_rc_eval(&rc, v0, v1, fog, (const float (*)[4])t, cpu);

        rct_gpu(&rc, v0, v1, fog, texel, &rs, 0, gpu);
        for (j = 0; j < 4; j++) {
            float dlt = gpu[j] > cpu[j] ? gpu[j] - cpu[j] : cpu[j] - gpu[j];
            if (dlt > worst) worst = dlt;
        }
        if (k < RC_SELFTEST_SPEC) {
            /* The same configuration as a specialised program (rc_program). */
            float sp[4];
            rct_gpu(&rc, v0, v1, fog, texel, &rs, 1, sp);
            for (j = 0; j < 4; j++) {
                float dlt = sp[j] > cpu[j] ? sp[j] - cpu[j] : cpu[j] - sp[j];
                if (dlt > worst) worst = dlt;
            }
            if (worst > 2.0f / 255.0f && bad < verbose)
                fprintf(stderr, "  [RC-SELFTEST] #%d specialised: %.3f %.3f %.3f %.3f\n",
                        k, sp[0], sp[1], sp[2], sp[3]);
        }
        if (worst > 2.0f / 255.0f) {
            if (bad < verbose)
                fprintf(stderr, "  [RC-SELFTEST] #%d differs by %.3f: gpu %.3f %.3f %.3f %.3f cpu %.3f %.3f %.3f %.3f"
                                " | control %08X final %08X %08X\n", k, worst,
                        gpu[0], gpu[1], gpu[2], gpu[3], cpu[0], cpu[1], cpu[2], cpu[3],
                        rc.control, rc.final0, rc.final1);
            if (bad < verbose) {
                /* The first stage count and register at which the two
                 * disagree. Each register is read out through a final
                 * combiner of D = reg (signed identity), G = reg.a, so any
                 * register a stage wrote is compared, not only r0. */
                static const uint8_t regs[] = { 12, 13, 4, 5, 8, 9, 10, 11 };
                Nv2aCombiner cut = rc;
                uint32_t kk, nst = rc.control & 0xFF, ri = 0;
                int found = 0;
                /* out = B * A + C * (1 - A) with A = c0 = 0.5, B = reg (signed
                 * identity; alpha replicated on odd passes), C = 1: 0.5 + reg / 2,
                 * so negative registers show too. */
                cut.final_c0 = 0x80808080u;
                for (kk = 0; kk <= nst && !found; kk++) {
                    for (ri = 0; ri < 16 && !found; ri++) {
                        float g2[4], c2[4], w2 = 0.0f;
                        uint32_t reg = regs[ri >> 1] | ((ri & 1) ? 0x10u : 0) | 0xC0u;
                        cut.control = (rc.control & ~0xFFu) | kk;
                        cut.final0 = 1u << 24 | reg << 16 | 0x20u << 8;
                        cut.final1 = 0;
                        nv2a_rc_eval(&cut, v0, v1, fog, (const float (*)[4])t, c2);
                        rct_gpu(&cut, v0, v1, fog, texel, &rs, 0, g2);
                        for (j = 0; j < 3; j++) {
                            float dd = g2[j] > c2[j] ? g2[j] - c2[j] : c2[j] - g2[j];
                            if (dd > w2) w2 = dd;
                        }
                        if (w2 > 2.0f / 255.0f) {
                            found = 1;
                            fprintf(stderr, "  [RC-SELFTEST]   after %u stage(s) register %u%s differs (0.5 + r/2):"
                                            " gpu %.3f %.3f %.3f cpu %.3f %.3f %.3f\n", kk, regs[ri >> 1],
                                    (ri & 1) ? ".a" : ".rgb", g2[0], g2[1], g2[2], c2[0], c2[1], c2[2]);
                            if (kk)
                                fprintf(stderr, "  [RC-SELFTEST]   stage %u: color icw %08X ocw %08X alpha icw %08X"
                                                " ocw %08X control %08X\n", kk - 1, rc.color_icw[kk - 1],
                                        rc.color_ocw[kk - 1], rc.alpha_icw[kk - 1], rc.alpha_ocw[kk - 1],
                                        rc.control);
                        }
                    }
                }
                if (!found)
                    fprintf(stderr, "  [RC-SELFTEST]   every register agrees after the general stages:"
                                    " the final combiner differs (final %08X %08X)\n", rc.final0, rc.final1);
            }
            bad++;
        }
    }
out:
    for (i = 0; i < 4; i++) {
        if (srv[i]) ID3D11ShaderResourceView_Release(srv[i]);
        if (tex[i]) ID3D11Texture2D_Release(tex[i]);
        if (smp[i]) ID3D11SamplerState_Release(smp[i]);
    }
    if (rtv) ID3D11RenderTargetView_Release(rtv);
    if (rt) ID3D11Texture2D_Release(rt);
    if (stage) ID3D11Texture2D_Release(stage);
    if (vs) ID3D11VertexShader_Release(vs);
    if (cbt) ID3D11Buffer_Release(cbt);
    fprintf(stderr, "  [RC-SELFTEST] %d of %d combiner configurations differ from nv2a_rc_eval\n",
            bad, n);
    return bad;
}

void nv2a_d3d11_stats(uint32_t *draws, uint32_t *dropped, uint32_t *programs)
{
    if (draws) *draws = s_draws;
    if (dropped) *dropped = s_dropped;
    if (programs) *programs = s_programs;
}

void nv2a_d3d11_list_stats(Nv2aD3d11ListStats *out)
{
    *out = s_lists.st;
}

void nv2a_d3d11_shutdown(void)
{
    int i, j;

    if (!tex_pack_stop())
        ID3D11Device_AddRef(s_dev);     /* a thread stuck in a read may still use it */
    for (i = 0; i < (int)s_packed_n; i++)
        ID3D11ShaderResourceView_Release(s_packed[i].srv);
    s_packed_n = s_packed_old = 0;
    for (i = 0; i < MAX_TARGETS; i++) {
        target_release(&s_color[i]);
        target_release(&s_depth[i]);
    }
    for (i = 0; i < MAX_TEXTURES; i++) {
        if (s_tex[i].srv) ID3D11ShaderResourceView_Release(s_tex[i].srv);
        if (s_tex[i].tex) ID3D11Resource_Release(s_tex[i].tex);
    }
    memset(s_tex, 0, sizeof s_tex);
    s_tex_index_stale = 1;
    for (i = 0; i < MAX_CUBES; i++)
        cube_release(&s_cube[i]);
    vs_worker_stop();
    for (i = 0; i < s_nprog; i++)
        if (s_prog[i].vs) ID3D11VertexShader_Release(s_prog[i].vs);
    s_nprog = 0;
    s_plast_vs = NULL;
    s_consts_have = 0;
    s_consts_gen_ok = 0;
    for (i = 0; i < CB_SHADOWS; i++)
        free(s_cbs[i].data);
    memset(s_cbs, 0, sizeof s_cbs);
    rc_programs_release();
    precache_release();
#define REL(arr, n) do { for (i = 0; i < n; i++) IUnknown_Release((IUnknown *)arr[i].o); n = 0; } while (0)
    REL(s_blend, s_nblend); REL(s_dss, s_ndss); REL(s_rast, s_nrast); REL(s_samp, s_nsamp);
#undef REL
#define RELP(p, T) do { if (p) { T##_Release(p); p = NULL; } } while (0)
    for (i = 0; i < READBACK_N; i++)
        if (s_rb[i].tex) ID3D11Texture2D_Release(s_rb[i].tex);
    memset(s_rb, 0, sizeof s_rb);
    s_rb_next = 0;
    for (i = 0; i < FRAME_TIMER_N; i++) {
        if (s_ft[i].disjoint) ID3D11Query_Release(s_ft[i].disjoint);
        if (s_ft[i].begin) ID3D11Query_Release(s_ft[i].begin);
        if (s_ft[i].end) ID3D11Query_Release(s_ft[i].end);
        for (j = 0; j < FT_SEGS; j++)
            if (s_ft[i].seg[j]) ID3D11Query_Release(s_ft[i].seg[j]);
    }
    memset(s_ft, 0, sizeof s_ft);
    for (i = 0; i < GPU_TIMER_N; i++) {
        if (s_gt[i].disjoint) ID3D11Query_Release(s_gt[i].disjoint);
        if (s_gt[i].begin) ID3D11Query_Release(s_gt[i].begin);
        if (s_gt[i].end) ID3D11Query_Release(s_gt[i].end);
    }
    memset(s_gt, 0, sizeof s_gt);
    s_gt_next = 0;
    RELP(s_vb, ID3D11Buffer); RELP(s_ib, ID3D11Buffer);
    s_vb_bytes = s_ib_bytes = 0;
    s_vb_pos = s_ib_pos = 0;
    RELP(s_lists.ib, ID3D11Buffer);
    memset(&s_lists, 0, sizeof s_lists);
    s_draw_ib = NULL;
    RELP(s_cb_frame, ID3D11Buffer); RELP(s_cb_consts, ID3D11Buffer);
    RELP(s_cb_ffp, ID3D11Buffer); RELP(s_cb_pix, ID3D11Buffer); RELP(s_cb_clear, ID3D11Buffer); RELP(s_cb_rc, ID3D11Buffer);
    RELP(s_vb_srv, ID3D11ShaderResourceView); RELP(s_cb_attr, ID3D11Buffer);
    RELP(s_mirror_srv, ID3D11ShaderResourceView); RELP(s_mirror, ID3D11Buffer);
    free(s_mirror_gen); s_mirror_gen = NULL; s_mirror_state = 0;
    RELP(s_chain_rtv, ID3D11RenderTargetView); RELP(s_chain, IDXGISwapChain);
    s_chain_failed = 0;
    RELP(s_vs_blit, ID3D11VertexShader); RELP(s_ps_blit, ID3D11PixelShader);
    RELP(s_ps_blitz, ID3D11PixelShader); RELP(s_ps_depth, ID3D11PixelShader);
    menu_release();
    RELP(s_ps_ov, ID3D11PixelShader); RELP(s_cb_ov, ID3D11Buffer);
    RELP(s_ov_srv, ID3D11ShaderResourceView); RELP(s_ov_tex, ID3D11Texture2D);
    s_ov_live = s_ov_failed = 0; s_ov_tw = s_ov_th = 0;
    RELP(s_smp_linear, ID3D11SamplerState);
    RELP(s_vs_ffp, ID3D11VertexShader); RELP(s_vs_clear, ID3D11VertexShader);
    RELP(s_ps_plain, ID3D11PixelShader); RELP(s_ps_tex, ID3D11PixelShader); RELP(s_ps_rc, ID3D11PixelShader);
    RELP(s_ps_plain_w, ID3D11PixelShader); RELP(s_ps_tex_w, ID3D11PixelShader);
    RELP(s_ps_rc_w, ID3D11PixelShader);
    s_wdepth = 0;
    memset(&s_frame_cb, 0, sizeof s_frame_cb);
    RELP(s_ps_clear, ID3D11PixelShader);
    RELP(s_ctx, ID3D11DeviceContext); RELP(s_dev, ID3D11Device);
#undef RELP
}

int nv2a_d3d11_bc_volume_selftest(const Nv2aGpuTexture *t, const uint32_t *ref)
{
    D3D11_TEXTURE3D_DESC vd;
    ID3D11Texture3D *tex = NULL, *stage = NULL;
    D3D11_MAPPED_SUBRESOURCE m;
    DXGI_FORMAT bc;
    uint32_t block = t->color == 0x0C ? 8u : 16u, bw, bh, x, y, z, px;
    uint8_t *slice = NULL;
    int bad = -1;

    if (!ready() || (bc = bc_format(t)) == DXGI_FORMAT_UNKNOWN || t->depth < 2)
        return -1;
    bw = (t->width + 3) / 4; bh = (t->height + 3) / 4;
    ZeroMemory(&vd, sizeof vd);
    vd.Width = t->width; vd.Height = t->height; vd.Depth = t->depth;
    vd.MipLevels = 1; vd.Format = bc;
    vd.Usage = D3D11_USAGE_DEFAULT; vd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture3D(s_dev, &vd, NULL, &tex)))
        goto out;
    vd.Usage = D3D11_USAGE_STAGING; vd.BindFlags = 0; vd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(ID3D11Device_CreateTexture3D(s_dev, &vd, NULL, &stage)))
        goto out;
    bc_upload_volume((ID3D11Resource *)tex, t, 1);
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)stage, (ID3D11Resource *)tex);
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)stage, 0, D3D11_MAP_READ, 0, &m)))
        goto out;
    slice = (uint8_t *)malloc((size_t)bw * bh * block);
    bad = 0;
    for (z = 0; slice && z < t->depth; z++) {
        /* The slice's blocks packed as one 2D image, then decoded texel by
         * texel and compared with the CPU path's volume decode. */
        for (y = 0; y < bh; y++)
            memcpy(slice + (size_t)y * bw * block,
                   (uint8_t *)m.pData + (size_t)z * m.DepthPitch + (size_t)y * m.RowPitch,
                   (size_t)bw * block);
        for (y = 0; y < t->height; y++)
            for (x = 0; x < t->width; x++)
                if (!d3d8_dxt_decode_texel(slice, t->color, x, y, t->width, &px)
                    || px != ref[((size_t)z * t->height + y) * t->width + x])
                    bad++;
    }
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)stage, 0);
out:
    free(slice);
    if (stage) ID3D11Texture3D_Release(stage);
    if (tex) ID3D11Texture3D_Release(tex);
    return bad;
}
#endif /* _WIN32 */
