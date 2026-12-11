/* The D3D11 back end against the CPU executor, image for image.
 *
 * Each scene is a short run of pushbuffer methods, as a title would send
 * them. It is executed twice: once by the CPU path (no back end; the pixels
 * land in guest memory) and once with the D3D11 back end registered (WARP,
 * so no GPU is needed; the pixels are read back from its target). The two
 * images must agree to within a few levels per channel, except for a small
 * share of pixels on triangle edges, where the two rasterisers' fill rules
 * may differ:
 *
 *   - a clear, whole and through a narrowed clip;
 *   - a colour-interpolated triangle through a vertex program;
 *   - a fixed-function transformed triangle, unlit and lit;
 *   - a quad textured from a swizzled texture, modulated by the diffuse;
 *   - depth ordering (the nearer triangle drawn first must stay in front);
 *   - alpha blending over the clear colour.
 *
 * It also checks that the GPU path leaves guest memory alone and that the
 * flip hands the window the frame it rendered.
 *
 * Guest memory is a buffer addressed by the offsets the title would use (the
 * executor treats a DMA offset below the image as a plain address when the
 * image bounds are 0). Synthetic data only. */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "nv2a_gpu_backend.h"
#include "nv2a_d3d11.h"
#include "d3d/d3d8_swizzle.h"

#define MEM_BYTES  0x100000u
#define SURF_VA    0x10000u
#define ZETA_VA    0x20000u
#define TEX_VA     0x40000u
#define VTX_VA     0x50000u
#define W 64
#define H 64
#define PITCH (W * 4)

static uint8_t s_mem[MEM_BYTES];

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_contig_size = 64u << 20;   /* the runtime's contiguous window (kernel.h) */
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
uint32_t xbox_Nv2aFenceWordVa(void) { return 0; }
int nv2a_pb_dma_walk(void) { return 1; }
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
static int s_cpu_presents;
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch)
{
    (void)va; (void)pitch;
    s_cpu_presents++;
}
void xbox_Nv2aFrameCounterFlip(void) {}
int nv2a_pb_scan_in_call(void) { return 0; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
int xbox_Nv2aSwMethodEnabled(void) { return 0; }
int xbox_Nv2aSwMethodRaise(uint32_t subch, uint32_t method, uint32_t param,
                           uint32_t timeout_ms)
{ (void)subch; (void)method; (void)param; (void)timeout_ms; return 0; }
void recomp_snapshot_note_frame(void) {}
unsigned long recomp_snapshot_frames(void) { return 0; }
/* The host sampler (host_sampler.c) marks frames for its profile and logs
 * the pipeline watchdog's stacks; the spin rule (host_time.c): not linked here. */
void host_sampler_mark(uint32_t tag) { (void)tag; }
void host_stacks_log(const char *tag, unsigned long focus_tid, int all)
{ (void)tag; (void)focus_tid; (void)all; }
int xbox_HostSpinAllowed(void) { return 1; }
/* Incidents (recomp_incident.c): off here, no collector runs. */
int xbox_IncidentOn(void) { return 0; }
void xbox_IncidentRegister(void (*fn)(const char *dir, const char *reason)) { (void)fn; }
const char *xbox_Incident(const char *reason) { (void)reason; return NULL; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }
/* No NV2A register model here: the video overlay has nothing to show. */
_Bool nv2a_hook_pvideo_snapshot(uint32_t regs[0x1000 / 4]) { (void)regs; return 0; }
void nv2a_hook_pvideo_consume(unsigned bank) { (void)bank; }
/* The performance overlay (perf_overlay.cpp) is not part of this test. */
struct ID3D11Device;
struct IDXGISwapChain;
int perf_overlay_enabled(void) { return 0; }
void perf_overlay_frame(struct ID3D11Device *dev, struct IDXGISwapChain *chain) { (void)dev; (void)chain; }
void perf_overlay_release_target(void) {}

/* The back end's present: what the window would be handed at the flip. */
static uint32_t s_presented[W * H], s_presented_w, s_presented_h;
void xbox_FramebufferWindowPresentPixels(const uint32_t *argb, uint32_t width,
                                         uint32_t height)
{
    s_presented_w = width;
    s_presented_h = height;
    if (width == W && height == H)
        memcpy(s_presented, argb, sizeof s_presented);
}

/* ---- driving the executor ---------------------------------------------- */
extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void mf(uint32_t method, float f) { m(method, f2u(f)); }
static void put32(uint32_t at, uint32_t v) { memcpy(s_mem + at, &v, 4); }
static void putf(uint32_t at, float f) { memcpy(s_mem + at, &f, 4); }

static int s_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; } } while (0)

/* A 64x64 A8R8G8B8 linear surface with a Z24S8 zeta, no anti-aliasing, and
 * the render state a scene starts from. */
static void surface_setup(void)
{
    m(0x0208, 0x0008u | (2u << 4) | (1u << 8));  /* SET_SURFACE_FORMAT */
    m(0x0200, (uint32_t)W << 16);                /* CLIP_HORIZONTAL */
    m(0x0204, (uint32_t)H << 16);                /* CLIP_VERTICAL */
    m(0x020C, PITCH | (PITCH << 16));            /* SET_SURFACE_PITCH: colour, zeta */
    m(0x0210, SURF_VA);                          /* COLOR_OFFSET */
    m(0x0214, ZETA_VA);                          /* ZETA_OFFSET */
    m(0x0304, 0);                                /* blend off */
    m(0x030C, 0);                                /* depth test off */
    m(0x035C, 0);                                /* depth writes off */
    m(0x0300, 0);                                /* alpha test off */
    m(0x0314, 0);                                /* lighting off */
    m(0x1B0C, 0);                                /* stage 0 disabled */
    m(0x1B00, 0);                                /* stage 0 offset */
    {
        uint32_t a;
        for (a = 0; a < 16; a++)
            m(0x1760 + 4 * a, 2);                /* every array off: size 0 */
    }
}

static void clear(uint32_t argb, uint32_t flags)
{
    m(0x1D90, argb);                             /* SET_COLOR_CLEAR_VALUE */
    m(0x1D8C, 0xFFFFFF00u);                      /* ZSTENCIL_CLEAR_VALUE: far, 0 */
    m(0x1D94, flags);                            /* CLEAR_SURFACE */
}

/* Fixed-function transform: viewport scale for a 64x64 surface, y down,
 * depth scaled to the Z24 range as Xbox D3D does. */
static void ffp_setup(void)
{
    const float M[16] = { 32, 0, 0, 32,
                          0, -32, 0, 32,
                          0, 0, 16777215.0f, 0,
                          0, 0, 0, 1 };
    const float zero[4] = { 0, 0, 0, 0 };
    uint32_t i;

    for (i = 0; i < 16; i++)
        mf(0x0680 + 4 * i, M[i]);
    m(0x1EA4, 59);                               /* c[59]: viewport offset */
    for (i = 0; i < 4; i++)
        mf(0x0B80 + 4 * i, zero[i]);
    m(0x1E94, 0);                                /* TRANSFORM_EXECUTION_MODE: fixed */
}

/* Vertex arrays: float3 position at VTX_VA, D3DCOLOR at +0x1000, float3
 * normal at +0x2000, float2 texcoord at +0x3000. */
static void vertex(uint32_t i, float x, float y, float z, uint32_t argb,
                   float u, float v)
{
    putf(VTX_VA + 12 * i, x); putf(VTX_VA + 12 * i + 4, y); putf(VTX_VA + 12 * i + 8, z);
    put32(VTX_VA + 0x1000 + 4 * i, argb);
    putf(VTX_VA + 0x2000 + 12 * i, 0); putf(VTX_VA + 0x2004 + 12 * i, 0);
    putf(VTX_VA + 0x2008 + 12 * i, 1);
    putf(VTX_VA + 0x3000 + 8 * i, u); putf(VTX_VA + 0x3004 + 8 * i, v);
}

static void arrays(int normals, int uvs)
{
    m(0x1720, VTX_VA);          m(0x1760, 2 | (3 << 4) | (12 << 8));   /* v0: float3 */
    m(0x172C, VTX_VA + 0x1000); m(0x176C, 0 | (4 << 4) | (4 << 8));    /* v3: D3DCOLOR */
    if (normals) {
        m(0x1728, VTX_VA + 0x2000); m(0x1768, 2 | (3 << 4) | (12 << 8)); /* v2 */
    }
    if (uvs) {
        m(0x1744, VTX_VA + 0x3000); m(0x1784, 2 | (2 << 4) | (8 << 8)); /* v9 */
    }
}

static void draw(uint32_t prim, uint32_t first, uint32_t count)
{
    m(0x17FC, prim);                             /* BEGIN_END */
    m(0x1810, first | ((count - 1) << 24));      /* DRAW_ARRAYS */
    m(0x17FC, 0);
}

/* One vertex-program instruction, in the interpreter's field layout. A
 * source is (mux, temp); mux 1 temp, 2 input, 3 constant; swizzle xyzw. */
static void program_ins(uint32_t slot, uint32_t mac, uint32_t cidx, uint32_t vidx,
                        uint32_t amux, uint32_t areg, uint32_t bmux, uint32_t breg,
                        uint32_t cmux, uint32_t creg, uint32_t mac_mask, uint32_t tdst,
                        uint32_t omask, uint32_t oaddr, int final)
{
    const uint32_t swz = 0x1B;                   /* x y z w */
    uint32_t w[4];

    w[0] = 0;
    w[1] = (mac << 21) | (cidx << 13) | (vidx << 9) | swz;
    w[2] = (areg << 28) | (amux << 26) | (swz << 17) | (breg << 13) | (bmux << 11)
         | (swz << 2) | (creg >> 2);
    w[3] = ((creg & 3) << 30) | (cmux << 28) | (mac_mask << 24) | (tdst << 20)
         | (omask << 12) | ((omask ? 1u : 0u) << 11) | (oaddr << 3) | (final ? 1u : 0u);
    m(0x1E9C, slot);                             /* _PROGRAM_LOAD */
    m(0x0B00, w[0]); m(0x0B04, w[1]); m(0x0B08, w[2]); m(0x0B0C, w[3]);
}

static void constant(uint32_t index, float x, float y, float z, float w)
{
    m(0x1EA4, index);                            /* _CONSTANT_LOAD */
    mf(0x0B80, x); mf(0x0B84, y); mf(0x0B88, z); mf(0x0B8C, w);
}

/* ---- scenes -------------------------------------------------------------- */

static void scene_clear(void)
{
    surface_setup();
    clear(0xFF336699u, 0xF3);
    /* A narrowed clip clears only its own rectangle. */
    m(0x0200, 16u | (32u << 16));
    m(0x0204, 8u | (24u << 16));
    clear(0xFFC08040u, 0xF0);
    m(0x0200, (uint32_t)W << 16);
    m(0x0204, (uint32_t)H << 16);
}

static void scene_program(void)
{
    surface_setup();
    clear(0xFF101010u, 0xF3);
    /* R0 = v0 * c[0]; oPos = R0 + c[1]; oD0 = v3. Positions in [-1, 1]
     * become surface pixels with w = 1, which is what Xbox D3D's epilogue
     * produces. */
    program_ins(0, 2, 0, 0, 2, 0, 3, 0, 0, 0, 0xF, 0, 0, 0, 0);    /* mul R0, v0, c0 */
    program_ins(1, 3, 1, 0, 1, 0, 0, 0, 3, 0, 0, 0, 0xF, 0, 0);    /* add oPos, R0, c1 */
    program_ins(2, 1, 0, 3, 2, 0, 0, 0, 0, 0, 0, 0, 0xF, 3, 1);    /* mov oD0, v3; FINAL */
    m(0x1EA0, 0);                                /* _PROGRAM_START */
    constant(0, 32, -32, 1, 1);
    constant(1, 32, 32, 0, 0);
    constant(59, 0, 0, 0, 0);
    m(0x1E94, 2);                                /* program */
    vertex(0, -0.8f, -0.7f, 0, 0xFFFF0000u, 0, 0);
    vertex(1,  0.9f, -0.5f, 0, 0xFF00FF00u, 0, 0);
    vertex(2, -0.1f,  0.85f, 0, 0xFF0000FFu, 0, 0);
    arrays(0, 0);
    draw(5, 0, 3);
    m(0x1E94, 0);
}

static void scene_ffp(void)
{
    surface_setup();
    clear(0xFF000000u, 0xF3);
    ffp_setup();
    vertex(0, -0.9f,  0.9f, 0.5f, 0xFFFFFF00u, 0, 0);
    vertex(1,  0.7f,  0.6f, 0.5f, 0xFF00FFFFu, 0, 0);
    vertex(2, -0.3f, -0.8f, 0.5f, 0xFFFF00FFu, 0, 0);
    arrays(0, 0);
    draw(5, 0, 3);
}

/* The lighting the ffp_backend test checks by hand, here as an image: light 0
 * infinite (diffuse r 0.5, along +z), light 1 local (diffuse g 0.8) with
 * quadratic attenuation, scene ambient r 0.1, material alpha 1. */
static void scene_ffp_lit(void)
{
    const float I[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    uint32_t i;

    surface_setup();
    clear(0xFF000000u, 0xF3);
    ffp_setup();
    for (i = 0; i < 16; i++)
        mf(0x0480 + 4 * i, I[i]);               /* model-view */
    m(0x0314, 1);                                /* SET_LIGHTING_ENABLE */
    m(0x03BC, 1 | (2u << 2));
    mf(0x1000 + 0x0C, 0.5f);
    mf(0x1000 + 0x34 + 8, 1.0f);
    mf(0x1080 + 0x0C + 4, 0.8f);
    mf(0x1080 + 0x24, 10.0f);
    mf(0x1080 + 0x5C, -1.0f); mf(0x1080 + 0x60, -1.0f); mf(0x1080 + 0x64, 2.0f);
    mf(0x1080 + 0x68, 1.0f);
    mf(0x1080 + 0x6C, 0.0f);
    mf(0x1080 + 0x70, 0.25f);
    mf(0x0A10, 0.1f);
    mf(0x03B4, 1.0f);
    vertex(0, -1.0f, -1.0f, 0.5f, 0xFFFFFFFFu, 0, 0);
    vertex(1,  1.0f, -1.0f, 0.5f, 0xFFFFFFFFu, 0, 0);
    vertex(2,  0.0f,  1.0f, 0.5f, 0xFFFFFFFFu, 0, 0);
    arrays(1, 0);
    draw(5, 0, 3);
    m(0x0314, 0);
    m(0x03BC, 0);
}

/* An 8x8 A8R8G8B8 texture, swizzled (format 0x06), point-sampled and
 * clamped, on a quad covering 8..56 in both axes, modulated by a tint. */
static void scene_texture(void)
{
    uint32_t lin[64], x, y;

    surface_setup();
    clear(0xFF202020u, 0xF3);
    ffp_setup();
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++)
            lin[y * 8 + x] = 0xFF000000u | ((x * 32u) << 16) | ((y * 32u) << 8)
                           | (((x ^ y) & 1) ? 0xFFu : 0x40u);
    xbox_swizzle_rect(s_mem + TEX_VA, lin, 8, 8, 4);
    m(0x1B00, TEX_VA);                                       /* OFFSET */
    m(0x1B04, (0x06u << 8) | (1u << 16) | (3u << 20) | (3u << 24) | (2u << 4));
    m(0x1B08, 3u | (3u << 8) | (3u << 16));                  /* clamp */
    m(0x1B0C, 0x40000000u);                                  /* CONTROL0: enable */
    m(0x1B14, (1u << 16) | (1u << 24));                      /* point MIN/MAG */
    vertex(0, -0.75f,  0.75f, 0.5f, 0xFFFFC0FFu, 0, 0);
    vertex(1,  0.75f,  0.75f, 0.5f, 0xFFFFC0FFu, 1, 0);
    vertex(2,  0.75f, -0.75f, 0.5f, 0xFFFFC0FFu, 1, 1);
    vertex(3, -0.75f, -0.75f, 0.5f, 0xFFFFC0FFu, 0, 1);
    arrays(0, 1);
    draw(8, 0, 4);                                           /* QUADS */
    m(0x1B0C, 0);
    m(0x1B00, 0);
}

/* A vertex program whose oPos carries a real clip w (1, 2 and 4), as Xbox
 * D3D's epilogue leaves it: screen x, y, z and the clip-space w. Texture
 * coordinates must be interpolated perspective-correctly on both paths,
 * here through a wrapped texture. */
static void scene_perspective(void)
{
    uint32_t i;

    scene_texture();                             /* surface, texture, clear */
    m(0x1B08, 1u | (1u << 8) | (1u << 16));      /* wrap */
    m(0x1B0C, 0x40000000u);
    m(0x1B00, TEX_VA);
    program_ins(0, 1, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0xF, 0, 0);    /* mov oPos, v0 */
    program_ins(1, 1, 0, 3, 2, 0, 0, 0, 0, 0, 0, 0, 0xF, 3, 0);    /* mov oD0, v3 */
    program_ins(2, 1, 0, 9, 2, 0, 0, 0, 0, 0, 0, 0, 0xF, 9, 1);    /* mov oT0, v9; FINAL */
    m(0x1EA0, 0);
    m(0x1E94, 2);
    {
        static const float p[3][4] = { { 2, 3, 0, 1 }, { 62, 10, 0, 2 }, { 20, 61, 0, 4 } };
        static const float uv[3][2] = { { 0, 0 }, { 2, 0 }, { 0, 2 } };
        for (i = 0; i < 3; i++) {
            uint32_t k;
            for (k = 0; k < 4; k++)
                putf(VTX_VA + 0x4000 + 16 * i + 4 * k, p[i][k]);
            put32(VTX_VA + 0x1000 + 4 * i, 0xFFFFFFFFu);
            putf(VTX_VA + 0x3000 + 8 * i, uv[i][0]);
            putf(VTX_VA + 0x3004 + 8 * i, uv[i][1]);
        }
    }
    m(0x1720, VTX_VA + 0x4000); m(0x1760, 2 | (4 << 4) | (16 << 8));  /* v0: float4 */
    m(0x172C, VTX_VA + 0x1000); m(0x176C, 0 | (4 << 4) | (4 << 8));   /* v3 */
    m(0x1744, VTX_VA + 0x3000); m(0x1784, 2 | (2 << 4) | (8 << 8));   /* v9 */
    draw(5, 0, 3);
    m(0x1E94, 0);
    m(0x1B0C, 0);
    m(0x1B00, 0);
}

/* The nearer triangle first, the farther one over it: only a working depth
 * test keeps the near one in front. */
static void scene_depth(void)
{
    surface_setup();
    clear(0xFF000000u, 0xF3);
    ffp_setup();
    m(0x030C, 1);                                /* DEPTH_TEST_ENABLE */
    m(0x0354, 0x201);                            /* DEPTH_FUNC: LESS */
    m(0x035C, 1);                                /* DEPTH_MASK */
    vertex(0, -0.6f,  0.6f, 0.25f, 0xFFFF0000u, 0, 0);       /* near, red */
    vertex(1,  0.6f,  0.6f, 0.25f, 0xFFFF0000u, 0, 0);
    vertex(2,  0.0f, -0.6f, 0.25f, 0xFFFF0000u, 0, 0);
    vertex(3, -1.0f,  1.0f, 0.75f, 0xFF0000FFu, 0, 0);       /* far, blue */
    vertex(4,  1.0f,  1.0f, 0.75f, 0xFF0000FFu, 0, 0);
    vertex(5,  0.0f, -1.0f, 0.75f, 0xFF0000FFu, 0, 0);
    arrays(0, 0);
    draw(5, 0, 6);
    m(0x030C, 0);
    m(0x035C, 0);
}

/* Two triangles whose order by z and by w disagree: red is nearer by z (0.25
 * of the range) but farther by w (1000), blue farther by z (0.75) but nearer
 * by w (100). Drawn red then blue with LESS. A z-buffer keeps red; a w-buffer
 * (SET_CONTROL0 Z_PERSPECTIVE, D3D's D3DZB_USEW) keeps blue. Only w moves
 * between the draws: x and y are surface units at any w. */
static void wbuffer_draws(uint32_t control0)
{
    surface_setup();
    clear(0xFF000000u, 0xF3);
    m(0x0290, control0);                         /* SET_CONTROL0 */
    mf(0x0394, 0.0f);                            /* SET_CLIP_MIN */
    mf(0x0398, 16777215.0f);                     /* SET_CLIP_MAX */
    m(0x030C, 1);                                /* DEPTH_TEST_ENABLE */
    m(0x0354, 0x201);                            /* DEPTH_FUNC: LESS */
    m(0x035C, 1);                                /* DEPTH_MASK */
    /* R0 = v0 * c0; oPos = R0 + c1; oD0 = v3. z in Z24 units, w = c0.w. */
    program_ins(0, 2, 0, 0, 2, 0, 3, 0, 0, 0, 0xF, 0, 0, 0, 0);
    program_ins(1, 3, 1, 0, 1, 0, 0, 0, 3, 0, 0, 0, 0xF, 0, 0);
    program_ins(2, 1, 0, 3, 2, 0, 0, 0, 0, 0, 0, 0, 0xF, 3, 1);
    m(0x1EA0, 0);
    constant(1, 32, 32, 0, 0);
    constant(59, 0, 0, 0, 0);
    m(0x1E94, 2);
    vertex(0, -0.8f,  0.8f, 0.25f, 0xFFFF0000u, 0, 0);
    vertex(1,  0.8f,  0.8f, 0.25f, 0xFFFF0000u, 0, 0);
    vertex(2,  0.0f, -0.8f, 0.25f, 0xFFFF0000u, 0, 0);
    vertex(3, -0.8f,  0.8f, 0.75f, 0xFF0000FFu, 0, 0);
    vertex(4,  0.8f,  0.8f, 0.75f, 0xFF0000FFu, 0, 0);
    vertex(5,  0.0f, -0.8f, 0.75f, 0xFF0000FFu, 0, 0);
    arrays(0, 0);
    constant(0, 32, -32, 16777215.0f, 1000.0f);
    draw(5, 0, 3);
    constant(0, 32, -32, 16777215.0f, 100.0f);
    draw(5, 3, 3);
    m(0x1E94, 0);
    m(0x030C, 0);
    m(0x035C, 0);
    m(0x0290, 0x00100001u);
}

static void scene_blend(void)
{
    surface_setup();
    clear(0xFF2040C0u, 0xF3);
    ffp_setup();
    m(0x0304, 1);                                /* BLEND_ENABLE */
    m(0x0344, 0x302);                            /* SRC_ALPHA */
    m(0x0348, 0x303);                            /* ONE_MINUS_SRC_ALPHA */
    m(0x0350, 0x8006);                           /* FUNC_ADD */
    /* One triangle: the CPU rasteriser's edges are inclusive, so the pixels
     * on an edge two triangles share are blended twice there (the GPU blends
     * them once), and a comparison of blending should not be about that. */
    vertex(0, -0.8f,  0.8f, 0.5f, 0x80FFFF00u, 0, 0);
    vertex(1,  0.8f,  0.8f, 0.5f, 0x40FF0000u, 0, 0);
    vertex(2,  0.0f, -0.8f, 0.5f, 0xC000FF00u, 0, 0);
    arrays(0, 0);
    draw(7, 0, 3);                               /* TRIANGLE_FAN */
    m(0x0304, 0);
}

/* ---- comparing ----------------------------------------------------------- */

static uint32_t s_cpu[W * H], s_gpu[W * H];

static void read_guest(uint32_t *out)
{
    uint32_t y;
    for (y = 0; y < H; y++)
        memcpy(out + y * W, s_mem + SURF_VA + y * PITCH, W * 4);
}

static void fill_guest(uint32_t v)
{
    uint32_t i;
    for (i = 0; i < W * H; i++)
        put32(SURF_VA + 4 * i, v);
}

/* Up to `tol` levels per channel everywhere but a share `edge_share` of the
 * pixels (triangle edges). */
static void compare(const char *name, int tol, double edge_share)
{
    uint32_t i, bad = 0;
    int maxd = 0;

    for (i = 0; i < W * H; i++) {
        int c, d = 0;
        for (c = 0; c < 32; c += 8) {
            int dc = abs((int)((s_cpu[i] >> c) & 0xFF) - (int)((s_gpu[i] >> c) & 0xFF));
            if (dc > d) d = dc;
        }
        if (d > maxd) maxd = d;
        if (d > tol) bad++;
    }
    {
        /* How much the scene drew at all (pixels other than the clear colour
         * in the corner), so that agreement on an empty image cannot pass. */
        uint32_t drawn = 0;
        for (i = 0; i < W * H; i++)
            if (s_cpu[i] != s_cpu[0]) drawn++;
        if (!drawn) {
            printf("FAIL %s: the CPU path drew nothing\n", name);
            s_fail = 1;
        }
        printf("RESULT %-16s %4u drawn, ", name, drawn);
    }
    printf("%4u of %u pixels differ by more than %d (max %d)%s\n",
           bad, W * H, tol, maxd,
           bad <= (uint32_t)(edge_share * W * H) ? "" : "  <-- FAIL");
    if (bad > (uint32_t)(edge_share * W * H)) {
        s_fail = 1;
        for (i = 0; i < W * H && bad; i++) {
            static int shown;
            if (s_cpu[i] != s_gpu[i] && shown++ < 6)
                printf("  pixel (%u,%u): cpu %08X gpu %08X\n", i % W, i / W,
                       s_cpu[i], s_gpu[i]);
        }
    }
}

static void run(const char *name, void (*scene)(void), int tol, double edge_share)
{
    uint32_t i, untouched = 1;

    nv2a_gpu_backend_register(NULL);
    fill_guest(0xFF00FF00u);
    scene();
    read_guest(s_cpu);

    nv2a_gpu_backend_register(nv2a_d3d11_backend());
    fill_guest(0xFFFF00FFu);
    scene();
    if (!nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, s_gpu)) {
        printf("FAIL %s: no D3D11 target for the surface\n", name);
        s_fail = 1;
    }
    /* The GPU path renders into its own target and leaves guest memory
     * alone (writing the frame back is phase C). */
    for (i = 0; i < W * H; i++) {
        uint32_t v;
        memcpy(&v, s_mem + SURF_VA + 4 * i, 4);
        if (v != 0xFFFF00FFu) untouched = 0;
    }
    CHECK(untouched);
    compare(name, tol, edge_share);
    nv2a_gpu_backend_register(NULL);
}

/* The centre pixel of the w-buffer scene, drawn on the GPU only: the CPU
 * rasteriser does not model the w-buffer. */
static uint32_t wbuffer_centre(uint32_t control0)
{
    nv2a_gpu_backend_register(nv2a_d3d11_backend());
    fill_guest(0xFFFF00FFu);
    wbuffer_draws(control0);
    if (!nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, s_gpu))
        return 0;
    return s_gpu[(H / 2) * W + W / 2] & 0x00FFFFFFu;
}

/* Runtime services the executor and back end reach (guest memory window,
 * the frame sampler, the PGRAPH trap): not linked here. */
ptrdiff_t g_xbox_mem_offset;     /* set from xbox_GetMemoryOffset in main */
void host_sampler_frame(double ms) { (void)ms; }
int xbox_Nv2aPgraphRaise(uint32_t trapped_addr, uint32_t data)
{ (void)trapped_addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }

int main(void)
{
    g_xbox_mem_offset = xbox_GetMemoryOffset();
    uint32_t draws, dropped, programs;

    if (!nv2a_d3d11_init(1)) {
        printf("FAIL: no WARP device\n");
        return 1;
    }
    {
        /* The CPU path's scenes must actually draw, or agreement proves
         * nothing: the program triangle's centre is not the clear colour. */
        nv2a_gpu_backend_register(NULL);
        scene_program();
        read_guest(s_cpu);
        CHECK(s_cpu[32 * W + 32] != 0xFF101010u);
    }

    run("clear", scene_clear, 0, 0.0);
    run("vertex-program", scene_program, 4, 0.01);
    run("fixed-function", scene_ffp, 4, 0.01);
    run("ffp-lit", scene_ffp_lit, 4, 0.01);
    run("texture-swz", scene_texture, 4, 0.01);
    run("perspective", scene_perspective, 4, 0.01);
    run("depth", scene_depth, 4, 0.01);
    /* The depth scene's centre must be the near (red) triangle on both. */
    CHECK((s_cpu[32 * W + 32] & 0x00FFFFFFu) == 0x00FF0000u);
    CHECK((s_gpu[32 * W + 32] & 0x00FFFFFFu) == 0x00FF0000u);
    {
        /* z-buffer: red (nearer by z) stays; w-buffer: blue (nearer by w). */
        uint32_t zb = wbuffer_centre(0x00100001u), wb = wbuffer_centre(0x00110001u);
        printf("RESULT w-buffer: centre %06X with z, %06X with w\n", zb, wb);
        CHECK(zb == 0x00FF0000u);
        CHECK(wb == 0x000000FFu);
    }
    run("blend", scene_blend, 4, 0.01);

    /* The flip presents the finished frame, read from the D3D11 target, and
     * the guest-memory present is not used. The read does not wait for the
     * GPU, so the frame reaches the window a few flips later. */
    {
        int cpu_presents = s_cpu_presents, k;
        nv2a_gpu_backend_register(nv2a_d3d11_backend());
        scene_depth();
        s_presented_w = 0;
        for (k = 0; k < 50 && !s_presented_w; k++) {
            m(0x0130, 0);                        /* FLIP_STALL */
            if (!s_presented_w)
                Sleep(5);
        }
        CHECK(s_presented_w == W && s_presented_h == H);
        CHECK((s_presented[32 * W + 32] & 0x00FFFFFFu) == 0x00FF0000u);
        CHECK(s_cpu_presents == cpu_presents);
        nv2a_gpu_backend_register(NULL);
    }

    /* A two-slice DXT5 volume (8x8x2): each block of slice 0 is followed by
     * the same block of slice 1. Slice 0 is red, slice 1 blue; read as one
     * 2D image they would alternate block by block. */
    {
        static uint32_t px[8 * 8 * 2];
        Nv2aGpuTexture vt;
        uint32_t b, i;
        for (b = 0; b < 8; b++) {
            uint8_t blk[16] = { 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
            uint16_t c = (b & 1) ? 0x001F : 0xF800;     /* odd blocks: slice 1 */
            memcpy(blk + 8, &c, 2);
            memcpy(blk + 10, &c, 2);
            memcpy(s_mem + TEX_VA + b * 16, blk, 16);
        }
        memset(&vt, 0, sizeof vt);
        vt.valid = 1; vt.offset = TEX_VA; vt.width = vt.height = 8; vt.depth = 2;
        vt.color = 0x0F; vt.levels = 1; vt.normalized = 1;
        CHECK(nv2a_gpu_decode_texture(&vt, px));
        for (i = 0; i < 64; i++) {
            CHECK((px[i] & 0x00FFFFFFu) == 0x00FF0000u);
            CHECK((px[64 + i] & 0x00FFFFFFu) == 0x000000FFu);
        }
        printf("RESULT volume-dxt5: slices decoded apart\n");
    }

    /* A swizzled A8R8G8B8 volume (8x4x4, three-dimensional Morton order) and
     * the faces of a swizzled 8x8 cube: decoded a row at a time, every texel
     * where the 3D and 2D swizzle say it lives. */
    {
        static uint32_t px[8 * 4 * 4];
        Nv2aGpuTexture vt;
        uint32_t x, y, z, f, bad = 0, *src = (uint32_t *)(s_mem + TEX_VA);
        for (x = 0; x < 8 * 4 * 4; x++)
            src[x] = 0xFF000000u | (x * 2654435761u >> 8);
        memset(&vt, 0, sizeof vt);
        vt.valid = 1; vt.offset = TEX_VA; vt.width = 8; vt.height = 4; vt.depth = 4;
        vt.color = 0x06; vt.levels = 1; vt.normalized = 1;
        CHECK(nv2a_gpu_decode_texture(&vt, px));
        for (z = 0; z < 4; z++)
            for (y = 0; y < 4; y++)
                for (x = 0; x < 8; x++)
                    bad += px[(z * 4 + y) * 8 + x] != src[xbox_swizzle_offset_3d(x, y, z, 8, 4, 4)];
        CHECK(bad == 0);
        memset(&vt, 0, sizeof vt);
        vt.valid = 1; vt.offset = TEX_VA; vt.width = vt.height = 8; vt.depth = 1;
        vt.color = 0x06; vt.levels = 1; vt.cube = 1; vt.normalized = 1;
        for (f = 0; f < 2; f++) {
            uint32_t base = f * nv2a_gpu_texture_face_stride(&vt) / 4;
            CHECK(nv2a_gpu_decode_texture_face(&vt, f, px));
            for (y = 0; y < 8; y++)
                for (x = 0; x < 8; x++)
                    bad += px[y * 8 + x] != src[base + swizzle_offset(x, y, 8, 8)];
        }
        CHECK(bad == 0);
        printf("RESULT volume-cube-swizzled: %u texels misplaced\n", bad);
    }

    /* Mip levels follow level 0: an 8x8 DXT1 (four red blocks) whose 4x4
     * level 1 (one green block) starts right after them. */
    {
        static uint32_t px[8 * 8];
        Nv2aGpuTexture mt;
        uint32_t b, i;
        for (b = 0; b < 5; b++) {
            uint8_t blk[8] = { 0 };
            uint16_t c = b < 4 ? 0xF800 : 0x07E0;
            memcpy(blk, &c, 2);
            memcpy(blk + 2, &c, 2);
            memcpy(s_mem + TEX_VA + b * 8, blk, 8);
        }
        memset(&mt, 0, sizeof mt);
        mt.valid = 1; mt.offset = TEX_VA; mt.width = mt.height = 8; mt.depth = 1;
        mt.color = 0x0C; mt.levels = 2; mt.normalized = 1;
        CHECK(nv2a_gpu_decode_texture_level(&mt, 0, px));
        CHECK((px[63] & 0x00FFFFFFu) == 0x00FF0000u);
        CHECK(nv2a_gpu_decode_texture_level(&mt, 1, px));
        for (i = 0; i < 16; i++)
            CHECK((px[i] & 0x00FFFFFFu) == 0x0000FF00u);
        CHECK(!nv2a_gpu_decode_texture_level(&mt, 2, px));
        printf("RESULT mip-levels: level 1 read after level 0\n");
    }

    /* The register combiners on the GPU against the CPU path's evaluator,
     * over random configurations of every stage and the final combiner. */
    {
        int bad = nv2a_d3d11_rc_selftest(2000, 12345u, 8);
        printf("RESULT combiners: %d of 2000 random configurations differ\n", bad);
        CHECK(bad == 0);
    }

    /* A DXT5 volume of six slices (a group of four, then one of two) with
     * random blocks, uploaded as BC the way draws do: every texel of every
     * slice as the CPU path decodes the volume. */
    {
        static uint32_t ref[8 * 8 * 6];
        Nv2aGpuTexture vt;
        uint32_t i, s = 12345u;
        int bad;
        for (i = 0; i < 2 * 2 * 6 * 16; i++) {
            s = s * 1664525u + 1013904223u;
            s_mem[TEX_VA + i] = (uint8_t)(s >> 24);
        }
        memset(&vt, 0, sizeof vt);
        vt.valid = 1; vt.offset = TEX_VA; vt.width = vt.height = 8; vt.depth = 6;
        vt.color = 0x0F; vt.levels = 1; vt.normalized = 1;
        CHECK(nv2a_gpu_decode_texture(&vt, ref));
        bad = nv2a_d3d11_bc_volume_selftest(&vt, ref);
        printf("RESULT volume-bc: %d texels differ from the CPU decode\n", bad);
        CHECK(bad == 0);
    }

    /* Vertex attributes as stored, decoded by the vertex shader: every format,
     * size and alignment against the CPU path's decoder. */
    {
        int bad = nv2a_d3d11_attr_selftest(777u, 8);
        printf("RESULT vertex-formats: %d vertices differ\n", bad);
        CHECK(bad == 0);
    }

    nv2a_d3d11_stats(&draws, &dropped, &programs);
    printf("RESULT d3d11 stats: %u draws, %u dropped, %u programs compiled\n",
           draws, dropped, programs);
    CHECK(dropped == 0 && programs >= 1);
    nv2a_d3d11_shutdown();

    if (!s_fail)
        printf("nv2a D3D11 back end matches the CPU executor: ok\n");
    return s_fail;
}
