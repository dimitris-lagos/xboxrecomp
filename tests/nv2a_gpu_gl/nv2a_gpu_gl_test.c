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
 *   - at RECOMP_RESOLUTION=960 (run with the argument 960): draws at twice the
 *     guest's size, and keeps a surface's pixels when its size changes;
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
#include <windows.h>
#include <GL/gl.h>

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

static int offset_colour(const Nv2aGpuTexture *tex, uint32_t *out)
{
    uint32_t i, c = (tex->offset >> 12) * 2654435761u;
    for (i = 0; i < tex->width * tex->height; i++)
        out[i] = c | 0xFF000000u;
    return 1;
}

static uint32_t rnd_in(uint32_t *st, int final)
{
    static const uint8_t regs[] = { 0, 1, 2, 4, 5, 8, 9, 12, 13, 14, 15 };
    uint32_t r = regs[rnd(st) % (final ? 11u : 9u)];
    return r | ((rnd(st) & 1) << 4) | ((final ? (rnd(st) & 1) : (rnd(st) % 8)) << 5);
}

/* v1 read as v0: OpenGL's secondary colour has alpha 1 without a vertex
 * program, where the evaluator is given 0. */
static uint32_t without_v1(uint32_t w)
{
    uint32_t i;
    for (i = 0; i < 32; i += 8)
        if (((w >> i) & 0xF) == 5)
            w ^= 1u << i;
    return w;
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

/* xorshift: every case of a switch comes up, which rnd's low bits do not give */
static uint32_t xs(uint32_t *st)
{
    *st ^= *st << 13;
    *st ^= *st >> 17;
    *st ^= *st << 5;
    return *st >> 4;
}

/* A long random run of draws that change some state, a texture, a combiner
 * constant, the program, its constants or the target between them, into
 * `out`; what the batch says about its state: `gens` 0 nothing (the back end
 * sends everything), 1 the executor's numbers (it leaves out what did not
 * change). Both must come to the same pictures. */
static void state_run(const Nv2aGpuBackend *b, int gens, uint32_t *out)
{
    static uint32_t prog[2][NV2A_GPU_PROGRAM_SLOTS][4];
    static float consts[NV2A_GPU_CONSTANTS][4];
    static const uint32_t idx[4] = { 0, 1, 2, 3 };
    static const uint32_t cmp[4] = { 0x203, 0x207, 0x206, 0x204 };
    static const uint32_t bl[4] = { 1, 0x302, 0x303, 0 };
    const Nv2aGpuSurface s[2] = { surface(0x21000, 0x31000, 64, 48), surface(0x25000, 0x35000, 64, 48) };
    Nv2aRenderState rs;
    Nv2aCombiner rc;
    Nv2aGpuTexture tex[4];
    Nv2aGpuClear c = clear_of(0xF3, 0xFF202020u, 0, 0, 64, 48);
    uint32_t st = 777u, n, k, rg = 1, pg = 1, cg = 1, pi = 0, at = 0;
    float pos[12], tc[8] = { 0, 0, 1, 0, 1, 1, 0, 1 };

    memset(prog, 0, sizeof prog);
    memset(consts, 0, sizeof consts);
    memset(&rs, 0, sizeof rs);
    memset(&rc, 0, sizeof rc);
    memset(tex, 0, sizeof tex);
    for (k = 0; k < 2; k++) {
        set_field(prog[k][0], 1, 21, 4, 1);             /* MOV oPos, v0 */
        set_field(prog[k][0], 2, 26, 2, 2);
        set_field(prog[k][0], 1, 0, 8, 0x1B);
        set_field(prog[k][0], 3, 12, 4, 0xF);
        set_field(prog[k][0], 3, 11, 1, 1);
        set_field(prog[k][1], 1, 21, 4, 1);             /* MOV oD0, c[7] or v3 */
        set_field(prog[k][1], 2, 26, 2, k ? 2 : 3);
        set_field(prog[k][1], 1, k ? 9 : 13, k ? 4 : 8, k ? 3 : 7);
        set_field(prog[k][1], 1, 0, 8, 0x1B);
        set_field(prog[k][1], 3, 12, 4, 0xF);
        set_field(prog[k][1], 3, 11, 1, 1);
        set_field(prog[k][1], 3, 3, 8, 3);
        set_field(prog[k][1], 3, 0, 1, 1);
    }
    rs.color_mask = 0x01010101u;
    rs.depth_func = 0x207;
    rs.alpha_func = 0x207;
    rs.blend_src = 1;
    rs.cull_face = 0x405;
    rs.front_face = 0x900;
    rs.stencil_func = 0x207;
    rs.stencil_func_mask = rs.stencil_write_mask = 0xFF;
    rs.stencil_fail = rs.stencil_zfail = rs.stencil_zpass = 0x1E00;
    rc.control = 1 | 0x11000u;
    rc.stage_program = 1u | 1u << 5;
    rc.color_icw[0] = 0x08040901u;                      /* t0 * v0 + t1 * c0 */
    rc.color_ocw[0] = 0x00000C00u;
    rc.alpha_icw[0] = 0x14300000u;
    rc.alpha_ocw[0] = 0x00000C00u;
    rc.final0 = 0x0000000Cu;
    rc.final1 = 0x00001C80u;
    for (k = 0; k < 2; k++) {
        tex[k].valid = tex[k].enabled = tex[k].normalized = tex[k].levels = tex[k].depth = 1;
        tex[k].width = tex[k].height = 2; tex[k].color = 0x06;
        tex[k].addr_u = tex[k].addr_v = 3;
        tex[k].offset = 0x00300000u + k * 0x1000u;
    }
    nv2a_gl_set_texture_decoder(offset_colour);
    b->clear(&s[0], NULL, &c);
    b->clear(&s[1], NULL, &c);
    for (n = 0; n < 4000; n++) {
        const Nv2aRenderState was = rs;
        const Nv2aCombiner rc_was = rc;
        Nv2aGpuTexture tex_was[4];
        float col[4], x = (float)(xs(&st) % 40), y = (float)(xs(&st) % 30);
        Nv2aGpuDraw d;

        memcpy(tex_was, tex, sizeof tex);
        switch (xs(&st) % 24) {
        case 0: rs.blend_enable ^= 1; break;
        case 1: rs.blend_src = bl[xs(&st) & 3]; rs.blend_dst = bl[xs(&st) & 3]; break;
        case 2: rs.depth_test_enable = xs(&st) % 3 == 0; break;
        case 3: rs.depth_func = cmp[xs(&st) & 3]; break;
        case 4: rs.depth_write ^= 1; break;
        case 5: rs.alpha_test_enable = xs(&st) % 3 == 0; break;
        case 6: rs.alpha_func = cmp[xs(&st) & 3]; rs.alpha_ref = xs(&st) & 0xFF; break;
        case 7: rs.color_mask = xs(&st) % 3 ? 0x01010101u : 0x01000100u; break;
        case 8: rs.cull_enable = xs(&st) % 3 == 0; break;
        case 9: rs.cull_face = xs(&st) & 1 ? 0x404 : xs(&st) % 4 ? 0x405 : 0x408; break;
        case 10: rs.stencil_enable = xs(&st) % 3 == 0; break;
        case 11: rs.stencil_func = cmp[xs(&st) & 3]; rs.stencil_ref = xs(&st) & 3; break;
        case 12: rs.stencil_zpass = xs(&st) & 1 ? 0x1E01 : 0x1E02; break;
        case 13: rs.poly_offset_fill = xs(&st) % 3 == 0; rs.poly_offset_units = (float)(xs(&st) % 3) * 4000.0f; break;
        case 14: case 15: case 16:
            tex[xs(&st) & 1].offset = 0x00300000u + (xs(&st) % 9) * 0x1000u; break;
        case 17: rc.factor0[0] = xs(&st); break;
        case 18: rc.color_icw[0] = xs(&st) & 1 ? 0x08040901u : 0x08200920u; break;
        case 19: rc.stage_program = 1u | (xs(&st) & 1) << 5; break;
        case 20: pi ^= 1; pg++; break;
        case 21: at ^= 1; break;
        case 22: b->clear(&s[at], &rs, &c); break;
        default: break;
        }
        if (memcmp(&was, &rs, sizeof rs) || memcmp(&rc_was, &rc, sizeof rc) || memcmp(tex_was, tex, sizeof tex))
            rg++;
        for (k = 0; k < 3; k++)
            consts[7][k] = (float)(xs(&st) & 0xFF) / 255.0f;
        consts[7][3] = 1.0f;
        cg++;
        for (k = 0; k < 4; k++)
            col[k] = consts[7][k];
        quad(&d, pos, tc, x, y, x + 24.0f, y + 18.0f, col);
        for (k = 0; k < 4; k++)
            pos[3 * k + 2] = (float)(xs(&st) % 5) * 3000.0f * (k ? 0.0f : 1.0f) + 5000000.0f;
        d.state = &rs;
        d.indices = idx;
        d.combiner = &rc;
        d.combiner_active = 1;
        memcpy(d.tex, tex, sizeof tex);
        d.xf.mode = NV2A_GPU_XF_PROGRAM;
        d.xf.program = (const uint32_t (*)[4])prog[pi];
        d.xf.constants = (const float (*)[4])consts;
        if (gens) {
            d.regs_gen = rg;
            d.xf.program_gen = pg;
            d.state_gen = rg + pg + cg;
            d.xf.constants_gen = cg;
            d.xf.constants_gen_ok = 1;
        } else {                                /* a clear elsewhere: the state is sent whole */
            const Nv2aGpuSurface other = surface(0x29000, 0, 64, 48);
            b->clear(&other, NULL, &c);
        }
        b->draw(&s[at], &d);
        if (n % 100 == 99) {
            nv2a_gl_read_surface(0x21000, 0, 0, 64, 48, out);
            nv2a_gl_read_surface(0x25000, 0, 0, 64, 48, out + 64 * 48);
            out += 2 * 64 * 48;
        }
    }
    nv2a_gl_set_texture_decoder(NULL);
}

/* Runtime services the back end reaches (guest memory, write tracking, the
 * video overlay registers): not linked here. No range is tracked, so the back
 * end compares bytes; there is no overlay. */
#include <stdbool.h>
#include <stddef.h>
uint32_t g_xbox_contig_size = 64u << 20;
ptrdiff_t xbox_GetMemoryOffset(void) { return 0; }
uintptr_t xbox_GuestHostAddress(uint32_t va) { return (uintptr_t)va; }
static int s_tracked;                   /* write tracking as a check sets it */
static uint32_t s_writes;
int guest_dirty_watch(const void *p, size_t n, uint64_t *sig)
{ (void)p; (void)n; *sig = s_writes; return s_tracked; }
int guest_dirty_changed(const void *p, size_t n, uint64_t sig)
{ (void)p; (void)n; return !s_tracked || sig != s_writes; }
uint32_t guest_dirty_epoch(void) { return s_writes; }
bool nv2a_hook_pvideo_snapshot(uint32_t regs[0x1000 / 4]) { (void)regs; return false; }
void nv2a_hook_pvideo_consume(unsigned bank) { (void)bank; }

/* frame_times.c reports each flip to the host sampler, which the tests leave out. */
void host_sampler_mark(uint32_t tag) { (void)tag; }
void host_sampler_frame(double ms) { (void)ms; }

static uint32_t face_colour(uint32_t f)
{
    return 0xFF000000u | (f + 1) * 0x002010u | (f & 1 ? 0xFFu : 0);
}

uint32_t nv2a_gpu_texture_face_stride(const Nv2aGpuTexture *tex) { return tex->width * tex->height * 4; }

int nv2a_gpu_decode_texture_face(const Nv2aGpuTexture *tex, uint32_t face, uint32_t *argb_out)
{
    uint32_t k;
    for (k = 0; k < tex->width * tex->height; k++)
        argb_out[k] = face_colour(face);
    return 1;
}

int main(int argc, char **argv)
{
    const int twice = argc > 1 && !strcmp(argv[1], "960");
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
    _putenv(twice ? "RECOMP_RESOLUTION=1280x960" : "RECOMP_RESOLUTION=");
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

    if (twice) {
        /* An edge in the middle of a guest pixel: half of it is drawn, where
         * the guest's own size gives all of it or nothing. The title's 2x1
         * anti-aliasing takes the doubling across, until it uses the surface
         * without; then what the surface holds stays, and so does the depth. */
        Nv2aGpuSurface a = surface(0x31000, 0x32000, 64, 48);
        Nv2aRenderState rs;
        uint32_t aa, r, g;
        for (aa = 2; aa; aa--) {
            a.aa_sx = aa;
            c = clear_of(0xF3, 0xFF000000u, 0, 0, 64, 48);
            c.zstencil = 0xFFFFFF00u;
            b->clear(&a, NULL, &c);
            quad(&d, pos, NULL, 10.5f / (float)aa, 10.5f, 50.0f / (float)aa, 40, red);
            b->draw(&a, &d);
            nv2a_gl_read_surface(0x31000, 0, 0, 64, 48, px);
            r = (px[25 * 64 + 10] >> 16) & 0xFF;
            g = (px[10 * 64 + 30] >> 16) & 0xFF;
            printf("  %ux1: the edges' pixels %02X across, %02X down\n", aa, r, g);
            check(aa == 2 ? "960 lines: twice the lines, the title's own 2x1 across"
                          : "960 lines: twice the guest's size on both axes",
                  (aa == 2 ? r == 0 || r == 0xFF : r > 0x70 && r < 0x90) && g > 0x70 && g < 0x90
                  && px[25 * 64 + 30] == 0xFFFF0000u);
        }
        /* remade by a wider use: colour and depth are still there */
        a = surface(0x33000, 0x34000, 64, 48);
        a.aa_sx = 2;
        c = clear_of(0xF3, 0xFF336699u, 0, 0, 64, 48);
        b->clear(&a, NULL, &c);                 /* depth 0: nothing passes LESS */
        a.aa_sx = 1;
        a.width = 100;
        memset(&rs, 0, sizeof rs);
        rs.depth_test_enable = 1;
        rs.depth_func = 0x201;
        rs.color_mask = 0x01010101u;
        quad(&d, pos, NULL, 0, 0, 64, 48, red);
        d.state = &rs;
        b->draw(&a, &d);
        nv2a_gl_read_surface(0x33000, 0, 0, 64, 48, px);
        for (ok = 1, i = 0; i < 64 * 48; i++)
            ok &= px[i] == 0xFF336699u;
        if (!ok)
            printf("  pixel 0 is 0x%08X\n", px[0]);
        check("960 lines: a surface made larger keeps its colour and depth", ok);
    }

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

        /* A DXT1 and a DXT5 image of one block each, handed over as stored:
         * the same picture. The stub decoder fails, so a card without S3TC
         * draws nothing here and the check is skipped. */
        {
            static const uint8_t colour[8] = { 0xFF, 0xFF, 0x1F, 0x00, 0x50, 0x50, 0x55, 0x55 };
            uint8_t *blk = (uint8_t *)VirtualAlloc((void *)0x30000000, 4096, MEM_RESERVE | MEM_COMMIT,
                                                   PAGE_READWRITE);
            const char *ext = (const char *)glGetString(GL_EXTENSIONS);
            int k;
            nv2a_gl_set_texture_decoder(NULL);
            if (!blk || !ext || !strstr(ext, "GL_EXT_texture_compression_s3tc")) {
                printf("SKIP: DXT images as stored\n");
            } else {
                memcpy(blk, colour, 8);
                memset(blk + 16, 0xFF, 2);            /* DXT5: alpha 255 throughout */
                memcpy(blk + 24, colour, 8);
                for (k = 0; k < 3; k++) {
                    if (k == 2) {
                        /* the memory was a surface once: still the image */
                        Nv2aGpuSurface old = surface((uint32_t)(uintptr_t)blk + 16, 0, 64, 48);
                        c = clear_of(0xF0, 0xFF00FF00u, 0, 0, 64, 48);
                        b->clear(&old, NULL, &c);
                        c = clear_of(0xF0, 0xFF000000u, 0, 0, 64, 48);
                    }
                    d.tex[0].color = k ? 0x0F : 0x0C;
                    d.tex[0].offset = (uint32_t)(uintptr_t)blk + (k ? 16 : 0);
                    d.tex[0].bytes = k ? 16 : 8;
                    b->clear(&s2, NULL, &c);
                    b->draw(&s2, &d);
                    nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
                    ok = px[15 * 64 + 15] == 0xFFFFFFFFu && px[15 * 64 + 45] == 0xFF0000FFu
                         && px[35 * 64 + 15] == 0xFF0000FFu;
                    if (!ok)
                        printf("  (15,15) 0x%08X (45,15) 0x%08X (15,35) 0x%08X\n", px[15 * 64 + 15],
                               px[15 * 64 + 45], px[35 * 64 + 15]);
                    check(k == 2 ? "DXT5 image where a surface used to be"
                          : k ? "DXT5 image as stored" : "DXT1 image as stored", ok);
                }
            }
        }
    }

    {
        /* A cube map, one colour per face: each direction reads its own face
         * (face 0 for all of them when a cube is taken for a 2D image). */
        static const float dir[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
        int f;
        nv2a_gl_set_texture_decoder(NULL);
        for (ok = 1, f = 0; f < 4; f++) {
            float tc[8];
            for (i = 0; i < 8; i++)
                tc[i] = dir[f][i & 1];
            quad(&d, pos, tc, 10, 10, 50, 40, white);
            d.textured = 1;
            d.tex[0].valid = 1; d.tex[0].enabled = 1; d.tex[0].normalized = 1;
            d.tex[0].width = 4; d.tex[0].height = 4; d.tex[0].color = 0x06;
            d.tex[0].offset = 0x00200000; d.tex[0].addr_u = 3; d.tex[0].addr_v = 3;
            d.tex[0].levels = 1; d.tex[0].cube = 1; d.tex[0].format_raw = 4;
            c = clear_of(0xF0, 0xFF000000u, 0, 0, 64, 48);
            b->clear(&s2, NULL, &c);
            b->draw(&s2, &d);
            nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
            if (px[25 * 64 + 30] != face_colour(f)) {
                printf("  face %d: 0x%08X, expected 0x%08X\n", f, px[25 * 64 + 30], face_colour(f));
                ok = 0;
            }
        }
        check("cube map: each direction its face", ok);
        /* Faces 0 and 3 drawn by the card: what the title drew, not the bytes
         * in memory, the latest drawing each time, and the surface being drawn
         * still the destination afterwards. */
        for (ok = 1, f = 0; f < 8; f++) {
            static const uint32_t drawn[2][4] = { { 0xFF102030u, 0, 0, 0xFF807060u },
                                                  { 0xFFA0B0C0u, 0, 0, 0xFF203040u } };
            int face = f & 3, pass = f >> 2;
            uint32_t want = drawn[pass][face] ? drawn[pass][face] : face_colour(face);
            float tc[8];
            if (!face) {
                Nv2aGpuSurface a = surface(0x00200000, 0, 4, 4), z = surface(0x00200000 + 3 * 64, 0, 4, 4);
                c = clear_of(0xF0, drawn[pass][0], 0, 0, 4, 4);
                b->clear(&a, NULL, &c);
                c = clear_of(0xF0, drawn[pass][3], 0, 0, 4, 4);
                b->clear(&z, NULL, &c);
            }
            for (i = 0; i < 8; i++)
                tc[i] = dir[face][i & 1];
            d.attr[9].data = (const uint8_t *)tc;
            c = clear_of(0xF0, 0xFF000000u, 0, 0, 64, 48);
            b->clear(&s2, NULL, &c);
            b->draw(&s2, &d);
            nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
            if (px[25 * 64 + 30] != want) {
                printf("  pass %d face %d: 0x%08X, expected 0x%08X\n", pass, face, px[25 * 64 + 30], want);
                ok = 0;
            }
        }
        d.tex[0].cube = 0; d.tex[0].format_raw = 0;
        check("cube map: faces the title draws on the card", ok);
        /* All six drawn by the card, sampled twice (the second time from a
         * cube map pbuffer, where there is one), then one drawn again. */
        for (ok = 1, i = 0; i < 6; i++) {
            Nv2aGpuSurface a = surface(0x00300000 + i * 64, 0, 4, 4);
            c = clear_of(0xF0, 0xFF000000u | (i + 1) * 0x101020u, 0, 0, 4, 4);
            b->clear(&a, NULL, &c);
        }
        for (f = 0; f < 12; f++) {
            uint32_t want = 0xFF000000u | ((f & 3) + 1) * 0x101020u;
            float tc[8];
            if (f == 8) {                       /* its top half only */
                Nv2aGpuSurface a = surface(0x00300000 + 64, 0, 4, 4);
                c = clear_of(0xF0, 0xFF00FF00u, 0, 0, 4, 2);
                b->clear(&a, NULL, &c);
            }
            for (i = 0; i < 8; i++)
                tc[i] = dir[f & 3][i & 1];
            quad(&d, pos, tc, 10, 10, 50, 40, white);
            d.textured = 1;
            d.tex[0].valid = 1; d.tex[0].enabled = 1; d.tex[0].normalized = 1;
            d.tex[0].width = 4; d.tex[0].height = 4; d.tex[0].color = 0x06;
            d.tex[0].offset = 0x00300000; d.tex[0].addr_u = 3; d.tex[0].addr_v = 3;
            d.tex[0].levels = 1; d.tex[0].cube = 1; d.tex[0].format_raw = 4;
            c = clear_of(0xF0, 0xFF000000u, 0, 0, 64, 48);
            b->clear(&s2, NULL, &c);
            b->draw(&s2, &d);
            nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
            if (f != 9 && px[25 * 64 + 30] != want) {
                /* (draw 9 samples between the face's halves: checked below) */
                printf("  draw %d: 0x%08X, expected 0x%08X\n", f, px[25 * 64 + 30], want);
                ok = 0;
            }
        }
        nv2a_gl_read_surface(0x00300000 + 64, 0, 0, 4, 4, px);
        if (px[0] != 0xFF00FF00u || px[15] != 0xFF202040u) {
            printf("  face 1 rows: 0x%08X 0x%08X\n", px[0], px[15]);
            ok = 0;
        }
        d.tex[0].cube = 0; d.tex[0].format_raw = 0;
        check("cube map: all six faces drawn, drawn again and read back", ok);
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
        /* W-buffered draws (MOV oPos, v0; MOV oD0, v3), 24-bit depth: a quad
         * 30 units of w behind another stays behind, a polygon offset of -200
         * brings one 100 units behind to the front and not one 1000 behind;
         * and a draw stays inside the surface clip. The programs' z comes
         * from a near plane at 1/300000 of the range. */
        static uint32_t prog[NV2A_GPU_PROGRAM_SLOTS][4];
        static float consts[NV2A_GPU_CONSTANTS][4];
        static const uint32_t idx[4] = { 0, 1, 2, 3 };
        static const struct { float w, units; uint32_t argb, expect; } q[] = {
            { 223000.0f, 0.0f, 0xFF00FF00u, 0xFF00FF00u }, { 223030.0f, 0.0f, 0xFFFF0000u, 0xFF00FF00u },
            { 224000.0f, -200.0f, 0xFFFF0000u, 0xFF00FF00u }, { 223100.0f, -200.0f, 0xFF0000FFu, 0xFF0000FFu },
            { 222000.0f, 0.0f, 0xFFFFFFFFu, 0xFFFFFFFFu } };
        Nv2aGpuSurface clip = s1;
        Nv2aRenderState rs;
        uint32_t k, argb[4];
        float p4[16];
        memset(prog, 0, sizeof prog);
        memset(consts, 0, sizeof consts);
        for (k = 0; k < 2; k++) {
            set_field(prog[k], 1, 21, 4, 1);
            set_field(prog[k], 2, 26, 2, 2);
            set_field(prog[k], 1, 9, 4, k ? 3 : 0);
            set_field(prog[k], 1, 0, 8, 0x1B);
            set_field(prog[k], 3, 12, 4, 0xF);
            set_field(prog[k], 3, 11, 1, 1);
            set_field(prog[k], 3, 3, 8, k ? 3 : 0);
        }
        set_field(prog[1], 3, 0, 1, 1);
        memset(&rs, 0, sizeof rs);
        rs.color_mask = 0x01010101u;
        rs.z_perspective = 1; rs.depth_test_enable = 1; rs.depth_write = 1; rs.depth_func = 0x203;
        rs.depth_clip = 1; rs.depth_max = 16777215.0f;
        c = clear_of(0xF3, 0xFF000000u, 0, 0, 64, 48);
        c.zstencil = 0xFFFFFF00u;
        b->clear(&s1, NULL, &c);
        for (ok = 1, k = 0; k < sizeof q / sizeof q[0]; k++) {
            quad(&d, pos, NULL, 10, 10, 50, 40, white);
            for (i = 0; i < 4; i++) {
                p4[4 * i] = i == 1 || i == 2 ? 50.0f : 10.0f;
                p4[4 * i + 1] = i >= 2 ? 40.0f : 10.0f;
                p4[4 * i + 2] = 16777215.0f * (1.0f - 55.9f / q[k].w);
                p4[4 * i + 3] = q[k].w;
                argb[i] = q[k].argb;
            }
            rs.poly_offset_fill = q[k].units != 0.0f;
            rs.poly_offset_units = q[k].units;
            d.state = &rs;
            d.indices = idx;
            d.attr[0].type = 2; d.attr[0].size = 4; d.attr[0].stride = 16;
            d.attr[0].data = (const uint8_t *)p4; d.attr[0].span = 64;
            d.attr[3].type = 0; d.attr[3].size = 4; d.attr[3].stride = 4;
            d.attr[3].data = (const uint8_t *)argb; d.attr[3].span = 16;
            d.xf.mode = NV2A_GPU_XF_PROGRAM;
            d.xf.program = (const uint32_t (*)[4])prog;
            d.xf.program_start = 0;
            d.xf.constants = (const float (*)[4])consts;
            if (k == 4) {
                clip.clip_x = 12; clip.clip_y = 12; clip.clip_w = 8; clip.clip_h = 8;
                clip.width = clip.height = 20;
            }
            b->draw(k == 4 ? &clip : &s1, &d);
            nv2a_gl_read_surface(0x1000, 0, 0, 64, 48, px);
            if (px[15 * 64 + 15] != q[k].expect) {
                printf("  quad %u: 0x%08X, expected 0x%08X\n", k, px[15 * 64 + 15], q[k].expect);
                ok = 0;
            }
        }
        check("w-buffered depth and its polygon offset", ok);
        check("a draw stays inside the surface clip", px[25 * 64 + 30] == 0xFF0000FFu
              && px[11 * 64 + 15] == 0xFF0000FFu && px[15 * 64 + 21] == 0xFF0000FFu);
        /* The surface clip whole again, the window clip 30..38 x 20..28. */
        clip = s1;
        clip.clip_w = 64; clip.clip_h = 48;
        clip.win_set = 1;
        clip.win_x0 = 30; clip.win_y0 = 20; clip.win_x1 = 38; clip.win_y1 = 28;
        for (i = 0; i < 4; i++)
            argb[i] = 0xFFFFFF00u;
        rs.depth_test_enable = 0;
        b->draw(&clip, &d);
        nv2a_gl_read_surface(0x1000, 0, 0, 64, 48, px);
        check("a draw stays inside the window clip", px[24 * 64 + 34] == 0xFFFFFF00u
              && px[24 * 64 + 29] == 0xFF0000FFu && px[24 * 64 + 38] == 0xFF0000FFu
              && px[19 * 64 + 34] == 0xFF0000FFu && px[28 * 64 + 34] == 0xFF0000FFu);
        c = clear_of(0xF0, 0xFF000000u, 0, 0, 64, 48);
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

        {
            /* The same program, the colour a packed 11:11:10 normal: every
             * vertex decoded (as many indices as vertices), then a batch
             * whose four vertices lie far apart in their array. */
            static const uint32_t far_idx[4] = { 0, 70, 140, 210 };
            static float fpos[211][3];
            static uint32_t n11[211];
            uint32_t v, pass, good = 0;
            for (pass = 0; pass < 2; pass++) {
                uint32_t step = pass ? 70 : 1, got;
                memset(fpos, 0, sizeof fpos);
                memset(n11, 0, sizeof n11);
                for (v = 0; v < 4; v++) {
                    memcpy(fpos[v * step], (const uint8_t *)pos + v * 12, 12);
                    n11[v * step] = 1023u | (614u << 11);   /* 1, 0.6, 0 */
                }
                d.indices = pass ? far_idx : idx;
                d.vertex_count = 3 * step + 1;
                d.attr[0].data = (const uint8_t *)fpos; d.attr[0].span = sizeof fpos;
                d.attr[3].type = 6; d.attr[3].size = 3; d.attr[3].stride = 4;
                d.attr[3].data = (const uint8_t *)n11; d.attr[3].span = sizeof n11;
                b->clear(&s2, NULL, &c);
                b->draw(&s2, &d);
                nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
                got = px[25 * 64 + 30];
                if ((got & 0xFFFF00FFu) == 0xFFFF0000u && ((got >> 8) & 0xFF) >= 152
                    && ((got >> 8) & 0xFF) <= 154 && px[5 * 64 + 5] == 0xFF000000u)
                    good++;
                else
                    printf("  pass %u inside 0x%08X (expected 0xFFFF9900)\n", pass, got);
            }
            check("packed 11:11:10 attribute, dense and sparse batches", good == 2);
        }
        {
            /* Arrays in guest memory whose writes are tracked: drawn four
             * times from buffers on the card, written before the last; the
             * colour once packed (decoded for the buffer), once as it is. */
            static struct { float p[3]; uint32_t c; } vtx[4];
            uint32_t v, pass, good = 0;
            s_tracked = 1;
            for (pass = 0; pass < 8; pass++) {
                uint32_t kind = pass >> 2, step = pass & 3, want;
                for (v = 0; v < 4; v++) {
                    memcpy(vtx[v].p, (const uint8_t *)pos + v * 12, 12);
                    vtx[v].c = kind ? (step == 3 ? 0xFF00FF00u : 0xFFFF0000u)
                                    : (step == 3 ? 1023u << 11 : 1023u);
                }
                want = step == 3 ? 0xFF00FF00u : 0xFFFF0000u;
                if (step == 3)
                    s_writes++;
                d.indices = idx;
                d.vertex_count = 4;
                d.attr[0].type = 2; d.attr[0].size = 3; d.attr[0].stride = 16;
                d.attr[0].data = (const uint8_t *)vtx; d.attr[0].span = 60; d.attr[0].guest_va = 0x1000;
                d.attr[3].type = kind ? 0 : 6; d.attr[3].size = kind ? 4 : 3; d.attr[3].stride = 16;
                d.attr[3].data = (const uint8_t *)&vtx[0].c; d.attr[3].span = 52; d.attr[3].guest_va = 0x100C;
                b->clear(&s2, NULL, &c);
                b->draw(&s2, &d);
                nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
                if (px[25 * 64 + 30] == want && px[5 * 64 + 5] == 0xFF000000u)
                    good++;
                else
                    printf("  pass %u inside 0x%08X (expected 0x%08X)\n", pass, px[25 * 64 + 30], want);
            }
            s_tracked = 0;
            d.attr[0].guest_va = d.attr[3].guest_va = 0;
            check("tracked vertex arrays, drawn again and written in between", good == 8);
        }
        {
            /* Consecutive buffered indices, a direct vertex-buffer draw
             * with a nonzero first vertex, then indexed draws again. A
             * stale element binding would turn a later client pointer into
             * an invalid buffer offset. */
            static struct { float p[3]; uint32_t c; } vtx[4];
            static const uint32_t direct[4] = { 41, 42, 43, 44 };
            uint32_t indices[2][32], v, pass, good = 0;
            for (v = 0; v < 32; v++) {
                indices[0][v] = v & 3;
                indices[1][v] = (v + 1) & 3;
            }
            for (v = 0; v < 4; v++) {
                memcpy(vtx[v].p, pos + v * 3, 12);
                vtx[v].c = 0xFFFF0000u;
            }
            s_tracked = 1;
            d.vertex_count = 4;
            d.attr[0].type = 2; d.attr[0].size = 3; d.attr[0].stride = 16;
            d.attr[0].data = (const uint8_t *)vtx; d.attr[0].span = 60;
            d.attr[3].type = 0; d.attr[3].size = 4; d.attr[3].stride = 16;
            d.attr[3].data = (const uint8_t *)&vtx[0].c; d.attr[3].span = 52;
            for (pass = 0; pass < 10; pass++) {
                d.indices = pass == 6 ? direct : pass == 4 || pass == 5 ? indices[1] : indices[0];
                d.index_count = pass == 6 ? 4 : 32;
                d.first = pass == 6 ? 41 : 0;
                d.attr[0].guest_va = pass == 8 ? 0 : 0x1000;
                d.attr[3].guest_va = pass == 8 ? 0 : 0x100C;
                b->clear(&s2, NULL, &c);
                b->draw(&s2, &d);
                nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
                if (px[25 * 64 + 30] == 0xFFFF0000u && px[5 * 64 + 5] == 0xFF000000u)
                    good++;
                else
                    printf("  index pass %u inside 0x%08X\n", pass, px[25 * 64 + 30]);
            }
            s_tracked = 0;
            d.indices = idx;
            d.index_count = 4;
            d.attr[0].guest_va = d.attr[3].guest_va = 0;
            check("buffered indices interleaved with direct and client draws", good == 10);
        }
        if (getenv("RECOMP_NV2A_GL_VBO_MB") && atoi(getenv("RECOMP_NV2A_GL_VBO_MB")) == 1) {
            /* With a one-MB budget, four distinct half-MB arrays cannot all
             * be resident in one frame. Repeated failed eviction passes must
             * still draw from memory; aging the old buffers permits reuse. */
            enum { LARGE_VERTICES = 30000, MESHES = 5 };
            static struct { float p[3]; uint32_t c; } meshes[MESHES][LARGE_VERTICES];
            static const uint32_t large_indices[4] = { 0, 1, 2, LARGE_VERTICES - 1 };
            Nv2aGpuDraw big = d;
            uint32_t mesh, pass, v, good = 0;
            big.indices = large_indices;
            big.index_count = 4;
            big.vertex_count = LARGE_VERTICES;
            big.attr[0].span = sizeof meshes[0] - 4;
            big.attr[3].span = sizeof meshes[0] - 12;
            s_tracked = 1;
            for (mesh = 0; mesh < MESHES; mesh++) {
                uint32_t want = mesh & 1 ? 0xFF00FF00u : 0xFFFF0000u;
                if (mesh == MESHES - 1) {
                    Nv2aGpuSurface f = surface(0x9000, 0, 64, 48);
                    for (pass = 0; pass < 3; pass++)
                        b->flip(&f);
                }
                for (v = 0; v < 4; v++) {
                    uint32_t k = large_indices[v];
                    memcpy(meshes[mesh][k].p, pos + v * 3, 12);
                    meshes[mesh][k].c = want;
                }
                big.attr[0].data = (const uint8_t *)meshes[mesh];
                big.attr[3].data = (const uint8_t *)&meshes[mesh][0].c;
                big.attr[0].guest_va = 0x1000u + mesh * (uint32_t)sizeof meshes[0];
                big.attr[3].guest_va = big.attr[0].guest_va + 12;
                for (pass = 0; pass < 3; pass++) {
                    b->clear(&s2, NULL, &c);
                    b->draw(&s2, &big);
                    nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
                    if (px[25 * 64 + 30] == want && px[5 * 64 + 5] == 0xFF000000u)
                        good++;
                }
            }
            s_tracked = 0;
            check("VBO budget exhausted and reused across frames", good == MESHES * 3);
        }
        {
            /* Both lists choose the same original-index memo hash, but the
             * second draws an extra triangle at a position the hash skips.
             * The full comparison must reject a false hit. */
            static struct { float p[3]; uint32_t c; } vtx[8];
            uint32_t indices[2][33] = { {0, 1, 2, 0, 2, 3}, {0, 1, 2, 0, 2, 3} };
            uint32_t v, pass, good = 0;
            indices[1][9] = 4;
            indices[1][10] = 5;
            indices[1][11] = 6;
            for (v = 0; v < 8; v++) {
                memcpy(vtx[v].p, pos + (v & 3) * 3, 12);
                vtx[v].p[0] = vtx[v].p[0] * 0.4f + (v < 4 ? 0.0f : 32.0f);
                vtx[v].c = v < 4 ? 0xFFFF0000u : 0xFF0000FFu;
            }
            s_tracked = 1;
            d.primitive = 5;
            d.vertex_count = 8;
            d.index_count = 33;
            d.attr[0].type = 2; d.attr[0].size = 3; d.attr[0].stride = 16;
            d.attr[0].data = (const uint8_t *)vtx; d.attr[0].span = 124; d.attr[0].guest_va = 0x1000;
            d.attr[3].type = 0; d.attr[3].size = 4; d.attr[3].stride = 16;
            d.attr[3].data = (const uint8_t *)&vtx[0].c; d.attr[3].span = 116; d.attr[3].guest_va = 0x100C;
            for (pass = 0; pass < 12; pass++) {
                uint32_t kind = pass < 3 ? 0 : pass < 6 ? 1 : pass & 1;
                d.indices = indices[kind];
                b->clear(&s2, NULL, &c);
                b->draw(&s2, &d);
                nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
                if (px[25 * 64 + 10] == 0xFFFF0000u
                    && px[15 * 64 + 48] == (kind ? 0xFF0000FFu : 0xFF000000u))
                    good++;
                else
                    printf("  memo pass %u: left %08X, right %08X\n", pass,
                           px[25 * 64 + 10], px[15 * 64 + 48]);
            }
            s_tracked = 0;
            d.primitive = 8;
            d.vertex_count = d.index_count = 4;
            d.indices = idx;
            d.attr[0].guest_va = d.attr[3].guest_va = 0;
            check("index memo distinguishes equal sampled hashes", good == 12);
        }
        {
            /* Batches kept whole: two of one layout,
             * each with vertices of its own, drawn frame after frame, each in
             * its own half; the vertices written half way. */
            static struct { float p[3]; uint32_t c; } vtx[8];
            static const uint32_t left[4] = { 0, 1, 2, 3 }, right[4] = { 0, 1, 2, 3 };
            uint32_t v, k, frame, good = 0;
            Nv2aGpuSurface f;
            memset(&f, 0, sizeof f);
            s_tracked = 1;
            for (frame = 0; frame < 24; frame++) {
                const uint32_t now = frame < 12 ? 0xFFFF0000u : 0xFF00FF00u;
                for (v = 0; v < 8; v++) {
                    memcpy(vtx[v].p, (const uint8_t *)pos + (v & 3) * 12, 12);
                    vtx[v].p[0] = vtx[v].p[0] * 0.25f + (v < 4 ? 0.0f : 32.0f);
                    vtx[v].c = v < 4 ? now : 0xFF0000FFu;
                }
                if (frame == 12)
                    s_writes++;
                d.vertex_count = 4;
                d.attr[0].type = 2; d.attr[0].size = 3; d.attr[0].stride = 16;
                d.attr[0].data = (const uint8_t *)vtx; d.attr[0].span = 60; d.attr[0].guest_va = 0x1000;
                d.attr[3].type = 0; d.attr[3].size = 4; d.attr[3].stride = 16;
                d.attr[3].data = (const uint8_t *)&vtx[0].c; d.attr[3].span = 52; d.attr[3].guest_va = 0x100C;
                b->clear(&s2, NULL, &c);
                d.indices = left;
                b->draw(&s2, &d);
                d.indices = right;
                d.attr[0].data = (const uint8_t *)&vtx[4]; d.attr[0].guest_va = 0x1040;
                d.attr[3].data = (const uint8_t *)&vtx[4].c; d.attr[3].guest_va = 0x104C;
                b->draw(&s2, &d);
                nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
                for (v = 0, k = 0; v < 64; v++)
                    k |= px[25 * 64 + v] == now ? (v < 32 ? 1u : 4u)
                       : px[25 * 64 + v] == 0xFF0000FFu ? (v >= 32 ? 2u : 4u) : 0u;
                if (k == 3)
                    good++;
                else
                    printf("  frame %u: halves %u (expected 3)\n", frame, k);
                b->flip(&f);
            }
            s_tracked = 0;
            d.attr[0].guest_va = d.attr[3].guest_va = 0;
            check("batches kept whole, drawn over frames and written in between", good == 24);
        }
        {
            /* A program that writes only oPos.xy: w stays 0, drawn at w = 1. */
            set_field(prog[0], 3, 12, 4, 0xC);
            quad(&d, pos, NULL, 10, 10, 50, 40, red);
            d.state = &rs;
            d.indices = idx;
            d.attr[0].current[3] = 1.0f;
            d.xf.mode = NV2A_GPU_XF_PROGRAM;
            d.xf.program = (const uint32_t (*)[4])prog;
            d.xf.constants = (const float (*)[4])consts;
            b->clear(&s2, NULL, &c);
            b->draw(&s2, &d);
            nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
            ok = px[25 * 64 + 30] == 0xFFFF0000u && px[5 * 64 + 5] == 0xFF000000u;
            if (!ok)
                printf("  inside 0x%08X outside 0x%08X\n", px[25 * 64 + 30], px[5 * 64 + 5]);
            check("vertex program that leaves oPos.w unwritten", ok);
        }
        {
            /* Stage 1 a surface addressed in texels: oT1 = v9, MOV and then
             * MUL by c[5] = 1 (a scale that needs a temporary). Surface 1 is
             * 64x48 in a 64x64 pbuffer: green with a red block top left. */
            static uint32_t p3[NV2A_GPU_PROGRAM_SLOTS][4];
            static Nv2aCombiner rc;
            float tc[8] = { 0, 0, 64, 0, 64, 48, 0, 48 };
            uint32_t pass, good = 0;
            memset(&rc, 0, sizeof rc);
            rc.control = 1;
            rc.stage_program = 1u << 5;
            rc.color_icw[0] = 0x09200000u;       /* r0 = t1 * 1 */
            rc.color_ocw[0] = 0x00000C00u;
            rc.alpha_icw[0] = 0x19300000u;
            rc.alpha_ocw[0] = 0x00000C00u;
            rc.final0 = 0x0000000Cu;
            rc.final1 = 0x00001C80u;
            c = clear_of(0xF0, 0xFF00FF00u, 0, 0, 64, 48);
            b->clear(&s1, NULL, &c);
            c = clear_of(0xF0, 0xFFFF0000u, 0, 0, 16, 12);
            b->clear(&s1, NULL, &c);
            c = clear_of(0xF0, 0xFF000000u, 0, 0, 64, 48);
            for (pass = 0; pass < 2; pass++) {
                memset(p3, 0, sizeof p3);
                set_field(p3[0], 1, 21, 4, 1);          /* MOV oPos, v0 */
                set_field(p3[0], 2, 26, 2, 2);
                set_field(p3[0], 1, 0, 8, 0x1B);
                set_field(p3[0], 3, 12, 4, 0xF);
                set_field(p3[0], 3, 11, 1, 1);
                set_field(p3[1], 1, 21, 4, pass ? 2 : 1);   /* MOV / MUL oT1, v9 (, c[5]) */
                set_field(p3[1], 2, 26, 2, 2);
                set_field(p3[1], 1, 9, 4, 9);
                set_field(p3[1], 1, 0, 8, 0x1B);
                if (pass) {
                    set_field(p3[1], 1, 13, 8, 5);
                    set_field(p3[1], 2, 17, 8, 0x1B);
                    set_field(p3[1], 2, 11, 2, 3);
                }
                set_field(p3[1], 3, 12, 4, 0xF);
                set_field(p3[1], 3, 11, 1, 1);
                set_field(p3[1], 3, 3, 8, 10);
                set_field(p3[1], 3, 0, 1, 1);
                for (i = 0; i < 4; i++)
                    consts[5][i] = 1.0f;
                quad(&d, pos, tc, 0, 0, 64, 48, white);
                d.state = &rs;
                d.indices = idx;
                d.attr[0].current[3] = 1.0f;
                d.xf.mode = NV2A_GPU_XF_PROGRAM;
                d.xf.program = (const uint32_t (*)[4])p3;
                d.xf.constants = (const float (*)[4])consts;
                d.combiner = &rc;
                d.combiner_active = 1;
                d.tex[1].valid = 1; d.tex[1].enabled = 1; d.tex[1].normalized = 0;
                d.tex[1].width = 64; d.tex[1].height = 48; d.tex[1].color = 0x12;
                d.tex[1].offset = 0x1000; d.tex[1].addr_u = 3; d.tex[1].addr_v = 3;
                b->clear(&s2, NULL, &c);
                b->draw(&s2, &d);
                nv2a_gl_read_surface(0x9000, 0, 0, 64, 48, px);
                if (px[4 * 64 + 4] == 0xFFFF0000u && px[30 * 64 + 40] == 0xFF00FF00u
                    && px[9 * 64 + 14] == 0xFFFF0000u && px[14 * 64 + 4] == 0xFF00FF00u)
                    good++;
                else
                    printf("  pass %u: 0x%08X 0x%08X 0x%08X 0x%08X\n", pass, px[4 * 64 + 4],
                           px[30 * 64 + 40], px[9 * 64 + 14], px[14 * 64 + 4]);
            }
            check("stage 1 sampled from a surface through a vertex program", good == 2);
        }
    }

    {
        /* Random combiner configurations through the fragment-program path,
         * against the executor's evaluator on the same constant inputs. */
        static const float fog0[4] = { 0, 0, 0, 1 }, zero4[4] = { 0, 0, 0, 0 };   /* fog: none */
        static const uint8_t scales[] = { 0x00, 0x08, 0x10, 0x18, 0x20, 0x30 };
        uint32_t st = 12345u, cfg, differ = 0, worst = 0;
        /* the register combiners of a GeForce3/4: what they cannot do is left
         * out (the LSB mux, blue to alpha, a sum beside a dot product, a
         * later output over an earlier one, complements in the final sum, the
         * final alpha biased) */
        const char *path = getenv("RECOMP_NV2A_GL_NVRC");
        int nv = path && !strcmp(path, "emu");
        Nv2aGpuSurface sc = surface(0x5000, 0, 16, 16);
        nv2a_gl_set_texture_decoder(stage_colours);
        for (cfg = 0; cfg < 2000; cfg++) {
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
                if (nv) {
                    rc.control |= 0x100;
                    rc.color_icw[k] = without_v1(rc.color_icw[k]);
                    rc.alpha_icw[k] = without_v1(rc.alpha_icw[k]);
                    rc.color_ocw[k] &= ~0xC0000u;
                    if ((fl & 3) && (rc.color_ocw[k] & 0xF00))
                        rc.color_ocw[k] &= ~0x3000u;
                }
            }
            if (rnd(&st) & 1) {
                rc.final0 = (rnd_in(&st, 1) << 24) | (rnd_in(&st, 1) << 16) | (rnd_in(&st, 1) << 8)
                          | rnd_in(&st, 1);
                rc.final1 = ((rnd_in(&st, 0) & 0x1F) << 24) | ((rnd_in(&st, 0) & 0x1F) << 16)
                          | (rnd_in(&st, 0) << 8) | (rnd(&st) & 0xE0);
                if (nv) {
                    rc.final0 = without_v1(rc.final0);
                    rc.final1 = without_v1(rc.final1 & ~0xC060u);
                }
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
                    d.tex[k].offset = (k ? 0x00800000u : 0x00100000u) + cfg * 0x400u;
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
                    if (getenv("GLTEST_DUMP")) {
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
        printf("  combiners as fragment programs: %u of 2000 differ (largest difference %u)\n",
               differ, worst);
        check("random register-combiner configurations against the evaluator", differ == 0);
    }

    {
        static uint32_t one[40 * 2 * 64 * 48], two[40 * 2 * 64 * 48];
        uint32_t k, differ = 0, plain = 0;
        state_run(b, 0, one);
        state_run(b, 1, two);
        for (k = 0; k < 40 * 2 * 64 * 48; k++) {
            differ += one[k] != two[k];
            plain += one[k] == one[0];
        }
        printf("  %u of %u pixels differ, %u plain\n", differ, k, plain);
        check("state left out between draws gives the same pictures", differ == 0 && plain < k / 4 * 3);
    }

    {
        Nv2aGpuSurface f = surface(0x1000, 0, 64, 48);
        b->flip(&f);
        check("flip without a window", 1);
    }
    printf("%s\n", s_fail ? "FAIL: some checks failed" : "PASS: all checks passed");
    return s_fail;
}
