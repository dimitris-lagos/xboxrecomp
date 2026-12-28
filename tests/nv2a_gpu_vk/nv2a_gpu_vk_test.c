/* The Vulkan back end against the CPU executor, image for image, with the
 * scenes of the D3D11 back end's test: what src/nv2a_vk/host makes of the
 * executor's draws is what the renderer needs. 77, skipped, where there is no
 * Vulkan 1.3 device. Synthetic data only. */
#include "nv2a_gpu_scenes.h"
/* The renderer's own interface; it names some types as the runtime's does. */
#undef NV2A_BACKEND_H
#define Nv2aTexture     VkrTexture
#define Nv2aRenderState VkrRenderState
#define Nv2aBackend     VkrBackend
#include "../../src/nv2a_vk/host/inc/nv2a_backend.h"
#undef Nv2aTexture
#undef Nv2aRenderState
#undef Nv2aBackend
#include "../../src/nv2a_vk/host/nv2a_vk_host.h"
#include "../../src/nv2a_vk/nv2a_vk_spirv.h"
#include "../../src/nv2a_vk/nv2a_vk_unroll.h"
#include "guest_dirty.h"

const Nv2aGpuBackend *nv2a_vk_backend(void);
uint32_t nv2a_vk_peek(uint32_t va, uint32_t bytes, uint8_t *out);
void nv2a_vk_wait(void);
void nv2a_vk_host_table(const VkrBackend *backend);

static const Nv2aGpuBackend *s_vk_backend;

static void run(const char *name, void (*scene)(void), int tol, double edge_share)
{
    nv2a_gpu_backend_register(NULL);
    fill_guest(0xFF00FF00u);
    scene();
    read_guest(s_cpu);

    nv2a_gpu_backend_register(s_vk_backend);
    fill_guest(0xFFFF00FFu);
    scene();
    memset(s_gpu, 0, sizeof s_gpu);
    nv2a_vk_peek(SURF_VA, sizeof s_gpu, (uint8_t *)s_gpu);    /* its surface over memory */
    m(0x0130, 0);                                /* FLIP_STALL: the next scene is a new frame */
    compare(name, tol, edge_share);
    nv2a_gpu_backend_register(NULL);
}

/* A row of texgen scenes, and that the mesh has its texture on both paths. */
static void run_texgen(const TexgenScene *t, int n)
{
    int i;

    for (i = 0; i < n; i++) {
        run(t[i].name, t[i].scene, 4, t[i].edge);
        CHECK(texgen_untextured(s_cpu) == 0);
        CHECK(texgen_untextured(s_gpu) == 0);
    }
}

/* control0 0: sky_draw() */
static uint32_t wbuffer_centre(uint32_t control0)
{
    nv2a_gpu_backend_register(s_vk_backend);
    fill_guest(0xFFFF00FFu);
    if (control0)
        wbuffer_draws(control0);
    else
        sky_draw();
    if (!nv2a_vk_peek(SURF_VA, sizeof s_gpu, (uint8_t *)s_gpu))
        return 0;
    return s_gpu[(H / 2) * W + W / 2] & 0x00FFFFFFu;
}

/* Pixels the title's CPU writes over a clear, frame after frame: the second time with the
 * value guest memory had before the clear, which shows only against the clear's own. */
static void pixels_over_a_clear(void)
{
    int i, right = 0;

    nv2a_gpu_backend_register(s_vk_backend);
    fill_guest(0xFF000000u);
    for (i = 0; i < 6; i++) {
        surface_setup();
        clear(0xFF204060u, 0xF3);
        put32(SURF_VA + 4 * (20 * W + 20), 0xFFFFFFFFu);
        clear(0xFF204060u, 0x03);       /* depths only: the surface is looked at again */
        ffp_setup();
        arrays(0, 0);
        quad(0, -0.9f, -0.1f, 0xFF00FF00u);
        draw(6, 0, 4);
        memset(s_gpu, 0, sizeof s_gpu);
        nv2a_vk_peek(SURF_VA, sizeof s_gpu, (uint8_t *)s_gpu);
        right += (s_gpu[20 * W + 20] & 0xFFFFFFu) == 0xFFFFFFu
              && (s_gpu[20 * W + 22] & 0xFFFFFFu) == 0x204060u;
        m(0x0130, 0);
    }
    nv2a_gpu_backend_register(NULL);
    printf("RESULT pixels over a clear: right in %d of 6 frames\n", right);
    CHECK(right >= 5);                  /* the second may miss it: nothing told it before */
}

/* The cube whose drawn faces have alpha 0, read with it: nothing is drawn. */
static void cube_left_out(void)
{
    nv2a_gpu_backend_register(NULL);
    scene_cube_target_a8();
    read_guest(s_cpu);
    nv2a_gpu_backend_register(s_vk_backend);
    scene_cube_target_a8();
    memset(s_gpu, 0, sizeof s_gpu);
    nv2a_vk_peek(SURF_VA, sizeof s_gpu, (uint8_t *)s_gpu);
    nv2a_gpu_backend_register(NULL);
    CHECK(cube_wrong(s_cpu, 0) == 0 && cube_wrong(s_gpu, 0) == 0);
}

/* What a flip hands the renderer. The title draws to an anti-aliased surface
 * 1280 wide, resolves it into a 640 wide framebuffer and swaps to that one;
 * `front` is the wide one. Shown with its pitch, the picture came out twice,
 * side by side, and was copied back to memory in every frame. */
static Nv2aPresent s_shown;
static void fake_clear(const Nv2aTarget *t, const VkrRenderState *r, const Nv2aRawClear *c)
{
    (void)t; (void)r; (void)c;
}
static void fake_flip(const Nv2aPresent *p) { s_shown = *p; }

static void flip_shows_the_framebuffer(void)
{
    static const VkrBackend fake = { .clear = fake_clear, .flip = fake_flip };
    static Nv2aRenderState rs;
    static Nv2aGpuClear c = { .x1 = 640, .y1 = 480 };
    Nv2aGpuSurface wide = { .color_va = 0x802C4000u, .pitch = 5120, .bytes_per_pixel = 4,
                            .width = 1280, .height = 480, .clip_w = 1280, .clip_h = 480,
                            .aa_sx = 2, .aa_sy = 1 };
    Nv2aGpuSurface fb = { .color_va = 0x8006C000u, .pitch = 2560, .bytes_per_pixel = 4,
                          .width = 640, .height = 480, .clip_w = 640, .clip_h = 480,
                          .aa_sx = 1, .aa_sy = 1 };

    nv2a_vk_host_table(&fake);
    s_vk_backend->clear(&wide, &rs, &c);
    s_vk_backend->clear(&fb, &rs, &c);
    wide.scanout_va = fb.color_va;
    s_vk_backend->flip(&wide);
    printf("RESULT flip: %08X pitch %u, aa %u\n", s_shown.va, s_shown.pitch, s_shown.aa_sy);
    CHECK(s_shown.va == fb.color_va && s_shown.pitch == 2560 && s_shown.aa_sy == 1);
    wide.scanout_va = 0x80198000u;              /* never drawn to */
    s_vk_backend->flip(&wide);
    CHECK(s_shown.va == 0x80198000u && s_shown.pitch == 2560 && s_shown.aa_sy == 1);
    wide.scanout_va = 0;                        /* no swap named one */
    s_vk_backend->flip(&wide);
    CHECK(s_shown.va == wide.color_va && s_shown.pitch == 5120);
}

/* The interpreter is still as the unroller knows it, in all three shaders: else the
 * programs would quietly be interpreted, which costs the card twice the time. */
static void programs_unroll(void)
{
    static const struct { const uint32_t *code; size_t words; } from[3] = {
        { nv2a_vk_prog_spv, sizeof nv2a_vk_prog_spv / 4 },
        { nv2a_vk_w_prog_spv, sizeof nv2a_vk_w_prog_spv / 4 },
        { nv2a_vk_x_prog_spv, sizeof nv2a_vk_x_prog_spv / 4 },
    };
    static const uint32_t ins[136][4] = { { 0, 1, 2, 3 } };
    size_t one = 0, all = 0;
    int i;

    for (i = 0; i < 3; i++) {
        uint32_t *a = nv2a_vk_unroll(from[i].code, from[i].words, ins, 1, &one);
        uint32_t *b = nv2a_vk_unroll(from[i].code, from[i].words, ins, 136, &all);

        CHECK(a != NULL && b != NULL);
        CHECK(one < from[i].words && all > from[i].words);
        free(a);
        free(b);
        CHECK(nv2a_vk_unroll(from[i].code, from[i].words, ins, 0, &one) == NULL);
    }
    CHECK(nv2a_vk_unroll(nv2a_vk_fixed_spv, sizeof nv2a_vk_fixed_spv / 4, ins, 1, &one) == NULL);
}

int main(void)
{
    uint32_t zb, wb;
    int i;

    g_xbox_mem_offset = xbox_GetMemoryOffset();
    guest_dirty_init(s_mem, sizeof s_mem, NULL, 0);     /* RECOMP_GUEST_DIRTY=0: not */
    if (!nv2a_vk_install_from_env()) {
        printf("skip: no Vulkan 1.3 device\n");
        return 77;
    }
    s_vk_backend = nv2a_vk_backend();
    CHECK(s_vk_backend != NULL);
    programs_unroll();

    run("clear", scene_clear, 0, 0.0);
    run("clear-channels", scene_clear_channels, 4, 0.01);
    run("vertex-program", scene_program, 4, 0.01);
    run("program-starts", scene_program_starts, 4, 0.01);
    run("immediate", scene_immediate, 4, 0.01);
    run("fixed-function", scene_ffp, 4, 0.01);
    run("ffp-lit", scene_ffp_lit, 4, 0.01);
    for (i = 0; i < 40; i++) {                  /* long enough for the pages to be kept again */
        run("rewritten-arrays", scene_rewritten_arrays, 4, 0.01);
        CHECK((s_gpu[12 * W + 12] & 0x00FFFFFFu) == 0x00FF0000u);
    }
    run("texture-swz", scene_texture, 4, 0.01);
    run_texgen(s_texgen_plain, COUNT(s_texgen_plain));
    run("perspective", scene_perspective, 4, 0.01);
    /* The rectangle whose alpha is 0 in the surface: filled when the surface is
     * read without alpha, the frame's own colour when read with it. */
    run("rtt-x8", scene_rtt_x8, 4, 0.0);
    CHECK((s_gpu[32 * W + 32] & 0x00FFFFFFu) == 0x00C08040u);
    run("rtt-a8", scene_rtt_a8, 4, 0.0);
    CHECK((s_gpu[32 * W + 32] & 0x00FFFFFFu) == 0x004020C0u);
    run("self-read", scene_self_read, 4, 0.02);
    printf("RESULT self-read: wrong pixels %u CPU, %u Vulkan\n", self_read_wrong(s_cpu),
           self_read_wrong(s_gpu));
    CHECK(self_read_wrong(s_cpu) == 0);
    CHECK(self_read_wrong(s_gpu) == 0);
    run("depth", scene_depth, 4, 0.01);
    CHECK((s_gpu[32 * W + 32] & 0x00FFFFFFu) == 0x00FF0000u);
    zb = wbuffer_centre(0x00100001u);
    wb = wbuffer_centre(0x00110001u);
    printf("RESULT w-buffer: centre %06X with z, %06X with w\n", zb, wb);
    CHECK(zb == 0x00FF0000u);
    CHECK(wb == 0x000000FFu);
    CHECK(wbuffer_centre(0) == 0x00FF0000u);
    run("blend", scene_blend, 4, 0.01);
    run("view-inside", scene_view_inside, 0, 0.0);
    printf("RESULT view-inside: wrong pixels %u CPU, %u Vulkan\n",
           view_inside_wrong(s_cpu), view_inside_wrong(s_gpu));
    CHECK(view_inside_wrong(s_cpu) == 0);
    CHECK(view_inside_wrong(s_gpu) == 0);
    pixels_over_a_clear();
    /* Through the combiners, the last scenes: once sent, they stay on. */
    run("self-read-combiners", scene_self_read_rc, 4, 0.02);
    CHECK(self_read_wrong(s_cpu) == 0);
    CHECK(self_read_wrong(s_gpu) == 0);
    run_texgen(s_texgen_combiners, COUNT(s_texgen_combiners));
    run("cube-stage0", scene_cube_stage0, 4, 0.0);
    CHECK(cube_wrong(s_cpu, 1) == 0 && cube_wrong(s_gpu, 1) == 0);
    run("cube-target-x8", scene_cube_target_x8, 4, 0.0);
    CHECK(cube_wrong(s_cpu, 1) == 0 && cube_wrong(s_gpu, 1) == 0);
    run("cube-target-x8-stage1", scene_cube_target_x8_1, 4, 0.0);
    CHECK(cube_wrong(s_cpu, 1) == 0 && cube_wrong(s_gpu, 1) == 0);
    cube_left_out();
    nv2a_vk_wait();
    flip_shows_the_framebuffer();

    if (!s_fail)
        printf("nv2a Vulkan back end matches the CPU executor: ok\n");
    fflush(stdout);
    return s_fail;
}
