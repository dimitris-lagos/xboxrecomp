/* The D3D11 back end against the CPU executor, image for image.
 *
 * Each scene is a short run of pushbuffer methods, as a title would send
 * them. It is executed twice: once by the CPU path (no back end; the pixels
 * land in guest memory) and once with the D3D11 back end registered (WARP,
 * so no GPU is needed; the pixels are read back from its target). The two
 * images must agree to within a few levels per channel, except for a small
 * share of pixels on triangle edges, where the two rasterisers' fill rules
 * may differ:
 *
 *   - a clear, whole and through a narrowed clip;
 *   - a colour-interpolated triangle through a vertex program;
 *   - a fixed-function transformed triangle, unlit and lit;
 *   - a quad textured from a swizzled texture, modulated by the diffuse;
 *   - coordinates the hardware makes (texgen) and texture matrices, on a mesh
 *     without coordinates, in every stage;
 *   - a surface and a cube map's faces drawn, then read with and without alpha;
 *   - a cube map read by the combiners in stage 0;
 *   - depth ordering (the nearer triangle drawn first must stay in front);
 *   - alpha blending over the clear colour;
 *   - draws that sample the surface they draw into, each what the last one left;
 *   - a view cleared and drawn inside a finished one (window clip, clear rect).
 *
 * It also checks that the GPU path leaves guest memory alone and that the
 * flip hands the window the frame it rendered, and on the GPU alone which mip
 * level is read: with RECOMP_NV2A_D3D11_TITLE_LOD=1 the title's, which has a
 * run of its own, as has the combiners' interpreter. A texture pack has one too
 * ("pack"): the title's texture is drawn until its image has been loaded. So
 * have index lists and 16-bit indices ("lists"), and the settings that change
 * while a title runs ("live"): what was drawn before stays, what is drawn after
 * is right, and the settings menu lies over the picture the window gets.
 *
 * Guest memory is a buffer addressed by the offsets the title would use (the
 * executor treats a DMA offset below the image as a plain address when the
 * image bounds are 0). Synthetic data only. */
#include "nv2a_gpu_scenes.h"
#include "nv2a_d3d11.h"
#include <process.h>
#include "tex_pack.h"
#include "test_menu.h"
#include "../platform/recomp_settings.h"

static void run(const char *name, void (*scene)(void), int tol, double edge_share)
{
    uint32_t i, untouched = 1;

    nv2a_gpu_backend_register(NULL);
    fill_guest(0xFF00FF00u);
    scene();
    read_guest(s_cpu);

    nv2a_gpu_backend_register(nv2a_d3d11_backend());
    fill_guest(0xFFFF00FFu);
    scene();
    if (!nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, s_gpu)) {
        printf("FAIL %s: no D3D11 target for the surface\n", name);
        s_fail = 1;
    }
    /* The GPU path renders into its own target and leaves guest memory
     * alone (writing the frame back is phase C). */
    for (i = 0; i < W * H; i++) {
        uint32_t v;
        memcpy(&v, s_mem + SURF_VA + 4 * i, 4);
        if (v != 0xFFFF00FFu) untouched = 0;
    }
    CHECK(untouched);
    compare(name, tol, edge_share);
    nv2a_gpu_backend_register(NULL);
}

/* Draws `scene` on the GPU until its combiner program is compiled: the back end
 * leaves its draws out while a worker compiles it, so the frame's corner keeps
 * the clear colour. drawn 0: any colour but the corner's. */
static void combiner_program_wait(void (*scene)(void), uint32_t pixel, uint32_t drawn)
{
    int k;

    nv2a_gpu_backend_register(nv2a_d3d11_backend());
    for (k = 0; k < 1000; k++) {
        scene();
        if (nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, s_gpu)
            && (drawn ? s_gpu[pixel] == drawn : s_gpu[pixel] != s_gpu[0]))
            return;
        Sleep(10);
    }
    printf("FAIL: the combiner program never drew\n");
    s_fail = 1;
}

/* A row of texgen scenes, and that the mesh has its texture on both paths. */
static void run_texgen(const TexgenScene *t, int n, int combiners)
{
    int i;

    for (i = 0; i < n; i++) {
        if (combiners)
            combiner_program_wait(t[i].scene, TEXGEN_AT, 0);
        run(t[i].name, t[i].scene, 4, t[i].edge);
        CHECK(texgen_untextured(s_cpu) == 0);
        CHECK(texgen_untextured(s_gpu) == 0);
    }
}

/* The cube whose drawn faces have alpha 0, read with it: nothing is drawn. Its
 * program is the one cube-stage0 waited for. */
static void cube_left_out(void)
{
    nv2a_gpu_backend_register(NULL);
    scene_cube_target_a8();
    read_guest(s_cpu);
    nv2a_gpu_backend_register(nv2a_d3d11_backend());
    scene_cube_target_a8();
    CHECK(nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, s_gpu));
    nv2a_gpu_backend_register(NULL);
    CHECK(cube_wrong(s_cpu, 0) == 0 && cube_wrong(s_gpu, 0) == 0);
}

/* The centre pixel of the w-buffer scene, drawn on the GPU only: the CPU
 * rasteriser does not model the w-buffer. */
/* control0 0: sky_draw() */
static uint32_t wbuffer_centre(uint32_t control0)
{
    nv2a_gpu_backend_register(nv2a_d3d11_backend());
    fill_guest(0xFFFF00FFu);
    if (control0)
        wbuffer_draws(control0);
    else
        sky_draw();
    if (!nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, s_gpu))
        return 0;
    return s_gpu[(H / 2) * W + W / 2] & 0x00FFFFFFu;
}

#define PACK_COLOUR 0xFF306030u         /* level 0 of the texture the pack replaces */

/* The mip level the back end samples lod_draw's texture from; -1: none of them. */
static int lod_level(int bias, uint32_t min_lod, uint32_t max_lod, int alpha_test)
{
    int i;
    nv2a_gpu_backend_register(nv2a_d3d11_backend());
    lod_draw(bias, min_lod, max_lod, alpha_test);
    if (!nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, s_gpu))
        return -1;
    nv2a_gpu_backend_register(NULL);
    for (i = 0; i < 7; i++)
        if ((s_gpu[(H / 2) * W + W / 2] & 0x00FFFFFFu) == (s_lod_colour[i] & 0x00FFFFFFu))
            return i;
    return -1;
}

/* The same texture replaced by an image twice its size, with stripes: where
 * lod_draw's pixels read, levels 0 and 1 are white and the coarser ones grey.
 * The title's level n is the image's n + 1. */
static const char *s_pack_dir = "nv2a-gpu-d3d11-pack";   /* one per run: they may overlap */

/* The pack's image (NULL: a file that is none) for the texture of format 0x06 at
 * `texels`, as a 32-bit BMP, top row first. */
static void pack_image(uint32_t tw, uint32_t th, const void *texels, size_t bytes,
                       const uint32_t *px, uint32_t w, uint32_t h)
{
    char name[48], path[128];
    BITMAPFILEHEADER fh;
    BITMAPINFOHEADER ih;
    FILE *f;

    tex_pack_name(name, sizeof name, tw, th, 0x06, tex_pack_hash((const uint8_t *)texels, bytes,
                                                                 NULL, 0));
    memset(&fh, 0, sizeof fh);
    memset(&ih, 0, sizeof ih);
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof fh + sizeof ih;
    fh.bfSize = fh.bfOffBits + w * h * 4;
    ih.biSize = sizeof ih;
    ih.biWidth = (LONG)w;
    ih.biHeight = -(LONG)h;
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    CreateDirectoryA(s_pack_dir, NULL);
    snprintf(path, sizeof path, "%s/%s.png", s_pack_dir, name);   /* read by content, not by name */
    CHECK((f = fopen(path, "wb")) != NULL);
    if (f) {
        if (px) {
            fwrite(&fh, sizeof fh, 1, f);
            fwrite(&ih, sizeof ih, 1, f);
            fwrite(px, 4, (size_t)w * h, f);
        }
        fclose(f);
    }
}

static void pack_write(void)
{
    static uint32_t px[128 * 128];
    static uint32_t level0[64 * 64];
    uint32_t i;

    _putenv_s("RECOMP_TEX_PACK", s_pack_dir);
    for (i = 0; i < 64 * 64; i++)
        level0[i] = PACK_COLOUR;
    for (i = 0; i < 128 * 128; i++)
        px[i] = i % 8 >= 2 && i % 8 < 6 ? 0xFFFFFFFFu : 0xFF000000u;
    pack_image(64, 64, level0, sizeof level0, px, 128, 128);
}

/* The title's range of levels is one of its own texture's levels. */
static void pack_levels(void)
{
    static const struct { int bias; uint32_t least, most; int grey; } c[] = {
        {     0, 0,     0xFFF, 1 },     /* the footprint's: level 2, the image's 3 */
        {     0, 0,     0x100, 1 },     /* the image's 2 */
        {     0, 0,     0,     0 },     /* the image's 1 */
        { -1024, 0,     0xFFF, 0 },     /* the image's 0, finer than the title's */
        { -1024, 0x100, 0xFFF, 1 },     /* the image's 2 */
    };
    int i;

    /* The first draw asks for the image; the ones looked at come after it. */
    nv2a_gpu_backend_register(nv2a_d3d11_backend());
    s_lod_colour[0] = PACK_COLOUR;
    lod_draw(0, 0, 0xFFF, 0);
    s_lod_colour[0] = 0xFFFF0000u;
    CHECK(tex_pack_wait(10000));
    for (i = 0; i < COUNT(c); i++) {
        uint32_t x, y, grey = 0, white = 0;

        nv2a_gpu_backend_register(nv2a_d3d11_backend());
        m(0x0130, 0);                            /* FLIP_STALL: textures are looked at again */
        s_lod_colour[0] = PACK_COLOUR;
        lod_draw(c[i].bias, c[i].least, c[i].most, 0);
        s_lod_colour[0] = 0xFFFF0000u;
        CHECK(nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, s_gpu));
        nv2a_gpu_backend_register(NULL);
        for (y = 24; y < 40; y++)
            for (x = 24; x < 40; x++) {
                uint32_t v = s_gpu[y * W + x] & 0xFF;
                grey += v > 0x70 && v < 0x90;
                white += v == 0xFF;
            }
        printf("RESULT title-lod, pack image: bias %d/256, levels %03X..%03X: %u grey, %u white, want %s\n",
               c[i].bias, c[i].least, c[i].most, grey, white, c[i].grey ? "grey" : "white");
        CHECK((c[i].grey ? grey : white) == 16 * 16);
    }
}

/* ---- a pack whose images are loaded while the title draws ------------------- */

#define PT_SIDE 16u                             /* the textures: 16x16, or 8x8x2 */
#define PT_VA(i) (TEX_VA + 0x1000u * (i))       /* a page each, below the vertices */
#define PT_CROWD_VA 0x70000u                    /* 4x4 ones, 128 bytes apart */
#define PT_CROWD 2100u                          /* more than the cache's 2048 entries */
#define PT_CROWD_PACKED 1100u                   /* more than the images kept as textures */
#define PT_OWN(i) (0xFF000000u | (0x102030u + 0x010203u * (i)))
#define PT_PACK(i) (0xFF000000u | (0xF0E0D0u - 0x010203u * (i)))

static void pt_fill(uint32_t at, uint32_t texels, uint32_t argb)
{
    while (texels--) {
        put32(at, argb);
        at += 4;
    }
}

static uint32_t s_pt_min = 1, s_pt_wrap;        /* pt_draw: MIN filter, repeated or clamped */

/* The middle of a quad with the texture at `at`; `volume`: its first slice. The
 * plain path has no volumes, so they go through the combiners, and once sent
 * those stay on. */
static uint32_t pt_draw(uint32_t at, uint32_t log2, int volume)
{
    static int combiners;
    const uint32_t addr = s_pt_wrap ? 1u : 3u;

    clear(0xFF202020u, 0xF3);
    m(0x1B00, at);
    m(0x1B04, (0x06u << 8) | (1u << 16) | (log2 << 20) | (log2 << 24) | 8u
              | (volume ? (1u << 28) | (3u << 4) : 2u << 4));
    m(0x1B08, addr | (addr << 8) | (3u << 16));
    m(0x1B0C, 0x40000000u);
    m(0x1B14, (s_pt_min << 16) | (1u << 24));
    combiners |= volume;
    if (combiners)
        combiner_modulate(0, volume ? 2 : 1);    /* PROJECT3D, PROJECT2D */
    draw(8, 0, 4);
    if (!nv2a_d3d11_read_surface(SURF_VA, 32, 32, 1, 1, s_gpu))
        return 0;
    return s_gpu[0] | 0xFF000000u;
}

static void pt_flip(void) { m(0x0130, 0); }

/* What was drawn, against the colour of the texture itself or of its image. */
static void pt_check(const char *what, uint32_t got, uint32_t want)
{
    printf("RESULT pack, %s: %06X, want %06X\n", what, got & 0xFFFFFFu, want & 0xFFFFFFu);
    CHECK(got == want);
}

static void pt_image(uint32_t i, int readable)
{
    static uint32_t px[32 * 32];
    int k;

    for (k = 0; k < 32 * 32; k++)
        px[k] = PT_PACK(i);
    pack_image(PT_SIDE, PT_SIDE, s_mem + PT_VA(i), PT_SIDE * PT_SIDE * 4, readable ? px : NULL, 32, 32);
}

/* The same, again and again (one frame all the while) until the combiners'
 * program is compiled and something is drawn. */
static uint32_t pt_combined(uint32_t at, uint32_t log2, int volume)
{
    uint32_t got = 0;
    int k;

    for (k = 0; k < 1000 && (got = pt_draw(at, log2, volume)) == 0xFF202020u; k++)
        Sleep(10);
    return got;
}

/* A texture of 8x8, or 8x8x2, that the title draws from its one level (linear),
 * replaced by an image of upright stripes with four times its sides and drawn
 * far smaller than either. Its texels of one image pixel must come out grey;
 * those as wide as a texel of the title's stay, since the image goes no coarser
 * than the title's. Slices that differ cannot be made smaller. */
static const struct { const char *what; uint32_t volume, stripe, differ, grey; } s_pt_small[] = {
    { "2D, fine", 0, 1, 0, 1 },     { "2D, the title's own", 0, 4, 0, 0 },
    { "volume, fine", 1, 1, 0, 1 }, { "volume, the title's own", 1, 4, 0, 0 },
    { "volume, slices that differ", 1, 1, 1, 0 },
};
#define PT_SMALL_VA(i) PT_VA(6u + (i))

static void pt_small_images(void)
{
    static uint32_t px[32 * 32 * 2];
    uint32_t i, k;

    for (i = 0; i < (uint32_t)COUNT(s_pt_small); i++) {
        const uint32_t slices = 1 + s_pt_small[i].volume;
        for (k = 0; k < 32 * 32 * 2; k++)
            px[k] = (k / s_pt_small[i].stripe) & 1 ? 0xFFFFFFFFu : 0xFF000000u;
        if (s_pt_small[i].differ)
            px[32 * 32] = 0xFF123456u;
        pt_fill(PT_SMALL_VA(i), 8 * 8 * slices, PT_OWN(6 + i));
        pack_image(8, 8, s_mem + PT_SMALL_VA(i), 8 * 8 * slices * 4, px, 32, 32 * slices);
    }
}

static void pt_small_draw(uint32_t i)
{
    s_pt_min = 2; s_pt_wrap = 1;                 /* linear, the first level only; repeated */
    vertex(1, 0.75f, 0.75f, 0.5f, 0xFFFFFFFFu, 8.2f, 0);
    vertex(2, 0.75f, -0.75f, 0.5f, 0xFFFFFFFFu, 8.2f, 8);
    pt_combined(PT_SMALL_VA(i), 3, (int)s_pt_small[i].volume);
    s_pt_min = 1; s_pt_wrap = 0;
    vertex(1, 0.75f, 0.75f, 0.5f, 0xFFFFFFFFu, 1, 0);
    vertex(2, 0.75f, -0.75f, 0.5f, 0xFFFFFFFFu, 1, 1);
}

static void pt_small_check(void)
{
    uint32_t i, k;

    for (i = 0; i < (uint32_t)COUNT(s_pt_small); i++)
        pt_small_draw(i);
    CHECK(tex_pack_wait(10000));
    pt_flip();
    for (i = 0; i < (uint32_t)COUNT(s_pt_small); i++) {
        uint32_t least = 255, most = 0;
        pt_small_draw(i);
        CHECK(nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, s_gpu));
        for (k = 0; k < 32; k++) {
            uint32_t v = s_gpu[32 * W + 16 + k] & 0xFF;
            least = v < least ? v : least;
            most = v > most ? v : most;
        }
        printf("RESULT pack, drawn small, %s: %u to %u, want %s\n", s_pt_small[i].what, least, most,
               s_pt_small[i].grey ? "grey" : "stripes");
        CHECK(s_pt_small[i].grey ? least > 0x78 && most < 0x88 : most - least > 0x40);
    }
}

static int pack_run(int ahead)
{
    static uint32_t px[32 * 32];
    uint32_t i, wrong = 0;

    s_pack_dir = ahead ? "nv2a-gpu-d3d11-pack-ahead" : "nv2a-gpu-d3d11-pack-asked";

    /* 0: never changes again. 1: written again with the same bytes. 2: changes
     * while its image is on the way. 3: a file that is no image. 4: pushed out
     * of the cache while its image is on the way. 5: a volume. */
    for (i = 0; i < 5; i++) {
        pt_fill(PT_VA(i), PT_SIDE * PT_SIDE, PT_OWN(i));
        pt_image(i, i != 3);
    }
    pt_fill(PT_VA(5), 8 * 8 * 2, PT_OWN(5));
    for (i = 0; i < 32 * 32; i++)
        px[i] = i < 16 * 16 ? PT_PACK(5) : 0xFFFFFFFFu;     /* slice 0, slice 1 */
    pack_image(8, 8, s_mem + PT_VA(5), 8 * 8 * 2 * 4, px, 16, 32);
    pt_small_images();
    for (i = 0; i < PT_CROWD; i++) {
        pt_fill(PT_CROWD_VA + 128 * i, 16, 0xFF000000u | (i * 1000u + 7u));
        if (i < PT_CROWD_PACKED) {
            uint32_t k;
            for (k = 0; k < 16; k++)
                px[k] = 0xFFFFFFFFu - i * 1000u;
            pack_image(4, 4, s_mem + PT_CROWD_VA + 128 * i, 64, px, 4, 4);
        }
    }
    _putenv_s("RECOMP_TEX_PACK", s_pack_dir);
    _putenv_s("RECOMP_TEX_PACK_AHEAD", ahead ? "64" : "0");
    if (!nv2a_d3d11_init(1)) {
        printf("FAIL: no WARP device\n");
        return 1;
    }
    nv2a_gpu_backend_register(nv2a_d3d11_backend());
    surface_setup();
    ffp_setup();
    vertex(0, -0.75f,  0.75f, 0.5f, 0xFFFFFFFFu, 0, 0);
    vertex(1,  0.75f,  0.75f, 0.5f, 0xFFFFFFFFu, 1, 0);
    vertex(2,  0.75f, -0.75f, 0.5f, 0xFFFFFFFFu, 1, 1);
    vertex(3, -0.75f, -0.75f, 0.5f, 0xFFFFFFFFu, 0, 1);
    arrays(0, 1);

    if (ahead) {                                 /* loaded before anything is drawn */
        CHECK(tex_pack_wait(60000));
        pt_check("ahead", pt_draw(PT_VA(0), 4, 0), PT_PACK(0));
        pt_check("ahead, no image", pt_draw(PT_VA(3), 4, 0), PT_OWN(3));
        pt_check("ahead, volume", pt_combined(PT_VA(5), 3, 1), PT_PACK(5));
        goto done;
    }
    for (i = 0; i < 4; i++)
        pt_check("first frame", pt_draw(PT_VA(i), 4, 0), PT_OWN(i));
    CHECK(tex_pack_wait(10000));
    pt_check("later in that frame", pt_draw(PT_VA(0), 4, 0), PT_OWN(0));
    pt_flip();
    pt_check("unchanged", pt_draw(PT_VA(0), 4, 0), PT_PACK(0));
    pt_fill(PT_VA(1), PT_SIDE * PT_SIDE, PT_OWN(1));
    pt_check("written again", pt_draw(PT_VA(1), 4, 0), PT_PACK(1));
    pt_fill(PT_VA(2), PT_SIDE * PT_SIDE, 0xFF445566u);
    pt_check("changed meanwhile", pt_draw(PT_VA(2), 4, 0), 0xFF445566u);
    pt_check("no image", pt_draw(PT_VA(3), 4, 0), PT_OWN(3));
    pt_flip();
    pt_check("a frame later", pt_draw(PT_VA(0), 4, 0), PT_PACK(0));
    pt_fill(PT_VA(2), PT_SIDE * PT_SIDE, PT_OWN(2));
    pt_check("changed back", pt_draw(PT_VA(2), 4, 0), PT_PACK(2));
    pt_check("no image, later", pt_draw(PT_VA(3), 4, 0), PT_OWN(3));

    /* More textures than the cache has entries, and than images are kept. */
    pt_check("before the crowd", pt_draw(PT_VA(4), 4, 0), PT_OWN(4));
    for (i = 0; i < PT_CROWD; i++) {
        if (i % 500 == 0)
            pt_flip();
        if (pt_draw(PT_CROWD_VA + 128 * i, 2, 0) != (0xFF000000u | (i * 1000u + 7u)))
            wrong++;
    }
    printf("RESULT pack, crowd: %u wrong in their first frame\n", wrong);
    CHECK(wrong == 0);
    CHECK(tex_pack_wait(60000));
    pt_flip();
    pt_check("after eviction", pt_draw(PT_VA(0), 4, 0), PT_PACK(0));
    pt_check("after eviction on its way", pt_draw(PT_VA(4), 4, 0), PT_PACK(4));
    for (i = 0; i < PT_CROWD; i++)               /* all of them at once in the table */
        pt_draw(PT_CROWD_VA + 128 * i, 2, 0);
    CHECK(tex_pack_wait(60000));
    pt_flip();
    for (i = wrong = 0; i < PT_CROWD_PACKED; i++)
        wrong += pt_draw(PT_CROWD_VA + 128 * i, 2, 0) != 0xFFFFFFFFu - i * 1000u;
    CHECK(tex_pack_wait(60000));
    printf("RESULT pack, crowd: %u of %u without their image\n", wrong, PT_CROWD_PACKED);
    CHECK(wrong == 0);

    pt_check("volume, first frame", pt_combined(PT_VA(5), 3, 1), PT_OWN(5));
    CHECK(tex_pack_wait(10000));
    pt_flip();
    pt_check("volume", pt_combined(PT_VA(5), 3, 1), PT_PACK(5));
    pt_small_check();

    /* The settings menu takes the pack away and brings it back. */
    _putenv_s("RECOMP_TEX_PACK", "off");
    recomp_settings_changed();
    pt_flip();
    pt_check("switched off", pt_draw(PT_VA(0), 4, 0), PT_OWN(0));
    CHECK(!tex_pack_load_on());
    _putenv_s("RECOMP_TEX_PACK", s_pack_dir);
    recomp_settings_changed();
    pt_flip();
    pt_check("switched on, first frame", pt_draw(PT_VA(0), 4, 0), PT_OWN(0));
    CHECK(tex_pack_wait(10000));
    pt_flip();
    pt_check("switched on", pt_draw(PT_VA(0), 4, 0), PT_PACK(0));
done:
    nv2a_gpu_backend_register(NULL);
    nv2a_d3d11_shutdown();
    if (!s_fail)
        printf("nv2a D3D11 texture pack: ok\n");
    return s_fail;
}

/* At 16:9 a target is scaled more in width than in height, a cube's faces are
 * square: the drawn faces fill theirs whole. The quads read the middle of a
 * face, half of it from the lines a copy left unwritten. */
static int cube_wide(void)
{
    _putenv("RECOMP_RESOLUTION=1280x480");
    _putenv("RECOMP_WIDESCREEN=1");
    if (!nv2a_d3d11_init(1)) {
        printf("FAIL: no WARP device\n");
        return 1;
    }
    combiner_program_wait(scene_cube_target_x8, 16 * W + 16, 0xFFC02020u);
    printf("RESULT cube-target-x8 at 16:9: %u quads wrong\n", cube_wrong(s_gpu, 1));
    CHECK(cube_wrong(s_gpu, 1) == 0);
    combiner_program_wait(scene_cube_stage0, 16 * W + 16, 0xFFC02020u);
    printf("RESULT cube-stage0 at 16:9: %u quads wrong\n", cube_wrong(s_gpu, 1));
    CHECK(cube_wrong(s_gpu, 1) == 0);
    /* The frame before drew this cube already; what is looked at is the one draw. */
    scene_cube_after_dropped();
    CHECK(nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, s_gpu));
    printf("RESULT cube-after-dropped at 16:9: %u quads wrong\n", cube_wrong(s_gpu, 1));
    CHECK(cube_wrong(s_gpu, 1) == 0);
    combiner_program_wait(scene_cube_crowd, 16 * W + 16, 0xFFC02020u);
    scene_cube_crowd();
    CHECK(nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, s_gpu));
    printf("RESULT cube-crowd at 16:9: %u quads wrong\n", cube_wrong(s_gpu, 1));
    CHECK(cube_wrong(s_gpu, 1) == 0);
    nv2a_gpu_backend_register(NULL);
    nv2a_d3d11_shutdown();
    return s_fail;
}

/* ---- settings that change while the title runs ------------------------------- */

static void live_set(const char *name, const char *value)
{
    _putenv_s(name, value);
    recomp_settings_changed();
    m(0x0130, 0);                                /* the flip is where they are taken */
}

/* What the surface held before the change, and how much of it differs now, but
 * for the triangles' edges: a stretched picture is softer there. */
static uint32_t s_before[W * H];
static uint32_t live_moved(void)
{
    uint32_t x, y, c, n = 0;
    int k;

    CHECK(nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, s_gpu));
    for (y = 1; y < H - 1; y++)
        for (x = 1; x < W - 1; x++) {
            const uint32_t at = y * W + x, was = s_before[at];
            int edge = 0;
            for (k = 0; k < 9; k++)
                edge |= s_before[at + (uint32_t)(k / 3) * W - W + (uint32_t)(k % 3) - 1] != was;
            for (c = 0; !edge && c < 24; c += 8)
                if (abs((int)(s_gpu[at] >> c & 0xFF) - (int)(was >> c & 0xFF)) > 1) {
                    n++;
                    break;
                }
        }
    return n;
}

/* Scenes drawn at the scale there is. */
static void (*const s_live_scene[])(void) = { scene_ffp, scene_texture, scene_depth, scene_blend,
                                              scene_rtt_x8, scene_view_inside, scene_strip_culled };
static uint32_t s_live_px[COUNT(s_live_scene)][W * H];
#define LIVE_FILE "nv2a-gpu-d3d11-live.bin"

static void live_scenes(void)
{
    int i;

    nv2a_gpu_backend_register(nv2a_d3d11_backend());
    for (i = 0; i < COUNT(s_live_scene); i++) {
        s_live_scene[i]();
        CHECK(nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, s_live_px[i]));
    }
    nv2a_gpu_backend_register(NULL);
}

/* "live-scenes": the same in a process that starts at that scale. */
static int live_child(void)
{
    FILE *f;

    if (!nv2a_d3d11_init(1))
        return 1;
    live_scenes();
    nv2a_d3d11_shutdown();
    f = fopen(LIVE_FILE, "wb");
    CHECK(f && fwrite(s_live_px, sizeof s_live_px, 1, f) == 1);
    if (f)
        fclose(f);
    return s_fail;
}

static void live_compare(const char *what)
{
    static uint32_t want[COUNT(s_live_scene)][W * H];
    char exe[MAX_PATH];
    FILE *f;
    int i, same = 0;

    live_scenes();
    remove(LIVE_FILE);
    GetModuleFileNameA(NULL, exe, sizeof exe);
    CHECK(_spawnl(_P_WAIT, exe, "child", "live-scenes", NULL) == 0);
    f = fopen(LIVE_FILE, "rb");
    CHECK(f && fread(want, sizeof want, 1, f) == 1);
    if (f)
        fclose(f);
    remove(LIVE_FILE);
    for (i = 0; i < COUNT(s_live_scene); i++)
        same += !memcmp(want[i], s_live_px[i], sizeof want[i]);
    printf("RESULT live %s: %d of %d scenes as after a start at that scale\n", what, same,
           COUNT(s_live_scene));
    CHECK(same == COUNT(s_live_scene));
}

/* A scene drawn at the scale of before, then the change: its colours and its
 * depth have to be there still, and new scenes to be right. */
static void live_scale(const char *what, const char *resolution, const char *ssaa)
{
    uint32_t n, red, green;

    nv2a_gpu_backend_register(nv2a_d3d11_backend());
    scene_depth();
    CHECK(nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, s_before));

    _putenv_s("RECOMP_NV2A_D3D11_SSAA", ssaa);
    live_set("RECOMP_RESOLUTION", resolution);
    n = live_moved();
    printf("RESULT live %s: %u of %u pixels moved\n", what, n, W * H);
    CHECK(n == 0);

    /* In front of the blue one (0.75), behind the red one (0.25). */
    surface_setup();
    ffp_setup();
    m(0x030C, 1);
    m(0x0354, 0x201);
    vertex(0, -1.0f,  1.0f, 0.5f, 0xFF00FF00u, 0, 0);
    vertex(1,  1.0f,  1.0f, 0.5f, 0xFF00FF00u, 0, 0);
    vertex(2,  1.0f, -1.0f, 0.5f, 0xFF00FF00u, 0, 0);
    vertex(3, -1.0f, -1.0f, 0.5f, 0xFF00FF00u, 0, 0);
    arrays(0, 0);
    draw(8, 0, 4);
    m(0x030C, 0);
    CHECK(nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, s_gpu));
    red = s_gpu[32 * W + 32] & 0xFFFFFFu;
    green = s_gpu[2 * W + 32] & 0xFFFFFFu;
    printf("RESULT live %s: depth kept: %06X in front, %06X behind\n", what, red, green);
    CHECK(red == 0xFF0000u && green == 0x00FF00u);

    /* What is drawn at the new scale, against a back end that started with it. */
    live_compare(what);
}

/* A cube map whose faces were drawn in an earlier frame, read after the change. */
static void live_cube(const char *resolution)
{
    int k;

    nv2a_gpu_backend_register(nv2a_d3d11_backend());
    combiner_program_wait(scene_cube_target_x8, 16 * W + 16, 0xFFC02020u);
    for (k = 0; k < 3; k++)
        m(0x0130, 0);                            /* from here on they are in the cube alone */
    live_set("RECOMP_RESOLUTION", resolution);
    s_cube_keep = 1;
    scene_cube_target_x8();
    s_cube_keep = 0;
    CHECK(nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, s_gpu));
    printf("RESULT live %s: cube map kept: %u quads wrong\n", resolution, cube_wrong(s_gpu, 1));
    CHECK(cube_wrong(s_gpu, 1) == 0);
    scene_cube_target_x8();
    CHECK(nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, s_gpu));
    CHECK(cube_wrong(s_gpu, 1) == 0);
}

#define CLIENT_W 80
#define CLIENT_H W                               /* the frame is square: bars of 8 */
#define LIVE_UNDER 0xFF204060u

/* The picture the window got at the last flip. */
static void live_present(const char *what, uint32_t right)
{
    static uint32_t px[CLIENT_W * CLIENT_H], in[W * H];
    int y, wrong;

    surface_setup();
    clear(LIVE_UNDER, 0xF3);
    memset(px, 0, sizeof px);
    nv2a_d3d11_read_present(px, CLIENT_W, CLIENT_H);
    m(0x0130, 0);
    /* The bars are black: what is checked is the frame, with the menu moved to
     * its coordinates by the caller (it starts at TEST_MENU_X of the client). */
    for (y = 0; y < CLIENT_H; y++) {
        int x;
        for (x = 0; x < 8; x++)
            CHECK((px[y * CLIENT_W + x] & 0xFFFFFFu) == 0 && (px[y * CLIENT_W + 79 - x] & 0xFFFFFFu) == 0);
        for (x = 0; x < 64; x++)
            in[y * 64 + x] = px[y * CLIENT_W + 8 + x];
    }
    if (!right) {
        for (y = wrong = 0; y < W * H; y++)
            wrong += (in[y] ^ LIVE_UNDER) & 0xFFFFFFu ? 1 : 0;
    } else {
        /* The columns left of the frame hold none of it (TEST_MENU_X > 8). */
        static uint32_t whole[CLIENT_W * CLIENT_H];
        for (y = 0; y < CLIENT_W * CLIENT_H; y++)
            whole[y] = y % CLIENT_W < 8 || y % CLIENT_W >= 72 ? LIVE_UNDER : px[y];
        wrong = test_menu_wrong(whole, CLIENT_W, CLIENT_H, LIVE_UNDER, right, 1);
    }
    printf("RESULT live %s: %d pixels wrong, menu asked for %dx%d\n", what, wrong,
           g_test_menu_client_w, g_test_menu_client_h);
    CHECK(wrong == 0);
    CHECK(g_test_menu_client_w == CLIENT_W && g_test_menu_client_h == CLIENT_H);
}

static void live_window(void)
{
    HWND w = CreateWindowExA(0, "STATIC", "nv2a-d3d11-live", WS_POPUP, 0, 0, CLIENT_W, CLIENT_H, NULL, NULL,
                             GetModuleHandleA(NULL), NULL);

    CHECK(w != NULL);
    nv2a_gpu_backend_register(nv2a_d3d11_backend());
    nv2a_d3d11_set_window(w);
    live_present("window", 0);
    CHECK(nv2a_d3d11_presenting());
    g_test_menu_on = 1;
    test_menu_paint(0xFF102030u);
    live_present("menu", 0xFF102030u);
    test_menu_paint(0x40004000u);                /* another picture, green at a quarter */
    live_present("menu, painted again", 0x40004000u);
    live_set("RECOMP_NV2A_D3D11_VSYNC", "0");
    CHECK(nv2a_d3d11_presenting());
    live_present("menu, no vsync", 0x40004000u);
    live_set("RECOMP_RESOLUTION", "1280x960");
    live_present("menu, twice the scale", 0x40004000u);
    live_set("RECOMP_NV2A_D3D11_VSYNC", "1");
    g_test_menu_on = 0;
    live_present("menu closed, vsync", 0);
    /* The scenes after a present with the menu, the state filter included. */
    g_test_menu_on = 1;
    m(0x0130, 0);
    live_compare("after the menu");
    g_test_menu_on = 0;
    nv2a_d3d11_set_window(NULL);
}

static int live_run(void)
{
    _putenv("RECOMP_RESOLUTION=");
    if (!nv2a_d3d11_init(1)) {
        printf("FAIL: no WARP device\n");
        return 1;
    }
    live_scale("640x480 to 1280x960", "1280x960", "1");
    live_scale("with 2x2 samples", "1280x960", "2");
    live_scale("down to 800x600", "800x600", "1");
    live_scale("back to 640x480", "640x480", "1");
    run("live, back to 640x480", scene_depth, 4, 0.01);

    /* Only how textures are read, and how many are kept. */
    live_set("RECOMP_NV2A_D3D11_ANISO", "16");
    run("live, aniso 16", scene_texture, 4, 0.01);
    live_set("RECOMP_NV2A_D3D11_TEX_CACHE", "8192");
    run("live, 8192 textures", scene_texture, 4, 0.01);
    live_set("RECOMP_NV2A_D3D11_TEX_CACHE", "2048");
    live_set("RECOMP_NV2A_D3D11_ANISO", "0");
    live_set("RECOMP_NV2A_D3D11_SPIKES", "1");
    run("live, spike log", scene_texture, 4, 0.01);
    m(0x0130, 0);
    live_window();
    live_set("RECOMP_NV2A_D3D11_SPIKES", "0");
    live_compare("spike log off");

    /* Through the combiners, last: once sent, they stay on. */
    live_cube("640x480");
    live_cube("1920x1080");
    live_cube("800x600");
    live_cube("640x480");

    nv2a_gpu_backend_register(NULL);
    nv2a_d3d11_shutdown();
    if (!s_fail)
        printf("nv2a D3D11 live settings: ok\n");
    return s_fail;
}

/* ---- index lists and 16-bit indices --------------------------------------
 * The same draws with their indices in 32 bits, in 16, and as a list the title
 * named (nv2a_index_lists.h) have to give one picture, byte for byte, and the
 * back end's counters say which way each took. The executor sends a draw with
 * the lowest and the highest vertex; the indices under test take their place
 * on the way to the back end. */
enum { IX_WIDE, IX_NARROW, IX_NAMED };
typedef struct {
    int form;
    uint32_t prim;
    const uint16_t *ix;
    uint32_t n, name, gen;
} ListDraw;
static const ListDraw *s_ld;
static uint32_t s_ld_n;
static const uint8_t *s_ld_far;         /* vertices of the test's own: 16 bytes each, 65536 of them */

static void ld_range(const ListDraw *l, uint32_t *lo, uint32_t *hi)
{
    uint32_t i;

    *lo = 0xFFFF;
    *hi = 0;
    for (i = 0; i < l->n; i++) {
        if (l->ix[i] < *lo) *lo = l->ix[i];
        if (l->ix[i] > *hi) *hi = l->ix[i];
    }
}

static void ld_draw(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d)
{
    static uint32_t wide[65536];
    const ListDraw *l = s_ld++;
    Nv2aGpuDraw x = *d;
    uint32_t lo, hi, i;

    CHECK(s_ld_n-- > 0);
    ld_range(l, &lo, &hi);
    if (s_ld_far) {
        x.first = lo;
        x.vertex_count = hi - lo + 1;
        for (i = 0; i <= 3; i += 3) {
            x.attr[i].data = s_ld_far + 16 * lo + 4 * i;
            x.attr[i].stride = 16;
            x.attr[i].span = 16 * x.vertex_count - 4 * i;
            x.attr[i].guest_va = 0;
        }
    }
    CHECK(x.first == lo && x.vertex_count == hi - lo + 1);
    for (i = 0; i < l->n; i++)
        wide[i] = l->ix[i];
    x.primitive = l->prim;
    x.index_count = l->n;
    x.indices = l->form == IX_WIDE ? wide : NULL;
    x.indices16 = l->form == IX_WIDE ? NULL : l->ix;
    x.index_list = l->form == IX_NAMED ? l->name : 0;
    x.index_gen = l->form == IX_NAMED ? l->gen : 0;
    nv2a_d3d11_backend()->draw(s, &x);
}

/* n draws, nothing but geometry between them, and what they left. */
static void ld_picture(const ListDraw *l, uint32_t n, uint32_t *out)
{
    static Nv2aGpuBackend be;
    uint32_t i, lo, hi, r = 77;

    be = *nv2a_d3d11_backend();
    be.draw = ld_draw;
    be.narrow_indices = be.index_lists = 0;
    nv2a_gpu_backend_register(&be);
    surface_setup();
    clear(0xFF101010u, 0xF3);
    program_ins(0, 2, 0, 0, 2, 0, 3, 0, 0, 0, 0xF, 0, 0, 0, 0);    /* as scene_program */
    program_ins(1, 3, 1, 0, 1, 0, 0, 0, 3, 0, 0, 0, 0xF, 0, 0);
    program_ins(2, 1, 0, 3, 2, 0, 0, 0, 0, 0, 0, 0, 0xF, 3, 1);
    m(0x1EA0, 0);
    constant(0, 32, -32, 1, 1);
    constant(1, 32, 32, 0, 0);
    constant(59, 0, 0, 0, 0);
    m(0x1E94, 2);
    /* 0-39 anywhere; 40-71 eight in each quarter of the picture */
    for (i = 0; i < 72; i++) {
        float x, y;
        r = r * 1664525u + 1013904223u;
        x = (float)(r >> 24) / 255.0f;
        y = (float)(r >> 16 & 0xFF) / 255.0f;
        if (i < 40)
            vertex(i, 1.8f * x - 0.9f, 1.8f * y - 0.9f, 0, 0xFF000000u | r >> 4, 0, 0);
        else
            vertex(i, 0.9f * x - ((i - 40) / 8 & 1 ? 0.0f : 0.95f), 0.9f * y - ((i - 40) / 16 ? 0.0f : 0.95f), 0,
                   0xFF404040u | r >> 4, 0, 0);
    }
    arrays(0, 0);
    s_ld = l;
    s_ld_n = n;
    for (i = 0; i < n; i++) {
        ld_range(&l[i], &lo, &hi);
        if (s_ld_far)
            lo = 0, hi = 1;
        m(0x17FC, 5);
        m(0x1808, lo); m(0x1808, hi); m(0x1808, lo);
        m(0x17FC, 0);
    }
    CHECK(s_ld_n == 0);
    CHECK(nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, out));
    m(0x1E94, 0);
    nv2a_gpu_backend_register(NULL);
}

static Nv2aD3d11ListStats s_ld_was;
/* What the counters moved by since the last time. */
static int ld_moved(uint32_t put, uint32_t hits, uint32_t turns, uint32_t wide, uint64_t bytes16, uint64_t bytes32)
{
    Nv2aD3d11ListStats b = s_ld_was, n;
    int ok;

    nv2a_d3d11_list_stats(&n);
    ok = n.put - b.put == put && n.hits - b.hits == hits && n.turns - b.turns == turns && n.wide - b.wide == wide
        && n.bytes16 - b.bytes16 == bytes16 && n.bytes32 - b.bytes32 == bytes32;
    if (!ok)
        printf("  counters: put %u, hits %u, turns %u, the 32-bit way %u, %u and %u bytes\n", n.put - b.put,
               (uint32_t)(n.hits - b.hits), n.turns - b.turns, n.wide - b.wide,
               (uint32_t)(n.bytes16 - b.bytes16), (uint32_t)(n.bytes32 - b.bytes32));
    s_ld_was = n;
    return ok;
}

static uint32_t ld_differ(const uint32_t *a, const uint32_t *b)
{
    uint32_t i, k = 0;
    for (i = 0; i < W * H; i++)
        k += a[i] != b[i];
    return k;
}

/* The picture of l with 32-bit indices, and how many bytes of them it took. */
static uint32_t s_ld_want[W * H], s_ld_got[W * H];
static uint64_t ld_reference(const char *what, ListDraw l)
{
    uint64_t bytes = s_ld_was.bytes32;
    uint32_t i, drawn = 0;

    l.form = IX_WIDE;
    ld_picture(&l, 1, s_ld_want);
    nv2a_d3d11_list_stats(&s_ld_was);
    for (i = 0; i < W * H; i++)
        drawn += s_ld_want[i] != 0xFF101010u;
    printf("RESULT lists %s: %u pixels drawn\n", what, drawn);
    CHECK(drawn > 40);
    return s_ld_was.bytes32 - bytes;
}
static void ld_same_as_reference(const char *what, ListDraw l, int form)
{
    uint32_t k;

    l.form = form;
    ld_picture(&l, 1, s_ld_got);
    if ((k = ld_differ(s_ld_want, s_ld_got)) != 0) {
        printf("FAIL lists %s, %s: %u pixels differ\n", what, form == IX_NARROW ? "16 bits" : "named", k);
        s_fail = 1;
    }
}

static int lists_run(void)
{
    static const struct { const char *what; uint32_t prim; } p[] = {
        { "triangles", 5 }, { "strip", 6 }, { "fan", 7 }, { "quads", 8 }, { "quad strip", 9 }, { "polygon", 10 } };
    static uint16_t ix[COUNT(p)][24], other[24], run[16], group[4][16], big[65536], far_ix[18];
    static uint8_t far_v[65536 * 16];
    uint32_t i, k, r = 5, dropped;
    uint64_t b32;
    ListDraw l, first;

    if (!nv2a_d3d11_init(1)) {
        printf("FAIL: no WARP device\n");
        return 1;
    }
    nv2a_d3d11_list_stats(&s_ld_was);
#define NAME(serial, entry) ((uint32_t)(serial) << 12 | (entry))
    /* Every primitive, lowest vertex 5, in no order: 32 bits, 16, named, named again. */
    memset(&first, 0, sizeof first);
    for (k = 0; k < COUNT(p); k++) {
        const int kept = p[k].prim == 5 || p[k].prim == 6;
        for (i = 0; i < 24; i++) {
            r = r * 1664525u + 1013904223u;
            ix[k][i] = (uint16_t)(5 + (r >> 20) % 30);
        }
        ix[k][3] = 5;
        ix[k][7] = 34;
        l.form = IX_WIDE; l.prim = p[k].prim; l.ix = ix[k]; l.n = 24; l.name = NAME(1, 7 + k); l.gen = 100 + k;
        b32 = ld_reference(p[k].what, l);
        CHECK(b32 >= 24 * 4);
        ld_same_as_reference(p[k].what, l, IX_NARROW);
        CHECK(ld_moved(0, 0, 0, 0, 0, b32));
        ld_same_as_reference(p[k].what, l, IX_NAMED);
        CHECK(kept ? ld_moved(1, 0, k == 0, 0, 48, 0) : ld_moved(0, 0, 0, 1, 0, b32));
        ld_same_as_reference(p[k].what, l, IX_NAMED);
        CHECK(kept ? ld_moved(0, 1, 0, 0, 0, 0) : ld_moved(0, 0, 0, 1, 0, b32));
        if (!k)
            first = l;
    }
    /* Other indices in the same entry: under another name, then under the same
     * name with another number. */
    for (i = 0; i < 24; i++)
        other[i] = ix[0][23 - i] == 5 ? 6 : (uint16_t)(39 - ix[0][23 - i]);
    l = first;
    l.ix = other;
    for (k = 0; k < 2; k++) {
        if (k) { l.ix = ix[1]; l.gen++; } else { l.name = NAME(2, 7); l.gen = 200; }
        ld_reference(k ? "another number" : "another name", l);
        CHECK(ld_differ(s_ld_want, s_ld_got) != 0);
        ld_same_as_reference(k ? "another number" : "another name", l, IX_NAMED);
        CHECK(ld_moved(1, 0, 0, 0, 48, 0));
        ld_same_as_reference(k ? "another number" : "another name", l, IX_NAMED);
        CHECK(ld_moved(0, 1, 0, 0, 0, 0));
    }
    /* 5 to 19 and then 6. Fifteen of them are triangles, in order; the strip
     * has the sixteenth too. */
    for (i = 0; i < 15; i++)
        run[i] = (uint16_t)(5 + i);
    run[15] = 6;
    l.ix = run; l.n = 16; l.prim = 5; l.name = NAME(3, 20); l.gen = 300;
    ld_reference("5-19, 6 as triangles", l);
    ld_same_as_reference("5-19, 6 as triangles", l, IX_NAMED);
    CHECK(ld_moved(1, 0, 0, 0, 32, 0));
    l.prim = 6; l.n = 15;
    ld_reference("5-19 as a strip", l);
    memcpy(s_ld_got, s_ld_want, sizeof s_ld_got);
    l.n = 16;
    ld_reference("5-19, 6 as a strip", l);
    CHECK(ld_differ(s_ld_want, s_ld_got) != 0);         /* it shows */
    ld_same_as_reference("5-19, 6 as a strip", l, IX_NAMED);
    CHECK(ld_moved(0, 1, 0, 0, 0, 0));
    /* All in order: drawn without indices, kept all the same. */
    l.prim = 5; l.n = 15; l.name = NAME(3, 21); l.gen = 301;
    ld_reference("in order", l);
    ld_same_as_reference("in order", l, IX_NAMED);
    CHECK(ld_moved(1, 0, 0, 0, 30, 0));
    ld_same_as_reference("in order", l, IX_NARROW);
    CHECK(ld_moved(0, 0, 0, 0, 0, 0));

    /* Over 65536 vertices 0xFFFF is one of them and must not cut, neither a
     * strip nor triangles; over 65535 the list is kept like any other. */
    for (i = 0; i < 18; i++) {
        static const float at[18][2] = {
            { -0.9f, -0.9f }, { -0.9f, 0.9f }, { -0.6f, -0.8f }, { -0.5f, 0.7f }, { -0.3f, -0.9f }, { -0.2f, 0.9f },
            { 0.0f, -0.7f }, { 0.1f, 0.8f }, { 0.2f, -0.9f }, { 0.3f, 0.6f }, { 0.4f, -0.8f }, { 0.5f, 0.9f },
            { 0.6f, -0.6f }, { 0.65f, 0.7f }, { 0.7f, -0.9f }, { 0.8f, 0.8f }, { 0.85f, -0.7f }, { 0.9f, 0.9f } };
        const uint32_t c = 0xFF000000u | (i * 0x3B5D27u & 0xFFFFFFu) | 0x202020u;
        far_ix[i] = (uint16_t)(i == 9 ? 0xFFFF : i * 3000);
        memcpy(far_v + 16 * far_ix[i], at[i], 8);
        memcpy(far_v + 16 * far_ix[i] + 12, &c, 4);
    }
    s_ld_far = far_v;
    l.prim = 5; l.ix = far_ix; l.n = 18; l.name = NAME(4, 30); l.gen = 400;
    ld_reference("65536 vertices, triangles", l);
    ld_same_as_reference("65536 vertices, triangles", l, IX_NAMED);
    CHECK(ld_moved(0, 0, 0, 1, 0, 72));
    l.prim = 6;
    b32 = ld_reference("65536 vertices, strip", l);
    ld_same_as_reference("65536 vertices, strip", l, IX_NARROW);
    CHECK(ld_moved(0, 0, 0, 0, 0, b32));
    ld_same_as_reference("65536 vertices, strip", l, IX_NAMED);
    CHECK(ld_moved(0, 0, 0, 1, 0, b32));
    memcpy(far_v + 16 * 0xFFFE, far_v + 16 * 0xFFFF, 16);
    far_ix[9] = 0xFFFE;
    l.prim = 5; l.gen++;
    ld_reference("65535 vertices, triangles", l);
    ld_same_as_reference("65535 vertices, triangles", l, IX_NAMED);
    CHECK(ld_moved(1, 0, 0, 0, 36, 0));
    l.prim = 6;
    ld_reference("65535 vertices, strip", l);
    ld_same_as_reference("65535 vertices, strip", l, IX_NAMED);
    CHECK(ld_moved(0, 1, 0, 0, 0, 0));
    s_ld_far = NULL;

    /* 16, 32 and 16 bits by turns while nothing but geometry changes. */
    {
        ListDraw d[5];
        uint32_t same;
        for (k = 0; k < 4; k++)
            for (i = 0; i < 16; i++) {
                r = r * 1664525u + 1013904223u;
                group[k][i] = (uint16_t)(40 + 8 * k + (i < 8 ? i * 3 % 8 : r >> 29));
            }
        for (i = 0; i < 5; i++) {
            d[i].form = IX_WIDE; d[i].prim = i & 1 ? 6 : 5; d[i].ix = group[i & 3]; d[i].n = 16;
            d[i].name = NAME(5, 40 + (i & 3)); d[i].gen = 500 + (i & 3);
        }
        ld_picture(d, 5, s_ld_want);
        for (k = 0; k < 4; k++)                         /* each quarter has something of its own */
            CHECK(ld_differ(s_ld_want, (ld_picture(d, k ? k : 1, s_ld_got), s_ld_got)) != 0);
        nv2a_d3d11_list_stats(&s_ld_was);
        same = s_ld_was.same;
        d[0].form = d[1].form = d[3].form = d[4].form = IX_NAMED;
        ld_picture(d, 5, s_ld_got);
        CHECK(ld_differ(s_ld_want, s_ld_got) == 0);
        CHECK(ld_moved(3, 1, 0, 0, 96, 60));
        CHECK(s_ld_was.same - same == 4);
        d[1].form = d[3].form = IX_NARROW;
        ld_picture(d, 5, s_ld_got);
        CHECK(ld_differ(s_ld_want, s_ld_got) == 0);
        CHECK(ld_moved(0, 2, 0, 0, 0, 60 + 2 * 64));
        CHECK(s_ld_was.same - same == 8);
    }

    /* Lists until the buffer starts again; the first one, there before, is put
     * there once more and then found. */
    for (i = 0; i < 65536; i++)
        big[i] = (uint16_t)(i ? 5 : 34);
    l.prim = 5; l.ix = big; l.n = 65535; l.form = IX_NAMED;
    for (i = 0; i < 64; i++) {
        l.name = NAME(6, 100 + i); l.gen = 600 + i;
        ld_picture(&l, 1, s_ld_got);
    }
    CHECK(ld_moved(64, 0, 1, 0, 64ull * 131070, 0));
    first.name = NAME(2, 7); first.gen = 201; first.ix = ix[1];     /* what its entry says */
    ld_reference("after a new start", first);
    ld_same_as_reference("after a new start", first, IX_NAMED);
    CHECK(ld_moved(1, 0, 0, 0, 48, 0));
    ld_same_as_reference("after a new start", first, IX_NAMED);
    CHECK(ld_moved(0, 1, 0, 0, 0, 0));
#undef NAME

    nv2a_d3d11_stats(&i, &dropped, &k);
    printf("RESULT lists: %u draws, %u dropped, %u put, %u drawn from there, %u starts, %u the 32-bit way\n", i,
           dropped, s_ld_was.put, (uint32_t)s_ld_was.hits, s_ld_was.turns, s_ld_was.wide);
    CHECK(dropped == 0);
    nv2a_d3d11_shutdown();
    if (!s_fail)
        printf("index lists: ok\n");
    return s_fail;
}

int main(int argc, char **argv)
{
    g_xbox_mem_offset = xbox_GetMemoryOffset();
    uint32_t draws, dropped, programs;

    const char *lod = getenv("RECOMP_NV2A_D3D11_TITLE_LOD");
    const int title_lod = lod && atoi(lod) > 0;

    if (argc > 1 && !strcmp(argv[1], "wide"))
        return cube_wide();
    if (argc > 1 && !strcmp(argv[1], "live"))
        return live_run();
    if (argc > 1 && !strcmp(argv[1], "live-scenes"))
        return live_child();
    if (argc > 1 && !strcmp(argv[1], "lists"))
        return lists_run();
    if (argc > 1 && (!strcmp(argv[1], "pack") || !strcmp(argv[1], "pack-ahead")))
        return pack_run(argv[1][4] != 0);
    if (title_lod)
        pack_write();
    if (!nv2a_d3d11_init(1)) {
        printf("FAIL: no WARP device\n");
        return 1;
    }
    {
        /* The CPU path's scenes must actually draw, or agreement proves
         * nothing: the program triangle's centre is not the clear colour. */
        nv2a_gpu_backend_register(NULL);
        scene_program();
        read_guest(s_cpu);
        CHECK(s_cpu[32 * W + 32] != 0xFF101010u);
    }

    run("clear", scene_clear, 0, 0.0);
    run("clear-channels", scene_clear_channels, 4, 0.01);
    run("vertex-program", scene_program, 4, 0.01);
    run("program-starts", scene_program_starts, 4, 0.01);
    run("rewritten-arrays", scene_rewritten_arrays, 4, 0.01);
    run("immediate", scene_immediate, 4, 0.01);
    run("fixed-function", scene_ffp, 4, 0.01);
    run("ffp-lit", scene_ffp_lit, 4, 0.01);
    run("texture-swz", scene_texture, 4, 0.01);
    run_texgen(s_texgen_plain, COUNT(s_texgen_plain), 0);
    run("perspective", scene_perspective, 4, 0.01);
    /* The rectangle whose alpha is 0 in the surface: filled when the surface is
     * read without alpha, the frame's own colour when read with it. */
    run("rtt-x8", scene_rtt_x8, 4, 0.0);
    CHECK((s_gpu[32 * W + 32] & 0x00FFFFFFu) == 0x00C08040u);
    run("rtt-a8", scene_rtt_a8, 4, 0.0);
    CHECK((s_gpu[32 * W + 32] & 0x00FFFFFFu) == 0x004020C0u);
    run("self-read", scene_self_read, 4, 0.02);
    printf("RESULT self-read: wrong pixels %u CPU, %u D3D11\n", self_read_wrong(s_cpu),
           self_read_wrong(s_gpu));
    CHECK(self_read_wrong(s_cpu) == 0);
    CHECK(self_read_wrong(s_gpu) == 0);
    run("depth", scene_depth, 4, 0.01);
    /* The depth scene's centre must be the near (red) triangle on both. */
    CHECK((s_cpu[32 * W + 32] & 0x00FFFFFFu) == 0x00FF0000u);
    CHECK((s_gpu[32 * W + 32] & 0x00FFFFFFu) == 0x00FF0000u);
    {
        /* z-buffer: red (nearer by z) stays; w-buffer: blue (nearer by w). */
        uint32_t zb = wbuffer_centre(0x00100001u), wb = wbuffer_centre(0x00110001u);
        printf("RESULT w-buffer: centre %06X with z, %06X with w\n", zb, wb);
        CHECK(zb == 0x00FF0000u);
        CHECK(wb == 0x000000FFu);
        CHECK(wbuffer_centre(0) == 0x00FF0000u);
    }
    /* Decals laid on a surface in layers, n steps of (-0.1, -100) each, in a
     * w-buffer and in a z-buffer: pulled past the surface, or not quite. */
    {
        static const struct { float behind, factor, units; uint32_t want; } c[] = {
            {   0.0f,  0.0f,    0.0f, 0x00FF0000u },
            {   0.0f, -0.1f, -100.0f, 0x000000FFu },
            {  50.0f, -0.1f, -100.0f, 0x000000FFu },
            { 150.0f, -0.1f, -100.0f, 0x00FF0000u },
            { 250.0f, -0.3f, -300.0f, 0x000000FFu },
            { 350.0f, -0.3f, -300.0f, 0x00FF0000u },
        };
        int i, w;
        for (w = 0; w < 2; w++)
            for (i = 0; i < (int)(sizeof c / sizeof c[0]); i++) {
                uint32_t got;
                nv2a_gpu_backend_register(nv2a_d3d11_backend());
                decal_draws(w ? 0x00110001u : 0x00100001u, c[i].behind, c[i].factor, c[i].units);
                CHECK(nv2a_d3d11_read_surface(SURF_VA, 0, 0, W, H, s_gpu));
                nv2a_gpu_backend_register(NULL);
                got = s_gpu[(H / 2) * W + W / 2] & 0x00FFFFFFu;
                printf("RESULT decal (%c-buffer): %g behind, offset %g: %06X\n", w ? 'w' : 'z',
                       c[i].behind, c[i].units, got);
                CHECK(got == c[i].want);
            }
    }
    run("blend", scene_blend, 4, 0.01);
    run("view-inside", scene_view_inside, 0, 0.0);
    printf("RESULT view-inside: wrong pixels %u CPU, %u D3D11\n",
           view_inside_wrong(s_cpu), view_inside_wrong(s_gpu));
    CHECK(view_inside_wrong(s_cpu) == 0);
    CHECK(view_inside_wrong(s_gpu) == 0);
    run("strip-culled", scene_strip_culled, 4, 0.02);
    run("behind-eye", scene_behind_eye, 4, 0.02);
    run("close-wall", scene_close_wall, 4, 0.02);

    /* The flip presents the finished frame, read from the D3D11 target, and
     * the guest-memory present is not used. The read does not wait for the
     * GPU, so the frame reaches the window a few flips later. */
    {
        int cpu_presents = s_cpu_presents, k;
        nv2a_gpu_backend_register(nv2a_d3d11_backend());
        scene_depth();
        s_presented_w = 0;
        for (k = 0; k < 50 && !s_presented_w; k++) {
            m(0x0130, 0);                        /* FLIP_STALL */
            if (!s_presented_w)
                Sleep(5);
        }
        CHECK(s_presented_w == W && s_presented_h == H);
        CHECK((s_presented[32 * W + 32] & 0x00FFFFFFu) == 0x00FF0000u);
        CHECK(s_cpu_presents == cpu_presents);
        nv2a_gpu_backend_register(NULL);
    }

    /* A two-slice DXT5 volume (8x8x2): each block of slice 0 is followed by
     * the same block of slice 1. Slice 0 is red, slice 1 blue; read as one
     * 2D image they would alternate block by block. */
    {
        static uint32_t px[8 * 8 * 2];
        Nv2aGpuTexture vt;
        uint32_t b, i;
        for (b = 0; b < 8; b++) {
            uint8_t blk[16] = { 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
            uint16_t c = (b & 1) ? 0x001F : 0xF800;     /* odd blocks: slice 1 */
            memcpy(blk + 8, &c, 2);
            memcpy(blk + 10, &c, 2);
            memcpy(s_mem + TEX_VA + b * 16, blk, 16);
        }
        memset(&vt, 0, sizeof vt);
        vt.valid = 1; vt.offset = TEX_VA; vt.width = vt.height = 8; vt.depth = 2;
        vt.color = 0x0F; vt.levels = 1; vt.normalized = 1;
        CHECK(nv2a_gpu_decode_texture(&vt, px));
        for (i = 0; i < 64; i++) {
            CHECK((px[i] & 0x00FFFFFFu) == 0x00FF0000u);
            CHECK((px[64 + i] & 0x00FFFFFFu) == 0x000000FFu);
        }
        printf("RESULT volume-dxt5: slices decoded apart\n");
    }

    /* A swizzled A8R8G8B8 volume (8x4x4, three-dimensional Morton order) and
     * the faces of a swizzled 8x8 cube: decoded a row at a time, every texel
     * where the 3D and 2D swizzle say it lives. */
    {
        static uint32_t px[8 * 4 * 4];
        Nv2aGpuTexture vt;
        uint32_t x, y, z, f, bad = 0, *src = (uint32_t *)(s_mem + TEX_VA);
        for (x = 0; x < 8 * 4 * 4; x++)
            src[x] = 0xFF000000u | (x * 2654435761u >> 8);
        memset(&vt, 0, sizeof vt);
        vt.valid = 1; vt.offset = TEX_VA; vt.width = 8; vt.height = 4; vt.depth = 4;
        vt.color = 0x06; vt.levels = 1; vt.normalized = 1;
        CHECK(nv2a_gpu_decode_texture(&vt, px));
        for (z = 0; z < 4; z++)
            for (y = 0; y < 4; y++)
                for (x = 0; x < 8; x++)
                    bad += px[(z * 4 + y) * 8 + x] != src[xbox_swizzle_offset_3d(x, y, z, 8, 4, 4)];
        CHECK(bad == 0);
        memset(&vt, 0, sizeof vt);
        vt.valid = 1; vt.offset = TEX_VA; vt.width = vt.height = 8; vt.depth = 1;
        vt.color = 0x06; vt.levels = 1; vt.cube = 1; vt.normalized = 1;
        for (f = 0; f < 2; f++) {
            uint32_t base = f * nv2a_gpu_texture_face_stride(&vt) / 4;
            CHECK(nv2a_gpu_decode_texture_face(&vt, f, px));
            for (y = 0; y < 8; y++)
                for (x = 0; x < 8; x++)
                    bad += px[y * 8 + x] != src[base + swizzle_offset(x, y, 8, 8)];
        }
        CHECK(bad == 0);
        printf("RESULT volume-cube-swizzled: %u texels misplaced\n", bad);
    }

    /* Mip levels follow level 0: an 8x8 DXT1 (four red blocks) whose 4x4
     * level 1 (one green block) starts right after them. */
    {
        static uint32_t px[8 * 8];
        Nv2aGpuTexture mt;
        uint32_t b, i;
        for (b = 0; b < 5; b++) {
            uint8_t blk[8] = { 0 };
            uint16_t c = b < 4 ? 0xF800 : 0x07E0;
            memcpy(blk, &c, 2);
            memcpy(blk + 2, &c, 2);
            memcpy(s_mem + TEX_VA + b * 8, blk, 8);
        }
        memset(&mt, 0, sizeof mt);
        mt.valid = 1; mt.offset = TEX_VA; mt.width = mt.height = 8; mt.depth = 1;
        mt.color = 0x0C; mt.levels = 2; mt.normalized = 1;
        CHECK(nv2a_gpu_decode_texture_level(&mt, 0, px));
        CHECK((px[63] & 0x00FFFFFFu) == 0x00FF0000u);
        CHECK(nv2a_gpu_decode_texture_level(&mt, 1, px));
        for (i = 0; i < 16; i++)
            CHECK((px[i] & 0x00FFFFFFu) == 0x0000FF00u);
        CHECK(!nv2a_gpu_decode_texture_level(&mt, 2, px));
        printf("RESULT mip-levels: level 1 read after level 0\n");
    }

    /* The level of detail as the title sets it: its bias, both ways, and the
     * range of levels it allows, with and without an alpha test. Without the
     * switch, the level the footprint asks for. */
    {
        static const struct { int bias; uint32_t least, most; int level; } c[] = {
            {    0, 0,     0xFFF, 2 },
            { -256, 0,     0xFFF, 1 },
            { -512, 0,     0xFFF, 0 },
            { -768, 0,     0xFFF, 0 },
            {  512, 0,     0xFFF, 4 },
            {    0, 0,     0x100, 1 },
            {    0, 0,     0,     0 },
            {    0, 0x300, 0xFFF, 3 },
            { -512, 0x100, 0xFFF, 1 },
            { 4095, 0,     0xFFF, 6 },
            { -4096, 0,    0xFFF, 0 },
        };
        int i, a;
        for (a = 0; a < 2; a++)
            for (i = 0; i < (int)(sizeof c / sizeof c[0]); i++) {
                int got = lod_level(c[i].bias, c[i].least, c[i].most, a);
                int want = title_lod ? c[i].level : 2;
                printf("RESULT title-lod: bias %d/256, levels %03X..%03X%s: level %d, want %d\n",
                       c[i].bias, c[i].least, c[i].most, a ? ", alpha test" : "", got, want);
                CHECK(got == want);
            }
        if (title_lod)
            pack_levels();
    }

    /* The register combiners on the GPU against the CPU path's evaluator,
     * over random configurations of every stage and the final combiner. */
    {
        int bad = nv2a_d3d11_rc_selftest(2000, 12345u, 8);
        printf("RESULT combiners: %d of 2000 random configurations differ\n", bad);
        CHECK(bad == 0);
    }

    /* A DXT5 volume of six slices (a group of four, then one of two) with
     * random blocks, uploaded as BC the way draws do: every texel of every
     * slice as the CPU path decodes the volume. */
    {
        static uint32_t ref[8 * 8 * 6];
        Nv2aGpuTexture vt;
        uint32_t i, s = 12345u;
        int bad;
        for (i = 0; i < 2 * 2 * 6 * 16; i++) {
            s = s * 1664525u + 1013904223u;
            s_mem[TEX_VA + i] = (uint8_t)(s >> 24);
        }
        memset(&vt, 0, sizeof vt);
        vt.valid = 1; vt.offset = TEX_VA; vt.width = vt.height = 8; vt.depth = 6;
        vt.color = 0x0F; vt.levels = 1; vt.normalized = 1;
        CHECK(nv2a_gpu_decode_texture(&vt, ref));
        bad = nv2a_d3d11_bc_volume_selftest(&vt, ref);
        printf("RESULT volume-bc: %d texels differ from the CPU decode\n", bad);
        CHECK(bad == 0);
    }

    /* Vertex attributes as stored, decoded by the vertex shader: every format,
     * size and alignment against the CPU path's decoder. */
    {
        int bad = nv2a_d3d11_attr_selftest(777u, 8);
        printf("RESULT vertex-formats: %d vertices differ\n", bad);
        CHECK(bad == 0);
    }

    /* Again through the combiners, last: once sent, they stay on. */
    combiner_program_wait(scene_rtt_x8_rc, 0, 0xFF208040u);
    run("rtt-x8-combiners", scene_rtt_x8_rc, 4, 0.0);
    CHECK((s_gpu[32 * W + 32] & 0x00FFFFFFu) == 0x00C08040u);
    combiner_program_wait(scene_rtt_a8_rc, 0, 0xFF208040u);
    run("rtt-a8-combiners", scene_rtt_a8_rc, 4, 0.0);
    CHECK((s_gpu[32 * W + 32] & 0x00FFFFFFu) == 0x004020C0u);
    combiner_program_wait(scene_self_read_rc, SELF_AT(16, 52), s_self_quarter[3]);
    run("self-read-combiners", scene_self_read_rc, 4, 0.02);
    CHECK(self_read_wrong(s_cpu) == 0);
    CHECK(self_read_wrong(s_gpu) == 0);
    run_texgen(s_texgen_combiners, COUNT(s_texgen_combiners), 1);
    combiner_program_wait(scene_cube_stage0, 16 * W + 16, 0xFFC02020u);
    run("cube-stage0", scene_cube_stage0, 4, 0.0);
    CHECK(cube_wrong(s_cpu, 1) == 0 && cube_wrong(s_gpu, 1) == 0);
    /* Drawn faces, alpha 0 in all of them: read without alpha, then with it. */
    combiner_program_wait(scene_cube_target_x8, 16 * W + 16, 0xFFC02020u);
    run("cube-target-x8", scene_cube_target_x8, 4, 0.0);
    CHECK(cube_wrong(s_cpu, 1) == 0 && cube_wrong(s_gpu, 1) == 0);
    combiner_program_wait(scene_cube_target_x8_1, 16 * W + 16, 0xFFC02020u);
    run("cube-target-x8-stage1", scene_cube_target_x8_1, 4, 0.0);
    CHECK(cube_wrong(s_cpu, 1) == 0 && cube_wrong(s_gpu, 1) == 0);
    run("cube-after-dropped", scene_cube_after_dropped, 4, 0.0);
    CHECK(cube_wrong(s_cpu, 1) == 0 && cube_wrong(s_gpu, 1) == 0);
    combiner_program_wait(scene_cube_crowd, 16 * W + 16, 0xFFC02020u);
    run("cube-crowd", scene_cube_crowd, 4, 0.0);
    CHECK(cube_wrong(s_cpu, 1) == 0 && cube_wrong(s_gpu, 1) == 0);
    cube_left_out();

    nv2a_d3d11_stats(&draws, &dropped, &programs);
    printf("RESULT d3d11 stats: %u draws, %u dropped, %u programs compiled\n",
           draws, dropped, programs);
    CHECK(dropped == 0 && programs >= 1);
    nv2a_d3d11_shutdown();

    if (!s_fail)
        printf("nv2a D3D11 back end matches the CPU executor: ok\n");
    return s_fail;
}
