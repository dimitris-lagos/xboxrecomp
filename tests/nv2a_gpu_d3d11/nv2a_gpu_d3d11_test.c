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
 *   - depth ordering (the nearer triangle drawn first must stay in front);
 *   - alpha blending over the clear colour.
 *
 * It also checks that the GPU path leaves guest memory alone and that the
 * flip hands the window the frame it rendered.
 *
 * Guest memory is a buffer addressed by the offsets the title would use (the
 * executor treats a DMA offset below the image as a plain address when the
 * image bounds are 0). Synthetic data only. */
#include "nv2a_gpu_scenes.h"
#include "nv2a_d3d11.h"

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

int main(void)
{
    g_xbox_mem_offset = xbox_GetMemoryOffset();
    uint32_t draws, dropped, programs;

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
    run("perspective", scene_perspective, 4, 0.01);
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
    run("blend", scene_blend, 4, 0.01);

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

    nv2a_d3d11_stats(&draws, &dropped, &programs);
    printf("RESULT d3d11 stats: %u draws, %u dropped, %u programs compiled\n",
           draws, dropped, programs);
    CHECK(dropped == 0 && programs >= 1);
    nv2a_d3d11_shutdown();

    if (!s_fail)
        printf("nv2a D3D11 back end matches the CPU executor: ok\n");
    return s_fail;
}
