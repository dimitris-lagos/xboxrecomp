/*
 * Standalone regression test for the NV2A D3D9 back end, part 1.
 *
 * Checks that the device, render targets, clear, flip and readback work:
 *   - clears a 64x48 surface (color_va 0x1000, zeta_va 0x2000, zeta_format 2)
 *     to 0xFF336699 in full and reads every pixel back;
 *   - clears the rectangle (8,8)-(24,16) to 0xFFFF0000 and checks a pixel
 *     inside and one outside;
 *   - a second surface (color_va 0x9000, 32x32) cleared to green, checked
 *     against the first keeping its pixels;
 *   - calls flip once (no window: must not crash).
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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "nv2a_d3d9.h"
#include "nv2a_gpu_backend.h"
#include "nv2a_d3d9_verts.h"

/* The one back end symbol the D3D9 file calls back (registering itself);
 * this test registers the vtable through nv2a_d3d9_backend() instead. */
void nv2a_gpu_backend_register(const Nv2aGpuBackend *b) { (void)b; }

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

int main(void)
{
    const Nv2aGpuBackend *b;
    uint32_t i;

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
    }

    nv2a_d3d9_shutdown();

    if (s_fail) {
        printf("FAIL: one or more checks failed\n");
        return 1;
    }
    printf("PASS: all checks passed\n");
    return 0;
}

