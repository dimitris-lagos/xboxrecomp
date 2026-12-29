/* The D3D9 back end on a card whose memory runs out at a high internal
 * resolution: RECOMP_NV2A_D3D9_BUDGET_MB gives it 29 MB for its targets. A
 * 640x480 surface takes 5.3 MB drawn at 1366x1024, as much again for its
 * depth, and 1.2 MB each at its own size. Exit 77: no D3D9 device. */
#include <windows.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_d3d9.h"
#include "nv2a_gpu_backend.h"

void host_sampler_mark(uint32_t tag) { (void)tag; }
void host_sampler_frame(double ms) { (void)ms; }
ptrdiff_t g_xbox_mem_offset;
/* Nothing registers. Of the title's memory only two textures and one with depth are read; how often. */
#define TEXTURE(k) (0x4000000u + 0x1000u * (k))
static uint32_t title_memory[4][0x400], reads[3];
void nv2a_gpu_backend_register(const Nv2aGpuBackend *backend) { (void)backend; }
int nv2a_gpu_decode_texture(const Nv2aGpuTexture *t, uint32_t *px)
{
    const uint32_t k = t->offset == TEXTURE(1);
    uint32_t i;
    if (t->width != 16)
        return 0;
    for (i = 0; i < t->width * t->height; i++)
        px[i] = 0xFF00FF00u;
    reads[k]++;
    return 1;
}
int nv2a_gpu_decode_texture_face(const Nv2aGpuTexture *t, uint32_t f, uint32_t *px) { (void)t; (void)f; (void)px; return 0; }
int nv2a_gpu_decode_texture_level(const Nv2aGpuTexture *t, uint32_t l, uint32_t *px) 
{
    (void)l;
    memset(px, 0xFF, (size_t)t->width * t->height * t->depth * 4);
    reads[2]++;
    return 1;
}
uint32_t nv2a_gpu_texture_face_stride(const Nv2aGpuTexture *t) { return t->width * t->height * 4; }

#define VA(i) (0x100000u * ((i) + 1u))
#define COLOUR(i) (0xFF102030u + 0x101010u * (i))

static const Nv2aGpuBackend *b;
static int failures;
static uint32_t one_depth;              /* the address all surfaces have their depth at; 0: each its own */
#define CHECK(c) do { if (!(c)) { failures++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static Nv2aGpuSurface surface(uint32_t i)
{
    Nv2aGpuSurface s;
    memset(&s, 0, sizeof s);
    s.color_va = VA(i);
    s.zeta_va = one_depth ? one_depth : VA(i) + 0x80000u;
    s.zeta_format = 2;
    s.width = 640;
    s.height = 480;
    s.bytes_per_pixel = 4;
    return s;
}

static void clear(uint32_t i, uint32_t argb)
{
    const Nv2aGpuSurface s = surface(i);
    Nv2aGpuClear c;
    memset(&c, 0, sizeof c);
    c.flags = 0xF3;
    c.argb = argb;
    c.zstencil = 0x80000000u;           /* halfway */
    c.x1 = 640;
    c.y1 = 480;
    b->clear(&s, NULL, &c);
}

/* A rectangle from (100, 100) to (300, 300) at depth z, white, or with target
 * `from` as its texture, or with one from memory: -2, -3 and, with depth, -4. */
static void draw(uint32_t i, float z, int from)
{
    static const uint32_t idx[4] = { 0, 1, 2, 3 };
    static const float tc[8] = { 0, 0, 1, 0, 1, 1, 0, 1 };
    const float at[12] = { 100, 100, z, 300, 100, z, 300, 300, z, 100, 300, z };
    const Nv2aGpuSurface s = surface(i);
    Nv2aRenderState rs;
    Nv2aGpuDraw d;
    uint32_t k;
    memset(&rs, 0, sizeof rs);
    rs.depth_test_enable = rs.depth_write = 1;
    rs.depth_func = 0x203;              /* less or equal */
    rs.color_mask = 0x01010101u;
    memset(&d, 0, sizeof d);
    d.state = &rs;
    d.primitive = 8;
    d.indices = idx;
    d.index_count = d.vertex_count = 4;
    d.attr[0].type = d.attr[9].type = 2;
    d.attr[0].size = 3;
    d.attr[0].stride = 12;
    d.attr[0].data = (const uint8_t *)at;
    d.attr[0].span = sizeof at;
    d.attr[9].size = 2;
    d.attr[9].stride = 8;
    d.attr[9].data = (const uint8_t *)tc;
    d.attr[9].span = sizeof tc;
    for (k = 0; k < 4; k++)
        d.attr[3].current[k] = 1.0f;
    d.xf.mode = NV2A_GPU_XF_SCREEN;
    d.xf.color_attr = 3;
    d.xf.texcoord_attr = 9;
    if (from >= 0) {
        d.textured = 1;
        d.tex[0].valid = d.tex[0].enabled = d.tex[0].normalized = 1;
        d.tex[0].offset = VA((uint32_t)from);
        d.tex[0].width = 640;
        d.tex[0].height = 480;
        d.tex[0].depth = d.tex[0].levels = 1;
        d.tex[0].color = 0x06;
        d.tex[0].addr_u = d.tex[0].addr_v = d.tex[0].addr_p = 3;
        d.tex[0].filter = 0x02020000;
    }
    if (from < -1) {
        d.textured = 1;
        d.tex[0].valid = d.tex[0].enabled = d.tex[0].normalized = 1;
        d.tex[0].offset = TEXTURE((uint32_t)(-2 - from));
        d.tex[0].width = d.tex[0].height = 16;
        d.tex[0].depth = from == -4 ? 2 : 1;
        d.tex[0].bytes = 16 * 16 * 4 * d.tex[0].depth;
        d.tex[0].levels = 1;
        d.tex[0].color = 0x06;
        d.tex[0].addr_u = d.tex[0].addr_v = d.tex[0].addr_p = 3;
        d.tex[0].filter = 0x02020000;
    }
    b->draw(&s, &d);
}

/* The pixel at (x, y); 0: no such target. */
static uint32_t pixel(uint32_t i, uint32_t x, uint32_t y)
{
    uint32_t px = 0;
    return nv2a_d3d9_read_surface(VA(i), x, y, 1, 1, &px) ? 0 : px;
}

int main(void)
{
    const Nv2aGpuSurface front = surface(0);
    uint32_t i, frame, of[4], most = 0;

    _putenv("RECOMP_RESOLUTION=1280x1024");
    _putenv("RECOMP_WIDESCREEN=1");
    _putenv("RECOMP_NV2A_D3D9_BUDGET_MB=29");
    _putenv("RECOMP_NV2A_D3D9_POOL_MB=0");
    _putenv("RECOMP_NV2A_D3D9_TEXCACHE=static");        /* read once, unless it was given up */
    g_xbox_mem_offset = (ptrdiff_t)((uintptr_t)title_memory - TEXTURE(0));
    if (nv2a_d3d9_init(NULL) != 0) {
        printf("skip: no D3D9 device\n");
        return 77;
    }
    b = nv2a_d3d9_backend();

    /* Two fit whole. The third gets its colour but not its depth, and the
     * next no colour either: smaller, but drawn, each with a depth surface. */
    for (i = 0; i < 5; i++)
        clear(i, COLOUR(i));
    for (i = 0; i < 5; i++) {
        CHECK(pixel(i, 10, 10) == COLOUR(i));
        CHECK(pixel(i, 639, 479) == COLOUR(i));
        draw(i, 16777215.0f * 0.75f, -1);       /* behind what the clear left */
        CHECK(pixel(i, 200, 200) == COLOUR(i));
        draw(i, 16777215.0f * 0.25f, -1);
        CHECK(pixel(i, 200, 200) == 0xFFFFFFFFu);
        CHECK(pixel(i, 98, 200) == COLOUR(i) && pixel(i, 302, 200) == COLOUR(i));
    }
    /* Not even at its own size: a large one is made smaller for it, and all
     * keep what they hold. */
    clear(5, COLOUR(5));
    for (i = 0; i < 6; i++)
        CHECK(pixel(i, 10, 10) == COLOUR(i));

    /* Out of use after a while, targets go without waiting for a new one to
     * fail; not one that is still drawn (0) or that a draw still looks at (1). */
    for (frame = 0; frame < 200; frame++) {
        clear(0, COLOUR(0));
        draw(0, 0.0f, 1);
        b->flip(&front);
    }
    CHECK(pixel(0, 101, 101) == COLOUR(1));
    for (i = 2; i < 6; i++)
        CHECK(pixel(i, 10, 10) == 0);
    clear(6, COLOUR(6));
    CHECK(pixel(6, 10, 10) == COLOUR(6));
    CHECK(pixel(0, 10, 10) == COLOUR(0));
    CHECK(pixel(1, 10, 10) == COLOUR(1));
    for (i = 2; i < 6; i++)
        CHECK(pixel(i, 10, 10) == 0);
    clear(2, COLOUR(2));                        /* and it can come back */
    CHECK(pixel(2, 10, 10) == COLOUR(2));

    /* Surfaces with one depth buffer share what is in it, as in the console's
     * memory: what 8 drew in front hides a draw into 9. */
    _putenv("RECOMP_NV2A_D3D9_BUDGET_MB=0");
    one_depth = VA(20);
    clear(8, COLOUR(8));
    draw(8, 16777215.0f * 0.25f, -1);
    draw(9, 16777215.0f * 0.4f, -1);
    CHECK(pixel(9, 200, 200) != 0xFFFFFFFFu);
    draw(9, 16777215.0f * 0.1f, -1);
    CHECK(pixel(9, 200, 200) == 0xFFFFFFFFu);

    /* A texture no draw takes goes too, and is read again when one does. */
    _putenv("RECOMP_NV2A_D3D9_BUDGET_MB=29");
    for (i = 0; i < 2; i++) {                   /* twice: the 10 s line begins the most anew */
        draw(0, 0.0f, -4);
        draw(0, 0.0f, -2);
        draw(0, 0.0f, -2);
        CHECK(pixel(0, 200, 200) == 0xFF00FF00u);
        b->flip(&front);
        nv2a_d3d9_texture_memory(of);
        CHECK(of[0] == 3 * 1024 && of[1] == 3 * 1024 && of[3] == 0);
        most = of[2] > most ? of[2] : most;
    }
    CHECK(most == 3 * 1024);
    for (frame = 0; frame < 400; frame++) {
        clear(0, COLOUR(0));
        draw(0, 0.0f, -3);
        b->flip(&front);
    }
    CHECK(reads[0] == 1 && reads[1] == 1);
    nv2a_d3d9_texture_memory(of);               /* what went is out of the sum */
    CHECK(of[0] == 3 * 1024 && of[1] == 1024 && of[3] == 0);
    draw(0, 0.0f, -2);
    CHECK(pixel(0, 200, 200) == 0xFF00FF00u);
    nv2a_d3d9_texture_memory(of);
    CHECK(of[0] == 4 * 1024 && of[1] == 2 * 1024 && of[3] == 1);
    CHECK(reads[0] == 2 && reads[1] == 1);

    /* One with depth is dear to read: it stays for longer, not for good. */
    CHECK(reads[2] == 1);
    draw(0, 0.0f, -4);
    CHECK(reads[2] == 1);
    for (frame = 0; frame < 3100; frame++) {
        clear(0, COLOUR(0));
        draw(0, 0.0f, -2);
        b->flip(&front);
    }
    draw(0, 0.0f, -4);
    CHECK(reads[2] == 2);
    draw(0, 0.0f, -3);
    CHECK(reads[1] == 2);

    /* With room to spare a target and a texture out of use stay. */
    clear(8, COLOUR(8));
    _putenv("RECOMP_NV2A_D3D9_BUDGET_MB=512");
    for (frame = 0; frame < 400; frame++) {
        clear(0, COLOUR(0));
        b->flip(&front);
    }
    CHECK(pixel(8, 10, 10) == COLOUR(8));
    draw(0, 0.0f, -2);
    draw(0, 0.0f, -3);
    CHECK(reads[0] == 2 && reads[1] == 2);

    /* Until the title loads (a long frame): what the scene before left goes
     * then, with room to spare too; what was drawn a moment ago stays. */
    clear(9, COLOUR(9));
    b->flip(&front);
    CHECK(pixel(8, 10, 10) == COLOUR(8));
    Sleep(300);
    b->flip(&front);
    CHECK(pixel(8, 10, 10) == 0);
    CHECK(pixel(9, 10, 10) == COLOUR(9));
    CHECK(pixel(0, 10, 10) == COLOUR(0));

    nv2a_d3d9_shutdown();
    printf("%s\n", failures ? "FAIL" : "PASS: a full card loses no draw it could make smaller");
    return failures != 0;
}
