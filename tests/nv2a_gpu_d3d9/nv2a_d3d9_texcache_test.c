/* When the Direct3D 9 back end reads a texture from guest memory again, with
 * the runtime's own decoders and write tracking (guest_dirty.h): textures,
 * palettes, cube faces and slices left alone are read once, written ones are
 * read again; DXT sent as stored looks as it does decoded; and the other
 * modes of RECOMP_NV2A_D3D9_TEXCACHE. With the argument setup, what a draw
 * keeps of the one before it. With the argument no-volumes, a volume
 * on a device without them, in a process of its own: what it can break is the
 * heap. Synthetic data only. 77, skipped, without a Direct3D 9 device. */
#define COBJMACROS
#include "nv2a_gpu_scenes.h"
#include <d3d9.h>
#include "guest_dirty.h"
#include "nv2a_d3d9.h"

#define PAGE      0x1000u
#define TEX       0x40000u      /* tracked, each on pages of its own */
#define PALETTE   0x50000u
#define TARGET    0x10000u
#define UNTRACKED 0x80000u      /* guest_dirty is given the memory below */

static const Nv2aGpuBackend *b;
static uint32_t s_px[W * H];

/* What the device can do, asked here so that a back end that quietly does less
 * fails. The back end takes the reference device where no HAL one is made. */
static struct { int volumes, dxt[3]; } s_dev;
static void ask_device(void)
{
    static const D3DFORMAT format[3] = { D3DFMT_DXT1, D3DFMT_DXT3, D3DFMT_DXT5 };
    IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
    HWND w = CreateWindowExA(0, "STATIC", "", WS_POPUP, 0, 0, 64, 64, NULL, NULL, NULL, NULL);
    IDirect3DDevice9 *dev = NULL;
    D3DPRESENT_PARAMETERS pp;
    D3DDEVTYPE type = D3DDEVTYPE_HAL;
    D3DDISPLAYMODE mode;
    D3DCAPS9 caps;
    int i;

    memset(&pp, 0, sizeof pp);
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = w;
    if (d3d && SUCCEEDED(IDirect3D9_GetAdapterDisplayMode(d3d, D3DADAPTER_DEFAULT, &mode))) {
        if (FAILED(IDirect3D9_CreateDevice(d3d, D3DADAPTER_DEFAULT, type, w,
                                           D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev)))
            type = D3DDEVTYPE_REF;
        s_dev.volumes = SUCCEEDED(IDirect3D9_GetDeviceCaps(d3d, D3DADAPTER_DEFAULT, type, &caps))
                        && (caps.TextureCaps & D3DPTEXTURECAPS_VOLUMEMAP);
        for (i = 0; i < 3; i++)
            s_dev.dxt[i] = SUCCEEDED(IDirect3D9_CheckDeviceFormat(d3d, D3DADAPTER_DEFAULT, type, mode.Format,
                                                                  0, D3DRTYPE_TEXTURE, format[i]));
    }
    if (dev)
        IDirect3DDevice9_Release(dev);
    if (d3d)
        IDirect3D9_Release(d3d);
    DestroyWindow(w);
}

static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    s_fail |= !ok;
}

static void start(const char *mode, const char *dxt)
{
    static char env[2][64];
    static int started;
    nv2a_d3d9_shutdown();
    snprintf(env[0], sizeof env[0], "RECOMP_NV2A_D3D9_TEXCACHE=%s", mode);
    snprintf(env[1], sizeof env[1], "RECOMP_NV2A_D3D9_DXT=%s", dxt);
    _putenv(env[0]);
    _putenv(env[1]);
    if (nv2a_d3d9_init(NULL)) {
        printf(started ? "FAIL: no second D3D9 device\n" : "skip: no D3D9 device\n");
        exit(started ? 1 : 77);
    }
    started = 1;
}

static Nv2aGpuSurface surface(uint32_t va, uint32_t w, uint32_t h)
{
    Nv2aGpuSurface s;
    memset(&s, 0, sizeof s);
    s.color_va = va;
    s.width = w;
    s.height = h;
    s.bytes_per_pixel = 4;
    return s;
}

static void fill(uint32_t va, uint32_t w, uint32_t h, uint32_t argb)
{
    const Nv2aGpuSurface s = surface(va, w, h);
    Nv2aGpuClear c;
    memset(&c, 0, sizeof c);
    c.flags = 0xF0;
    c.argb = argb;
    c.x1 = w;
    c.y1 = h;
    b->clear(&s, NULL, &c);
}

static void next_frame(void)
{
    const Nv2aGpuSurface s = surface(TARGET, W, H);
    b->flip(&s);
}

/* A texture as the executor describes it: `bytes` from its own sizes. */
static Nv2aGpuTexture texture(uint32_t va, uint32_t color, uint32_t w, uint32_t h, uint32_t depth,
                              uint32_t cube)
{
    Nv2aGpuTexture t;
    memset(&t, 0, sizeof t);
    t.valid = t.enabled = t.normalized = 1;
    t.offset = va;
    t.width = w;
    t.height = h;
    t.color = color;
    t.levels = 1;
    t.depth = depth;
    t.cube = cube;
    t.addr_u = t.addr_v = t.addr_p = 3;
    t.format_raw = color << 8 | cube << 2 | depth << 28;
    t.bytes = nv2a_gpu_texture_level0_bytes(&t) * (cube ? 6 : 1);
    return t;
}

/* The target covered by `t`, texel for pixel at 64x64; `at` != NULL: all of it
 * looks up that one coordinate. Returns the pixel in the middle. */
static uint32_t show(const Nv2aGpuTexture *t, const float *at)
{
    static const uint32_t idx[4] = { 0, 1, 2, 3 };
    static const float pos[12] = { 0,0,0, W,0,0, W,H,0, 0,H,0 };
    const float u = t->normalized ? 1.0f : (float)t->width, v = t->normalized ? 1.0f : (float)t->height;
    float tc[4][2] = { { 0, 0 }, { u, 0 }, { u, v }, { 0, v } };
    const Nv2aGpuSurface s = surface(TARGET, W, H);
    Nv2aGpuDraw d;
    int i;

    for (i = 0; i < 4 && at; i++)
        memcpy(tc[i], at, sizeof tc[i]);
    fill(TARGET, W, H, 0x12345678u);
    memset(&d, 0, sizeof d);
    d.primitive = 8;
    d.indices = idx;
    d.index_count = d.vertex_count = 4;
    d.attr[0].type = 2; d.attr[0].size = 3; d.attr[0].stride = 12;
    d.attr[0].data = (const uint8_t *)pos; d.attr[0].span = sizeof pos;
    for (i = 0; i < 4; i++)
        d.attr[3].current[i] = 1.0f;
    d.attr[9].type = 2; d.attr[9].size = 2; d.attr[9].stride = 8;
    d.attr[9].data = (const uint8_t *)tc; d.attr[9].span = sizeof tc;
    d.attr[9].current[3] = 1.0f;
    d.xf.mode = NV2A_GPU_XF_SCREEN;
    d.xf.color_attr = 3;
    d.xf.texcoord_attr = 9;
    d.textured = 1;
    d.tex[0] = *t;
    b->draw(&s, &d);
    memset(s_px, 0, sizeof s_px);
    CHECK(!nv2a_d3d9_read_surface(TARGET, 0, 0, W, H, s_px));
    return s_px[H / 2 * W + W / 2];
}

/* Texture reads since the last call: decoded, DXT as stored, and of both those
 * within a frame of another. Returns the first two together. */
static uint32_t s_reads[3];
static uint32_t reads(void)
{
    static uint32_t before[3];
    uint32_t now[3];
    int i;
    nv2a_d3d9_texture_reads(now);
    for (i = 0; i < 3; i++)
        s_reads[i] = now[i] - before[i];
    memcpy(before, now, sizeof before);
    return s_reads[0] + s_reads[1];
}

static void words(uint32_t va, uint32_t bytes, uint32_t v)
{
    uint32_t i;
    for (i = 0; i < bytes; i += 4)
        put32(va + i, v);
}

static void when_written(void)
{
    const float mid[2] = { 0.5f, 0.5f };
    Nv2aGpuTexture t = texture(TEX, 0x06, 64, 64, 1, 0);
    uint32_t c0, c1, c2, n0, n1, n2, i;

    words(TEX, t.bytes, 0xFF102030u);
    reads();
    c0 = show(&t, mid); n0 = reads();
    next_frame();
    c1 = show(&t, mid); n1 = reads();
    check(c0 == 0xFF102030u && c1 == c0 && n0 == 1 && n1 == 0,
          "a texture nobody wrote is not read again in the next frame");
    words(TEX + 3 * PAGE, PAGE, 0xFF405060u);           /* its last page alone */
    show(&t, NULL); n1 = reads();
    c1 = s_px[0]; c2 = s_px[W * H - 1];
    show(&t, NULL); n2 = reads();
    check(c1 == 0xFF102030u && c2 == 0xFF405060u && n1 == 1 && n2 == 0,
          "a write to its bytes is read once, in the frame of the write");
    words(TEX, 4, 0xFF102030u);
    next_frame();
    show(&t, NULL); reads(); n0 = s_reads[2];
    words(TEX, 4, 0xFF102030u);
    show(&t, NULL); reads();
    check(n0 == 0 && s_reads[2] == 1, "a second read within a frame is counted");
    words(TEX + 4 * PAGE, PAGE, 0);
    next_frame();
    show(&t, mid);
    check(reads() == 0, "a write to the page behind it is none of its business");

    /* 8-bit indices: the palette is written, the indices are not. */
    t = texture(TEX + 0x8000, 0x0B, 64, 64, 1, 0);
    t.palette = PALETTE;
    memset(s_mem + t.offset, 200, t.bytes);
    words(PALETTE, 1024, 0xFF111111u);
    c0 = show(&t, mid); n0 = reads();
    next_frame();
    show(&t, mid); n1 = reads();
    put32(PALETTE + 200 * 4, 0xFF2288CCu);
    c1 = show(&t, mid); n2 = reads();
    check(c0 == 0xFF111111u && c1 == 0xFF2288CCu && n0 == 1 && n1 == 0 && n2 == 1,
          "a write to its palette is read");

    /* Another format's palette register is a leftover of an earlier texture. */
    t = texture(TEX, 0x06, 64, 64, 1, 0);
    t.palette = PALETTE;
    show(&t, mid);
    n0 = reads();
    put32(PALETTE, 0);
    show(&t, mid);
    check(n0 == 0 && reads() == 0, "a palette the format does not use changes nothing");

    /* Faces a page each. The fifth and sixth are not in view (pre-transformed
     * vertices carry two coordinates): their reads are counted. */
    t = texture(TEX + 0x10000 - 0x6000, 0x06, 32, 32, 1, 1);
    for (i = 0; i < 6; i++)
        words(t.offset + i * PAGE, PAGE, 0xFF000000u | (i + 1) * 0x101010u);
    {
        static const float dir[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
        int ok = 1;
        for (i = 0; i < 4; i++)
            ok &= show(&t, dir[i]) == (0xFF000000u | (i + 1) * 0x101010u);
        n0 = reads();
        next_frame();
        show(&t, dir[3]); n1 = reads();
        words(t.offset + 3 * PAGE, PAGE, 0xFFABCDEFu);
        ok &= show(&t, dir[3]) == 0xFFABCDEFu && show(&t, dir[2]) == 0xFF303030u;
        n2 = reads();
        words(t.offset + 5 * PAGE, 4, 0);
        show(&t, dir[0]);
        check(ok && n0 == 1 && n1 == 0 && n2 == 1 && reads() == 1, "a written cube face is read, the last one too");
    }

    /* Eight slices: clamped at r = 0 the first is seen, wrapped half the last;
     * without volume textures the first whatever is written. */
    t = texture(TEX, 0x0C, 64, 64, 8, 0);
    t.filter = 0x02020000;
    t.addr_p = 1;
    words(TEX, t.bytes, 0);                             /* DXT1: black */
    c0 = show(&t, mid); n0 = reads();
    next_frame();
    show(&t, mid); n1 = reads();
    for (i = 0; i < 64 * 64 / 16; i++)                  /* the last slice: white */
        put32(TEX + 64 * 64 / 2 * 4 + (i * 4 + 3) * 8, 0xFFFFFFFFu);
    c1 = show(&t, mid); n2 = reads();
    check(c0 == 0xFF000000u && (s_dev.volumes ? (c1 & 0xFF) > 0x70 && (c1 & 0xFF) < 0x90 : c1 == c0)
          && n0 == 1 && n1 == 0 && n2 == 1, "a written volume slice is read");

    /* Memory guest_dirty does not cover. */
    t = texture(UNTRACKED, 0x06, 32, 32, 1, 0);
    words(UNTRACKED, t.bytes, 0xFF010203u);
    show(&t, mid); show(&t, mid); n0 = reads();
    words(UNTRACKED, t.bytes, 0xFF040506u);
    next_frame();
    c1 = show(&t, mid); n1 = reads();
    check(n0 == 1 && n1 == 1 && c1 == 0xFF040506u, "untracked memory is read once a frame");
}

/* Two textures over the same bytes must not share an entry: nothing would
 * bring the first one's picture back. */
static void keys(void)
{
    const float left[2] = { 0.5f, 1.5f };
    Nv2aGpuTexture t = texture(TEX, 0x12, 16, 16, 1, 0), p;
    uint32_t c0, c1, i;

    for (i = 0; i < 0x2000; i += 64)                    /* 64-byte rows, row i of colour i */
        words(TEX + i, 64, 0xFF000000u | i / 64);
    t.normalized = 0;
    t.pitch = 64;
    t.bytes = 16 * 64;
    p = t;
    p.pitch = 256;
    p.bytes = 16 * 256;
    c0 = show(&t, left);
    c1 = show(&p, left);
    check(c0 == 0xFF000001u && c1 == 0xFF000004u && show(&t, left) == c0,
          "the same image at two pitches is two textures");

    /* Two entries over the same bytes: the one read first after a write must
     * not take the news of it from the other. */
    t = texture(TEX, 0x06, 32, 32, 1, 0);
    p = texture(TEX, 0x07, 32, 32, 1, 0);
    words(TEX, t.bytes, 0x40112233u);
    c0 = show(&t, NULL);
    c1 = show(&p, NULL);
    i = c0 == 0x40112233u && c1 == 0xFF112233u;
    words(TEX, t.bytes, 0x40445566u);
    reads();
    c0 = show(&t, NULL);
    c1 = show(&p, NULL);
    check(i && c0 == 0x40445566u && c1 == 0xFF445566u && reads() == 2,
          "a write to bytes two textures share is read by both");
}

/* Cube faces the title draws, the rest from memory. */
static void cube_from_targets(void)
{
    static const float dir[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
    Nv2aGpuTexture t = texture(TEX + 0x20000, 0x06, 32, 32, 1, 1), x;
    uint32_t c[4], n0, n1, n2, i;

    x = texture(t.offset, 0x07, 32, 32, 1, 1);
    for (i = 0; i < 6; i++)
        words(t.offset + i * PAGE, PAGE, 0x40000000u | (i + 1) * 0x101010u);
    reads();
    fill(t.offset, 32, 32, 0xFF00FF00u);
    c[0] = show(&t, dir[0]);
    c[1] = show(&t, dir[1]); n0 = reads();
    next_frame();
    fill(t.offset, 32, 32, 0xFF0000FFu);
    c[2] = show(&t, dir[0]); n1 = reads();
    words(t.offset + 1 * PAGE, PAGE, 0x40ABCDEFu);
    c[3] = show(&t, dir[1]); n2 = reads();
    check(c[0] == 0xFF00FF00u && c[1] == 0x40202020u && c[2] == 0xFF0000FFu && c[3] == 0x40ABCDEFu,
          "a cube with a drawn face shows the drawing, and what was written to the others");
    check(n0 == 5 && n1 == 0 && n2 == 1, "its faces from memory are read when written");
    check(show(&x, dir[1]) == 0xFFABCDEFu && show(&t, dir[1]) == 0x40ABCDEFu,
          "and once for each format they are read as");

    /* A face that was memory, is drawn, and is not drawn any more: 120 frames
     * later (CUBE_FACE_FRAMES) it is memory again, which nobody wrote. */
    fill(t.offset + 1 * PAGE, 32, 32, 0xFFFFFF00u);
    c[0] = show(&t, dir[1]);
    for (i = 0; i < 121; i++)
        next_frame();
    fill(t.offset, 32, 32, 0xFF00FF00u);
    reads();
    c[1] = show(&t, dir[1]); n0 = reads();
    check(c[0] == 0xFFFFFF00u && c[1] == 0x40ABCDEFu && n0 == 1,
          "a face from memory, drawn, then from memory again");
}

static int s_refuse, s_race, s_paint;
static int hook(const Nv2aGpuTexture *t, uint32_t *out)
{
    uint32_t i;
    if (s_refuse)
        return 0;
    for (i = 0; i < t->width * t->height && s_paint; i++)
        out[i] = 0xFF00FFFFu;
    if (s_paint)
        return 1;
    if (!nv2a_gpu_decode_texture(t, out))
        return 0;
    if (s_race)                         /* the title writes while its texture is read */
        words(t->offset, t->bytes, 0xFF777777u);
    s_race = 0;
    return 1;
}

/* A texture, or a cube with one face drawn, whose first read fails. */
static void failures(const char *mode)
{
    static const float left[2] = { -1, 0 }, right[2] = { 1, 0 };
    const float mid[2] = { 0.5f, 0.5f };
    Nv2aGpuTexture c = texture(TEX + 0x28000, 0x06, 32, 32, 1, 1);
    Nv2aGpuTexture t = texture(TEX + 0x18000, 0x06, 16, 16, 1, 0);
    uint32_t c0, c1, n0, n1;
    char what[128];

    start(mode, "");
    words(t.offset, t.bytes, 0xFF336699u);
    words(c.offset, c.bytes, 0xFF224466u);
    nv2a_d3d9_set_texture_decoder(hook);
    reads();
    s_refuse = 1;
    show(&t, mid); show(&t, mid); n0 = reads();
    s_refuse = 0;
    next_frame();
    c0 = show(&t, mid); n1 = reads();
    snprintf(what, sizeof what, "%s: a read that failed is tried again in the next frame", mode);
    check(n0 == 1 && n1 == 1 && c0 == 0xFF336699u, what);
    s_refuse = 1;
    fill(c.offset, 32, 32, 0xFF00FF00u);
    c0 = show(&c, right);
    c1 = show(&c, left);
    s_refuse = 0;
    snprintf(what, sizeof what, "%s: a cube is not drawn while a face of it cannot be read", mode);
    check(c0 == 0xFFFFFFFFu && c1 == c0, what);
    next_frame();
    fill(c.offset, 32, 32, 0xFF00FF00u);
    snprintf(what, sizeof what, "%s: so is one of a cube face", mode);
    check(show(&c, left) == 0xFF224466u && show(&c, right) == 0xFF00FF00u, what);
    if (*mode != 'd') {
        nv2a_d3d9_set_texture_decoder(NULL);
        return;
    }
    reads();
    put32(t.offset, 0xFF336699u);
    s_race = 1;
    c0 = show(&t, mid);
    c1 = show(&t, mid);
    check(c0 == 0xFF336699u && c1 == 0xFF777777u && reads() == 2, "a write during the read is not lost");
    next_frame();
    words(t.offset, t.bytes, 0xFF558844u);
    s_refuse = 1;
    show(&t, mid); n0 = reads();
    s_refuse = 0;
    next_frame();
    c0 = show(&t, mid);
    check(n0 == 1 && c0 == 0xFF558844u && reads() == 1,
          "a written texture whose read failed is tried again, nothing written since");
    words(t.offset, t.bytes, 0xFF777777u);
    nv2a_d3d9_set_texture_decoder(NULL);
    s_paint = 1;
    nv2a_d3d9_set_texture_decoder(hook);
    fill(c.offset, 32, 32, 0xFF00FF00u);
    c0 = show(&t, mid);
    c1 = show(&c, left);
    nv2a_d3d9_set_texture_decoder(NULL);
    s_paint = 0;
    check(c0 == 0xFF00FFFFu && c1 == c0 && show(&t, mid) == 0xFF777777u && show(&c, left) == 0xFF224466u,
          "another decoder reads every texture again, cube faces too");
}

/* A window of another size resets the device: managed textures stay, the cubes
 * with drawn faces go. */
static void reset(void)
{
    static const float left[2] = { -1, 0 };
    Nv2aGpuTexture t = texture(TEX, 0x0C, 64, 64, 1, 0);
    Nv2aGpuTexture c = texture(TEX + 0x20000, 0x06, 32, 32, 1, 1);
    HWND w = CreateWindowExA(0, "STATIC", "", WS_POPUP, 0, 0, 200, 100, NULL, NULL, NULL, NULL);
    uint32_t c0, n;

    for (n = 0; n < t.bytes; n += 8) {                  /* DXT1: red */
        put32(TEX + n, 0xF800F800u);
        put32(TEX + n + 4, 0);
    }
    words(c.offset, c.bytes, 0xFF224466u);
    fill(c.offset, 32, 32, 0xFF00FF00u);
    reads();
    c0 = show(&t, NULL);
    check(c0 == 0xFFFF0000u && reads() == 1, "a texture before a device reset");
    show(&c, left);
    nv2a_d3d9_set_window(w);
    next_frame();
    reads();
    check(nv2a_d3d9_read_surface(TARGET, 0, 0, W, H, s_px) != 0, "the device was reset");
    n = show(&t, NULL) == c0;
    check(n && reads() == 0, "a texture survives a device reset without another read");
    words(TEX, t.bytes, 0);
    check(show(&t, NULL) == 0xFF000000u && reads() == 1, "a write after the reset is read");
    fill(c.offset, 32, 32, 0xFF00FF00u);
    n = show(&c, left) == 0xFF224466u;
    check(n && reads() == 5, "a cube with a drawn face is made again after one");
    nv2a_d3d9_shutdown();
    DestroyWindow(w);
}

static uint32_t diff(uint32_t p, uint32_t q, int shift)
{
    const int d = (int)(p >> shift & 0xFF) - (int)(q >> shift & 0xFF);
    return (uint32_t)(d < 0 ? -d : d);
}

/* The three DXT formats, blocks of random bits, as stored against decoded. */
static void dxt(void)
{
    static const uint32_t color[3] = { 0x0C, 0x0E, 0x0F };
    static uint32_t want[3][W * H];
    uint32_t seed = 12345, i, k;

    for (i = 0; i < 0x3000; i += 4) {
        seed = seed * 1664525u + 1013904223u;
        put32(TEX + i, seed ^ seed >> 13);
    }
    start("", "0");
    reads();
    for (k = 0; k < 3; k++) {
        const Nv2aGpuTexture t = texture(TEX + k * PAGE, color[k], 64, 64, 1, 0);
        static uint32_t texel[W * H];
        show(&t, NULL);
        memcpy(want[k], s_px, sizeof s_px);
        CHECK(nv2a_gpu_decode_texture(&t, texel) && !memcmp(texel, s_px, sizeof s_px));
    }
    check(reads() == 3 && s_reads[1] == 0, "RECOMP_NV2A_D3D9_DXT=0 decodes them");
    start("", "");
    for (k = 0; k < 3; k++) {
        const Nv2aGpuTexture t = texture(TEX + k * PAGE, color[k], 64, 64, 1, 0);
        const uint32_t has = (uint32_t)s_dev.dxt[k];
        uint32_t rgb = 0, alpha = 0, clear = 0, n;
        show(&t, NULL);
        for (i = 0; i < W * H; i++) {
            const uint32_t p = s_px[i], q = want[k][i];
            for (n = 0; n < 24; n += 8)
                if (diff(p, q, (int)n) > rgb)
                    rgb = diff(p, q, (int)n);
            if (diff(p, q, 24) > alpha)
                alpha = diff(p, q, 24);
            clear += q == 0;
        }
        reads();
        printf("  DXT%u: %s, colours differ by up to %u, alpha by %u; %u texels transparent black\n",
               k * 2 + 1, s_reads[1] ? "as stored" : "decoded", rgb, alpha, clear);
        check(s_reads[1] == has && s_reads[0] == !has, "a DXT texture the device takes is sent as stored");
        /* The card rounds the colours between two end points its own way. */
        check(rgb <= 8 && alpha <= (k == 2 ? 2u : 0u) && (k || clear > 100),
              "a DXT texture as stored looks as it does decoded");
    }
    {
        uint32_t of[4], bytes = 0;
        for (k = 0; k < 3; k++)
            bytes += s_dev.dxt[k] ? 64 * 64 >> !k : 64 * 64 * 4;
        nv2a_d3d9_texture_memory(of);
        check(of[0] == bytes && of[1] == bytes, "the textures' memory is counted as the card holds them");
    }
    {
        const Nv2aGpuTexture t = texture(TEX + 0x20000, 0x0C, 64, 64, 1, 0);
        const Nv2aGpuTexture s = texture(TEX + 0x20000, 0x0C, 2, 2, 1, 0);
        words(t.offset, t.bytes, 0);
        show(&t, NULL);
        reads();
        next_frame();
        i = show(&t, NULL);
        CHECK(i == 0xFF000000u && reads() == 0);
        words(t.offset, t.bytes, 0xFFFFFFFFu);          /* c0 == c1: index 3 is clear */
        i = show(&t, NULL);
        reads();
        check(i == 0 && s_reads[1] == (uint32_t)s_dev.dxt[0] && s_reads[0] == !s_dev.dxt[0],
              "a write to a DXT texture sent as stored is read, as stored again");
        put32(t.offset + 4, 0);
        i = show(&s, NULL);
        check(i == 0xFFFFFFFFu && reads() == 1 && s_reads[0] == 1, "one smaller than a block is decoded");
    }
}

static void modes(void)
{
    const float mid[2] = { 0.5f, 0.5f };
    const Nv2aGpuTexture t = texture(TEX, 0x06, 64, 64, 1, 0);
    uint32_t c, n0, n1;

    start("frame", "");
    words(TEX, t.bytes, 0xFF102030u);
    reads();
    show(&t, mid); show(&t, mid); n0 = reads();
    next_frame();
    show(&t, mid); n1 = reads();
    words(TEX, t.bytes, 0xFF405060u);
    next_frame();
    c = show(&t, mid);
    check(n0 == 1 && n1 == 1 && c == 0xFF405060u && reads() == 1, "frame: read once in every frame");

    start("static", "");
    reads();
    show(&t, mid); n0 = reads();
    words(TEX, t.bytes, 0xFF708090u);
    next_frame();
    c = show(&t, mid);
    check(n0 == 1 && c == 0xFF405060u && reads() == 0, "static: read once for good");
}

/* On a device without volume textures the first slice stands for the volume;
 * the decoder gives all of them, 2 MB here, whatever is used. */
static void no_volumes(void)
{
    Nv2aGpuTexture t = texture(TEX, 0x0C, 256, 256, 8, 0);
    uint32_t i, c;

    /* the first slice (of the four stored together) green, the others red; a
     * volume texture would mix them at r = 0 */
    t.filter = 0x02020000;
    t.addr_p = 1;
    for (i = 0; i < t.bytes; i += 8) {
        put32(TEX + i, i < t.bytes / 2 && (i / 8 & 3) == 0 ? 0x07E007E0u : 0xF800F800u);
        put32(TEX + i + 4, 0);
    }
    start("", "");
    nv2a_d3d9_set_volumes_enabled(0);                   /* first: the other way makes the decoder's room */
    check(show(&t, NULL) == 0xFF00FF00u, "a volume without volume textures shows its first slice");
    nv2a_d3d9_set_volumes_enabled(1);
    c = show(&t, NULL);
    check(s_dev.volumes ? (c & 0xFF00FFu) > 0x700000u && (c & 0xFF00u) < 0x9000u : c == 0xFF00FF00u,
          "with them, wrapped at r = 0, its last slice is mixed in");
}

/* ---- draws that build on the one before (RECOMP_NV2A_D3D9_REUSE) ---------
 * regs_gen stays the same from draw to draw while something else changes in
 * between, by hand: the executor would renumber some of these cases itself. */
static uint32_t s_prog[2][NV2A_GPU_PROGRAM_SLOTS][4], s_kelvin[0x2000 / 4];
static float s_consts[NV2A_GPU_CONSTANTS][4];
static Nv2aCombiner s_rc;
static Nv2aRenderState s_rs;
static Nv2aGpuDraw s_d;

/* mov <output>, <input or constant>; xyzw */
static void mov(uint32_t *w, uint32_t cidx, uint32_t vidx, uint32_t mux, uint32_t oaddr, uint32_t final)
{
    w[0] = 0;
    w[1] = 1u << 21 | cidx << 13 | vidx << 9 | 0x1B;
    w[2] = mux << 26 | 0x1Bu << 17 | 0x1Bu << 2;
    w[3] = 0xFu << 12 | 1u << 11 | oaddr << 3 | final;
}

/* The left or right half of the target, c[0] (or c[1]: program 1) times the
 * texture. New vertices in every call, as a title's next mesh. */
static void half(const Nv2aGpuSurface *s, int right)
{
    static const uint32_t idx[4] = { 0, 1, 2, 3 };
    static const float tc[8] = { 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f };
    static float pos[8][12];
    static int at;
    const float x0 = right ? W / 2 : 0, x1 = right ? W : W / 2;
    const float p[12] = { x0,0,0, x1,0,0, x1,H,0, x0,H,0 };
    at = (at + 1) & 7;
    memcpy(pos[at], p, sizeof p);
    s_d.indices = idx;
    s_d.attr[0].data = (const uint8_t *)pos[at];
    s_d.attr[9].data = (const uint8_t *)tc;
    b->draw(s, &s_d);
}

static void colour(uint32_t i, float r, float g, float bl)
{
    s_consts[i][0] = r; s_consts[i][1] = g; s_consts[i][2] = bl; s_consts[i][3] = 1.0f;
    s_d.xf.constants_gen++;
}

/* The two halves of a target, and how much was kept since the last call. */
static uint32_t s_got[2], s_more[4];
static int halves(uint32_t va, uint32_t left, uint32_t right)
{
    static uint32_t before[4];
    uint32_t now[4];
    int i;
    nv2a_d3d9_kept(now);
    for (i = 0; i < 4; i++)
        s_more[i] = now[i] - before[i];
    memcpy(before, now, sizeof before);
    memset(s_px, 0, sizeof s_px);
    CHECK(!nv2a_d3d9_read_surface(va, 0, 0, W, H, s_px));
    s_got[0] = s_px[H / 2 * W + W / 4];
    s_got[1] = s_px[H / 2 * W + 3 * W / 4];
    printf("  %08X %08X (to be %08X %08X), kept %u %u %u %u\n", s_got[0], s_got[1], left, right,
           s_more[0], s_more[1], s_more[2], s_more[3]);
    return s_got[0] == left && s_got[1] == right;
}

static void setup_kept(int on)
{
    const uint32_t other = TARGET + 0x10000, black = 0xFF000000u, red = 0xFFFF0000u, green = 0xFF00FF00u,
                   blue = 0xFF0000FFu, white = 0xFFFFFFFFu;
    const Nv2aGpuSurface s = surface(TARGET, W, H), o = surface(other, W, H);
    const uint32_t k = on ? 1 : 0;
    int i, ok;

    for (i = 0; i < 2; i++) {
        mov(s_prog[i][0], 0, 0, 2, 0, 0);           /* oPos = v0, in pixels */
        mov(s_prog[i][1], (uint32_t)i, 0, 3, 3, 0); /* oD0 = c[i] */
        mov(s_prog[i][2], 0, 9, 2, 9, 1);           /* oT0 = v9 */
    }
    s_rc.control = 1;                               /* r0 = diffuse * texture 0 */
    s_rc.stage_program = 1;
    s_rc.color_icw[0] = 0x04080000u;
    s_rc.alpha_icw[0] = 0x14180000u;
    s_rc.color_ocw[0] = s_rc.alpha_ocw[0] = 0xC00;
    s_rc.final0 = 0xC;
    s_rc.final1 = 0x1C80;
    s_rs.color_mask = 0x01010101u;
    words(TEX, 0x4000, white);
    s_d.primitive = 8;
    s_d.index_count = s_d.vertex_count = 4;
    s_d.attr[0].type = 2; s_d.attr[0].size = 3; s_d.attr[0].stride = 12; s_d.attr[0].span = 48;
    s_d.attr[9].type = 2; s_d.attr[9].size = 2; s_d.attr[9].stride = 8; s_d.attr[9].span = 32;
    s_d.attr[0].current[3] = s_d.attr[9].current[3] = 1.0f;
    s_d.xf.mode = NV2A_GPU_XF_PROGRAM;
    s_d.xf.program = (const uint32_t (*)[4])s_prog[0];
    s_d.xf.program_gen = 1;
    s_d.xf.constants = (const float (*)[4])s_consts;
    s_d.xf.constants_gen_ok = 1;
    s_d.textured = 1;
    s_d.tex[0] = texture(TEX, 0x06, 64, 64, 1, 0);
    s_d.combiner = &s_rc;
    s_d.combiner_active = 1;
    s_d.state = &s_rs;
    s_d.regs = s_kelvin;
    s_d.regs_gen = 7;

    fill(TARGET, W, H, black);
    colour(0, 1, 0, 0); colour(1, 0, 0, 1);
    half(&s, 0);
    half(&s, 1);
    ok = halves(TARGET, red, red);
    check(ok && s_more[0] == k && s_more[1] == k, "a second mesh keeps setup and constants");

    fill(TARGET, W, H, black);
    half(&s, 0);
    colour(0, 0, 1, 0);
    half(&s, 1);
    ok = halves(TARGET, red, green);
    check(ok && s_more[0] == k && s_more[1] == 0, "new constants reach a kept setup");

    fill(TARGET, W, H, black);
    half(&s, 0);
    s_d.xf.program = (const uint32_t (*)[4])s_prog[1];
    s_d.xf.program_gen = 2;
    half(&s, 1);
    ok = halves(TARGET, green, blue);
    check(ok && s_more[0] == k && s_more[1] == 0, "so does another program with the same constants");
    s_d.xf.program = (const uint32_t (*)[4])s_prog[0];
    s_d.xf.program_gen = 1;
    colour(0, 1, 1, 1);

    fill(TARGET, W, H, black);
    half(&s, 0);
    words(TEX, 0x4000, red);
    half(&s, 1);
    ok = halves(TARGET, white, red);
    check(ok && s_more[0] == 0, "a texture written between two draws is read");

    fill(TARGET, W, H, black);
    half(&s, 0);
    fill(other, W, H, blue);
    half(&s, 1);
    ok = halves(TARGET, red, red) & halves(other, blue, blue);
    check(ok, "a clear of another target between them does not take the second");

    fill(TARGET, W, H, black);
    half(&s, 0);
    half(&o, 1);
    ok = halves(TARGET, red, black) & halves(other, blue, red);
    check(ok, "a draw to another target goes there");

    fill(TARGET, W, H, black);
    half(&s, 0);
    halves(TARGET, red, black);
    s_rs.color_mask = 0x00010000u;                  /* new registers, the same texture */
    s_d.regs_gen = 8;
    half(&s, 0);
    s_rs.color_mask = 0x01010101u;
    s_d.regs_gen = 9;
    half(&s, 1);
    s_d.regs_gen = 10;
    half(&s, 1);
    ok = halves(TARGET, red, red);
    check(ok && s_more[0] == 0 && s_more[2] == k, "new registers: the state is kept only where it is equal");
    check(s_more[3] == 3 * k, "and the texture while nothing is written");

    half(&s, 0);
    halves(TARGET, red, red);
    next_frame();
    fill(TARGET, W, H, black);
    half(&s, 1);
    ok = halves(TARGET, black, red);
    check(ok && s_more[0] == 0, "the first draw of a frame sets up everything");
}

int main(int argc, char **argv)
{
    g_xbox_mem_offset = xbox_GetMemoryOffset();
    b = nv2a_d3d9_backend();
    ask_device();
    if (!guest_dirty_init(s_mem, UNTRACKED, NULL, 0)) {
        printf("FAIL: no write tracking\n");
        return 1;
    }
    if (argc > 1 && !strcmp(argv[1], "no-volumes")) {
        no_volumes();
        return s_fail;
    }
    if (argc > 1 && !strcmp(argv[1], "setup")) {
        const char *e = getenv("RECOMP_NV2A_D3D9_REUSE");
        start("", "");
        setup_kept(!(e && *e == '0'));
        return s_fail;
    }
    start("", "");
    when_written();
    keys();
    cube_from_targets();
    failures("dirty");
    failures("frame");
    failures("static");
    dxt();
    modes();
    start("dirty", "");
    reset();
    if (!s_fail)
        printf("PASS: all checks passed\n");
    return s_fail;
}
