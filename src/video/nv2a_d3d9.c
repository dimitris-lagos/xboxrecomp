/*
 * The NV2A executor's D3D9 back end (nv2a_gpu_backend.h).
 *
 * Direct3D 9 fixed-function back end for old GPUs (GeForce 3/4, Windows XP).
 * Switch: RECOMP_NV2A_BACKEND=d3d9.
 * Parts 1-2 cover: device, render targets, clear, flip, readback, triangle build.
 * Part 3 adds render-state mapping from Nv2aRenderState with state-cache and
 * statistics counters.
 *
 * COBJMACROS and IDirect3DDevice9_* macros used.
 */
#if defined(_WIN32)
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <intrin.h>
#include "nv2a_index_pack.h"
#include "nv2a_mesh_pool.h"
#include "nv2a_vertex_pack.h"
#include "nv2a_d3d9.h"
#include "nv2a_d3d9_overlay.h" /* the title's movies */
#include "settings_menu.h"
#include "frame_times.h"
#include "nv2a_combiner.h"   /* nv2a_rc_eval: stage 0 from the title's combiners */
#include "nv2a_ffp_vsh.h"      /* the fixed-function unit as one of them */
#include "nv2a_d3d9_vs11.h"  /* the title's vertex programs as vs_1_1 shaders */
#include "guest_dirty.h"     /* which guest pages a copy (vertices, a texture) may have missed */
#include "xbox_memory_layout.h" /* XBOX_HOST_ADDR */
#include "nv2a_d3d9_ps11.h"  /* the title's register combiners as ps_1_1 shaders */
#include "nv2a_d3d9_ps2x.h"  /* ... as ps_2_x shaders, on a GPU that has them */
#include "nv2a_gl_rcfp.h"    /* their constants, shared with the OpenGL back end */

static void d3d9_vs_release_all(void);
static void d3d9_vb_release_all(void);
static void d3d9_rings_release(void);
static void d3d9_ps_release_all(void);
static void d3d9_cubes_release(void);
static int d3d9_ps2x_on(void);

#include "nv2a_res_scale.h"

/* The internal resolution. Targets keep their guest size for everything the
 * title addresses in them; their textures are larger by it. */
static Nv2aResScale s_res = { 1.0f, 1.0f, 2048 };

#define MAX_TARGETS 32
#define NO_DEPTH_YET 0xFFFFFFFFu        /* zeta_format before the first depth surface */
#define NO_TARGET 0xFFFFFFFFu           /* color_va of a slot that holds no target */

typedef struct {
    uint32_t color_va;
    uint32_t width;
    uint32_t height;
    uint32_t tw, th;                    /* the texture: width, height at the internal resolution */
    uint32_t aax, aay;                  /* the title's anti-aliasing that allows for */
    uint32_t zeta_format, zeta_va;      /* of depth_stencil */
    uint64_t last_used;                 /* moves with every draw and clear into it */
    uint32_t drawn_frame;               /* s_frame_no of the last one */
    uint32_t seen_frame;                /* ... or when last sampled or shown */
    int guest_size;                     /* the card had no room for the internal resolution */
    IDirect3DSurface9 *render_target;   /* level 0 of rt_texture */
    IDirect3DTexture9 *rt_texture;      /* the target as a texture: draws that
                                         * sample this surface read it here */
    IDirect3DSurface9 *depth_stencil;   /* from s_depths; kept while the title draws without depth */
    IDirect3DSurface9 *depth;           /* depth_stencil, or NULL when the surface in use has none */
} D3D9TargetEntry;

static IDirect3D9 *s_d3d = NULL;
static IDirect3DDevice9 *s_device = NULL;
static HWND s_window = NULL;
static HWND s_hidden_window = NULL;
/* s_window_req holds the HWND from the window thread until flip (executor
 * thread) adopts it; set_window itself never touches D3D9 or creates windows. */
static HWND volatile s_window_req = NULL;
static int s_initialized = 0;
static int s_registered = 0;
static int s_need_reset = 0;
static int s_depth_warned = 0;
static uint32_t s_bb_w = 64;
static uint32_t s_bb_h = 64;
static int s_presenting = 0;
static uint32_t s_rt_samples = 0;       /* draws that sampled a GPU target */
static uint32_t s_rt_self_samples = 0;  /* ... the one they draw into (untextured) */
/* The colour surface the last draw went to: what flip shows when no target
 * stands for the swap's framebuffer (as the D3D11 back end does). */
static uint32_t s_last_draw_va = 0;

/* Flips since start: the texture cache's "decoded in this frame" stamp
 * (s_flip_count is reset by the statistics line every 10 s). */
static uint32_t s_frame_no = 0;

static D3D9TargetEntry s_targets[MAX_TARGETS];
static uint32_t s_num_targets = 0;

/* Depth surfaces, by the title's address as in its memory: titles draw into
 * several colour surfaces with one depth buffer (a scene and the two it is
 * shown from, the faces of a cube map). At 1280x1024 one of its own for each
 * target took 12 MB of a 64 MB card, and textures no longer fitted beside them. */
static struct {
    uint32_t va, format, w, h;
    uint32_t used_frame;
    IDirect3DSurface9 *surface;         /* NULL: a free slot */
} s_depths[2 * MAX_TARGETS];

/* Release the depth surfaces that go with no target and were not used for
 * `idle` frames. */
static void depths_trim(uint32_t idle)
{
    uint32_t i, k;
    for (i = 0; i < 2 * MAX_TARGETS; i++) {
        if (!s_depths[i].surface || s_frame_no - s_depths[i].used_frame < idle)
            continue;
        for (k = 0; k < s_num_targets && s_targets[k].depth_stencil != s_depths[i].surface; k++)
            ;
        if (k == s_num_targets) {
            IDirect3DSurface9_Release(s_depths[i].surface);
            s_depths[i].surface = NULL;
        }
    }
}

/* Release a target's colour texture and its surface; the slot holds none until
 * a new one is made in it. Its depth surface goes with depths_trim. */
static void d3d9_forget_setup(void);
static void target_release(D3D9TargetEntry *e)
{
    d3d9_forget_setup();
    if (e->render_target) {
        IDirect3DSurface9_Release(e->render_target);
        e->render_target = NULL;
    }
    if (e->rt_texture) {
        IDirect3DTexture9_Release(e->rt_texture);
        e->rt_texture = NULL;
    }
    e->depth_stencil = e->depth = NULL;
    e->zeta_format = NO_DEPTH_YET;
    e->color_va = NO_TARGET;
}

static HRESULT d3d9_budget(uint32_t bytes);

/* The colour surface as level 0 of a render-target texture, so a later draw
 * can sample what was drawn here: titles draw a scene into one surface and
 * copy it to the framebuffer with a textured draw, and on the GPU the guest
 * copy of that surface is never written. */
static HRESULT target_create_color(IDirect3DDevice9 *dev, D3D9TargetEntry *e,
                                   uint32_t w, uint32_t h, uint32_t aax, uint32_t aay)
{
    HRESULT hr;
    e->aax = aax;
    e->aay = aay;
    e->tw = e->guest_size ? w : nv2a_res_len(&s_res, w, s_res.x, aax);
    e->th = e->guest_size ? h : nv2a_res_len(&s_res, h, s_res.y, aay);
    hr = d3d9_budget(e->tw * e->th * 4);
    if (SUCCEEDED(hr))
        hr = IDirect3DDevice9_CreateTexture(dev, e->tw, e->th, 1, D3DUSAGE_RENDERTARGET,
                                                D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
                                                &e->rt_texture, NULL);
    if (FAILED(hr)) {
        e->rt_texture = NULL;
        return hr;
    }
    d3d9_forget_setup();                /* a texture read from memory may be this target now */
    hr = IDirect3DTexture9_GetSurfaceLevel(e->rt_texture, 0, &e->render_target);
    if (FAILED(hr)) {
        IDirect3DTexture9_Release(e->rt_texture);
        e->rt_texture = NULL;
        e->render_target = NULL;
    }
    return hr;
}
static uint64_t s_access_counter = 0;

/* Statistics */
static uint32_t s_flip_count = 0;
static uint32_t s_clear_count = 0;
static uint32_t s_partial_colour_masks = 0;
#include "nv2a_d3d9_verts.h"

/* ... */

static uint32_t s_surfaces_made;            /* targets and depth surfaces, since the start */
static uint32_t s_draw_count = 0;
static uint32_t s_triangles = 0;
static uint32_t s_behind_eye = 0;
static uint32_t s_skipped_prims = 0;
static uint32_t s_skipped_lit = 0;
static uint32_t s_skipped_no_interp = 0;
static uint32_t s_bad_attr = 0;
/* Part 3 render-state statistics */
static uint32_t s_unknown_enums = 0;
static uint32_t s_approx_blend_factors = 0;
static uint32_t s_wbuffer_draws = 0;
static uint32_t s_near_clipped = 0;     /* triangles cut on the CPU: nv2a_d3d9_verts.c */
static uint32_t s_fog_left_out = 0;     /* title programs with fog on, drawn without */
static uint32_t s_depth_clamp_draws = 0;
static uint32_t s_culled_whole = 0;
static uint32_t s_state_sent = 0;
static uint32_t s_state_skipped = 0;
static DWORD s_last_stats_tick = 0;

/* Cached last SetRenderState value; -1 means "unknown / not yet set".
 * Reset after each device reset so stale values are not reused. */
#define MAX_RENDER_STATES 256
static DWORD s_cached_state[MAX_RENDER_STATES];
static uint8_t s_cached_valid[MAX_RENDER_STATES];   /* 1: s_cached_state holds the device's value */

/* Texture decoder hook: NULL means use nv2a_gpu_decode_texture directly. */
static Nv2aD3d9TexDecoder s_tex_decoder = NULL;

/* RECOMP_NV2A_D3D9_TEXCACHE: unset or "dirty", a texture is read again when
 * the title wrote its bytes (or palette) since, found from the pages
 * (guest_dirty.h; where they are not tracked, on its first use in each frame);
 * "frame" reads on the first use in every frame; "static" reads once
 * (benchmarks: a texture rewritten in place then keeps its first picture). */
enum { TEX_DIRTY, TEX_FRAME, TEX_STATIC };
static int s_tex_mode = TEX_DIRTY;

/* What an upload was read from: one range of guest memory, and a palette. */
typedef struct {
    uint64_t sig, psig;             /* guest_dirty signatures at the read */
    uint32_t epoch;                 /* guest_dirty_epoch when last found unchanged */
    uint32_t frame;                 /* s_frame_no of the read */
    uint8_t  filled;                /* read at least once */
    uint8_t  failed;                /* the last read or its upload did not work */
    uint8_t  watched;               /* sig and psig are live */
} D3D9TexSource;

#define TEX_PALETTE_BYTES (256u * 4u)

/* Texture cache: decoded or DXT textures by key. */
#define TEXCACHE_SIZE 4096                /* a power of two */
#define TEXCACHE_PROBE 16
#define TEXCACHE_KEY 7
typedef struct {
    uint32_t key[TEXCACHE_KEY];
    IDirect3DBaseTexture9 *texture;
    uint8_t kind;                 /* 0 = 2D, 1 = cube, 2 = volume, 3 = 2D, DXT as stored */
    uint32_t seen_frame;          /* s_frame_no of the last draw with it */
    D3D9TexSource src;
    uint64_t last_use;
    uint8_t  used;                  /* the slot holds a key */
} D3D9TexCacheEntry;
static D3D9TexCacheEntry s_texcache[TEXCACHE_SIZE];
static uint32_t s_texcache_entries = 0;
static uint32_t s_texcache_evictions = 0;
static uint32_t s_texcache_given_up = 0;
static uint64_t s_tex_access_counter = 0;

/* What the textures take of the card, for the 10 s line: a frame that draws
 * with more than fits has the driver send them again and again, and one read
 * again soon after it was given up should have stayed. */
#define TEX_SOON_FRAMES 600
static uint32_t s_tex_frame_bytes, s_tex_most_bytes;    /* drawn with: this frame, the most in one */
static uint32_t s_tex_soon, s_tex_soon_bytes;
static struct { uint32_t hash, frame; } s_tex_gone[1024];   /* the last ones released */

static uint32_t tex_bytes(const D3D9TexCacheEntry *e)
{
    const uint32_t texels = (e->key[1] & 0xFFFF) * (e->key[1] >> 16);
    if (!e->texture)
        return 0;
    return e->kind == 3 ? texels >> (e->key[2] == 0x0C)     /* DXT1: half a byte each */
         : texels * 4 * (e->kind == 1 ? 6 : e->kind == 2 ? e->key[6] & 0xFFFF : 1);
}

static uint32_t texcache_hash(const uint32_t *key)
{
    uint32_t i, h = 2166136261u;
    for (i = 0; i < TEXCACHE_KEY; i++)
        h = (h ^ key[i]) * 16777619u;
    h ^= h >> 15;                           /* the product's high bits carry the key */
    h *= 2246822519u;
    return h ^ h >> 13;
}

/* Release the texture of an entry and free its slot. */
static void texcache_drop(D3D9TexCacheEntry *e)
{
    const uint32_t h = texcache_hash(e->key);
    if (e->texture)
        IDirect3DBaseTexture9_Release(e->texture);
    s_tex_gone[h & 1023].hash = h;
    s_tex_gone[h & 1023].frame = s_frame_no;
    memset(e, 0, sizeof *e);
    s_texcache_entries--;
}
static uint32_t s_texcache_textured_draws = 0;
static uint32_t s_texcache_decodes = 0;
static uint64_t s_texcache_bytes_decoded = 0;
static uint32_t s_texcache_decode_failures = 0;
static uint32_t s_texcache_mips_not_uploaded = 0;
static uint32_t s_texcache_cube_maps = 0;   /* cube maps with real IDirect3DBaseTexture9 cube */
static uint32_t s_texcache_volume_maps = 0;
static uint32_t s_cube_faces_copied = 0;    /* cube map faces taken from GPU targets */
static uint32_t s_shadow_lit = 0;              /* shadow-map lookups drawn lit */
static IDirect3DTexture9 *s_lit_tex, *s_zero_tex;
static int s_projected[4];              /* stage divides by q; -1: not known */
static uint32_t s_texcache_cube_as_2d = 0;  /* cube flag but fell back to 2D-of-face-0 */
static uint32_t s_texcache_volume_as_2d = 0; /* volume textures drawn as their first slice */
static uint64_t s_texcache_bytes_stored = 0;
/* Reads since the start, and those the 10 s line has told of: decoded; DXT
 * sent as stored; of both, more than one of a texture (or cube face) within a
 * frame, as when it shares a page with data written for every draw. */
enum { TEX_DECODED, TEX_STORED, TEX_AGAIN, TEX_READS };
static uint32_t s_tex_reads[TEX_READS], s_tex_told[TEX_READS];
static int s_dxt_formats;                   /* bit 0 DXT1, 1 DXT3, 2 DXT5: textures of the device */
static int s_cube_maps, s_volume_maps;      /* the device has such textures */
static int s_volumes_off;                   /* tests: as on a device without volume textures */

/* The DXT formats the device samples from a texture as they are stored.
 * RECOMP_NV2A_D3D9_DXT=0: none, every texture is decoded. */
static int d3d9_dxt_formats(void)
{
    static const D3DFORMAT f[3] = { D3DFMT_DXT1, D3DFMT_DXT3, D3DFMT_DXT5 };
    const char *e = getenv("RECOMP_NV2A_D3D9_DXT");
    D3DDEVICE_CREATION_PARAMETERS cp;
    D3DDISPLAYMODE mode;
    int i, ok = 0;
    if ((e && *e == '0') || FAILED(IDirect3DDevice9_GetCreationParameters(s_device, &cp))
        || FAILED(IDirect3D9_GetAdapterDisplayMode(s_d3d, cp.AdapterOrdinal, &mode)))
        return 0;
    for (i = 0; i < 3; i++)
        if (SUCCEEDED(IDirect3D9_CheckDeviceFormat(s_d3d, cp.AdapterOrdinal, cp.DeviceType,
                                                   mode.Format, 0, D3DRTYPE_TEXTURE, f[i])))
            ok |= 1 << i;
    return ok;
}

/* Must [p, p + n), read into `src` before, be read again? */
static int tex_source_stale(D3D9TexSource *src, const void *p, size_t n, const void *palette)
{
    uint32_t epoch;
    if (!src->filled)
        return 1;
    if (s_tex_mode == TEX_STATIC && !src->failed)
        return 0;
    if (!src->watched)
        return src->frame != s_frame_no;
    epoch = guest_dirty_epoch();
    if (epoch == src->epoch)
        return 0;
    if (guest_dirty_changed(p, n, src->sig)
        || (palette && guest_dirty_changed(palette, TEX_PALETTE_BYTES, src->psig)))
        return 1;
    src->epoch = epoch;
    return 0;
}

/* Before [p, p + n) is read: a write from here on shows up next time. */
static void tex_source_watch(D3D9TexSource *src, const void *p, size_t n, const void *palette)
{
    if (src->filled && src->frame == s_frame_no)
        s_tex_reads[TEX_AGAIN]++;
    src->epoch = guest_dirty_epoch();
    src->watched = s_tex_mode == TEX_DIRTY && guest_dirty_watch(p, n, &src->sig)
                   && (!palette || guest_dirty_watch(palette, TEX_PALETTE_BYTES, &src->psig));
}

/* After it. A read or an upload that failed is tried again in the next frame,
 * in every mode, written or not: the device may have been out of memory. */
static void tex_source_read(D3D9TexSource *src, int ok)
{
    src->filled = 1;
    src->frame = s_frame_no;
    src->failed = !ok;
    if (!ok)
        src->watched = 0;
}

static LRESULT CALLBACK nv2a_d3d9_hidden_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

static HWND nv2a_d3d9_create_hidden_window(void)
{
    WNDCLASSA wc;
    HINSTANCE hinst = GetModuleHandleA(NULL);
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = nv2a_d3d9_hidden_wndproc;
    wc.hInstance = hinst;
    wc.lpszClassName = "Nv2aD3D9HiddenWindow";
    RegisterClassA(&wc);
    return CreateWindowExA(0, "Nv2aD3D9HiddenWindow", "NV2A D3D9 Hidden",
                           WS_POPUP, 0, 0, 64, 64, NULL, NULL, hinst, NULL);
}

/* ---- What the device holds: only what changes goes to it -----------------
 * About 5 ms of an 86 ms race frame on an Athlon XP with a GeForce4 Ti.
 * RECOMP_NV2A_D3D9_RESEND=1: every call goes through (comparison). */
#define BOUND_STAGES 8
#define BOUND_PS_CONST 32
static struct {
    IDirect3DBaseTexture9 *tex[BOUND_STAGES];
    DWORD samp[BOUND_STAGES][16], tss[BOUND_STAGES][40];
    uint8_t tex_ok[BOUND_STAGES], samp_ok[BOUND_STAGES][16], tss_ok[BOUND_STAGES][40];
    IDirect3DSurface9 *rt, *ds;
    IDirect3DVertexShader9 *vs;
    IDirect3DPixelShader9 *ps;
    IDirect3DVertexDeclaration9 *decl;
    IDirect3DVertexBuffer9 *vb;
    IDirect3DIndexBuffer9 *ib;
    DWORD fvf;
    UINT vb_offset, vb_stride;
    float ps_c[BOUND_PS_CONST][4];
    uint32_t ps_c_n;                    /* pixel constants the device holds: ps_c[0 .. n-1] */
    RECT scissor;
    uint8_t target_ok, vs_ok, ps_ok, decl_ok, fvf_ok, vb_ok, ib_ok, scissor_ok;
} s_bound;
static int s_resend = -1;

/* ---- What the last draw set up, for a next one that would set up the same --
 * Most draws of a race change the object's constants and geometry alone: the
 * registers are the same (Nv2aGpuDraw.regs_gen), so target, state, textures
 * and combiners stand as they are. Whoever changes any of these without a
 * draw calls d3d9_forget_setup().
 * RECOMP_NV2A_D3D9_REUSE=0: every draw sets up everything (comparison). */
typedef struct {
    Nv2aGpuTexture tx;
    const D3D9TargetEntry *t;
    IDirect3DBaseTexture9 *tex;
    uint32_t epoch, frame;
    uint8_t ok, kind;
} D3D9StageSetup;
static struct {
    uint32_t regs_gen;                  /* 0: nothing to reuse */
    uint32_t epoch, frame, mode, combiners;
    Nv2aGpuSurface surf;
    const D3D9TargetEntry *t;
    IDirect3DSurface9 *depth;
    const void *ps1;                    /* D3D9Ps1State; NULL: ps_2_x */
    float tex_scale[4], ps1_scale[4][4], fog_mad[4];
    const void *vs;                     /* the constants held are this program's ... */
    uint32_t constants_gen, constants_ok;   /* ... and these */
} s_setup;
static struct {                         /* d3d9_apply_state's last call */
    Nv2aRenderState rs;
    int ok, has_depth, drawn;
    float zmax, slope, wnear;
} s_state_in;
static D3D9StageSetup s_stage_in[NV2A_GPU_STAGES];
static uint32_t s_kept[4], s_kept_told[4];      /* draws: the setup, its constants too; else the state; stages */

static void d3d9_forget_setup(void)
{
    s_setup.regs_gen = 0;
    s_setup.vs = NULL;
    s_state_in.ok = 0;
    s_stage_in[0].ok = s_stage_in[1].ok = s_stage_in[2].ok = s_stage_in[3].ok = 0;
}

static void nv2a_d3d9_set_render_state(D3DRENDERSTATETYPE type, DWORD value);

static void d3d9_forget_bound(void)
{
    memset(&s_bound, 0, sizeof s_bound);
    d3d9_forget_setup();
}

static int d3d9_same(int same)
{
    if (s_resend < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D9_RESEND");
        s_resend = e && e[0] == '1';
    }
    return same && !s_resend;
}

static void d3d9_set_target(IDirect3DSurface9 *rt, IDirect3DSurface9 *ds)
{
    if (d3d9_same(s_bound.target_ok && s_bound.rt == rt && s_bound.ds == ds))
        return;
    s_bound.scissor_ok = 0;                 /* a new target takes its own size as the scissor */
    s_bound.target_ok = SUCCEEDED(IDirect3DDevice9_SetRenderTarget(s_device, 0, rt))
                      & SUCCEEDED(IDirect3DDevice9_SetDepthStencilSurface(s_device, ds));
    s_bound.rt = rt;
    s_bound.ds = ds;
}

/* NULL: the whole target. */
static void d3d9_set_scissor(const RECT *rc)
{
    if (rc && !d3d9_same(s_bound.scissor_ok && !memcmp(rc, &s_bound.scissor, sizeof *rc))) {
        s_bound.scissor_ok = SUCCEEDED(IDirect3DDevice9_SetScissorRect(s_device, rc));
        s_bound.scissor = *rc;
    }
    nv2a_d3d9_set_render_state(D3DRS_SCISSORTESTENABLE, rc != NULL);
}

static void d3d9_set_texture(DWORD i, IDirect3DBaseTexture9 *tex)
{
    if (i < BOUND_STAGES && d3d9_same(s_bound.tex_ok[i] && s_bound.tex[i] == tex))
        return;
    if (SUCCEEDED(IDirect3DDevice9_SetTexture(s_device, i, tex)) && i < BOUND_STAGES) {
        s_bound.tex[i] = tex;
        s_bound.tex_ok[i] = 1;
    }
}

static void d3d9_set_sampler(DWORD i, D3DSAMPLERSTATETYPE type, DWORD value)
{
    const int kept = i < BOUND_STAGES && (unsigned)type < 16;
    if (kept && d3d9_same(s_bound.samp_ok[i][type] && s_bound.samp[i][type] == value))
        return;
    IDirect3DDevice9_SetSamplerState(s_device, i, type, value);
    if (kept) {
        s_bound.samp[i][type] = value;
        s_bound.samp_ok[i][type] = 1;
    }
}

static void d3d9_set_stage(DWORD i, D3DTEXTURESTAGESTATETYPE type, DWORD value)
{
    const int kept = i < BOUND_STAGES && (unsigned)type < 40;
    if (kept && d3d9_same(s_bound.tss_ok[i][type] && s_bound.tss[i][type] == value))
        return;
    IDirect3DDevice9_SetTextureStageState(s_device, i, type, value);
    if (kept) {
        s_bound.tss[i][type] = value;
        s_bound.tss_ok[i][type] = 1;
    }
}

static void d3d9_set_vs(IDirect3DVertexShader9 *vs)
{
    if (d3d9_same(s_bound.vs_ok && s_bound.vs == vs))
        return;
    s_bound.vs_ok = SUCCEEDED(IDirect3DDevice9_SetVertexShader(s_device, vs));
    s_bound.vs = vs;
}

static void d3d9_set_ps(IDirect3DPixelShader9 *ps)
{
    if (d3d9_same(s_bound.ps_ok && s_bound.ps == ps))
        return;
    s_bound.ps_ok = SUCCEEDED(IDirect3DDevice9_SetPixelShader(s_device, ps));
    s_bound.ps = ps;
}

/* A declaration and a vertex format replace each other. */
static void d3d9_set_decl(IDirect3DVertexDeclaration9 *decl)
{
    if (d3d9_same(s_bound.decl_ok && s_bound.decl == decl))
        return;
    s_bound.decl_ok = SUCCEEDED(IDirect3DDevice9_SetVertexDeclaration(s_device, decl));
    s_bound.decl = decl;
    s_bound.fvf_ok = 0;
}

static void d3d9_set_fvf(DWORD fvf)
{
    if (d3d9_same(s_bound.fvf_ok && s_bound.fvf == fvf))
        return;
    s_bound.fvf_ok = SUCCEEDED(IDirect3DDevice9_SetFVF(s_device, fvf));
    s_bound.fvf = fvf;
    s_bound.decl_ok = 0;
}

static void d3d9_set_stream(IDirect3DVertexBuffer9 *vb, UINT offset, UINT stride)
{
    if (d3d9_same(s_bound.vb_ok && s_bound.vb == vb && s_bound.vb_offset == offset && s_bound.vb_stride == stride))
        return;
    s_bound.vb_ok = SUCCEEDED(IDirect3DDevice9_SetStreamSource(s_device, 0, vb, offset, stride));
    s_bound.vb = vb;
    s_bound.vb_offset = offset;
    s_bound.vb_stride = stride;
}

static void d3d9_set_indices(IDirect3DIndexBuffer9 *ib)
{
    if (d3d9_same(s_bound.ib_ok && s_bound.ib == ib))
        return;
    s_bound.ib_ok = SUCCEEDED(IDirect3DDevice9_SetIndices(s_device, ib));
    s_bound.ib = ib;
}

/* The next run of registers in c[from..n) that differ from what the device
 * holds (had[0..held)): its start in *lo, returns its end, or 0 when none is
 * left. One equal register between two others goes along, as a call of its
 * own costs as much. */
static uint32_t d3d9_const_run(const float (*c)[4], const float (*had)[4], uint32_t held, uint32_t from,
                               uint32_t n, uint32_t *lo)
{
    uint32_t i = from, hi;
#define CONST_DIFFERS(k) (s_resend == 1 || (k) >= held || memcmp(c[k], had[k], 16))
    while (i < n && !CONST_DIFFERS(i)) i++;
    if (i >= n)
        return 0;
    *lo = i;
    hi = i + 1;
    while (hi < n && (CONST_DIFFERS(hi) || (hi + 1 < n && CONST_DIFFERS(hi + 1)))) hi++;
#undef CONST_DIFFERS
    return hi;
}

static void d3d9_set_ps_const(const float (*c)[4], uint32_t n)
{
    uint32_t lo, hi = 0;
    if (n > BOUND_PS_CONST) {
        IDirect3DDevice9_SetPixelShaderConstantF(s_device, 0, &c[0][0], n);
        s_bound.ps_c_n = 0;
        return;
    }
    while ((hi = d3d9_const_run(c, (const float (*)[4])s_bound.ps_c, s_bound.ps_c_n, hi, n, &lo)) != 0) {
        IDirect3DDevice9_SetPixelShaderConstantF(s_device, lo, &c[lo][0], hi - lo);
        memcpy(s_bound.ps_c[lo], c[lo], 16 * (hi - lo));
    }
    if (n > s_bound.ps_c_n)
        s_bound.ps_c_n = n;
}

/* RECOMP_NV2A_D3D9_PROBE=1: where a frame's time goes. From the first frame of
 * 100000 indices on, every 40 flips another part is left out (the pixels, all
 * but one triangle a draw, the draws, new vertex constants) or all states are sent for every draw, and the time
 * inside the calls is printed for each; `card` waits at the end of a frame for
 * the card to finish it. A diagnostic: the picture is wrong while it runs. */
enum { PM_WHOLE, PM_WAIT, PM_NO_PIXELS, PM_ONE_TRIANGLE, PM_NO_DRAWS, PM_CONST_KEPT, PM_RESEND, PM_N };
enum { PC_CARD, PC_DRAW, PC_VB, PC_IB, PC_PRESENT, PC_CLEAR, PC_COPY, PC_CONST, PC_TARGET, PC_SCENE, PC_PS,
       PC_STATE, PC_N };
static int s_probe = -1, s_probe_mode = -1;
static IDirect3DQuery9 *s_done_query;
static uint64_t s_probe_c[PC_N];
static uint32_t s_probe_verts, s_probe_idx;

static int d3d9_probe_on(void)
{
    if (s_probe < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D9_PROBE");
        s_probe = e ? atoi(e) : 0;
    }
    return s_probe;
}

/* May a draw build on what the last one set up? */
static int d3d9_reuse(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D9_REUSE");
        on = !(e && e[0] == '0');
    }
    return on && d3d9_same(1) && s_probe_mode <= PM_WAIT;
}

/* What names the draw's registers; 0 when nothing does. */
static uint32_t d3d9_regs_key(const Nv2aGpuDraw *d)
{
    return d->regs_gen ? d->regs_gen : d->state_gen;
}

/* The same calls for the line below a [SLOW-FRAME]: the sum of each kind and the
 * longest single ones, with the draw they belong to. The processor's own
 * counter: two clocks around each of 5000 calls would show in the frame. */
#define CALLS_TOP 5
static struct { uint64_t sum[PC_N], from; struct { uint64_t t; uint32_t kind, draw; } top[CALLS_TOP]; } s_calls;
static int s_calls_on;

#if defined(_M_IX86) || defined(_M_X64)
#define calls_clock() __rdtsc()
#else
#define calls_clock() 0u
#endif

static void calls_done(int k, uint64_t t)
{
    int i, least = 0;
    s_calls.sum[k] += t;
    if (t < 100000u)                    /* 0.05 ms at 2 GHz */
        return;
    for (i = 1; i < CALLS_TOP; i++)
        if (s_calls.top[i].t < s_calls.top[least].t)
            least = i;
    if (t > s_calls.top[least].t) {
        s_calls.top[least].t = t;
        s_calls.top[least].kind = (uint32_t)k;
        s_calls.top[least].draw = s_draw_count;
    }
}

#define PROBE(k, call) do { \
        if (s_calls_on) { \
            const uint64_t c_ = calls_clock(); \
            call; \
            calls_done(k, calls_clock() - c_); \
        } else if (d3d9_probe_on()) { \
            LARGE_INTEGER a_, b_; \
            QueryPerformanceCounter(&a_); \
            call; \
            QueryPerformanceCounter(&b_); \
            s_probe_c[k] += (uint64_t)(b_.QuadPart - a_.QuadPart); \
        } else { \
            call; \
        } \
    } while (0)

static void d3d9_probe_flip(void)
{
    static const char *const mode[PM_N] = { "whole", "whole, waited for", "no pixels", "one triangle a draw",
                                            "no draws", "old constants", "all sent again" };
    static LARGE_INTEGER from, freq;
    static uint32_t flips;
    LARGE_INTEGER now;
    double k;
    if (d3d9_probe_on() != 1)
        return;
    if (s_probe_mode < 0) {
        const int heavy = s_probe_idx > 100000;
        s_probe_idx = s_probe_verts = 0;
        memset(s_probe_c, 0, sizeof s_probe_c);
        if (heavy) {
            s_probe_mode = 0;
            QueryPerformanceCounter(&from);
        }
        return;
    }
    if (++flips % 40)
        return;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    k = 1000.0 / 40.0 / (double)freq.QuadPart;
    fprintf(stderr, "  [D3D9-PROBE] %-20s %6.1f ms a frame: draw %.2f vb %.2f ib %.2f present %.2f clear %.2f "
            "copy %.2f const %.2f target %.2f scene %.2f ps %.2f card %.2f; %u vertices %u indices\n", mode[s_probe_mode],
            (double)(now.QuadPart - from.QuadPart) * k, s_probe_c[PC_DRAW] * k, s_probe_c[PC_VB] * k,
            s_probe_c[PC_IB] * k, s_probe_c[PC_PRESENT] * k, s_probe_c[PC_CLEAR] * k, s_probe_c[PC_COPY] * k,
            s_probe_c[PC_CONST] * k, s_probe_c[PC_TARGET] * k, s_probe_c[PC_SCENE] * k, s_probe_c[PC_PS] * k, s_probe_c[PC_CARD] * k,
            s_probe_verts / 40, s_probe_idx / 40);
    memset(s_probe_c, 0, sizeof s_probe_c);
    s_probe_verts = s_probe_idx = 0;
    s_probe_mode = (s_probe_mode + 1) % PM_N;
    s_resend = s_probe_mode == PM_RESEND;
    from = now;
}

/* The card's own time still left when all calls of the frame are made. */
static void d3d9_probe_wait(void)
{
    if (d3d9_probe_on() != 1 || s_probe_mode < PM_WAIT)
        return;
    if (!s_done_query && FAILED(IDirect3DDevice9_CreateQuery(s_device, D3DQUERYTYPE_EVENT, &s_done_query)))
        return;
    IDirect3DQuery9_Issue(s_done_query, D3DISSUE_END);
    PROBE(PC_CARD, while (IDirect3DQuery9_GetData(s_done_query, NULL, 0, D3DGETDATA_FLUSH) == S_FALSE) {});
}

/* What the back end had to make in this frame, for the line below a
 * [SLOW-FRAME]: seldom enough that a clock around each costs nothing. A
 * managed texture goes to the card with the first draw that takes it, so that
 * draw is timed too. The times are the clock's: another thread may have run. */
enum { WORK_MESH, WORK_TEX, WORK_SHADER, WORK_FRESH, WORK_GONE, WORK_PRESENT, WORK_BACK, WORK_N };
static struct { uint32_t n; uint64_t bytes, ticks, most; } s_work[WORK_N];
static int s_work_fresh;                /* textures or a shader made since the last draw */

static uint64_t work_now(void)
{
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return (uint64_t)q.QuadPart;
}

static void work_done(int k, uint64_t from, uint64_t bytes)
{
    const uint64_t t = work_now() - from;
    s_work[k].n++;
    s_work[k].bytes += bytes;
    s_work[k].ticks += t;
    if (t > s_work[k].most)
        s_work[k].most = t;
}

/* One scene a frame. Windows XP hands the drawing over to the driver at every
 * EndScene: one around each draw cost more than the draws. */
static int s_in_scene;

static void d3d9_scene_begin(void)
{
    if (!s_in_scene)
        PROBE(PC_SCENE, s_in_scene = SUCCEEDED(IDirect3DDevice9_BeginScene(s_device)));
}

static void d3d9_scene_end(void)
{
    if (s_in_scene && s_device)
        PROBE(PC_SCENE, IDirect3DDevice9_EndScene(s_device));
    s_in_scene = 0;
}

/* RECOMP_NV2A_D3D9_EXCLUSIVE=<width>x<height>[@<Hz>]: the screen is the
 * title's own and Present swaps pages. In a window Present copies the frame,
 * and the driver of a GeForce4 spends processor time on it. */
static int s_exclusive_refused;
static volatile LONG s_fullscreen;

int nv2a_d3d9_fullscreen(void)
{
    return s_fullscreen;
}

static int d3d9_exclusive(uint32_t *w, uint32_t *h, uint32_t *hz)
{
    static int on = -1;
    static unsigned mw, mh, mhz;
    if (on < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D9_EXCLUSIVE");
        on = e && sscanf(e, "%ux%u@%u", &mw, &mh, &mhz) >= 2 && mw && mh;
    }
    if (!on || s_exclusive_refused)
        return 0;
    *w = mw;
    *h = mh;
    *hz = mhz;
    return 1;
}

/* With one processor every other program's turn comes out of a frame. While
 * the screen is the title's own its process goes one class up, and back as
 * soon as the screen is lost: the user is then in another program.
 * RECOMP_HOST_PRIORITY=0: never. */
static void d3d9_host_class(int on)
{
    static int wanted = -1;
    static DWORD before;                /* the class to go back to; 0 while not raised */
    if (wanted < 0) {
        const char *e = getenv("RECOMP_HOST_PRIORITY");
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        wanted = si.dwNumberOfProcessors == 1 && !(e && e[0] == '0');
    }
    if (on && wanted && !before) {
        const DWORD is = GetPriorityClass(GetCurrentProcess());
        /* a class the user chose stays */
        if (is == NORMAL_PRIORITY_CLASS && SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS)) {
            before = is;
            fprintf(stderr, "  [NV2A-D3D9] full screen on one processor: above other programs\n");
        }
    } else if (!on && before) {
        SetPriorityClass(GetCurrentProcess(), before);
        before = 0;
    }
}

static void menu_release(void);

static void d3d9_present_params(D3DPRESENT_PARAMETERS *pp, uint32_t w, uint32_t h, int exclusive)
{
    uint32_t hz = 0;
    memset(pp, 0, sizeof *pp);
    pp->Windowed = !(exclusive && d3d9_exclusive(&w, &h, &hz));
    pp->SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp->BackBufferFormat = D3DFMT_X8R8G8B8;
    pp->BackBufferWidth = w;
    pp->BackBufferHeight = h;
    pp->BackBufferCount = 1;
    pp->FullScreen_RefreshRateInHz = hz;
    pp->PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    pp->hDeviceWindow = s_window ? s_window : s_hidden_window;
}

/* The size the back buffer has for a window of w x h. */
static void d3d9_back_size(uint32_t *w, uint32_t *h)
{
    uint32_t hz;
    if (s_window && s_window != s_hidden_window)
        d3d9_exclusive(w, h, &hz);
}

static int d3d9_reset(uint32_t w, uint32_t h)
{
    d3d9_scene_end();
    if (w == 0) w = 1;
    if (h == 0) h = 1;

    if (s_device) {
        IDirect3DDevice9_SetDepthStencilSurface(s_device, NULL);
        d3d9_forget_bound();
    }
    if (s_done_query) {                    /* no Reset while a query lives */
        IDirect3DQuery9_Release(s_done_query);
        s_done_query = NULL;
    }
    uint32_t i;
    for (i = 0; i < s_num_targets; i++) {
        target_release(&s_targets[i]);
    }
    s_num_targets = 0;
    depths_trim(0);

    d3d9_cubes_release();
    nv2a_d3d9_overlay_release();
    d3d9_vb_release_all();              /* and the rings */
    if (!s_device) return -1;

    memset(s_cached_state, 0xFF, sizeof(s_cached_state));
    memset(s_cached_valid, 0, sizeof(s_cached_valid));
    d3d9_forget_bound();

    D3DPRESENT_PARAMETERS pp;
    d3d9_back_size(&w, &h);
    d3d9_present_params(&pp, w, h, s_window && s_window != s_hidden_window);

    HRESULT hr;
    if (!pp.Windowed)
        s_fullscreen = 1;               /* before it: Reset has the window drawn */
    hr = IDirect3DDevice9_Reset(s_device, &pp);
    s_fullscreen = SUCCEEDED(hr) && !pp.Windowed;
    d3d9_host_class(s_fullscreen);
    if (!pp.Windowed) {
        fprintf(stderr, "  [NV2A-D3D9] full screen %ux%u: %s (0x%08X)\n", w, h,
                SUCCEEDED(hr) ? "ok" : "failed", (unsigned)hr);
        if (FAILED(hr) && hr != D3DERR_DEVICELOST)      /* no such mode: the window from now on */
            s_exclusive_refused = 1;
    }
    if (SUCCEEDED(hr)) {
        s_bb_w = w;
        s_bb_h = h;
        s_need_reset = 0;
        return 0;
    } else {
        s_need_reset = 1;
        return -1;
    }
}

int nv2a_d3d9_init(void *hwnd)
{
    if (s_initialized) {
        if (hwnd && !s_window) {
            s_window = (HWND)hwnd;
        }
        return 0;
    }

    if (hwnd) {
        s_window = (HWND)hwnd;
    } else {
        if (!s_hidden_window) {
            s_hidden_window = nv2a_d3d9_create_hidden_window();
        }
        s_window = s_hidden_window;
    }

    s_d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!s_d3d) {
        fprintf(stderr, "  [NV2A-D3D9] Direct3DCreate9 failed\n");
        return -1;
    }

    D3DPRESENT_PARAMETERS pp;
    d3d9_present_params(&pp, 64, 64, 0);

    /* Vertex shaders on the GPU when it runs vs_1_1 (GeForce3/4 do): with
     * software vertex processing the D3D9 runtime emulates every shader on
     * the CPU, which cost the executor's thread four fifths of its time. */
    D3DCAPS9 caps;
    DWORD vp = D3DCREATE_SOFTWARE_VERTEXPROCESSING;
    if (SUCCEEDED(IDirect3D9_GetDeviceCaps(s_d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, &caps))
        && (caps.DevCaps & D3DDEVCAPS_HWTRANSFORMANDLIGHT)
        && caps.VertexShaderVersion >= D3DVS_VERSION(1, 1)
        && caps.MaxVertexShaderConst >= 96)
        vp = D3DCREATE_HARDWARE_VERTEXPROCESSING;
    HRESULT hr = IDirect3D9_CreateDevice(s_d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL,
                                         pp.hDeviceWindow, vp | D3DCREATE_FPU_PRESERVE,
                                         &pp, &s_device);
    if (FAILED(hr) && vp != D3DCREATE_SOFTWARE_VERTEXPROCESSING)
        hr = IDirect3D9_CreateDevice(s_d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL,
                                     pp.hDeviceWindow,
                                     D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE,
                                     &pp, &s_device);
    else if (SUCCEEDED(hr))
        fprintf(stderr, "  [NV2A-D3D9] device: %s vertex processing\n",
                vp == D3DCREATE_HARDWARE_VERTEXPROCESSING ? "hardware" : "software");
    if (FAILED(hr)) {
        hr = IDirect3D9_CreateDevice(s_d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_REF,
                                     pp.hDeviceWindow,
                                     D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE,
                                     &pp, &s_device);
        if (FAILED(hr)) {
            fprintf(stderr, "  [NV2A-D3D9] CreateDevice failed (0x%08X)\n", (unsigned int)hr);
            IDirect3D9_Release(s_d3d);
            s_d3d = NULL;
            return -1;
        }
    }

    if (nv2a_res_scale_env(&s_res)) {
        if (SUCCEEDED(IDirect3DDevice9_GetDeviceCaps(s_device, &caps)))
            s_res.max = min(caps.MaxTextureWidth, caps.MaxTextureHeight);
        fprintf(stderr, "  [NV2A-D3D9] internal resolution: guest sizes x %.3f wide, x %.3f high, less on"
                " an axis the title anti-aliases itself\n", s_res.x, s_res.y);
    }

    if (FAILED(IDirect3DDevice9_GetDeviceCaps(s_device, &caps)))
        memset(&caps, 0, sizeof caps);
    s_cube_maps = (caps.TextureCaps & D3DPTEXTURECAPS_CUBEMAP) != 0;
    s_volume_maps = (caps.TextureCaps & D3DPTEXTURECAPS_VOLUMEMAP) != 0;

    s_bb_w = 64;
    s_bb_h = 64;
    /* A new device starts from D3D9's defaults, not from what the cache
     * remembers of an earlier one. */
    memset(s_cached_valid, 0, sizeof(s_cached_valid));
    d3d9_forget_bound();
    memset(s_texcache, 0, sizeof(s_texcache));
    s_texcache_entries = 0;
    const char *e = getenv("RECOMP_NV2A_D3D9_TEXCACHE");
    s_tex_mode = e && *e == 's' ? TEX_STATIC : e && *e == 'f' ? TEX_FRAME : TEX_DIRTY;
    s_dxt_formats = d3d9_dxt_formats();
    fprintf(stderr, "  [NV2A-D3D9] textures are read %s; DXT as stored:%s%s%s%s\n",
            s_tex_mode == TEX_STATIC ? "once" : s_tex_mode == TEX_FRAME ? "in every frame"
                                                                        : "when written",
            s_dxt_formats & 1 ? " 1" : "", s_dxt_formats & 2 ? " 3" : "",
            s_dxt_formats & 4 ? " 5" : "", s_dxt_formats ? "" : " no");
    s_initialized = 1;
    s_last_stats_tick = GetTickCount();
    return 0;
}


void nv2a_d3d9_shutdown(void)
{
    uint32_t i;
    d3d9_scene_end();
    for (i = 0; i < s_num_targets; i++) {
        target_release(&s_targets[i]);
    }
    s_num_targets = 0;
    depths_trim(0);
    d3d9_cubes_release();
    menu_release();
    nv2a_d3d9_overlay_release();

    if (s_zero_tex) {
        IDirect3DTexture9_Release(s_zero_tex);
        s_zero_tex = NULL;
    }
    if (s_lit_tex) {
        IDirect3DTexture9_Release(s_lit_tex);
        s_lit_tex = NULL;
    }

    /* Release all cached textures */
    for (i = 0; i < TEXCACHE_SIZE; i++) {
        if (s_texcache[i].texture) {
            IDirect3DBaseTexture9_Release(s_texcache[i].texture);
            s_texcache[i].texture = NULL;
        }
        s_texcache[i].used = 0;
    }
    s_texcache_entries = 0;
    d3d9_vs_release_all();
    d3d9_vb_release_all();
    d3d9_ps_release_all();
    if (s_done_query) {
        IDirect3DQuery9_Release(s_done_query);
        s_done_query = NULL;
    }

    if (s_device) {
        IDirect3DDevice9_Release(s_device);
        s_device = NULL;
    }
    if (s_d3d) {
        IDirect3D9_Release(s_d3d);
        s_d3d = NULL;
    }
    if (s_hidden_window) {
        DestroyWindow(s_hidden_window);
        s_hidden_window = NULL;
    }
    s_window = NULL;
    s_window_req = NULL;
    s_fullscreen = 0;
    d3d9_host_class(0);
    s_initialized = 0;
}

void nv2a_d3d9_set_window(void *hwnd)
{
    s_window_req = (HWND)hwnd;
}

/* ---- When the card's memory is full --------------------------------------
 * Targets are the only things that must lie in the card's own memory, and at
 * 1280x1024 a dozen of them with their depth fill a 64 MB card. One that could
 * not be made used to lose every draw into it without a word. Now the card gets
 * back what nobody looks at, and what still does not fit is drawn at the
 * guest's own size. The mesh pool stays whole: the driver of a GeForce4 keeps
 * dynamic buffers in AGP memory, so a smaller pool leaves the targets no more
 * room, and meshes are copied again and again. */
#define TARGET_IDLE_FRAMES 150          /* longer than CUBE_FACE_FRAMES */
static int s_want_room;                 /* the driver refused a texture or a draw */
static uint32_t d3d9_pool_bytes(void);

static uint32_t d3d9_target_bytes(void)
{
    uint32_t i, sum = 0;
    for (i = 0; i < s_num_targets; i++)
        if (s_targets[i].rt_texture)
            sum += s_targets[i].tw * s_targets[i].th * 4;
    for (i = 0; i < 2 * MAX_TARGETS; i++)
        if (s_depths[i].surface)
            sum += s_depths[i].w * s_depths[i].h * 4;
    return sum;
}

/* RECOMP_NV2A_D3D9_BUDGET_MB=<size>: as on a card with that much for targets
 * (for tests: a large card never runs out). */
static HRESULT d3d9_budget(uint32_t bytes)
{
    const char *e = getenv("RECOMP_NV2A_D3D9_BUDGET_MB");
    const uint64_t mb = e && e[0] ? strtoul(e, NULL, 10) : 0;
    return mb && (uint64_t)d3d9_target_bytes() + bytes > mb << 20
           ? D3DERR_OUTOFVIDEOMEMORY : D3D_OK;
}

static int d3d9_is_full(HRESULT hr)
{
    return hr == D3DERR_OUTOFVIDEOMEMORY || hr == E_OUTOFMEMORY;
}

/* Did `hr` fail? Then the log says what, and what memory there was. */
static int d3d9_short(const char *what, uint32_t w, uint32_t h, HRESULT hr)
{
    static uint32_t told;
    MEMORYSTATUSEX m;
    if (SUCCEEDED(hr))
        return 0;
    if (hr == D3DERR_OUTOFVIDEOMEMORY)  /* the process's own is not the targets' to give */
        s_want_room = 1;
    if (hr == D3DERR_DEVICELOST || told++ >= 60)
        return 1;
    memset(&m, 0, sizeof m);
    m.dwLength = sizeof m;
    GlobalMemoryStatusEx(&m);
    fprintf(stderr, "  [NV2A-D3D9] frame %u: %s of %ux%u failed (0x%08X); targets hold %u KB, the mesh pool "
            "%u KB; free: %u MB for the card, %u MB of addresses\n", s_frame_no, what, w, h, (unsigned)hr,
            d3d9_target_bytes() >> 10, d3d9_pool_bytes() >> 10,
            IDirect3DDevice9_GetAvailableTextureMem(s_device) >> 20, (unsigned)(m.ullAvailVirtual >> 20));
    return 1;
}

/* What the device has bound stays in memory, released or not. */
static void d3d9_unbind_targets(void)
{
    IDirect3DSurface9 *back;
    DWORD i;
    d3d9_forget_setup();
    for (i = 0; i < BOUND_STAGES; i++)
        d3d9_set_texture(i, NULL);
    if (SUCCEEDED(IDirect3DDevice9_GetBackBuffer(s_device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &back))) {
        d3d9_set_target(back, NULL);
        IDirect3DSurface9_Release(back);
    }
}

/* Release the targets and depth surfaces out of use for `idle` frames, between
 * draws. 0: there are none. Freeing `evict_from` bytes or more, the textures go
 * too, so that those the driver put into AGP memory come back to the card: the
 * next frame sends every one again, 70-130 ms on an Athlon XP. */
static int d3d9_make_room(uint32_t idle, uint32_t evict_from)
{
    const uint32_t held = d3d9_target_bytes();
    uint32_t i, n = 0;
    d3d9_unbind_targets();
    for (i = 0; i < s_num_targets; i++)
        if (s_targets[i].render_target && s_frame_no - s_targets[i].seen_frame > idle) {
            target_release(&s_targets[i]);
            n++;
        }
    depths_trim(1);
    if (d3d9_target_bytes() == held)
        return 0;
    fprintf(stderr, "  [NV2A-D3D9] frame %u: %u targets out of use released, %u KB with depth\n", s_frame_no, n,
            (held - d3d9_target_bytes()) >> 10);
    if (held - d3d9_target_bytes() >= evict_from)
        IDirect3DDevice9_EvictManagedResources(s_device);
    return 1;
}

/* At a flip: a card with little left does not wait for a surface to fail. What a
 * driver takes back by itself are the textures, and then it sends them again in
 * each frame; the targets of the menus before a race cost it that way without
 * one error. With room to spare they stay, in case the title comes back to them.
 *
 * A frame of LOAD_MS or more is a title that loads: what the scene before left
 * goes then, before the new one's textures need the place, and nobody sees the
 * time it takes. Otherwise it went seconds into a race, in a frame of its own. */
#define TIGHT_BYTES (32u << 20)
#define EVICT_BYTES (4u << 20)          /* less is not worth sending all textures again */
#define LOAD_MS 200u
#define LOAD_IDLE_FRAMES 40
static int s_tight;
static void d3d9_trim_targets(void)
{
    static DWORD last;
    const DWORD now = GetTickCount(), took = now - last;
    const char *e;
    uint32_t mb, i;
    const int first = last == 0;
    last = now;
    if (!first && took >= LOAD_MS && s_device && !s_need_reset)
        for (i = 0; i < s_num_targets; i++)
            if (s_targets[i].render_target && s_frame_no - s_targets[i].seen_frame > LOAD_IDLE_FRAMES) {
                d3d9_make_room(LOAD_IDLE_FRAMES, UINT32_MAX);
                break;
            }
    if (s_frame_no % 32)
        return;
    e = getenv("RECOMP_NV2A_D3D9_BUDGET_MB");
    mb = e && e[0] ? strtoul(e, NULL, 10) : 0;
    s_tight = s_device && !s_need_reset
              && (mb ? (uint64_t)d3d9_target_bytes() + TIGHT_BYTES > (uint64_t)mb << 20
                     : IDirect3DDevice9_GetAvailableTextureMem(s_device) < TIGHT_BYTES);
    for (i = 0; s_tight && i < s_num_targets; i++)
        if (s_targets[i].render_target && s_frame_no - s_targets[i].seen_frame > TARGET_IDLE_FRAMES) {
            d3d9_make_room(TARGET_IDLE_FRAMES, EVICT_BYTES);
            break;
        }
}

/* The same for textures no draw took for a while: those of the menus, and of the
 * parts of a course the title left behind. Direct3D gives a managed texture's
 * place away only when a new one fits nowhere, and AGP memory counts as a place:
 * the new ones went there while old ones filled the card. One that is wanted
 * again is read again. Two at most in each frame: a release takes up to 2 ms on
 * an Athlon XP, and a part of a course has hundreds. One with depth stays ten
 * times as long: the processor decodes it, 20 ms there for the paint of one car. */
#define TEX_IDLE_FRAMES 300
static void texcache_trim(void)
{
    static uint32_t at;
    uint32_t n, gone = 0;
    for (n = 0; n < TEXCACHE_SIZE / 32 && gone < 2; n++) {
        D3D9TexCacheEntry *e = &s_texcache[at++ & (TEXCACHE_SIZE - 1)];
        if (!e->used || s_frame_no - e->seen_frame <= TEX_IDLE_FRAMES * (e->kind == 2 ? 10u : 1u))
            continue;
        {
            const uint64_t t0 = work_now();
            texcache_drop(e);
            work_done(WORK_GONE, t0, 0);
        }
        s_texcache_given_up++;
        gone++;
    }
}

/* Target `e` at the guest's size, with what was drawn in it. Its depth goes
 * first, so that both fit for a moment; the next draw makes another. 0: it has
 * that size, or not even that fits (then it has no texture). */
static int target_to_guest_size(D3D9TargetEntry *e)
{
    D3D9TargetEntry n;
    HRESULT hr;
    if (e->tw == e->width && e->th == e->height)
        return 0;
    d3d9_unbind_targets();
    e->depth_stencil = e->depth = NULL;
    e->zeta_format = NO_DEPTH_YET;
    depths_trim(0);
    n = *e;
    n.guest_size = 1;
    n.rt_texture = NULL;
    n.render_target = NULL;
    hr = target_create_color(s_device, &n, e->width, e->height, e->aax, e->aay);
    if (SUCCEEDED(hr))
        d3d9_short("a copy into a smaller target", e->width, e->height,
                   IDirect3DDevice9_StretchRect(s_device, e->render_target, NULL, n.render_target, NULL,
                                                D3DTEXF_LINEAR));
    target_release(e);
    if (FAILED(hr))
        hr = target_create_color(s_device, &n, n.width, n.height, n.aax, n.aay);
    if (d3d9_short("a smaller target", n.width, n.height, hr))
        return 0;
    *e = n;
    s_surfaces_made++;
    fprintf(stderr, "  [NV2A-D3D9] frame %u: no room, 0x%08X is drawn at %ux%u\n", s_frame_no, e->color_va,
            e->width, e->height);
    return 1;
}

/* When all else is given: of the targets but `keep` still larger than the
 * guest's, the one longest without a draw gets the guest's size. 0: none is. */
static int target_shrink_other(const D3D9TargetEntry *keep)
{
    D3D9TargetEntry *e = NULL;
    uint32_t i;
    for (i = 0; i < s_num_targets; i++) {
        D3D9TargetEntry *t = &s_targets[i];
        if (t != keep && t->render_target && (t->tw != t->width || t->th != t->height)
            && (!e || t->last_used < e->last_used))
            e = t;
    }
    if (!e)
        return 0;
    target_to_guest_size(e);
    return 1;
}

/* The depth surface that goes with target `e` for guest surface `s`: the one
 * all targets of that size share for the title's address and format, made when
 * there is none. Making surfaces is dear: on a GeForce4 under Windows XP two
 * targets made again in each frame took half of the frame. So one stays while
 * the title draws without depth or with another. */
static void target_depth(D3D9TargetEntry *e, const Nv2aGpuSurface *s)
{
    uint32_t i, slot;
    if (s->zeta_va != 0 && (e->zeta_format != s->zeta_format || e->zeta_va != s->zeta_va)) {
        D3DFORMAT zfmt = (s->zeta_format == 1) ? D3DFMT_D16 : D3DFMT_D24S8;
        HRESULT hr = D3D_OK;
        IDirect3DSurface9 *made = NULL;
        d3d9_forget_setup();
        e->depth_stencil = e->depth = NULL;
        e->zeta_format = NO_DEPTH_YET;
        for (;;) {
            for (i = 0, slot = 2 * MAX_TARGETS; i < 2 * MAX_TARGETS; i++)
                if (!s_depths[i].surface)
                    slot = i;
                else if (s_depths[i].va == s->zeta_va && s_depths[i].format == s->zeta_format
                         && s_depths[i].w == e->tw && s_depths[i].h == e->th)
                    break;
            if (i < 2 * MAX_TARGETS)
                break;
            if (slot == 2 * MAX_TARGETS) {      /* there are at most MAX_TARGETS in use */
                depths_trim(0);
                continue;
            }
            hr = d3d9_budget(e->tw * e->th * 4);
            if (SUCCEEDED(hr))
                hr = IDirect3DDevice9_CreateDepthStencilSurface(s_device, e->tw, e->th, zfmt,
                                                                D3DMULTISAMPLE_NONE, 0, TRUE, &made, NULL);
            if (!d3d9_short("a depth surface", e->tw, e->th, hr)) {
                i = slot;
                s_depths[i].va = s->zeta_va;
                s_depths[i].format = s->zeta_format;
                s_depths[i].w = e->tw;
                s_depths[i].h = e->th;
                s_depths[i].surface = made;
                s_surfaces_made++;
                break;
            }
            if (!d3d9_is_full(hr) || !(d3d9_make_room(TARGET_IDLE_FRAMES, 0) || target_to_guest_size(e) || !e->render_target
                                       || target_shrink_other(e)))
                break;
            if (!e->render_target)
                return;
        }
        if (SUCCEEDED(hr)) {
            e->depth_stencil = s_depths[i].surface;
            s_depths[i].used_frame = s_frame_no;
        } else if (!s_depth_warned) {
            s_depth_warned = 1;
            fprintf(stderr, "  [NV2A-D3D9] depth surface %ux%u failed (0x%08X): drawing without depth\n",
                    e->tw, e->th, (unsigned int)hr);
        }
        e->zeta_format = s->zeta_format;
        e->zeta_va = s->zeta_va;
    }
    e->depth = s->zeta_va != 0 ? e->depth_stencil : NULL;
}

/* A slot for a new target: a free one, else the one longest without a draw. */
static D3D9TargetEntry *target_slot(void)
{
    D3D9TargetEntry *e = &s_targets[0];
    uint32_t i;
    for (i = 0; i < s_num_targets; i++) {
        if (!s_targets[i].render_target)
            return &s_targets[i];
        if (s_targets[i].last_used < e->last_used)
            e = &s_targets[i];
    }
    if (s_num_targets < MAX_TARGETS)
        return &s_targets[s_num_targets++];
    target_release(e);
    return e;
}

static D3D9TargetEntry *nv2a_d3d9_get_or_create_target(const Nv2aGpuSurface *s)
{
    static uint32_t refused_va = NO_TARGET, refused_frame;
    uint32_t i, w = s->width ? s->width : 64, h = s->height ? s->height : 64;
    uint32_t aax = s->aa_sx ? s->aa_sx : 1, aay = s->aa_sy ? s->aa_sy : 1;
    D3D9TargetEntry *e = NULL;
    HRESULT hr;

    if (s_need_reset) {
        return NULL;
    }
    if (!s_initialized) {
        if (nv2a_d3d9_init(NULL) != 0) {
            return NULL;
        }
    }
    if (s_want_room) {                  /* for the textures and draws refused since */
        static uint32_t last = ~0u;
        if (last != s_frame_no && !d3d9_make_room(TARGET_IDLE_FRAMES, 0))
            target_shrink_other(NULL);
        last = s_frame_no;
        s_want_room = 0;
    }

    for (i = 0; i < s_num_targets; i++) {
        if (s_targets[i].color_va == s->color_va) {
            e = &s_targets[i];
            /* Used with less anti-aliasing than it was made for, it needs more
             * of the internal resolution: made again once, for the least seen. */
            if (aax > e->aax) aax = e->aax;
            if (aay > e->aay) aay = e->aay;
            if (e->width < s->width || e->height < s->height ||
                (!e->guest_size && (nv2a_res_len(&s_res, e->width, s_res.x, aax) > e->tw ||
                                    nv2a_res_len(&s_res, e->height, s_res.y, aay) > e->th))) {
                /* Recreated larger: old pixels are lost (acceptable in part 1). */
                if (w < e->width) w = e->width;
                if (h < e->height) h = e->height;
                target_release(e);
                e = NULL;
            }
            break;
        }
    }

    if (!e) {
        if (refused_va == s->color_va && refused_frame == s_frame_no)
            return NULL;                /* not again for each draw of a frame */
        e = target_slot();
        memset(e, 0, sizeof *e);
        e->color_va = NO_TARGET;
        e->zeta_format = NO_DEPTH_YET;
        for (;;) {
            hr = target_create_color(s_device, e, w, h, aax, aay);
            if (!d3d9_short("a target", e->tw, e->th, hr))
                break;
            if (d3d9_is_full(hr) && d3d9_make_room(TARGET_IDLE_FRAMES, 0))
                continue;
            if (d3d9_is_full(hr) && e->tw == w && e->th == h && target_shrink_other(e))
                continue;
            if (hr == D3DERR_DEVICELOST || (e->tw == w && e->th == h)) {
                refused_va = s->color_va;
                refused_frame = s_frame_no;
                return NULL;
            }
            e->guest_size = 1;
            fprintf(stderr, "  [NV2A-D3D9] frame %u: no room, 0x%08X is drawn at %ux%u\n", s_frame_no,
                    s->color_va, w, h);
        }
        s_surfaces_made++;
        e->color_va = s->color_va;
        e->width = w;
        e->height = h;
    }
    e->seen_frame = s_frame_no;         /* before room is made for its depth */
    target_depth(e, s);
    s_want_room = 0;                    /* made already */
    e->last_used = ++s_access_counter;
    e->drawn_frame = s_frame_no;
    return e;
}

/* A 2D DXT image goes to the card as stored: no decoding on the CPU, and a
 * quarter or an eighth of the memory. Returns 0 when `tex` is not one the
 * device takes; it is decoded then. */
static int texcache_fill_dxt(D3D9TexCacheEntry *e, const Nv2aGpuTexture *tex)
{
    const int f = tex->color == 0x0C ? 0 : tex->color == 0x0E ? 1 : tex->color == 0x0F ? 2 : -1;
    static const D3DFORMAT fmt[3] = { D3DFMT_DXT1, D3DFMT_DXT3, D3DFMT_DXT5 };
    const uint32_t rows = tex->height / 4, row_bytes = tex->width / 4 * (f ? 16u : 8u);
    const uint8_t *from = (const uint8_t *)XBOX_HOST_ADDR(tex->offset);
    IDirect3DTexture9 *t2;
    D3DLOCKED_RECT lr;
    uint32_t row;

    if (f < 0 || !(s_dxt_formats & (1 << f)) || s_tex_decoder || !tex->normalized || tex->cube
        || tex->depth > 1 || (tex->width & 3) || (tex->height & 3)
        || tex->bytes < (size_t)rows * row_bytes)
        return 0;
    if (e->texture && e->kind != 3) {
        IDirect3DBaseTexture9_Release(e->texture);
        e->texture = NULL;
    }
    if (!e->texture) {
        if (d3d9_short("a DXT texture", tex->width, tex->height,
                       IDirect3DDevice9_CreateTexture(s_device, tex->width, tex->height, 1, 0, fmt[f],
                                                      D3DPOOL_MANAGED, &t2, NULL)))
            return 0;
        e->texture = (IDirect3DBaseTexture9 *)t2;
        e->kind = 3;
    }
    t2 = (IDirect3DTexture9 *)e->texture;
    if (FAILED(IDirect3DTexture9_LockRect(t2, 0, &lr, NULL, 0)))
        return 0;
    for (row = 0; row < rows; row++)
        memcpy((uint8_t *)lr.pBits + (size_t)row * (size_t)lr.Pitch,
               from + (size_t)row * row_bytes, row_bytes);
    if (FAILED(IDirect3DTexture9_UnlockRect(t2, 0)))
        return 0;
    s_tex_reads[TEX_STORED]++;
    s_texcache_bytes_stored += (uint64_t)rows * row_bytes;
    return 1;
}

/* Decode `tex` and upload it into entry `e`, creating its texture on first
 * use. Returns 0 when the format cannot be decoded or D3D9 refuses. */
static int texcache_fill(D3D9TexCacheEntry *e, const Nv2aGpuTexture *tex)
{
    static uint32_t *scratch;
    static size_t scratch_texels;
    size_t texels = (size_t)tex->width * tex->height;
    /* The decoder gives every slice of a volume, also where only the first is
     * used. */
    const uint64_t all = (uint64_t)texels * (tex->depth > 1 ? tex->depth : 1);
    D3DLOCKED_RECT lr;
    HRESULT hr;
    uint32_t row;
    int ok;

    if (texcache_fill_dxt(e, tex))
        return 1;
    if (all > SIZE_MAX / 4)
        return 0;
    if (all > scratch_texels) {
        uint32_t *ns = (uint32_t *)realloc(scratch, (size_t)all * 4);
        if (!ns)
            return 0;
        scratch = ns;
        scratch_texels = (size_t)all;
    }
    s_tex_reads[TEX_DECODED]++;
    if (tex->cube) {
        static int told;
        if (told++ < 6)
            fprintf(stderr, "  [NV2A-D3D9] cube texture at %08X: %ux%u depth %u levels %u fmt %02X\n",
                    tex->offset, tex->width, tex->height, tex->depth, tex->levels, tex->color);
    }
    if (tex->cube && tex->width == tex->height) {
        /* A cube map: six square faces (+X -X +Y -Y +Z -Z), each decoded by
         * the executor's sampler and uploaded into its face. The test's
         * decoder hook gives 2D images only: its image goes to every face.
         * Without cube support in the device, face 0 as a 2D texture. */
        if (s_cube_maps) {
            IDirect3DCubeTexture9 *cube = NULL;
            uint32_t f;
            if (e->texture && e->kind != 1) {
                IDirect3DBaseTexture9_Release(e->texture);
                e->texture = NULL;
            }
            if (e->texture) {
                cube = (IDirect3DCubeTexture9 *)e->texture;
            } else if (d3d9_short("a cube map", tex->width, tex->height,
                                  IDirect3DDevice9_CreateCubeTexture(s_device, tex->width, 1, 0,
                                                                     D3DFMT_A8R8G8B8, D3DPOOL_MANAGED,
                                                                     &cube, NULL))) {
                return 0;
            }
            for (f = 0; f < 6; f++) {
                ok = s_tex_decoder ? s_tex_decoder(tex, scratch)
                                   : nv2a_gpu_decode_texture_face(tex, f, scratch);
                if (!ok || FAILED(IDirect3DCubeTexture9_LockRect(cube, (D3DCUBEMAP_FACES)f, 0, &lr,
                                                                 NULL, 0))) {
                    if (!e->texture)
                        IDirect3DCubeTexture9_Release(cube);
                    return 0;
                }
                for (row = 0; row < tex->height; row++)
                    memcpy((uint8_t *)lr.pBits + (size_t)row * (size_t)lr.Pitch,
                           scratch + (size_t)row * tex->width, (size_t)tex->width * 4);
                if (FAILED(IDirect3DCubeTexture9_UnlockRect(cube, (D3DCUBEMAP_FACES)f, 0))) {
                    if (!e->texture)
                        IDirect3DCubeTexture9_Release(cube);
                    return 0;
                }
            }
            s_texcache_decodes += 5;
            s_texcache_bytes_decoded += texels * 4 * 5;
            e->texture = (IDirect3DBaseTexture9 *)cube;
            e->kind = 1;
            return 1;
        }
    }
    if (tex->depth > 1 && !tex->cube) {
            /* Volume texture: slices of level 0 decoded and uploaded into a
             * IDirect3DVolumeTexture9. Skip when the decoder hook is set because
             * it produces only 2D images. Without the VOLUMEMAP cap, fall through
             * to the 2D-of-first-slice path below. */
            if (s_volume_maps && !s_volumes_off && !s_tex_decoder) {
                {
                    IDirect3DVolumeTexture9 *vol = NULL;
                    if (e->texture && e->kind != 2) {
                        IDirect3DBaseTexture9_Release(e->texture);
                        e->texture = NULL;
                    }
                    if (e->texture) {
                        vol = (IDirect3DVolumeTexture9 *)e->texture;
                    } else if (d3d9_short("a volume texture", tex->width, tex->height,
                                          IDirect3DDevice9_CreateVolumeTexture(s_device,
                                                                               tex->width, tex->height,
                                                                               tex->depth, 1, 0,
                                                                               D3DFMT_A8R8G8B8,
                                                                               D3DPOOL_MANAGED, &vol,
                                                                               NULL))) {
                        return 0;
                    }
                    {
                        D3DLOCKED_BOX box;
                        uint32_t s;
                        int direct;
                        hr = IDirect3DVolumeTexture9_LockBox(vol, 0, &box, NULL, 0);
                        if (FAILED(hr)) {
                            if (!e->texture)
                                IDirect3DVolumeTexture9_Release(vol);
                            return 0;
                        }
                        /* Straight into the texture where rows and slices follow
                         * each other, as for a 2D image below. */
                        direct = box.RowPitch == (INT)(tex->width * 4)
                                 && box.SlicePitch == (INT)(texels * 4);
                        ok = nv2a_gpu_decode_texture_level(tex, 0, direct ? (uint32_t *)box.pBits : scratch);
                        for (s = 0; ok && !direct && s < tex->depth; s++) {
                            for (row = 0; row < tex->height; row++)
                                memcpy((uint8_t *)box.pBits + (size_t)s * (size_t)box.SlicePitch
                                       + (size_t)row * (size_t)box.RowPitch,
                                       scratch + ((size_t)s * tex->height + row) * tex->width,
                                       (size_t)tex->width * 4);
                        }
                        if (FAILED(IDirect3DVolumeTexture9_UnlockBox(vol, 0)) || !ok) {
                            if (!e->texture)
                                IDirect3DVolumeTexture9_Release(vol);
                            return 0;
                        }
                    }
                    s_texcache_decodes += tex->depth;
                    s_texcache_bytes_decoded += all * 4;
                    e->texture = (IDirect3DBaseTexture9 *)vol;
                    e->kind = 2;
                    return 1;
                }
            }
        }
    {
        IDirect3DTexture9 *t2 = NULL;
        if (e->texture && e->kind != 0) {
            IDirect3DBaseTexture9_Release(e->texture);
            e->texture = NULL;
        }
        e->kind = 0;
        if (!e->texture) {
            hr = IDirect3DDevice9_CreateTexture(s_device, tex->width, tex->height, 1, 0,
                                                D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &t2, NULL);
            if (d3d9_short("a texture", tex->width, tex->height, hr))
                return 0;
            e->texture = (IDirect3DBaseTexture9 *)t2;
        } else {
            t2 = (IDirect3DTexture9 *)e->texture;
        }
        hr = IDirect3DTexture9_LockRect(t2, 0, &lr, NULL, 0);
        if (FAILED(hr))
            return 0;
        /* Straight into the texture where its rows follow each other: through
         * `scratch` a 512x512 image passes the CPU's caches twice more. */
        if (lr.Pitch == (INT)(tex->width * 4) && tex->depth <= 1) {
            ok = s_tex_decoder ? s_tex_decoder(tex, (uint32_t *)lr.pBits)
                               : nv2a_gpu_decode_texture(tex, (uint32_t *)lr.pBits);
        } else {
            ok = s_tex_decoder ? s_tex_decoder(tex, scratch) : nv2a_gpu_decode_texture(tex, scratch);
            for (row = 0; ok && row < tex->height; row++)
                memcpy((uint8_t *)lr.pBits + (size_t)row * (size_t)lr.Pitch,
                       scratch + (size_t)row * tex->width, (size_t)tex->width * 4);
        }
        if (FAILED(IDirect3DTexture9_UnlockRect(t2, 0)) || !ok)
            return 0;
        s_texcache_decodes++;
        s_texcache_bytes_decoded += texels * 4;
    }
    return 1;
}

/* The D3D9 texture for stage `tex`, or NULL (draw untextured). One entry per
 * key; the guest may rewrite a texture in place, so an entry is read again as
 * RECOMP_NV2A_D3D9_TEXCACHE says (s_tex_mode). The key holds all that decides
 * which bytes are read and how, since nothing refreshes an entry two textures
 * share. The least recently used entry makes room when all are taken. */
static IDirect3DBaseTexture9 *nv2a_d3d9_texcache_get(const Nv2aGpuTexture *tex)
{
    D3D9TexCacheEntry *e = NULL;
    uint64_t oldest = ~0ull;
    uint32_t i, h, victim = 0, key[TEXCACHE_KEY];
    int first, back = 0;
    const uint8_t *from = (const uint8_t *)XBOX_HOST_ADDR(tex->offset), *palette = NULL;

    if (tex->width == 0 || tex->height == 0 || tex->width > 4096 || tex->height > 4096) {
        s_texcache_decode_failures++;
        return NULL;
    }
    if (tex->color == 0x0B && tex->palette)     /* another format's is a leftover */
        palette = (const uint8_t *)XBOX_HOST_ADDR(tex->palette);
    key[0] = tex->offset;
    key[1] = tex->width | (tex->height << 16);
    key[2] = tex->color;
    key[3] = tex->format_raw;
    key[4] = tex->normalized ? 0 : tex->pitch;  /* likewise a swizzled image's pitch */
    key[5] = palette ? tex->palette : 0;
    key[6] = tex->depth | (tex->cube ? 0x80000000u : 0) | tex->levels << 16;
    /* Open addressing on the key: a handful of slots to look at per lookup
     * (a scan of every entry cost more than the draws once the cache had to
     * hold the textures of four stages). The least recently used of the
     * probed slots makes room. */
    h = texcache_hash(key);
    {
        int free_slot = -1;
        for (i = 0; i < TEXCACHE_PROBE; i++) {
            uint32_t k = (h + i) & (TEXCACHE_SIZE - 1);
            D3D9TexCacheEntry *c = &s_texcache[k];
            if (!c->used) {
                if (free_slot < 0)
                    free_slot = (int)k;
                continue;
            }
            if (!memcmp(c->key, key, sizeof key)) {
                e = c;
                break;
            }
            if (c->last_use < oldest) {
                oldest = c->last_use;
                victim = k;
            }
        }
        if (!e && free_slot >= 0)
            victim = (uint32_t)free_slot;
    }
    first = !e || e->seen_frame != s_frame_no;
    if (!e) {
        e = &s_texcache[victim];
        if (e->used) {
            s_texcache_evictions++;
            texcache_drop(e);
        }
        s_texcache_entries++;
        e->used = 1;
        memcpy(e->key, key, sizeof key);
        back = s_tex_gone[h & 1023].hash == h && s_frame_no - s_tex_gone[h & 1023].frame < TEX_SOON_FRAMES;
    }
    e->last_use = ++s_tex_access_counter;
    if (first && s_frame_no - e->seen_frame > 30 && e->texture) {
        s_work[WORK_BACK].n++;          /* the driver may have to send it again */
        s_work[WORK_BACK].bytes += tex_bytes(e);
    }
    e->seen_frame = s_frame_no;
    /* tex->bytes: every level, face and slice the decoders read */
    if (tex_source_stale(&e->src, from, tex->bytes, palette)) {
        const uint64_t t0 = work_now();
        tex_source_watch(&e->src, from, tex->bytes, palette);
        tex_source_read(&e->src, texcache_fill(e, tex));
        work_done(WORK_TEX, t0, tex->bytes);
        s_work_fresh = 1;
        if (e->src.failed)
            s_texcache_decode_failures++;
    }
    if (first)
        s_tex_frame_bytes += tex_bytes(e);
    if (back) {
        s_tex_soon++;
        s_tex_soon_bytes += tex_bytes(e);
    }
    return e->src.failed ? NULL : e->texture;
}

/* ---- cube maps the title draws ------------------------------------------
 * A title draws the faces of a cube map (a car's reflections: six small views
 * around it) into surfaces at the faces' addresses. The GPU holds those
 * pixels and guest memory never sees them, so the faces drawn since the last
 * time are copied into a cube map of the guest's size; a face nobody draws
 * comes from memory, read again when the title wrote it. */
#define MAX_CUBES 8
#define CUBE_FACE_FRAMES 120            /* a target not drawn for longer is left
                                         * over from another scene */
typedef struct {
    uint32_t va, size, format, pitch;   /* what the faces from memory are read by */
    IDirect3DCubeTexture9 *tex;         /* a render target: StretchRect's destination */
    uint64_t face_drawn[6];             /* the target's last_used then; 0: from memory */
    D3D9TexSource src[6];               /* a face from memory; empty: from a target */
    uint64_t last_use;
} D3D9Cube;
static D3D9Cube s_cubes[MAX_CUBES];
static IDirect3DSurface9 *s_cube_up;    /* a face on its way from memory */
static uint32_t s_cube_up_size;

static void d3d9_cubes_release(void)
{
    uint32_t i;
    d3d9_forget_setup();
    for (i = 0; i < MAX_CUBES; i++)
        if (s_cubes[i].tex)
            IDirect3DCubeTexture9_Release(s_cubes[i].tex);
    memset(s_cubes, 0, sizeof s_cubes);
    if (s_cube_up)
        IDirect3DSurface9_Release(s_cube_up);
    s_cube_up = NULL;
    s_cube_up_size = 0;
}

/* Face `f` of `tx` from guest memory into `to`. */
static int d3d9_cube_face_upload(const Nv2aGpuTexture *tx, uint32_t f, IDirect3DSurface9 *to)
{
    static uint32_t *px;
    static uint32_t px_size;
    D3DLOCKED_RECT lr;
    uint32_t row, n = tx->width;

    if (n > px_size) {
        uint32_t *p = (uint32_t *)realloc(px, (size_t)n * n * 4);
        if (!p)
            return 0;
        px = p;
        px_size = n;
    }
    if (n != s_cube_up_size) {
        if (s_cube_up)
            IDirect3DSurface9_Release(s_cube_up);
        s_cube_up = NULL;
        s_cube_up_size = 0;
        if (FAILED(IDirect3DDevice9_CreateOffscreenPlainSurface(s_device, n, n, D3DFMT_A8R8G8B8,
                                                                D3DPOOL_SYSTEMMEM, &s_cube_up, NULL))) {
            s_cube_up = NULL;
            return 0;
        }
        s_cube_up_size = n;
    }
    s_tex_reads[TEX_DECODED]++;
    if (!(s_tex_decoder ? s_tex_decoder(tx, px) : nv2a_gpu_decode_texture_face(tx, f, px))
        || FAILED(IDirect3DSurface9_LockRect(s_cube_up, &lr, NULL, 0)))
        return 0;
    for (row = 0; row < n; row++)
        memcpy((uint8_t *)lr.pBits + (size_t)row * (size_t)lr.Pitch, px + (size_t)row * n, (size_t)n * 4);
    if (FAILED(IDirect3DSurface9_UnlockRect(s_cube_up)))
        return 0;
    s_texcache_decodes++;
    s_texcache_bytes_decoded += (uint64_t)n * n * 4;
    return SUCCEEDED(IDirect3DDevice9_UpdateSurface(s_device, s_cube_up, NULL, to, NULL));
}

/* The cube map `tx` with the faces the title drew, or NULL when it drew none
 * (or D3D9 refuses, or a face from memory could not be read, whose texels are
 * then anything): then its bytes are in guest memory. `cur`: the target
 * being drawn, whose face keeps what it had. */
static IDirect3DBaseTexture9 *d3d9_cube_from_targets(const Nv2aGpuTexture *tx,
                                                     const D3D9TargetEntry *cur)
{
    const D3D9TargetEntry *face[6];
    D3D9Cube *c = NULL;
    uint32_t f, k, stride, any = 0;
    const uint32_t pitch = tx->normalized ? 0 : tx->pitch;

    if (!tx->cube || !tx->width || tx->width != tx->height
        || !nv2a_gpu_texture_may_be_target(tx->color))
        return NULL;
    stride = nv2a_gpu_texture_face_stride(tx);
    for (f = 0; f < 6; f++) {
        face[f] = NULL;
        for (k = 0; k < s_num_targets && !face[f]; k++)
            if (s_targets[k].color_va == tx->offset + f * stride && s_targets[k].render_target
                && s_targets[k].width == tx->width && s_targets[k].height == tx->height
                && s_frame_no - s_targets[k].drawn_frame <= CUBE_FACE_FRAMES) {
                s_targets[k].seen_frame = s_frame_no;
                face[f] = &s_targets[k];
                any = 1;
            }
    }
    if (!any)
        return NULL;
    for (k = 0; k < MAX_CUBES; k++) {
        if (s_cubes[k].tex && s_cubes[k].va == tx->offset && s_cubes[k].size == tx->width
            && s_cubes[k].format == tx->format_raw && s_cubes[k].pitch == pitch) {
            c = &s_cubes[k];
            break;
        }
        if (!c || s_cubes[k].last_use < c->last_use)
            c = &s_cubes[k];
    }
    if (k == MAX_CUBES) {
        if (c->tex)
            IDirect3DCubeTexture9_Release(c->tex);
        memset(c, 0, sizeof *c);
        if (d3d9_short("a drawn cube map", tx->width, tx->width,
                       IDirect3DDevice9_CreateCubeTexture(s_device, tx->width, 1, D3DUSAGE_RENDERTARGET,
                                                          D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &c->tex,
                                                          NULL))) {
            c->tex = NULL;
            return NULL;
        }
        c->va = tx->offset;
        c->size = tx->width;
        c->format = tx->format_raw;
        c->pitch = pitch;
    }
    c->last_use = ++s_tex_access_counter;
    for (f = 0; f < 6; f++) {
        const D3D9TargetEntry *t = face[f];
        /* a decoder of the caller's own is given the whole cube */
        const uint8_t *from = (const uint8_t *)XBOX_HOST_ADDR(tx->offset + (s_tex_decoder ? 0 : f * stride));
        const uint32_t bytes = stride * (s_tex_decoder ? 6 : 1);
        IDirect3DSurface9 *to;
        int ok;
        if (t ? t == cur || t->last_used == c->face_drawn[f]
              : !tex_source_stale(&c->src[f], from, bytes, NULL)) {
            if (!t && c->src[f].failed)         /* earlier in this frame */
                return NULL;
            continue;
        }
        if (FAILED(IDirect3DCubeTexture9_GetCubeMapSurface(c->tex, (D3DCUBEMAP_FACES)f, 0, &to)))
            return NULL;
        if (t)
            ok = SUCCEEDED(IDirect3DDevice9_StretchRect(s_device, t->render_target, NULL, to, NULL,
                                                        t->tw == t->width && t->th == t->height
                                                            ? D3DTEXF_NONE : D3DTEXF_LINEAR));
        else {
            tex_source_watch(&c->src[f], from, bytes, NULL);
            ok = d3d9_cube_face_upload(tx, f, to);
            tex_source_read(&c->src[f], ok);
        }
        IDirect3DSurface9_Release(to);
        c->face_drawn[f] = t && ok ? t->last_used : 0;
        if (t)
            c->src[f].filled = 0;
        if (!ok)
            return NULL;
        s_cube_faces_copied += t != NULL;
    }
    return (IDirect3DBaseTexture9 *)c->tex;
}

/* A clear of some of the colour channels: Direct3D 9's own Clear() writes all
 * of them, whatever D3DRS_COLORWRITEENABLE says. flags: 0x10 red, 0x20 green,
 * 0x40 blue, 0x80 alpha. The target is set, rc is in its pixels. */
static void d3d9_clear_channels(const D3DRECT *rc, uint32_t flags, uint32_t argb)
{
    struct { float x, y, z, rhw; uint32_t c; } q[4];
    int i;

    for (i = 0; i < 4; i++) {
        q[i].x = (float)(i & 1 ? rc->x2 : rc->x1) - 0.5f;
        q[i].y = (float)(i & 2 ? rc->y2 : rc->y1) - 0.5f;
        q[i].z = 0.5f;
        q[i].rhw = 1.0f;
        q[i].c = argb;
    }
    d3d9_forget_setup();
    d3d9_set_ps(NULL);
    d3d9_set_vs(NULL);
    d3d9_set_fvf(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    d3d9_set_texture(0, NULL);
    d3d9_set_stage(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    d3d9_set_stage(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    d3d9_set_stage(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    d3d9_set_stage(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    d3d9_set_stage(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    d3d9_set_stage(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    nv2a_d3d9_set_render_state(D3DRS_ZENABLE, FALSE);
    nv2a_d3d9_set_render_state(D3DRS_STENCILENABLE, FALSE);
    nv2a_d3d9_set_render_state(D3DRS_ALPHATESTENABLE, FALSE);
    nv2a_d3d9_set_render_state(D3DRS_ALPHABLENDENABLE, FALSE);
    nv2a_d3d9_set_render_state(D3DRS_FOGENABLE, FALSE);
    nv2a_d3d9_set_render_state(D3DRS_SPECULARENABLE, FALSE);
    nv2a_d3d9_set_render_state(D3DRS_CULLMODE, D3DCULL_NONE);
    nv2a_d3d9_set_render_state(D3DRS_COLORWRITEENABLE,
                               (flags & 0x10 ? D3DCOLORWRITEENABLE_RED : 0)
                               | (flags & 0x20 ? D3DCOLORWRITEENABLE_GREEN : 0)
                               | (flags & 0x40 ? D3DCOLORWRITEENABLE_BLUE : 0)
                               | (flags & 0x80 ? D3DCOLORWRITEENABLE_ALPHA : 0));
    d3d9_scene_begin();
    IDirect3DDevice9_DrawPrimitiveUP(s_device, D3DPT_TRIANGLESTRIP, 2, q, sizeof q[0]);
    s_bound.vb_ok = 0;                          /* it unbinds stream 0 */
}

static void nv2a_d3d9_clear_internal(const Nv2aGpuSurface *s, const Nv2aRenderState *rs,
                                    const Nv2aGpuClear *c)
{
    if (s_need_reset) {
        return;
    }
    (void)rs;
    if (!s) return;
    D3D9TargetEntry *t = nv2a_d3d9_get_or_create_target(s);
    if (!t || !t->render_target) return;

    s_setup.regs_gen = 0;                   /* target and scissor only */
    d3d9_set_target(t->render_target, t->depth);
    d3d9_set_scissor(NULL);

    DWORD flags = 0;
    /* D3DCLEAR_STENCIL is invalid on a depth format without stencil (D16) */
    const uint32_t channels = c->flags & 0xF0;
    if (channels == 0xF0) {
        flags |= D3DCLEAR_TARGET;
    }
    if ((c->flags & 0x1) != 0 && t->depth != NULL) {
        flags |= D3DCLEAR_ZBUFFER;
    }
    if ((c->flags & 0x2) != 0 && t->depth != NULL && t->zeta_format == 2) {
        flags |= D3DCLEAR_STENCIL;
    }

    if (flags != 0 || channels != 0) {
        D3DRECT rect;
        rect.x1 = (LONG)c->x0;
        rect.y1 = (LONG)c->y0;
        rect.x2 = (LONG)c->x1;
        rect.y2 = (LONG)c->y1;
        
        if (rect.x1 < 0) rect.x1 = 0;
        if (rect.y1 < 0) rect.y1 = 0;
        if (rect.x2 > (LONG)t->width) rect.x2 = (LONG)t->width;
        if (rect.y2 > (LONG)t->height) rect.y2 = (LONG)t->height;

        if (rect.x2 <= rect.x1 || rect.y2 <= rect.y1) {
            /* Still count the clear */
        } else {
            rect.x1 = (LONG)nv2a_res_at((uint32_t)rect.x1, t->tw, t->width);
            rect.y1 = (LONG)nv2a_res_at((uint32_t)rect.y1, t->th, t->height);
            rect.x2 = (LONG)nv2a_res_at((uint32_t)rect.x2, t->tw, t->width);
            rect.y2 = (LONG)nv2a_res_at((uint32_t)rect.y2, t->th, t->height);
            uint32_t argb = c->argb;
            DWORD d3d_color = argb;

            float depth = 1.0f;
            DWORD stencil = 0;
            if ((c->flags & 0x1) != 0) {
                if (t->zeta_format == 1) {
                    depth = (float)(c->zstencil & 0xFFFF) / 65535.0f;
                } else {
                    depth = (float)((c->zstencil >> 8) & 0xFFFFFF) / 16777215.0f;
                }
            }
            if ((c->flags & 0x2) != 0) {
                stencil = c->zstencil & 0xFF;
            }

            if (flags != 0)
                PROBE(PC_CLEAR, IDirect3DDevice9_Clear(s_device, 1, &rect, flags, d3d_color, depth, stencil));
            if (channels != 0 && channels != 0xF0)
                PROBE(PC_CLEAR, d3d9_clear_channels(&rect, channels, argb));
        }
    }

    s_clear_count++;
    if ((c->flags & 0xF0) != 0) {
        uint32_t masked = c->flags & 0xF0;
        if (masked != 0xF0) {
            s_partial_colour_masks++;
        }
    }
}

static void nv2a_d3d9_set_render_state(D3DRENDERSTATETYPE type, DWORD value)
{
    if ((unsigned)type < MAX_RENDER_STATES && s_cached_valid[type]) {
        if (s_cached_state[type] == value) {
            s_state_skipped++;
            return;
        }
    }
    IDirect3DDevice9_SetRenderState(s_device, type, value);
    if ((unsigned)type < MAX_RENDER_STATES) {
        s_cached_state[type] = value;
        s_cached_valid[type] = 1;
    }
    s_state_sent++;
}

/* Map an NV2A OpenGL-style compare function to a D3D9 compare.
 * Returns D3DCMP_LESSEQUAL for unknown values; counts them in s_unknown_enums. */
static DWORD nv2a_cmp_to_d3d9(uint32_t f)
{
    if (f >= 0x200 && f <= 0x207)
        return (DWORD)(D3DCMP_NEVER + (f - 0x200));
    s_unknown_enums++;
    return D3DCMP_LESSEQUAL;
}

/* Map an NV2A blend factor to a D3D9 blend.  For the two CONSTANT_ALPHA
 * values (0x8003 / 0x8004) we approximate with BLENDFACTOR / INVBLENDFACTOR
 * and count them in s_approx_blend_factors.  Unknowns get a safe default and
 * are counted in s_unknown_enums. */
static DWORD nv2a_blend_to_d3d9(uint32_t f)
{
    switch (f) {
    case 0x0000: return D3DBLEND_ZERO;
    case 0x0001: return D3DBLEND_ONE;
    case 0x0300: return D3DBLEND_SRCCOLOR;
    case 0x0301: return D3DBLEND_INVSRCCOLOR;
    case 0x0302: return D3DBLEND_SRCALPHA;
    case 0x0303: return D3DBLEND_INVSRCALPHA;
    case 0x0304: return D3DBLEND_DESTALPHA;
    case 0x0305: return D3DBLEND_INVDESTALPHA;
    case 0x0306: return D3DBLEND_DESTCOLOR;
    case 0x0307: return D3DBLEND_INVDESTCOLOR;
    case 0x0308: return D3DBLEND_SRCALPHASAT;
    case 0x8001: /* CONSTANT_COLOR -> BLENDFACTOR */
        return D3DBLEND_BLENDFACTOR;
    case 0x8002: /* ONE_MINUS_CONSTANT_COLOR -> INVBLENDFACTOR */
        return D3DBLEND_INVBLENDFACTOR;
    case 0x8003: /* CONSTANT_ALPHA approximated as BLENDFACTOR */
    case 0x8004: /* ONE_MINUS_CONSTANT_ALPHA approximated as INVBLENDFACTOR */
        s_approx_blend_factors++;
        return (f == 0x8003) ? D3DBLEND_BLENDFACTOR : D3DBLEND_INVBLENDFACTOR;
    default:
        s_unknown_enums++;
        return D3DBLEND_ONE;   /* safe default */
    }
}

/* Map an NV2A blend equation to a D3D9 blend op. Unknowns default to ADD. */
static DWORD nv2a_blendop_to_d3d9(uint32_t eq)
{
    switch (eq) {
    case 0x800A: return D3DBLENDOP_SUBTRACT;
    case 0x800B: return D3DBLENDOP_REVSUBTRACT;
    case 0x8007: return D3DBLENDOP_MIN;
    case 0x8008: return D3DBLENDOP_MAX;
    default:     return D3DBLENDOP_ADD;   /* 0x8006 and everything else */
    }
}

/* Map an NV2A stencil operation to a D3D9 stencil op. Unknowns default to KEEP. */
static DWORD nv2a_stencil_op_to_d3d9(uint32_t op)
{
    switch (op) {
    case 0x1E01: return D3DSTENCILOP_REPLACE;
    case 0x1E02: return D3DSTENCILOP_INCRSAT;
    case 0x1E03: return D3DSTENCILOP_DECRSAT;
    case 0x150A: return D3DSTENCILOP_INVERT;
    case 0x8507: return D3DSTENCILOP_INCR;
    case 0x8508: return D3DSTENCILOP_DECR;
    case 0x0000: return D3DSTENCILOP_ZERO;
    default:     return D3DSTENCILOP_KEEP;
    }
}

/* Apply an Nv2aRenderState to the D3D9 device.  rs == NULL restores the old
 * phase-A defaults (cull none, Z on when has_depth, LEQUAL, no blending).
 * zmax is the depth-buffer max in integer depth units (16777215 for D24S8,
 * 65535 for D16, 1 otherwise) used only for polygon-offset bias.
 * Returns 0 when the draw must be skipped (both-face culling enabled). */
/* A w-buffered draw stores its distance w, which spreads the precision evenly
 * over the range. The rasteriser interpolates z / w only, so the depth is
 * written as 1 - n / w: the same order, and flat surfaces stay flat. The
 * title's own z / w, from a near plane at 1/300000 of the range, had steps of
 * centimetres at 40 m, where the second layer of a road lost against the first
 * and the banners had holes; its polygon offsets, in units of w, moved a decal
 * by metres. As the OpenGL back end does it, with n at half its distance:
 * Direct3D 9 clips what is nearer (some 7 cm of a 3 km range) instead of
 * clamping it, except vertex by vertex for a draw that asks for the clamp.
 * RECOMP_NV2A_D3D9_WDEPTH=0: the title's z / w (comparison).
 * Returns n in depth units, 0 for a z-buffered draw. */
static float d3d9_wdepth_near(const Nv2aRenderState *rs, int has_depth, float zmax)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D9_WDEPTH");
        on = !(e && e[0] == '0');
    }
    if (!on || !rs || !has_depth || zmax < 2.0f || !rs->z_perspective
        || !(rs->depth_test_enable || rs->depth_write))
        return 0.0f;
    return zmax / 40000.0f;
}

/* `slope`: how much less depth changes from one pixel to the next at the
 * internal resolution than at the guest's. */
static int d3d9_apply_state_now(const Nv2aRenderState *rs, int has_depth, float zmax, float slope, float wnear)
{
    /* ---- Cull mode -------------------------------------------------------- */
    static int s_cull_on = -1;
    if (s_cull_on < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D9_CULL");
        s_cull_on = !(e && *e == '0');
    }
    if (!s_cull_on) {
        nv2a_d3d9_set_render_state(D3DRS_CULLMODE, D3DCULL_NONE);
    } else if (rs && rs->cull_enable) {
        if (rs->cull_face == 0x408) {          /* GL_FRONT_AND_BACK */
            /* Both faces culled: skip the draw entirely; caller handles this. */
            s_culled_whole++;
        } else {
            int front_is_ccw = (rs->front_face == 0x901);
            int cull_back = (rs->cull_face == 0x405);
            /* BACK + CCW-wound front means back faces wind CW in screen space
             * (y grows downward, same as D3D9 screen-space coords), so cull CW.
             * FRONT is the opposite convention. */
            DWORD mode;
            if (cull_back)
                mode = front_is_ccw ? D3DCULL_CW : D3DCULL_CCW;
            else
                mode = front_is_ccw ? D3DCULL_CCW : D3DCULL_CW;
            nv2a_d3d9_set_render_state(D3DRS_CULLMODE, mode);
        }
    } else {
        nv2a_d3d9_set_render_state(D3DRS_CULLMODE, D3DCULL_NONE);
    }

    if (!rs) {
        /* Phase-A defaults: Z on when available, LEQUAL, no blending. */
        nv2a_d3d9_set_render_state(D3DRS_ZENABLE,  has_depth ? TRUE  : FALSE);
        nv2a_d3d9_set_render_state(D3DRS_ZWRITEENABLE, FALSE);
        nv2a_d3d9_set_render_state(D3DRS_ZFUNC,    D3DCMP_LESSEQUAL);
        nv2a_d3d9_set_render_state(D3DRS_ALPHATESTENABLE, FALSE);
        nv2a_d3d9_set_render_state(D3DRS_ALPHABLENDENABLE, FALSE);
        return 1;
    }

    /* Depth test / write --------------------------------------------------- */
    nv2a_d3d9_set_render_state(D3DRS_ZENABLE,      rs->depth_test_enable && has_depth ? TRUE : FALSE);
    nv2a_d3d9_set_render_state(D3DRS_ZWRITEENABLE,  rs->depth_write           && has_depth ? TRUE : FALSE);
    nv2a_d3d9_set_render_state(D3DRS_ZFUNC,         nv2a_cmp_to_d3d9(rs->depth_func));

    /* Alpha test ----------------------------------------------------------- */
    nv2a_d3d9_set_render_state(D3DRS_ALPHATESTENABLE, rs->alpha_test_enable ? TRUE : FALSE);
    nv2a_d3d9_set_render_state(D3DRS_ALPHAFUNC,       nv2a_cmp_to_d3d9(rs->alpha_func));
    nv2a_d3d9_set_render_state(D3DRS_ALPHAREF,        rs->alpha_ref & 0xFF);

    /* Blending ------------------------------------------------------------- */
    nv2a_d3d9_set_render_state(D3DRS_ALPHABLENDENABLE, rs->blend_enable ? TRUE : FALSE);
    nv2a_d3d9_set_render_state(D3DRS_SRCBLEND,         nv2a_blend_to_d3d9(rs->blend_src));
    nv2a_d3d9_set_render_state(D3DRS_DESTBLEND,        nv2a_blend_to_d3d9(rs->blend_dst));
    nv2a_d3d9_set_render_state(D3DRS_BLENDOP,          nv2a_blendop_to_d3d9(rs->blend_eq));
    nv2a_d3d9_set_render_state(D3DRS_BLENDFACTOR,      rs->blend_color);

    /* Colour write mask ----------------------------------------------------
     * NV2A packs A/R/G/B into bits 24/16/8/0; D3D uses bits 0/1/2/3. */
    {
        DWORD mask = 0;
        if (rs->color_mask & 0x01000000u) mask |= D3DCOLORWRITEENABLE_ALPHA;
        if (rs->color_mask & 0x00010000u) mask |= D3DCOLORWRITEENABLE_RED;
        if (rs->color_mask & 0x00000100u) mask |= D3DCOLORWRITEENABLE_GREEN;
        if (rs->color_mask & 0x00000001u) mask |= D3DCOLORWRITEENABLE_BLUE;
        nv2a_d3d9_set_render_state(D3DRS_COLORWRITEENABLE, mask);
    }

    /* Stencil -------------------------------------------------------------- */
    {
        /* Stencil is valid only on D24S8 targets. */
        int has_stencil = has_depth;  /* true when target's depth format is D24S8 */
        nv2a_d3d9_set_render_state(D3DRS_STENCILENABLE,
                              rs->stencil_enable && has_stencil ? TRUE : FALSE);
        if (rs->stencil_enable && has_stencil) {
            nv2a_d3d9_set_render_state(D3DRS_STENCILFUNC,     nv2a_cmp_to_d3d9(rs->stencil_func));
            nv2a_d3d9_set_render_state(D3DRS_STENCILREF,      rs->stencil_ref & 0xFF);
            nv2a_d3d9_set_render_state(D3DRS_STENCILMASK,     rs->stencil_func_mask & 0xFFFFFFFFu);
            nv2a_d3d9_set_render_state(D3DRS_STENCILWRITEMASK,rs->stencil_write_mask & 0xFFFFFFFFu);
            nv2a_d3d9_set_render_state(D3DRS_STENCILFAIL,     nv2a_stencil_op_to_d3d9(rs->stencil_fail));
            nv2a_d3d9_set_render_state(D3DRS_STENCILZFAIL,    nv2a_stencil_op_to_d3d9(rs->stencil_zfail));
            nv2a_d3d9_set_render_state(D3DRS_STENCILPASS,     nv2a_stencil_op_to_d3d9(rs->stencil_zpass));
        }
    }

    /* Polygon offset -------------------------------------------------------
     * D3D9 stores float bias/slope as DWORD bit patterns. */
    if (rs->poly_offset_fill && (rs->poly_offset_units != 0.0f || rs->poly_offset_factor != 0.0f)) {
        /* a w-buffered draw's units are w's: in its depth already */
        float bias_f  = wnear > 0.0f ? 0.0f : rs->poly_offset_units / zmax;
        float slope_f = rs->poly_offset_factor * slope;
        DWORD bias_dw  = *(DWORD *)&bias_f;
        DWORD slope_dw = *(DWORD *)&slope_f;
        nv2a_d3d9_set_render_state(D3DRS_DEPTHBIAS,          bias_dw);
        nv2a_d3d9_set_render_state(D3DRS_SLOPESCALEDEPTHBIAS, slope_dw);
    } else {
        nv2a_d3d9_set_render_state(D3DRS_DEPTHBIAS,          0);
        nv2a_d3d9_set_render_state(D3DRS_SLOPESCALEDEPTHBIAS, 0);
    }
    /* Return 1 when the draw should be skipped (FRONT_AND_BACK cull with env
     * switch on). */
    return !(rs && rs->cull_enable && rs->cull_face == 0x408);
}

/* The same, unless it was called with the same last and nothing came between:
 * a new texture or combiner constant leaves the render state alone. */
static int d3d9_apply_state(const Nv2aRenderState *rs, int has_depth, float zmax, float slope, float wnear)
{
    if (!rs || !d3d9_reuse()) {
        s_state_in.ok = 0;
        return d3d9_apply_state_now(rs, has_depth, zmax, slope, wnear);
    }
    if (s_state_in.ok && s_state_in.has_depth == has_depth && s_state_in.zmax == zmax
        && s_state_in.slope == slope && s_state_in.wnear == wnear
        && !memcmp(&s_state_in.rs, rs, sizeof *rs)) {
        s_kept[2]++;
        return s_state_in.drawn;
    }
    s_state_in.drawn = d3d9_apply_state_now(rs, has_depth, zmax, slope, wnear);
    s_state_in.rs = *rs;
    s_state_in.has_depth = has_depth;
    s_state_in.zmax = zmax;
    s_state_in.slope = slope;
    s_state_in.wnear = wnear;
    s_state_in.ok = 1;
    return s_state_in.drawn;
}

/* Stage 0's colour and alpha operations, from the title's register combiners
 * when it programmed them (phase A has one fixed-function stage, not the
 * combiners themselves). The combiners are run once per new configuration
 * through the executor's own evaluator with texture 0 and the diffuse colour
 * each white or black: what the output follows decides the operation --
 * texture * diffuse, the texture or the diffuse alone (scaled by a constant
 * through TFACTOR when white does not come out white), or a constant. An
 * approximation for anything that is not such a product (sums, specular,
 * fog, stages 1-3), counted in the statistics. Without combiners (or
 * without a texture where one would be read): texture * diffuse, or diffuse. */
static int d3d9_ps1x_on(void);
static int d3d9_ps2x_on(void);

enum { OP_MOD = 0, OP_TEX, OP_DIFF, OP_CONST };

static void d3d9_classify_part(const float a[4], const float b[4], const float c[4],
                               int lo, int hi, int textured, int *op, int *scaled)
{
    int i, dep_t = 0, dep_v = 0, white = 1;
    for (i = lo; i < hi; i++) {
        if (fabsf(a[i] - b[i]) > 1.0f / 255.0f) dep_v = 1;   /* diffuse matters */
        if (fabsf(a[i] - c[i]) > 1.0f / 255.0f) dep_t = 1;   /* texture matters */
        if (a[i] < 254.0f / 255.0f) white = 0;
    }
    if (!textured)
        dep_t = 0;
    *op = dep_t && dep_v ? OP_MOD : dep_t ? OP_TEX : dep_v ? OP_DIFF : OP_CONST;
    *scaled = (*op == OP_TEX || *op == OP_DIFF) && !white;
}

static uint32_t s_rc_approx;   /* draws whose combiners were approximated */

/* The final combiner of nearly every fogged material blends its result with
 * the fog colour by the fog factor: A = fog.a, C = fog.rgb, D = 0, which is
 * what Direct3D 9's own fog does behind the pixel shader. The combiners come
 * back without it (D = the old B alone) and *fog says that the title has fog
 * on; with fog off the factor is 1 and the blend does nothing. With the
 * translator's constant factor of 0 all of these came out in black. Other
 * forms keep that constant: fog.a * fog + (1 - fog.a) * r0 needs it. */
static const Nv2aCombiner *d3d9_fog_split(const Nv2aGpuDraw *d, int *fog)
{
    static Nv2aCombiner rc;

    *fog = 0;
    if (!d->combiner_active || !d->combiner || (d->combiner->final0 & 0xFF00FFFFu) != 0x13000300u)
        return d->combiner;
    rc = *d->combiner;
    rc.final0 = (rc.final0 >> 16) & 0xFFu;
    *fog = d->regs && d->regs[0x02A4 / 4];
    return &rc;
}

static void d3d9_stage0_ops(const Nv2aGpuDraw *d, const Nv2aCombiner *rc, int textured)
{
    static Nv2aCombiner last;
    static int have_last, last_textured;
    static int op_rgb, op_a, sc_rgb, sc_a;
    static uint32_t tfactor;
    DWORD carg1, carg2, cop, aarg1, aarg2, aop;

    if (!d->combiner_active || !rc) {
        cop = aop = textured ? D3DTOP_MODULATE : D3DTOP_SELECTARG1;
        carg1 = aarg1 = textured ? D3DTA_TEXTURE : D3DTA_DIFFUSE;
        carg2 = aarg2 = D3DTA_DIFFUSE;
    } else {
        if (!have_last || last_textured != textured
            || memcmp(&last, rc, sizeof last) != 0) {
            static const float one[4] = { 1, 1, 1, 1 }, zero[4] = { 0, 0, 0, 0 };
            float t1[4][4], t0[4][4], fog[4] = { 0, 0, 0, 1 };
            float a[4], b[4], c[4];
            int k;
            for (k = 0; k < 4; k++) {
                memcpy(t1[k], k == 0 ? one : zero, sizeof one);
                memcpy(t0[k], zero, sizeof zero);
            }
            nv2a_rc_eval(rc, one, zero, fog, (const float (*)[4])t1, a);
            nv2a_rc_eval(rc, zero, zero, fog, (const float (*)[4])t1, b);
            nv2a_rc_eval(rc, one, zero, fog, (const float (*)[4])t0, c);
            d3d9_classify_part(a, b, c, 0, 3, textured, &op_rgb, &sc_rgb);
            d3d9_classify_part(a, b, c, 3, 4, textured, &op_a, &sc_a);
            tfactor = ((uint32_t)(a[3] * 255.0f + 0.5f) << 24)
                    | ((uint32_t)(a[0] * 255.0f + 0.5f) << 16)
                    | ((uint32_t)(a[1] * 255.0f + 0.5f) << 8)
                    |  (uint32_t)(a[2] * 255.0f + 0.5f);
            memcpy(&last, rc, sizeof last);
            have_last = 1;
            last_textured = textured;
        }
        s_rc_approx++;
#define D3D9_OPS(op, sc, o, a1, a2) do { \
            (a2) = D3DTA_DIFFUSE; \
            switch (op) { \
            case OP_MOD:  (o) = D3DTOP_MODULATE;  (a1) = D3DTA_TEXTURE; break; \
            case OP_TEX:  (a1) = D3DTA_TEXTURE; (o) = (sc) ? D3DTOP_MODULATE : D3DTOP_SELECTARG1; \
                          (a2) = D3DTA_TFACTOR; break; \
            case OP_DIFF: (a1) = D3DTA_DIFFUSE; (o) = (sc) ? D3DTOP_MODULATE : D3DTOP_SELECTARG1; \
                          (a2) = D3DTA_TFACTOR; break; \
            default:      (o) = D3DTOP_SELECTARG1; (a1) = D3DTA_TFACTOR; break; \
            } } while (0)
        D3D9_OPS(op_rgb, sc_rgb, cop, carg1, carg2);
        D3D9_OPS(op_a, sc_a, aop, aarg1, aarg2);
#undef D3D9_OPS
        nv2a_d3d9_set_render_state(D3DRS_TEXTUREFACTOR, tfactor);
    }
    d3d9_set_stage(0, D3DTSS_COLOROP, cop);
    d3d9_set_stage(0, D3DTSS_COLORARG1, carg1);
    d3d9_set_stage(0, D3DTSS_COLORARG2, carg2);
    d3d9_set_stage(0, D3DTSS_ALPHAOP, aop);
    d3d9_set_stage(0, D3DTSS_ALPHAARG1, aarg1);
    d3d9_set_stage(0, D3DTSS_ALPHAARG2, aarg2);
}

/* NV2A texture address modes (1 wrap, 2 mirror, 3 clamp, 4 border) to D3D9's;
 * anything else wraps, as a title's unset stage does. */
static DWORD d3d9_address(uint32_t mode)
{
    switch (mode) {
    case 2:  return D3DTADDRESS_MIRROR;
    case 3:  return D3DTADDRESS_CLAMP;
    case 4:  return D3DTADDRESS_BORDER;
    default: return D3DTADDRESS_WRAP;
    }
}

/* ---- the title's vertex programs on the GPU (vs_1_1) --------------------
 *
 * A program that nv2a_d3d9_vs11.c can translate runs as a vertex shader:
 * the vertices go to the GPU as they are (each attribute the program reads
 * as a float4) with the batch's index list, and the GPU clips. Otherwise the
 * CPU interpreter computes every vertex as before. RECOMP_NV2A_D3D9_VS=0
 * keeps everything on the CPU. */
typedef struct {
    uint32_t hash, start, flags;
    IDirect3DVertexShader9 *vs;
    Nv2aVs11Info info;
    int failed;
    uint64_t last_use;
} D3D9VsEntry;

static uint32_t s_vs_last_flags;
static uint32_t s_vs_last_regs;         /* d3d9_vs_get's last draw (0: none) */
static uint32_t s_vs_last_gen, s_vs_last_start;     /* its program */
static D3D9VsEntry *s_vs_last;

#define VS_CACHE 256
static D3D9VsEntry s_vs[VS_CACHE];
static uint64_t s_vs_clock;
static int s_vs_on = -1;
static uint32_t s_vs_made, s_vs_refused, s_vs_draws, s_vs_cpu_draws;

/* Test hook: 0 draws every program on the CPU, 1 on the GPU when possible. */
void nv2a_d3d9_set_vs_enabled(int on)
{
    s_vs_on = on;
    s_vs_last_regs = 0;                 /* the remembered program may differ now */
    d3d9_forget_setup();
}

static float s_draw_wnear;                  /* d3d9_wdepth_near() of the draw in hand */

/* How the draw's pixel shader and depth want its program translated. */
static uint32_t d3d9_vs_flags(const Nv2aGpuDraw *d)
{
    uint32_t f = s_draw_wnear > 0.0f ? NV2A_VS11_GL_WDEPTH : 0, i;
    if (f && d->state->depth_clip == 0)
        f |= NV2A_VS11_WCLAMP;
    if (d3d9_ps2x_on())
        return f | NV2A_VS11_PS2X;
    if (!d3d9_ps1x_on())
        return f;
    f |= NV2A_VS11_PS1X;
    if (d->combiner_active && d->combiner)
        for (i = 1; i < 4; i++) {
            uint32_t mode = (d->combiner->stage_program >> (5 * i)) & 0x1F;
            if (mode && mode != 4 && mode != 5 && d->tex[i].valid && d->tex[i].enabled
                && !d->tex[i].normalized)
                f |= NV2A_VS11_SCALE(i);
        }
    return f;
}

static D3D9VsEntry *d3d9_vs_lookup(const Nv2aGpuDraw *d)
{
    static uint32_t tok[NV2A_VS11_MAX_TOKENS];
    static uint8_t s_vs_at[VS_CACHE];           /* below 256 each: an entry's number */
    uint8_t *at;
    uint32_t h, i, victim = 0, flags;
    uint64_t oldest = ~0ull;
    D3D9VsEntry *e;

    if (s_vs_on < 0) {
        const char *v = getenv("RECOMP_NV2A_D3D9_VS");
        s_vs_on = !(v && v[0] == '0');
    }
    if (!s_vs_on)
        return NULL;
    h = nv2a_vs11_hash(d->xf.program, NV2A_GPU_PROGRAM_SLOTS, d->xf.program_start);
    if (!h)
        return NULL;
    flags = d3d9_vs_flags(d);
    /* where a program with this hash was found last: the walk over the
     * entries reads a line of memory for each */
    at = &s_vs_at[(h ^ h >> 8 ^ h >> 16 ^ flags) % VS_CACHE];
#define VS_IS(e) (((e)->vs || (e)->failed) && (e)->hash == h && (e)->start == d->xf.program_start && (e)->flags == flags)
    e = &s_vs[*at];
    if (VS_IS(e)) {
        e->last_use = ++s_vs_clock;
        return e->failed ? NULL : e;
    }
    for (i = 0; i < VS_CACHE; i++) {
        e = &s_vs[i];
        if (VS_IS(e)) {
            *at = (uint8_t)i;
            e->last_use = ++s_vs_clock;
            return e->failed ? NULL : e;
        }
        if (!e->vs && !e->failed) {
            victim = i;
            oldest = 0;
        } else if (oldest && e->last_use < oldest) {
            oldest = e->last_use;
            victim = i;
        }
    }
#undef VS_IS
    *at = (uint8_t)victim;
    e = &s_vs[victim];
    if (s_setup.vs == e)
        s_setup.vs = NULL;                      /* another program's place from now on */
    if (e->vs)
        IDirect3DVertexShader9_Release(e->vs);
    memset(e, 0, sizeof *e);
    e->hash = h;
    e->flags = flags;
    e->start = d->xf.program_start;
    e->last_use = ++s_vs_clock;
    {
        /* RECOMP_NV2A_D3D9_VS_CPU=hash,hash,...: these programs stay on the
         * CPU (diagnosis: find a mistranslated program by bisection). Read
         * once per new program, not per draw. */
        const char *cpu = getenv("RECOMP_NV2A_D3D9_VS_CPU");
        char hx[16];
        snprintf(hx, sizeof hx, "%08X", h);
        if (cpu && (strstr(cpu, hx) || strcmp(cpu, "*") == 0)) {
            e->failed = 1;
            return NULL;
        }
    }
    const uint64_t t0 = work_now();
    if (!nv2a_vs11_translate_ex(d->xf.program, NV2A_GPU_PROGRAM_SLOTS, d->xf.program_start,
                                tok, NV2A_VS11_MAX_TOKENS, &e->info,
                                flags)) {
        e->failed = 1;
        if (s_vs_refused++ < 16)
            fprintf(stderr, "  [NV2A-D3D9] vertex program %08X (slot %u, %u slots) stays on "
                    "the CPU: %s\n", h, e->start, e->info.length,
                    e->info.fail ? e->info.fail : "?");
        {
            const char *dv = getenv("RECOMP_NV2A_D3D9_VS_DUMP");
            char hx[16];
            snprintf(hx, sizeof hx, "%08X", h);
            if (dv && strstr(dv, hx)) {
                uint32_t k;
                for (k = 0; k < e->info.length; k++) {
                    const uint32_t *w = d->xf.program[e->start + k];
                    fprintf(stderr, "  [VS-DUMP] %08X slot %u: %08X %08X %08X %08X\n", h,
                            e->start + k, w[0], w[1], w[2], w[3]);
                }
            }
        }
        return NULL;
    }
    {
        HRESULT hr = IDirect3DDevice9_CreateVertexShader(s_device, (const DWORD *)tok, &e->vs);
        if (FAILED(hr)) {
            e->vs = NULL;
            e->failed = 1;
            if (s_vs_refused++ < 16)
                fprintf(stderr, "  [NV2A-D3D9] vertex program %08X: CreateVertexShader "
                        "refused it (0x%08X, %u instructions)\n", h, (unsigned)hr,
                        e->info.instructions);
            return NULL;
        }
    }
    {
        /* RECOMP_NV2A_D3D9_VS_DUMP=hash: the program's slots (4 words each)
         * and its vs_1_1 tokens, for an offline disassembly. */
        const char *dv = getenv("RECOMP_NV2A_D3D9_VS_DUMP");
        char hx[16];
        snprintf(hx, sizeof hx, "%08X", h);
        if (dv && strstr(dv, hx)) {
            uint32_t k;
            for (k = 0; k < e->info.length; k++) {
                const uint32_t *w = d->xf.program[e->start + k];
                fprintf(stderr, "  [VS-DUMP] %08X slot %u: %08X %08X %08X %08X\n", h,
                        e->start + k, w[0], w[1], w[2], w[3]);
            }
            for (k = 0; k < e->info.ntok; k++)
                fprintf(stderr, "  [VS-DUMP] %08X tok %u: %08X\n", h, k, tok[k]);
            for (k = 0; k < e->info.cmap_n; k++)
                fprintf(stderr, "  [VS-DUMP] %08X c%u <- nv2a c%u\n", h, k, e->info.cmap[k]);
            fprintf(stderr, "  [VS-DUMP] %08X conv c%u tex c%u inputs %08X\n", h,
                    e->info.c_conv, e->info.c_tex, e->info.inputs);
        }
    }
    work_done(WORK_SHADER, t0, 0);
    s_work_fresh = 1;
    if (s_vs_made++ < 64)
        fprintf(stderr, "  [NV2A-D3D9] vertex program %08X (slot %u): vs_1_1 with %u instructions\n",
                h, e->start, e->info.instructions);
    return e;
}

/* Fast path: with the registers and the program of the previous draw, reuse
 * the previously looked-up entry (including NULL); new constants, which most
 * draws have, make no other program. A generation of 0 means unknown, so
 * always fall through to the slow path. The remembered entry is the newest
 * lookup's, so a cache slot it names is never replaced behind it; emptying
 * the cache or switching shaders on/off forgets it (s_vs_last_regs 0). */
static D3D9VsEntry *d3d9_vs_get(const Nv2aGpuDraw *d)
{
    const uint32_t regs = d->xf.program_gen ? d3d9_regs_key(d) : d->state_gen;
    if (regs && regs == s_vs_last_regs && d->xf.program_gen == s_vs_last_gen
        && d->xf.program_start == s_vs_last_start
        && s_vs_last_flags == (uint32_t)(s_draw_wnear > 0.0f))        /* the target's too */
        return s_vs_last;
    s_vs_last = d3d9_vs_lookup(d);
    s_vs_last_flags = s_draw_wnear > 0.0f;
    s_vs_last_regs = regs;
    s_vs_last_gen = d->xf.program_gen;
    s_vs_last_start = d->xf.program_start;
    return s_vs_last;
}

/* How an input lies in a packed vertex: as small as the title keeps it, in the
 * types every vs_1_1 card takes. A float4 for each made the race's vertices
 * eight times the title's, too much for a 64 MB card beside the textures. */
static const struct { uint8_t type, bytes; } s_vf[8] = {
    { D3DDECLTYPE_UNUSED, 0 }, { D3DDECLTYPE_FLOAT1, 4 }, { D3DDECLTYPE_FLOAT2, 8 },
    { D3DDECLTYPE_FLOAT3, 12 }, { D3DDECLTYPE_FLOAT4, 16 }, { D3DDECLTYPE_D3DCOLOR, 4 },
    { D3DDECLTYPE_SHORT2, 4 }, { D3DDECLTYPE_SHORT4, 8 },
};
#define d3d9_colour_of nv2a_vf_colour_of

/* The whole batch of attribute `at` can be read. */
static int d3d9_attr_whole(const Nv2aGpuAttr *at, uint32_t count)
{
    return at->data && (!count || (uint64_t)(count - 1) * at->stride
                                  + nv2a_gpu_attr_bytes(at->type, at->size) <= at->span);
}

/* The VF_ of each input in `mask`, four bits each. */
static uint64_t d3d9_vertex_format(const Nv2aGpuDraw *d, uint32_t mask)
{
    uint64_t f = 0;
    uint32_t a, argb;
    for (a = 0; a < 16; a++) {
        const Nv2aGpuAttr *at = &d->attr[a];
        uint32_t v = VF_F4;
        if (!(mask & (1u << a)))
            continue;
        if (!at->data)
            v = d3d9_colour_of(at->current, &argb) ? VF_COLOUR : VF_F4;
        else if (d3d9_attr_whole(at, d->vertex_count) && at->size && at->size <= 4)
            switch (at->type) {
            case 0: v = VF_COLOUR; break;
            case 1: case 2: v = VF_F1 + at->size - 1; break;
            case 4: v = at->size == 4 ? VF_COLOUR : VF_F1 + at->size - 1; break;
            case 5: v = at->size <= 2 ? VF_S2 : VF_S4; break;
            case 6: v = VF_F3; break;
            default: break;
            }
        f |= (uint64_t)v << (4 * a);
    }
    return f;
}

static struct { uint64_t format; IDirect3DVertexDeclaration9 *decl; } s_decl[64];

/* The declaration for the inputs of `format` (d3d9_vertex_format), in order. */
static IDirect3DVertexDeclaration9 *d3d9_decl_get(uint64_t format)
{
    static uint32_t last, turn;
    D3DVERTEXELEMENT9 el[17];
    uint32_t i, n = 0, slot = 64, at = 0;
    if (s_decl[last].decl && s_decl[last].format == format)
        return s_decl[last].decl;
    for (i = 0; i < 64; i++) {
        if (s_decl[i].decl && s_decl[i].format == format)
            return s_decl[last = i].decl;
        if (!s_decl[i].decl && slot == 64)
            slot = i;
    }
    if (slot == 64) {
        slot = turn++ & 63;
        IDirect3DVertexDeclaration9_Release(s_decl[slot].decl);
        s_decl[slot].decl = NULL;
    }
    for (i = 0; i < 16; i++) {
        uint32_t usage, index, v = (uint32_t)(format >> (4 * i)) & 15;
        if (!v)
            continue;
        nv2a_vs11_usage(i, &usage, &index);
        el[n].Stream = 0;
        el[n].Offset = (WORD)at;
        el[n].Type = s_vf[v].type;
        el[n].Method = D3DDECLMETHOD_DEFAULT;
        el[n].Usage = (BYTE)usage;
        el[n].UsageIndex = (BYTE)index;
        at += s_vf[v].bytes;
        n++;
    }
    el[n].Stream = 0xFF; el[n].Offset = 0; el[n].Type = D3DDECLTYPE_UNUSED;
    el[n].Method = 0; el[n].Usage = 0; el[n].UsageIndex = 0;
    if (FAILED(IDirect3DDevice9_CreateVertexDeclaration(s_device, el, &s_decl[slot].decl))) {
        s_decl[slot].decl = NULL;
        return NULL;
    }
    s_decl[slot].format = format;
    return s_decl[last = slot].decl;
}

static void d3d9_vs_release_all(void)
{
    uint32_t i;
    s_vs_last_regs = 0;
    s_vs_last = NULL;
    d3d9_forget_setup();
    for (i = 0; i < VS_CACHE; i++) {
        if (s_vs[i].vs)
            IDirect3DVertexShader9_Release(s_vs[i].vs);
        memset(&s_vs[i], 0, sizeof s_vs[i]);
    }
    for (i = 0; i < 64; i++)
        if (s_decl[i].decl) {
            IDirect3DVertexDeclaration9_Release(s_decl[i].decl);
            s_decl[i].decl = NULL;
        }
}

/* The inputs of `format` vertex by vertex (vertex k of the batch is d->first
 * + k, as the attributes count). *stride: the bytes of one. */
static uint8_t *d3d9_pack_inputs(const Nv2aGpuDraw *d, uint64_t format, uint32_t *stride)
{
    static uint8_t *buf;
    static size_t cap;
    const uint32_t count = d->vertex_count;
    uint32_t a, k, off = 0, st = 0;
    size_t need;

    for (a = 0; a < 16; a++)
        st += s_vf[(format >> (4 * a)) & 15].bytes;
    *stride = st;
    need = (size_t)count * st;
    if (need > cap) {
        uint8_t *nb = (uint8_t *)realloc(buf, need);
        if (!nb)
            return NULL;
        buf = nb;
        cap = need;
    }
    for (a = 0; a < 16; a++) {
        const Nv2aGpuAttr *at = &d->attr[a];
        const uint32_t v = (uint32_t)(format >> (4 * a)) & 15, n = s_vf[v].bytes;
        const uint8_t *from = at->data;
        uint8_t *o = buf + off;
        uint32_t c = 0;
        if (!v)
            continue;
        off += n;
        if (!from) {
            const void *one = at->current;
            if (v == VF_COLOUR && d3d9_colour_of(at->current, &c))
                one = &c;
            for (k = 0; k < count; k++, o += st)
                memcpy(o, one, n);
        } else if (v == VF_COLOUR && at->type == 4) {       /* R,G,B,A in memory */
            for (k = 0; k < count; k++, o += st, from += at->stride) {
                o[0] = from[2]; o[1] = from[1]; o[2] = from[0]; o[3] = from[3];
            }
        } else if (v == VF_COLOUR || v == VF_S2 || v == VF_S4 || (at->type == 2 && v != VF_F4)) {
            const uint32_t have = nv2a_gpu_attr_bytes(at->type, at->size);
            for (k = 0; k < count; k++, o += st, from += at->stride) {
                memcpy(o, from, have);
                if (have < n) {                             /* one short of two, three of four */
                    const int16_t w = v == VF_S4;
                    memcpy(o + have, &w, 2);
                }
            }
        } else {
            for (k = 0; k < count; k++, o += st) {
                const size_t q = (size_t)k * at->stride;
                float f[4];
                if (q + nv2a_gpu_attr_bytes(at->type, at->size) <= at->span) {
                    nv2a_gpu_attr_decode(at->type, at->size, from + q, f);
                } else {
                    memcpy(f, at->current, 16);
                    s_bad_attr++;
                }
                memcpy(o, f, n);
            }
        }
    }
    return buf;
}

/* ---- vertex and index data on the GPU ---------------------------------
 *
 * The inputs a shader reads are packed once and kept in a managed
 * vertex buffer per guest range (the attributes' addresses, formats, strides
 * and the vertex count; on old cards a place in the mesh pool instead of a
 * buffer of its own), and packed again only when guest_dirty says the
 * title wrote one of the pages behind them: a track's meshes go up once, not
 * every frame. Ranges guest_dirty cannot watch (inline data, constants) and
 * all index lists go through two dynamic ring buffers. */
typedef struct {
    uint64_t key;
    uint32_t nverts, stride, inputs, nwatch;
    IDirect3DVertexBuffer9 *vb;
    uint32_t pooled;                    /* 0: a managed buffer of its own, else its pool chunk + 1 */
    uint32_t turn, base;                /* pooled: the chunk's turn it belongs to, its first vertex */
    uint32_t seen, packed;              /* pooled: s_frame_no when last counted as drawn, and when packed */
    const void *data[16];
    size_t bytes[16];
    uint64_t sig[16];
    uint32_t epoch;                     /* guest_dirty_epoch when last found unwritten */
    uint64_t last_use;
} D3D9VbEntry;

#define VB_CACHE 4096                   /* a power of two */
#define VB_PROBE 8
#define RING_VB_BYTES (8u << 20)
#define RING_IB_BYTES (4u << 20)
static D3D9VbEntry s_vbc[VB_CACHE];
static uint64_t s_vb_clock;
static uint32_t s_vb_hits, s_vb_uploads, s_vb_ring_draws;
static uint32_t s_vb_frame_bytes, s_vb_frame_most;     /* packed in this frame, moves apart; the most in a frame */
static uint64_t s_vb_upload_bytes, s_ring_bytes;
static IDirect3DVertexBuffer9 *s_ring_vb;
static IDirect3DIndexBuffer9 *s_ring_ib16, *s_ring_ib32;
static uint32_t s_ring_vb_pos, s_ring_ib16_pos, s_ring_ib32_pos;
/* The lists the title names (Nv2aGpuDraw.index_list), each put there once and
 * drawn from there until the buffer is full and starts again: s_list_turn. */
#define LIST_IB_BYTES (8u << 20)
static IDirect3DIndexBuffer9 *s_list_ib;
static uint32_t s_list_pos, s_list_turn = 1;
static struct { uint32_t name, turn, start; } s_list_at[4096];
static uint32_t s_list_draws, s_list_puts, s_list_turns;
static uint64_t s_list_bytes;
static uint32_t s_vs_sent;              /* vertex constants the device holds: s_vs_c[0 .. n-1] */
static float s_vs_c[96][4];

/* A card without ps_2_0: GeForce3/4 and older. */
static int d3d9_old_card(void)
{
    static int old = -1;
    D3DCAPS9 caps;
    if (old < 0 && s_device && SUCCEEDED(IDirect3DDevice9_GetDeviceCaps(s_device, &caps)))
        old = caps.PixelShaderVersion < D3DPS_VERSION(2, 0);
    return old > 0;
}

/* Where the index ring lies. An old card has no unit
 * that fetches indices: its driver reads them with the CPU, which crawls in
 * the uncached memory of the default pool.
 * RECOMP_NV2A_D3D9_IB=system or default overrides. */
static D3DPOOL d3d9_index_pool(void)
{
    const char *e = getenv("RECOMP_NV2A_D3D9_IB");
    if (e && e[0])
        return e[0] == 's' ? D3DPOOL_SYSTEMMEM : D3DPOOL_DEFAULT;
    return d3d9_old_card() ? D3DPOOL_SYSTEMMEM : D3DPOOL_DEFAULT;
}

/* The dynamic rings live in D3DPOOL_DEFAULT: released before a reset. */
static void d3d9_rings_release(void)
{
    d3d9_forget_setup();
    if (s_device) {                             /* they stay bound from draw to draw */
        d3d9_set_stream(NULL, 0, 0);
        d3d9_set_indices(NULL);
    }
    s_vs_sent = 0;
    if (s_ring_vb) { IDirect3DVertexBuffer9_Release(s_ring_vb); s_ring_vb = NULL; }
    if (s_ring_ib16) { IDirect3DIndexBuffer9_Release(s_ring_ib16); s_ring_ib16 = NULL; }
    if (s_ring_ib32) { IDirect3DIndexBuffer9_Release(s_ring_ib32); s_ring_ib32 = NULL; }
    if (s_list_ib) { IDirect3DIndexBuffer9_Release(s_list_ib); s_list_ib = NULL; }
    s_ring_vb_pos = s_ring_ib16_pos = s_ring_ib32_pos = 0;
    s_list_pos = 0;
    s_list_turn++;
}

/* The mesh pool. A course sends hundreds of new meshes in ten seconds; with a
 * managed buffer for each, the driver of a GeForce4 took 4 to 15 ms to make
 * one whenever the card had memory free. So on old cards the meshes share a
 * few large buffers made once. Where a mesh goes in them, which chunk is
 * emptied next and when it may be written again: nv2a_mesh_pool.h.
 * RECOMP_NV2A_D3D9_POOL_MB=<size>: with any card, 0: managed buffers.
 * RECOMP_NV2A_D3D9_POOL=fifo: the chunks in a circle, as up to 0.17.92. */
#define POOL_CHUNK_BYTES (2u << 20)
#define POOL_CHUNKS MESH_POOL_CHUNKS
#define POOL_CHUNKS_LEAST 4
static IDirect3DVertexBuffer9 *s_pool_vb[POOL_CHUNKS];
static Nv2aMeshPool s_pool;
static Nv2aMeshWrites s_pool_writes;
static int s_pool_state;                /* 0: not made yet, 1: in use, -1: none */

static uint32_t d3d9_pool_want(void)
{
    const char *e = getenv("RECOMP_NV2A_D3D9_POOL_MB");
    int mb = e && e[0] ? atoi(e) : d3d9_old_card() ? 32 : 0;
    uint32_t n = mb > 0 ? (uint32_t)mb / (POOL_CHUNK_BYTES >> 20) : 0;
    if (n && n < POOL_CHUNKS_LEAST) n = POOL_CHUNKS_LEAST;
    return n < POOL_CHUNKS ? n : POOL_CHUNKS;
}

static void d3d9_pool_release(void)
{
    uint32_t k;
    for (k = 0; k < s_pool.n; k++) {
        IDirect3DVertexBuffer9_Release(s_pool_vb[k]);
        s_pool_vb[k] = NULL;
    }
    nv2a_mesh_pool_start(&s_pool, 0, POOL_CHUNK_BYTES, 0);     /* every turn counts up: nothing holds */
    s_pool_state = 0;
}

static void d3d9_pool_make(void)
{
    const uint32_t want = d3d9_pool_want();
    const char *e = getenv("RECOMP_NV2A_D3D9_POOL");
    uint32_t n = 0;
    while (n < want
           && SUCCEEDED(IDirect3DDevice9_CreateVertexBuffer(s_device, POOL_CHUNK_BYTES,
                                                            D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0,
                                                            D3DPOOL_DEFAULT, &s_pool_vb[n], NULL)))
        n++;
    if (n < POOL_CHUNKS_LEAST)
        while (n) {
            n--;                                /* the macro names its argument twice */
            IDirect3DVertexBuffer9_Release(s_pool_vb[n]);
            s_pool_vb[n] = NULL;
        }
    nv2a_mesh_pool_start(&s_pool, n, POOL_CHUNK_BYTES, e && e[0] == 'f');
    s_pool_state = n ? 1 : -1;
    if (want)
        fprintf(stderr, "  [NV2A-D3D9] mesh pool: %u of %u MB%s\n", n * (POOL_CHUNK_BYTES >> 20),
                want * (POOL_CHUNK_BYTES >> 20), n && s_pool.fifo ? ", filled in a circle" : "");
}

static uint32_t d3d9_pool_bytes(void)
{
    return s_pool.n * POOL_CHUNK_BYTES;
}

/* A place in the pool for a mesh of `bytes`, at a multiple of its stride, in
 * the MESH_ stream given: locked, for the caller to fill from its start to its
 * end and to unlock (e->vb). NULL: it does not fit or there is no pool. */
static void *d3d9_pool_place(D3D9VbEntry *e, uint32_t bytes, uint32_t stride, int stream)
{
    uint32_t k, pos;
    int discard;
    void *dst;
    if (!s_pool_state)
        d3d9_pool_make();
    if (s_pool_state < 0
        || !nv2a_mesh_pool_put(&s_pool, s_frame_no, stream, bytes, stride, &k, &pos, &discard))
        return NULL;
    /* DISCARD: the card may still read the chunk, so the driver swaps it */
    if (FAILED(IDirect3DVertexBuffer9_Lock(s_pool_vb[k], pos, bytes, &dst,
                                           discard ? D3DLOCK_DISCARD : D3DLOCK_NOOVERWRITE)))
        return NULL;
    nv2a_mesh_pool_stored(&s_pool, k);
    e->vb = s_pool_vb[k];
    e->pooled = k + 1;
    e->turn = s_pool.chunk[k].turn;
    e->base = pos / stride;
    e->seen = e->packed = s_frame_no;
    return dst;
}

static void d3d9_vb_drop(D3D9VbEntry *e)
{
    if (e->vb && !e->pooled)
        IDirect3DVertexBuffer9_Release(e->vb);
    e->vb = NULL;
    e->pooled = e->turn = e->base = 0;
}

/* Does the entry hold a mesh? One whose pool chunk was given up is dropped. */
static int d3d9_vb_holds(D3D9VbEntry *e)
{
    if (e->vb && e->pooled && s_pool.chunk[e->pooled - 1].turn != e->turn)
        d3d9_vb_drop(e);
    return e->vb != NULL;
}

/* Where a mesh of `bytes` stays: the pool (in the MESH_ stream given), else a
 * managed buffer. Locked: the caller fills it and unlocks e->vb. NULL: nowhere. */
static void *d3d9_vb_place(D3D9VbEntry *e, uint32_t bytes, uint32_t stride, int same_size, int stream)
{
    void *dst;
    if (e->pooled || !same_size)
        d3d9_vb_drop(e);
    if (!e->vb) {
        dst = d3d9_pool_place(e, bytes, stride, stream);
        if (dst)
            return dst;
        if (d3d9_short("a mesh of its own", bytes, 1,
                       IDirect3DDevice9_CreateVertexBuffer(s_device, bytes, D3DUSAGE_WRITEONLY, 0,
                                                           D3DPOOL_MANAGED, &e->vb, NULL))) {
            e->vb = NULL;
            return NULL;
        }
    }
    return FAILED(IDirect3DVertexBuffer9_Lock(e->vb, 0, bytes, &dst, 0)) ? NULL : dst;
}

static void d3d9_vb_release_all(void)
{
    uint32_t i;
    for (i = 0; i < VB_CACHE; i++) {
        d3d9_vb_drop(&s_vbc[i]);
        memset(&s_vbc[i], 0, sizeof s_vbc[i]);
    }
    d3d9_rings_release();               /* unbinds the stream: before the pool goes */
    d3d9_pool_release();
}

/* `bytes` of the vertex ring at a multiple of `stride`, locked: the caller
 * fills them from the first to the last and unlocks s_ring_vb. The vertex
 * number of the first one goes to *base (DrawIndexedPrimitive's
 * BaseVertexIndex: GeForce3/4 have no stream offsets). NULL on failure. */
static void *ring_vb_lock(uint32_t bytes, uint32_t stride, uint32_t *base)
{
    void *dst;
    DWORD flags = D3DLOCK_NOOVERWRITE;
    uint32_t pos;
    if (bytes > RING_VB_BYTES)
        return NULL;
    if (!s_ring_vb
        && d3d9_short("the vertex ring", RING_VB_BYTES, 1,
                      IDirect3DDevice9_CreateVertexBuffer(s_device, RING_VB_BYTES,
                                                          D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0,
                                                          D3DPOOL_DEFAULT, &s_ring_vb, NULL))) {
        s_ring_vb = NULL;
        return NULL;
    }
    pos = (s_ring_vb_pos + stride - 1) / stride * stride;
    if (pos + bytes > RING_VB_BYTES) {
        pos = 0;
        flags = D3DLOCK_DISCARD;
    }
    if (FAILED(IDirect3DVertexBuffer9_Lock(s_ring_vb, pos, bytes, &dst, flags)))
        return NULL;
    s_ring_vb_pos = pos + bytes;
    s_ring_bytes += bytes;
    *base = pos / stride;
    return dst;
}

/* Copy an index list into the 16- or 32-bit ring; *start is its first index.
 * `first` is taken off every 16-bit index. */
static int ring_ib_put(const void *src, uint32_t count, int wide, uint32_t first, uint32_t *start)
{
    IDirect3DIndexBuffer9 **ib = wide ? &s_ring_ib32 : &s_ring_ib16;
    uint32_t *posp = wide ? &s_ring_ib32_pos : &s_ring_ib16_pos;
    uint32_t isz = wide ? 4u : 2u, bytes = count * isz, pos = *posp;
    DWORD flags = D3DLOCK_NOOVERWRITE;
    void *dst;
    if (bytes > RING_IB_BYTES)
        return 0;
    if (!*ib
        && d3d9_short("an index ring", RING_IB_BYTES, 1,
                      IDirect3DDevice9_CreateIndexBuffer(s_device, RING_IB_BYTES,
                                                         D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY,
                                                         wide ? D3DFMT_INDEX32 : D3DFMT_INDEX16,
                                                         d3d9_index_pool(), ib, NULL))) {
        *ib = NULL;
        return 0;
    }
    if (pos + bytes > RING_IB_BYTES) {
        pos = 0;
        flags = D3DLOCK_DISCARD;
    }
    if (FAILED(IDirect3DIndexBuffer9_Lock(*ib, pos, bytes, &dst, flags)))
        return 0;
    if (wide)
        memcpy(dst, src, bytes);
    else
        nv2a_index_lower16((const uint16_t *)src, count, first, (uint16_t *)dst);
    IDirect3DIndexBuffer9_Unlock(*ib);
    *posp = pos + bytes;
    s_ring_bytes += bytes;
    *start = pos / isz;
    return 1;
}

/* The draw's indices are a list the title named: where it is in s_list_ib, put
 * there first when it is not. 0 on failure. */
static int d3d9_list_at(const Nv2aGpuDraw *d, uint32_t *start)
{
    const uint32_t i = d->index_list % (sizeof s_list_at / sizeof s_list_at[0]), bytes = d->index_count * 2u;

    if (s_list_at[i].name != d->index_list || s_list_at[i].turn != s_list_turn) {
        DWORD flags = D3DLOCK_NOOVERWRITE;
        void *dst;
        if (!s_list_ib
            && d3d9_short("the index lists", LIST_IB_BYTES, 1,
                          IDirect3DDevice9_CreateIndexBuffer(s_device, LIST_IB_BYTES,
                                                             D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, D3DFMT_INDEX16,
                                                             d3d9_index_pool(), &s_list_ib, NULL))) {
            s_list_ib = NULL;
            return 0;
        }
        if (s_list_pos + bytes > LIST_IB_BYTES) {
            s_list_pos = 0;
            s_list_turn++;
            s_list_turns++;
            flags = D3DLOCK_DISCARD;
        }
        if (FAILED(IDirect3DIndexBuffer9_Lock(s_list_ib, s_list_pos, bytes, &dst, flags)))
            return 0;
        nv2a_index_lower16(d->indices16, d->index_count, d->first, (uint16_t *)dst);
        IDirect3DIndexBuffer9_Unlock(s_list_ib);
        s_list_at[i].name = d->index_list;
        s_list_at[i].turn = s_list_turn;
        s_list_at[i].start = s_list_pos / 2u;
        s_list_pos += bytes;
        s_list_puts++;
        s_list_bytes += bytes;
    }
    s_list_draws++;
    *start = s_list_at[i].start;
    return 1;
}

/* RECOMP_NV2A_D3D9_PACK=old: vertices packed one input after the other into a
 * buffer of ours and copied from there, as up to 0.17.92 (for comparison). */
static int d3d9_pack_old(void)
{
    static int old = -1;
    if (old < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D9_PACK");
        old = e && e[0] == 'o';
    }
    return old;
}

/* Where the draw's inputs lie and how they are read: the same for every count
 * of vertices, and whatever the inputs without an array hold. */
static uint64_t d3d9_arrays_id(const Nv2aGpuDraw *d, uint32_t inputs)
{
    uint32_t h1 = 2166136261u ^ inputs, h2 = 0x9E3779B9u, a;
    for (a = 0; a < 16; a++) {
        const Nv2aGpuAttr *at = &d->attr[a];
        if (!(inputs & (1u << a)) || !at->data)
            continue;
        h1 = (h1 ^ (uint32_t)(uintptr_t)at->data) * 16777619u;
        h2 = ((h2 << 7 | h2 >> 25) + (uint32_t)((uint64_t)(uintptr_t)at->data >> 32)
              + (a | at->type << 4 | at->size << 8 | at->stride << 16)) * 2246822519u;
    }
    return (uint64_t)h2 << 32 | (h1 ^ h1 >> 15);
}

/* The vertex buffer holding this draw's shader inputs, packed: a cached one
 * when the guest has not written its ranges since, else packed now. On
 * return *vb and *base say where (a buffer of its own: base 0; the pool and
 * the ring: the vertex number), *stride the bytes per vertex. 0 on failure. */
static int d3d9_vertices(const Nv2aGpuDraw *d, uint32_t inputs, uint64_t format, IDirect3DVertexBuffer9 **vb,
                         uint32_t *base, uint32_t *stride)
{
    uint32_t h1 = 2166136261u, h2 = 0x9E3779B9u;    /* 32 bits each: a 64-bit product is a call on x86 */
    uint32_t a, probe, slot = VB_CACHE, oldest_slot = 0, nwatch = 0, bytes;
    uint64_t oldest = ~0ull, key;
    const uint32_t epoch = guest_dirty_epoch();     /* before the ranges are looked at */
    int watchable = 1, found = 0;
    const uint8_t *packed = NULL;
    uint64_t t0 = 0;
    Nv2aPackRun run[16];
    uint32_t nruns = 0;
    void *dst;
    D3D9VbEntry *e = NULL;

#define KEY(v) do { const uint32_t v_ = (uint32_t)(v); \
        h1 = (h1 ^ v_) * 16777619u; h2 = ((h2 << 7 | h2 >> 25) + v_) * 2246822519u; } while (0)
    KEY(inputs); KEY(format); KEY(format >> 32); KEY(d->vertex_count);
    for (a = 0; a < 16; a++) {
        const Nv2aGpuAttr *at = &d->attr[a];
        if (!(inputs & (1u << a)))
            continue;
        KEY((uintptr_t)at->data); KEY((uint64_t)(uintptr_t)at->data >> 32);
        KEY(at->type | at->size << 8 | at->stride << 16);
        if (!at->data) {
            uint32_t c[4];
            memcpy(c, at->current, 16);
            KEY(c[0]); KEY(c[1]); KEY(c[2]); KEY(c[3]);
        } else if (!at->guest_va) {
            watchable = 0;                      /* inline data: not in guest memory */
        }
    }
#undef KEY
    h1 ^= h1 >> 15;                             /* the slot is taken from the low bits */
    key = (uint64_t)h2 << 32 | h1;
    if (watchable) {
        for (probe = 0; probe < VB_PROBE; probe++) {
            uint32_t i = (uint32_t)(key + probe) & (VB_CACHE - 1);
            e = &s_vbc[i];
            if (d3d9_vb_holds(e) && e->key == key && e->nverts == d->vertex_count && e->inputs == inputs) {
                uint32_t w = e->epoch == epoch ? e->nwatch : 0;
                for (; w < e->nwatch; w++)
                    if (guest_dirty_changed(e->data[w], e->bytes[w], e->sig[w]))
                        break;
                if (w == e->nwatch) {
                    e->epoch = epoch;
                    e->last_use = ++s_vb_clock;
                    if (e->pooled && nv2a_mesh_pool_drawn(&s_pool, s_frame_no, e->pooled - 1, e->nverts * e->stride,
                                                          e->packed, &e->seen)) {
                        slot = i;               /* its chunk is being emptied: packed again, into another */
                        found = 2;
                        break;
                    }
                    s_vb_hits++;
                    *vb = e->vb;
                    *base = e->base;
                    *stride = e->stride;
                    return 1;
                }
                slot = i;                       /* written since: pack again here */
                found = 1;
                break;
            }
            if (!e->vb && slot == VB_CACHE)
                slot = i;
            if (e->last_use < oldest) {
                oldest = e->last_use;
                oldest_slot = i;
            }
        }
        if (slot == VB_CACHE)
            slot = oldest_slot;
        t0 = work_now();
        /* Watch the ranges before reading them: a write that races with the
         * packing shows up as a change next time. */
        e = &s_vbc[slot];
        for (a = 0; a < 16 && watchable; a++) {
            const Nv2aGpuAttr *at = &d->attr[a];
            if (!(inputs & (1u << a)) || !at->data)
                continue;
            e->data[nwatch] = at->data;
            e->bytes[nwatch] = at->span < (size_t)d->vertex_count * at->stride
                             ? at->span : (size_t)d->vertex_count * at->stride;
            if (!e->bytes[nwatch])
                e->bytes[nwatch] = at->span;
            if (!guest_dirty_watch(e->data[nwatch], e->bytes[nwatch], &e->sig[nwatch]))
                watchable = 0;
            nwatch++;
        }
    }
    /* Packed in rows straight into the buffer; RECOMP_NV2A_D3D9_PACK=old: one
     * input after the other into a buffer of ours and copied, as up to 0.17.92. */
    if (d3d9_pack_old()) {
        packed = d3d9_pack_inputs(d, format, stride);
        if (!packed)
            return 0;
    } else {
        nruns = nv2a_vertex_pack_plan(d, format, run, stride);
    }
    bytes = d->vertex_count * *stride;
    if (!watchable) {
        s_vb_ring_draws++;
        dst = ring_vb_lock(bytes, *stride, base);
        if (!dst)
            return 0;
        if (packed)
            memcpy(dst, packed, bytes);
        else
            nv2a_vertex_pack_rows(run, nruns, d->vertex_count, dst, &s_bad_attr);
        IDirect3DVertexBuffer9_Unlock(s_ring_vb);
        *vb = s_ring_vb;
        return 1;
    }
    {
        /* Which of the pool's streams: a mesh moved out of a leaving chunk is
         * kept; one from arrays the title keeps writing dies with its like. */
        int stream = MESH_NEW;
        if (found == 2)
            stream = MESH_KEPT;
        else if (nv2a_mesh_written(&s_pool_writes, s_frame_no, d3d9_arrays_id(d, inputs), key, found))
            stream = MESH_WRITTEN;
        dst = d3d9_vb_place(e, bytes, *stride,
                            e->nverts == d->vertex_count && e->stride == *stride && e->inputs == inputs, stream);
        if (!dst)
            return 0;
        if (packed)
            memcpy(dst, packed, bytes);
        else
            nv2a_vertex_pack_rows(run, nruns, d->vertex_count, dst, &s_bad_attr);
        IDirect3DVertexBuffer9_Unlock(e->vb);
        e->key = key;
        e->nverts = d->vertex_count;
        e->stride = *stride;
        e->inputs = inputs;
        e->nwatch = nwatch;
        e->epoch = epoch;
        e->last_use = ++s_vb_clock;
        s_vb_uploads++;
        s_vb_upload_bytes += bytes;
        work_done(WORK_MESH, t0, bytes);
        if (found != 2 && (s_vb_frame_bytes += bytes) > s_vb_frame_most)
            s_vb_frame_most = s_vb_frame_bytes;
        *vb = e->vb;
        *base = e->base;
    }
    return 1;
}

/* The batch's indices into the packed vertices (0 = d->first): as the title
 * has them for triangle lists and strips, the rest as a list. *tris: how many
 * triangles. *less: what is still to be taken off each of *out16. Points and
 * lines: 0 (not drawn in phase A). */
static uint32_t d3d9_build_indices(const Nv2aGpuDraw *d, const uint16_t **out16, uint32_t **out32,
                                   uint32_t *less, D3DPRIMITIVETYPE *type, uint32_t *tris)
{
    static uint32_t *idx;
    static uint16_t *idx16;
    static uint32_t cap;
    const uint32_t *I = d->indices;
    uint32_t c = d->index_count, f = d->first, vc = d->vertex_count, k, m = 0;
    uint32_t need = 3 * c + 6;
    const uint16_t *N = d->indices16;

    *less = 0;
    *out32 = NULL;
    if (N && c >= 3 && (d->primitive == 5 || d->primitive == 6)) {
        *type = d->primitive == 5 ? D3DPT_TRIANGLELIST : D3DPT_TRIANGLESTRIP;
        *tris = d->primitive == 5 ? c / 3 : c - 2;
        *out16 = N;
        *less = f;
        return d->primitive == 5 ? c / 3 * 3 : c;
    }
    if (need > cap) {
        uint32_t *n32 = (uint32_t *)realloc(idx, need * sizeof(uint32_t));
        uint16_t *n16 = n32 ? (uint16_t *)realloc(idx16, need * sizeof(uint16_t)) : NULL;
        if (!n32 || !n16)
            return 0;
        idx = n32;
        idx16 = n16;
        cap = need;
    }
    *type = D3DPT_TRIANGLELIST;
    if (N) {                            /* all of them within the vertices */
#define D9_TRI(a, b, e) (idx16[m] = N[a], idx16[m + 1] = N[b], idx16[m + 2] = N[e], m += 3)
        switch (d->primitive) {
        case 5: case 6: break;          /* fewer than three */
        case 7: case 10: for (k = 1; k + 1 < c; k++) D9_TRI(0, k, k + 1); break;
        case 8:  for (k = 0; k + 3 < c; k += 4) { D9_TRI(k, k + 1, k + 2); D9_TRI(k, k + 2, k + 3); }
                 break;
        case 9:  for (k = 0; k + 3 < c; k += 2) { D9_TRI(k, k + 1, k + 3); D9_TRI(k, k + 3, k + 2); }
                 break;
        default: s_skipped_prims++; return 0;
        }
#undef D9_TRI
        *out16 = idx16;
        *less = f;
        *tris = m / 3;
        return m;
    }
    if ((d->primitive == 5 || d->primitive == 6) && c >= 3 && vc <= 65536) {
        uint32_t most;
        m = d->primitive == 5 ? c / 3 * 3 : c;
        most = nv2a_index_pack16(I, m, f, idx16);
        if (most >= vc)                         /* perhaps one outside: look at each */
            for (most = k = 0; k < m; k++)
                if (I[k] - f > most) most = I[k] - f;
        if (most < vc) {
            if (d->primitive == 6)
                *type = D3DPT_TRIANGLESTRIP;
            *tris = d->primitive == 6 ? m - 2 : m / 3;
            *out16 = idx16;
            *out32 = NULL;
            return m;
        }
        m = 0;
    }
#define D9_TRI(a, b, e) do { uint32_t i0 = I[a] - f, i1 = I[b] - f, i2 = I[e] - f; \
        if (i0 < vc && i1 < vc && i2 < vc) { idx[m++] = i0; idx[m++] = i1; idx[m++] = i2; } \
    } while (0)
    switch (d->primitive) {
    case 5:  for (k = 0; k + 2 < c; k += 3) D9_TRI(k, k + 1, k + 2); break;
    case 6:  for (k = 0; k + 2 < c; k++)
                 if (k & 1) D9_TRI(k + 1, k, k + 2); else D9_TRI(k, k + 1, k + 2);
             break;
    case 7: case 10: for (k = 1; k + 1 < c; k++) D9_TRI(0, k, k + 1); break;
    case 8:  for (k = 0; k + 3 < c; k += 4) { D9_TRI(k, k + 1, k + 2); D9_TRI(k, k + 2, k + 3); }
             break;
    case 9:  for (k = 0; k + 3 < c; k += 2) { D9_TRI(k, k + 1, k + 3); D9_TRI(k, k + 3, k + 2); }
             break;
    default: s_skipped_prims++; return 0;
    }
#undef D9_TRI
    if (vc <= 65536) {
        for (k = 0; k < m; k++)
            idx16[k] = (uint16_t)idx[k];
        *out16 = idx16;
        *out32 = NULL;
    } else {
        *out16 = NULL;
        *out32 = idx;
    }
    *tris = m / 3;
    return m;
}

/* ---- the title's register combiners on the GPU (ps_2_x) ----------------
 *
 * Every combiner program on a GPU with ps_2_x (nv2a_d3d9_ps2x.c), one shader
 * per program, way its stages are sampled and fog mode: the colours are
 * constants. RECOMP_NV2A_D3D9_PS=11 keeps to ps_1_1, as a GeForce3/4 does. */
typedef struct {
    Nv2aCombiner rc;                    /* factors and final constants zeroed */
    Nv2aPs2xKey key;
    uint32_t hash;
    IDirect3DPixelShader9 *ps;
    int failed;
    uint64_t last_use;
} D3D9Ps2Entry;

#define PS2_CACHE 512
static D3D9Ps2Entry s_ps2[PS2_CACHE];
static uint32_t s_ps2_last_gen;         /* d3d9_ps2x_get's last draw (0: none) */
static D3D9Ps2Entry *s_ps2_last;
static int s_ps2_on = -1;
static uint32_t s_ps2_temps, s_ps2_slots;   /* what the device's ps_2_x holds */
static uint32_t s_ps2_made, s_ps2_refused, s_ps2_draws;

static void d3d9_ps2x_release_all(void)
{
    uint32_t i;
    d3d9_forget_setup();
    s_ps2_last_gen = 0;
    s_ps2_last = NULL;
    for (i = 0; i < PS2_CACHE; i++) {
        if (s_ps2[i].ps)
            IDirect3DPixelShader9_Release(s_ps2[i].ps);
        memset(&s_ps2[i], 0, sizeof s_ps2[i]);
    }
    s_ps2_on = -1;                      /* the next device is asked again */
}

static int d3d9_ps2x_on(void)
{
    if (s_ps2_on < 0) {
        const char *v = getenv("RECOMP_NV2A_D3D9_PS");
        D3DCAPS9 caps;
        s_ps2_on = 0;
        if (!(v && (v[0] == '0' || !strcmp(v, "11")))
            && SUCCEEDED(IDirect3DDevice9_GetDeviceCaps(s_device, &caps))
            && caps.PixelShaderVersion >= D3DPS_VERSION(2, 0)
            && caps.PS20Caps.NumInstructionSlots >= 256 && caps.PS20Caps.NumTemps >= 20
            && caps.MaxSimultaneousTextures >= 5) {
            s_ps2_on = 1;
            s_ps2_temps = (uint32_t)caps.PS20Caps.NumTemps;
            s_ps2_slots = (uint32_t)caps.PS20Caps.NumInstructionSlots;
            fprintf(stderr, "  [NV2A-D3D9] combiners as ps_2_x (%u instructions, %u temporaries)\n",
                    s_ps2_slots, s_ps2_temps);
        }
    }
    return s_ps2_on;
}

static D3D9Ps2Entry *d3d9_ps2x_lookup(const Nv2aCombiner *rc, const Nv2aPs2xKey *key)
{
    static uint32_t tok[NV2A_PS2X_MAX_TOKENS];
    static uint64_t clock;
    Nv2aCombiner k = *rc;
    Nv2aPs2xInfo info;
    const uint32_t *w = (const uint32_t *)&k, *kw = (const uint32_t *)key;
    uint32_t h = 2166136261u, i, victim = 0;
    uint64_t oldest = ~0ull;
    D3D9Ps2Entry *e;

    memset(k.factor0, 0, sizeof k.factor0);
    memset(k.factor1, 0, sizeof k.factor1);
    k.final_c0 = k.final_c1 = 0;
    for (i = 0; i < sizeof k / 4; i++)
        h = (h ^ w[i]) * 16777619u;
    for (i = 0; i < sizeof *key / 4; i++)
        h = (h ^ kw[i]) * 16777619u;
    for (i = 0; i < PS2_CACHE; i++) {
        e = &s_ps2[i];
        if ((e->ps || e->failed) && e->hash == h && !memcmp(&e->key, key, sizeof *key)
            && !memcmp(&e->rc, &k, sizeof k)) {
            e->last_use = ++clock;
            return e->failed ? NULL : e;
        }
        if (!e->ps && !e->failed) {
            victim = i;
            break;                              /* filled in order: none beyond */
        }
        if (e->last_use < oldest) {
            oldest = e->last_use;
            victim = i;
        }
    }
    e = &s_ps2[victim];
    if (e->ps)
        IDirect3DPixelShader9_Release(e->ps);
    memset(e, 0, sizeof *e);
    e->rc = k;
    e->key = *key;
    e->hash = h;
    e->last_use = ++clock;
    if (!nv2a_ps2x_translate(rc, key, s_ps2_temps, s_ps2_slots, tok, NV2A_PS2X_MAX_TOKENS, &info)
        || FAILED(IDirect3DDevice9_CreatePixelShader(s_device, (const DWORD *)tok, &e->ps))) {
        e->ps = NULL;
        e->failed = 1;
        if (s_ps2_refused++ < 16)
            fprintf(stderr, "  [NV2A-D3D9] combiners %08X (%u stages) not as ps_2_x: %s "
                    "(%u instructions, %u temporaries)\n", h, rc->control & 0xFF,
                    info.fail ? info.fail : "CreatePixelShader refused them", info.instructions,
                    info.temps);
        return NULL;
    }
    s_ps2_made++;
    return e;
}

static const D3D9TargetEntry *d3d9_bind_stage(const Nv2aGpuDraw *d, uint32_t i,
                                              const D3D9TargetEntry *t, uint8_t *kind);

/* The draw's combiners `rc` as a ps_2_x shader, set with its constants and
 * every stage it samples; 0 when they cannot be. tex_scale: what the vertex
 * shader multiplies oT0 by (stages 1-3 scale in the pixel shader). fog: see
 * Nv2aPs2xKey. vs: a vertex shader feeds it, else pre-transformed vertices,
 * whose one set of coordinates is scaled already. */
static int d3d9_ps2x_begin(const Nv2aGpuDraw *d, const Nv2aCombiner *rc, const D3D9TargetEntry *t,
                           int vs, uint32_t fog, float tex_scale[4])
{
    static float loc[NV2A_RCFP_LOCALS][4];
    float scale[4][2], p0 = 0.0f, p1 = 0.0f;
    Nv2aPs2xKey key;
    D3D9Ps2Entry *e;
    uint32_t i;

    memset(&key, 0, sizeof key);
    key.has_v1 = vs || d->xf.mode == NV2A_GPU_XF_PROGRAM;
    key.fog = fog;
    for (i = 0; i < 4; i++) {
        uint32_t mode = (rc->stage_program >> (5 * i)) & 0x1F;
        const Nv2aGpuTexture *tx = &d->tex[i];
        const D3D9TargetEntry *src;

        scale[i][0] = scale[i][1] = 1.0f;
        if (mode == 0 || mode == 5)
            continue;
        if (i && !vs)
            return 0;
        if (mode == 4) {
            key.kind[i] = NV2A_RCFP_TEXCOORD;
            continue;
        }
        src = d3d9_bind_stage(d, i, t, &key.kind[i]);
        if (key.kind[i] != NV2A_RCFP_NONE && !tx->normalized && tx->width && tx->height) {
            scale[i][0] = 1.0f / (float)(src ? src->width : tx->width);
            scale[i][1] = 1.0f / (float)(src ? src->height : tx->height);
            if (i)
                key.scaled |= (uint8_t)(1u << i);
        }
    }
    if (d->state_gen && d->state_gen == s_ps2_last_gen && s_ps2_last
        && !memcmp(&s_ps2_last->key, &key, sizeof key)) {
        e = s_ps2_last;
    } else {
        e = s_ps2_last = d3d9_ps2x_lookup(rc, &key);
        s_ps2_last_gen = d->state_gen;
    }
    if (!e)
        return 0;
    if (vs) {
        tex_scale[0] = scale[0][0];
        tex_scale[1] = scale[0][1];
    }
    if (d->regs) {
        memcpy(&p0, &d->regs[0x09C0 / 4], 4);           /* SET_FOG_PARAMS */
        memcpy(&p1, &d->regs[0x09C4 / 4], 4);
    }
    nv2a_rcfp_locals(rc, (const float (*)[2])scale, key.has_v1,
                     d->regs ? d->regs[0x02A8 / 4] : 0u, p0, p1, loc);
    d3d9_set_ps(e->ps);
    d3d9_set_ps_const((const float (*)[4])loc, NV2A_RCFP_LOCALS);
    s_ps2_draws++;
    return 1;
}

/* ---- the title's register combiners on the GPU (ps_1_x) ----------------
 *
 * On a GPU without ps_2_x (GeForce3/4 run ps_1_1 to ps_1_3) the combiners go
 * through nv2a_d3d9_ps11.c: one shader, or a few drawn one after the other and
 * added up in the target. Direct3D 9 does the fog behind them. What cannot be
 * compiled is left to stage 0's fixed-function approximation
 * (d3d9_stage0_ops). RECOMP_NV2A_D3D9_PS=0 keeps everything on the latter. */
typedef struct {                        /* shaders, by the structure of the graph */
    uint64_t hash;
    Nv2aPs11Program prog;
    IDirect3DPixelShader9 *ps[NV2A_PS11_MAX_PASSES];
    int failed;
} D3D9Ps1Program;

typedef struct {                        /* a combiner state: its program and constants */
    Nv2aCombiner rc;
    uint32_t flags, fog_color;
    int used, fog_mixed, fog_inverse;
    uint32_t textures, texcoords;
    D3D9Ps1Program *prog;               /* NULL: none can be made */
    uint32_t last_use;
    float c[NV2A_PS11_MAX_PASSES][8][4];
} D3D9Ps1State;

#define PS1_PROGRAMS 256
#define PS1_SETS 128
#define PS1_WAYS 4
static D3D9Ps1Program s_ps1_prog[PS1_PROGRAMS];
static uint32_t s_ps1_progs;
static D3D9Ps1State s_ps1[PS1_SETS][PS1_WAYS];
static uint32_t s_ps1_clock;
static uint32_t s_ps1_last_gen;         /* d3d9_ps1x_get's last draw (0: none) */
static D3D9Ps1State *s_ps1_last;
static int s_ps1_on = -1;               /* -1: ask the device; else 0 or its minor version */
static uint32_t s_ps_made, s_ps_refused, s_ps_draws, s_ps_passes, s_ps_ffp_draws;

static void d3d9_ps1x_forget(void)
{
    uint32_t i, k;
    d3d9_forget_setup();
    s_ps1_last_gen = 0;
    s_ps1_last = NULL;
    for (i = 0; i < s_ps1_progs; i++)
        for (k = 0; k < NV2A_PS11_MAX_PASSES; k++)
            if (s_ps1_prog[i].ps[k])
                IDirect3DPixelShader9_Release(s_ps1_prog[i].ps[k]);
    memset(s_ps1_prog, 0, sizeof s_ps1_prog);
    s_ps1_progs = 0;
    memset(s_ps1, 0, sizeof s_ps1);
}

static void d3d9_ps_release_all(void)
{
    d3d9_ps1x_forget();
    s_ps1_on = -1;
    memset(s_projected, 0xFF, sizeof s_projected);
    d3d9_ps2x_release_all();
}

/* Do the combiners run as ps_1_x? The version's minor number, 0: no. */
static int d3d9_ps1x_on(void)
{
    if (s_ps1_on < 0) {
        const char *v = getenv("RECOMP_NV2A_D3D9_PS");
        D3DCAPS9 caps;
        s_ps1_on = 0;
        if (!(v && v[0] == '0') && !d3d9_ps2x_on()
            && SUCCEEDED(IDirect3DDevice9_GetDeviceCaps(s_device, &caps))
            && caps.PixelShaderVersion >= D3DPS_VERSION(1, 1)) {
            s_ps1_on = caps.PixelShaderVersion >= D3DPS_VERSION(1, 3) ? 3 : 1;
            fprintf(stderr, "  [NV2A-D3D9] combiners as ps_1_%d\n", s_ps1_on);
        }
    }
    return s_ps1_on;
}

static D3D9Ps1Program *d3d9_ps1x_program(const Nv2aPs11Graph *g, uint32_t stages)
{
    D3D9Ps1Program *p;
    uint32_t i;

    for (i = 0; i < s_ps1_progs; i++)
        if (s_ps1_prog[i].hash == g->hash)
            return &s_ps1_prog[i];
    if (s_ps1_progs == PS1_PROGRAMS)
        d3d9_ps1x_forget();
    const uint64_t t0 = work_now();
    p = &s_ps1_prog[s_ps1_progs++];
    p->hash = g->hash;
    if (!nv2a_ps11_compile(g, &p->prog)) {
        p->failed = 1;
    } else {
        for (i = 0; i < p->prog.passes; i++)
            if (FAILED(IDirect3DDevice9_CreatePixelShader(
                    s_device, (const DWORD *)p->prog.pass[i].tok, &p->ps[i]))) {
                p->ps[i] = NULL;
                p->failed = 1;
                p->prog.fail = "CreatePixelShader refused it";
                break;
            }
    }
    if (!p->failed) {
        s_ps_made += p->prog.passes;
        work_done(WORK_SHADER, t0, 0);
        s_work_fresh = 1;
    } else if (s_ps_refused++ < 32) {
        fprintf(stderr, "  [NV2A-D3D9] combiners %08X%08X (%u stages, %u values) stay on stage 0: %s\n",
                (unsigned)(g->hash >> 32), (unsigned)g->hash, stages, g->n,
                p->prog.fail ? p->prog.fail : "?");
    }
    return p;
}

/* What the draw's blending and tests ask of the shaders. */
static uint32_t d3d9_ps1x_flags(const Nv2aGpuDraw *d)
{
    const Nv2aRenderState *rs = d->state;
    uint32_t f = s_ps1_on >= 3 ? NV2A_PS11_1_3 : 0;

    if (d->regs && d->regs[0x02A4 / 4])                 /* SET_FOG_ENABLE */
        f |= NV2A_PS11_FOG;
    if (!rs)
        return f | NV2A_PS11_ALPHA;
    if (rs->color_mask & 0x01000000u)
        f |= NV2A_PS11_ALPHA;
    if (rs->alpha_test_enable)
        f |= NV2A_PS11_ALPHA | NV2A_PS11_ALPHA_ADD;
    if (rs->blend_enable) {
        /* A sum drawn in parts: each part is weighed as the whole is, and
         * the target is weighed by the first alone. */
        DWORD src = nv2a_blend_to_d3d9(rs->blend_src), dst = nv2a_blend_to_d3d9(rs->blend_dst);
        if (src == D3DBLEND_SRCALPHA)
            f |= NV2A_PS11_ALPHA | NV2A_PS11_ALPHA_ADD;
        else if (src != D3DBLEND_ONE)
            f |= NV2A_PS11_ALPHA | NV2A_PS11_ONE_PASS;
        if (dst == D3DBLEND_SRCCOLOR || dst == D3DBLEND_INVSRCCOLOR)
            f |= NV2A_PS11_ONE_PASS;
        else if (dst != D3DBLEND_ZERO && dst != D3DBLEND_ONE)
            f |= NV2A_PS11_ALPHA;
        if (nv2a_blendop_to_d3d9(rs->blend_eq) != D3DBLENDOP_ADD)
            f |= NV2A_PS11_ONE_PASS;
    }
    if (rs->stencil_enable && rs->stencil_write_mask && rs->stencil_func != 0x207   /* GL_ALWAYS */
        && (nv2a_stencil_op_to_d3d9(rs->stencil_fail) != D3DSTENCILOP_KEEP
            || nv2a_stencil_op_to_d3d9(rs->stencil_zfail) != D3DSTENCILOP_KEEP
            || nv2a_stencil_op_to_d3d9(rs->stencil_zpass) != D3DSTENCILOP_KEEP))
        f |= NV2A_PS11_ONE_PASS;        /* the later parts would meet another stencil */
    return f;
}

static D3D9Ps1State *d3d9_ps1x_lookup(const Nv2aGpuDraw *d, uint32_t flags, uint32_t fog_color)
{
    static Nv2aPs11Graph g;
    const Nv2aCombiner *rc = d->combiner;
    const uint32_t *w = (const uint32_t *)rc;
    uint32_t h = (2166136261u ^ flags) * 16777619u, i, k;
    D3D9Ps1State *set, *e;

    h = (h ^ fog_color) * 16777619u;
    for (i = 0; i < sizeof *rc / 4; i++)
        h = (h ^ w[i]) * 16777619u;
    h ^= h >> 15;
    set = s_ps1[h % PS1_SETS];
    for (e = set, i = 0; i < PS1_WAYS; i++) {
        if (set[i].used && set[i].flags == flags && set[i].fog_color == fog_color
            && !memcmp(&set[i].rc, rc, sizeof *rc)) {
            set[i].last_use = ++s_ps1_clock;
            return &set[i];
        }
        if (!set[i].used || (e->used && set[i].last_use < e->last_use))
            e = &set[i];
    }
    nv2a_ps11_build(rc, flags, fog_color, &g);
    if (g.fail) {
        memset(e, 0, sizeof *e);
        if (s_ps_refused++ < 32)
            fprintf(stderr, "  [NV2A-D3D9] combiners (%u stages) stay on stage 0: %s\n",
                    rc->control & 0xFF, g.fail);
    } else {
        D3D9Ps1Program *p = d3d9_ps1x_program(&g, rc->control & 0xFF);
        memset(e, 0, sizeof *e);        /* after it: a full cache is emptied */
        if (!p->failed) {
            e->prog = p;
            for (k = 0; k < p->prog.passes; k++)
                nv2a_ps11_constants(&g, &p->prog.pass[k], e->c[k]);
        }
    }
    e->rc = *rc;
    e->flags = flags;
    e->fog_color = fog_color;
    e->textures = g.textures;
    e->texcoords = g.texcoords;
    e->fog_mixed = g.fog_mixed;
    e->fog_inverse = g.fog_inverse;
    e->last_use = ++s_ps1_clock;
    e->used = 1;
    return e;
}

/* The same fast path for the pixel shader (see d3d9_vs_get). */
static D3D9Ps1State *d3d9_ps1x_get(const Nv2aGpuDraw *d)
{
    const uint32_t regs = d3d9_regs_key(d);
    if (regs && regs == s_ps1_last_gen)
        return s_ps1_last;
    s_ps1_last = d3d9_ps1x_lookup(d, d3d9_ps1x_flags(d), d->regs ? d->regs[0x02A8 / 4] : 0u);
    s_ps1_last_gen = regs;
    return s_ps1_last;
}

static const D3D9TargetEntry *d3d9_bind_stage(const Nv2aGpuDraw *d, uint32_t i,
                                              const D3D9TargetEntry *t, uint8_t *kind);
static IDirect3DBaseTexture9 *d3d9_flat_texture(IDirect3DTexture9 **tex, uint32_t argb);

/* Divide stage i's coordinates by q, as the NV2A's 2D and 3D lookups do. */
static void d3d9_project(uint32_t i, int on)
{
    if (s_projected[i] == on)
        return;
    d3d9_set_stage(i, D3DTSS_TEXTURETRANSFORMFLAGS,
                                          on ? D3DTTFF_COUNT4 | D3DTTFF_PROJECTED : D3DTTFF_DISABLE);
    s_projected[i] = on;
}

/* The draw's combiners as ps_1_x: every stage they sample bound, and the
 * fog; NULL when they cannot be. scale: what the coordinates of each stage
 * are multiplied by. The shaders are set pass by pass (d3d9_ps1x_pass). */
static const D3D9Ps1State *d3d9_ps1x_begin(const Nv2aGpuDraw *d, const D3D9TargetEntry *t, int vs,
                                           float scale[4][4])
{
    const D3D9Ps1State *e = d3d9_ps1x_get(d);
    uint32_t i;

    /* pre-transformed vertices carry one set of coordinates */
    if (!e->prog || (!vs && ((e->textures | e->texcoords) & ~1u)))
        return NULL;
    for (i = 0; i < 4; i++) {
        const Nv2aGpuTexture *tx = &d->tex[i];
        const D3D9TargetEntry *src;
        uint8_t kind;
        if (!(e->textures & (1u << i)))
            continue;
        src = d3d9_bind_stage(d, i, t, &kind);
        if (kind == NV2A_RCFP_NONE)     /* reads 0; a stage without a texture would read 1 */
            d3d9_set_texture(i, d3d9_flat_texture(&s_zero_tex, 0u));
        d3d9_project(i, vs && kind != NV2A_RCFP_NONE && kind != NV2A_RCFP_CUBE);
        if (!tx->normalized && tx->width && tx->height) {
            scale[i][0] = 1.0f / (float)(src ? src->width : tx->width);
            scale[i][1] = 1.0f / (float)(src ? src->height : tx->height);
        }
    }
    nv2a_d3d9_set_render_state(D3DRS_SPECULARENABLE, FALSE);
    s_ps_draws++;
    return e;
}

/* The state of the k-th shader of a draw. The later ones add their part of
 * the sum to the pixels the first one drew: those whose depth is the one it
 * left, or, where it writes none, that pass the same test again. */
static void d3d9_ps1x_pass(const D3D9Ps1State *e, uint32_t k, const Nv2aGpuDraw *d)
{
    const Nv2aPs11Pass *p = &e->prog->prog.pass[k];
    const Nv2aRenderState *rs = d->state;
    int fog = p->fogged && (e->flags & NV2A_PS11_FOG);
    uint32_t i;

    d3d9_set_ps(e->prog->ps[k]);
    if (p->nconst)
        d3d9_set_ps_const((const float (*)[4])e->c[k], p->nconst);
    nv2a_d3d9_set_render_state(D3DRS_FOGENABLE, fog ? TRUE : FALSE);
    if (fog) {
        uint32_t c = e->fog_color;              /* R in bits 0-7 */
        for (i = 0; i < k; i++)
            if (e->prog->prog.pass[i].fogged)
                c = 0;                          /* it is in the target already */
        nv2a_d3d9_set_render_state(D3DRS_FOGCOLOR, (c & 0x0000FF00u) | (c & 0xFFu) << 16
                                                   | ((c >> 16) & 0xFFu));
    }
    s_ps_passes++;
    if (!k)
        return;
    s_state_in.ok = 0;                          /* the next draw's state again */
    if (rs && rs->depth_test_enable && rs->depth_write)
        nv2a_d3d9_set_render_state(D3DRS_ZFUNC, D3DCMP_EQUAL);
    nv2a_d3d9_set_render_state(D3DRS_ZWRITEENABLE, FALSE);
    /* a test that always passes: the first pass has written the stencil */
    if (rs && rs->stencil_enable && rs->stencil_func == 0x207)
        nv2a_d3d9_set_render_state(D3DRS_STENCILENABLE, FALSE);
    nv2a_d3d9_set_render_state(D3DRS_SRCBLEND,
                               rs && rs->blend_enable ? nv2a_blend_to_d3d9(rs->blend_src) : D3DBLEND_ONE);
    nv2a_d3d9_set_render_state(D3DRS_DESTBLEND, D3DBLEND_ONE);
    nv2a_d3d9_set_render_state(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    nv2a_d3d9_set_render_state(D3DRS_ALPHABLENDENABLE, TRUE);
    if (rs)
        nv2a_d3d9_set_render_state(D3DRS_COLORWRITEENABLE,
                                   ((rs->color_mask & 0x00010000u) ? D3DCOLORWRITEENABLE_RED : 0)
                                   | ((rs->color_mask & 0x00000100u) ? D3DCOLORWRITEENABLE_GREEN : 0)
                                   | ((rs->color_mask & 0x00000001u) ? D3DCOLORWRITEENABLE_BLUE : 0));
}

/* A 1x1 texture of one colour, made once. */
static IDirect3DBaseTexture9 *d3d9_flat_texture(IDirect3DTexture9 **tex, uint32_t argb)
{
    D3DLOCKED_RECT lr;
    if (*tex)
        return (IDirect3DBaseTexture9 *)*tex;
    if (FAILED(IDirect3DDevice9_CreateTexture(s_device, 1, 1, 1, 0, D3DFMT_A8R8G8B8,
                                              D3DPOOL_MANAGED, tex, NULL))) {
        *tex = NULL;
        return NULL;
    }
    if (SUCCEEDED(IDirect3DTexture9_LockRect(*tex, 0, &lr, NULL, 0))) {
        *(uint32_t *)lr.pBits = argb;
        IDirect3DTexture9_UnlockRect(*tex, 0);
    }
    return (IDirect3DBaseTexture9 *)*tex;
}

/* A shadow map (a stage in a depth format: the NV2A compares the stage's
 * r/q with the stored depth) reads as lit until the depth targets become
 * textures the stage can compare against. */
static IDirect3DBaseTexture9 *d3d9_lit_texture(void)
{
    return d3d9_flat_texture(&s_lit_tex, 0xFFFFFFFFu);
}

/* Bind texture stage i of the draw as the pixel shader samples it; returns
 * the GPU target it samples, NULL when it samples a decoded texture. */
/* *kind: how the pixel shader samples it (NV2A_RCFP_*). */
static const D3D9TargetEntry *d3d9_bind_stage(const Nv2aGpuDraw *d, uint32_t i,
                                              const D3D9TargetEntry *t, uint8_t *kind)
{
    const D3D9TargetEntry *src = NULL;
    const Nv2aGpuTexture *tx = &d->tex[i];
    IDirect3DBaseTexture9 *tex = NULL;
    D3D9StageSetup *was = &s_stage_in[i];
    const uint32_t epoch = guest_dirty_epoch();     /* before the texture is looked at */
    uint32_t k, mag, min;
    if (was->ok && was->epoch == epoch && was->frame == s_frame_no && was->t == t
        && s_bound.tex_ok[i] && s_bound.tex[i] == was->tex && !memcmp(&was->tx, tx, sizeof *tx)) {
        *kind = was->kind;
        s_kept[3]++;
        return NULL;
    }
    was->ok = 0;
    if (tx->valid && tx->enabled && tx->color >= 0x2A && tx->color <= 0x31) {
        /* before the targets: the shadow pass's colour target can share the
         * depth buffer's address */
        tex = d3d9_lit_texture();
        s_shadow_lit++;
    } else if (tx->valid && tx->enabled && tx->cube) {
        tex = d3d9_cube_from_targets(tx, t);
        if (!tex)
            tex = nv2a_d3d9_texcache_get(tx);
    } else if (tx->valid && tx->enabled) {
        for (k = nv2a_gpu_texture_may_be_target(tx->color) ? 0 : s_num_targets; k < s_num_targets; k++)
            if (s_targets[k].color_va == tx->offset && s_targets[k].rt_texture) {
                if (&s_targets[k] != t) {
                    tex = (IDirect3DBaseTexture9 *)s_targets[k].rt_texture;
                    src = &s_targets[k];
                    s_targets[k].seen_frame = s_frame_no;
                }
                break;
            }
        if (k == s_num_targets)
            tex = nv2a_d3d9_texcache_get(tx);
    }
    d3d9_set_texture(i, (IDirect3DBaseTexture9 *)tex);
    *kind = NV2A_RCFP_NONE;
    if (!tex)
        return NULL;
    *kind = NV2A_RCFP_2D;
    if (IDirect3DBaseTexture9_GetType(tex) == D3DRTYPE_CUBETEXTURE) {
        s_texcache_cube_maps++;
        *kind = NV2A_RCFP_CUBE;
    } else if (IDirect3DBaseTexture9_GetType(tex) == D3DRTYPE_VOLUMETEXTURE) {
        s_texcache_volume_maps++;
        *kind = NV2A_RCFP_3D;
    } else if (tx->cube) s_texcache_cube_as_2d++;
    else if (tx->depth > 1) s_texcache_volume_as_2d++;
    mag = (tx->filter >> 24) & 0xF;
    min = (tx->filter >> 16) & 0xFF;
    d3d9_set_stage(i, D3DTSS_TEXCOORDINDEX, i);
    if (tex == (IDirect3DBaseTexture9 *)s_lit_tex) {
        /* lit outside the shadow map too: its border is a depth, no colour */
        d3d9_set_sampler(i, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        d3d9_set_sampler(i, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        d3d9_set_sampler(i, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        d3d9_set_sampler(i, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        d3d9_set_sampler(i, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        return NULL;
    }
    d3d9_set_sampler(i, D3DSAMP_ADDRESSU, d3d9_address(tx->addr_u));
    d3d9_set_sampler(i, D3DSAMP_ADDRESSV, d3d9_address(tx->addr_v));
    d3d9_set_sampler(i, D3DSAMP_ADDRESSW, d3d9_address(tx->addr_p));
    if (tx->addr_u == 4 || tx->addr_v == 4 || tx->addr_p == 4)
        d3d9_set_sampler(i, D3DSAMP_BORDERCOLOR, tx->border_color);
    d3d9_set_sampler(i, D3DSAMP_MAGFILTER,
                                     (mag == 2 || mag == 4) ? D3DTEXF_LINEAR : D3DTEXF_POINT);
    d3d9_set_sampler(i, D3DSAMP_MINFILTER,
                                     (min == 2 || min == 4 || min == 6) ? D3DTEXF_LINEAR
                                                                        : D3DTEXF_POINT);
    d3d9_set_sampler(i, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    /* A picture from memory stays the same while nothing is written (epoch)
     * and no target is made; what comes from a target is looked at again. */
    if (!src && !tx->cube && d3d9_reuse()) {
        was->tx = *tx;
        was->t = t;
        was->tex = tex;
        was->epoch = epoch;
        was->frame = s_frame_no;
        was->kind = *kind;
        was->ok = 1;
    }
    return src;
}

/* The draw with its indices in 32 bits, for the triangles made here. */
static const Nv2aGpuDraw *d3d9_wide(const Nv2aGpuDraw *d)
{
    static Nv2aGpuDraw w;
    static uint32_t *list, cap;
    uint32_t k;

    if (!d->indices16)
        return d;
    if (d->index_count > cap) {
        uint32_t *n = (uint32_t *)realloc(list, d->index_count * sizeof *n);
        if (!n)
            return NULL;
        list = n;
        cap = d->index_count;
    }
    for (k = 0; k < d->index_count; k++)
        list[k] = d->indices16[k];
    w = *d;
    w.indices = list;
    w.indices16 = NULL;
    return &w;
}

static void draw_in_clip(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d)
{
    if (s_need_reset) return;
    s_draw_count++;
    if (s) s_last_draw_va = s->color_va;

    D3D9TargetEntry *t = nv2a_d3d9_get_or_create_target(s);
    if (!t || !t->render_target) return;

    static Nv2aD3d9Vtx *buf = NULL;
    static uint32_t buf_cap = 0;
    uint32_t needed = NV2A_D3D9_MAX_VERTS(d->index_count);
    if (buf_cap < needed) {
        buf = (Nv2aD3d9Vtx *)realloc(buf, needed * sizeof(Nv2aD3d9Vtx));
        buf_cap = needed;
    }

    Nv2aD3d9VtxStats st;
    float sx = s->aa_sx == 0 ? 1.0f : (float)s->aa_sx;
    float sy = s->aa_sy == 0 ? 1.0f : (float)s->aa_sy;
    float zmax = (s->zeta_format == 1) ? 65535.0f : ((s->zeta_format == 2) ? 16777215.0f : 1.0f);
    
    /* The title's vertex program on the GPU when it fits vs_1_1; the CPU
     * interpreter (pre-transformed vertices) otherwise. */
    D3D9VsEntry *vs = NULL;
    Nv2aGpuDraw ffp;
    const uint16_t *idx16 = NULL;
    uint32_t *idx32 = NULL, idx_less = 0, vstride = 0, n = 0, prims = 0;
    D3DPRIMITIVETYPE prim = D3DPT_TRIANGLELIST;
    const Nv2aCombiner *comb;           /* the combiners without their fog */
    int fog, vs_fog = 1, combiners = d->combiner_active && d->combiner != NULL;
    IDirect3DBaseTexture9 *tex0 = NULL;
    const D3D9TargetEntry *src_rt = NULL;
    const D3D9Ps1State *ps1 = NULL;
    float tex_scale[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    float ps1_scale[4][4] = { { 1, 1, 1, 1 }, { 1, 1, 1, 1 }, { 1, 1, 1, 1 }, { 1, 1, 1, 1 } };
    float fog_mad[4] = { 0.0f, 1.0f, 0.0f, 0.0f };     /* oFog * x + y */
    const uint32_t epoch = guest_dirty_epoch(), mode = d->xf.mode;  /* before the textures are looked at */
    const int reuse = d->regs_gen && combiners && d3d9_reuse();
    int same = reuse && s_setup.regs_gen == d->regs_gen && s_setup.epoch == epoch
               && s_setup.frame == s_frame_no && s_setup.t == t && s_setup.depth == t->depth
               && s_setup.mode == mode && !memcmp(&s_setup.surf, s, sizeof *s);
    memset(&st, 0, sizeof st);
    s_draw_wnear = d3d9_wdepth_near(d->state, t->depth != NULL, zmax);
    if (d->xf.mode == NV2A_GPU_XF_PROGRAM && d->xf.program)
        vs = d3d9_vs_get(d);
    /* The fixed-function unit as a program of ours, so that lighting, the
     * coordinates it makes and stages 1-3 reach the card. */
    if (nv2a_ffp_program(d, nv2a_d3d9_fog_factor(d->regs, 0.0f), &ffp)
        && (vs = d3d9_vs_get(&ffp)) != NULL)
        d = &ffp;
    if (vs) {
        n = d3d9_build_indices(d, &idx16, &idx32, &idx_less, &prim, &prims);
        st.triangles = prims;
        s_vs_draws++;
    } else {
        if (d->xf.mode == NV2A_GPU_XF_PROGRAM)
            s_vs_cpu_draws++;
        if ((d = d3d9_wide(d)) == NULL)
            return;
        n = nv2a_d3d9_build_triangles(d, sx, sy, zmax, buf, buf_cap, &st);
    }
    
    s_triangles += st.triangles;
    s_behind_eye += st.behind_eye;
    s_near_clipped += st.clipped;
    s_skipped_prims += st.skipped_prims;
    s_skipped_lit += st.skipped_lit;
    s_skipped_no_interp += st.skipped_no_interp;
    s_bad_attr += st.bad_attr;

    if (n == 0) return;
    same &= vs != NULL;
    if (!same)
        s_setup.regs_gen = 0;                   /* until this one is through */

    /* Track w-buffer and depth-clamp draws for statistics. */
    if (d->state && d->state->z_perspective) s_wbuffer_draws++;
    if (d->state && d->state->depth_clip == 0) s_depth_clamp_draws++;

    if (same) {
        ps1 = (const D3D9Ps1State *)s_setup.ps1;
        memcpy(tex_scale, s_setup.tex_scale, sizeof tex_scale);
        memcpy(ps1_scale, s_setup.ps1_scale, sizeof ps1_scale);
        memcpy(fog_mad, s_setup.fog_mad, sizeof fog_mad);
        s_kept[0]++;
        if (ps1)
            s_ps_draws++;
        else
            s_ps2_draws++;
        if (!s_state_in.ok)                     /* a second pass had its own */
            d3d9_apply_state(d->state, t->depth != NULL, zmax,
                             max((float)t->tw / (float)t->width, (float)t->th / (float)t->height),
                             s_draw_wnear);
        goto shaded;
    }
    PROBE(PC_TARGET, d3d9_set_target(t->render_target, t->depth));
    /* The surface and window clips: a title draws a small view (a track map,
     * a mirror) whose geometry reaches past it. */
    if (s->clip_w) {
        uint32_t clip[4];
        RECT rc;
        if (!nv2a_gpu_surface_scissor(s, clip))
            return;
        SetRect(&rc, (int)nv2a_res_at(clip[0], t->tw, t->width), (int)nv2a_res_at(clip[1], t->th, t->height),
                (int)nv2a_res_at(clip[2], t->tw, t->width), (int)nv2a_res_at(clip[3], t->th, t->height));
        d3d9_set_scissor(rc.left <= 0 && rc.top <= 0 && rc.right >= (LONG)t->tw && rc.bottom >= (LONG)t->th
                         ? NULL : &rc);
    } else {
        d3d9_set_scissor(NULL);
    }
    if (!vs) {
        d3d9_set_vs(NULL);
        d3d9_set_fvf(D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_SPECULAR
                                           | D3DFVF_TEX1);
    }

    /* Lighting, FVF, and stage-0 diffuse are set here per phase-A contract;
     * the remaining fixed-function states come from the title's render state. */
    nv2a_d3d9_set_render_state(D3DRS_LIGHTING, FALSE);
    int proceed;
    PROBE(PC_STATE, proceed = d3d9_apply_state(d->state, t->depth != NULL, zmax,
                                               max((float)t->tw / (float)t->width, (float)t->th / (float)t->height),
                                               s_draw_wnear));
    if (!proceed) return;   /* both-face cull: skip entirely */
    if (vs && combiners && d3d9_ps2x_on()) {
        /* everything in the pixel shader, the fog too: our program for the
         * fixed-function unit leaves the factor in oFog, the title's the
         * distance */
        uint32_t fog_mode = 0;
        if (d->regs && d->regs[0x02A4 / 4])         /* SET_FOG_ENABLE, _MODE */
            fog_mode = d == &ffp ? NV2A_PS2X_FOG_FACTOR
                                 : (d->regs[0x029C / 4] & 0xFFFF) | NV2A_RCFP_FOG_ON;
        if (d3d9_ps2x_begin(d, d->combiner, t, 1, fog_mode, tex_scale)) {
            nv2a_d3d9_set_render_state(D3DRS_FOGENABLE, FALSE);
            goto set_up;
        }
    }
    if (d->regs && d->regs[0x02A4 / 4]) {               /* SET_FOG_ENABLE */
        /* what the vertex program leaves in oFog: the factor (ours for the
         * fixed-function unit) or the distance (the title's) */
        uint32_t fog_mode = d->regs[0x029C / 4];
        if (d == &ffp) {
            fog_mad[0] = 1.0f;
            fog_mad[1] = 0.0f;
        } else if (fog_mode == 0x2601) {
            memcpy(&fog_mad[1], &d->regs[0x09C0 / 4], 4);   /* SET_FOG_PARAMS */
            memcpy(&fog_mad[0], &d->regs[0x09C4 / 4], 4);
            fog_mad[1] -= 1.0f;
        } else if (vs) {
            vs_fog = 0;
        }
    }
    if (combiners && d3d9_ps1x_on() && (ps1 = d3d9_ps1x_begin(d, t, vs != NULL, ps1_scale)) != NULL) {
        uint32_t i;
        memcpy(tex_scale, ps1_scale[0], sizeof tex_scale);
        if (ps1->fog_mixed && !vs_fog && (ps1->flags & NV2A_PS11_FOG))
            s_fog_left_out++;
        if (ps1->fog_inverse) {
            fog_mad[0] = -fog_mad[0];
            fog_mad[1] = 1.0f - fog_mad[1];
        }
        for (i = 0; i < n && !vs; i++) {
            buf[i].u *= tex_scale[0];
            buf[i].v *= tex_scale[1];
            if (ps1->fog_inverse)
                buf[i].specular ^= 0xFF000000u;
        }
        goto set_up;
    }
    d3d9_project(0, 0);
    comb = d3d9_fog_split(d, &fog);
    if (fog && vs && !(vs->flags & NV2A_VS11_PS1X && vs_fog) && d != &ffp) {
        /* oFog of the title's program is still the distance: no fog. */
        fog = 0;
        s_fog_left_out++;
    }
    nv2a_d3d9_set_render_state(D3DRS_FOGENABLE, fog ? TRUE : FALSE);
    if (fog) {
        uint32_t c = d->regs[0x02A8 / 4];       /* SET_FOG_COLOR: R in bits 0-7 */
        nv2a_d3d9_set_render_state(D3DRS_FOGCOLOR, (c & 0x0000FF00u) | (c & 0xFFu) << 16
                                                   | ((c >> 16) & 0xFFu));
    }

    /* ----- Texture stage 0: texture * diffuse, or diffuse alone ----- */
    if (d->textured && d->tex[0].valid && d->tex[0].enabled) {
        uint32_t k;
        s_texcache_textured_draws++;
        /* A surface drawn on the GPU: sample the target, not the guest copy.
         * Not the target being drawn into (D3D9 cannot read and write one
         * surface in a draw): that draw goes untextured and is counted. */
        if (d->tex[0].cube)
            tex0 = d3d9_cube_from_targets(&d->tex[0], t);
        for (k = d->tex[0].cube ? s_num_targets : 0; k < s_num_targets; k++)
            if (s_targets[k].color_va == d->tex[0].offset && s_targets[k].rt_texture) {
                src_rt = &s_targets[k];
                s_targets[k].seen_frame = s_frame_no;
                break;
            }
        if (tex0) {
            s_rt_samples++;
        } else if (src_rt && src_rt != t) {
            tex0 = (IDirect3DBaseTexture9 *)src_rt->rt_texture;
            s_rt_samples++;
        } else if (src_rt) {
            s_rt_self_samples++;
        } else {
            tex0 = nv2a_d3d9_texcache_get(&d->tex[0]);
        }
    }
    if (tex0) {
        const Nv2aGpuTexture *tx = &d->tex[0];
        uint32_t mag = (tx->filter >> 24) & 0xF;
        uint32_t min = (tx->filter >> 16) & 0xFF;

        /* Linear formats address in texels; D3D9 takes [0, 1]. A target
         * holds the surface in real pixels, which is what a title that
         * samples its own render target addresses. */
        if (!tx->normalized) {
            uint32_t i;
            float inv_w = 1.0f / (float)(src_rt ? src_rt->width : tx->width);
            float inv_h = 1.0f / (float)(src_rt ? src_rt->height : tx->height);
            tex_scale[0] = inv_w;
            tex_scale[1] = inv_h;
            for (i = 0; i < n && !vs; i++) {
                buf[i].u *= inv_w;
                buf[i].v *= inv_h;
            }
        }
        s_stage_in[0].ok = 0;                   /* its own sampler states */
        d3d9_set_texture(0, (IDirect3DBaseTexture9 *)tex0);
        d3d9_stage0_ops(d, comb, 1);
        d3d9_set_stage(0, D3DTSS_TEXCOORDINDEX, 0);
        d3d9_set_sampler(0, D3DSAMP_ADDRESSU, d3d9_address(tx->addr_u));
        d3d9_set_sampler(0, D3DSAMP_ADDRESSV, d3d9_address(tx->addr_v));
        d3d9_set_sampler(0, D3DSAMP_ADDRESSW, d3d9_address(tx->addr_p));
        if (tx->addr_u == 4 || tx->addr_v == 4 || tx->addr_p == 4)
            d3d9_set_sampler(0, D3DSAMP_BORDERCOLOR, tx->border_color);
        /* MIN 1/2 sample level 0 only, 3/4 the nearest level, 5/6 blend two;
         * odd is a nearest texel, even a tent. One level is uploaded. */
        d3d9_set_sampler(0, D3DSAMP_MAGFILTER,
                                         (mag == 2 || mag == 4) ? D3DTEXF_LINEAR : D3DTEXF_POINT);
        d3d9_set_sampler(0, D3DSAMP_MINFILTER,
                                         (min == 2 || min == 4 || min == 6) ? D3DTEXF_LINEAR
                                                                            : D3DTEXF_POINT);
        d3d9_set_sampler(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        if (tx->levels > 1) s_texcache_mips_not_uploaded++;

        /* real cube maps apart from the 2D-of-face-0 fallback */
        if (IDirect3DBaseTexture9_GetType(tex0) == D3DRTYPE_CUBETEXTURE) s_texcache_cube_maps++;
        else if (IDirect3DBaseTexture9_GetType(tex0) == D3DRTYPE_VOLUMETEXTURE) s_texcache_volume_maps++;
        else if (tx->cube) s_texcache_cube_as_2d++;
        else if (tx->depth > 1) s_texcache_volume_as_2d++;
    } else {
        d3d9_set_texture(0, NULL);
        d3d9_stage0_ops(d, comb, 0);
    }

    if (!(!vs && combiners && d3d9_ps2x_on() && d3d9_ps2x_begin(d, comb, t, 0, 0, tex_scale))) {
        d3d9_set_ps(NULL);
        if (d->combiner_active) {
            /* RECOMP_NV2A_D3D9_PS_MARK=1: combiner draws left on the
             * stage-0 stand-in come out magenta (diagnosis); =2 only
             * in targets wider than 640 (a scene, not the final pass). */
            static int mark = -1;
            if (mark < 0) {
                const char *e = getenv("RECOMP_NV2A_D3D9_PS_MARK");
                mark = e ? atoi(e) : 0;
            }
            s_ps_ffp_draws++;
            if (mark == 1 || (mark == 2 && t->width > 640)) {
                nv2a_d3d9_set_render_state(D3DRS_TEXTUREFACTOR, 0xFFFF00FFu);
                d3d9_set_stage(0, D3DTSS_COLOROP,
                                                      D3DTOP_SELECTARG1);
                d3d9_set_stage(0, D3DTSS_COLORARG1,
                                                      D3DTA_TFACTOR);
                d3d9_set_stage(1, D3DTSS_COLOROP,
                                                      D3DTOP_DISABLE);
            }
        }
    }

    goto shaded;

set_up:
    /* the whole draw in shaders: the next one may build on it */
    if (reuse && vs) {
        s_setup.regs_gen = d->regs_gen;
        s_setup.epoch = epoch;
        s_setup.frame = s_frame_no;
        s_setup.mode = mode;
        s_setup.surf = *s;
        s_setup.t = t;
        s_setup.depth = t->depth;
        s_setup.ps1 = ps1;
        memcpy(s_setup.tex_scale, tex_scale, sizeof tex_scale);
        memcpy(s_setup.ps1_scale, ps1_scale, sizeof ps1_scale);
        memcpy(s_setup.fog_mad, fog_mad, sizeof fog_mad);
        s_setup.vs = NULL;
    }

shaded:
    /* RECOMP_NV2A_D3D9_TRACE=<n>: the first n draws into the swap's
     * framebuffer surfaces after the first flip that names one, with their
     * first vertex and state (a diagnostic, off by default). */
    {
        static int trace_n = -1;
        if (trace_n < 0) {
            const char *e = getenv("RECOMP_NV2A_D3D9_TRACE");
            trace_n = e ? atoi(e) : 0;
        }
        if (trace_n > 0 && s_frame_no > 300 && s->color_va == 0x8006C000u) {
            const Nv2aRenderState *rs = d->state;
            trace_n--;
            fprintf(stderr, "  [NV2A-D3D9] trace draw -> 0x%08X: %u verts, xf %u, prim %u, "
                    "textured %u tex 0x%08X %ux%u norm %u (%s), combiner %u; v0 %.1f %.1f "
                    "z %.4f rhw %.4f c %08X uv %.3f %.3f; v1 %.1f %.1f uv %.3f %.3f; blend %u "
                    "%X/%X atest %u mask %08X ztest %u\n", s->color_va, n, d->xf.mode,
                    d->primitive, d->textured, d->tex[0].offset, d->tex[0].width,
                    d->tex[0].height, d->tex[0].normalized,
                    src_rt ? "GPU target" : (tex0 ? "decoded" : "none"), d->combiner_active,
                    buf[0].x, buf[0].y, buf[0].z, buf[0].rhw, buf[0].diffuse, buf[0].u, buf[0].v,
                    n > 1 ? buf[1].x : 0.0f, n > 1 ? buf[1].y : 0.0f,
                    n > 1 ? buf[1].u : 0.0f, n > 1 ? buf[1].v : 0.0f,
                    rs ? rs->blend_enable : 0u, rs ? rs->blend_src : 0u, rs ? rs->blend_dst : 0u,
                    rs ? rs->alpha_test_enable : 0u, rs ? rs->color_mask : 0u,
                    rs ? rs->depth_test_enable : 0u);
        }
    }

    if (vs) {
        /* The program's constants, then the translator's: screen-to-clip
         * conversion for this target and the oT0 scale. */
        static float cb[96][4];
        const uint64_t format = d3d9_vertex_format(d, vs->info.inputs);
        IDirect3DVertexDeclaration9 *decl = d3d9_decl_get(format);
        uint32_t i, nconst = 0;
        /* the last draw's program and constants, and all that goes with them */
        const int held = same && s_setup.vs == vs && s_setup.constants_ok && d->xf.constants_gen_ok
                         && s_setup.constants_gen == d->xf.constants_gen;
        if (!decl) {
            s_setup.regs_gen = 0;               /* its shader is not set yet */
            return;
        }
        if (held) {
            s_kept[1]++;
            goto constants_known;
        }
        s_setup.vs = NULL;
        for (i = 0; i < vs->info.cmap_n; i++)
            memcpy(cb[i], d->xf.constants[vs->info.cmap[i]], 16);
        cb[vs->info.c_conv][0] = 2.0f * sx / (float)t->width;
        cb[vs->info.c_conv][1] = -2.0f * sy / (float)t->height;
        cb[vs->info.c_conv][2] = 1.0f / zmax;
        /* 1: the NV2A clamps depth (depth_clip off) rather than clipping */
        cb[vs->info.c_conv][3] = (d->state && d->state->depth_clip == 0) ? 1.0f : 0.0f;
        /* half a pixel up and left: see below */
        cb[vs->info.c_conv + 1][0] = -1.0f - 1.0f / (float)t->tw;
        cb[vs->info.c_conv + 1][1] = 1.0f + 1.0f / (float)t->th;
        cb[vs->info.c_conv + 1][2] = 0.0f;
        cb[vs->info.c_conv + 1][3] = 0.0f;
        if (vs->flags & NV2A_VS11_GL_WDEPTH) {
            cb[vs->info.c_conv][2] = -s_draw_wnear;
            cb[vs->info.c_conv][3] = d->state->poly_offset_fill
                                   ? s_draw_wnear * d->state->poly_offset_units : 0.0f;
            cb[vs->info.c_conv + 1][2] = s_draw_wnear;
        }
        memcpy(cb[vs->info.c_tex], tex_scale, 16);
        nconst = vs->info.c_tex + 1;
        if (vs->flags & NV2A_VS11_PS1X) {
            memcpy(cb[nconst++], fog_mad, 16);
            for (i = 1; i < 4; i++)
                if (vs->flags & NV2A_VS11_SCALE(i))
                    memcpy(cb[nconst++], ps1_scale[i], 16);
        }
constants_known:
        {
            IDirect3DVertexBuffer9 *vb = NULL;
            uint32_t base = 0, istart = 0;
            int have, listed = 0;
            PROBE(PC_VB, have = d3d9_vertices(d, vs->info.inputs, format, &vb, &base, &vstride));
            /* a list or strip as the title has it, not one made of a fan or quads */
            if (have && idx16 && idx16 == d->indices16 && d->index_list)
                PROBE(PC_IB, listed = d3d9_list_at(d, &istart));
            if (have && !listed)
                PROBE(PC_IB, have = ring_ib_put(idx16 ? (const void *)idx16 : (const void *)idx32, n,
                                                idx16 == NULL, idx_less, &istart));
            if (!have) {
                s_setup.regs_gen = 0;
                return;
            }
            if (s_probe == 1) {
                s_probe_verts += d->vertex_count;
                s_probe_idx += n;
                if (s_probe_mode == PM_NO_PIXELS) {
                    RECT one = { 0, 0, 1, 1 };
                    d3d9_set_scissor(&one);
                } else if (s_probe_mode == PM_ONE_TRIANGLE) {
                    prims = 1;
                } else if (s_probe_mode == PM_NO_DRAWS) {
                    return;
                }
            }
            d3d9_set_decl(decl);
            d3d9_set_vs(vs->vs);
            if (!held && (s_probe_mode != PM_CONST_KEPT || !s_vs_sent)) {
                uint32_t lo, hi = 0;
                while ((hi = d3d9_const_run((const float (*)[4])cb, (const float (*)[4])s_vs_c, s_vs_sent, hi,
                                            nconst, &lo)) != 0) {
                    PROBE(PC_CONST, IDirect3DDevice9_SetVertexShaderConstantF(s_device, lo, &cb[lo][0], hi - lo));
                    memcpy(s_vs_c[lo], cb[lo], 16 * (hi - lo));
                }
                if (nconst > s_vs_sent) s_vs_sent = nconst;
                s_setup.vs = vs;
                s_setup.constants_gen = d->xf.constants_gen;
                s_setup.constants_ok = d->xf.constants_gen_ok;
            }
            d3d9_set_stream(vb, 0, vstride);
            d3d9_set_indices(listed ? s_list_ib : idx16 ? s_ring_ib16 : s_ring_ib32);
            d3d9_scene_begin();
            for (i = 0; i < (ps1 ? ps1->prog->prog.passes : 1u); i++) {
                if (ps1 && same && ps1->prog->prog.passes == 1)
                    s_ps_passes++;              /* the shader and its fog stand */
                else if (ps1)
                    PROBE(PC_PS, d3d9_ps1x_pass(ps1, i, d));
                HRESULT hr;
                const uint64_t t0 = s_work_fresh ? work_now() : 0;
                PROBE(PC_DRAW, hr = IDirect3DDevice9_DrawIndexedPrimitive(s_device, prim, (INT)base, 0,
                                                                         d->vertex_count, istart, prims));
                if (FAILED(hr))
                    d3d9_short("a draw", d->vertex_count, prims, hr);
                if (s_work_fresh) {
                    work_done(WORK_FRESH, t0, 0);
                    s_work_fresh = 0;
                }
            }
        }
        return;
    }
    /* Direct3D 9 samples a pixel at its corner, the NV2A at its centre. Drawn
     * where the title has them, triangles reached half a pixel too far, and a
     * picture laid pixel on pixel came out blurred. */
    {
        const float rx = (float)t->tw / (float)t->width, ry = (float)t->th / (float)t->height;
        uint32_t i;
        for (i = 0; i < n; i++) {
            buf[i].x = buf[i].x * rx - 0.5f;
            buf[i].y = buf[i].y * ry - 0.5f;
            if (s_draw_wnear > 0.0f) {
                float w = buf[i].rhw > 0.0f ? 1.0f / buf[i].rhw : 1.0f;
                float wn = w > s_draw_wnear ? w : s_draw_wnear;
                float b = d->state->poly_offset_fill ? d->state->poly_offset_units : 0.0f;
                buf[i].z = 1.0f - s_draw_wnear / w * (1.0f - b / wn);
                buf[i].z = buf[i].z < 0.0f ? 0.0f : buf[i].z;
            }
        }
    }
    d3d9_scene_begin();
    {
        uint32_t i;
        for (i = 0; i < (ps1 ? ps1->prog->prog.passes : 1u); i++) {
            if (ps1)
                d3d9_ps1x_pass(ps1, i, d);
            d3d9_short("a draw", n, n / 3,
                       IDirect3DDevice9_DrawPrimitiveUP(s_device, D3DPT_TRIANGLELIST, n / 3, buf,
                                                        sizeof(Nv2aD3d9Vtx)));
            s_bound.vb_ok = 0;                  /* it unbinds stream 0 */
        }
    }
}

/* RECOMP_NV2A_D3D9_PROBE=2: each draw alone. The driver gets it at once and the
 * card is waited for; every 20 flips the dearest draws of a frame. */
#define EACH_MAX 4096
static struct { uint64_t cpu, card; uint32_t target, count, prim; } s_each[EACH_MAX];
static uint32_t s_each_n;

static uint64_t each_wait(void)
{
    LARGE_INTEGER t;
    if (s_done_query || SUCCEEDED(IDirect3DDevice9_CreateQuery(s_device, D3DQUERYTYPE_EVENT, &s_done_query))) {
        IDirect3DQuery9_Issue(s_done_query, D3DISSUE_END);
        while (IDirect3DQuery9_GetData(s_done_query, NULL, 0, D3DGETDATA_FLUSH) == S_FALSE) {}
    }
    QueryPerformanceCounter(&t);
    return (uint64_t)t.QuadPart;
}

static void d3d9_each_flip(void)
{
    static uint32_t flips;
    LARGE_INTEGER f;
    uint64_t cpu = 0, card = 0;
    uint32_t i, k, n = s_each_n < EACH_MAX ? s_each_n : EACH_MAX;
    s_each_n = 0;
    if (s_probe != 2 || ++flips % 20)
        return;
    QueryPerformanceFrequency(&f);
    for (i = 0; i < n; i++)
        cpu += s_each[i].cpu, card += s_each[i].card;
    fprintf(stderr, "  [D3D9-EACH] %u draws, in 20 frames: calls %.1f ms, driver and card %.1f ms\n", n,
            1e3 * (double)cpu / (double)f.QuadPart, 1e3 * (double)card / (double)f.QuadPart);
    for (k = 0; k < 30; k++) {
        uint32_t best = 0;
        for (i = 1; i < n; i++)
            if (s_each[i].cpu + s_each[i].card > s_each[best].cpu + s_each[best].card)
                best = i;
        fprintf(stderr, "  [D3D9-EACH] draw %4u to %08X prim %u indices %5u: calls %.3f, driver and card %.3f ms\n",
                best, s_each[best].target, s_each[best].prim, s_each[best].count,
                1e3 * (double)s_each[best].cpu / (double)f.QuadPart / 20.0,
                1e3 * (double)s_each[best].card / (double)f.QuadPart / 20.0);
        s_each[best].cpu = s_each[best].card = 0;
    }
    memset(s_each, 0, sizeof s_each);
}

static void nv2a_d3d9_draw_internal(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d)
{
    if (d3d9_probe_on() == 2 && s_device && s_each_n < EACH_MAX) {
        LARGE_INTEGER a, b;
        const uint32_t i = s_each_n++;
        QueryPerformanceCounter(&a);
        draw_in_clip(s, d);
        QueryPerformanceCounter(&b);
        s_each[i].cpu += (uint64_t)(b.QuadPart - a.QuadPart);
        s_each[i].card += each_wait() - (uint64_t)b.QuadPart;
        s_each[i].target = s->color_va;
        s_each[i].count = d->index_count;
        s_each[i].prim = d->primitive;
        return;
    }
    if (s_calls_on) {
        const uint64_t c = calls_clock();
        draw_in_clip(s, d);
        s_calls.sum[PC_CARD] += calls_clock() - c;      /* `card` is of the other probe: here a whole draw */
        return;
    }
    draw_in_clip(s, d);
}

/* RECOMP_NV2A_D3D9_DUMP=<folder>: the target a flip shows, written as
 * d3d9-<flip>-<va>.bmp, to tell an empty target from a frame that does not
 * reach the window. A diagnostic: off unless the variable is set. */
static void d3d9_dump_target(const D3D9TargetEntry *t, uint32_t flip)
{
    static int checked;
    static char dir[MAX_PATH];
    char path[MAX_PATH + 64];
    uint32_t *px;
    FILE *f;

    if (!checked) {
        const char *e = getenv("RECOMP_NV2A_D3D9_DUMP");
        checked = 1;
        if (e && *e)
            snprintf(dir, sizeof dir, "%s", e);
    }
    if (!dir[0] || !t->width || !t->height)
        return;
    px = (uint32_t *)malloc((size_t)t->width * t->height * 4);
    if (!px)
        return;
    if (nv2a_d3d9_read_surface(t->color_va, 0, 0, t->width, t->height, px) == 0) {
        snprintf(path, sizeof path, "%s\\d3d9-%06u-%08X.bmp", dir, flip, t->color_va);
        f = fopen(path, "wb");
        if (f) {
            /* 32-bit top-down BMP: 0xAARRGGBB little-endian is B, G, R, A. */
            uint8_t h[54];
            uint32_t bytes = t->width * t->height * 4, v;
            memset(h, 0, sizeof h);
            h[0] = 'B'; h[1] = 'M';
            v = 54 + bytes;            memcpy(h + 2, &v, 4);
            v = 54;                    memcpy(h + 10, &v, 4);
            v = 40;                    memcpy(h + 14, &v, 4);
            v = t->width;              memcpy(h + 18, &v, 4);
            v = (uint32_t)-(int32_t)t->height; memcpy(h + 22, &v, 4);
            h[26] = 1; h[28] = 32;
            memcpy(h + 34, &bytes, 4);
            fwrite(h, 1, sizeof h, f);
            fwrite(px, 1, bytes, f);
            fclose(f);
            fprintf(stderr, "  [NV2A-D3D9] dumped %s\n", path);
        }
    }
    free(px);
}

void nv2a_d3d9_frame_rect(uint32_t w, uint32_t h, uint32_t cw, uint32_t ch, int32_t out[4])
{
    uint32_t fw = cw, fh = ch;

    if (w && h) {
        if ((uint64_t)cw * h <= (uint64_t)ch * w)
            fh = (uint32_t)(((uint64_t)cw * h + w / 2) / w);
        else
            fw = (uint32_t)(((uint64_t)ch * w + h / 2) / h);
    }
    out[0] = (int32_t)((cw - fw) / 2);
    out[1] = (int32_t)((ch - fh) / 2);
    out[2] = out[0] + (int32_t)fw;
    out[3] = out[1] + (int32_t)fh;
}

/* The copy to the window waits for the card inside the driver, and an old
 * driver waits by spinning: 5 ms a frame on a GeForce4 under Windows XP. With
 * one processor that time is the title's, so the thread sleeps until the card
 * is done. With the screen its own Present swaps pages and waits for nothing:
 * no sleep. RECOMP_NV2A_D3D9_YIELD=0: never, 1: always. */
static void d3d9_yield_to_card(void)
{
    static int on = -1;
    int i;
    if (on < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D9_YIELD");
        uint32_t w, h, hz;
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        on = e ? e[0] == '1' : si.dwNumberOfProcessors == 1 && !d3d9_exclusive(&w, &h, &hz);
    }
    if (!on || (!s_done_query
                && FAILED(IDirect3DDevice9_CreateQuery(s_device, D3DQUERYTYPE_EVENT, &s_done_query))))
        return;
    IDirect3DQuery9_Issue(s_done_query, D3DISSUE_END);
    for (i = 0; i < 50 && IDirect3DQuery9_GetData(s_done_query, NULL, 0, D3DGETDATA_FLUSH) == S_FALSE; i++)
        Sleep(1);
}

/* The frame below the overlay for its colour key, at the size of the scanout. */
static int d3d9_overlay_frame(void *ctx, uint32_t w, uint32_t h, uint32_t *argb)
{
    const D3D9TargetEntry *t = (const D3D9TargetEntry *)ctx;
    uint32_t x, y, *px;
    int ok;

    if (!t)
        return 0;
    px = (uint32_t *)malloc((size_t)t->width * t->height * 4);
    ok = px && nv2a_d3d9_read_surface(t->color_va, 0, 0, t->width, t->height, px) == 0;
    for (y = 0; ok && y < h; y++)
        for (x = 0; x < w; x++)
            argb[(size_t)y * w + x] = px[(size_t)(y * t->height / h) * t->width + x * t->width / w];
    free(px);
    return ok;
}

/* ---- The settings menu (settings_menu.h) over the frame -------------------
 * Its texture is managed: a Reset leaves it. */
static IDirect3DTexture9 *s_menu_tex;
static UINT s_menu_tw, s_menu_th;       /* the texture's size, */
static int s_menu_w, s_menu_h;          /* and the picture's in it */
static unsigned s_menu_number;
static uint32_t *s_seen_px;             /* nv2a_d3d9_read_present */
static uint32_t s_seen_w, s_seen_h;

static void menu_release(void)
{
    if (s_menu_tex)
        IDirect3DTexture9_Release(s_menu_tex);
    s_menu_tex = NULL;
}

/* The picture on the card; 0: it is not. */
static int menu_texture(const SettingsMenuPicture *p)
{
    D3DLOCKED_RECT lr;
    int y;

    if (!s_menu_tex || s_menu_w != p->width || s_menu_h != p->height) {
        D3DCAPS9 caps;
        UINT w = (UINT)p->width, h = (UINT)p->height;
        menu_release();
        if (FAILED(IDirect3DDevice9_GetDeviceCaps(s_device, &caps)))
            return 0;
        if ((caps.TextureCaps & D3DPTEXTURECAPS_POW2) && !(caps.TextureCaps & D3DPTEXTURECAPS_NONPOW2CONDITIONAL)) {
            UINT a = 1, b = 1;
            while (a < w) a <<= 1;
            while (b < h) b <<= 1;
            w = a; h = b;
        }
        if (caps.TextureCaps & D3DPTEXTURECAPS_SQUAREONLY)
            w = h = max(w, h);
        if (FAILED(IDirect3DDevice9_CreateTexture(s_device, w, h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED,
                                                  &s_menu_tex, NULL))) {
            s_menu_tex = NULL;
            return 0;
        }
        s_menu_tw = w; s_menu_th = h;
        s_menu_w = p->width; s_menu_h = p->height;
        s_menu_number = p->number - 1;
    }
    if (s_menu_number == p->number)
        return 1;
    if (FAILED(IDirect3DTexture9_LockRect(s_menu_tex, 0, &lr, NULL, 0)))
        return 0;
    for (y = 0; y < p->height; y++)
        memcpy((uint8_t *)lr.pBits + (size_t)y * lr.Pitch, p->pixels + (size_t)y * p->width, (size_t)p->width * 4);
    IDirect3DTexture9_UnlockRect(s_menu_tex, 0);
    s_menu_number = p->number;
    return 1;
}

/* Over the back buffer, a pixel of it to each of the window's. A state block
 * puts back all that the draw set, so what the state cache and the kept draw
 * set-up remember stays true; it costs only while the menu is open. */
static void menu_draw(void)
{
    static const struct { D3DRENDERSTATETYPE s; DWORD v; } rs[] = {
        { D3DRS_ZENABLE, FALSE }, { D3DRS_ZWRITEENABLE, FALSE }, { D3DRS_ALPHATESTENABLE, FALSE },
        { D3DRS_ALPHABLENDENABLE, TRUE }, { D3DRS_SRCBLEND, D3DBLEND_ONE }, { D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA },
        { D3DRS_BLENDOP, D3DBLENDOP_ADD }, { D3DRS_SEPARATEALPHABLENDENABLE, FALSE }, { D3DRS_CULLMODE, D3DCULL_NONE },
        { D3DRS_FILLMODE, D3DFILL_SOLID }, { D3DRS_SHADEMODE, D3DSHADE_GOURAUD }, { D3DRS_FOGENABLE, FALSE },
        { D3DRS_STENCILENABLE, FALSE }, { D3DRS_SCISSORTESTENABLE, FALSE }, { D3DRS_LIGHTING, FALSE },
        { D3DRS_SPECULARENABLE, FALSE }, { D3DRS_CLIPPLANEENABLE, 0 }, { D3DRS_COLORWRITEENABLE, 0xF },
        { D3DRS_SRGBWRITEENABLE, FALSE }, { D3DRS_WRAP0, 0 }, { D3DRS_TEXTUREFACTOR, 0xFFFFFFFFu },
    };
    static const struct { D3DTEXTURESTAGESTATETYPE s; DWORD v; } ts[] = {
        { D3DTSS_COLOROP, D3DTOP_SELECTARG1 }, { D3DTSS_COLORARG1, D3DTA_TEXTURE }, { D3DTSS_COLORARG2, D3DTA_CURRENT },
        { D3DTSS_ALPHAOP, D3DTOP_SELECTARG1 }, { D3DTSS_ALPHAARG1, D3DTA_TEXTURE }, { D3DTSS_ALPHAARG2, D3DTA_CURRENT },
        { D3DTSS_TEXCOORDINDEX, 0 }, { D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE }, { D3DTSS_RESULTARG, D3DTA_CURRENT },
    };
    static const struct { D3DSAMPLERSTATETYPE s; DWORD v; } ss[] = {
        { D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP }, { D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP },
        { D3DSAMP_MINFILTER, D3DTEXF_POINT }, { D3DSAMP_MAGFILTER, D3DTEXF_POINT },
        { D3DSAMP_MIPFILTER, D3DTEXF_NONE }, { D3DSAMP_SRGBTEXTURE, 0 },
    };
    SettingsMenuPicture p;
    IDirect3DStateBlock9 *was = NULL;
    IDirect3DSurface9 *rt = NULL, *ds = NULL, *back = NULL;
    uint32_t i;

    if (!settings_menu_picture((int)s_bb_w, (int)s_bb_h, &p)) {
        if (s_menu_tex)
            menu_release();
        return;
    }
    if (!p.pixels || p.width <= 0 || p.height <= 0 || !menu_texture(&p)
        || FAILED(IDirect3DDevice9_GetBackBuffer(s_device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &back)))
        return;
    if (SUCCEEDED(IDirect3DDevice9_CreateStateBlock(s_device, D3DSBT_ALL, &was))) {
        /* a pixel's centre is at its whole number here, the texel's half a texel in */
        const float x0 = (float)p.x - 0.5f, y0 = (float)p.y - 0.5f, x1 = x0 + (float)p.width, y1 = y0 + (float)p.height;
        const float u = (float)p.width / (float)s_menu_tw, v = (float)p.height / (float)s_menu_th;
        const float quad[4][6] = { { x0, y0, 0.0f, 1.0f, 0.0f, 0.0f }, { x1, y0, 0.0f, 1.0f, u, 0.0f },
                                   { x0, y1, 0.0f, 1.0f, 0.0f, v },    { x1, y1, 0.0f, 1.0f, u, v } };
        IDirect3DDevice9_GetRenderTarget(s_device, 0, &rt);
        IDirect3DDevice9_GetDepthStencilSurface(s_device, &ds);
        IDirect3DDevice9_SetDepthStencilSurface(s_device, NULL);
        IDirect3DDevice9_SetRenderTarget(s_device, 0, back);
        for (i = 0; i < sizeof rs / sizeof rs[0]; i++)
            IDirect3DDevice9_SetRenderState(s_device, rs[i].s, rs[i].v);
        for (i = 0; i < sizeof ts / sizeof ts[0]; i++)
            IDirect3DDevice9_SetTextureStageState(s_device, 0, ts[i].s, ts[i].v);
        for (i = 0; i < sizeof ss / sizeof ss[0]; i++)
            IDirect3DDevice9_SetSamplerState(s_device, 0, ss[i].s, ss[i].v);
        IDirect3DDevice9_SetTextureStageState(s_device, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        IDirect3DDevice9_SetTextureStageState(s_device, 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        for (i = 1; i < 4; i++)
            IDirect3DDevice9_SetTexture(s_device, i, NULL);
        IDirect3DDevice9_SetTexture(s_device, 0, (IDirect3DBaseTexture9 *)s_menu_tex);
        IDirect3DDevice9_SetPixelShader(s_device, NULL);
        IDirect3DDevice9_SetVertexShader(s_device, NULL);
        IDirect3DDevice9_SetFVF(s_device, D3DFVF_XYZRHW | D3DFVF_TEX1);
        d3d9_scene_begin();
        IDirect3DDevice9_DrawPrimitiveUP(s_device, D3DPT_TRIANGLESTRIP, 2, quad, sizeof quad[0]);
        d3d9_scene_end();
        if (rt)                         /* before the block: it sets the viewport to the target's size */
            IDirect3DDevice9_SetRenderTarget(s_device, 0, rt);
        IDirect3DDevice9_SetDepthStencilSurface(s_device, ds);
        IDirect3DStateBlock9_Apply(was);
        IDirect3DStateBlock9_Release(was);
        if (rt)
            IDirect3DSurface9_Release(rt);
        if (ds)
            IDirect3DSurface9_Release(ds);
    }
    IDirect3DSurface9_Release(back);
}

/* The next presented picture, before the window has it, into argb (tests). */
void nv2a_d3d9_read_present(uint32_t *argb, uint32_t w, uint32_t h)
{
    s_seen_px = argb;
    s_seen_w = w;
    s_seen_h = h;
}

static void present_read(void)
{
    IDirect3DSurface9 *back = NULL, *sys = NULL;
    D3DLOCKED_RECT lr;
    uint32_t y;

    if (s_seen_w == s_bb_w && s_seen_h == s_bb_h
        && SUCCEEDED(IDirect3DDevice9_GetBackBuffer(s_device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &back))
        && SUCCEEDED(IDirect3DDevice9_CreateOffscreenPlainSurface(s_device, s_bb_w, s_bb_h, D3DFMT_X8R8G8B8,
                                                                  D3DPOOL_SYSTEMMEM, &sys, NULL))
        && SUCCEEDED(IDirect3DDevice9_GetRenderTargetData(s_device, back, sys))
        && SUCCEEDED(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY))) {
        for (y = 0; y < s_seen_h; y++)
            memcpy(s_seen_px + (size_t)y * s_seen_w, (uint8_t *)lr.pBits + (size_t)y * lr.Pitch, (size_t)s_seen_w * 4);
        IDirect3DSurface9_UnlockRect(sys);
    }
    if (sys)
        IDirect3DSurface9_Release(sys);
    if (back)
        IDirect3DSurface9_Release(back);
    s_seen_px = NULL;
}

static void work_flip(int tell)
{
    static const char *const name[WORK_N] = { "meshes packed", "textures read", "shaders made",
                                              "first draws with them", "textures given up", "present",
                                              "textures not drawn for 30 frames" };
    static const char *const call[PC_N] = { "card", "draw", "vb", "ib", "present", "clear", "copy", "const",
                                            "target", "scene", "ps", "state" };
    static uint32_t draws, forced, early;
    static uint64_t flip;
    static int asked;
    LARGE_INTEGER f;
    const uint64_t c = calls_clock(), q = work_now();
    int k, i;
    if (!asked) {
        const char *e = getenv("RECOMP_THREAD_CPU");
        asked = 1;
        s_calls_on = calls_clock() && e && *e && *e != '0' && !d3d9_probe_on();
    }
    if (tell) {
        QueryPerformanceFrequency(&f);
        fprintf(stderr, "  [NV2A-D3D9] in that frame: %u draws",
                s_draw_count - (s_draw_count < draws ? 0 : draws));     /* set to 0 every 10 s */
        for (k = 0; k < WORK_N; k++)
            if (s_work[k].n)
                fprintf(stderr, "; %u %s, %u KB, %.1f ms (longest %.1f)", s_work[k].n, name[k],
                        (unsigned)(s_work[k].bytes >> 10), (double)s_work[k].ticks * 1000.0 / (double)f.QuadPart,
                        (double)s_work[k].most * 1000.0 / (double)f.QuadPart);
        fprintf(stderr, "; mesh chunks begun %u with DISCARD, %u forced\n", s_pool.early - early, s_pool.forced - forced);
        if (s_calls_on && q > flip) {
            const double ms = (double)(q - flip) * 1000.0 / (double)f.QuadPart / (double)(c - s_calls.from);
            fprintf(stderr, "  [NV2A-D3D9] its draws %.1f ms, textures drawn with %u KB; calls (ms):",
                    (double)s_calls.sum[PC_CARD] * ms, s_tex_frame_bytes >> 10);
            for (k = PC_CARD + 1; k < PC_N; k++)
                fprintf(stderr, " %s %.1f", call[k], (double)s_calls.sum[k] * ms);
            fprintf(stderr, "; longest:");
            for (i = 0; i < CALLS_TOP; i++)
                if (s_calls.top[i].t)
                    fprintf(stderr, " %s %.1f at draw %u", call[s_calls.top[i].kind],
                            (double)s_calls.top[i].t * ms,
                            s_calls.top[i].draw - (s_draw_count < draws ? 0 : draws));
            fprintf(stderr, "\n");
        }
    }
    memset(&s_calls, 0, sizeof s_calls);
    s_calls.from = c;
    flip = q;
    draws = s_draw_count;
    early = s_pool.early;
    forced = s_pool.forced;
    memset(s_work, 0, sizeof s_work);
}

static void nv2a_d3d9_flip_internal(const Nv2aGpuSurface *front)
{
    frame_cap_wait();
    frame_pace_wait();
    work_flip(frame_times_flip());
    s_flip_count++;
    s_frame_no++;
    s_vb_frame_bytes = 0;
    if (s_pool_state > 0)
        nv2a_mesh_pool_flip(&s_pool, s_frame_no);
    s_tex_most_bytes = max(s_tex_most_bytes, s_tex_frame_bytes);
    s_tex_frame_bytes = 0;
    depths_trim(TARGET_IDLE_FRAMES);
    d3d9_trim_targets();
    d3d9_forget_setup();                /* before textures go: a kept draw set-up names them */
    if (s_tight)
        texcache_trim();

    /* Adopt a window handed from the other thread before touching D3D9. */
    if (s_window_req && s_window_req != s_window) {
        HWND to = s_window_req;
        uint32_t w, h, hz;
        /* Full screen gives the keyboard to the window the device was made
         * with: make it again with the title's. */
        if (d3d9_exclusive(&w, &h, &hz)) {
            nv2a_d3d9_shutdown();
            s_window_req = to;
            if (nv2a_d3d9_init(to) != 0)
                return;
        }
        s_window = to;
    }

    if (!front) return;
    
    if (s_need_reset) {
        if (s_device) {
            HRESULT hr = IDirect3DDevice9_TestCooperativeLevel(s_device);
            if (hr == D3DERR_DEVICENOTRESET) {
                RECT rect;
                GetClientRect(s_window ? s_window : s_hidden_window, &rect);
                d3d9_reset(rect.right - rect.left, rect.bottom - rect.top);
            }
        }
        if (s_need_reset) return;
    } else if (s_window && s_window != s_hidden_window) {
        RECT rect;
        GetClientRect(s_window, &rect);
        uint32_t w = rect.right - rect.left;
        uint32_t h = rect.bottom - rect.top;
        d3d9_back_size(&w, &h);
        if (w > 0 && h > 0 && (w != s_bb_w || h != s_bb_h)) {
            if (d3d9_reset(w, h) != 0) return;
        }
    }

    /* The framebuffer the title swapped to when a target stands for it; else
     * the surface the last draw went to; else the largest surface of the frame. */
    D3D9TargetEntry *t = NULL;
    const char *why = "none";
    uint32_t i;
    for (i = 0; i < s_num_targets && front->scanout_va; i++)
        if (s_targets[i].color_va == front->scanout_va && s_targets[i].render_target) {
            t = &s_targets[i];
            why = "the swap's framebuffer";
        }
    for (i = 0; i < s_num_targets && !t && s_last_draw_va; i++)
        if (s_targets[i].color_va == s_last_draw_va && s_targets[i].render_target) {
            t = &s_targets[i];
            why = "the last draw's surface";
        }
    for (i = 0; i < s_num_targets && !t; i++)
        if (s_targets[i].color_va == front->color_va && s_targets[i].render_target) {
            t = &s_targets[i];
            why = "the frame's largest surface";
        }
    if (s_frame_no % 600 == 1)
        fprintf(stderr, "  [NV2A-D3D9] flip %u shows 0x%08X %ux%u drawn at %ux%u (%s); scanout 0x%08X, "
                "last draw 0x%08X, largest 0x%08X, window %s\n", s_frame_no,
                t ? t->color_va : 0u, t ? t->width : 0u, t ? t->height : 0u,
                t ? t->tw : 0u, t ? t->th : 0u, why,
                front->scanout_va, s_last_draw_va, front->color_va,
                (s_window && s_window != s_hidden_window) ? "set" : "none");
    if (s_frame_no % 600 == 1)
        for (i = 0; i < s_num_targets; i++)
            if (s_targets[i].render_target)
                d3d9_dump_target(&s_targets[i], s_frame_no);

    if (t)
        t->seen_frame = s_frame_no;
    d3d9_scene_end();
    d3d9_probe_wait();
    const int movie = s_device && nv2a_d3d9_overlay_update(s_device);
    if (((t && t->render_target) || movie) && s_device) {
        IDirect3DSurface9 *back_buf = NULL;
        HRESULT hr = IDirect3DDevice9_GetBackBuffer(s_device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &back_buf);
        if (SUCCEEDED(hr) && back_buf) {
            /* the frame's own shape, or 16:9 for a title that draws
             * widescreen into it, with black bars */
            static int wide = -1;
            int32_t at[4];
            RECT to;
            /* a movie may play before anything was drawn */
            const uint32_t w = max((t ? t->width : front->width) / (front->aa_sx ? front->aa_sx : 1), 1u);
            const uint32_t h = max((t ? t->height : front->height) / (front->aa_sy ? front->aa_sy : 1), 1u);
            if (wide < 0) {
                const char *e = getenv("RECOMP_WIDESCREEN");
                wide = e && e[0] == '1';
            }
            nv2a_d3d9_frame_rect(wide ? 16 : w, wide ? 9 : h, s_bb_w, s_bb_h, at);
            SetRect(&to, at[0], at[1], at[2], at[3]);
            if (to.left || to.top || !t)
                IDirect3DDevice9_ColorFill(s_device, back_buf, NULL, 0xFF000000u);
            if (t)
                PROBE(PC_COPY, IDirect3DDevice9_StretchRect(s_device, t->render_target, NULL, back_buf, &to,
                                         t->tw != t->width || t->th != t->height ? D3DTEXF_LINEAR
                                                                                 : D3DTEXF_NONE));
            if (movie)
                nv2a_d3d9_overlay_draw(s_device, back_buf, &to, w, h, d3d9_overlay_frame, t);
            IDirect3DSurface9_Release(back_buf);
        }
    }

    if (s_device) {
        uint32_t ew, eh, ehz;
        HWND dest = (s_window && s_window != s_hidden_window) ? s_window : NULL;
        HRESULT hr;
        if (dest)
            menu_draw();
        if (s_seen_px)
            present_read();
        d3d9_yield_to_card();
        const uint64_t t0 = work_now();
        PROBE(PC_PRESENT, hr = IDirect3DDevice9_Present(s_device, NULL, NULL,
                                                            d3d9_exclusive(&ew, &eh, &ehz) ? NULL : dest, NULL));
        work_done(WORK_PRESENT, t0, 0);
        d3d9_probe_flip();
        d3d9_each_flip();
        if (hr == D3DERR_DEVICELOST) {
            s_need_reset = 1;
            d3d9_host_class(0);
        } else if (hr == D3DERR_DEVICENOTRESET) {
            RECT rect;
            GetClientRect(s_window ? s_window : s_hidden_window, &rect);
            d3d9_reset(rect.right - rect.left, rect.bottom - rect.top);
        } else if (SUCCEEDED(hr) && dest) {
            s_presenting = 1;
        }
    }

    DWORD now = GetTickCount();
    if (now - s_last_stats_tick >= 10000) {
        fprintf(stderr, "  [NV2A-D3D9] 10 s: %u flips, %u clears (%u partial colour masks), "
                "%u draws, %u triangles (behind the eye %u, points/lines %u, lit %u, "
                "no interpreter %u, bad attributes %u), %u targets; vertex programs: %u draws "
                "on the GPU, %u on the CPU, %u shaders made, %u refused; vertex buffers: %u "
                "reused, %u packed (%llu KB), %u through the ring; ring %llu KB; combiners: %u "
                "draws as ps_2_x (%u shaders made, %u refused), %u as ps_1_x (%u passes), %u on stage 0, "
                "%u shaders made, %u refused; %u surfaces made since the start; "
                "mesh pool %u MB%s, %u chunks begun, %u early, %u forced, %u given up early, %u emptied while drawn, %u meshes moved "
                "(%llu KB), new %llu kept %llu written %llu KB, most packed in a frame %u KB; "
                "targets hold %u KB, %u MB free for the card\n",
                s_flip_count, s_clear_count, s_partial_colour_masks,
                s_draw_count, s_triangles, s_behind_eye, s_skipped_prims, s_skipped_lit,
                s_skipped_no_interp, s_bad_attr, s_num_targets, s_vs_draws, s_vs_cpu_draws,
                s_vs_made, s_vs_refused, s_vb_hits, s_vb_uploads,
                (unsigned long long)(s_vb_upload_bytes >> 10), s_vb_ring_draws,
                (unsigned long long)(s_ring_bytes >> 10), s_ps2_draws, s_ps2_made, s_ps2_refused,
                s_ps_draws, s_ps_passes, s_ps_ffp_draws, s_ps_made, s_ps_refused, s_surfaces_made,
                s_pool.n * (POOL_CHUNK_BYTES >> 20), s_pool.fifo ? " (fifo)" : "", s_pool.turns, s_pool.early,
                s_pool.forced, s_pool.spilled, s_pool.left, s_pool.moves, (unsigned long long)(s_pool.moved_bytes >> 10),
                (unsigned long long)(s_pool.bytes[MESH_NEW] >> 10), (unsigned long long)(s_pool.bytes[MESH_KEPT] >> 10),
                (unsigned long long)(s_pool.bytes[MESH_WRITTEN] >> 10), s_vb_frame_most >> 10,
                d3d9_target_bytes() >> 10,
                s_device ? IDirect3DDevice9_GetAvailableTextureMem(s_device) >> 20 : 0u);
        fprintf(stderr, "  [NV2A-D3D9]   states: unknown enums %u, approximated blend factors %u, "
                "W-buffer draws %u, clamped-depth draws %u, culled whole %u, sent %u, "
                "skipped %u; textures: %u textured draws, %u decodes (%llu KB), %u failures, "
                "%u entries, %u evictions, %u given up, %u with mips not uploaded, %u cube maps (%u faces from targets), %u volume maps, %u cube as 2D, %u volume as 2D, %u shadow maps lit; "
                "%u draws sampled a GPU target (%u their own, untextured); combiners approximated in %u draws; "
                "%u triangles cut on the CPU; %u draws without their fog; %u DXT textures sent as stored (%llu KB), "
                "%u textures read again within a frame\n",
                s_unknown_enums, s_approx_blend_factors, s_wbuffer_draws, s_depth_clamp_draws,
                s_culled_whole, s_state_sent, s_state_skipped, s_texcache_textured_draws,
                s_texcache_decodes, (unsigned long long)(s_texcache_bytes_decoded >> 10),
                s_texcache_decode_failures, s_texcache_entries, s_texcache_evictions, s_texcache_given_up,
                s_texcache_mips_not_uploaded, s_texcache_cube_maps, s_cube_faces_copied, s_texcache_volume_maps, s_texcache_cube_as_2d, s_texcache_volume_as_2d, s_shadow_lit,
                s_rt_samples, s_rt_self_samples, s_rc_approx, s_near_clipped, s_fog_left_out,
                s_tex_reads[TEX_STORED] - s_tex_told[TEX_STORED],
                (unsigned long long)(s_texcache_bytes_stored >> 10),
                s_tex_reads[TEX_AGAIN] - s_tex_told[TEX_AGAIN]);
        fprintf(stderr, "  [NV2A-D3D9]   of the draws, %u had the last one's registers, %u its constants too; "
                "of the others %u kept the render state, and %u stages their texture\n",
                s_kept[0] - s_kept_told[0], s_kept[1] - s_kept_told[1],
                s_kept[2] - s_kept_told[2], s_kept[3] - s_kept_told[3]);
        {
            uint32_t of[4];
            nv2a_d3d9_texture_memory(of);
            fprintf(stderr, "  [NV2A-D3D9]   textures hold %u KB, %u KB of them drawn in the last %u frames, "
                    "at most %u KB in one; %u (%u KB) read again soon after they went\n",
                    of[0] >> 10, of[1] >> 10, TEX_IDLE_FRAMES, of[2] >> 10, of[3], s_tex_soon_bytes >> 10);
            s_tex_most_bytes = s_tex_soon = s_tex_soon_bytes = 0;
        }
        if (s_list_draws)
            fprintf(stderr, "  [NV2A-D3D9]   index lists by name: %u draws, %u put in the buffer (%llu KB), "
                    "%u times full\n", s_list_draws, s_list_puts, (unsigned long long)(s_list_bytes >> 10),
                    s_list_turns);
        s_list_draws = s_list_puts = s_list_turns = 0;
        s_list_bytes = 0;
        memcpy(s_kept_told, s_kept, sizeof s_kept_told);
        memcpy(s_tex_told, s_tex_reads, sizeof s_tex_told);
        s_last_stats_tick = now;
        s_flip_count = 0; s_clear_count = 0; s_partial_colour_masks = 0;
        s_draw_count = 0; s_triangles = 0; s_behind_eye = 0;
        s_skipped_prims = 0; s_skipped_lit = 0; s_skipped_no_interp = 0; s_bad_attr = 0;
        s_unknown_enums = 0; s_approx_blend_factors = 0;
        s_wbuffer_draws = 0; s_depth_clamp_draws = 0; s_culled_whole = 0;
        s_state_sent = 0; s_state_skipped = 0;
        s_texcache_textured_draws = 0;
        s_texcache_decodes = 0;
        s_texcache_bytes_decoded = 0;
        s_texcache_bytes_stored = 0;
        s_texcache_decode_failures = 0;
        s_texcache_evictions = s_texcache_given_up = 0;
        s_texcache_mips_not_uploaded = 0;
        s_texcache_cube_maps = s_cube_faces_copied = 0;
        s_texcache_volume_maps = 0;
        s_shadow_lit = 0;
        s_texcache_cube_as_2d = 0;
        s_texcache_volume_as_2d = 0;
        s_rt_samples = 0;
        s_rt_self_samples = 0;
        s_rc_approx = 0;
        s_near_clipped = s_fog_left_out = 0;
        s_vs_draws = 0;
        s_vs_cpu_draws = 0;
        s_vb_hits = s_vb_uploads = s_vb_ring_draws = 0;
        s_vb_upload_bytes = s_ring_bytes = 0;
        s_vb_frame_most = 0;
        s_ps_draws = s_ps_passes = s_ps_ffp_draws = s_ps2_draws = 0;
    }
}

int nv2a_d3d9_read_surface(uint32_t color_va, uint32_t x, uint32_t y,
                            uint32_t w, uint32_t h, uint32_t *argb)
{
    uint32_t i;
    D3D9TargetEntry *t = NULL;
    for (i = 0; i < s_num_targets; i++) {
        if (s_targets[i].color_va == color_va) {
            t = &s_targets[i];
            break;
        }
    }
    if (!t || !t->render_target || !s_device) {
        return -1;
    }
    d3d9_scene_end();

    if (w > t->width || h > t->height || x > t->width - w || y > t->height - h) {
        return -1;
    }

    IDirect3DSurface9 *sys_surf = NULL;
    HRESULT hr = IDirect3DDevice9_CreateOffscreenPlainSurface(s_device,
                                                              t->width, t->height,
                                                              D3DFMT_A8R8G8B8,
                                                              D3DPOOL_SYSTEMMEM,
                                                              &sys_surf, NULL);
    if (FAILED(hr)) {
        return -1;
    }

    if (t->tw != t->width || t->th != t->height) {
        /* filtered down to the guest's size on the card */
        IDirect3DSurface9 *guest = NULL;
        hr = IDirect3DDevice9_CreateRenderTarget(s_device, t->width, t->height, D3DFMT_A8R8G8B8,
                                                 D3DMULTISAMPLE_NONE, 0, FALSE, &guest, NULL);
        if (SUCCEEDED(hr))
            hr = IDirect3DDevice9_StretchRect(s_device, t->render_target, NULL, guest, NULL,
                                              D3DTEXF_LINEAR);
        if (SUCCEEDED(hr))
            hr = IDirect3DDevice9_GetRenderTargetData(s_device, guest, sys_surf);
        if (guest)
            IDirect3DSurface9_Release(guest);
    } else {
        hr = IDirect3DDevice9_GetRenderTargetData(s_device, t->render_target, sys_surf);
    }
    if (FAILED(hr)) {
        IDirect3DSurface9_Release(sys_surf);
        return -1;
    }

    D3DLOCKED_RECT locked;
    hr = IDirect3DSurface9_LockRect(sys_surf, &locked, NULL, D3DLOCK_READONLY);
    if (FAILED(hr)) {
        IDirect3DSurface9_Release(sys_surf);
        return -1;
    }

    uint32_t row;
    for (row = 0; row < h; row++) {
        uint8_t *src_row = (uint8_t *)locked.pBits + (y + row) * locked.Pitch + x * 4;
        uint32_t *dest_row = argb + row * w;
        memcpy(dest_row, src_row, w * 4);
    }

    IDirect3DSurface9_UnlockRect(sys_surf);
    IDirect3DSurface9_Release(sys_surf);
    return 0;
}

/* What was read is not what would be read now: every texture again. */
static void d3d9_textures_forget(void)
{
    uint32_t i, f;
    d3d9_forget_setup();
    for (i = 0; i < TEXCACHE_SIZE; i++)
        s_texcache[i].src.filled = 0;
    for (i = 0; i < MAX_CUBES; i++)
        for (f = 0; f < 6; f++)
            s_cubes[i].src[f].filled = 0;
}

void nv2a_d3d9_set_texture_decoder(Nv2aD3d9TexDecoder fn)
{
    if (fn != s_tex_decoder)
        d3d9_textures_forget();
    s_tex_decoder = fn;
}

void nv2a_d3d9_set_volumes_enabled(int on)
{
    if (s_volumes_off != !on)
        d3d9_textures_forget();
    s_volumes_off = !on;
}

void nv2a_d3d9_kept(uint32_t out[4])
{
    memcpy(out, s_kept, sizeof s_kept);
}

void nv2a_d3d9_texture_memory(uint32_t of[4])
{
    uint32_t i;
    of[0] = of[1] = 0;
    for (i = 0; i < TEXCACHE_SIZE; i++) {
        const uint32_t bytes = tex_bytes(&s_texcache[i]);
        of[0] += bytes;
        if (s_frame_no - s_texcache[i].seen_frame <= TEX_IDLE_FRAMES)
            of[1] += bytes;
    }
    of[2] = s_tex_most_bytes;
    of[3] = s_tex_soon;
}

void nv2a_d3d9_texture_reads(uint32_t reads[3])
{
    memcpy(reads, s_tex_reads, sizeof s_tex_reads);
}

static int nv2a_d3d9_read_internal(uint32_t color_va, uint32_t x, uint32_t y,
                                   uint32_t w, uint32_t h, uint32_t *argb)
{
    return nv2a_d3d9_read_surface(color_va, x, y, w, h, argb) == 0;
}

static const Nv2aGpuBackend s_vtbl = {
    nv2a_d3d9_clear_internal,
    nv2a_d3d9_draw_internal,
    nv2a_d3d9_flip_internal,
    nv2a_d3d9_read_internal,
    NULL,                               /* store */
    1,                                  /* narrow_indices */
    1                                   /* index_lists */
};

int nv2a_d3d9_presenting(void)
{
    return s_registered && s_presenting;
}

const Nv2aGpuBackend *nv2a_d3d9_backend(void)
{
    return &s_vtbl;
}

int nv2a_d3d9_install_from_env(void)
{
    const char *e = getenv("RECOMP_NV2A_BACKEND");
    if (!e || _stricmp(e, "d3d9") != 0) return 0;
    /* The executor's pipeline runs the back end on a second thread with
     * snapshots of the vertex program; D3D9 draws with the shared CPU
     * interpreter, which only matches when the pipeline is off. */
    const char *p = getenv("RECOMP_PB_PIPELINE");
    if (p && *p && *p != '0') {
        _putenv_s("RECOMP_PB_PIPELINE", "0");
        fprintf(stderr, "  [NV2A-D3D9] RECOMP_PB_PIPELINE off: the D3D9 back end runs vertex programs on the executor's thread\n");
    }
    nv2a_gpu_backend_register(&s_vtbl);
    s_registered = 1;
    fprintf(stderr, "  [NV2A-D3D9] GPU back end selected (RECOMP_NV2A_BACKEND=d3d9)\n");
    return 1;
}
/* ---- combiner self-test ----------------------------------------------------
 *
 * `n` random register-combiner configurations, each translated to ps_1_1 and
 * drawn once over a small target with constant inputs (diffuse, specular and
 * four 1x1 textures), against nv2a_rc_eval on the same inputs. Returns how
 * many drawn configurations differ by more than `tol` (of 255) in a channel;
 * *untranslated and *refused count those the translator or D3D9 declined.
 * Prints the first `verbose` mismatches and refusals. -1: no device.
 * nv2a_d3d9_ps2x_selftest does the same with ps_2_x shaders, up to eight
 * stages, every output mapping and both muxes; -2 when the device has none. */
static uint32_t pst_rand(uint32_t *s)
{
    *s = *s * 1664525u + 1013904223u;
    return *s >> 8;
}

static uint32_t pst_input(uint32_t *s, int final)
{
    /* stages 0 and 1 sample (t0, t1); t2/t3 stay free for v0/v1 writes */
    static const uint8_t regs[] = { 0, 1, 2, 4, 5, 8, 9, 12, 13, 14, 15 };
    uint32_t r = regs[pst_rand(s) % (final ? 11u : 9u)];
    uint32_t map = final ? pst_rand(s) % 2u : pst_rand(s) % 8u;
    return r | ((pst_rand(s) & 1u) << 4) | (map << 5);
}

static uint32_t pst_out(uint32_t *s)
{
    static const uint8_t regs[] = { 0, 0, 12, 13, 12, 4, 5 };
    return regs[pst_rand(s) % 7u];
}

static uint32_t pst_argb(uint32_t *s)
{
    return pst_rand(s) ^ (pst_rand(s) << 16);
}

static int pst_run(int ps2, int n, uint32_t seed, int verbose, int tol, int *untranslated,
                   int *refused)
{
    static Nv2aPs11Graph g;
    static Nv2aPs11Program prog;
    IDirect3DTexture9 *tex[4] = { NULL, NULL, NULL, NULL };
    D3D9TargetEntry *t;
    Nv2aGpuSurface surf;
    int bad = 0, shown = 0, k, i;
    uint32_t rs = seed ? seed : 1u;
    struct { float x, y, z, rhw; DWORD c0, c1; float uv[4][2]; } q[6];

    *untranslated = *refused = 0;
    if (!s_initialized && nv2a_d3d9_init(NULL) != 0)
        return -1;
    if (ps2 && !d3d9_ps2x_on())
        return -2;
    memset(&surf, 0, sizeof surf);
    surf.color_va = 0xFFF00000u;
    surf.width = 4; surf.height = 4;
    t = nv2a_d3d9_get_or_create_target(&surf);
    if (!t || !t->render_target)
        return -1;
    for (i = 0; i < 4; i++)
        if (FAILED(IDirect3DDevice9_CreateTexture(s_device, 1, 1, 1, 0, D3DFMT_A8R8G8B8,
                                                  D3DPOOL_MANAGED, &tex[i], NULL)))
            return -1;
    for (k = 0; k < n; k++) {
        Nv2aCombiner rc;
        IDirect3DPixelShader9 *ps[NV2A_PS11_MAX_PASSES] = { NULL };
        uint32_t passes = 1, p;
        float v0[4], v1[4], fog[4] = { 0, 0, 0, ps2 ? 0.0f : 1.0f }, tc[4][4], want[4];
        uint32_t c0, c1, tcol[4], stages = 1 + pst_rand(&rs) % (ps2 ? 8u : 2u), s, px = 0;

        memset(&rc, 0, sizeof rc);
        rc.control = stages | ((pst_rand(&rs) & 1u) << 8)
                   | ((pst_rand(&rs) & 1u) << 12) | ((pst_rand(&rs) & 1u) << 16);
        if (!ps2)
            rc.control |= 0x100;                /* MSB mux */
        rc.stage_program = 1u | (1u << 5);
        for (s = 0; s < stages; s++) {
            uint32_t fl = (pst_rand(&rs) % 4u) & 3u, map = (pst_rand(&rs) % 4u) * 0x10u;
            uint32_t afl = 0, amap = (pst_rand(&rs) % 4u) * 0x10u;
            if (pst_rand(&rs) % 5u == 0) fl |= 4u;
            if (pst_rand(&rs) % 6u == 0) fl |= 0x80u;
            if (pst_rand(&rs) % 6u == 0) fl |= 0x40u;
            if (pst_rand(&rs) % 5u == 0) afl |= 4u;
            rc.color_icw[s] = pst_input(&rs, 0) << 24 | pst_input(&rs, 0) << 16
                            | pst_input(&rs, 0) << 8 | pst_input(&rs, 0);
            rc.alpha_icw[s] = pst_input(&rs, 0) << 24 | pst_input(&rs, 0) << 16
                            | pst_input(&rs, 0) << 8 | pst_input(&rs, 0);
            rc.color_ocw[s] = ((fl | map) << 12) | (pst_out(&rs) << 8) | (pst_out(&rs) << 4)
                            | pst_out(&rs);
            rc.alpha_ocw[s] = ((afl | amap) << 12) | (pst_out(&rs) << 8) | (pst_out(&rs) << 4)
                            | pst_out(&rs);
            rc.factor0[s] = pst_argb(&rs);
            rc.factor1[s] = pst_argb(&rs);
            if (ps2) {                          /* the output biases too */
                if (pst_rand(&rs) % 4u == 0) rc.color_ocw[s] = (rc.color_ocw[s] & ~0x38000u) | 0x08000u;
                if (pst_rand(&rs) % 4u == 0) rc.alpha_ocw[s] = (rc.alpha_ocw[s] & ~0x38000u) | 0x18000u;
            }
        }
        if (pst_rand(&rs) & 1u) {
            rc.final0 = pst_input(&rs, 1) << 24 | pst_input(&rs, 1) << 16
                      | pst_input(&rs, 1) << 8 | pst_input(&rs, 1);
            rc.final1 = pst_input(&rs, 1) << 24 | pst_input(&rs, 1) << 16
                      | pst_input(&rs, 1) << 8 | (pst_rand(&rs) & 0xE0u);
            rc.final_c0 = pst_argb(&rs);
            rc.final_c1 = pst_argb(&rs);
        }
        if (ps2) {
            Nv2aPs2xKey key;
            D3D9Ps2Entry *e;
            memset(&key, 0, sizeof key);
            key.kind[0] = key.kind[1] = NV2A_RCFP_2D;
            key.has_v1 = 1;
            e = d3d9_ps2x_lookup(&rc, &key);
            if (!e) {
                (*refused)++;
                continue;
            }
            ps[0] = e->ps;
            IDirect3DPixelShader9_AddRef(ps[0]);
        } else if (!nv2a_ps11_build(&rc, NV2A_PS11_ALPHA | NV2A_PS11_1_3, 0u, &g)
                   || !nv2a_ps11_compile(&g, &prog)) {
            const char *fail = g.fail ? g.fail : prog.fail;
            static const char *reason[24];
            static int count[24];
            int r;
            (*untranslated)++;
            for (r = 0; r < 24 && reason[r] && reason[r] != fail; r++)
                ;
            if (r < 24) {
                reason[r] = fail;
                count[r]++;
            }
            if (k == n - 1 || *untranslated % 100 == 0)
                for (r = 0; r < 24 && reason[r]; r++)
                    fprintf(stderr, "  [PS-TEST] untranslated: %4d %s\n", count[r], reason[r]);
            continue;
        }
        if (!ps2) {
            for (passes = p = 0; p < prog.passes; p++)
                if (SUCCEEDED(IDirect3DDevice9_CreatePixelShader(
                        s_device, (const DWORD *)prog.pass[p].tok, &ps[p])))
                    passes++;
                else
                    break;
            if (passes < prog.passes) {
                (*refused)++;
                if (shown < verbose) {
                    uint32_t w;
                    shown++;
                    fprintf(stderr, "  [PS-TEST] refused: control %08X c %08X/%08X a %08X/%08X "
                            "final %08X/%08X; tokens:", rc.control, rc.color_icw[0], rc.color_ocw[0],
                            rc.alpha_icw[0], rc.alpha_ocw[0], rc.final0, rc.final1);
                    for (w = 0; w < prog.pass[p].ntok; w++)
                        fprintf(stderr, " %08X", prog.pass[p].tok[w]);
                    fprintf(stderr, "\n");
                }
                while (p--)
                    IDirect3DPixelShader9_Release(ps[p]);
                continue;
            }
        }
        c0 = pst_argb(&rs); c1 = pst_argb(&rs);
        nv2a_rc_unpack(c0, v0);
        nv2a_rc_unpack(c1, v1);
        for (i = 0; i < 4; i++) {
            D3DLOCKED_RECT lr;
            tcol[i] = pst_argb(&rs);
            nv2a_rc_unpack(tcol[i], tc[i]);
            if (SUCCEEDED(IDirect3DTexture9_LockRect(tex[i], 0, &lr, NULL, 0))) {
                *(uint32_t *)lr.pBits = tcol[i];
                IDirect3DTexture9_UnlockRect(tex[i], 0);
            }
        }
        nv2a_rc_eval(&rc, v0, v1, fog, (const float (*)[4])tc, want);
        for (i = 0; i < 6; i++) {
            static const float xy[6][2] = { {0,0}, {4,0}, {4,4}, {0,0}, {4,4}, {0,4} };
            int j;
            q[i].x = xy[i][0]; q[i].y = xy[i][1]; q[i].z = 0.5f; q[i].rhw = 1.0f;
            q[i].c0 = c0; q[i].c1 = c1;
            for (j = 0; j < 4; j++) { q[i].uv[j][0] = 0.5f; q[i].uv[j][1] = 0.5f; }
        }
        d3d9_forget_setup();
        d3d9_set_target(t->render_target, NULL);
        d3d9_set_scissor(NULL);
        d3d9_set_vs(NULL);
        d3d9_set_fvf(D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_SPECULAR | D3DFVF_TEX4);
        nv2a_d3d9_set_render_state(D3DRS_ZENABLE, FALSE);
        nv2a_d3d9_set_render_state(D3DRS_ALPHABLENDENABLE, FALSE);
        nv2a_d3d9_set_render_state(D3DRS_ALPHATESTENABLE, FALSE);
        nv2a_d3d9_set_render_state(D3DRS_CULLMODE, D3DCULL_NONE);
        nv2a_d3d9_set_render_state(D3DRS_COLORWRITEENABLE, 0xF);
        nv2a_d3d9_set_render_state(D3DRS_FOGENABLE, FALSE);
        nv2a_d3d9_set_render_state(D3DRS_STENCILENABLE, FALSE);
        nv2a_d3d9_set_render_state(D3DRS_SPECULARENABLE, FALSE);
        for (i = 0; i < 4; i++) {
            d3d9_project((uint32_t)i, 0);
            d3d9_set_texture((DWORD)i, (IDirect3DBaseTexture9 *)tex[i]);
            d3d9_set_stage((DWORD)i, D3DTSS_TEXCOORDINDEX, (DWORD)i);
            d3d9_set_sampler((DWORD)i, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
            d3d9_set_sampler((DWORD)i, D3DSAMP_MINFILTER, D3DTEXF_POINT);
            d3d9_set_sampler((DWORD)i, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        }
        d3d9_set_ps(ps[0]);
        if (ps2) {
            static const float one[4][2] = { { 1, 1 }, { 1, 1 }, { 1, 1 }, { 1, 1 } };
            float loc[NV2A_RCFP_LOCALS][4];
            nv2a_rcfp_locals(&rc, one, 1, 0u, 0.0f, 0.0f, loc);
            d3d9_set_ps_const((const float (*)[4])loc, NV2A_RCFP_LOCALS);
        }
        d3d9_scene_end();
        IDirect3DDevice9_BeginScene(s_device);
        for (p = 0; p < passes; p++) {
            if (!ps2) {
                float c[8][4];
                memset(c, 0, sizeof c);
                nv2a_ps11_constants(&g, &prog.pass[p], c);
                d3d9_set_ps(ps[p]);
                d3d9_set_ps_const((const float (*)[4])c, 8);
            }
            if (p) {
                nv2a_d3d9_set_render_state(D3DRS_ALPHABLENDENABLE, TRUE);
                nv2a_d3d9_set_render_state(D3DRS_BLENDOP, D3DBLENDOP_ADD);
                nv2a_d3d9_set_render_state(D3DRS_SRCBLEND, D3DBLEND_ONE);
                nv2a_d3d9_set_render_state(D3DRS_DESTBLEND, D3DBLEND_ONE);
                nv2a_d3d9_set_render_state(D3DRS_COLORWRITEENABLE, 7);
            }
            IDirect3DDevice9_DrawPrimitiveUP(s_device, D3DPT_TRIANGLELIST, 2, q, sizeof q[0]);
            s_bound.vb_ok = 0;                  /* it unbinds stream 0 */
        }
        IDirect3DDevice9_EndScene(s_device);
        d3d9_set_ps(NULL);
        for (p = 0; p < passes; p++)
            IDirect3DPixelShader9_Release(ps[p]);
        if (nv2a_d3d9_read_surface(surf.color_va, 1, 1, 1, 1, &px) != 0)
            return -1;
        {
            int got[4] = { (int)((px >> 16) & 0xFF), (int)((px >> 8) & 0xFF), (int)(px & 0xFF),
                           (int)(px >> 24) };
            int ok = 1;
            for (i = 0; i < 4; i++) {
                int w = (int)(want[i] * 255.0f + 0.5f);
                if (got[i] - w > tol || w - got[i] > tol)
                    ok = 0;
            }
            if (!ok) {
                bad++;
                if (shown < verbose) {
                    shown++;
                    fprintf(stderr, "  [PS-TEST] mismatch: control %08X c %08X/%08X a %08X/%08X",
                            rc.control, rc.color_icw[0], rc.color_ocw[0], rc.alpha_icw[0],
                            rc.alpha_ocw[0]);
                    if (stages > 1)
                        fprintf(stderr, " c1 %08X/%08X a1 %08X/%08X", rc.color_icw[1],
                                rc.color_ocw[1], rc.alpha_icw[1], rc.alpha_ocw[1]);
                    fprintf(stderr, " final %08X/%08X: got %02X %02X %02X %02X want %02X %02X "
                            "%02X %02X\n", rc.final0, rc.final1, got[0], got[1], got[2], got[3],
                            (int)(want[0] * 255.0f + 0.5f), (int)(want[1] * 255.0f + 0.5f),
                            (int)(want[2] * 255.0f + 0.5f), (int)(want[3] * 255.0f + 0.5f));
                }
            }
        }
    }
    for (i = 0; i < 4; i++) {
        d3d9_set_texture((DWORD)i, NULL);
        if (tex[i])
            IDirect3DTexture9_Release(tex[i]);
    }
    return bad;
}

int nv2a_d3d9_ps_selftest(int n, uint32_t seed, int verbose, int tol, int *untranslated,
                          int *refused)
{
    return pst_run(0, n, seed, verbose, tol, untranslated, refused);
}

int nv2a_d3d9_ps2x_selftest(int n, uint32_t seed, int verbose, int tol, int *refused)
{
    int untranslated;
    return pst_run(1, n, seed, verbose, tol, &untranslated, refused);
}

#endif /* _WIN32 */
