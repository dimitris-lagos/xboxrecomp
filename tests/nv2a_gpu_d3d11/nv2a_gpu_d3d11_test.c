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
 * run of its own, as has the combiners' interpreter.
 *
 * Guest memory is a buffer addressed by the offsets the title would use (the
 * executor treats a DMA offset below the image as a plain address when the
 * image bounds are 0). Synthetic data only. */
#include "nv2a_gpu_scenes.h"
#include "nv2a_d3d11.h"
#include "tex_pack.h"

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
#define PACK_DIR "nv2a-gpu-d3d11-pack"
static void pack_write(void)
{
    static uint32_t px[128 * 128];
    static uint32_t level0[64 * 64];
    char name[48], path[128];
    BITMAPFILEHEADER fh;
    BITMAPINFOHEADER ih;
    FILE *f;
    uint32_t i;

    _putenv("RECOMP_TEX_PACK=" PACK_DIR);
    for (i = 0; i < 64 * 64; i++)
        level0[i] = PACK_COLOUR;
    for (i = 0; i < 128 * 128; i++)
        px[i] = i % 8 >= 2 && i % 8 < 6 ? 0xFFFFFFFFu : 0xFF000000u;
    tex_pack_name(name, sizeof name, 64, 64, 0x06, tex_pack_hash((uint8_t *)level0, sizeof level0,
                                                                 NULL, 0));
    memset(&fh, 0, sizeof fh);
    memset(&ih, 0, sizeof ih);
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof fh + sizeof ih;
    fh.bfSize = fh.bfOffBits + sizeof px;
    ih.biSize = sizeof ih;
    ih.biWidth = ih.biHeight = 128;
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    CreateDirectoryA(PACK_DIR, NULL);
    snprintf(path, sizeof path, PACK_DIR "/%s.png", name);   /* read by content, not by name */
    CHECK((f = fopen(path, "wb")) != NULL);
    if (f) {
        fwrite(&fh, sizeof fh, 1, f);
        fwrite(&ih, sizeof ih, 1, f);
        fwrite(px, sizeof px, 1, f);
        fclose(f);
    }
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

int main(int argc, char **argv)
{
    g_xbox_mem_offset = xbox_GetMemoryOffset();
    uint32_t draws, dropped, programs;

    const char *lod = getenv("RECOMP_NV2A_D3D11_TITLE_LOD");
    const int title_lod = lod && atoi(lod) > 0;

    if (argc > 1 && !strcmp(argv[1], "wide"))
        return cube_wide();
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
