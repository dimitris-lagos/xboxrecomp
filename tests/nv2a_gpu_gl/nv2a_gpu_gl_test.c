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

int main(void)
{
    const Nv2aGpuBackend *b = nv2a_gl_backend();
    static uint32_t px[64 * 48];
    static const float white[4] = { 1, 1, 1, 1 }, red[4] = { 1, 0, 0, 1 };
    Nv2aGpuSurface s1 = surface(0x1000, 0x2000, 64, 48), s2 = surface(0x9000, 0, 64, 48);
    Nv2aGpuClear c;
    Nv2aGpuDraw d;
    float pos[12];
    uint32_t i;
    int ok;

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
        Nv2aGpuSurface f = surface(0x1000, 0, 64, 48);
        b->flip(&f);
        check("flip without a window", 1);
    }
    printf("%s\n", s_fail ? "FAIL: some checks failed" : "PASS: all checks passed");
    return s_fail;
}
