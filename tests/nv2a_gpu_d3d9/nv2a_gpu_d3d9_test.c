/*
 * Standalone regression test for the NV2A D3D9 back end, parts 1-3.
 *
 * Checks that the device, render targets, clear, flip, readback, draw-state
 * mapping and blending work:
 *   - clears a 64x48 surface (color_va 0x1000, zeta_va 0x2000, zeta_format 2)
 *     to 0xFF336699 in full and reads every pixel back;
 *   - clears the rectangle (8,8)-(24,16) to 0xFFFF0000 and checks a pixel
 *     inside and one outside;
 *   - a second surface (color_va 0x9000, 32x32) cleared to green, checked
 *     against the first keeping its pixels;
 *   - calls flip once (no window: must not crash);
 *   - GPU SCREEN quad draw and readback (part 2);
 *   - depth-test LEQUAL with writes on a Z24S8 surface (part 3);
 *   - SRC_ALPHA / ONE_MINUS_SRC_ALPHA blend into black (part 3).
 *
 * The back end is used directly through its vtable, not through the
 * pushbuffer executor: nv2a_gpu_backend_register() is stubbed, so no other
 * part of the emulator is linked.
 *
 * Prints PASS/FAIL per check and returns non-zero on any failure. If no
 * D3D9 device can be created (no GPU) it prints "skip: no D3D9 HAL device"
 * and returns 77.
 */

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include "guest_dirty.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <stdint.h>

#include "nv2a_d3d9.h"
#include "nv2a_gpu_backend.h"
#include "nv2a_d3d9_verts.h"
#include "nv2a_d3d9_vs11.h"
#include "nv2a_vsh_interp.h"

void nv2a_d3d9_set_vs_enabled(int on);   /* nv2a_d3d9.c test hook */
int nv2a_d3d9_ps_selftest(int n, uint32_t seed, int verbose, int tol, int *untranslated,
                          int *refused);
int nv2a_d3d9_ps2x_selftest(int n, uint32_t seed, int verbose, int tol, int *refused);

/* Store `v` in bits lo .. lo+width-1 of dword dw of an NV2A instruction. */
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

/* The one back end symbol the D3D9 file calls back (registering itself);
 * this test registers the vtable through nv2a_d3d9_backend() instead. */
void nv2a_gpu_backend_register(const Nv2aGpuBackend *b) { (void)b; }

/* ---- Stub decoder: returns 0 (unsupported) when the default is used.
 * The test overrides this via nv2a_d3d9_set_texture_decoder() with a fake
 * decoder that draws a checkerboard. */
int nv2a_gpu_decode_texture(const Nv2aGpuTexture *tex, uint32_t *argb_out)
{
    (void)tex; (void)argb_out;
    return 0;
}

int nv2a_gpu_decode_texture_face(const Nv2aGpuTexture *tex, uint32_t face, uint32_t *argb_out)
{
    /* One colour per face, for the cube map checks. */
    uint32_t i;
    for (i = 0; i < tex->width * tex->height; i++)
        argb_out[i] = 0xFF000000u | (face + 1) * 0x201010u;
    return 1;
}

/* A8R8G8B8 faces, one behind the other. */
uint32_t nv2a_gpu_texture_face_stride(const Nv2aGpuTexture *tex)
{
    return tex->width * tex->height * 4;
}

int nv2a_gpu_decode_texture_level(const Nv2aGpuTexture *tex, uint32_t level, uint32_t *argb_out)
{
    /* One colour per slice, for the volume check. */
    uint32_t i, n = tex->width * tex->height;
    if (level || tex->depth < 2)
        return 0;
    for (i = 0; i < n * tex->depth; i++)
        argb_out[i] = i < n ? 0xFF2040C0u : 0xFFFFFFFFu;
    return 1;
}

/* ---- Checkerboard fake decoder for the texture test.
 * Fills width*height with 0xAARRGGBB texels: the top-left quarter white,
 * the rest blue (0xFF0000FF). Called when nv2a_d3d9_set_texture_decoder is set. */
static int tex_test_decoder(const Nv2aGpuTexture *tex, uint32_t *argb_out)
{
    if (tex->width == 0 || tex->height == 0 || tex->width > 4096 || tex->height > 4096) {
        return 0;
    }
    uint32_t w = tex->width;
    uint32_t h = tex->height;
    uint32_t *out = argb_out;
    uint32_t i, j;
    for (i = 0; i < h; i++) {
        for (j = 0; j < w; j++) {
            /* White in the top-left quarter, blue elsewhere */
            if (j < w / 2 && i < h / 2) {
                out[i * w + j] = 0xFFFFFFFF;
            } else {
                out[i * w + j] = 0xFF0000FF;
            }
        }
    }
    return 1;
}

static int s_fail = 0;

/* A surface as CLEAR would hand it in: only the fields the back end reads. */
static Nv2aGpuSurface make_surface(uint32_t color_va, uint32_t zeta_va,
                                   uint32_t zeta_format, uint32_t w, uint32_t h)
{
    Nv2aGpuSurface s;
    memset(&s, 0, sizeof s);
    s.color_va = color_va;
    s.zeta_va = zeta_va;
    s.zeta_format = zeta_format;
    s.width = w;
    s.height = h;
    s.bytes_per_pixel = 4;
    return s;
}

static Nv2aGpuClear make_clear(uint32_t flags, uint32_t argb,
                               uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    Nv2aGpuClear c;
    memset(&c, 0, sizeof c);
    c.flags = flags;
    c.argb = argb;
    c.x0 = x0;
    c.y0 = y0;
    c.x1 = x1;
    c.y1 = y1;
    return c;
}

/* frame_times.c reports each flip to the host sampler, which the tests leave out. */
void host_sampler_mark(uint32_t tag) { (void)tag; }
void host_sampler_frame(double ms) { (void)ms; }
/* The guest memory's place in the host's: textures here have no bytes at all. */
ptrdiff_t g_xbox_mem_offset;

int main(int argc, char **argv)
{
    /* the argument 960: every check at twice the guest's resolution, and one of that */
    const int twice = argc > 1 && !strcmp(argv[1], "960");
    const Nv2aGpuBackend *b;
    uint32_t i;

    /* The frame keeps its shape in a window of another one. */
    {
        static const struct { uint32_t w, h, cw, ch; int32_t at[4]; } f[] = {
            { 640, 480,  640,  480, {   0,  0,  640,  480 } },
            { 640, 480, 1920, 1080, { 240,  0, 1680, 1080 } },   /* bars at the sides */
            { 640, 480,  600,  800, {   0, 175, 600,  625 } },   /* above and below */
            {  16,   9, 1920, 1080, {   0,  0, 1920, 1080 } },   /* widescreen title */
        };
        for (i = 0; i < sizeof f / sizeof f[0]; i++) {
            int32_t at[4];
            nv2a_d3d9_frame_rect(f[i].w, f[i].h, f[i].cw, f[i].ch, at);
            if (memcmp(at, f[i].at, sizeof at)) {
                printf("FAIL: %ux%u in %ux%u goes to %d,%d,%d,%d\n", f[i].w, f[i].h, f[i].cw,
                       f[i].ch, at[0], at[1], at[2], at[3]);
                return 1;
            }
        }
        printf("PASS: the frame keeps its shape in the window\n");
    }

    /* ---- Part 2: CPU-only build_triangles check (no D3D device needed) ----- */
    {
        float verts[12] = { 10,10,0,  50,10,0,  50,40,0,  10,40,0 };
        Nv2aGpuAttr attr[NV2A_GPU_ATTRS];
        memset(attr, 0, sizeof(attr));
        attr[0].type = 2;            /* float                         */
        attr[0].size = 3;
        attr[0].stride = 12;
        attr[0].data = (const uint8_t *)verts;
        attr[0].span = sizeof(verts);
        attr[3].current[0] = 1.0f;   /* red                           */
        attr[3].current[1] = 0.0f;
        attr[3].current[2] = 0.0f;
        attr[3].current[3] = 1.0f;

        Nv2aGpuTransform xf;
        memset(&xf, 0, sizeof(xf));
        xf.mode = NV2A_GPU_XF_SCREEN;
        xf.color_attr = 3;
        xf.texcoord_attr = 0;

        Nv2aGpuDraw d;
        memset(&d, 0, sizeof(d));
        d.primitive = 8;             /* QUADLIST                      */
        static const uint32_t idx[4] = { 0, 1, 2, 3 };
        d.indices = idx;
        d.index_count = 4;
        d.first = 0;
        d.vertex_count = 4;
        memcpy(d.attr, attr, sizeof(attr));
        d.xf = xf;
        d.state = NULL;

        Nv2aD3d9Vtx out[128];
        Nv2aD3d9VtxStats st;
        uint32_t n = nv2a_d3d9_build_triangles(&d, 2.0f, 2.0f, 1.0f, out, 128, &st);

        int ok = 1;
        if (n != 6) {
            printf("cpu: expected 6 vertices got %u\n", n);
            ok = 0;
        } else {
            for (uint32_t j = 0; j < 6; j++) {
                if (out[j].diffuse != 0xFFFF0000) {
                    printf("cpu: vertex %u colour 0x%08X expected 0xFFFF0000\n",
                           j, out[j].diffuse);
                    ok = 0; break;
                }
                if (out[j].rhw != 1.0f) {
                    printf("cpu: vertex %u rhw %g expected 1\n", j, (double)out[j].rhw);
                    ok = 0; break;
                }
            }
        }
        printf("%s: CPU SCREEN quad build_triangles (scale 2)\n", ok ? "PASS" : "FAIL");
        s_fail |= !ok;
    }

    _putenv(twice ? "RECOMP_RESOLUTION=1280x960" : "RECOMP_RESOLUTION=");
    if (nv2a_d3d9_init(NULL) != 0) {
        printf("skip: no D3D9 HAL device\n");
        return 77;
    }

    b = nv2a_d3d9_backend();
    if (!b) {
        printf("FAIL: no back end vtable\n");
        nv2a_d3d9_shutdown();
        return 1;
    }

    /* 1: whole-surface clear of a 64x48 surface. */
    {
        uint32_t *px = malloc((size_t)64 * 48 * 4);
        int ok = px != NULL;

        Nv2aGpuSurface s1 = make_surface(0x1000, 0x2000, 2, 64, 48);
        Nv2aGpuClear c1 = make_clear(0xF0, 0xFF336699, 0, 0, 64, 48);
        b->clear(&s1, NULL, &c1);

        ok = ok && nv2a_d3d9_read_surface(0x1000, 0, 0, 64, 48, px) == 0;
        if (ok) {
            for (i = 0; i < 64 * 48; i++) {
                if (px[i] != 0xFF336699) {
                    printf("check1: first mismatch at %u: 0x%08X, expected 0xFF336699\n",
                           i, px[i]);
                    ok = 0;
                    break;
                }
            }
        }
        printf("%s: whole clear of the 64x48 surface to 0xFF336699\n",
               ok ? "PASS" : "FAIL");
        s_fail |= !ok;
        free(px);
    }

    /* 1b: the depth surface changes under a colour surface: none, another
     * place, another format, none again. What was drawn stays each time. */
    {
        static const struct { uint32_t va, format; } z[] = { { 0, 0 }, { 0x3000, 2 }, { 0x3000, 1 }, { 0, 0 } };
        uint32_t *px = malloc((size_t)64 * 48 * 4);
        int ok = px != NULL;
        uint32_t k;
        Nv2aGpuSurface whole = make_surface(0x5000, 0x2000, 2, 64, 48);
        Nv2aGpuClear all = make_clear(0xF0, 0xFF336699, 0, 0, 64, 48);

        b->clear(&whole, NULL, &all);
        for (k = 0; ok && k < sizeof z / sizeof z[0]; k++) {
            Nv2aGpuSurface s = make_surface(0x5000, z[k].va, z[k].format, 64, 48);
            Nv2aGpuClear c = make_clear(0xF0, 0xFF000010 + k, k, 0, k + 1, 1);
            b->clear(&s, NULL, &c);
            ok = nv2a_d3d9_read_surface(0x5000, 0, 0, 64, 48, px) == 0;
            for (i = 0; ok && i < 64 * 48; i++) {
                const uint32_t want = i <= k ? 0xFF000010 + i : 0xFF336699;
                if (px[i] != want) {
                    printf("depth change %u: first mismatch at %u: 0x%08X, expected 0x%08X\n", k, i, px[i], want);
                    ok = 0;
                }
            }
        }
        printf("%s: a colour surface keeps its pixels when its depth surface changes\n", ok ? "PASS" : "FAIL");
        s_fail |= !ok;
        free(px);
    }

    /* 2: rectangle clear (8,8)-(24,16) to 0xFFFF0000. */
    {
        uint32_t *px = malloc((size_t)64 * 48 * 4);
        int ok = px != NULL;

        Nv2aGpuSurface s2 = make_surface(0x1000, 0x2000, 2, 64, 48);
        Nv2aGpuClear c2 = make_clear(0xF0, 0xFFFF0000, 8, 8, 24, 16);
        b->clear(&s2, NULL, &c2);

        ok = ok && nv2a_d3d9_read_surface(0x1000, 0, 0, 64, 48, px) == 0;
        if (ok) {
            /* Inside the rectangle: (12, 12). */
            if (px[12 * 64 + 12] != 0xFFFF0000) {
                printf("check2: inside pixel is 0x%08X, expected 0xFFFF0000\n",
                       px[12 * 64 + 12]);
                ok = 0;
            }
            /* Outside the rectangle: (0, 0). */
            if (px[0] != 0xFF336699) {
                printf("check2: outside pixel is 0x%08X, expected 0xFF336699\n", px[0]);
                ok = 0;
            }
        }
        printf("%s: rectangle clear of (8,8)-(24,16) to 0xFFFF0000\n",
               ok ? "PASS" : "FAIL");
        s_fail |= !ok;
        free(px);
    }

    /* 3: a second 32x32 surface cleared to green; the first must keep its
     * pixels. */
    {
        uint32_t *green = malloc((size_t)32 * 32 * 4);
        uint32_t *first = malloc((size_t)64 * 48 * 4);
        int ok = (green != NULL) && (first != NULL);

        Nv2aGpuSurface s3 = make_surface(0x9000, 0, 0, 32, 32);
        Nv2aGpuClear c3 = make_clear(0xF0, 0xFF00FF00, 0, 0, 32, 32);
        b->clear(&s3, NULL, &c3);

        ok = ok && nv2a_d3d9_read_surface(0x9000, 0, 0, 32, 32, green) == 0;
        if (ok) {
            for (i = 0; i < 32 * 32; i++) {
                if (green[i] != 0xFF00FF00) {
                    printf("check3: second surface pixel %u is 0x%08X, expected green\n",
                           i, green[i]);
                    ok = 0;
                    break;
                }
            }
        }

        /* The first surface: everything except the cleared rectangle is still
         * 0xFF336699. */
        ok = ok && nv2a_d3d9_read_surface(0x1000, 0, 0, 64, 48, first) == 0;
        if (ok) {
            for (i = 0; i < 64 * 48; i++) {
                uint32_t x = i % 64, y = i / 64;
                uint32_t expect = (x >= 8 && x < 24 && y >= 8 && y < 16)
                                       ? 0xFFFF0000
                                       : 0xFF336699;
                if (first[i] != expect) {
                    printf("check3: first surface pixel (%u,%u) is 0x%08X, expected 0x%08X\n",
                           x, y, first[i], expect);
                    ok = 0;
                    break;
                }
            }
        }
        printf("%s: second 32x32 surface to green, first surface kept its pixels\n",
               ok ? "PASS" : "FAIL");
        s_fail |= !ok;
        free(green);
        free(first);
    }

    /* 4: flip with no window: must not crash. */
    {
        Nv2aGpuSurface front = make_surface(0x1000, 0x2000, 2, 64, 48);
        front.scanout_va = 0;

        nv2a_d3d9_set_window(NULL);
        b->flip(&front);
        printf("PASS: flip without a window did not crash\n");
    }

    /* 5: out-of-range readbacks fail cleanly. */
    {
        uint32_t *px = malloc(4 * 4 * 4);
        int ok = px != NULL;
        ok = ok && nv2a_d3d9_read_surface(0x1000, 40, 40, 30, 8, px) != 0;
        ok = ok && nv2a_d3d9_read_surface(0x1000, 60, 44, 16, 16, px) != 0;
        ok = ok && nv2a_d3d9_read_surface(0xFFFF, 0, 0, 4, 4, px) != 0;
        printf("%s: out-of-range / unknown-VA readbacks fail cleanly\n",
               ok ? "PASS" : "FAIL");
        s_fail |= !ok;
        free(px);
    }

    /* ---- Part 2: GPU SCREEN quad draw and readback ----------------------- */
    {
        float verts[12] = { 10,10,0,  50,10,0,  50,40,0,  10,40,0 };
        Nv2aGpuAttr attr[NV2A_GPU_ATTRS];
        memset(attr, 0, sizeof(attr));
        attr[0].type = 2;
        attr[0].size = 3;
        attr[0].stride = 12;
        attr[0].data = (const uint8_t *)verts;
        attr[0].span = sizeof(verts);
        attr[3].current[0] = 1.0f;
        attr[3].current[1] = 0.0f;
        attr[3].current[2] = 0.0f;
        attr[3].current[3] = 1.0f;

        Nv2aGpuTransform xf;
        memset(&xf, 0, sizeof(xf));
        xf.mode = NV2A_GPU_XF_SCREEN;
        xf.color_attr = 3;
        xf.texcoord_attr = 0;

        Nv2aGpuDraw d;
        memset(&d, 0, sizeof(d));
        d.primitive = 8;
        static const uint32_t idx2[4] = { 0, 1, 2, 3 };
        d.indices = idx2;
        d.index_count = 4;
        d.first = 0;
        d.vertex_count = 4;
        memcpy(d.attr, attr, sizeof(attr));
        d.xf = xf;
        d.state = NULL;

        Nv2aGpuSurface s = make_surface(0x3000, 0, 0, 64, 48);
        Nv2aGpuClear c5 = make_clear(0xF0, 0xFF000000, 0, 0, 64, 48);
        b->clear(&s, NULL, &c5);
        b->draw(&s, &d);

        uint32_t px[64 * 48];
        int ok = nv2a_d3d9_read_surface(0x3000, 0, 0, 64, 48, px) == 0;
        if (ok) {
            /* (30,25) is inside the quad [10,50]x[10,40] */
            if (px[25 * 64 + 30] != 0xFFFF0000) {
                printf("gpu: inside pixel (30,25) is 0x%08X expected 0xFFFF0000\n",
                       px[25 * 64 + 30]);
                ok = 0;
            }
            /* (5,5) is outside */
            if (px[5 * 64 + 5] != 0xFF000000) {
                printf("gpu: outside pixel (5,5) is 0x%08X expected 0xFF000000\n",
                       px[5 * 64 + 5]);
                ok = 0;
            }
        }
        printf("%s: GPU SCREEN quad draw and readback\n", ok ? "PASS" : "FAIL");
        s_fail |= !ok;

        /* The same quad through a window clip of 20..28 x 16..24. */
        s.clip_w = 64; s.clip_h = 48;
        s.win_set = 1;
        s.win_x0 = 20; s.win_y0 = 16; s.win_x1 = 28; s.win_y1 = 24;
        b->clear(&s, NULL, &c5);
        b->draw(&s, &d);
        ok = nv2a_d3d9_read_surface(0x3000, 0, 0, 64, 48, px) == 0
             && px[20 * 64 + 24] == 0xFFFF0000
             && px[20 * 64 + 19] == 0xFF000000 && px[20 * 64 + 28] == 0xFF000000
             && px[15 * 64 + 24] == 0xFF000000 && px[24 * 64 + 24] == 0xFF000000;
        printf("%s: GPU draw stays inside the window clip\n", ok ? "PASS" : "FAIL");
        s_fail |= !ok;

        /* An edge in the middle of a guest pixel: half of it is drawn, where
         * the guest's own size gives all of it or nothing. The title's 2x1
         * anti-aliasing takes the doubling across, until it uses the surface
         * without. */
        for (i = 2; i && twice; i--) {
            const float x0 = 10.5f / (float)i, x1 = 50.0f / (float)i;
            const float edge[12] = { x0,10.5f,0,  x1,10.5f,0,  x1,40,0,  x0,40,0 };
            uint32_t r, g;
            memcpy(verts, edge, sizeof edge);
            s = make_surface(0x31000, 0, 0, 64, 48);
            s.aa_sx = i;
            s.aa_sy = 1;
            b->clear(&s, NULL, &c5);
            b->draw(&s, &d);
            ok = nv2a_d3d9_read_surface(0x31000, 0, 0, 64, 48, px) == 0;
            r = (px[25 * 64 + 10] >> 16) & 0xFF;
            g = (px[10 * 64 + 30] >> 16) & 0xFF;
            printf("  %ux1: the edges' pixels %02X across, %02X down\n", i, r, g);
            ok = ok && (i == 2 ? r == 0 || r == 0xFF : r > 0x70 && r < 0x90) && g > 0x70 && g < 0x90
                 && px[25 * 64 + 30] == 0xFFFF0000u;
            printf("%s: 960 lines with the title's own %ux1 anti-aliasing\n", ok ? "PASS" : "FAIL", i);
            s_fail |= !ok;
        }
    }

    /* ---- Part 3: depth test ---------------------------------------------- */
    {
        Nv2aGpuSurface s = make_surface(0x4000, 0x5000, 2, 64, 48);
        /* Clear colour black, Z to 1.0 (zstencil top 24 bits = 0xFFFFFF),
         * flags 0xF1 = clear colour + Z. */
        Nv2aGpuClear c = make_clear(0xF1, 0xFF000000, 0, 0, 64, 48);
        c.zstencil = 0xFFFFFF00u;   /* Z24 depth 1.0 in bits 8-31 */
        b->clear(&s, NULL, &c);

        /* One vertex array per quad: z in depth units (Z24: 0..16777215). */
        static float verts[3][12];
        static const float zq[3] = { 0.5f * 16777215.0f, 0.75f * 16777215.0f,
                                     0.25f * 16777215.0f };
        uint32_t idx[4] = { 0, 1, 2, 3 };
        for (int qi = 0; qi < 3; qi++) {
            static const float xy[8] = { 10,10, 50,10, 50,40, 10,40 };
            for (int k = 0; k < 4; k++) {
                verts[qi][k * 3 + 0] = xy[k * 2 + 0];
                verts[qi][k * 3 + 1] = xy[k * 2 + 1];
                verts[qi][k * 3 + 2] = zq[qi];
            }
        }

        /* Build three draws with explicit render state. */
        Nv2aRenderState rs_depth;
        memset(&rs_depth, 0, sizeof(rs_depth));
        rs_depth.color_mask        = 0x01010101u;   /* A R G B on */
        rs_depth.depth_test_enable = 1;
        rs_depth.depth_func        = 0x203;   /* LEQUAL */
        rs_depth.depth_write       = 1;

        Nv2aGpuDraw d1, d2, d3;
        for (int qi = 0; qi < 3; qi++) {
            Nv2aGpuDraw *d = (qi == 0) ? &d1 : (qi == 1) ? &d2 : &d3;
            Nv2aGpuAttr attr[NV2A_GPU_ATTRS];
            memset(attr, 0, sizeof(attr));
            attr[0].type = 2; attr[0].size = 3; attr[0].stride = 12;
            attr[0].data = (const uint8_t *)verts[qi]; attr[0].span = sizeof(verts[qi]);
            uint32_t color = (qi == 0) ? 0xFFFF0000 : (qi == 1) ? 0xFF00FF00 : 0xFF0000FF;
            attr[3].current[0] = ((color >> 16) & 0xFF) / 255.0f;
            attr[3].current[1] = ((color >>  8) & 0xFF) / 255.0f;
            attr[3].current[2] = ( color        & 0xFF) / 255.0f;
            attr[3].current[3] = ((color >> 24) & 0xFF) / 255.0f;

            Nv2aGpuTransform xf;
            memset(&xf, 0, sizeof(xf));
            xf.mode = NV2A_GPU_XF_SCREEN;
            xf.color_attr = 3;
            xf.texcoord_attr = 0;

            memset(d, 0, sizeof(*d));
            d->primitive = 8;               /* QUADLIST */
            d->indices = idx;
            d->index_count = 4;
            d->first = 0;
            d->vertex_count = 4;
            memcpy(d->attr, attr, sizeof(attr));
            d->xf = xf;
            d->state = &rs_depth;
        }

        b->draw(&s, &d1);   /* red at z=0.5*zmax */
        b->draw(&s, &d2);   /* green at z=0.75*zmax: should be occluded */

        static uint32_t px[64 * 48];
        int ok = nv2a_d3d9_read_surface(0x4000, 0, 0, 64, 48, px) == 0;
        if (ok) {
            uint32_t v = px[25 * 64 + 30];
            /* After d2 (green, deeper): must still be red. */
            if (v != 0xFFFF0000) {
                printf("depth: after green@0.75 pixel (30,25) is 0x%08X, expected 0xFFFF0000\n", v);
                ok = 0;
            }
        }
        b->draw(&s, &d3);   /* blue at z=0.25*zmax: should replace red */
        ok = ok && nv2a_d3d9_read_surface(0x4000, 0, 0, 64, 48, px) == 0;
        if (ok) {
            /* After d3 (blue, shallower): must be blue. */
            uint32_t v = px[25 * 64 + 30];
            if (v != 0xFF0000FF) {
                printf("depth: after blue@0.25 pixel (30,25) is 0x%08X, expected 0xFF0000FF\n", v);
                ok = 0;
            }
        }
        printf("%s: depth test LEQUAL with writes (red kept, blue replaces)\n",
               ok ? "PASS" : "FAIL");
        s_fail |= !ok;
    }

    /* ---- Part 3: blend test ------------------------------------------------ */
    {
        Nv2aGpuSurface s = make_surface(0x6000, 0, 0, 64, 48);
        /* Clear to black (no zeta). */
        Nv2aGpuClear c = make_clear(0xF0, 0xFF000000, 0, 0, 64, 48);
        b->clear(&s, NULL, &c);

        float verts[12] = { 10,10,0,  50,10,0,  50,40,0,  10,40,0 };
        Nv2aGpuAttr attr[NV2A_GPU_ATTRS];
        memset(attr, 0, sizeof(attr));
        attr[0].type = 2; attr[0].size = 3; attr[0].stride = 12;
        attr[0].data = (const uint8_t *)verts; attr[0].span = sizeof(verts);
        /* white with alpha 0.5 */
        attr[3].current[0] = 1.0f;
        attr[3].current[1] = 1.0f;
        attr[3].current[2] = 1.0f;
        attr[3].current[3] = 0.5f;

        Nv2aGpuTransform xf;
        memset(&xf, 0, sizeof(xf));
        xf.mode = NV2A_GPU_XF_SCREEN;
        xf.color_attr = 3;
        xf.texcoord_attr = 0;

        Nv2aGpuDraw d;
        memset(&d, 0, sizeof(d));
        d.primitive = 8;
        uint32_t idx_blend[4] = { 0, 1, 2, 3 };
        d.indices = idx_blend;
        d.index_count = 4;
        d.first = 0;
        d.vertex_count = 4;
        memcpy(d.attr, attr, sizeof(attr));
        d.xf = xf;

        Nv2aRenderState rs_blend;
        memset(&rs_blend, 0, sizeof(rs_blend));
        rs_blend.color_mask    = 0x01010101u;     /* A R G B on */
        rs_blend.blend_enable  = 1;
        rs_blend.blend_src     = 0x302;           /* SRC_ALPHA */
        rs_blend.blend_dst     = 0x303;           /* ONE_MINUS_SRC_ALPHA */
        rs_blend.blend_eq      = 0x8006;          /* ADD */
        d.state = &rs_blend;

        b->draw(&s, &d);

        uint32_t px[64 * 48];
        int ok = nv2a_d3d9_read_surface(0x6000, 0, 0, 64, 48, px) == 0;
        if (ok) {
            uint32_t v = px[25 * 64 + 30];
            /* Blend of white@0.5 into black@1.0: each RGB channel ≈ 0x80. */
            uint8_t r = (v >> 16) & 0xFF;
            uint8_t g = (v >>  8) & 0xFF;
            uint8_t bl =  v        & 0xFF;
            if (r < 0x7F || r > 0x81 || g < 0x7F || g > 0x81 ||
                bl < 0x7F || bl > 0x81) {
                printf("blend: pixel (30,25) is 0x%08X (rgb %02X %02X %02X), expected ~0xFF808080\n",
                       v, r, g, bl);
                ok = 0;
            }
        }
        printf("%s: blend SRC_ALPHA / ONE_MINUS_SRC_ALPHA into black\n",
               ok ? "PASS" : "FAIL");
        s_fail |= !ok;
    }

    /* ---- Part 4: texture stage 0 test ------------------------------------------- */
    {
        /* Set the fake decoder via the hook */
        nv2a_d3d9_set_texture_decoder(tex_test_decoder);

        /* Draw a SCREEN quad (10,10)-(50,40) with colour (1,1,1,1) */
        float verts[12] = { 10,10,0,  50,10,0,  50,40,0,  10,40,0 };
        float tcoords[8] = { 0,0,  1,0,  1,1,  0,1 };
        Nv2aGpuAttr attr[NV2A_GPU_ATTRS];
        memset(attr, 0, sizeof(attr));
        attr[0].type = 2;            /* float */
        attr[0].size = 3;
        attr[0].stride = 12;
        attr[0].data = (const uint8_t *)verts;
        attr[0].span = sizeof(verts);
        attr[9].type = 2;            /* float */
        attr[9].size = 2;
        attr[9].stride = 8;
        attr[9].data = (const uint8_t *)tcoords;
        attr[9].span = sizeof(tcoords);
        attr[3].current[0] = 1.0f;   /* white: the texel passes unchanged */
        attr[3].current[1] = 1.0f;
        attr[3].current[2] = 1.0f;
        attr[3].current[3] = 1.0f;

        Nv2aGpuTransform xf;
        memset(&xf, 0, sizeof(xf));
        xf.mode = NV2A_GPU_XF_SCREEN;
        xf.color_attr = 3;
        xf.texcoord_attr = 9;

        Nv2aGpuDraw d;
        memset(&d, 0, sizeof(d));
        d.primitive = 8;             /* QUADLIST */
        static const uint32_t idx[4] = { 0, 1, 2, 3 };
        d.indices = idx;
        d.index_count = 4;
        d.first = 0;
        d.vertex_count = 4;
        memcpy(d.attr, attr, sizeof(attr));
        d.xf = xf;
        d.state = NULL;
        d.textured = 1;
        d.tex[0].valid = 1;
        d.tex[0].enabled = 1;
        d.tex[0].normalized = 1;     /* use normalized coords */
        d.tex[0].width = 4;
        d.tex[0].height = 4;
        d.tex[0].color = 0x06;
        d.tex[0].offset = 0x00100000;   /* not a target: decoded, not sampled from the GPU */
        d.tex[0].addr_u = 3;         /* CLAMP */
        d.tex[0].addr_v = 3;         /* CLAMP */
        d.tex[0].filter = 0;         /* point */
        d.tex[0].levels = 1;

        /* The draw will bind the texture via the decoder stub.
         * With normalized=1 and checker pattern: (15,15) in top-left quarter -> white,
         * (45,15) in top-right quarter -> red */
        Nv2aGpuSurface s_tex = make_surface(0, 0, 0, 64, 48);
        b->draw(&s_tex, &d);

        uint32_t px[64 * 48];
        int ok = nv2a_d3d9_read_surface(0, 0, 0, 64, 48, px) == 0;
        if (ok) {
            /* (15,15) is in the top-left quarter of the quad, sampling from tex coords (0,0)->(1,1).
             * With 4x4 checker: top-left 2x2 texels are white (0xFFFFFFFF) */
            if (px[15 * 64 + 15] != 0xFFFFFFFF) {
                printf("texture: normalized 1 pixel (15,15) is 0x%08X expected 0xFFFFFFFF\n",
                       px[15 * 64 + 15]);
                ok = 0;
            }
            /* (45,15) is in the top-right quarter.
             * With 4x4 checker: remaining texels are red (0xFF0000FF) */
            if (px[15 * 64 + 45] != 0xFF0000FF) {
                printf("texture: normalized 1 pixel (45,15) is 0x%08X expected 0xFF0000FF\n",
                       px[15 * 64 + 45]);
                ok = 0;
            }
        }
        printf("%s: texture stage 0 normalized=1 checker top-left and top-right pixels\n",
               ok ? "PASS" : "FAIL");
        s_fail |= !ok;

        /* Same test with normalized=0 and texel-space coords (0,0) (4,0) (4,4) (0,4) */
        memset(&xf, 0, sizeof(xf));
        xf.mode = NV2A_GPU_XF_SCREEN;
        xf.color_attr = 3;
        xf.texcoord_attr = 9;
        float tcoords_texel[8] = { 0,0,  4,0,  4,4,  0,4 };
        memset(attr, 0, sizeof(attr));
        attr[0].type = 2;
        attr[0].size = 3;
        attr[0].stride = 12;
        attr[0].data = (const uint8_t *)verts;
        attr[0].span = sizeof(verts);
        attr[9].type = 2;
        attr[9].size = 2;
        attr[9].stride = 8;
        attr[9].data = (const uint8_t *)tcoords_texel;
        attr[9].span = sizeof(tcoords_texel);
        attr[3].current[0] = 1.0f;
        attr[3].current[1] = 1.0f;
        attr[3].current[2] = 1.0f;
        attr[3].current[3] = 1.0f;

        memset(&d, 0, sizeof(d));
        d.primitive = 8;
        d.indices = idx;
        d.index_count = 4;
        d.first = 0;
        d.vertex_count = 4;
        memcpy(d.attr, attr, sizeof(attr));
        d.xf = xf;
        d.state = NULL;
        d.textured = 1;
        d.tex[0].valid = 1;
        d.tex[0].enabled = 1;
        d.tex[0].normalized = 0;     /* use texel coords */
        d.tex[0].width = 4;
        d.tex[0].height = 4;
        d.tex[0].color = 0x06;
        d.tex[0].offset = 0x00100000;   /* not a target: decoded, not sampled from the GPU */
        d.tex[0].addr_u = 3;         /* CLAMP */
        d.tex[0].addr_v = 3;         /* CLAMP */
        d.tex[0].filter = 0;         /* point */
        d.tex[0].levels = 1;

        /* When normalized=0, we divide u/v by width/height.
         * Coords: (0,0)->(0,0), (4,0)->(1,0), (4,4)->(1,1), (0,4)->(0,1)
         * Same result as normalized=1 case */
        Nv2aGpuSurface s_tex2 = make_surface(0, 0, 0, 64, 48);
        b->draw(&s_tex2, &d);

        ok = nv2a_d3d9_read_surface(0, 0, 0, 64, 48, px) == 0;
        if (ok) {
            if (px[15 * 64 + 15] != 0xFFFFFFFF) {
                printf("texture: normalized 0 pixel (15,15) is 0x%08X expected 0xFFFFFFFF\n",
                       px[15 * 64 + 15]);
                ok = 0;
            }
            if (px[15 * 64 + 45] != 0xFF0000FF) {
                printf("texture: normalized 0 pixel (45,15) is 0x%08X expected 0xFF0000FF\n",
                       px[15 * 64 + 45]);
                ok = 0;
            }
        }
        printf("%s: texture stage 0 normalized=0 texel top-left and top-right pixels\n",
               ok ? "PASS" : "FAIL");
        s_fail |= !ok;
    }

    /* ---- vertex programs: vs_1_1 on the GPU against the CPU interpreter --
     * mov oPos, v0 ; mov oD0, v3 (final): a quad whose positions are already
     * logical pixels with w = 1, its colour from attribute 3. */
    {
        static uint32_t prog[NV2A_GPU_PROGRAM_SLOTS][4];
        static float consts[NV2A_GPU_CONSTANTS][4];
        static const float verts[12] = { 10,10,0,  50,10,0,  50,40,0,  10,40,0 };
        static const float wverts[16] = { 10,10,0,1,  50,10,0,1,  50,40,0,1,  10,40,0,1 };
        static const uint32_t idx[4] = { 0, 1, 2, 3 };
        static uint32_t px[64 * 48];
        uint32_t tok[NV2A_VS11_MAX_TOKENS];
        Nv2aVs11Info info;
        Nv2aRenderState rs;
        Nv2aGpuDraw d;
        Nv2aGpuSurface surf;
        Nv2aGpuClear clr;
        int pass_no, ok = 1;

        memset(prog, 0, sizeof prog);
        set_field(prog[0], 1, 21, 4, 1);        /* MAC MOV */
        set_field(prog[0], 2, 26, 2, 2);        /* A = v[...] */
        set_field(prog[0], 1, 9, 4, 0);         /* v0 */
        set_field(prog[0], 1, 0, 8, 0x1B);      /* .xyzw */
        set_field(prog[0], 3, 12, 4, 0xF);      /* output mask xyzw */
        set_field(prog[0], 3, 11, 1, 1);        /* an output, not c[] */
        set_field(prog[0], 3, 3, 8, 0);         /* o[0] = oPos */
        memcpy(prog[1], prog[0], sizeof prog[0]);
        set_field(prog[1], 1, 9, 4, 3);         /* v3 */
        set_field(prog[1], 3, 3, 8, 3);         /* o[3] = oD0 */
        set_field(prog[1], 3, 0, 1, 1);         /* final */

        ok = nv2a_vs11_translate((const uint32_t (*)[4])prog, NV2A_GPU_PROGRAM_SLOTS, 0, tok,
                                 NV2A_VS11_MAX_TOKENS, &info) != 0
             && info.inputs == ((1u << 0) | (1u << 3)) && info.cmap_n == 0;
        if (!ok)
            printf("vs11: translation failed (%s), inputs 0x%X, constants %u\n",
                   info.fail ? info.fail : "-", info.inputs, info.cmap_n);
        /* The interpreter holds the same program, for the CPU pass. */
        {
            uint32_t sl;
            for (sl = 0; sl < 2; sl++)
                nv2a_vsh_set_instruction(sl, prog[sl]);
            nv2a_vsh_set_start_slot(0);
        }
        for (pass_no = 0; pass_no < 2 && ok; pass_no++) {
            Nv2aGpuAttr attr[NV2A_GPU_ATTRS];
            memset(attr, 0, sizeof attr);
            attr[0].type = 2; attr[0].size = pass_no ? 4 : 3; attr[0].stride = pass_no ? 16 : 12;
            attr[0].data = pass_no ? (const uint8_t *)wverts : (const uint8_t *)verts;
            attr[0].span = pass_no ? sizeof wverts : sizeof verts;
            attr[0].current[3] = 1.0f;
            attr[3].current[0] = 1.0f; attr[3].current[3] = 1.0f;      /* red */
            memset(&rs, 0, sizeof rs);
            rs.color_mask = 0x01010101u;
            memset(&d, 0, sizeof d);
            d.primitive = 8;
            d.indices = idx; d.index_count = 4; d.first = 0; d.vertex_count = 4;
            memcpy(d.attr, attr, sizeof attr);
            d.xf.mode = NV2A_GPU_XF_PROGRAM;
            d.xf.program = (const uint32_t (*)[4])(pass_no ? (const void *)nv2a_vsh_program_memory()
                                                           : (const void *)prog);
            d.xf.program_start = 0;
            d.xf.constants = (const float (*)[4])consts;
            d.state = &rs;
            /* Pass 0: the shader; pass 1: the CPU interpreter. */
            nv2a_d3d9_set_vs_enabled(pass_no == 0);
            surf = make_surface(0x7000, 0, 0, 64, 48);
            clr = make_clear(0xF0, 0xFF000000, 0, 0, 64, 48);
            b->clear(&surf, NULL, &clr);
            b->draw(&surf, &d);
            if (nv2a_d3d9_read_surface(0x7000, 0, 0, 64, 48, px) != 0
                || px[25 * 64 + 30] != 0xFFFF0000u || px[5 * 64 + 5] != 0xFF000000u) {
                printf("vs11 %s: inside 0x%08X (expected 0xFFFF0000), outside 0x%08X\n",
                       pass_no ? "CPU" : "GPU", px[25 * 64 + 30], px[5 * 64 + 5]);
                ok = 0;
            }
        }
        nv2a_d3d9_set_vs_enabled(1);
        printf("%s: vertex program as vs_1_1 (GPU) and through the interpreter (CPU)\n",
               ok ? "PASS" : "FAIL");
        s_fail |= !ok;

        /* Every format an array can have, packed as small as the title has it:
         * the colour the shader reads is what nv2a_gpu_attr_decode() says, with
         * the position a float or a short, for an array and for one value. */
        {
            static const uint8_t bytes[2][16] = {
                { 0x33, 0x66, 0x99, 0xCC, 0x11, 0x44, 0x22, 0x55, 0, 0, 0, 0, 0, 0, 0, 0 },
                { 0 } };
            static const float floats[4] = { 0.25f, 0.5f, 0.75f, 0.4f };
            static const int16_t shorts[4] = { 1, 0, 1, 1 };
            static const int16_t sverts[16] = { 10,10,0,1,  50,10,0,1,  50,40,0,1,  10,40,0,1 };
            static const uint32_t types[7] = { 0, 1, 2, 4, 5, 6, 99 };
            uint32_t ti, size, bad = 0, tried = 0, k, at_short;
            for (ti = 0; ti < 7; ti++)
                for (size = 1; size <= 4; size++)
                    for (at_short = 0; at_short < 2; at_short++) {
                        Nv2aGpuAttr attr[NV2A_GPU_ATTRS];
                        uint8_t data[4 * 20];
                        float want[4];
                        const uint32_t type = types[ti];
                        const uint8_t *one = type == 2 ? (const uint8_t *)floats
                                           : type == 5 ? (const uint8_t *)shorts : bytes[0];
                        int differs = 0;
                        for (k = 0; k < 4; k++)
                            memcpy(data + 20 * k, one, 16);
                        memset(attr, 0, sizeof attr);
                        attr[0].type = at_short ? 5 : 2;
                        attr[0].size = at_short ? 1 + size : 3;
                        if (attr[0].size > 4) attr[0].size = 4;
                        attr[0].stride = at_short ? 8 : 12;
                        attr[0].data = at_short ? (const uint8_t *)sverts : (const uint8_t *)verts;
                        attr[0].span = at_short ? sizeof sverts : sizeof verts;
                        if (type == 99) {                       /* no array: one value */
                            memcpy(want, floats, 16);
                            want[size - 1] = 51.0f / 255.0f;
                            if (at_short)                       /* bytes exactly */
                                for (k = 0; k < 4; k++)
                                    want[k] = (float)(51 * k) / 255.0f;
                            memcpy(attr[3].current, want, 16);
                        } else {
                            attr[3].type = type; attr[3].size = type == 0 ? 4 : size;
                            attr[3].stride = 20; attr[3].data = data; attr[3].span = sizeof data;
                            nv2a_gpu_attr_decode(attr[3].type, attr[3].size, one, want);
                        }
                        memset(&rs, 0, sizeof rs);
                        rs.color_mask = 0x01010101u;
                        memset(&d, 0, sizeof d);
                        d.primitive = 8;
                        d.indices = idx; d.index_count = 4; d.vertex_count = 4;
                        memcpy(d.attr, attr, sizeof attr);
                        d.xf.mode = NV2A_GPU_XF_PROGRAM;
                        d.xf.program = (const uint32_t (*)[4])prog;
                        d.xf.constants = (const float (*)[4])consts;
                        d.state = &rs;
                        b->clear(&surf, NULL, &clr);
                        b->draw(&surf, &d);
                        tried++;
                        if (nv2a_d3d9_read_surface(0x7000, 0, 0, 64, 48, px) != 0)
                            differs = 1;
                        for (k = 0; k < 4 && !differs; k++) {
                            const float w = want[k] < 0.0f ? 0.0f : want[k] > 1.0f ? 1.0f : want[k];
                            const int is = (int)(px[25 * 64 + 30] >> (k == 3 ? 24 : 16 - 8 * k)) & 255;
                            const int off = is - (int)(w * 255.0f + 0.5f);
                            differs = off < -1 || off > 1;
                        }
                        if (px[5 * 64 + 5] != 0xFF000000u)
                            differs = 1;
                        if (differs) {
                            bad++;
                            printf("vertex format type %u size %u position %s: 0x%08X, expected "
                                   "%.3f %.3f %.3f %.3f\n", type, size, at_short ? "short" : "float",
                                   px[25 * 64 + 30], want[0], want[1], want[2], want[3]);
                        }
                    }
            printf("%s: %u vertex formats as the title stores them\n", bad ? "FAIL" : "PASS", tried);
            s_fail |= bad != 0;
        }
        /* The mesh pool: more meshes than it holds -- some drawn in every frame, some passing by, one the
         * title writes in every frame, one that grows by some vertices a frame. Each must come out in its
         * own colour whatever the pool did with it. Runs when RECOMP_NV2A_D3D9_POOL_MB is set. */
        if (getenv("RECOMP_NV2A_D3D9_POOL_MB")) {
            enum { MESHES = 120, VERTS = 20000, HOTS = 20, FRAMES = 90 };
            const size_t mesh_bytes = (size_t)VERTS * 16, all = (size_t)(MESHES + 2) * mesh_bytes;
            uint8_t *mem = (uint8_t *)VirtualAlloc(NULL, all, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            Nv2aGpuSurface front = make_surface(0x7000, 0, 0, 64, 48);
            uint32_t f, m, k, bad = 0, drawn = 0;
            int tracked = mem && guest_dirty_init(mem, all & ~(size_t)4095, NULL, 0);
            nv2a_d3d9_set_vs_enabled(1);
            for (m = 0; mem && m < MESHES + 2; m++)
                for (k = 0; k < VERTS; k++) {
                    const float p[3] = { k % 4 == 0 || k % 4 == 3 ? 10.0f : 50.0f, k % 4 < 2 ? 10.0f : 40.0f, 0.0f };
                    const uint32_t c = 0xFF000000u | (m * 37u % 256) << 16 | (m * 91u % 256) << 8 | (m * 3u % 256);
                    memcpy(mem + m * mesh_bytes + k * 16, p, 12);
                    memcpy(mem + m * mesh_bytes + k * 16 + 12, &c, 4);
                }
            for (f = 0; tracked && f < FRAMES; f++) {
                for (k = 0; k < HOTS + 12 + 2; k++) {
                    Nv2aGpuAttr attr[NV2A_GPU_ATTRS];
                    uint32_t count = VERTS, want, c;
                    m = k < HOTS ? k : k < HOTS + 12 ? HOTS + (f * 3 + (k - HOTS)) % (MESHES - HOTS) : MESHES + (k - HOTS - 12);
                    if (m >= MESHES) {                      /* the title writes these two; the second one grows */
                        uint32_t j;
                        c = 0xFF000000u | (f * 53u % 256) << 16 | (m == MESHES ? 0x8000u : 0x40u) | (f * 7u % 256);
                        if (m == MESHES + 1)
                            count = 400 + f * 200;
                        if (m == MESHES + 1 || f % 4 != 3)  /* the first one rests every fourth frame */
                            for (j = 0; j < 4; j++)
                                memcpy(mem + m * mesh_bytes + j * 16 + 12, &c, 4);
                    }
                    memcpy(&want, mem + m * mesh_bytes + 12, 4);
                    memset(attr, 0, sizeof attr);
                    attr[0].type = 2; attr[0].size = 3; attr[0].stride = 16;
                    attr[0].data = mem + m * mesh_bytes; attr[0].span = (uint32_t)mesh_bytes;
                    attr[0].guest_va = 0x00100000u + (uint32_t)(m * mesh_bytes);
                    attr[0].current[3] = 1.0f;
                    attr[3].type = 0; attr[3].size = 4; attr[3].stride = 16;
                    attr[3].data = mem + m * mesh_bytes + 12; attr[3].span = (uint32_t)mesh_bytes - 12;
                    attr[3].guest_va = attr[0].guest_va + 12;
                    memset(&rs, 0, sizeof rs);
                    rs.color_mask = 0x01010101u;
                    memset(&d, 0, sizeof d);
                    d.primitive = 8;
                    d.indices = idx; d.index_count = 4; d.first = 0; d.vertex_count = count;
                    memcpy(d.attr, attr, sizeof attr);
                    d.xf.mode = NV2A_GPU_XF_PROGRAM;
                    d.xf.program = (const uint32_t (*)[4])prog;
                    d.xf.constants = (const float (*)[4])consts;
                    d.state = &rs;
                    b->clear(&surf, NULL, &clr);
                    b->draw(&surf, &d);
                    if (m >= MESHES)
                        b->draw(&surf, &d);                 /* a second pass of the same frame */
                    drawn++;
                    if (nv2a_d3d9_read_surface(0x7000, 0, 0, 64, 48, px) != 0 || ((px[25 * 64 + 30] ^ want) & 0xFFFFFF)) {
                        if (bad++ < 8)
                            printf("pool: frame %u mesh %u: 0x%08X, expected 0x%08X\n", f, m, px[25 * 64 + 30], want);
                    }
                }
                b->flip(&front);
            }
            printf("%s: %u draws of meshes in a pool smaller than they are%s\n", bad || !tracked ? "FAIL" : "PASS",
                   drawn, tracked ? "" : " (no write tracking)");
            s_fail |= bad != 0 || !tracked;
            guest_dirty_shutdown();
            if (mem)
                VirtualFree(mem, 0, MEM_RELEASE);
        }
    }

    /* ---- vertex programs: values, not temps, take vs_1_1 registers --------
     * oPos = v0; R0 = v3; R1 = R0; ... R11 = R10; R0 = R11; oD0 = R0. All 12
     * NV2A temps and oPos are used, one value live at a time: it must fit
     * (one register per temp left none for oPos) and draw v3's colour. */
    {
        static uint32_t prog[NV2A_GPU_PROGRAM_SLOTS][4];
        static float consts[NV2A_GPU_CONSTANTS][4];
        static const float verts[12] = { 10,10,0,  50,10,0,  50,40,0,  10,40,0 };
        static const uint32_t idx[4] = { 0, 1, 2, 3 };
        static uint32_t px[64 * 48];
        uint32_t tok[NV2A_VS11_MAX_TOKENS], k;
        Nv2aVs11Info info;
        Nv2aRenderState rs;
        Nv2aGpuDraw d;
        Nv2aGpuSurface surf;
        Nv2aGpuClear clr;
        Nv2aGpuAttr attr[NV2A_GPU_ATTRS];
        int ok;

        memset(prog, 0, sizeof prog);
        set_field(prog[0], 1, 21, 4, 1);        /* MAC MOV oPos, v0 */
        set_field(prog[0], 2, 26, 2, 2);
        set_field(prog[0], 1, 9, 4, 0);
        set_field(prog[0], 1, 0, 8, 0x1B);
        set_field(prog[0], 3, 12, 4, 0xF);
        set_field(prog[0], 3, 11, 1, 1);
        set_field(prog[0], 3, 3, 8, 0);
        for (k = 1; k <= 13; k++) {             /* the chain through R0..R11, R0 */
            uint32_t dst = k == 13 ? 0u : k - 1u, src = k - 2u;
            set_field(prog[k], 1, 21, 4, 1);    /* MAC MOV */
            set_field(prog[k], 1, 0, 8, 0x1B);  /* A.xyzw */
            if (k == 1) {
                set_field(prog[k], 2, 26, 2, 2);        /* A = v3 */
                set_field(prog[k], 1, 9, 4, 3);
            } else {
                set_field(prog[k], 2, 26, 2, 1);        /* A = R(src) */
                set_field(prog[k], 2, 28, 4, src);
            }
            set_field(prog[k], 3, 20, 4, dst);  /* temp destination */
            set_field(prog[k], 3, 24, 4, 0xF);  /* xyzw */
            set_field(prog[k], 3, 3, 8, 0xFF);  /* no output */
        }
        set_field(prog[14], 1, 21, 4, 1);       /* MAC MOV oD0, R0 (final) */
        set_field(prog[14], 1, 0, 8, 0x1B);
        set_field(prog[14], 2, 26, 2, 1);
        set_field(prog[14], 2, 28, 4, 0);
        set_field(prog[14], 3, 12, 4, 0xF);
        set_field(prog[14], 3, 11, 1, 1);
        set_field(prog[14], 3, 3, 8, 3);
        set_field(prog[14], 3, 0, 1, 1);

        ok = nv2a_vs11_translate((const uint32_t (*)[4])prog, NV2A_GPU_PROGRAM_SLOTS, 0, tok,
                                 NV2A_VS11_MAX_TOKENS, &info) != 0;
        if (!ok)
            printf("vs11 values: translation failed (%s)\n", info.fail ? info.fail : "-");
        if (ok) {
            memset(attr, 0, sizeof attr);
            attr[0].type = 2; attr[0].size = 3; attr[0].stride = 12;
            attr[0].data = (const uint8_t *)verts; attr[0].span = sizeof verts;
            attr[0].current[3] = 1.0f;
            attr[3].current[1] = 1.0f; attr[3].current[3] = 1.0f;      /* green */
            memset(&rs, 0, sizeof rs);
            rs.color_mask = 0x01010101u;
            memset(&d, 0, sizeof d);
            d.primitive = 8;
            d.indices = idx; d.index_count = 4; d.first = 0; d.vertex_count = 4;
            memcpy(d.attr, attr, sizeof attr);
            d.xf.mode = NV2A_GPU_XF_PROGRAM;
            d.xf.program = (const uint32_t (*)[4])prog;
            d.xf.program_start = 0;
            d.xf.constants = (const float (*)[4])consts;
            d.state = &rs;
            nv2a_d3d9_set_vs_enabled(1);
            surf = make_surface(0x7000, 0, 0, 64, 48);
            clr = make_clear(0xF0, 0xFF000000, 0, 0, 64, 48);
            b->clear(&surf, NULL, &clr);
            b->draw(&surf, &d);
            if (nv2a_d3d9_read_surface(0x7000, 0, 0, 64, 48, px) != 0
                || px[25 * 64 + 30] != 0xFF00FF00u || px[5 * 64 + 5] != 0xFF000000u) {
                printf("vs11 values: inside 0x%08X (expected 0xFF00FF00), outside 0x%08X\n",
                       px[25 * 64 + 30], px[5 * 64 + 5]);
                ok = 0;
            }
        }
        printf("%s: vertex program with all temps as vs_1_1 (registers by value)\n",
               ok ? "PASS" : "FAIL");
        s_fail |= !ok;

        /* The same picture from 32- and from 16-bit indices, for every kind of
         * batch, through the card's vertex shaders and through the CPU's. */
        if (ok) {
            static float place[12][3], colour[12][4];
            static uint32_t wide_px[64 * 48], list[30];
            static uint16_t list16[30];
            uint32_t prim, on, seed = 5, bad = 0, empty = 0;
            for (k = 0; k < 12; k++) {
                place[k][0] = (float)((seed = seed * 1103515245u + 12345u) >> 16 & 63);
                place[k][1] = (float)((seed = seed * 1103515245u + 12345u) >> 16) * (47.0f / 65535.0f);
                colour[k][0] = (float)(k & 3) / 3.0f;
                colour[k][1] = (float)(k >> 2) / 2.0f;
                colour[k][2] = colour[k][3] = 1.0f;
            }
            for (k = 0; k < 30; k++) {
                seed = seed * 1103515245u + 12345u;
                list[k] = 40000 + (k < 12 ? k : (seed >> 16) % 12);
                list16[k] = (uint16_t)list[k];
            }
            d.attr[0].data = (const uint8_t *)place; d.attr[0].span = sizeof place;
            d.attr[3].type = 2; d.attr[3].size = 4; d.attr[3].stride = 16;
            d.attr[3].data = (const uint8_t *)colour; d.attr[3].span = sizeof colour;
            d.first = 40000;
            d.vertex_count = 12;
            for (on = 0; on < 2; on++) {
                /* pre-transformed vertices are the CPU's */
                d.xf.mode = on ? NV2A_GPU_XF_PROGRAM : NV2A_GPU_XF_SCREEN;
                d.xf.color_attr = 3;
                for (prim = 5; prim <= 10; prim++) {
                    uint32_t lit = 0;
                    d.primitive = prim;
                    d.index_count = prim == 5 ? 29 : prim == 10 ? 7 : 30;
                    d.indices = list; d.indices16 = NULL;
                    b->clear(&surf, NULL, &clr);
                    b->draw(&surf, &d);
                    bad += nv2a_d3d9_read_surface(0x7000, 0, 0, 64, 48, wide_px) != 0;
                    d.indices = NULL; d.indices16 = list16;
                    b->clear(&surf, NULL, &clr);
                    b->draw(&surf, &d);
                    bad += nv2a_d3d9_read_surface(0x7000, 0, 0, 64, 48, px) != 0;
                    bad += memcmp(px, wide_px, sizeof px) != 0;
                    for (k = 0; k < 64 * 48; k++)
                        lit += px[k] != 0xFF000000u;
                    empty += lit < 100;
                }
            }
            printf("%s: 16-bit indices draw what 32-bit ones do (%u differ, %u empty)\n",
                   bad || empty ? "FAIL" : "PASS", bad, empty);
            s_fail |= bad || empty;
        }
    }

    /* ---- vertex programs: relative constant reads c[a0.x + n] ------------ */
    {
        static uint32_t prog[NV2A_GPU_PROGRAM_SLOTS][4];
        static float consts[NV2A_GPU_CONSTANTS][4];
        static const float verts[12] = { 10,10,0,  50,10,0,  50,40,0,  10,40,0 };
        static const uint32_t idx[4] = { 0, 1, 2, 3 };
        static uint32_t px[64 * 48];
        uint32_t tok[NV2A_VS11_MAX_TOKENS];
        Nv2aVs11Info info;
        Nv2aRenderState rs;
        Nv2aGpuDraw d;
        Nv2aGpuSurface surf;
        Nv2aGpuClear clr;
        int ok;

        memset(prog, 0, sizeof prog);
        relative_program(prog, consts);
        ok = nv2a_vs11_translate((const uint32_t (*)[4])prog, NV2A_GPU_PROGRAM_SLOTS, 0, tok,
                                 NV2A_VS11_MAX_TOKENS, &info) != 0
             && info.rel_lo == 100 && info.rel_n == 92;
        if (!ok)
            printf("vs11 relative: translation failed (%s), window %u+%u\n",
                   info.fail ? info.fail : "-", info.rel_lo, info.rel_n);
        if (ok) {
            memset(&rs, 0, sizeof rs);
            rs.color_mask = 0x01010101u;
            memset(&d, 0, sizeof d);
            d.primitive = 8;
            d.indices = idx; d.index_count = 4; d.first = 0; d.vertex_count = 4;
            d.attr[0].type = 2; d.attr[0].size = 3; d.attr[0].stride = 12;
            d.attr[0].data = (const uint8_t *)verts; d.attr[0].span = sizeof verts;
            d.attr[0].current[3] = 1.0f;
            d.attr[9].current[0] = 2.0f; d.attr[9].current[3] = 1.0f;     /* a0 = 2 */
            d.xf.mode = NV2A_GPU_XF_PROGRAM;
            d.xf.program = (const uint32_t (*)[4])prog;
            d.xf.program_start = 0;
            d.xf.constants = (const float (*)[4])consts;
            d.state = &rs;
            nv2a_d3d9_set_vs_enabled(1);
            surf = make_surface(0x7000, 0, 0, 64, 48);
            clr = make_clear(0xF0, 0xFF000000, 0, 0, 64, 48);
            b->clear(&surf, NULL, &clr);
            b->draw(&surf, &d);
            if (nv2a_d3d9_read_surface(0x7000, 0, 0, 64, 48, px) != 0
                || px[25 * 64 + 30] != 0xFFFF00FFu || px[5 * 64 + 5] != 0xFF000000u) {
                printf("vs11 relative: inside 0x%08X (expected 0xFFFF00FF), outside 0x%08X\n",
                       px[25 * 64 + 30], px[5 * 64 + 5]);
                ok = 0;
            }
        }
        printf("%s: vertex program with relative constant reads as vs_1_1\n", ok ? "PASS" : "FAIL");
        s_fail |= !ok;
    }

    /* ---- cube maps: a car's reflections --------------------------------- */
    {
        /* Each direction reads its own face: what the card drew where a
         * surface stands for the face, the latest drawing each time, and the
         * bytes in memory for the rest. Pass 0 has no face drawn, 1 and 2
         * faces 0 and 3, 3 and 4 all six. Pre-transformed vertices carry two
         * coordinates, so the Z faces are drawn but not looked at. */
        static const float dir[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
        uint32_t px[64 * 48], pass, f, got;
        int ok = 1;
        nv2a_d3d9_set_texture_decoder(NULL);
        for (pass = 0; pass < 5; pass++) {
            for (f = 0; f < 6; f++) {
                if (pass > 2 || (pass && f % 3 == 0)) {
                    Nv2aGpuSurface a = make_surface(0x00300000 + f * 64, 0, 0, 4, 4);
                    Nv2aGpuClear c = make_clear(0xF0, 0xFF000000u | pass << 16 | (f + 1) * 0x20u, 0, 0, 4, 4);
                    b->clear(&a, NULL, &c);
                }
            }
            for (f = 0; f < 4; f++) {
                static const uint32_t idx[4] = { 0, 1, 2, 3 };
                static const float verts[12] = { 10,10,0, 50,10,0, 50,40,0, 10,40,0 };
                uint32_t want = pass > 2 || (pass && f % 3 == 0)
                                    ? 0xFF000000u | pass << 16 | (f + 1) * 0x20u
                                    : 0xFF000000u | (f + 1) * 0x201010u;
                float tc[4][2];
                Nv2aGpuDraw d;
                Nv2aGpuSurface s = make_surface(0xA000, 0, 0, 64, 48);
                Nv2aGpuClear c = make_clear(0xF0, 0xFF000000u, 0, 0, 64, 48);
                for (i = 0; i < 4; i++)
                    memcpy(tc[i], dir[f], sizeof tc[i]);
                memset(&d, 0, sizeof d);
                d.primitive = 8;
                d.indices = idx; d.index_count = 4; d.vertex_count = 4;
                d.attr[0].type = 2; d.attr[0].size = 3; d.attr[0].stride = 12;
                d.attr[0].data = (const uint8_t *)verts; d.attr[0].span = sizeof verts;
                d.attr[3].current[0] = d.attr[3].current[1] = 1.0f;
                d.attr[3].current[2] = d.attr[3].current[3] = 1.0f;
                d.attr[9].type = 2; d.attr[9].size = 2; d.attr[9].stride = 8;
                d.attr[9].data = (const uint8_t *)tc; d.attr[9].span = sizeof tc;
                d.attr[9].current[3] = 1.0f;
                d.xf.mode = NV2A_GPU_XF_SCREEN;
                d.xf.color_attr = 3;
                d.xf.texcoord_attr = 9;
                d.textured = 1;
                d.tex[0].valid = 1; d.tex[0].enabled = 1; d.tex[0].normalized = 1;
                d.tex[0].width = 4; d.tex[0].height = 4; d.tex[0].depth = 1; d.tex[0].color = 0x06;
                d.tex[0].offset = 0x00300000; d.tex[0].addr_u = 3; d.tex[0].addr_v = 3;
                d.tex[0].levels = 1; d.tex[0].cube = 1; d.tex[0].format_raw = 4;
                b->clear(&s, NULL, &c);
                b->draw(&s, &d);
                got = nv2a_d3d9_read_surface(0xA000, 0, 0, 64, 48, px) ? 0 : px[25 * 64 + 30];
                if (got != want) {
                    printf("cube: pass %u face %u: 0x%08X, expected 0x%08X\n", pass, f, got, want);
                    ok = 0;
                }
            }
        }
        printf("%s: cube map: faces from memory and faces the title draws\n", ok ? "PASS" : "FAIL");
        s_fail |= !ok;
    }

    /* ---- volumes: the third coordinate's address mode ------------------- */
    {
        /* Two slices, filtered, looked up at r = 0 (pre-transformed vertices
         * carry two coordinates): clamped it is the first slice alone, wrapped
         * half of it is the last. A title keeps a clean and a damaged picture
         * of a car this way. */
        static const uint32_t idx[4] = { 0, 1, 2, 3 };
        static const float verts[12] = { 10,10,0, 50,10,0, 50,40,0, 10,40,0 };
        static const float tc[8] = { 0.5f,0.5f, 0.5f,0.5f, 0.5f,0.5f, 0.5f,0.5f };
        uint32_t px[64 * 48], got[2] = { 0, 0 }, k;
        nv2a_d3d9_set_texture_decoder(NULL);
        for (k = 0; k < 2; k++) {
            Nv2aGpuDraw d;
            Nv2aGpuSurface s = make_surface(0xA000, 0, 0, 64, 48);
            Nv2aGpuClear c = make_clear(0xF0, 0xFF000000u, 0, 0, 64, 48);
            memset(&d, 0, sizeof d);
            d.primitive = 8;
            d.indices = idx; d.index_count = 4; d.vertex_count = 4;
            d.attr[0].type = 2; d.attr[0].size = 3; d.attr[0].stride = 12;
            d.attr[0].data = (const uint8_t *)verts; d.attr[0].span = sizeof verts;
            d.attr[3].current[0] = d.attr[3].current[1] = 1.0f;
            d.attr[3].current[2] = d.attr[3].current[3] = 1.0f;
            d.attr[9].type = 2; d.attr[9].size = 2; d.attr[9].stride = 8;
            d.attr[9].data = (const uint8_t *)tc; d.attr[9].span = sizeof tc;
            d.attr[9].current[3] = 1.0f;
            d.xf.mode = NV2A_GPU_XF_SCREEN;
            d.xf.color_attr = 3;
            d.xf.texcoord_attr = 9;
            d.textured = 1;
            d.tex[0].valid = 1; d.tex[0].enabled = 1; d.tex[0].normalized = 1;
            d.tex[0].width = 4; d.tex[0].height = 4; d.tex[0].depth = 2; d.tex[0].color = 0x06;
            d.tex[0].offset = 0x00310000; d.tex[0].addr_u = 3; d.tex[0].addr_v = 3;
            d.tex[0].addr_p = k ? 1 : 3;
            d.tex[0].filter = 0x02020000;
            d.tex[0].levels = 1; d.tex[0].format_raw = 8;
            b->clear(&s, NULL, &c);
            b->draw(&s, &d);
            if (!nv2a_d3d9_read_surface(0xA000, 0, 0, 64, 48, px))
                got[k] = px[25 * 64 + 30];
        }
        {
            int ok = got[0] == 0xFF2040C0u && got[1] != got[0];
            printf("%s: volume at r = 0: 0x%08X clamped, 0x%08X wrapped\n",
                   ok ? "PASS" : "FAIL", got[0], got[1]);
            s_fail |= !ok;
        }
    }

    /* ---- combiners as ps_1_1 against the CPU evaluator ------------------ */
    {
        int untr = 0, refused = 0, n = 400;
        int bad = nv2a_d3d9_ps_selftest(n, 12345u, 12, 3, &untr, &refused);
        /* Informational while the ps_1_1 path is opt-in: a GPU that does not
         * clamp ps_1_x intermediates to [-1, 1] as the NV2A and GeForce3/4
         * do (MaxPixelShaderValue 1) differs on saturating configurations. */
        printf("INFO: combiners as ps_1_1: %d of %d differ, %d untranslated, %d refused by D3D9\n",
               bad, n, untr, refused);
    }

    /* ---- combiners as ps_2_x against the CPU evaluator ------------------ */
    {
        int refused = 0, n = 600;
        int bad = nv2a_d3d9_ps2x_selftest(n, 54321u, 12, 3, &refused);
        if (bad == -2) {
            printf("SKIP: combiners as ps_2_x: the device has none\n");
        } else {
            printf("%s: combiners as ps_2_x: %d of %d differ, %d refused\n",
                   bad || refused ? "FAIL" : "PASS", bad, n, refused);
            s_fail |= bad != 0 || refused != 0;
        }
    }

    nv2a_d3d9_shutdown();

    if (s_fail) {
        printf("FAIL: one or more checks failed\n");
        return 1;
    }
    printf("PASS: all checks passed\n");
    return 0;
}

