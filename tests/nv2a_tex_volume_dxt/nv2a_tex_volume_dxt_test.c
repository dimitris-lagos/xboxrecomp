/* DXT volume textures through nv2a_gpu_decode_texture_level.
 *
 * A compressed volume keeps up to four slices together: each 4x4 block of a
 * group's first slice is followed by the same block of the group's other
 * slices, and groups of four slices follow one another. The whole-image
 * decoder must read that layout (it used to refuse volumes, which then went
 * through the per-texel sampler at ~100 ms for a 512x512x2 image).
 *
 * Random DXT1, DXT3 and DXT5 blocks, volumes 2, 4 and 8 slices deep and a
 * plain 2D image; every texel is compared with d3d8_dxt_decode_texel on the
 * block the layout above names.
 *
 * Harness as tests/nv2a_tex_filter: the executor linked alone. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"
#include "nv2a_gpu_backend.h"
#include "d3d/d3d8_swizzle.h"

#define TEX_AT    0x10000u
#define MEM_BYTES 0x100000u
static uint8_t s_mem[MEM_BYTES];

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_contig_size = 64u << 20;
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
int xbox_Nv2aSwMethodEnabled(void) { return 0; }
int xbox_Nv2aSwMethodRaise(uint32_t subch, uint32_t method, uint32_t param,
                           uint32_t timeout_ms)
{ (void)subch; (void)method; (void)param; (void)timeout_ms; return 0; }
void recomp_snapshot_note_frame(void) {}
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
uint32_t xbox_Nv2aFenceWordVa(void) { return 0; }
int nv2a_pb_dma_walk(void) { return 1; }
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_Nv2aFrameCounterFlip(void) {}
int nv2a_pb_scan_in_call(void) { return 0; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }
ptrdiff_t g_xbox_mem_offset;             /* set from xbox_GetMemoryOffset in main */
void host_stacks_log(const char *tag, unsigned long focus_tid, int all)
{ (void)tag; (void)focus_tid; (void)all; }
unsigned long recomp_snapshot_frames(void) { return 0; }
int xbox_HostSpinAllowed(void) { return 1; }

static uint32_t s_seed = 12345u;
static uint32_t rnd(void) { s_seed = s_seed * 1103515245u + 12345u; return s_seed >> 8; }

#define GUARD 0xDEADBEEFu

/* `off`: texels the output starts past an aligned address. */
static int check_at(uint32_t fmt, uint32_t w, uint32_t h, uint32_t d, uint32_t off)
{
    const uint32_t bb = d3d8_format_dxt_block_bytes(fmt), bw = (w + 3) / 4, bh = (h + 3) / 4;
    const uint32_t bd = d < 4 ? d : 4;
    const size_t bytes = (size_t)bw * bh * d * bb;
    const size_t texels = (size_t)w * h * d;
    uint32_t *mem = calloc(texels + 8, sizeof *mem), *out = mem ? mem + 1 + off : NULL, x, y, z, bad = 0;
    Nv2aGpuTexture tex;
    size_t i;

    for (i = 0; i < bytes; i++)
        s_mem[TEX_AT + i] = (uint8_t)rnd();
    memset(&tex, 0, sizeof tex);
    tex.valid = 1;
    tex.offset = TEX_AT;
    tex.width = w;
    tex.height = h;
    tex.color = fmt;
    tex.normalized = 1;
    tex.levels = 1;
    tex.depth = d;
    if (out)
        out[-1] = out[texels] = GUARD;
    if (!out || !nv2a_gpu_decode_texture_level(&tex, 0, out)) {
        printf("FAIL fmt 0x%02X %ux%ux%u: not decoded\n", fmt, w, h, d);
        free(mem);
        return 1;
    }
    for (z = 0; z < d; z++)
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                const uint8_t *blk = s_mem + TEX_AT
                    + ((((size_t)(z / bd) * bh + y / 4) * bw + x / 4) * bd + z % bd) * bb;
                uint32_t want = 0;
                d3d8_dxt_decode_texel(blk, fmt, x & 3, y & 3, 4, &want);
                if (out[((size_t)z * h + y) * w + x] != want)
                    bad++;
            }
    if (out[-1] != GUARD || out[texels] != GUARD)
        bad++;
    printf("%s fmt 0x%02X %ux%ux%u +%u: %u texels differ\n", bad ? "FAIL" : "ok  ", fmt, w, h, d, off, bad);
    free(mem);
    return bad != 0;
}

static int check(uint32_t fmt, uint32_t w, uint32_t h, uint32_t d)
{
    return check_at(fmt, w, h, d, 0);
}

int main(void)
{
    static const uint32_t fmts[] = { 0x0C, 0x0E, 0x0F };
    static const uint32_t depths[] = { 1, 2, 4, 8 };
    int fail = 0;
    unsigned f, k;

    g_xbox_mem_offset = xbox_GetMemoryOffset();
    for (f = 0; f < 3; f++)
        for (k = 0; k < 4; k++)
            fail |= check(fmts[f], 16, 8, depths[k]);
    fail |= check(0x0F, 32, 32, 2);
    /* Sizes that end inside a block, rows longer than the decoder does at
     * once, and images large enough to be written past the caches, from
     * every place in a 16-byte line. */
    for (f = 0; f < 3; f++) {
        fail |= check(fmts[f], 1, 1, 1);
        fail |= check(fmts[f], 5, 3, 3);
        fail |= check(fmts[f], 518, 6, 2);
        for (k = 0; k < 4; k++)
            fail |= check_at(fmts[f], 518, 130, 1, k);
    }
    fail |= check(0x0F, 512, 512, 2);
    printf(fail ? "FAILED\n" : "PASSED\n");
    return fail;
}
