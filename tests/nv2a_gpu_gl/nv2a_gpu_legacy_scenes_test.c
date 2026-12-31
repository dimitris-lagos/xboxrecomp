/* The OpenGL or the Direct3D 9 back end against the CPU executor, image for
 * image, with the scenes of the D3D11 back end's test: what a title sends,
 * through the executor, to the back end. Built once for each: SCENES_D3D9, else
 * OpenGL. 77, skipped, where the driver cannot run it. Synthetic data only. */
#include "nv2a_gpu_scenes.h"
#include "guest_dirty.h"
#include "test_menu.h"
#include "platform/recomp_settings.h"
#if defined(SCENES_D3D9)
#include "nv2a_d3d9.h"
#define BACKEND()  nv2a_d3d9_backend()
#define READ(out)  nv2a_d3d9_read_surface(SURF_VA, 0, 0, W, H, out)
#define SEE(out)   nv2a_d3d9_read_present(out, W, H)
#define WINDOW(w)  nv2a_d3d9_set_window(w)
#else
#include "nv2a_gl.h"
#define BACKEND()  nv2a_gl_backend()
#define READ(out)  nv2a_gl_read_surface(SURF_VA, 0, 0, W, H, out)
#define SEE(out)   nv2a_gl_read_present(out, W, H)
#define WINDOW(w)  nv2a_gl_set_window(w)
#endif

/* The rest of the runtime the OpenGL back end reaches. */
uintptr_t xbox_GuestHostAddress(uint32_t va) { return (uintptr_t)s_mem + va; }
int xbox_HostClockUsesTick(void) { return 0; }

static void run(const char *name, void (*scene)(void), int tol, double edge_share)
{
    nv2a_gpu_backend_register(NULL);
    fill_guest(0xFF00FF00u);
    scene();
    read_guest(s_cpu);

    nv2a_gpu_backend_register(BACKEND());
    fill_guest(0xFFFF00FFu);
    scene();
    memset(s_gpu, 0, sizeof s_gpu);
    if (READ(s_gpu)) {
        printf("FAIL %s: no target for the surface\n", name);
        s_fail = 1;
    }
    m(0x0130, 0);                                /* FLIP_STALL: the next scene is a new frame */
    compare(name, tol, edge_share);
    nv2a_gpu_backend_register(NULL);
}

/* What the window gets at a flip, with the settings menu and without. */
static void present(const char *what, uint32_t right)
{
    static uint32_t px[W * H];
    int i, wrong = 0;

    surface_setup();
    clear(0xFF204060u, 0xF3);
    memset(px, 0, sizeof px);
    SEE(px);
    m(0x0130, 0);
    if (right) {
        wrong = test_menu_wrong(px, W, H, 0xFF204060u, right, 1);
    } else {
        for (i = 0; i < W * H; i++)
            wrong += ((px[i] ^ 0xFF204060u) & 0xFFFFFFu) != 0;
    }
    printf("RESULT %s: %d pixels wrong, menu asked for %dx%d\n", what, wrong, g_test_menu_client_w,
           g_test_menu_client_h);
    CHECK(wrong == 0);
    CHECK(g_test_menu_client_w == W && g_test_menu_client_h == H);
}

/* The window and the menu stay for the scenes after: they show that a present
 * with it leaves the back end's state as it was. */
static void window_and_menu(void)
{
    HWND w = CreateWindowExA(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, "STATIC", "nv2a-legacy-scenes", WS_POPUP, 0, 0,
                             W, H, NULL, NULL, GetModuleHandleA(NULL), NULL);

    CHECK(w != NULL);
    nv2a_gpu_backend_register(BACKEND());
    WINDOW(w);
    m(0x0130, 0);                                /* taken over at a flip */
    present("window", 0);
    g_test_menu_on = 1;
    test_menu_paint(0xFF102030u);
    present("menu", 0xFF102030u);
    test_menu_paint(0x40004000u);                /* another picture, green at a quarter */
    present("menu, painted again", 0x40004000u);
    g_test_menu_on = 0;
    present("menu closed", 0);
    _putenv_s("RECOMP_NV2A_GL_VSYNC", "0");
    recomp_settings_changed();
    g_test_menu_on = 1;
    present("menu, settings changed", 0x40004000u);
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

#if !defined(SCENES_D3D9)
/* A 32x32x2 A8R8G8B8 volume, two pages of memory with the slices interleaved,
 * drawn whole with r from the stage's texture matrix. The CPU executor reads
 * the first slice only, so the colours are checked, not compared. A back end
 * that cannot take a volume whole shows the first slice throughout. */
static void volume_slice(uint32_t z, uint32_t y0, uint32_t argb)
{
    uint32_t x, y;
    for (y = y0; y < 32; y++)
        for (x = 0; x < 32; x++)
            put32(TEX_VA + 4 * xbox_swizzle_offset_3d(x, y, z, 32, 32, 2), argb);
}

static void volume_draw(float r, uint32_t address_r)
{
    const float T[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, r, 0, 0, 0, 1 };
    uint32_t i;

    surface_setup();
    clear(0xFF202020u, 0xF3);
    ffp_setup();
    m(0x1B00, TEX_VA);
    m(0x1B04, (1u << 28) | (5u << 24) | (5u << 20) | (1u << 16) | (0x06u << 8) | (3u << 4) | 8u);
    m(0x1B08, 3u | (3u << 8) | (address_r << 16));
    m(0x1B0C, 0x40000000u);
    m(0x1B14, (2u << 16) | (2u << 24));                     /* linear MIN/MAG */
    for (i = 0; i < 16; i++)
        mf(0x06C0 + 4 * i, T[i]);
    m(0x0420, 1);
    vertex(0, -0.75f,  0.75f, 0.5f, 0xFFFFFFFFu, 0, 0);
    vertex(1,  0.75f,  0.75f, 0.5f, 0xFFFFFFFFu, 1, 0);
    vertex(2,  0.75f, -0.75f, 0.5f, 0xFFFFFFFFu, 1, 1);
    vertex(3, -0.75f, -0.75f, 0.5f, 0xFFFFFFFFu, 0, 1);
    arrays(0, 1);
    combiner_modulate(0, 2);                                /* PROJECT3D */
    draw(8, 0, 4);
    m(0x1E60, 0);
    m(0x1E70, 0);
    m(0x0420, 0);
    m(0x1B0C, 0);
    m(0x1B00, 0);
}

static void run_volume(void)
{
    static const struct { const char *what; float r; uint32_t address_r, top, bottom; } k[] = {
        { "first slice", 0.25f, 3, 0xFF2040C0u, 0xFF2040C0u },
        { "second slice", 0.75f, 3, 0xFFE0A020u, 0xFFE0A020u },
        { "r = 0, clamped", 0.0f, 3, 0xFF2040C0u, 0xFF2040C0u },
        { "r = 0, wrapped", 0.0f, 1, 0xFF807070u, 0xFF807070u },
        { "second slice, its second half rewritten", 0.75f, 3, 0xFFE0A020u, 0xFF10E010u },
        { "first slice after that", 0.25f, 3, 0xFF2040C0u, 0xFF2040C0u },
    };
    Nv2aGlPaths card;
    uint32_t i, j, sh;

    nv2a_gl_paths(&card);
    nv2a_gpu_backend_register(BACKEND());
    volume_slice(0, 0, 0xFF2040C0u);
    volume_slice(1, 0, 0xFFE0A020u);
    for (i = 0; i < COUNT(k); i++) {
        if (i == 4)                             /* in the second page alone */
            volume_slice(1, 16, 0xFF10E010u);
        volume_draw(k[i].r, k[i].address_r);
        memset(s_gpu, 0, sizeof s_gpu);
        CHECK(READ(s_gpu) == 0);
        for (j = 0; j < 2; j++) {
            const uint32_t got = s_gpu[(j ? 48 : 16) * W + 32];
            const uint32_t want = !card.volumes ? 0xFF2040C0u : j ? k[i].bottom : k[i].top;
            int off = 0;
            for (sh = 0; sh < 24; sh += 8) {
                const int a = (int)(got >> sh & 0xFF), b = (int)(want >> sh & 0xFF);
                off |= a - b > 2 || b - a > 2;
            }
            if (off) {
                printf("FAIL volume, %s: 0x%08X, expected 0x%08X\n", k[i].what, got, want);
                s_fail = 1;
            }
        }
        m(0x0130, 0);
    }
    printf("RESULT volume: %d looks, %s\n", COUNT(k), card.volumes ? "two slices" : "the first slice only");
    nv2a_gpu_backend_register(NULL);
}
#endif

/* A driver without what the back end needs draws nothing at all. */
static int runs(void)
{
#if defined(SCENES_D3D9)
    if (nv2a_d3d9_init(NULL))
        return 0;
#endif
    nv2a_gpu_backend_register(BACKEND());
    scene_clear();
    nv2a_gpu_backend_register(NULL);
    return READ(s_gpu) == 0;
}

int main(void)
{
    g_xbox_mem_offset = xbox_GetMemoryOffset();
    guest_dirty_init(s_mem, sizeof s_mem, NULL, 0);
    if (!runs()) {
        printf("skip: no driver for this back end\n");
        return 77;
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
    run_texgen(s_texgen_plain, COUNT(s_texgen_plain));
    window_and_menu();
    run("fixed-function, menu on", scene_ffp, 4, 0.01);
    run("perspective", scene_perspective, 4, 0.01);
    run("rtt-a8", scene_rtt_a8, 4, 0.0);
    run("depth", scene_depth, 4, 0.01);
    run("blend", scene_blend, 4, 0.01);
    run("view-inside", scene_view_inside, 0, 0.0);
    run("strip-culled", scene_strip_culled, 4, 0.02);
    run("behind-eye", scene_behind_eye, 4, 0.02);
    run("close-wall", scene_close_wall, 4, 0.02);
    /* Through the combiners, last: once sent, they stay on. */
    run("fog-final-off", scene_fog_final_off, 4, 0.01);
    run("fog-final-on", scene_fog_final_on, 4, 0.01);
    run("fog-inverted", scene_fog_inverted, 4, 0.01);
    run("stencil-sum", scene_stencil_sum, 4, 0.01);
    run_texgen(s_texgen_combiners, COUNT(s_texgen_combiners));
    run("cube-stage0", scene_cube_stage0, 4, 0.01);
#if !defined(SCENES_D3D9)
    run_volume();
#endif

    if (!s_fail)
        printf("the back end matches the CPU executor: ok\n");
    fflush(stdout);
    return s_fail;
}
