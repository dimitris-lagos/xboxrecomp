/* Scenes sent through the pushbuffer executor, and the comparison of what the
 * CPU path and a GPU back end draw of them: shared by the back ends' tests
 * (nv2a_gpu_d3d11, nv2a_gpu_vk). Included once, by the test's only source. */
#ifndef NV2A_GPU_SCENES_H
#define NV2A_GPU_SCENES_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "nv2a_gpu_backend.h"
#include "d3d/d3d8_swizzle.h"

#ifndef MEM_BYTES                        /* a test may need more */
#define MEM_BYTES  0x100000u
#endif
#define SURF_VA    0x10000u
#define ZETA_VA    0x20000u
#define TEX_VA     0x40000u
#define VTX_VA     0x50000u
#define RTT_VA     0x60000u
#define W 64
#define H 64
#define PITCH (W * 4)

static __declspec(align(4096)) uint8_t s_mem[MEM_BYTES];    /* whole pages: guest_dirty.h */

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

/* A clear of some colour channels leaves the others: alpha with depth and
 * stencil, then red and green, each in its own rectangle; and what is drawn
 * after them has its own state again. */
static void scene_clear_channels(void)
{
    surface_setup();
    clear(0xFF336699u, 0xF3);
    m(0x0200, 4u | (40u << 16));
    m(0x0204, 8u | (24u << 16));
    clear(0x40C08020u, 0x83);
    m(0x0200, 24u | (32u << 16));
    m(0x0204, 20u | (36u << 16));
    clear(0x80E010FFu, 0x30);
    m(0x0200, (uint32_t)W << 16);
    m(0x0204, (uint32_t)H << 16);
    ffp_setup();
    vertex(0, -0.9f, -0.5f, 0.5f, 0xFFFFFF00u, 0, 0);
    vertex(1, -0.2f, -0.5f, 0.5f, 0xFF00FFFFu, 0, 0);
    vertex(2, -0.5f, -0.9f, 0.5f, 0xFFFF00FFu, 0, 0);
    arrays(0, 0);
    draw(5, 0, 3);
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

/* Two programs loaded side by side; between the draws only PROGRAM_START
 * changes. A back end that knows a program by its words alone draws the second
 * triangle in the first one's colours. */
static void scene_program_starts(void)
{
    uint32_t p;

    surface_setup();
    clear(0xFF101010u, 0xF3);
    for (p = 0; p < 6; p += 3) {
        program_ins(p, 2, 0, 0, 2, 0, 3, 0, 0, 0, 0xF, 0, 0, 0, 0);       /* mul R0, v0, c0 */
        program_ins(p + 1, 3, 1, 0, 1, 0, 0, 0, 3, 0, 0, 0, 0xF, 0, 0);   /* add oPos, R0, c1 */
    }
    program_ins(2, 1, 0, 3, 2, 0, 0, 0, 0, 0, 0, 0, 0xF, 3, 1);           /* mov oD0, v3; FINAL */
    program_ins(5, 1, 2, 0, 3, 0, 0, 0, 0, 0, 0, 0, 0xF, 3, 1);           /* mov oD0, c2; FINAL */
    constant(0, 32, -32, 1, 1);
    constant(1, 32, 32, 0, 0);
    constant(2, 0.25f, 1.0f, 0.5f, 1.0f);
    constant(59, 0, 0, 0, 0);
    m(0x1E94, 2);
    vertex(0, -0.9f, -0.7f, 0, 0xFFFF0000u, 0, 0);
    vertex(1, -0.1f, -0.5f, 0, 0xFFFF0000u, 0, 0);
    vertex(2, -0.5f,  0.8f, 0, 0xFFFF0000u, 0, 0);
    vertex(3,  0.1f, -0.7f, 0, 0xFFFF0000u, 0, 0);
    vertex(4,  0.9f, -0.5f, 0, 0xFFFF0000u, 0, 0);
    vertex(5,  0.5f,  0.8f, 0, 0xFFFF0000u, 0, 0);
    arrays(0, 0);
    m(0x1EA0, 0);
    draw(5, 0, 3);
    m(0x1EA0, 3);
    draw(5, 3, 3);
    m(0x1EA0, 0);
    m(0x1E94, 0);
}

/* The title writes over the arrays of a draw it has just sent and draws from them again,
 * as with a dynamic vertex buffer, and once more from others that stay. A back end that
 * keeps guest memory on the card has to have both contents in one frame. Strips, a fan
 * and a list that does not start at the arrays' first vertex. */
static void quad(uint32_t i, float x, float y, uint32_t argb)
{
    vertex(i, x, y, 0.5f, argb, 0, 0);
    vertex(i + 1, x + 0.8f, y, 0.5f, argb, 0, 0);
    vertex(i + 2, x, y - 0.71f, 0.5f, argb, 0, 0);
    vertex(i + 3, x + 0.8f, y - 0.71f, 0.5f, argb, 0, 0);
}

static void scene_rewritten_arrays(void)
{
    surface_setup();
    clear(0xFF000000u, 0xF3);
    ffp_setup();
    arrays(0, 0);
    quad(8, -0.9f, -0.1f, 0xFF4080FFu);
    quad(0, -0.9f, 0.9f, 0xFFFF0000u);
    draw(6, 0, 4);
    quad(0, 0.1f, 0.9f, 0xFF00FF00u);
    draw(6, 0, 4);
    draw(5, 8, 3);
    quad(0, 0.1f, -0.1f, 0xFFFFFF00u);
    draw(7, 0, 3);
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
    m(0x1B04, (0x06u << 8) | (1u << 16) | (3u << 20) | (3u << 24) | (2u << 4) | 8u);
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

/* One register combiner stage: diffuse times the texture of `stage`, colour
 * and alpha, that stage read as `mode` (SET_SHADER_STAGE_PROGRAM). */
static void combiner_modulate(uint32_t stage, uint32_t mode)
{
    m(0x1E60, 1);                                /* COMBINER_CONTROL: one stage */
    m(0x1E70, mode << (5 * stage));
    m(0x0AC0, 0x04000000u | (8 + stage) << 16);  /* rgb: diffuse * texture */
    m(0x0260, 0x14100000u | (8 + stage) << 16);  /* alpha: likewise */
    m(0x1E40, 0x00000C00u);                      /* sum to r0 */
    m(0x0AA0, 0x00000C00u);
    m(0x0288, 0x0000000Cu);                      /* out: r0 */
    m(0x028C, 0x00001C80u);
}

/* Coordinates the hardware makes (SET_TEXGEN_S, T, R): a texture as above, but
 * with no white in it, read where the normal and the view direction point.
 * s, t: OpenGL's values for the two, 0 for the mesh's own coordinate; with
 * either the mesh has no array for them. The stage's matrix brings a
 * direction's -1..1 to the texture's 0..1, and the other stages' matrices, all
 * off, would send it elsewhere. Stages 1 to 3 need the combiners. A pixel whose
 * centre lies on the edge between two texels may read either. A fan, not a
 * quad: the coordinates bend, so a quad's picture depends on the diagonal it is
 * cut along, and the back ends do not all take the same one. */
#define TEXGEN_VA (TEX_VA + 0x400)      /* not the last scene's texture */
#define TEXGEN_AT (32 * W + 32)         /* a pixel of the mesh */
static void texgen_draw(uint32_t s, uint32_t t, int matrix, uint32_t stage, int combiners)
{
    const float I[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    const float T[16] = { 0.4f, 0, 0, 0.503f, 0, 0.4f, 0, 0.503f, 0, 0, 1, 0, 0, 0, 0, 1 };
    /* Bent outwards, so every corner reads another texel. */
    static const float N[4][3] = { { -0.6f, 0.5f, 0.6f }, { 0.7f, 0.4f, 0.6f },
                                   { 0.5f, -0.7f, 0.5f }, { -0.5f, -0.4f, 0.8f } };
    const uint32_t tex = 0x1B00 + 0x40 * stage, gen = 0x03C0 + 16 * stage;
    uint32_t lin[64], x, y, i, k;

    surface_setup();
    clear(0xFF202020u, 0xF3);
    ffp_setup();
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++)
            lin[y * 8 + x] = 0xFF000000u | ((x * 32u) << 16) | ((y * 32u) << 8) | 0x40u;
    xbox_swizzle_rect(s_mem + TEXGEN_VA, lin, 8, 8, 4);
    m(tex, TEXGEN_VA);
    m(tex + 0x04, (0x06u << 8) | (1u << 16) | (3u << 20) | (3u << 24) | (2u << 4) | 8u);
    m(tex + 0x08, 3u | (3u << 8) | (3u << 16));
    m(tex + 0x0C, 0x40000000u);
    m(tex + 0x14, (1u << 16) | (1u << 24));
    for (i = 0; i < 16; i++) {
        mf(0x0480 + 4 * i, I[i]);                            /* model-view */
        mf(0x0580 + 4 * i, I[i]);                            /* the normals' */
        for (k = 0; k < 4; k++)
            mf(0x06C0 + 64 * k + 4 * i, k == stage ? T[i] : 9.0f);
    }
    m(0x03A4, 1);                                            /* SET_NORMALIZATION_ENABLE */
    m(0x0420 + 4 * stage, (uint32_t)matrix);
    m(gen, s);
    m(gen + 4, t);
    m(gen + 8, s);
    vertex(0, -0.75f,  0.75f, 0.5f, 0xFFFFFFFFu, -1, 1);
    vertex(1,  0.75f,  0.75f, 0.5f, 0xFFFFFFFFu, 1, 1);
    vertex(2,  0.75f, -0.75f, 0.5f, 0xFFFFFFFFu, 1, -1);
    vertex(3, -0.75f, -0.75f, 0.5f, 0xFFFFFFFFu, -1, -1);
    for (i = 0; i < 4; i++)
        for (k = 0; k < 3; k++)
            putf(VTX_VA + 0x2000 + 12 * i + 4 * k, N[i][k]);
    arrays(1, 0);
    if (!s && !t) {
        m(0x1744 + 4 * stage, VTX_VA + 0x3000);              /* v9 to v12 */
        m(0x1784 + 4 * stage, 2 | (2 << 4) | (8 << 8));
    }
    if (combiners)
        combiner_modulate(stage, 1);                         /* PROJECT2D */
    draw(7, 0, 4);                                           /* TRIANGLE_FAN */
    if (combiners) {
        m(0x1E60, 0);
        m(0x1E70, 0);
    }
    for (i = 0; i < 3; i++)
        m(gen + 4 * i, 0);
    m(0x0420 + 4 * stage, 0);
    m(0x03A4, 0);
    m(tex + 0x0C, 0);
    m(tex, 0);
}

/* Pixels of texgen_draw()'s mesh that do not come from its texture, whose blue
 * is 40 throughout: both paths once drew such a mesh white, and agreed. */
static uint32_t texgen_untextured(const uint32_t *px)
{
    uint32_t x, y, n = 0;

    for (y = 8; y < 56; y++)
        for (x = 8; x < 56; x++)
            n += (px[y * W + x] & 0xFFu) != 0x40u;
    return n;
}

/* A cube map, each face one colour, read by the combiners of `stage` along the
 * normal: four quads, each facing another way. format 0: its faces lie in
 * memory. Else the title draws them, colour with alpha 0, and then reads them
 * as 0x07 (X8R8G8B8, no alpha: the quads are opaque) or 0x06 (A8R8G8B8: the
 * alpha test drops them). */
#define CUBE_VA 0x70000u
static const uint32_t s_cube_face[6] = { 0xFFC02020u, 0xFF20C020u, 0xFF2020C0u,
                                         0xFFC0C020u, 0xFFC020C0u, 0xFF20C0C0u };
#define CUBE_CROWD 32u                  /* the cube maps a back end may keep */
#define CUBE_CROWD_VA 0x80000u
static int s_cube_out;                  /* its faces one on, the draw clipped away */
static int s_cube_keep;                 /* its faces drawn in an earlier frame, not again */
static int s_cube_crowd;                /* after 32 others, and with a white one in the next stage */
static void cube_draw(uint32_t stage, uint32_t format)
{
    static const float N[4][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, 0, -1 } };
    const float I[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    const uint32_t tex = 0x1B00 + 0x40 * stage, gen = 0x03C0 + 16 * stage;
    const uint32_t at = format ? CUBE_VA + 0x1000 * (format & 1) : TEXGEN_VA + 0x400;
    uint32_t f, i, k, q;

    surface_setup();
    if (format && s_cube_keep) {
        ;
    } else if (format) {
        memset(s_mem + at, 0x55, 6 * 256);       /* not what the targets hold */
        m(0x0208, 0x0008u | (2u << 4) | (2u << 8) | (3u << 16) | (3u << 24));   /* swizzled 8x8 */
        m(0x0200, 8u << 16);
        m(0x0204, 8u << 16);
        m(0x020C, 32u | (PITCH << 16));
        for (f = 0; f < 6; f++) {
            m(0x0210, at + 256 * f);
            clear(s_cube_face[(f + (uint32_t)s_cube_out) % 6] & 0x00FFFFFFu, 0xF0);
        }
        surface_setup();
    } else {
        for (f = 0; f < 6; f++)
            for (i = 0; i < 64; i++)
                put32(at + 256 * f + 4 * i, s_cube_face[f]);
    }
    clear(0xFF202020u, 0xF3);
    ffp_setup();
    m(tex, at);
    m(tex + 0x04, ((format ? format : 0x06u) << 8) | (1u << 16) | (3u << 20) | (3u << 24)
                | (2u << 4) | 8u | 4u);
    m(tex + 0x08, 3u | (3u << 8) | (3u << 16));
    m(tex + 0x0C, 0x40000000u);
    m(tex + 0x14, (1u << 16) | (1u << 24));
    combiner_modulate(stage, 3);                 /* CUBEMAP */
    m(0x0300, format != 0);                      /* ALPHA_TEST_ENABLE */
    m(0x033C, 0x204);                            /* ALPHA_FUNC: GREATER */
    m(0x0340, 0);                                /* ALPHA_REF */
    for (i = 0; i < 16; i++) {
        mf(0x0480 + 4 * i, I[i]);
        mf(0x0580 + 4 * i, I[i]);
    }
    for (i = 0; i < 3; i++)
        m(gen + 4 * i, 0x8511);
    for (q = 0; q < 4; q++) {
        float x = q & 1 ? 0.1f : -0.9f, y = q & 2 ? -0.1f : 0.9f;
        vertex(4 * q,     x,        y,        0.5f, 0xFFFFFFFFu, 0, 0);
        vertex(4 * q + 1, x + 0.8f, y,        0.5f, 0xFFFFFFFFu, 0, 0);
        vertex(4 * q + 2, x + 0.8f, y - 0.8f, 0.5f, 0xFFFFFFFFu, 0, 0);
        vertex(4 * q + 3, x,        y - 0.8f, 0.5f, 0xFFFFFFFFu, 0, 0);
        for (i = 0; i < 4; i++)
            for (k = 0; k < 3; k++)
                putf(VTX_VA + 0x2000 + 12 * (4 * q + i) + 4 * k, N[q][k]);
    }
    arrays(1, 0);
    if (s_cube_out) {
        m(0x02B4, 0);                            /* WINDOW_CLIP: all of it off the surface */
        m(0x02C0, W | W << 16);
        m(0x02E0, 0 | (H - 1) << 16);
    }
    if (s_cube_crowd) {
        memset(s_mem + CUBE_CROWD_VA, 0xFF, (CUBE_CROWD + 1) * 0x600);
        for (k = 0; k < CUBE_CROWD; k++) {
            m(tex, CUBE_CROWD_VA + 0x600 * k);
            draw(8, 0, 16);
        }
        m(tex, at);
        m(tex + 0x40, CUBE_CROWD_VA + 0x600 * k);
        m(tex + 0x44, (0x06u << 8) | (1u << 16) | (3u << 20) | (3u << 24) | (2u << 4) | 8u | 4u);
        m(tex + 0x48, 3u | (3u << 8) | (3u << 16));
        m(tex + 0x4C, 0x40000000u);
        m(tex + 0x54, (1u << 16) | (1u << 24));
        for (i = 0; i < 3; i++)
            m(gen + 16 + 4 * i, 0x8511);
        m(0x1E70, (3u | 3u << 5) << (5 * stage));
        m(0x0AC0, (8 + stage) << 24 | (9 + stage) << 16);    /* rgb: the two multiplied */
    }
    draw(8, 0, 16);
    if (s_cube_out) {
        m(0x02C0, (W - 1) << 16);
    }
    if (s_cube_crowd) {
        for (i = 0; i < 3; i++)
            m(gen + 16 + 4 * i, 0);
        m(tex + 0x4C, 0);
        m(tex + 0x40, 0);
    }
    for (i = 0; i < 3; i++)
        m(gen + 4 * i, 0);
    m(0x0300, 0);
    m(0x1E60, 0);
    m(0x1E70, 0);
    m(tex + 0x0C, 0);
    m(tex, 0);
}

/* Quads of cube_draw() that are not the face they look at; `drawn` 0: that are
 * not left out. */
static uint32_t cube_wrong(const uint32_t *px, int drawn)
{
    static const uint32_t face[4] = { 0, 1, 2, 5 };
    uint32_t q, n = 0;

    for (q = 0; q < 4; q++) {
        uint32_t got = px[(q & 2 ? 48 : 16) * W + (q & 1 ? 48 : 16)];
        n += ((got ^ (drawn ? s_cube_face[face[q]] : 0x202020u)) & 0x00FFFFFFu) != 0;
    }
    return n;
}

static void scene_cube_stage0(void)       { cube_draw(0, 0); }
static void scene_cube_target_x8(void)    { cube_draw(0, 0x07); }
static void scene_cube_target_x8_1(void)  { cube_draw(1, 0x07); }
static void scene_cube_target_a8(void)    { cube_draw(0, 0x06); }

/* A draw that is left out reads the cube map before the title has drawn its
 * faces to the end; the next one, in the same frame, has to see them. */
static void scene_cube_after_dropped(void)
{
    m(0x0130, 0);                                /* FLIP_STALL: a new frame */
    s_cube_out = 1;
    cube_draw(0, 0x07);
    s_cube_out = 0;
    cube_draw(0, 0x07);
}

/* Two cube maps not seen this frame, when as many as a back end keeps were. */
static void scene_cube_crowd(void)
{
    m(0x0130, 0);
    s_cube_crowd = 1;
    cube_draw(0, 0x07);
    s_cube_crowd = 0;
}
static void scene_texgen_sphere(void)     { texgen_draw(0x2402, 0x2402, 0, 0, 0); }
static void scene_texgen_normal(void)     { texgen_draw(0x8511, 0x8511, 1, 0, 0); }
static void scene_texgen_reflection(void) { texgen_draw(0x8512, 0x8512, 1, 0, 0); }
static void scene_texgen_mixed(void)      { texgen_draw(0x8511, 0x8512, 1, 0, 0); }
static void scene_texture_matrix(void)    { texgen_draw(0, 0, 1, 0, 0); }
/* Through the combiners, stage by stage. */
static void scene_texgen_rc0(void)        { texgen_draw(0x8512, 0x8512, 1, 0, 1); }
static void scene_texgen_rc1(void)        { texgen_draw(0x2402, 0x2402, 0, 1, 1); }
static void scene_texgen_rc2(void)        { texgen_draw(0x8511, 0x8511, 1, 2, 1); }
static void scene_texgen_rc3(void)        { texgen_draw(0x8512, 0x8511, 1, 3, 1); }
static void scene_texture_matrix_rc1(void) { texgen_draw(0, 0, 1, 1, 1); }

/* The texgen scenes, for a back end's test: without the combiners (sent before
 * anything else uses them: once sent, they stay on) and through them. `edge`:
 * the share of pixels that may read the texel beside theirs. */
typedef struct { const char *name; void (*scene)(void); double edge; } TexgenScene;
static const TexgenScene s_texgen_plain[] = {
    { "texgen-sphere", scene_texgen_sphere, 0.005 },
    { "texgen-normal", scene_texgen_normal, 0.005 },
    { "texgen-reflection", scene_texgen_reflection, 0.005 },
    { "texgen-mixed", scene_texgen_mixed, 0.005 },
    { "texture-matrix", scene_texture_matrix, 0.0 },
};
static const TexgenScene s_texgen_combiners[] = {
    { "texgen-combiners", scene_texgen_rc0, 0.005 },
    { "texgen-stage1", scene_texgen_rc1, 0.005 },
    { "texgen-stage2", scene_texgen_rc2, 0.005 },
    { "texgen-stage3", scene_texgen_rc3, 0.005 },
    { "texture-matrix-stage1", scene_texture_matrix_rc1, 0.0 },
};
#define COUNT(a) ((int)(sizeof (a) / sizeof (a)[0]))

/* A 64x64 texture whose levels are each one colour, four texels to a pixel
 * (level 2 by its footprint), with the given SET_TEXTURE_FILTER bias (level
 * steps of 1/256) and level range (CONTROL0). For the back ends only: the CPU
 * path samples level 0. alpha_test: GEQUAL 1, which every texel passes. */
static uint32_t s_lod_colour[7] = {
    0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFF00u, 0xFFFF00FFu, 0xFF00FFFFu, 0xFFFFFFFFu
};
static void lod_draw(int bias, uint32_t min_lod, uint32_t max_lod, int alpha_test)
{
    uint32_t level, at = TEX_VA, i;

    surface_setup();
    clear(0xFF202020u, 0xF3);
    ffp_setup();
    for (level = 0; level < 7; level++)
        for (i = 0; i < (64u >> level) * (64u >> level); i++, at += 4)
            put32(at, s_lod_colour[level]);
    m(0x1B00, TEX_VA);                                       /* OFFSET */
    m(0x1B04, (0x06u << 8) | (7u << 16) | (6u << 20) | (6u << 24) | (2u << 4) | 8u);
    m(0x1B08, 1u | (1u << 8) | (1u << 16));                  /* wrap */
    m(0x1B0C, 0x40000000u | (min_lod << 18) | (max_lod << 6));
    m(0x1B14, (4u << 16) | (2u << 24) | ((uint32_t)bias & 0x1FFFu));  /* nearest level */
    m(0x0300, (uint32_t)alpha_test);                         /* ALPHA_TEST_ENABLE */
    m(0x033C, 0x206);                                        /* ALPHA_FUNC: GEQUAL */
    m(0x0340, 1);                                            /* ALPHA_REF */
    vertex(0, -0.75f,  0.75f, 0.5f, 0xFFFFFFFFu, 0, 0);
    vertex(1,  0.75f,  0.75f, 0.5f, 0xFFFFFFFFu, 3, 0);
    vertex(2,  0.75f, -0.75f, 0.5f, 0xFFFFFFFFu, 3, 3);
    vertex(3, -0.75f, -0.75f, 0.5f, 0xFFFFFFFFu, 0, 3);
    arrays(0, 1);
    draw(8, 0, 4);
    m(0x0300, 0);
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

/* The clear rect and the window clip, x0..x1 with exclusive ends. */
static void view_rect(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    m(0x02B4, 0);                                /* WINDOW_CLIP_TYPE: draw inside */
    m(0x02C0, x0 | (x1 - 1) << 16);              /* WINDOW_CLIP_HORIZONTAL 0 */
    m(0x02E0, y0 | (y1 - 1) << 16);              /* WINDOW_CLIP_VERTICAL 0 */
    m(0x1D98, x0 | (x1 - 1) << 16);              /* CLEAR_RECT_HORIZONTAL */
    m(0x1D9C, y0 | (y1 - 1) << 16);              /* CLEAR_RECT_VERTICAL */
}

/* A view inside a finished one (a mirror), as a D3D that puts the viewport in
 * the window clip sends it: the surface clip stays whole. The whole surface is
 * drawn green and near; then the view is cleared to red with its depth, and a
 * farther blue quad that reaches past the view covers its left part. Outside
 * the view the green has to stay, and its depth: a yellow quad behind all of
 * it, drawn over the whole surface but for its right part, shows only where
 * the view was cleared and the blue is not. */
#define VIEW_X0 16u
#define VIEW_Y0 8u
#define VIEW_X1 48u
#define VIEW_Y1 24u
#define VIEW_YELLOW_X1 40u
static void scene_view_inside(void)
{
    static const float x[4] = { -1, 1, -1, 1 }, y[4] = { 1, 1, -1, -1 };
    uint32_t i;

    surface_setup();
    view_rect(0, 0, W, H);
    clear(0xFF000000u, 0xF3);
    ffp_setup();
    m(0x030C, 1);                                /* DEPTH_TEST_ENABLE */
    m(0x0354, 0x201);                            /* DEPTH_FUNC: LESS */
    m(0x035C, 1);                                /* DEPTH_MASK */
    for (i = 0; i < 4; i++) {
        vertex(i, x[i], y[i], 0.25f, 0xFF00FF00u, 0, 0);
        vertex(4 + i, i & 1 ? 0 : -1.0f, y[i], 0.75f, 0xFF0000FFu, 0, 0);
        vertex(8 + i, i & 1 ? VIEW_YELLOW_X1 / 32.0f - 1.0f : -1.0f, y[i], 0.875f, 0xFFFFFF00u, 0, 0);
    }
    arrays(0, 0);
    draw(6, 0, 4);
    view_rect(VIEW_X0, VIEW_Y0, VIEW_X1, VIEW_Y1);
    clear(0xFFFF0000u, 0xF3);
    draw(6, 4, 4);
    view_rect(0, 0, W, H);
    draw(6, 8, 4);
    m(0x030C, 0);
    m(0x035C, 0);
}

/* Pixels of scene_view_inside() that are not what the title asked for. */
static uint32_t view_inside_wrong(const uint32_t *px)
{
    uint32_t px_x, px_y, wrong = 0;

    for (px_y = 0; px_y < H; px_y++)
        for (px_x = 0; px_x < W; px_x++) {
            int in = px_x >= VIEW_X0 && px_x < VIEW_X1 && px_y >= VIEW_Y0 && px_y < VIEW_Y1;
            uint32_t want = !in ? 0x0000FF00u : px_x < W / 2 ? 0x000000FFu
                          : px_x < VIEW_YELLOW_X1 ? 0x00FFFF00u : 0x00FF0000u;
            wrong += (px[px_y * W + px_x] & 0x00FFFFFFu) != want;
        }
    return wrong;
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

/* A decal: a red triangle at depth 100000, and `behind` steps farther a blue one
 * with SET_POLY_OFFSET_FILL_ENABLE that is pulled `units` steps towards the
 * camera, LESS. Blue shows where units outweighs behind. In a w-buffer
 * (control0 Z_PERSPECTIVE) the depth is w, else z. */
static void decal_draws(uint32_t control0, float behind, float factor, float units)
{
    int w = (control0 >> 16) & 1;

    surface_setup();
    clear(0xFF000000u, 0xF3);
    m(0x0290, control0);                         /* SET_CONTROL0 */
    mf(0x0394, 0.0f);                            /* SET_CLIP_MIN */
    mf(0x0398, 16777215.0f);                     /* SET_CLIP_MAX */
    m(0x030C, 1);                                /* DEPTH_TEST_ENABLE */
    m(0x0354, 0x201);                            /* DEPTH_FUNC: LESS */
    m(0x035C, 1);                                /* DEPTH_MASK */
    program_ins(0, 2, 0, 0, 2, 0, 3, 0, 0, 0, 0xF, 0, 0, 0, 0);    /* as wbuffer_draws */
    program_ins(1, 3, 1, 0, 1, 0, 0, 0, 3, 0, 0, 0, 0xF, 0, 0);
    program_ins(2, 1, 0, 3, 2, 0, 0, 0, 0, 0, 0, 0, 0xF, 3, 1);
    m(0x1EA0, 0);
    constant(1, 32, 32, 0, 0);
    constant(59, 0, 0, 0, 0);
    m(0x1E94, 2);
    vertex(0, -0.8f,  0.8f, 1.0f, 0xFFFF0000u, 0, 0);
    vertex(1,  0.8f,  0.8f, 1.0f, 0xFFFF0000u, 0, 0);
    vertex(2,  0.0f, -0.8f, 1.0f, 0xFFFF0000u, 0, 0);
    vertex(3, -0.8f,  0.8f, 1.0f, 0xFF0000FFu, 0, 0);
    vertex(4,  0.8f,  0.8f, 1.0f, 0xFF0000FFu, 0, 0);
    vertex(5,  0.0f, -0.8f, 1.0f, 0xFF0000FFu, 0, 0);
    arrays(0, 0);
    constant(0, 32, -32, 100000.0f, w ? 100000.0f : 1.0f);
    draw(5, 0, 3);
    constant(0, 32, -32, 100000.0f + behind, w ? 100000.0f + behind : 1.0f);
    m(0x0338, 1);                                /* SET_POLY_OFFSET_FILL_ENABLE */
    mf(0x0384, factor);                          /* SET_POLYGON_OFFSET_SCALE_FACTOR */
    mf(0x0388, units);                           /* SET_POLYGON_OFFSET_BIAS */
    draw(5, 3, 3);
    m(0x0338, 0);
    m(0x1E94, 0);
    m(0x030C, 0);
    m(0x035C, 0);
    m(0x0290, 0x00100001u);
}

/* A sky: a w-buffer, the depth test on, and vertices far past SET_CLIP_MAX,
 * which ZMIN_MAX_CONTROL's clamp puts at that limit, the depth cleared to. */
static void sky_draw(void)
{
    surface_setup();
    m(0x0290, 0x00110001u);
    mf(0x0394, 0.0f);
    mf(0x0398, 16777215.0f);
    clear(0xFF000000u, 0xF3);
    m(0x030C, 1);
    m(0x0354, 0x203);                            /* DEPTH_FUNC: LEQUAL */
    m(0x035C, 0);
    m(0x1D78, 0x10);                             /* ZCLAMP_EN */
    program_ins(0, 2, 0, 0, 2, 0, 3, 0, 0, 0, 0xF, 0, 0, 0, 0);
    program_ins(1, 3, 1, 0, 1, 0, 0, 0, 3, 0, 0, 0, 0xF, 0, 0);
    program_ins(2, 1, 0, 3, 2, 0, 0, 0, 0, 0, 0, 0, 0xF, 3, 1);
    m(0x1EA0, 0);
    constant(0, 32, -32, 16777215.0f, 1e10f);
    constant(1, 32, 32, 0, 0);
    constant(59, 0, 0, 0, 0);
    m(0x1E94, 2);
    vertex(0, -0.8f,  0.8f, 1.0f, 0xFFFF0000u, 0, 0);
    vertex(1,  0.8f,  0.8f, 1.0f, 0xFFFF0000u, 0, 0);
    vertex(2,  0.0f, -0.8f, 1.0f, 0xFFFF0000u, 0, 0);
    arrays(0, 0);
    draw(5, 0, 3);
    m(0x1E94, 0);
    m(0x1D78, 1);
    m(0x030C, 0);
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

/* A scene drawn into a surface of its own, then laid over the frame with
 * SRC_ALPHA blending and an alpha test: opaque, but for a rectangle whose
 * alpha the title set to 0 (as a decal's alpha-only pass leaves it). Read as
 * X8R8G8B8 the surface has no alpha, so the whole of it shows; read as
 * A8R8G8B8 the rectangle is a hole. `combiners`: through a register combiner
 * program (texture times diffuse) instead of the fixed modulate. */
static void rtt_alpha_draws(uint32_t format, int combiners)
{
    surface_setup();
    memset(s_mem + RTT_VA, 0x55, (size_t)PITCH * H);     /* not what a target holds */
    m(0x0210, RTT_VA);
    clear(0xFF208040u, 0xF0);
    m(0x0200, 20u | (24u << 16));
    m(0x0204, 16u | (30u << 16));
    clear(0x00C08040u, 0xF0);
    m(0x0200, (uint32_t)W << 16);
    m(0x0204, (uint32_t)H << 16);
    m(0x0210, SURF_VA);
    clear(0xFF4020C0u, 0xF3);
    ffp_setup();
    m(0x0304, 1);                                /* BLEND_ENABLE */
    m(0x0344, 0x302);                            /* SRC_ALPHA */
    m(0x0348, 0x303);                            /* ONE_MINUS_SRC_ALPHA */
    m(0x0350, 0x8006);                           /* FUNC_ADD */
    m(0x0300, 1);                                /* ALPHA_TEST_ENABLE */
    m(0x033C, 0x204);                            /* ALPHA_FUNC: GREATER */
    m(0x0340, 0);                                /* ALPHA_REF */
    if (combiners) {
        m(0x1E60, 1);                            /* COMBINER_CONTROL: one stage */
        m(0x1E70, 1);                            /* stage 0 PROJECT2D */
        m(0x0AC0, 0x04080000u);                  /* rgb: diffuse * texture 0 */
        m(0x0260, 0x14180000u);                  /* alpha: likewise */
        m(0x1E40, 0x00000C00u);                  /* sum to r0 */
        m(0x0AA0, 0x00000C00u);
        m(0x0288, 0x0000000Cu);                  /* out: r0 */
        m(0x028C, 0x00001C80u);
    }
    m(0x1B00, RTT_VA);                           /* OFFSET */
    m(0x1B04, (format << 8) | (1u << 16) | (2u << 4) | 8u);
    m(0x1B08, 3u | (3u << 8) | (3u << 16));      /* clamp */
    m(0x1B0C, 0x40000000u);                      /* CONTROL0: enable */
    m(0x1B10, (uint32_t)PITCH << 16);            /* CONTROL1: pitch */
    m(0x1B14, (1u << 16) | (1u << 24));          /* point MIN/MAG */
    m(0x1B1C, ((uint32_t)W << 16) | H);          /* IMAGE_RECT */
    /* One triangle over the surface; linear textures count in texels. */
    vertex(0, -1.0f,  1.0f, 0.5f, 0xFFFFFFFFu, 0, 0);
    vertex(1,  3.0f,  1.0f, 0.5f, 0xFFFFFFFFu, 2.0f * W, 0);
    vertex(2, -1.0f, -3.0f, 0.5f, 0xFFFFFFFFu, 0, 2.0f * H);
    arrays(0, 1);
    draw(5, 0, 3);
    m(0x1B0C, 0);
    m(0x1B00, 0);
    m(0x0300, 0);
    m(0x0304, 0);
}

static void scene_rtt_x8(void)    { rtt_alpha_draws(0x1E, 0); }
static void scene_rtt_x8_rc(void) { rtt_alpha_draws(0x1E, 1); }
static void scene_rtt_a8(void)    { rtt_alpha_draws(0x12, 0); }
static void scene_rtt_a8_rc(void) { rtt_alpha_draws(0x12, 1); }

/* A rectangle at (x, y), 16 by 16, textured with the texels from (u, v) on, as
 * `strips` quads side by side. */
#define SELF_AT(x, y) ((y) * W + (x))
static void self_rect(uint32_t first, float x, float y, float u, float v, uint32_t strips)
{
    uint32_t i, at = first;
    float w = 16.0f / (float)strips;

    for (i = 0; i < strips; i++) {
        float x0 = w * (float)i, x1 = x0 + w;
        vertex(at++, x + x0, y,         0, 0xFFFFFFFFu, u + x0, v);
        vertex(at++, x + x1, y,         0, 0xFFFFFFFFu, u + x1, v);
        vertex(at++, x + x1, y + 16.0f, 0, 0xFFFFFFFFu, u + x1, v + 16.0f);
        vertex(at++, x + x0, y + 16.0f, 0, 0xFFFFFFFFu, u + x0, v + 16.0f);
    }
}

/* Draws that sample the surface they draw into, as a title that lays the picture
 * over itself (speed blur) does. A block of four colours at (4, 4) is copied to (28, 4),
 * that copy to (28, 40) and that one to (4, 40): each reads what the draw before it
 * left, with nothing but the vertices sent between the first two, and the last
 * has more vertices than a back end may look through. Guest memory, which holds
 * none of it, has the caller's colour. */
static const uint32_t s_self_quarter[4] = { 0xFFC02020u, 0xFF20C020u, 0xFF2020C0u, 0xFFC0C020u };
static void self_read_draws(int combiners)
{
    uint32_t i;

    surface_setup();
    clear(0xFF204060u, 0xF3);
    program_ins(0, 2, 0, 0, 2, 0, 3, 0, 0, 0, 0xF, 0, 0, 0, 0);    /* mul R0, v0, c0 */
    program_ins(1, 3, 1, 0, 1, 0, 0, 0, 3, 0, 0, 0, 0xF, 0, 0);    /* add oPos, R0, c1 */
    program_ins(2, 1, 0, 3, 2, 0, 0, 0, 0, 0, 0, 0, 0xF, 3, 0);    /* mov oD0, v3 */
    program_ins(3, 1, 0, 9, 2, 0, 0, 0, 0, 0, 0, 0, 0xF, 9, 1);    /* mov oT0, v9; FINAL */
    m(0x1EA0, 0);
    constant(0, 1, 1, 1, 1);                     /* positions in surface pixels */
    constant(1, 0, 0, 0, 0);
    constant(59, 0, 0, 0, 0);
    m(0x1E94, 2);                                /* program */
    arrays(0, 1);
    if (combiners) {
        m(0x1E60, 1);                            /* COMBINER_CONTROL: one stage */
        m(0x1E70, 0);                            /* no texture yet */
        m(0x0AC0, 0x04200000u);                  /* rgb: diffuse * 1 */
        m(0x0260, 0x14300000u);
        m(0x1E40, 0x00000C00u);                  /* sum to r0 */
        m(0x0AA0, 0x00000C00u);
        m(0x0288, 0x0000000Cu);                  /* out: r0 */
        m(0x028C, 0x00001C80u);
    }
    for (i = 0; i < 4; i++) {
        float x = 4.0f + 8.0f * (float)(i & 1), y = 4.0f + 8.0f * (float)(i >> 1);
        vertex(4 * i,     x,        y,        0, s_self_quarter[i], 0, 0);
        vertex(4 * i + 1, x + 8.0f, y,        0, s_self_quarter[i], 0, 0);
        vertex(4 * i + 2, x + 8.0f, y + 8.0f, 0, s_self_quarter[i], 0, 0);
        vertex(4 * i + 3, x,        y + 8.0f, 0, s_self_quarter[i], 0, 0);
    }
    draw(8, 0, 16);
    if (combiners) {
        m(0x1E70, 1);                            /* stage 0 PROJECT2D */
        m(0x0AC0, 0x04080000u);                  /* rgb: diffuse * texture 0 */
        m(0x0260, 0x14180000u);
    }
    m(0x1B00, SURF_VA);                          /* OFFSET: the surface drawn into */
    m(0x1B04, (0x12u << 8) | (1u << 16) | (2u << 4) | 8u);
    m(0x1B08, 3u | (3u << 8) | (3u << 16));      /* clamp */
    m(0x1B0C, 0x40000000u);                      /* CONTROL0: enable */
    m(0x1B10, (uint32_t)PITCH << 16);            /* CONTROL1: pitch */
    m(0x1B14, (1u << 16) | (1u << 24));          /* point MIN/MAG */
    m(0x1B1C, ((uint32_t)W << 16) | H);          /* IMAGE_RECT */
    self_rect(16, 28, 4, 4, 4, 1);
    self_rect(20, 28, 40, 28, 4, 1);
    self_rect(24, 4, 40, 28, 40, 16);
    draw(8, 16, 4);
    draw(8, 20, 4);
    draw(8, 24, 64);
    m(0x1E94, 0);
    m(0x1B0C, 0);
    m(0x1B00, 0);
    if (combiners) {
        m(0x1E60, 0);
        m(0x1E70, 0);
    }
}
static void scene_self_read(void)    { self_read_draws(0); }
static void scene_self_read_rc(void) { self_read_draws(1); }

/* Pixels inside the block and its three copies that are not their quarter's colour.
 * The quarters' edges are left out: the CPU rasteriser's include the next pixel. */
static uint32_t self_read_wrong(const uint32_t *px)
{
    static const uint32_t at[4] = { SELF_AT(4, 4), SELF_AT(28, 4), SELF_AT(28, 40), SELF_AT(4, 40) };
    uint32_t i, x, y, wrong = 0;

    for (i = 0; i < 4; i++)
        for (y = 0; y < 16; y++)
            for (x = 0; x < 16; x++)
                if (x % 8 && x % 8 != 7 && y % 8 && y % 8 != 7)
                    wrong += ((px[at[i] + y * W + x] ^ s_self_quarter[y / 8 * 2 + x / 8])
                              & 0x00FFFFFFu) != 0;
    return wrong;
}

/* The program scene's triangle, then a second one, both sent as immediate
 * vertices: each carries only the attributes it sets, and the second gets
 * its texture coordinate after its first vertex. */
static void scene_immediate(void)
{
    static const float at[6][2] = { { -0.9f, 0.9f }, { 0.1f, 0.8f }, { -0.7f, -0.1f },
                                    { 0.9f, -0.9f }, { -0.2f, -0.8f }, { 0.8f, 0.2f } };
    static const uint32_t tint[6] = { 0xFF0000FFu, 0xFF00FF00u, 0xFFFF0000u,
                                      0xFF00FFFFu, 0xFFFF00FFu, 0xFFFFFF00u };
    int i;

    scene_program();
    m(0x1E94, 2);
    for (i = 0; i < 6; i++) {
        if (i % 3 == 0)
            m(0x17FC, 5);
        m(0x1940 + 4 * 3, tint[i]);              /* SET_VERTEX_DATA4UB, diffuse */
        if (i > 3) {
            mf(0x1880 + 8 * 9, 0.5f);            /* SET_VERTEX_DATA2F */
            mf(0x1884 + 8 * 9, 0.5f);
        }
        mf(0x1500, at[i][0]); mf(0x1504, at[i][1]); mf(0x1508, 0);    /* SET_VERTEX3F */
        if (i % 3 == 2)
            m(0x17FC, 0);
    }
    m(0x1E94, 0);
}

/* ---- what a pre-transformed path gets wrong ------------------------------
 *
 * Fixed-function draws as a race sends them: strips drawn with culling, a
 * ground that reaches behind the eye, a wall that passes close by it, and the
 * final combiner's blend with the fog. The OpenGL and Direct3D 9 back ends
 * hand such draws to the card already transformed when no vertex program of
 * theirs can take them. */

/* A strip of six triangles, back faces culled. Every second triangle of a
 * strip is stored wound the other way and is a front face all the same. */
static void scene_strip_culled(void)
{
    uint32_t i;

    surface_setup();
    clear(0xFF202020u, 0xF3);
    ffp_setup();
    m(0x0308, 1);                                /* SET_CULL_FACE_ENABLE */
    m(0x039C, 0x405);                            /* SET_CULL_FACE: GL_BACK */
    m(0x03A0, 0x901);                            /* SET_FRONT_FACE: GL_CCW */
    for (i = 0; i < 8; i++)
        vertex(i, -0.9f + 0.6f * (float)(i / 2), i & 1 ? -0.8f : 0.8f, 0.5f,
               i & 2 ? 0xFFFFC040u : 0xFF4080FFu, 0, 0);
    arrays(0, 0);
    draw(6, 0, 8);
    m(0x0308, 0);
}

/* An eye at the origin that looks along +z, its near plane at `near_z`. */
static void eye_setup(float near_z)
{
    const float M[16] = { 32, 0, 32, 0,
                          0, -32, 32, 0,
                          0, 0, 16777215.0f, -16777215.0f * near_z,
                          0, 0, 1, 0 };
    uint32_t i;

    ffp_setup();
    for (i = 0; i < 16; i++)
        mf(0x0680 + 4 * i, M[i]);
}

/* A ground that starts behind the eye and ends far in front of it. The
 * corners' colours are a plane, so either diagonal gives the same picture. */
static void scene_behind_eye(void)
{
    surface_setup();
    clear(0xFF202020u, 0xF3);
    eye_setup(0.5f);
    vertex(0, -3.0f, -1.0f, -2.0f, 0xFFFF4040u, 0, 0);
    vertex(1, -3.0f, -1.0f, 20.0f, 0xFF404040u, 0, 0);
    vertex(2,  3.0f, -1.0f, 20.0f, 0xFF40FF40u, 0, 0);
    vertex(3,  3.0f, -1.0f, -2.0f, 0xFFFFFF40u, 0, 0);
    arrays(0, 0);
    draw(8, 0, 4);
}

/* A wall in front of the eye, one end of it a hair away: 128000 pixels off
 * the surface. */
static void scene_close_wall(void)
{
    surface_setup();
    clear(0xFF202020u, 0xF3);
    eye_setup(0.0005f);
    vertex(0,  4.0f,  2.0f, 0.001f, 0xFFFF4040u, 0, 0);
    vertex(1,  4.0f, -2.0f, 0.001f, 0xFF404040u, 0, 0);
    vertex(2,  4.0f, -2.0f, 20.0f, 0xFF40FF40u, 0, 0);
    vertex(3,  4.0f,  2.0f, 20.0f, 0xFFFFFF40u, 0, 0);
    arrays(0, 0);
    draw(8, 0, 4);
}

/* The final combiner blends the fog colour in by the fog factor, as a fogged
 * material does; with fog off the factor is 1. Another title has the factor
 * the other way round, 0 for no fog (final0 0x13030C00, p0 at 1.0: linear fog
 * starts at 0). Combiners stay on: run last. */
static void fog_final_draw(int fog, uint32_t final0, float p0)
{
    surface_setup();
    clear(0xFF202020u, 0xF3);
    ffp_setup();
    m(0x1E60, 1);                                /* COMBINER_CONTROL: one stage */
    m(0x1E70, 0);                                /* no textures */
    m(0x0AC0, 0x04200000u);                      /* rgb: diffuse */
    m(0x0260, 0x14200000u);
    m(0x1E40, 0x00000C00u);
    m(0x0AA0, 0x00000C00u);
    m(0x0288, final0);
    m(0x028C, 0x00001C80u);
    m(0x02A4, (uint32_t)fog);                    /* SET_FOG_ENABLE */
    m(0x029C, 0x2601);                           /* SET_FOG_MODE: LINEAR */
    m(0x02A8, 0xFF2060E0u);                      /* SET_FOG_COLOR: R in bits 0-7 */
    mf(0x09C0, p0);                              /* SET_FOG_PARAMS: p0 - 1 at distance 0 */
    mf(0x09C4, -0.01f);
    vertex(0, -0.9f,  0.9f, 0.5f, 0xFFFFFF00u, 0, 0);
    vertex(1,  0.7f,  0.6f, 0.5f, 0xFF00FFFFu, 0, 0);
    vertex(2, -0.3f, -0.8f, 0.5f, 0xFFFF00FFu, 0, 0);
    arrays(0, 0);
    draw(5, 0, 3);
    m(0x02A4, 0);
}
/* fog.a * (v1 + r0) + (1 - fog.a) * fog */
static void scene_fog_final_off(void) { fog_final_draw(0, 0x130E0300u, 1.25f); }
static void scene_fog_final_on(void)  { fog_final_draw(1, 0x130E0300u, 1.25f); }
/* fog.a * fog + (1 - fog.a) * r0 */
static void scene_fog_inverted(void)  { fog_final_draw(1, 0x13030C00u, 1.0f); }

/* Diffuse squared and diffuse times seven constants, over seven stages: more than one
 * ps_1_x shader holds, so Direct3D 9 draws it as a sum in the target. The draw
 * also writes the stencil, with a test that always passes, as a reflection
 * does; the second one draws where that value stands. */
static void scene_stencil_sum(void)
{
    uint32_t k;

    surface_setup();
    clear(0xFF202020u, 0xF3);
    ffp_setup();
    m(0x1E60, 0x11007u);                         /* seven stages, each with its own constants */
    m(0x1E70, 0);
    for (k = 0; k < 8; k++) {
        m(0x0AC0 + 4 * k, 0);
        m(0x0260 + 4 * k, 0);
        m(0x1E40 + 4 * k, 0);
        m(0x0AA0 + 4 * k, 0);
        m(0x0A60 + 4 * k, 0xFF100804u << (k & 1) | 0xFF000000u);
        m(0x0A80 + 4 * k, 0xFF040810u + k);
    }
    for (k = 0; k < 7; k++) {
        const int sum = k && !(k & 1);           /* stages 2, 4, 6: r0 = r0 + r1 */
        m(0x0AC0 + 4 * k, sum ? 0x0C200D20u : k ? 0x04010402u : 0x04040402u);
        m(0x1E40 + 4 * k, sum || !k ? 0xC00u : 0xD00u);
    }
    m(0x0260, 0x30300000u);                      /* alpha 1 */
    m(0x0AA0, 0x000000C0u);
    m(0x0288, 0x0000000Cu);
    m(0x028C, 0x00001C80u);
    m(0x032C, 1);                                /* SET_STENCIL_TEST_ENABLE */
    m(0x0360, 1);                                /* _MASK */
    m(0x0364, 0x207);                            /* _FUNC: ALWAYS */
    m(0x0368, 3);                                /* _FUNC_REF */
    m(0x036C, 1);                                /* _FUNC_MASK */
    m(0x0370, 0x1E00); m(0x0374, 0x1E00);        /* fail, zfail: KEEP */
    m(0x0378, 0x1E01);                           /* zpass: REPLACE */
    /* colours in one plane: drivers cut a quad along either diagonal */
    vertex(0, -0.9f,  0.9f, 0.5f, 0xFFC0C0C0u, 0, 0);
    vertex(1,  0.9f,  0.9f, 0.5f, 0xFF40C040u, 0, 0);
    vertex(2,  0.9f, -0.9f, 0.5f, 0xFF404040u, 0, 0);
    vertex(3, -0.9f, -0.9f, 0.5f, 0xFFC040C0u, 0, 0);
    vertex(4, -0.5f,  0.2f, 0.5f, 0xFFFF4020u, 0, 0);
    vertex(5,  0.5f,  0.2f, 0.5f, 0xFFFF4020u, 0, 0);
    vertex(6,  0.5f, -0.4f, 0.5f, 0xFFFF4020u, 0, 0);
    vertex(7, -0.5f, -0.4f, 0.5f, 0xFFFF4020u, 0, 0);
    arrays(0, 0);
    draw(8, 0, 4);
    m(0x1E60, 1);
    m(0x0AC0, 0x04200000u);
    m(0x1E40, 0x00000C00u);
    m(0x0364, 0x202);                            /* EQUAL */
    m(0x0378, 0x1E00);
    draw(8, 4, 4);
    m(0x032C, 0);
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

/* Runtime services the executor and back end reach (guest memory window,
 * the frame sampler, the PGRAPH trap): not linked here. */
ptrdiff_t g_xbox_mem_offset;     /* set from xbox_GetMemoryOffset in main */
void host_sampler_frame(double ms) { (void)ms; }
int xbox_Nv2aPgraphRaise(uint32_t trapped_addr, uint32_t data)
{ (void)trapped_addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }

#endif
