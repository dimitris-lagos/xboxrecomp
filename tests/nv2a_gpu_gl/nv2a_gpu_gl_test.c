/*
 * Standalone regression test for the NV2A OpenGL back end (nv2a_gl.c).
 *
 *   - clears a 64x48 surface to 0xFF336699 and reads it back;
 *   - clears a rectangle and checks a pixel inside and one outside (rows
 *     counted from the guest's top: row 0 is the first row read back);
 *   - draws a SCREEN quad in the diffuse colour;
 *   - draws a textured SCREEN quad (decoded texture, normalized coordinates)
 *     and checks the texel orientation;
 *   - samples one surface from another (render to texture): a surface
 *     cleared green with a red top-left corner, drawn into a second surface
 *     with texel coordinates;
 *   - culls back faces with the guest's winding;
 *   - runs a vertex program with relative constant reads (c[a0.x + n]);
 *   - runs a 2-slot MOV program with a D3DCOLOR attribute and swaps x/z when
 *     the BGRA extension is unavailable;
 *   - flips without a window.
 *
 * The back end is used through its vtable: nv2a_gpu_backend_register() and
 * the executor's texture decoders are stubbed. Prints PASS/FAIL per check;
 * returns 77 when no OpenGL driver with pbuffers is present.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "nv2a_gl.h"
#include "nv2a_gpu_backend.h"
#include "nv2a_combiner.h"
#include "nv2a_gl_rcfp.h"
#include "nv2a_d3d9_vs11.h"

void nv2a_gpu_backend_register(const Nv2aGpuBackend *b) { (void)b; }

int nv2a_gpu_decode_texture(const Nv2aGpuTexture *tex, uint32_t *argb_out)
{
    (void)tex; (void)argb_out;
    return 0;
}

/* 4x4: the top-left 2x2 texels (rows 0-1) white, the rest blue. */
static int checker(const Nv2aGpuTexture *tex, uint32_t *out)
{
    uint32_t x, y;
    for (y = 0; y < tex->height; y++)
        for (x = 0; x < tex->width; x++)
            out[y * tex->width + x] = (x < tex->width / 2 && y < tex->height / 2)
                                      ? 0xFFFFFFFFu : 0xFF0000FFu;
    return 1;
}

static int s_fail;

static void set_field(uint32_t *ins, int dw, int lo, int width, uint32_t v)
{
    uint32_t m = ((1u << width) - 1u) << lo;
    ins[dw] = (ins[dw] & ~m) | ((v << lo) & m);
}

/* a0 = v9.x; oPos = v0; R0 = c[a0 + 100]; oD0 = R0 + c[5] (final). With
 * v9 = 2, c[102] red and c[5] blue the quad is magenta; c[100] is green, so
 * an a0 of 0 draws cyan. */
static void relative_program(uint32_t (*prog)[4], float (*consts)[4])
{
    memset(prog, 0, 4 * 4 * sizeof(uint32_t));
    set_field(prog[0], 1, 21, 4, 13);       /* MAC ARL a0, v9.x */
    set_field(prog[0], 2, 26, 2, 2);
    set_field(prog[0], 1, 9, 4, 9);
    set_field(prog[0], 3, 3, 8, 0xFF);
    set_field(prog[1], 1, 21, 4, 1);        /* MAC MOV oPos, v0 */
    set_field(prog[1], 2, 26, 2, 2);
    set_field(prog[1], 1, 9, 4, 0);
    set_field(prog[1], 1, 0, 8, 0x1B);
    set_field(prog[1], 3, 12, 4, 0xF);
    set_field(prog[1], 3, 11, 1, 1);
    set_field(prog[1], 3, 3, 8, 0);
    set_field(prog[2], 1, 21, 4, 1);        /* MAC MOV R0, c[a0 + 100] */
    set_field(prog[2], 2, 26, 2, 3);
    set_field(prog[2], 1, 13, 8, 100);
    set_field(prog[2], 3, 1, 1, 1);         /* relative */
    set_field(prog[2], 1, 0, 8, 0x1B);
    set_field(prog[2], 3, 20, 4, 0);
    set_field(prog[2], 3, 24, 4, 0xF);
    set_field(prog[2], 3, 3, 8, 0xFF);
    set_field(prog[3], 1, 21, 4, 3);        /* MAC ADD oD0, R0, c[5] (final) */
    set_field(prog[3], 2, 26, 2, 1);
    set_field(prog[3], 2, 28, 4, 0);
    set_field(prog[3], 1, 0, 8, 0x1B);
    set_field(prog[3], 3, 28, 2, 3);
    set_field(prog[3], 1, 13, 8, 5);
    set_field(prog[3], 2, 2, 8, 0x1B);
    set_field(prog[3], 3, 12, 4, 0xF);
    set_field(prog[3], 3, 11, 1, 1);
    set_field(prog[3], 3, 3, 8, 3);
    set_field(prog[3], 3, 0, 1, 1);
    memset(consts, 0, 192 * 4 * sizeof(float));
    consts[100][1] = 1.0f; consts[100][3] = 1.0f;
    consts[101][3] = 1.0f;
    consts[102][0] = 1.0f; consts[102][3] = 1.0f;
    consts[5][2] = 1.0f;
}

/* Stage textures for the combiner test: one colour per stage, by address
 * (each configuration uses new addresses: the cache decodes once a frame). */
static uint32_t s_stage_argb[2];

static int stage_colours(const Nv2aGpuTexture *tex, uint32_t *out)
{
    uint32_t i, c = s_stage_argb[tex->offset >= 0x00800000u ? 1 : 0];
    for (i = 0; i < tex->width * tex->height; i++)
        out[i] = c;
    return 1;
}

static uint32_t rnd(uint32_t *st)
{
    *st = *st * 1664525u + 1013904223u;
    return *st >> 8;
}

static uint32_t rnd_in(uint32_t *st, int final)
{
    static const uint8_t regs[] = { 0, 1, 2, 4, 5, 8, 9, 12, 13, 14, 15 };
    uint32_t r = regs[rnd(st) % (final ? 11u : 9u)];
    return r | ((rnd(st) & 1) << 4) | ((final ? (rnd(st) & 1) : (rnd(st) % 8)) << 5);
}

static uint32_t rnd_out(uint32_t *st)
{
    static const uint8_t regs[] = { 0, 0, 12, 13, 12, 4, 8 };
    return regs[rnd(st) % 7];
}

static Nv2aGpuSurface surface(uint32_t va, uint32_t zeta, uint32_t w, uint32_t h)
{
    Nv2aGpuSurface s;
    memset(&s, 0, sizeof s);
    s.color_va = va;
    s.zeta_va = zeta;
    s.zeta_format = zeta ? 2 : 0;
    s.width = w;
    s.height = h;
    s.bytes_per_pixel = 4;
    return s;
}

static Nv2aGpuClear clear_of(uint32_t flags, uint32_t argb, uint32_t x0, uint32_t y0,
                             uint32_t x1, uint32_t y1)
{
    Nv2aGpuClear c;
    memset(&c, 0, sizeof c);
    c.flags = flags;
    c.argb = argb;
    c.x0 = x0; c.y0 = y0; c.x1 = x1; c.y1 = y1;
    return c;
}

/* A SCREEN quad (x0,y0)-(x1,y1) in `rgba`, with coordinates `tc` (8 floats,
 * corners in the order of the positions) in attribute 9 when given. */
static void quad(Nv2aGpuDraw *d, float *pos, float *tc, float x0, float y0, float x1, float y1,
                 const float rgba[4])
{
    static const uint32_t idx[4] = { 0, 1, 2, 3 };
    float p[12];
    p[0] = x0; p[1] = y0; p[2] = 0; p[3] = x1; p[4] = y0; p[5] = 0;
    p[6] = x1; p[7] = y1; p[8] = 0; p[9] = x0; p[10] = y1; p[11] = 0;
    memcpy(pos, p, sizeof p);
    memset(d, 0, sizeof *d);
    d->primitive = 8;                           /* quads */
    d->indices = idx;
    d->index_count = 4;
    d->vertex_count = 4;
    d->attr[0].type = 2; d->attr[0].size = 3; d->attr[0].stride = 12;
    d->attr[0].data = (const uint8_t *)pos; d->attr[0].span = 48;
    memcpy(d->attr[3].current, rgba, 4 * sizeof(float));
    if (tc) {
        d->attr[9].type = 2; d->attr[9].size = 2; d->attr[9].stride = 8;
        d->attr[9].data = (const uint8_t *)tc; d->attr[9].span = 32;
    }
    d->xf.mode = NV2A_GPU_XF_SCREEN;
    d->xf.color_attr = 3;
    d->xf.texcoord_attr = 9;
}

static void check(const char *what, int ok)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    s_fail |= !ok;
}

/* Runtime services the back end reaches (guest memory, write tracking, the
 * video overlay registers): not linked here. No range is tracked, so the back
 * end compares bytes; there is no overlay. */
#include <stdbool.h>
#include <stddef.h>
uint32_t g_xbox_contig_size = 64u << 20;
ptrdiff_t xbox_GetMemoryOffset(void) { return 0; }
uintptr_t xbox_GuestHostAddress(uint32_t va) { return (uintptr_t)va; }
int guest_dirty_watch(const void *p, size_t n, uint64_t *sig)
{ (void)p; (void)n; (void)sig; return 0; }
int guest_dirty_changed(const void *p, size_t n, uint64_t sig)
{ (void)p; (void)n; (void)sig; return 1; }
bool nv2a_hook_pvideo_snapshot(uint32_t regs[0x1000 / 4]) { (void)regs; return false; }
void nv2a_hook_pvideo_consume(unsigned bank) { (void)bank; }

int main(void)
{
    const Nv2aGpuBackend *b;
    static uint32_t px[64 * 48];
    static const float white[4] = { 1, 1, 1, 1 }, red[4] = { 1, 0, 0, 1 };
    Nv2aGpuSurface s1 = surface(0x1000, 0x2000, 64, 48), s2 = surface(0x9000, 0, 64, 48);
    Nv2aGpuClear c;
    Nv2aGpuDraw d;
    float pos[12];
    uint32_t i;
    int ok;

    /* the GeForce3/4 path: D3DCOLOR without vertex_array_bgra (read before
     * the back end initialises) */
    _putenv("RECOMP_NV2A_GL_NO_BGRA_EXT=1");
    b = nv2a_gl_backend();
    c = clear_of(0xF3, 0xFF336699u, 0, 0, 64, 48);
    b->clear(&s1, NULL, &c);
    if (nv2a_gl_read_surface(0x1000, 0, 0, 64, 48, px) != 0) {
        printf("skip: no OpenGL driver with pbuffer render targets\n");
        return 77;
    }
    for (ok = 1, i = 0; i < 64 * 48; i++)
        if (px[i] != 0xFF336699u) { ok = 0; break; }
    if (!ok)
        printf("  pixel %u is 0x%08X\n", i, px[i]);
    check("clear 64x48 to 0xFF336699 and read back", ok);

    c = clear_of(0xF0, 0xFFFF0000u, 8, 4, 24, 12);  /* rows 4..11 */
    b->clear(&s1, NULL, &c);
    nv2a_gl_read_surface(0x1000, 0, 0, 64, 48, px);
    ok = px[5 * 64 + 10] == 0xFFFF0000u && px[20 * 64 + 10] == 0xFF336699u
         && px[2 * 64 + 10] == 0xFF336699u;
    if (!ok)
        printf("  row 5: 0x%08X, row 20: 0x%08X, row 2: 0x%08X\n", px[5 * 64 + 10],
               px[20 * 64 + 10], px[2 * 64 + 10]);
    check("clear a rectangle (guest rows 4-11)", ok);

    quad(&d, pos, NULL, 10, 10, 50, 40, red);
    c = clear_of(0xF0, 0xFF000000u, 0, 0, 64, 48);
    b->clear(&s2, NULL, &c);
    b->draw(&s2, &d);
    nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
    ok = px[25 * 64 + 30] == 0xFFFF0000u && px[5 * 64 + 5] == 0xFF000000u;
    if (!ok)
        printf("  inside 0x%08X outside 0x%08X\n", px[25 * 64 + 30], px[5 * 64 + 5]);
    check("SCREEN quad in the diffuse colour", ok);

    {
        float tc[8] = { 0, 0, 1, 0, 1, 1, 0, 1 };
        nv2a_gl_set_texture_decoder(checker);
        quad(&d, pos, tc, 10, 10, 50, 40, white);
        d.textured = 1;
        d.tex[0].valid = 1; d.tex[0].enabled = 1; d.tex[0].normalized = 1;
        d.tex[0].width = 4; d.tex[0].height = 4; d.tex[0].color = 0x06;
        d.tex[0].offset = 0x00100000; d.tex[0].addr_u = 3; d.tex[0].addr_v = 3;
        d.tex[0].levels = 1;
        b->clear(&s2, NULL, &c);
        b->draw(&s2, &d);
        nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
        /* the quad's top rows (guest y 10..24) and left half sample texel
         * rows 0-1: white; its right half and bottom blue */
        ok = px[15 * 64 + 15] == 0xFFFFFFFFu && px[15 * 64 + 45] == 0xFF0000FFu
             && px[35 * 64 + 15] == 0xFF0000FFu;
        if (!ok)
            printf("  (15,15) 0x%08X (45,15) 0x%08X (15,35) 0x%08X\n", px[15 * 64 + 15],
                   px[15 * 64 + 45], px[35 * 64 + 15]);
        check("textured quad: texel rows from the top", ok);
    }

    {
        /* surface 1 green with a red block at guest rows 0-11, cols 0-15;
         * drawn into surface 2 through texel coordinates (linear) */
        float tc[8] = { 0, 0, 64, 0, 64, 48, 0, 48 };
        c = clear_of(0xF0, 0xFF00FF00u, 0, 0, 64, 48);
        b->clear(&s1, NULL, &c);
        c = clear_of(0xF0, 0xFFFF0000u, 0, 0, 16, 12);
        b->clear(&s1, NULL, &c);
        quad(&d, pos, tc, 0, 0, 64, 48, white);
        d.textured = 1;
        d.tex[0].valid = 1; d.tex[0].enabled = 1; d.tex[0].normalized = 0;
        d.tex[0].width = 64; d.tex[0].height = 48; d.tex[0].color = 0x12;
        d.tex[0].offset = 0x1000; d.tex[0].addr_u = 3; d.tex[0].addr_v = 3;
        c = clear_of(0xF0, 0xFF000000u, 0, 0, 64, 48);
        b->clear(&s2, NULL, &c);
        b->draw(&s2, &d);
        nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
        ok = px[4 * 64 + 4] == 0xFFFF0000u && px[30 * 64 + 40] == 0xFF00FF00u;
        if (!ok)
            printf("  (4,4) 0x%08X (40,30) 0x%08X\n", px[4 * 64 + 4], px[30 * 64 + 40]);
        check("one surface sampled from another (render to texture)", ok);
    }

    {
        /* (10,10) (50,10) (50,40) (10,40) runs clockwise on the guest's
         * y-down screen. Front CW (0x900), cull back: drawn; cull front:
         * not drawn. */
        Nv2aRenderState rs;
        memset(&rs, 0, sizeof rs);
        rs.color_mask = 0x01010101u;
        rs.cull_enable = 1;
        rs.front_face = 0x900;
        rs.cull_face = 0x405;
        quad(&d, pos, NULL, 10, 10, 50, 40, red);
        d.state = &rs;
        c = clear_of(0xF0, 0xFF000000u, 0, 0, 64, 48);
        b->clear(&s2, NULL, &c);
        b->draw(&s2, &d);
        nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
        ok = px[25 * 64 + 30] == 0xFFFF0000u;
        rs.cull_face = 0x404;
        b->clear(&s2, NULL, &c);
        b->draw(&s2, &d);
        nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
        ok = ok && px[25 * 64 + 30] == 0xFF000000u;
        check("culling follows the guest's winding", ok);
    }

    {
        /* A vertex program that indexes its constants with a0 */
        static uint32_t prog[NV2A_GPU_PROGRAM_SLOTS][4];
        static float consts[NV2A_GPU_CONSTANTS][4];
        static const uint32_t idx[4] = { 0, 1, 2, 3 };
        Nv2aRenderState rs;
        memset(prog, 0, sizeof prog);
        relative_program(prog, consts);
        quad(&d, pos, NULL, 10, 10, 50, 40, white);
        memset(&rs, 0, sizeof rs);
        rs.color_mask = 0x01010101u;
        d.state = &rs;
        d.indices = idx;
        d.attr[0].current[3] = 1.0f;
        d.attr[9].current[0] = 2.0f; d.attr[9].current[3] = 1.0f;     /* a0 = 2 */
        d.xf.mode = NV2A_GPU_XF_PROGRAM;
        d.xf.program = (const uint32_t (*)[4])prog;
        d.xf.program_start = 0;
        d.xf.constants = (const float (*)[4])consts;
        c = clear_of(0xF0, 0xFF000000u, 0, 0, 64, 48);
        b->clear(&s2, NULL, &c);
        b->draw(&s2, &d);
        nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
        ok = px[25 * 64 + 30] == 0xFFFF00FFu && px[5 * 64 + 5] == 0xFF000000u;
        if (!ok)
            printf("  inside 0x%08X (expected 0xFFFF00FF) outside 0x%08X\n", px[25 * 64 + 30],
                   px[5 * 64 + 5]);
        check("vertex program with relative constant reads (ARB_vertex_program)", ok);
    }

    {
        /* A 2-slot MOV program: MOV oPos, v0; MOV oD0, v3 (final). Attribute 3
         * is a D3DCOLOR array; without GL_EXT/ARB_vertex_array_bgra the bytes
         * arrive as B,G,R,A -> x,y,z,w and the back end swaps x and z in the
         * generated ARB text. 0xFF0000FF is blue (B=A=0xFF, R=G=0x00); red
         * would mean the swap was omitted. */
        static uint32_t prog[NV2A_GPU_PROGRAM_SLOTS][4];
        static float consts[NV2A_GPU_CONSTANTS][4];
        static const uint32_t idx[4] = { 0, 1, 2, 3 };
        Nv2aRenderState rs;
        static const uint32_t color[4] = { 0xFF0000FFu, 0xFF0000FFu, 0xFF0000FFu, 0xFF0000FFu };
        memset(prog, 0, sizeof prog);
        set_field(prog[0], 1, 21, 4, 1);       /* MAC MOV oPos, v0 */
        set_field(prog[0], 2, 26, 2, 2);
        set_field(prog[0], 1, 9, 4, 0);
        set_field(prog[0], 1, 0, 8, 0x1B);
        set_field(prog[0], 3, 12, 4, 0xF);
        set_field(prog[0], 3, 11, 1, 1);
        set_field(prog[0], 3, 3, 8, 0);
        set_field(prog[1], 1, 21, 4, 1);       /* MAC MOV oD0, v3 (final) */
        set_field(prog[1], 2, 26, 2, 2);
        set_field(prog[1], 1, 9, 4, 3);
        set_field(prog[1], 1, 0, 8, 0x1B);
        set_field(prog[1], 3, 12, 4, 0xF);
        set_field(prog[1], 3, 11, 1, 1);
        set_field(prog[1], 3, 3, 8, 3);
        set_field(prog[1], 3, 0, 1, 1);
        memset(consts, 0, sizeof consts);
        quad(&d, pos, NULL, 10, 10, 50, 40, white);
        memset(&rs, 0, sizeof rs);
        rs.color_mask = 0x01010101u;
        d.state = &rs;
        d.indices = idx;
        d.attr[0].current[3] = 1.0f;
        d.attr[3].type = 0; d.attr[3].size = 4; d.attr[3].stride = 4;
        d.attr[3].data = (const uint8_t *)color; d.attr[3].span = 16;
        d.xf.mode = NV2A_GPU_XF_PROGRAM;
        d.xf.program = (const uint32_t (*)[4])prog;
        d.xf.program_start = 0;
        d.xf.constants = (const float (*)[4])consts;
        c = clear_of(0xF0, 0xFF000000u, 0, 0, 64, 48);
        b->clear(&s2, NULL, &c);
        b->draw(&s2, &d);
        nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
        ok = px[25 * 64 + 30] == 0xFF0000FFu && px[5 * 64 + 5] == 0xFF000000u;
        if (!ok)
            printf("  inside 0x%08X (expected 0xFF0000FF) outside 0x%08X\n", px[25 * 64 + 30],
                   px[5 * 64 + 5]);
        check("vertex program with D3DCOLOR attribute (no BGRA ext)", ok);
    }

    {
        /* Random combiner configurations through the fragment-program path,
         * against the executor's evaluator on the same constant inputs. */
        static const float fog0[4] = { 0, 0, 0, 1 }, zero4[4] = { 0, 0, 0, 0 };   /* fog: none */
        static const uint8_t scales[] = { 0x00, 0x08, 0x10, 0x18, 0x20, 0x30 };
        uint32_t st = 12345u, cfg, differ = 0, worst = 0;
        Nv2aGpuSurface sc = surface(0x5000, 0, 16, 16);
        nv2a_gl_set_texture_decoder(stage_colours);
        for (cfg = 0; cfg < 300; cfg++) {
            Nv2aCombiner rc;
            float v0[4], t[4][4], want[4];
            uint32_t k, n, pxl, ch;
            memset(&rc, 0, sizeof rc);
            memset(t, 0, sizeof t);
            n = 1 + rnd(&st) % 4;
            rc.control = n | ((rnd(&st) & 1) << 8) | ((rnd(&st) & 1) << 12) | ((rnd(&st) & 1) << 16);
            rc.stage_program = 1u | (1u << 5);
            for (k = 0; k < 8; k++) {
                rc.factor0[k] = rnd(&st) | (rnd(&st) << 24);
                rc.factor1[k] = rnd(&st) | (rnd(&st) << 24);
            }
            for (k = 0; k < n; k++) {
                uint32_t fl = scales[rnd(&st) % 6] | (rnd(&st) % 3 == 0 ? 4u : 0u);
                uint32_t afl = scales[rnd(&st) % 6] | (rnd(&st) % 3 == 0 ? 4u : 0u);
                if (rnd(&st) % 4 == 0) fl |= 1;
                if (rnd(&st) % 4 == 0) fl |= 2;
                if (rnd(&st) % 6 == 0) fl |= 0x80;
                if (rnd(&st) % 6 == 0) fl |= 0x40;
                rc.color_icw[k] = (rnd_in(&st, 0) << 24) | (rnd_in(&st, 0) << 16)
                                | (rnd_in(&st, 0) << 8) | rnd_in(&st, 0);
                rc.alpha_icw[k] = (rnd_in(&st, 0) << 24) | (rnd_in(&st, 0) << 16)
                                | (rnd_in(&st, 0) << 8) | rnd_in(&st, 0);
                rc.color_ocw[k] = (fl << 12) | (rnd_out(&st) << 8) | (rnd_out(&st) << 4) | rnd_out(&st);
                rc.alpha_ocw[k] = (afl << 12) | (rnd_out(&st) << 8) | (rnd_out(&st) << 4) | rnd_out(&st);
            }
            if (rnd(&st) & 1) {
                rc.final0 = (rnd_in(&st, 1) << 24) | (rnd_in(&st, 1) << 16) | (rnd_in(&st, 1) << 8)
                          | rnd_in(&st, 1);
                rc.final1 = ((rnd_in(&st, 0) & 0x1F) << 24) | ((rnd_in(&st, 0) & 0x1F) << 16)
                          | (rnd_in(&st, 0) << 8) | (rnd(&st) & 0xE0);
                rc.final_c0 = rnd(&st) | (rnd(&st) << 24);
                rc.final_c1 = rnd(&st) | (rnd(&st) << 24);
            }
            s_stage_argb[0] = rnd(&st) | (rnd(&st) << 24);
            s_stage_argb[1] = rnd(&st) | (rnd(&st) << 24);
            nv2a_rc_unpack(s_stage_argb[0], t[0]);
            nv2a_rc_unpack(s_stage_argb[1], t[1]);
            nv2a_rc_unpack(rnd(&st) | (rnd(&st) << 24), v0);
            {
                float tc[8] = { 0, 0, 1, 0, 1, 1, 0, 1 };
                quad(&d, pos, tc, 0, 0, 16, 16, v0);
                d.textured = 1;
                d.combiner = &rc;
                d.combiner_active = 1;
                for (k = 0; k < 2; k++) {
                    d.tex[k].valid = 1; d.tex[k].enabled = 1; d.tex[k].normalized = 1;
                    d.tex[k].width = 2; d.tex[k].height = 2; d.tex[k].color = 0x06;
                    d.tex[k].offset = (k ? 0x00800000u : 0x00100000u) + cfg * 0x1000u;
                    d.tex[k].addr_u = 3; d.tex[k].addr_v = 3; d.tex[k].levels = 1;
                }
                b->draw(&sc, &d);
            }
            nv2a_rc_eval(&rc, v0, zero4, fog0, (const float (*)[4])t, want);
            if (nv2a_gl_read_surface(0x5000, 8, 8, 1, 1, &pxl) != 0)
                break;
            for (ch = 0; ch < 4; ch++) {
                static const int sh[4] = { 16, 8, 0, 24 };
                int got = (int)((pxl >> sh[ch]) & 0xFF);
                int exp = (int)(want[ch] * 255.0f + 0.5f);
                uint32_t dd = (uint32_t)(got > exp ? got - exp : exp - got);
                if (dd > worst) worst = dd;
                if (dd > 3) {
                    if (differ == 0 && getenv("GLTEST_DUMP")) {
                        static char txt[65536];
                        uint8_t kinds[4] = { 1, 1, 0, 0 };
                        uint32_t q;
                        for (q = 0; q < n; q++)
                            printf("  stage %u: c %08X/%08X a %08X/%08X\n", q, rc.color_icw[q],
                                   rc.color_ocw[q], rc.alpha_icw[q], rc.alpha_ocw[q]);
                        printf("  final %08X/%08X v0 %.3f %.3f %.3f %.3f t0a %.3f t1a %.3f\n",
                               rc.final0, rc.final1, v0[0], v0[1], v0[2], v0[3], t[0][3], t[1][3]);
                        if (nv2a_rcfp_text(&rc, kinds, 0, txt, sizeof txt))
                            printf("%s", txt);
                    }
                    if (getenv("GLTEST_CAT")) {
                        uint32_t q, muxes = 0, dots = 0, b2a = 0;
                        for (q = 0; q < n; q++) {
                            muxes |= ((rc.color_ocw[q] >> 14) | (rc.alpha_ocw[q] >> 14)) & 1;
                            dots |= (rc.color_ocw[q] >> 12) & 3;
                            b2a |= (rc.color_ocw[q] >> 18) & 3;
                        }
                        printf("  cat: n %u final %u mux %u (msb %u) dots %u b2a %u ch %u d %u\n", n,
                               rc.final0 || rc.final1, muxes, (rc.control >> 8) & 1, dots, b2a, ch, dd);
                    }
                    if (differ < 3)
                        printf("  config %u: channel %u got %d want %d (control %08X)\n", cfg, ch,
                               got, exp, rc.control);
                    differ++;
                    break;
                }
            }
        }
        printf("  combiners as fragment programs: %u of 300 differ (largest difference %u)\n",
               differ, worst);
        check("random register-combiner configurations against the evaluator", differ == 0);
    }

    {
        Nv2aGpuSurface f = surface(0x1000, 0, 64, 48);
        b->flip(&f);
        check("flip without a window", 1);
    }
    printf("%s\n", s_fail ? "FAIL: some checks failed" : "PASS: all checks passed");
    return s_fail;
}
