/* What the executor makes of SET_WINDOW_CLIP_* and SET_CLEAR_RECT_*.
 *
 * Xbox D3D sends a viewport as clip rectangles, and which registers carry it
 * depends on the library: one version narrows the surface clip, another leaves
 * it whole and sends the viewport in the window clip alone. Every clear comes
 * with its rectangle. With both ignored, a view drawn inside a finished frame
 * (a mirror) wiped the frame and was drawn over all of it.
 *
 * A back end that only records what it is handed checks the rectangles; the
 * CPU path checks the pixels. Synthetic data only. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nv2a_gpu_backend.h"

#define MEM_BYTES 0x20000u
#define FB 0x8000u
#define W 32u
#define H 32u

static uint32_t s_memory[MEM_BYTES / sizeof(uint32_t)];
static uint8_t *const s_mem = (uint8_t *)s_memory;
static int s_fail;

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; \
} } while (0)

/* Runtime services nv2a_pb_exec.c reaches: not linked here. */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
uint32_t xbox_Nv2aFenceWordVa(void) { return 0; }
int nv2a_pb_dma_walk(void) { return 1; }
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
void xbox_Nv2aFrameCounterFlip(void) {}
int nv2a_pb_scan_in_call(void) { return 0; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }
uint32_t g_xbox_contig_size = 64u << 20;
ptrdiff_t g_xbox_mem_offset;
void host_stacks_log(const char *tag, unsigned long focus_tid, int all)
{ (void)tag; (void)focus_tid; (void)all; }
unsigned long recomp_snapshot_frames(void) { return 0; }
void recomp_snapshot_note_frame(void) {}
int xbox_HostSpinAllowed(void) { return 1; }
int xbox_Nv2aSwMethodEnabled(void) { return 0; }
int xbox_Nv2aSwMethodRaise(uint32_t subch, uint32_t method, uint32_t param,
                           uint32_t timeout_ms)
{ (void)subch; (void)method; (void)param; (void)timeout_ms; return 0; }

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }

/* ---- the recording back end -------------------------------------------- */
static uint32_t s_clear[4], s_draw[4];
static int s_clears, s_draws, s_drawable;

static void rec_clear(const Nv2aGpuSurface *s, const Nv2aRenderState *rs, const Nv2aGpuClear *c)
{
    (void)s; (void)rs;
    s_clear[0] = c->x0; s_clear[1] = c->y0; s_clear[2] = c->x1; s_clear[3] = c->y1;
    s_clears++;
}
static void rec_draw(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d)
{
    (void)d;
    s_drawable = nv2a_gpu_surface_scissor(s, s_draw);
    s_draws++;
}
static void rec_flip(const Nv2aGpuSurface *front) { (void)front; }
static const Nv2aGpuBackend s_recorder = { rec_clear, rec_draw, rec_flip };

static int is(const uint32_t r[4], uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    if (r[0] == x0 && r[1] == y0 && r[2] == x1 && r[3] == y1)
        return 1;
    fprintf(stderr, "  have %u,%u-%u,%u, want %u,%u-%u,%u\n", r[0], r[1], r[2], r[3],
            x0, y0, x1, y1);
    return 0;
}

static void window(uint32_t slot, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    m(0x02C0 + 4 * slot, x0 | (x1 - 1) << 16);
    m(0x02E0 + 4 * slot, y0 | (y1 - 1) << 16);
}

static void clear_rect(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    m(0x1D98, x0 | (x1 - 1) << 16);
    m(0x1D9C, y0 | (y1 - 1) << 16);
}

static void clear(uint32_t argb)
{
    m(0x1D90, argb);
    m(0x1D94, 0xF0);
}

/* A triangle that covers the whole surface, in screen space. */
static void draw(uint32_t argb)
{
    static const float pos[3][3] = {{0, 0, 0}, {4.0f * W, 0, 0}, {0, 4.0f * H, 0}};
    uint32_t i;

    memcpy(s_mem + 0x2000, pos, sizeof pos);
    for (i = 0; i < 3; i++)
        memcpy(s_mem + 0x3000 + 4 * i, &argb, 4);
    m(0x1720, 0x2000);
    m(0x1760, 2 | (3 << 4) | (12 << 8));
    m(0x172C, 0x3000);
    m(0x176C, 0 | (4 << 4) | (4 << 8));
    m(0x17FC, 5);
    m(0x1810, 2u << 24);
    m(0x17FC, 0);
}

static void surface(uint32_t format, uint32_t w, uint32_t h, uint32_t pitch)
{
    m(0x0208, format);
    m(0x0200, w << 16);
    m(0x0204, h << 16);
    m(0x020C, pitch);
    m(0x0210, FB);
}

static uint32_t pixel(uint32_t x, uint32_t y)
{
    uint32_t v;
    memcpy(&v, s_mem + FB + y * W * 4 + x * 4, 4);
    return v & 0x00FFFFFFu;
}

int main(void)
{
    uint32_t x, y, wrong;

    g_xbox_mem_offset = xbox_GetMemoryOffset();
    nv2a_gpu_backend_register(&s_recorder);
    surface(0x0108, W, H, W * 4);               /* A8R8G8B8, linear */

    /* Nothing sent: the surface clip alone. */
    clear(0);
    CHECK(is(s_clear, 0, 0, W, H));
    draw(0);
    CHECK(s_drawable && is(s_draw, 0, 0, W, H));

    /* A view in the window clip, the surface clip whole. */
    m(0x02B4, 0);
    window(0, 8, 4, 24, 12);
    clear_rect(8, 4, 24, 12);
    clear(0);
    draw(0);
    CHECK(is(s_clear, 8, 4, 24, 12));
    CHECK(s_drawable && is(s_draw, 8, 4, 24, 12));

    /* The other library: the view in the surface clip, the window clip open
     * and one past the surface. */
    m(0x0200, 8u | 16u << 16);
    m(0x0204, 4u | 8u << 16);
    m(0x02C0, W << 16);
    m(0x02E0, H << 16);
    draw(0);
    CHECK(s_drawable && is(s_draw, 8, 4, 24, 12));

    /* A clear rect past a linear surface's clip stays within it. */
    clear_rect(0, 0, W, H);
    clear(0);
    CHECK(is(s_clear, 8, 4, 24, 12));

    /* Two rectangles: at least both. Then one, which replaces both. */
    surface(0x0108, W, H, W * 4);
    window(0, 2, 2, 6, 6);
    window(1, 20, 10, 24, 14);
    draw(0);
    CHECK(s_drawable && is(s_draw, 2, 2, 24, 14));
    window(0, 2, 2, 6, 6);
    draw(0);
    CHECK(s_drawable && is(s_draw, 2, 2, 6, 6));

    /* Outside the surface: nothing to draw. */
    window(0, W + 4, 0, W + 8, 4);
    draw(0);
    CHECK(!s_drawable);

    /* Logical pixels: 2x1 anti-aliasing doubles x, in the draw and the clear. */
    surface(0x1108, W, H, W * 8);
    window(0, 8, 4, 24, 12);
    clear_rect(8, 4, 24, 12);
    clear(0);
    draw(0);
    CHECK(is(s_clear, 16, 4, 48, 12));
    CHECK(s_drawable && is(s_draw, 16, 4, 48, 12));

    /* A swizzled surface's clear is not bounded by its clip. */
    surface(0x05050208, W - 4, H - 4, W * 4);
    clear_rect(0, 0, W, H);
    clear(0);
    CHECK(is(s_clear, 0, 0, W, H));

    /* The CPU path, pixel for pixel: a frame, then a view inside it. */
    nv2a_gpu_backend_register(NULL);
    surface(0x0108, W, H, W * 4);
    window(0, 0, 0, W, H);
    clear_rect(0, 0, W, H);
    clear(0xFF000000u);
    draw(0xFF00FF00u);
    window(0, 8, 4, 24, 12);
    clear_rect(8, 4, 28, 14);
    clear(0xFFFF0000u);
    draw(0xFF0000FFu);
    for (wrong = 0, y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            uint32_t want = x >= 8 && x < 24 && y >= 4 && y < 12 ? 0x0000FFu
                          : x >= 8 && x < 28 && y >= 4 && y < 14 ? 0xFF0000u : 0x00FF00u;
            wrong += pixel(x, y) != want;
        }
    if (wrong)
        fprintf(stderr, "  %u wrong pixels\n", wrong);
    CHECK(wrong == 0);

    CHECK(s_clears == 5 && s_draws == 7);
    if (!s_fail)
        puts("NV2A window clip and clear rect: ok");
    return s_fail;
}
