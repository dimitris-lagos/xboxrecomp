/*
 * The Vulkan renderer (..) as a back end of this runtime's pushbuffer executor.
 *
 * The renderer was written against another shape of the back-end interface
 * (inc/nv2a_backend.h: a batch as the title sent it, attributes by guest
 * address). The executor here hands over nv2a_gpu_backend.h's descriptors, by
 * host pointer. This file turns one into the other, call by call on the
 * thread that plays them, and is the "toolkit" the renderer asks for its
 * window, its settings and guest memory. The renderer's own files are kept as
 * they are upstream.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Both interfaces name some of their types alike; this runtime's get a prefix
 * here. */
#define Nv2aTexture     RtTexture
#define Nv2aRenderState RtRenderState
#define Nv2aBackend     RtBackend
#include "../../kernel/nv2a_gpu_backend.h"
#undef Nv2aTexture
#undef Nv2aRenderState
#undef Nv2aBackend
#undef NV2A_BACKEND_H

#include "inc/nv2a_backend_services.h"
#include "inc/platform/xr_settings.h"
#include "video/host_window.h"
#include "../nv2a_vk.h"
#include "../nv2a_vk_settings.h"
#include "nv2a_vk_host.h"
#include "../../nv2a/nv2a_mmio_hook.h"
#include "../../video/frame_times.h"
#include "../../video/pvideo_scanout.h"
#include "../../platform/recomp_settings.h"

#define CONTIG_BASE 0x80000000u
extern uint32_t g_xbox_contig_size;

static const Nv2aBackend *s_vk;
static HWND volatile s_hwnd;
static void (*s_on_open)(void *hwnd);

/* ---- draws ---------------------------------------------------------------- */

static void state_of(const RtRenderState *r, Nv2aRenderState *o)
{
    o->blend_enable = r->blend_enable;
    o->blend_src = r->blend_src;
    o->blend_dst = r->blend_dst;
    o->blend_eq = r->blend_eq;
    o->blend_color = r->blend_color;
    o->alpha_test_enable = r->alpha_test_enable;
    o->alpha_func = r->alpha_func;
    o->alpha_ref = r->alpha_ref;
    o->depth_test_enable = r->depth_test_enable;
    o->depth_func = r->depth_func;
    o->depth_write = r->depth_write;
    o->color_mask = r->color_mask;
    o->cull_enable = r->cull_enable;
    o->cull_face = r->cull_face;
    o->front_face = r->front_face;
    o->zeta_va = r->zeta_va;
    o->depth_min = r->depth_min;
    o->depth_max = r->depth_max;
    o->stencil_enable = r->stencil_enable;
    o->stencil_func = r->stencil_func;
    o->stencil_ref = r->stencil_ref;
    o->stencil_func_mask = r->stencil_func_mask;
    o->stencil_write_mask = r->stencil_write_mask;
    o->stencil_fail = r->stencil_fail;
    o->stencil_zfail = r->stencil_zfail;
    o->stencil_zpass = r->stencil_zpass;
}

/* The layout of each colour surface drawn to, by address: a flip names the
 * framebuffer by address alone, and its `front` is the largest surface of the
 * frame -- the anti-aliased one the title resolves from, twice as wide. Shown
 * with that pitch, the framebuffer's lines came out in pairs side by side. */
static struct { uint32_t va, pitch, aa_sy; } s_drawn[32];
static unsigned s_drawn_next;

static void drawn_note(const Nv2aGpuSurface *s)
{
    static unsigned last;
    unsigned i = last;

    if (s_drawn[i].va != s->color_va) {
        for (i = 0; i < 32 && s_drawn[i].va != s->color_va; i++)
            ;
        if (i == 32)
            i = s_drawn_next++ % 32;
        last = i;
    }
    s_drawn[i].va = s->color_va;
    s_drawn[i].pitch = s->pitch;
    s_drawn[i].aa_sy = s->aa_sy ? s->aa_sy : 1;
}

static void target_of(const Nv2aGpuSurface *s, Nv2aTarget *t)
{
    drawn_note(s);
    t->color_va = s->color_va;
    t->zeta_va = s->zeta_va;
    t->color_pitch = s->pitch;
    t->zeta_pitch = s->zeta_pitch;
    t->format = s->format;
    t->bytes_per_pixel = s->bytes_per_pixel;
    t->clip_x = s->clip_x;
    t->clip_y = s->clip_y;
    t->clip_w = s->clip_w;
    t->clip_h = s->clip_h;
    t->aa_sx = s->aa_sx;
    t->aa_sy = s->aa_sy;
}

static void texture_of(const Nv2aGpuTexture *s, Nv2aBatchTexture *t)
{
    t->t.offset = s->offset;
    t->t.width = s->width;
    t->t.height = s->height;
    t->t.pitch = s->pitch;
    t->t.color = s->color;
    t->t.addr_u = s->addr_u;
    t->t.addr_v = s->addr_v;
    t->t.levels = s->levels;
    t->t.filter = s->filter;
    t->palette = s->palette;
    t->border = s->border;
    t->border_color = s->border_color != 0;
    t->cube = s->cube != 0;
    t->valid = s->valid != 0;
}

/* A number that differs from every other call's, for contents whose number the
 * executor does not know. */
static uint32_t fresh(void)
{
    static uint32_t n;
    return 0x80000000u | ++n;
}

/* The renderer's revision of a program covers where it starts too; the
 * executor's number only the words. A title that keeps its programs loaded side
 * by side changes nothing but the start between two draws. */
static uint32_t program_revision(const Nv2aGpuTransform *xf)
{
    static uint32_t gen, start, n;

    if (!xf->program_gen)
        return fresh();
    if (!n || gen != xf->program_gen || start != xf->program_start) {
        gen = xf->program_gen;
        start = xf->program_start;
        n = n % 0x7FFFFFFFu + 1;
    }
    return n;
}

/* Attributes: a guest address each when all arrays are in guest memory, else
 * offsets from the lowest one (the executor's own buffers for inline and
 * immediate vertices). Element 0 is the batch's vertex d->first either way.
 * 0: the arrays cannot be told as
 * offsets from one place. */
static int attrs_of(const Nv2aGpuDraw *d, Nv2aRawBatch *b, Nv2aBatchAttr *out)
{
    const uint8_t *base = NULL, *end = NULL;
    int i, guest = 1;

    for (i = 0; i < NV2A_GPU_ATTRS; i++) {
        const Nv2aGpuAttr *a = &d->attr[i];
        if (!a->data)
            continue;
        guest &= a->guest_va != 0;
        if (!base || a->data < base) base = a->data;
        if (a->data + a->span > end) end = a->data + a->span;
    }
    if (!guest && (size_t)(end - base) > 0x7FFFFFFFu)
        return 0;
    for (i = 0; i < NV2A_GPU_ATTRS; i++) {
        const Nv2aGpuAttr *a = &d->attr[i];
        Nv2aBatchAttr *o = &out[i];

        memset(o, 0, sizeof *o);
        memcpy(o->current, a->current, sizeof o->current);
        if (!a->data)
            continue;
        o->type = a->type;
        o->size = a->size;
        o->stride = a->stride;
        o->offset = guest ? a->guest_va : (uint32_t)(a->data - base);
    }
    if (!guest) {
        b->inline_data = base;
        b->inline_bytes = (uint32_t)(end - base);
    }
    return 1;
}

/* The batch being drawn, for nv2a_batch_transform(). */
static const Nv2aGpuDraw *s_draw;
static uint32_t s_draw_aa[2];

static void attr_read(const Nv2aGpuAttr *a, uint32_t element, float out[4])
{
    if (a->data)
        nv2a_gpu_attr_decode(a->type, a->size, a->data + (size_t)element * a->stride, out);
    else
        memcpy(out, a->current, sizeof a->current);
}

/* Texture coordinates as the vertex has them: no texgen, no texture matrix. */
static int coords_plain(const uint32_t *regs)
{
    uint32_t st, i;

    for (st = 0; st < NV2A_GPU_STAGES; st++) {
        if (regs[(0x0420 + 4 * st) / 4])            /* SET_TEXTURE_MATRIX_ENABLE */
            return 0;
        for (i = 0; i < 4; i++)
            if (regs[(0x03C0 + 16 * st + 4 * i) / 4])       /* SET_TEXGEN_S.. */
                return 0;
    }
    return 1;
}

int nv2a_batch_transform(uint32_t first, uint32_t count, Nv2aVshOutput *out)
{
    const Nv2aGpuDraw *d = s_draw;
    const Nv2aGpuTransform *xf;
    uint32_t i, k, a;

    if (!d || !d->indices || first + count > d->index_count)
        return 0;
    xf = &d->xf;
    if (xf->mode != NV2A_GPU_XF_PROGRAM
        && (xf->mode != NV2A_GPU_XF_FIXED || !coords_plain(d->regs)))
        return 0;
    for (i = 0; i < count; i++, out++) {
        uint32_t e = d->indices[first + i] - d->first;
        float in[NV2A_VSH_INPUTS][4];

        for (a = 0; a < NV2A_VSH_INPUTS; a++)
            attr_read(&d->attr[a], e, in[a]);
        memset(out, 0, sizeof *out);
        if (xf->mode == NV2A_GPU_XF_PROGRAM) {
            if (!nv2a_vsh_run_state(xf->program, xf->program_start, xf->constants,
                                    (const float (*)[4])in, out))
                return 0;
            if (out->pos[3] == 0.0f || out->pos[3] - out->pos[3] != 0.0f)
                out->pos[3] = 1.0f;     /* already in pixels, as the executor takes it */
        } else {
            float clip[4];

            for (k = 0; k < 4; k++)
                clip[k] = xf->composite[4 * k] * in[0][0] + xf->composite[4 * k + 1] * in[0][1]
                        + xf->composite[4 * k + 2] * in[0][2] + xf->composite[4 * k + 3] * in[0][3];
            if (clip[3] == 0.0f)
                return 0;
            for (k = 0; k < 3; k++)
                out->pos[k] = clip[k] / clip[3] + xf->viewport_offset[k];
            out->pos[3] = clip[3];
            memcpy(out->tex[0], in[xf->texcoord_attr], sizeof out->tex[0]);
            for (k = 1; k < 4; k++)
                memcpy(out->tex[k], in[9 + k], sizeof out->tex[k]);
        }
        out->pos[0] *= (float)s_draw_aa[0];
        out->pos[1] *= (float)s_draw_aa[1];
    }
    return 1;
}

static void host_draw(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d)
{
    static unsigned dropped;
    Nv2aBatchAttr attr[NV2A_GPU_ATTRS];
    Nv2aBatchTexture tex[NV2A_GPU_STAGES];
    Nv2aRenderState state;
    Nv2aTarget target;
    Nv2aRawBatch b;
    int i;

    if (!d->index_count)
        return;
    memset(&b, 0, sizeof b);
    if (!attrs_of(d, &b, attr)) {
        if ((++dropped & (dropped - 1)) == 0)
            fprintf(stderr, "[NV2A-VK] a batch of vertices in no single place: not drawn (%u)\n",
                    dropped);
        return;
    }
    b.prim = d->primitive;
    b.indices = d->indices;
    b.index_count = d->index_count;
    b.index_first = d->first;
    b.index_span = d->vertex_count;
    b.attrs = attr;
    b.transform = d->xf.mode == NV2A_GPU_XF_PROGRAM ? NV2A_TRANSFORM_PROGRAM
                : d->xf.mode == NV2A_GPU_XF_FIXED ? NV2A_TRANSFORM_FIXED : NV2A_TRANSFORM_NONE;
    b.program = d->xf.program;
    b.program_start = d->xf.program_start;
    b.program_revision = program_revision(&d->xf);
    b.constants = d->xf.constants;
    b.constants_revision = d->xf.constants_gen_ok ? d->xf.constants_gen & 0x7FFFFFFFu : fresh();
    for (i = 0; i < NV2A_GPU_STAGES; i++)
        texture_of(&d->tex[i], &tex[i]);
    b.textures = tex;
    b.combiner = d->combiner_active ? d->combiner : NULL;
    state_of(d->state, &state);
    b.state = &state;
    target_of(s, &target);
    b.target = &target;
    b.regs = d->regs;
    s_draw = d;
    s_draw_aa[0] = s->aa_sx ? s->aa_sx : 1;
    s_draw_aa[1] = s->aa_sy ? s->aa_sy : 1;
    s_vk->draw(&b);
    s_draw = NULL;
}

/* The renderer takes the clear rectangle as the title sent it, from the
 * registers, which a clear is not handed here: an empty set with the rectangle
 * in it. */
static void host_clear(const Nv2aGpuSurface *s, const RtRenderState *rs, const Nv2aGpuClear *c)
{
    static uint32_t regs[NV2A_GPU_REGS];
    Nv2aRenderState state;
    Nv2aTarget target;
    Nv2aRawClear r;
    uint32_t sx = s->aa_sx ? s->aa_sx : 1, sy = s->aa_sy ? s->aa_sy : 1;

    if (c->x1 <= c->x0 || c->y1 <= c->y0)
        return;
    memset(&r, 0, sizeof r);
    r.flags = c->flags;
    r.argb = c->argb;
    r.zstencil = c->zstencil;
    r.rect_set = c->x0 != s->clip_x || c->y0 != s->clip_y
              || c->x1 != s->clip_x + s->clip_w || c->y1 != s->clip_y + s->clip_h;
    r.rect_h = c->x0 / sx | (c->x1 / sx - 1) << 16;
    r.rect_v = c->y0 / sy | (c->y1 / sy - 1) << 16;
    regs[0x0290 / 4] = rs->z_perspective ? 1u << 16 : 0;
    r.regs = regs;
    state_of(rs, &state);
    target_of(s, &target);
    s_vk->clear(&target, &state, &r);
}

static unsigned s_settings_seen;
static void settings_live(void);
static int s_upscaler = -1;             /* as RECOMP_NV2A_VK_UPSCALE has it; -1: not looked */

/* The card could not do what was asked for: the variable has what is on instead, from which
 * the settings menu has it. */
static void upscaler_look(void)
{
    const int is = nv2a_vk_upscaler_is();

    if (is == s_upscaler)
        return;
    s_upscaler = is;
    _putenv_s("RECOMP_NV2A_VK_UPSCALE",
              nv2a_vk_setting_value(NV2A_VK_SET_UPSCALER, nv2a_vk_setting_is(NV2A_VK_SET_UPSCALER)));
}

static void host_flip(const Nv2aGpuSurface *front)
{
    Nv2aPresent p;

    if (recomp_settings_new(&s_settings_seen))
        settings_live();
    else
        upscaler_look();
    memset(&p, 0, sizeof p);
    p.va = front->color_va;
    p.pitch = front->pitch;
    p.aa_sy = front->aa_sy ? front->aa_sy : 1;
    if (front->scanout_va && front->scanout_va != front->color_va) {
        unsigned i;

        p.va = front->scanout_va;
        for (i = 0; i < 32 && s_drawn[i].va != p.va; i++)
            ;
        if (i < 32) {
            p.pitch = s_drawn[i].pitch;
            p.aa_sy = s_drawn[i].aa_sy;
        } else {                        /* never drawn to: as the display reads it */
            p.pitch = front->pitch / (front->aa_sx ? front->aa_sx : 1);
            p.aa_sy = 1;
        }
    }
    frame_cap_wait();
    s_vk->flip(&p);
    frame_times_flip();
}

/* The renderer writes a surface back itself, and knows the title's pixels. */
static void host_store(uint32_t va, uint32_t bytes) { s_vk->sync(va, bytes); }

static const Nv2aGpuBackend s_backend = { host_clear, host_draw, host_flip, NULL, host_store };

const Nv2aGpuBackend *nv2a_vk_backend(void) { return s_vk ? &s_backend : NULL; }

/* The renderer's registration (inc/nv2a_backend.h names it so). */
void nv2a_vk_host_table(const Nv2aBackend *backend) { s_vk = backend; }

/* ---- the settings, by the names the other back ends have ------------------- */

static void default_env(const char *name, const char *value)
{
    if (!getenv(name))
        _putenv_s(name, value);
}

/* This runtime's settings in the renderer's words, for those that have a
 * variable of its own; NULL: not set. */
static const struct { int which; const char *env; } s_mapped[] = {
    { NV2A_VK_SET_SCALE, "RECOMP_NV2A_VK_SCALE" }, { NV2A_VK_SET_AA, "RECOMP_NV2A_VK_AA" },
    { NV2A_VK_SET_ANISO, "RECOMP_NV2A_VK_ANISO" }, { NV2A_VK_SET_VSYNC, "RECOMP_PRESENT_VSYNC" },
};
#define MAPPED (sizeof s_mapped / sizeof s_mapped[0])
static int s_own[MAPPED];               /* that variable was set at the start: it stays */

static const char *mapped(int which)
{
    static const char *const scales[NV2A_VK_SCALES + 1] = { "1", "1", "2", "3", "4", "5" };
    const char *e, *x;
    int n;

    switch (which) {
    case NV2A_VK_SET_SCALE:
        e = getenv("RECOMP_RESOLUTION");
        if (!e || !*e)
            return NULL;
        n = ((x = strchr(e, 'x')) != NULL ? atoi(x + 1) : atoi(e)) + 240;
        n = n < 0 ? 0 : n / 480;
        return scales[n > NV2A_VK_SCALES ? NV2A_VK_SCALES : n];
    case NV2A_VK_SET_AA:
        e = getenv("RECOMP_NV2A_D3D11_SSAA");
        return e ? atoi(e) >= 2 ? "ssaa4" : "off" : NULL;      /* 2x2 samples */
    case NV2A_VK_SET_ANISO:
        e = getenv("RECOMP_NV2A_D3D11_ANISO");
        if (!e || !*e)
            return NULL;
        n = atoi(e);
        return n >= 16 ? "16" : n >= 8 ? "8" : n >= 4 ? "4" : n >= 2 ? "2" : "title";
    default:
        e = getenv("RECOMP_NV2A_D3D11_VSYNC");
        return e && *e == '0' ? "immediate" : "fifo";
    }
}

/* With an upscaler the resolution is the size it makes, line for line; else, and where there
 * is none, the window's. */
static void upscale_lines(void)
{
    const char *e = getenv("RECOMP_RESOLUTION"), *x;

    nv2a_vk_upscale_lines(!e || !*e ? 0 : (x = strchr(e, 'x')) != NULL ? atoi(x + 1) : atoi(e));
}

/* Where the renderer's own variable is not set. */
static void settings_map(void)
{
    const char *e;
    size_t i;

    recomp_settings_new(&s_settings_seen);
    for (i = 0; i < MAPPED; i++) {
        s_own[i] = getenv(s_mapped[i].env) != NULL;
        if ((e = mapped(s_mapped[i].which)) != NULL)
            default_env(s_mapped[i].env, e);
    }
    upscale_lines();
    /* Every vertex program as a shader of its own, on any card: interpreted, a race
     * of Forza Motorsport ran at half the rate. */
    default_env("RECOMP_NV2A_VK_OWN_PROGRAMS", "1");
    e = getenv("RECOMP_WIDESCREEN");
    default_env("RECOMP_NV2A_VK_ASPECT", e && *e == '1' ? "16:9" : "4:3");
}

/* A setting is this word from now on. */
static void setting_word(int which, const char *word)
{
    const char *is;
    int v;

    for (v = 0; word && (is = nv2a_vk_setting_value(which, v)) != NULL; v++)
        if (!strcmp(is, word)) {
            if (v != nv2a_vk_setting_is(which)) {
                nv2a_vk_setting_choose(which, v);
                fprintf(stderr, "[NV2A-VK] %s is %s now\n", nv2a_vk_setting_name(which), word);
            }
            return;
        }
}

/* The settings menu changed something. The renderer takes each up at a flip of
 * its own. The aspect ratio is not among them: the title reads the console's
 * widescreen setting when it starts. */
static void settings_live(void)
{
    size_t i;

    for (i = 0; i < MAPPED; i++)
        if (!s_own[i])
            setting_word(s_mapped[i].which, mapped(s_mapped[i].which));
    upscale_lines();
    setting_word(NV2A_VK_SET_SMOOTH, getenv("RECOMP_PRESENT_SMOOTHING"));
    setting_word(NV2A_VK_SET_UPSCALER, getenv("RECOMP_NV2A_VK_UPSCALE"));
    setting_word(NV2A_VK_SET_UPSCALE_PERCENT, getenv("RECOMP_NV2A_VK_UPSCALE_PERCENT"));
    s_upscaler = nv2a_vk_upscaler_is();
}

int nv2a_vk_install_from_env(void)
{
    const char *e = getenv("RECOMP_NV2A_BACKEND");

    if (!e || (_stricmp(e, "vk") && _stricmp(e, "vulkan")))
        return 0;
    settings_map();
    if (!nv2a_vk_init() || !s_vk)
        return 0;
    nv2a_vk_prepare_behind();
    nv2a_gpu_backend_register(&s_backend);
    fprintf(stderr, "  [NV2A] executor drawing through the Vulkan back end\n");
    return 1;
}

/* ---- the window ------------------------------------------------------------ */

void nv2a_vk_set_window(void *hwnd)
{
    s_hwnd = (HWND)hwnd;
    if (s_vk && hwnd && s_on_open)
        s_on_open(hwnd);
}

int nv2a_vk_presenting(void) { return s_vk && s_hwnd; }

void *xbox_FramebufferWindowHandle(void)
{
    HWND w = s_hwnd;
    return w && IsWindow(w) ? w : NULL;
}

void xbox_FramebufferWindowOnOpen(void (*fn)(void *hwnd))
{
    s_on_open = fn;
    if (fn && s_hwnd)
        fn(s_hwnd);
}

/* The window (src/video/fb_present.c) asks nv2a_vk_presenting(), keeps its keys
 * and has its own fullscreen. */
void xbox_FramebufferWindowSetExternal(int on) { (void)on; }
void xbox_FramebufferWindowOnKey(int (*fn)(unsigned key)) { (void)fn; }
int  xbox_FramebufferWindowFullscreen(int on) { (void)on; return 0; }
int  nv2a_hook_palette_snapshot(uint8_t *rgb) { (void)rgb; return 0; }
void xbox_SetVideoWidescreen(int on) { (void)on; }

int xbox_DisplayIsWide(void)
{
    const char *e = getenv("RECOMP_WIDESCREEN");
    return e && *e == '1';
}

/* ---- the video overlay (PVIDEO), as fb_present.c draws it ------------------ */

static uint32_t s_ov_regs[0x1000 / 4];
static uint8_t *s_ov_image;             /* the frame shown, kept */
static size_t s_ov_bytes;
static unsigned s_ov_bank;

int xbox_FramebufferOverlayState(void)
{
    static uint32_t regs[0x1000 / 4];
    static int was;
    unsigned bank;
    int now = 0;

    if (nv2a_hook_pvideo_snapshot(regs) && !(regs[NV_PVIDEO_STOP / 4] & 1u)) {
        for (bank = 0; bank < 2; bank++)
            if (regs[NV_PVIDEO_BUFFER / 4] & (1u << (bank * 4u)))
                now = 2;
        if (!now && s_ov_image
            && regs[(NV_PVIDEO_SIZE_IN + s_ov_bank * 4) / 4] != UINT32_MAX)
            now = 1;
    }
    if (!now && s_ov_image) {
        free(s_ov_image);
        s_ov_image = NULL;
    }
    if (!now && was) {                  /* gone: the picture is shown again without it */
        was = 0;
        return 2;
    }
    was = now;
    return now;
}

void xbox_FramebufferOverlay(uint32_t *rgb)
{
    static uint32_t regs[0x1000 / 4];
    unsigned bank;

    if (nv2a_hook_pvideo_snapshot(regs) && !(regs[NV_PVIDEO_STOP / 4] & 1u)) {
        for (bank = 0; bank < 2; bank++) {
            uint64_t at = (uint64_t)regs[(NV_PVIDEO_BASE + bank * 4) / 4]
                        + regs[(NV_PVIDEO_OFFSET + bank * 4) / 4];
            uint64_t bytes = (uint64_t)(regs[(NV_PVIDEO_FORMAT + bank * 4) / 4]
                                        & NV_PVIDEO_FORMAT_PITCH)
                           * ((regs[(NV_PVIDEO_SIZE_IN + bank * 4) / 4] >> 16) & 0x7ff);
            uint8_t *copy;

            if (!(regs[NV_PVIDEO_BUFFER / 4] & (1u << (bank * 4u))) || !bytes
                || at + bytes > g_xbox_contig_size
                || (copy = (uint8_t *)malloc((size_t)bytes)) == NULL)
                continue;
            memcpy(copy, (const uint8_t *)xbox_GetMemoryOffset() + CONTIG_BASE + at,
                   (size_t)bytes);
            free(s_ov_image);
            s_ov_image = copy;
            s_ov_bytes = (size_t)bytes;
            s_ov_bank = bank;
            memcpy(s_ov_regs, regs, sizeof s_ov_regs);
            nv2a_hook_pvideo_consume(bank);
        }
    }
    if (s_ov_image)
        pvideo_scanout(s_ov_regs, s_ov_image, s_ov_bytes, rgb, 640, 480, s_ov_bank);
}

/* ---- guest memory ---------------------------------------------------------- */

/* As the executor's guest_span_ok. */
int xbox_GuestMapped(uint32_t va, uint32_t bytes)
{
    uint64_t end = (uint64_t)va + bytes;

    if (end <= g_xbox_contig_size)
        return 1;
    return va >= CONTIG_BASE && end <= (uint64_t)CONTIG_BASE + g_xbox_contig_size;
}

/* Surfaces the executor hands over have passed its own check of the title's
 * image and stacks; what is left is that they are guest memory. */
int nv2a_guest_writable(uint32_t va, uint64_t bytes)
{
    return bytes <= 0xFFFFFFFFu && xbox_GuestMapped(va, (uint32_t)bytes);
}

/* Never asked for: this runtime's executor answers visibility tests itself. */
void nv2a_batch_report(void *to, uint64_t time, uint32_t pixels)
{
    (void)to; (void)time; (void)pixels;
}

uint64_t nv2a_perf_gpu_ticks(const uint64_t *t, uint32_t n)
{
    static SRWLOCK lock = SRWLOCK_INIT;
    static uint64_t end;                /* of what is counted */
    uint64_t ticks = 0;
    uint32_t i;

    AcquireSRWLockExclusive(&lock);
    for (i = 0; i < n; i++) {
        uint64_t from = t[2 * i], to = t[2 * i + 1];

        if (to < from)
            continue;
        if (to < end && end - to > (uint64_t)1 << 32)
            end = 0;                    /* the clock started again */
        if (from < end)
            from = end < to ? end : to;
        ticks += to - from;
        if (to > end)
            end = to;
    }
    ReleaseSRWLockExclusive(&lock);
    return ticks;
}

/* No page guards: the renderer then copies back "always" where "touch" is asked. */
volatile long g_guest_guard_waiting;
void (*guest_guard_wake)(void);
uint8_t *guest_guard_start(int (*serve)(const GuestTouch *t)) { (void)serve; return NULL; }
void guest_guard_own(void) { }
void guest_guard_set(uint32_t va, uint32_t bytes, GuestGuard g) { (void)va; (void)bytes; (void)g; }
void guest_guard_poll(void) { }
void guest_guard_name(uintptr_t code, char *out, size_t bytes)
{
    snprintf(out, bytes, "0x%llx", (unsigned long long)code);
}

/* ---- files; the settings are this runtime's own, so none are kept here ------ */

static int wide(const char *s, wchar_t *out, int n)
{
    return MultiByteToWideChar(CP_UTF8, 0, s, -1, out, n) > 0;
}

int xr_exe_dir(char *out, size_t n)
{
    wchar_t path[MAX_PATH], *cut;

    if (n) *out = 0;
    if (!GetModuleFileNameW(NULL, path, MAX_PATH) || (cut = wcsrchr(path, L'\\')) == NULL)
        return 0;
    cut[1] = 0;
    return WideCharToMultiByte(CP_UTF8, 0, path, -1, out, (int)n, NULL, NULL) > 0;
}

int xr_env_path(const char *name, char *out, size_t n)
{
    wchar_t key[128], value[MAX_PATH];
    DWORD got;

    if (n) *out = 0;
    if (!wide(name, key, 128))
        return 0;
    got = GetEnvironmentVariableW(key, value, MAX_PATH);
    if (!got || got >= MAX_PATH)
        return 0;
    return WideCharToMultiByte(CP_UTF8, 0, value, -1, out, (int)n, NULL, NULL) > 0;
}

FILE *xr_fopen(const char *path, const char *mode)
{
    wchar_t p[MAX_PATH], m[8];
    return wide(path, p, MAX_PATH) && wide(mode, m, 8) ? _wfopen(p, m) : NULL;
}

int xr_replace(const char *from, const char *to)
{
    wchar_t a[MAX_PATH], b[MAX_PATH];
    return wide(from, a, MAX_PATH) && wide(to, b, MAX_PATH)
        && MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING);
}

int xr_remove(const char *path)
{
    wchar_t p[MAX_PATH];
    return wide(path, p, MAX_PATH) && DeleteFileW(p);
}

int xr_folder_make(const char *path)
{
    wchar_t p[MAX_PATH];
    DWORD is;

    if (!wide(path, p, MAX_PATH))
        return 0;
    if (CreateDirectoryW(p, NULL))
        return 1;
    is = GetFileAttributesW(p);
    return is != INVALID_FILE_ATTRIBUTES && (is & FILE_ATTRIBUTE_DIRECTORY);
}

void xr_folder_list(const char *path, void (*file)(const char *name, void *arg), void *arg)
{
    WIN32_FIND_DATAW d;
    wchar_t p[MAX_PATH];
    char name[3 * MAX_PATH + 1];
    HANDLE h;

    if (!wide(path, p, MAX_PATH - 1))
        return;
    wcscat(p, L"*");
    h = FindFirstFileW(p, &d);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            && WideCharToMultiByte(CP_UTF8, 0, d.cFileName, -1, name, sizeof name, NULL, NULL) > 0)
            file(name, arg);
    } while (FindNextFileW(h, &d));
    FindClose(h);
}

const char *xr_settings_path(void) { return ""; }
void xr_settings_read(void) { }
void xr_settings_use(const char *path) { (void)path; }
int  xr_settings_has(const char *section) { (void)section; return 0; }
int  xr_setting_get(const char *section, const char *name, char *out, size_t n)
{
    (void)section; (void)name; (void)out; (void)n;
    return 0;
}
void xr_settings_set(const char *section, const char *name, const char *value)
{
    (void)section; (void)name; (void)value;
}
int  xr_settings_write(void) { return 0; }
