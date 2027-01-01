/* See pb_path.h. The executor is included, not linked, so that its own state
 * can be hashed; the walker is its own object, as in the runtime. */
#include "nv2a_pb_exec.c"
#include "pb_path.h"

extern void nv2a_pb_scan(uint32_t put_phys);
extern void nv2a_pb_resync(uint32_t get_phys);
extern void nv2a_pb_scan_segment(uint32_t start_va, uint32_t end_va);

static PbpHost h;
static PbpEvent *s_ev;
static uint32_t s_ev_n, s_ev_room, s_ack_n;
static uint32_t s_latch_word;
static uint32_t s_narrow_draws;         /* handed over with indices16 */
static uint32_t s_wide_draws;

/* ---- the runtime ---- */
uint32_t g_xbox_contig_size = 64u << 20;
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
ptrdiff_t g_xbox_mem_offset;
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)h.base; }
uintptr_t xbox_GuestHostAddress(uint32_t va) { return (uintptr_t)h.base + va; }
uint32_t xbox_ContiguousAllocatedBytes(void) { return h.contig_used; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
uint32_t xbox_Nv2aFenceWordVa(void) { return h.fence_va; }
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_Nv2aFrameCounterFlip(void) {}
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
int xbox_Nv2aSwMethodEnabled(void) { return 1; }
int xbox_Nv2aPgraphRaise(uint32_t trapped_addr, uint32_t data) { (void)trapped_addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
void recomp_snapshot_note_frame(void) {}
unsigned long recomp_snapshot_frames(void) { return 0; }
void host_stacks_log(const char *tag, unsigned long focus_tid, int all) { (void)tag; (void)focus_tid; (void)all; }
int xbox_HostSpinAllowed(void) { return 1; }
void xbox_Nv2aAckBusyBits(void) { s_ack_n++; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset)
{
    static uint32_t other;
    return offset == 0x800044u ? h.user_get : offset == 0x400B10u ? h.latch : &other;
}

/* ---- the record ---- */
static uint32_t mix(uint32_t s, uint32_t v) { s ^= v; s *= 0x01000193u; return s ^ (s >> 15); }
static uint32_t hash(uint32_t s, const void *p, size_t bytes)
{
    const uint8_t *b = (const uint8_t *)p;
    for (; bytes >= 4; bytes -= 4, b += 4) {
        uint32_t v;
        memcpy(&v, b, 4);
        s = mix(s, v);
    }
    while (bytes--)
        s = mix(s, *b++);
    return s;
}
#define H(s, x) (s) = hash((s), &(x), sizeof(x))

/* A register file; with lists on one side not all indices go through the two
 * methods that take them, and what is left there differs. */
static uint32_t hash_regs(uint32_t s, const uint32_t *reg)
{
    const uint32_t a = 0x1800 / 4, b = 0x1808 / 4;

    /* A copy of the whole file is as old as the last write that raised its
     * number: vertex data and what starts a draw do not, and nobody reads
     * them there (nv2a_pb_exec.c, RECOMP_PB_REG_DELTA). Nor are they in the
     * records of a pipeline that is compared with draws made without one. */
    if (h.switched || (h.piped && !pl_reg_delta())) {
        s = hash(s, reg, 0x1500);
        return hash(s, reg + 0x1B00 / 4, sizeof s_reg - 0x1B00);
    }
    if (!h.lists)
        return hash(s, reg, sizeof s_reg);
    s = hash(s, reg, a * 4u);
    s = mix(s, reg[a + 1]);
    return hash(s, reg + b + 1, sizeof s_reg - (b + 1) * 4u);
}

static uint32_t hash_executor(void)
{
    uint32_t s = 1, i;

    if (!h.deep)
        return 0;
    H(s, s_gpu.attr); H(s, s_gpu.prim); H(s, s_gpu.idx_count); H(s, s_gpu.inline_count);
    H(s, s_gpu.imm_attr); H(s, s_gpu.imm_used); H(s, s_gpu.imm_count);
    if (s_gpu.imm_count) { H(s, s_gpu.imm_lay); H(s, s_gpu.imm_stride); }
    H(s, s_gpu.draws); H(s, s_gpu.verts);
    H(s, s_gpu.color_offset); H(s, s_gpu.pitch); H(s, s_gpu.format);
    H(s, s_gpu.drawn_offset); H(s, s_gpu.drawn_pitch); H(s, s_gpu.drawn_x); H(s, s_gpu.drawn_y);
    H(s, s_gpu.drawn_w); H(s, s_gpu.drawn_h); H(s, s_gpu.drawn_bpp); H(s, s_gpu.drawn_stale);
    H(s, s_gpu.clip_x); H(s, s_gpu.clip_w); H(s, s_gpu.clip_y); H(s, s_gpu.clip_h);
    H(s, s_gpu.clip_raw_h); H(s, s_gpu.clip_raw_v); H(s, s_gpu.aa_sx); H(s, s_gpu.aa_sy);
    H(s, s_gpu.clear_color); H(s, s_gpu.clears); H(s, s_gpu.unhandled_total);
    H(s, s_gpu.flip_read); H(s, s_gpu.flip_write); H(s, s_gpu.flip_modulo); H(s, s_gpu.flips);
    H(s, s_gpu.scanout_va); H(s, s_gpu.batches_untransformed);
    H(s, s_gpu.blend_enable); H(s, s_gpu.blend_sfactor); H(s, s_gpu.blend_dfactor);
    H(s, s_gpu.blend_equation); H(s, s_gpu.blend_color); H(s, s_gpu.color_mask);
    H(s, s_gpu.zpass_enable); H(s, s_gpu.zpass_count); H(s, s_gpu.reports);
    H(s, s_gpu.texs); H(s, s_gpu.rc); H(s, s_gpu.rc_seen); H(s, s_gpu.clip_plane_mode);
    H(s, s_gpu.alpha_test); H(s, s_gpu.alpha_func); H(s, s_gpu.alpha_ref);
    H(s, s_gpu.fog_enable); H(s, s_gpu.fog_mode); H(s, s_gpu.fog_color); H(s, s_gpu.fog_param);
    H(s, s_gpu.xf_mode); H(s, s_gpu.batches_program); H(s, s_gpu.verts_program); H(s, s_gpu.batches_ffp);
    H(s, s_gpu.depth_test); H(s, s_gpu.depth_func); H(s, s_gpu.depth_mask);
    H(s, s_gpu.zeta_offset); H(s, s_gpu.zstencil_clear);
    H(s, s_gpu.clear_rect_h); H(s, s_gpu.clear_rect_v); H(s, s_gpu.clear_rect_set);
    H(s, s_gpu.win_type); H(s, s_gpu.win_h); H(s, s_gpu.win_v); H(s, s_gpu.win_sent); H(s, s_gpu.win_set);
    H(s, s_gpu.win_x0); H(s, s_gpu.win_y0); H(s, s_gpu.win_x1); H(s, s_gpu.win_y1);
    H(s, s_gpu.sc_x0); H(s, s_gpu.sc_y0); H(s, s_gpu.sc_x1); H(s, s_gpu.sc_y1);
    H(s, s_gpu.composite); H(s, s_gpu.composite_set);
    H(s, s_zminmax_seen); H(s, s_tex_reg); H(s, s_tex_set);
#ifdef NV2A_GPU_NARROW_INDICES
    if (s_idx_narrow) {
#ifdef NV2A_GPU_INDEX_LISTS
        const uint16_t *at = s_idx16_at;
#else
        const uint16_t *at = s_idx16;
#endif
        for (i = 0; i < s_gpu.idx_count; i++)
            s = mix(s, at[i]);
        if (s_gpu.idx_known != s_gpu.idx_count)
            s++;                                /* promised to be known */
    } else
#endif
    s = hash(s, s_gpu.idx, s_gpu.idx_count * 4u);
    s = hash(s, s_gpu.inline_buf, (s_gpu.imm_count ? s_gpu.imm_count * s_gpu.imm_stride
                                                   : s_gpu.inline_count) * 4u);
    H(s, s_unhandled_count); s = hash(s, s_unhandled, (size_t)s_unhandled_count * sizeof s_unhandled[0]);
    H(s, s_tex_use_count);
    for (i = 0; i < (uint32_t)s_tex_use_count; i++) {
        H(s, s_tex_use[i].offset); H(s, s_tex_use[i].color); H(s, s_tex_use[i].width);
        H(s, s_tex_use[i].height); H(s, s_tex_use[i].batches);
    }
    return s;
}

static PbpEvent *event_new(uint32_t type)
{
    PbpEvent *e;

    if (s_ev_n == s_ev_room) {
        s_ev_room = s_ev_room ? s_ev_room * 2 : 4096;
        s_ev = (PbpEvent *)realloc(s_ev, s_ev_room * sizeof *s_ev);
    }
    e = &s_ev[s_ev_n++];
    memset(e, 0, sizeof *e);
    e->type = type;
    e->get = *h.user_get;
    return e;
}

static void event_end(PbpEvent *e)
{
    uint32_t s = 1;

    /* The executor is somewhere further on: what a record carries is all there
     * is to compare. */
    if (h.piped)
        return;
    e->part[PBP_EXECUTOR] = hash_executor();
    e->part[PBP_REGS] = hash_regs(s, s_reg);
    s = e->part[PBP_MISC];
    s = mix(s, *h.latch);                       /* and the last fence released */
    s = mix(s, h.fence_va ? *(uint32_t *)(h.base + h.fence_va) : 0);
    s = mix(s, nv2a_vsh_start_slot()); s = mix(s, nv2a_vsh_cxt_write());
    e->part[PBP_MISC] = s;
    if (h.on_event)
        h.on_event(h.user, e, s_ev_n - 1);
}

static volatile LONG s_raised, s_raised_by;     /* how often, and the last one's thread */
int xbox_Nv2aSwMethodRaise(uint32_t subch, uint32_t method, uint32_t param, uint32_t timeout_ms)
{
    (void)timeout_ms;
    InterlockedExchange(&s_raised_by, (LONG)GetCurrentThreadId());
    InterlockedIncrement(&s_raised);
    if (h.record) {
        PbpEvent *e = event_new(PBP_SWMETHOD);
        e->part[PBP_MISC] = mix(mix(mix(1, subch), method), param);
        event_end(e);
    }
    return 1;
}

static uint32_t hash_surface(const Nv2aGpuSurface *s) { return hash(1, s, sizeof *s); }

static uint32_t hash_texture(uint32_t s, const Nv2aGpuTexture *t) { return hash(s, t, sizeof *t); }

/* Generations are compared as "the same as at the draw before", their values
 * are each path's own. */
static uint32_t same_gens(const Nv2aGpuDraw *d)
{
    static uint32_t last[5];
    uint32_t now[5], i, bits = 0;

    now[0] = d->state_gen; now[1] = d->regs_gen; now[2] = d->xf.constants_gen;
    now[3] = d->xf.program_gen; now[4] = s_reg_gen;
    for (i = 0; i < 4; i++) {
        bits |= (uint32_t)(now[i] == last[i]) << i;
        bits |= (uint32_t)(now[i] == 0) << (i + 8);
    }
    memcpy(last, now, sizeof last);
    return bits;
}

#ifdef NV2A_GPU_INDEX_LISTS
/* Lists the stream names: the newest LISTS of them, which is more than are
 * ever on their way. */
#define LISTS 4096u
static struct { uint16_t *indices; uint32_t count, lo, hi, name, gen; volatile uint32_t done; } s_list[LISTS];
static uint32_t s_list_n, s_list_draws, s_list_bad;

static int list_get(uint32_t name, Nv2aIndexList *out)
{
    uint32_t i = name % LISTS;

    if (!name || s_list[i].name != name)
        return 0;
    out->indices = s_list[i].indices;
    out->count = s_list[i].count;
    out->lo = s_list[i].lo;
    out->hi = s_list[i].hi;
#ifdef NV2A_GPU_ANY_THREAD
    out->gen = s_list[i].gen;
#endif
    out->done = &s_list[i].done;
    return 1;
}

static uint32_t pbp_list(const uint16_t *indices, uint32_t count)
{
    uint32_t i = s_list_n++ % LISTS, k;

    if (!nv2a_pb_exec_index_lists(list_get))
        return 0;
    if (s_list[i].name) {
        /* Its use is done, or it was dropped on the way. Whoever reads it now finds other vertices. */
        s_list_bad += s_list[i].done > 1;
        memset(s_list[i].indices, 0xEE, s_list[i].count * 2u);
        free(s_list[i].indices);
    }
    s_list[i].indices = (uint16_t *)malloc(count * 2u);
    memcpy(s_list[i].indices, indices, count * 2u);
    s_list[i].count = count;
    s_list[i].lo = 0xFFFF;
    s_list[i].hi = 0;
    for (k = 0; k < count; k++) {
        if (indices[k] < s_list[i].lo) s_list[i].lo = indices[k];
        if (indices[k] > s_list[i].hi) s_list[i].hi = indices[k];
    }
    s_list[i].done = 0;
    s_list[i].gen = ~s_list_n;
    return s_list[i].name = (s_list_n & 0xFFFFFu) << 12 | i;
}

/* A draw that says it is one list has to be that one, all of it, and still in
 * use: also when it comes from the submit thread, long after the look-up. */
static void list_drawn(const Nv2aGpuDraw *d)
{
    uint32_t i = d->index_list % LISTS;

    s_list_draws++;
    s_list_bad += s_list[i].name != d->index_list || s_list[i].count != d->index_count || s_list[i].lo != d->first
               || s_list[i].hi - s_list[i].lo + 1 != d->vertex_count || s_list[i].done
               || memcmp(s_list[i].indices, d->indices16, d->index_count * 2u);
#ifdef NV2A_GPU_ANY_THREAD
    s_list_bad += s_list[i].gen != d->index_gen;
#endif
}
static uint32_t pbp_lists_drawn(uint32_t *bad) { *bad = s_list_bad; return s_list_draws; }
#else
static uint32_t pbp_list(const uint16_t *indices, uint32_t count) { (void)indices; (void)count; return 0; }
static uint32_t pbp_lists_drawn(uint32_t *bad) { *bad = 0; return 0; }
#endif

static void rec_draw(const Nv2aGpuSurface *surf, const Nv2aGpuDraw *d)
{
    PbpEvent *e;
    uint32_t s, i;

    if (!h.record)
        return;
    e = event_new(PBP_DRAW);
    e->part[PBP_SURFACE] = hash_surface(surf);
    s = mix(mix(mix(mix(1, d->primitive), d->index_count), d->first), d->vertex_count);
#ifdef NV2A_GPU_NARROW_INDICES
    if (d->indices16) {
        for (i = 0; i < d->index_count; i++)
            s = mix(s, d->indices16[i]);
        s_narrow_draws++;
#ifdef NV2A_GPU_INDEX_LISTS
        if (d->index_list)
            list_drawn(d);
#endif
        e->part[PBP_INDICES] = s;
    } else
#endif
    {
        e->part[PBP_INDICES] = hash(s, d->indices, d->index_count * 4u);
        s_wide_draws += d->index_count != 0;
    }
    for (i = 0, s = 1; i < NV2A_GPU_ATTRS; i++) {
        const Nv2aGpuAttr *a = &d->attr[i];
        s = mix(mix(mix(mix(s, a->type), a->size), a->stride), a->span);
        s = mix(mix(s, a->guest_va), a->data ? 1u : 0u);
        s = hash(s, a->current, sizeof a->current);
        if (a->data && !a->guest_va)            /* the executor's own buffer */
            s = hash(s, a->data, a->span);
        else if (a->data)
            s = mix(s, (uint32_t)(a->data - h.base));
    }
    e->part[PBP_ATTRS] = s;
    s = mix(mix(mix(1, d->xf.mode), d->xf.program_start), d->xf.program_writes_constants);
    s = hash(s, d->xf.program, NV2A_GPU_PROGRAM_SLOTS * 16u);
    s = hash(s, d->xf.constants, NV2A_GPU_CONSTANTS * 16u);
    s = mix(s, d->xf.constants_gen_ok);
    s = hash(s, d->xf.composite, 64);
    s = hash(s, d->xf.viewport_offset, 16);
    s = mix(mix(mix(mix(s, d->xf.color_attr), d->xf.texcoord_attr), d->xf.lighting), d->xf.flip_normals);
    e->part[PBP_TRANSFORM] = s;
    for (i = 0, s = 1; i < NV2A_GPU_STAGES; i++)
        s = hash_texture(s, &d->tex[i]);
    e->part[PBP_TEXTURES] = mix(s, d->textured);
    e->part[PBP_COMBINER] = mix(hash(1, d->combiner, sizeof *d->combiner), d->combiner_active);
    e->part[PBP_STATE] = hash(1, d->state, sizeof *d->state);
    e->part[PBP_MISC] = same_gens(d);
    if (h.piped)
        e->part[PBP_REGS] = hash_regs(1, d->regs);
    event_end(e);
}

static void rec_clear(const Nv2aGpuSurface *surf, const Nv2aRenderState *rs, const Nv2aGpuClear *c)
{
    PbpEvent *e;

    if (!h.record)
        return;
    e = event_new(PBP_CLEAR);
    e->part[PBP_SURFACE] = hash_surface(surf);
    e->part[PBP_STATE] = hash(1, rs, sizeof *rs);
    e->part[PBP_MISC] = hash(1, c, sizeof *c);
    event_end(e);
}

static void rec_flip(const Nv2aGpuSurface *front)
{
    PbpEvent *e;

    if (!h.record)
        return;
    e = event_new(PBP_FLIP);
    e->part[PBP_SURFACE] = hash_surface(front);
    event_end(e);
}

static Nv2aGpuBackend s_rec = { rec_clear, rec_draw, rec_flip };

/* ---- the interface ---- */
static void pbp_set(const PbpHost *host)
{
    h = *host;
    if (!h.latch)
        h.latch = &s_latch_word;
    g_xbox_contig_size = h.contig_size;
    g_xbox_mem_offset = (ptrdiff_t)h.base;
    nv2a_pb_set_semaphore_target(h.fence_va);
}
static void pbp_init(const PbpHost *host)
{
    pbp_set(host);
#ifdef NV2A_GPU_NARROW_INDICES
    s_rec.narrow_indices = 1;
#endif
#ifdef NV2A_GPU_INDEX_LISTS
    s_rec.index_lists = 1;
#endif
#ifdef NV2A_GPU_ANY_THREAD
    s_rec.any_thread = 1;
#endif
    if (!h.cpu)
        nv2a_gpu_backend_register(&s_rec);
}
static void pbp_walked(void)
{
    if (pl_active())
        pl_drain();
    if (h.record && !h.cpu)
        event_end(event_new(PBP_WALKED));
}
static void pbp_walk(uint32_t put) { nv2a_pb_scan(put); pbp_walked(); }
static void pbp_segment(uint32_t from, uint32_t to) { nv2a_pb_scan_segment(from, to); pbp_walked(); }
static uint32_t pbp_events(const PbpEvent **list) { *list = s_ev; return s_ev_n; }
static void pbp_forget(void) { s_ev_n = 0; }
static uint32_t pbp_acks(void) { return s_ack_n; }
static uint32_t pbp_narrow(void) { return s_narrow_draws; }
static uint32_t pbp_wide(void) { return s_wide_draws; }
/* The host's clock stands here, so the report never empties these. */
static uint32_t pbp_verified(uint32_t *differ)
{
#ifdef NV2A_GPU_ANY_THREAD
    *differ = (uint32_t)(s_pl_dd_bad + s_pl_vbad);
    return pl_draw_delta() == 2 && pl_reg_delta() == 2 ? (uint32_t)(s_pl_vdraws < s_pl_dd_n ? s_pl_vdraws : s_pl_dd_n) : 0;
#else
    *differ = 0;
    return 0;
#endif
}

static int pbp_setting(const char *name, const char *value)
{
    _putenv_s(name, value);             /* this DLL's C library has its own copy */
    nv2a_pb_exec_settings_changed();
    return pl_active();
}

__declspec(dllexport) const PbpApi *pbp_api(void)
{
    static const PbpApi api = { pbp_init, pbp_set, nv2a_pb_exec_method, nv2a_pb_resync, pbp_walk,
                                pbp_segment, pbp_events, pbp_forget, pbp_acks, pbp_narrow,
                                pbp_list, pbp_lists_drawn, pbp_setting, pbp_wide, pbp_verified };
    return &api;
}
