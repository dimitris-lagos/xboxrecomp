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
#include "../../src/nv2a_vk/nv2a_vk_vsh.h"
#include "guest_dirty.h"
#include "platform/recomp_settings.h"
#include "test_menu.h"

const Nv2aGpuBackend *nv2a_vk_backend(void);
uint32_t nv2a_vk_peek(uint32_t va, uint32_t bytes, uint8_t *out);
void nv2a_vk_wait(void);
void nv2a_vk_host_table(const VkrBackend *backend);
/* Of headers that need Vulkan's: nv2a_vk_present.h, nv2a_vk.h. */
void nv2a_vk_present_watch(void (*fn)(const uint32_t *px, uint32_t w, uint32_t h), unsigned every);
int nv2a_vk_present_vsync_is(void);
int nv2a_vk_present_smooth_is(void);
int nv2a_vk_scale_is(void);
void nv2a_vk_upscaler(int which);
void nv2a_vk_upscale_percent(int percent);
uint8_t *nv2a_vk_read_scaled(uint32_t va, uint32_t *w, uint32_t *h, uint32_t *bytes,
                             uint32_t *scale);
int nv2a_vk_anisotropy_is(void);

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

/* A polygon offset in a z-buffer and in a w-buffer. The last three are more than a
 * sixteenth of the depth, as those of a shadow on the road near the eye are. */
static void decals(void)
{
    static const struct { float behind, factor, units; uint32_t want; } c[] = {
        {     0.0f,  0.0f,      0.0f, 0x00FF0000u },
        {     0.0f, -0.1f,   -100.0f, 0x000000FFu },
        {    50.0f, -0.1f,   -100.0f, 0x000000FFu },
        {   150.0f, -0.1f,   -100.0f, 0x00FF0000u },
        {   250.0f, -0.3f,   -300.0f, 0x000000FFu },
        {   350.0f, -0.3f,   -300.0f, 0x00FF0000u },
        {  6000.0f,  0.0f,  -7000.0f, 0x000000FFu },
        {  8000.0f,  0.0f,  -7000.0f, 0x00FF0000u },
        { 50000.0f,  0.0f, -200000.0f, 0x000000FFu },
    };
    int i, w;

    for (w = 0; w < 2; w++)
        for (i = 0; i < (int)(sizeof c / sizeof c[0]); i++) {
            uint32_t got = 0;

            nv2a_gpu_backend_register(s_vk_backend);
            fill_guest(0xFFFF00FFu);
            decal_draws(w ? 0x00110001u : 0x00100001u, c[i].behind, c[i].factor, c[i].units);
            if (nv2a_vk_peek(SURF_VA, sizeof s_gpu, (uint8_t *)s_gpu))
                got = s_gpu[(H / 2) * W + W / 2] & 0x00FFFFFFu;
            printf("RESULT decal (%c-buffer): %g behind, offset %g: %06X\n", w ? 'w' : 'z',
                   c[i].behind, c[i].units, got);
            CHECK(got == c[i].want);
        }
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

/* ---- settings changed while it runs, and the settings menu ---- */

static void live_set(const char *name, const char *value)
{
    _putenv_s(name, value);
    recomp_settings_changed();
}

/* The title's surface: guest memory, and over it what was drawn and not stored. */
static void surface_now(uint32_t *out)
{
    read_guest(out);
    nv2a_vk_peek(SURF_VA, W * H * 4, (uint8_t *)out);
}

/* A surface the title does not draw again keeps its picture through a change of
 * the internal resolution or of its anti-aliasing, and what is drawn afterwards
 * is right. */
static void live_scale(const char *setting, const char *value, int scale)
{
    static uint32_t before[W * H];
    char name[64];
    int i, moved = 0;

    nv2a_gpu_backend_register(s_vk_backend);
    fill_guest(0xFFFF00FFu);
    scene_ffp();
    surface_now(before);
    live_set(setting, value);
    m(0x0130, 0);
    CHECK(nv2a_vk_scale_is() == scale);
    surface_now(s_gpu);
    for (i = 0; i < W * H; i++)
        moved += ((before[i] ^ s_gpu[i]) & 0xFFFFFFu) != 0;
    printf("RESULT live %s %s: scale %d, %d of %d pixels moved\n", setting, value, nv2a_vk_scale_is(),
           moved, W * H);
    CHECK(moved == 0);
    nv2a_gpu_backend_register(NULL);
    snprintf(name, sizeof name, "fixed-function at %s", value);
    run(name, scene_ffp, 4, 0.06);
    snprintf(name, sizeof name, "texture-swz at %s", value);
    run(name, scene_texture, 4, 0.06);
}

/* A texture that starts inside a surface, on no even texel: at a scale that is not whole its
 * texels have other pixels than the surface's there. */
static void scene_rtt_part(void)
{
    enum { AT_X = 3, AT_Y = 5, PART_W = 31, PART_H = 27 };
    int i;

    surface_setup();
    memset(s_mem + RTT_VA, 0x55, (size_t)PITCH * H);
    m(0x0210, RTT_VA);
    clear(0xFF208040u, 0xF0);
    for (i = 0; i < 12; i++) {                  /* steps of one pixel each way */
        m(0x0200, (uint32_t)(5 + i) | (uint32_t)(W - 5 - i) << 16);
        m(0x0204, (uint32_t)(7 + i) | 1u << 16);
        clear(0xFF000000u | (uint32_t)(20 * i + 10) << (i % 3 * 8), 0xF0);
    }
    m(0x0200, (uint32_t)W << 16);
    m(0x0204, (uint32_t)H << 16);
    m(0x0210, SURF_VA);
    clear(0xFF4020C0u, 0xF3);
    ffp_setup();
    m(0x1B00, RTT_VA + AT_Y * PITCH + AT_X * 4);
    m(0x1B04, (0x1Eu << 8) | (1u << 16) | (2u << 4) | 8u);
    m(0x1B08, 3u | (3u << 8) | (3u << 16));
    m(0x1B0C, 0x40000000u);
    m(0x1B10, (uint32_t)PITCH << 16);
    m(0x1B14, (1u << 16) | (1u << 24));
    m(0x1B1C, ((uint32_t)PART_W << 16) | PART_H);
    vertex(0, -1.0f,  1.0f, 0.5f, 0xFFFFFFFFu, 0, 0);
    vertex(1,  3.0f,  1.0f, 0.5f, 0xFFFFFFFFu, 2.0f * W, 0);
    vertex(2, -1.0f, -3.0f, 0.5f, 0xFFFFFFFFu, 0, 2.0f * H);
    arrays(0, 1);
    draw(5, 0, 3);
    m(0x1B0C, 0);
    m(0x1B00, 0);
}

/* At a percentage of a window's 1440 lines: surfaces of `k` sixteenths, whose scenes, copies
 * and readbacks are those of the CPU but for edges. `cubes`: those scenes, after which the
 * others' state is not theirs any more. */
static void at_percent(int percent, uint32_t k, int cubes)
{
    static const struct { const char *name; void (*scene)(void); double edge; int cube; } of[] = {
        { "clear", scene_clear, 0.0 },
        { "clear-channels", scene_clear_channels, 0.01 },
        { "vertex-program", scene_program, 0.06 },
        { "immediate", scene_immediate, 0.06 },
        { "fixed-function", scene_ffp, 0.06 },
        { "texture-swz", scene_texture, 0.08 },
        { "rtt-x8", scene_rtt_x8, 0.06 },
        { "rtt-a8", scene_rtt_a8, 0.06 },
        { "rtt-part", scene_rtt_part, 0.02 },
        { "self-read", scene_self_read, 0.08 },
        { "cube-stage0", scene_cube_stage0, 0.06, 1 },
        { "cube-target-x8", scene_cube_target_x8, 0.06, 1 },
    };
    char name[64];
    uint32_t w = 0, h = 0, bytes = 0, scale = 0;
    uint8_t *px;
    int i;

    _putenv_s("RECOMP_NV2A_VK_UPSCALE_OUT", "1920x1440");
    nv2a_vk_upscaler(2);                        /* "plain": no SDK */
    nv2a_vk_upscale_percent(percent);
    nv2a_gpu_backend_register(s_vk_backend);
    for (i = 0; i < 34; i++) {                  /* until the window has kept its size */
        scene_clear();
        m(0x0130, 0);
    }
    scene_clear();
    px = nv2a_vk_read_scaled(SURF_VA, &w, &h, &bytes, &scale);
    printf("RESULT %d%%: %u sixteenths, a surface of %ux%u\n", percent, scale, w, h);
    CHECK(px && scale == k && w == W * k / 16 && h == H * k / 16);
    free(px);
    m(0x0130, 0);           /* run() writes the bound surface's memory: not in the same frame */
    for (i = 0; i < COUNT(of); i++) {
        if (of[i].cube != cubes)
            continue;
        snprintf(name, sizeof name, "%s at %d%%", of[i].name, percent);
        run(name, of[i].scene, 4, of[i].edge);
    }
    nv2a_vk_upscaler(0);
    nv2a_vk_upscale_percent(0);
    _putenv_s("RECOMP_NV2A_VK_UPSCALE_OUT", "");
    nv2a_gpu_backend_register(s_vk_backend);
    m(0x0130, 0);
    nv2a_gpu_backend_register(NULL);
    if (!cubes)
        run("fixed-function, as before", scene_ffp, 4, 0.01);
}

/* The window is 4:3 as the screen: the surface's 64 rows of 480 are its first 32. */
#define WIN_W 320
#define WIN_H 240
#define WIN_ROWS 30                     /* the last one is filtered with what is below */
#define WIN_UNDER 0xFF204060u
static uint32_t s_win[WIN_W * WIN_H];
static SRWLOCK s_win_lock = SRWLOCK_INIT;

static void window_got(const uint32_t *px, uint32_t w, uint32_t h)
{
    AcquireSRWLockExclusive(&s_win_lock);
    if (w == WIN_W && h == WIN_H)
        memcpy(s_win, px, sizeof s_win);
    ReleaseSRWLockExclusive(&s_win_lock);
}

/* Until the window shows it: another thread presents. */
static void window_shows(const char *what, uint32_t right)
{
    static uint32_t px[WIN_W * WIN_H];
    int i, wrong = -1, tries;

    for (tries = 0; tries < 300 && wrong; tries++) {
        AcquireSRWLockExclusive(&s_win_lock);
        memcpy(px, s_win, sizeof px);
        ReleaseSRWLockExclusive(&s_win_lock);
        for (i = wrong = 0; i < WIN_W * WIN_ROWS; i++)
            wrong += ((px[i] ^ WIN_UNDER) & 0xFFFFFFu) != 0;
        if (right && wrong)             /* else no menu is there at all */
            wrong = tries < 299 ? test_menu_wrong_quiet(px, WIN_W, WIN_ROWS, WIN_UNDER, right, 1)
                                : test_menu_wrong(px, WIN_W, WIN_ROWS, WIN_UNDER, right, 1);
        else if (right)
            wrong = WIN_W * WIN_ROWS;
        if (wrong)
            Sleep(10);
    }
    printf("RESULT %s: %d pixels wrong, menu asked for %dx%d\n", what, wrong, g_test_menu_client_w,
           g_test_menu_client_h);
    CHECK(wrong == 0);
}

static void window_frame(void)
{
    surface_setup();
    clear(WIN_UNDER, 0xF3);
    m(0x0130, 0);
}

static void window_and_menu(void)
{
    HWND w = CreateWindowExA(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, "STATIC", "nv2a-gpu-vk", WS_POPUP, 0, 0,
                             WIN_W, WIN_H, NULL, NULL, GetModuleHandleA(NULL), NULL);
    int i;

    CHECK(w != NULL);
    nv2a_vk_present_watch(window_got, 1);
    nv2a_gpu_backend_register(s_vk_backend);
    nv2a_vk_set_window(w);
    /* It opens on a thread of its own: beside a busy compiler that took over 3 s. */
    for (i = 0; i < 3000 && !s_win[0]; i++) {
        window_frame();
        Sleep(10);
    }
    printf("the window's first picture came after %d frames\n", i);
    window_shows("window", 0);
    test_menu_paint(0xFF102030u);
    g_test_menu_on = 1;
    window_frame();
    window_shows("menu", 0xFF102030u);
    CHECK(g_test_menu_client_w == WIN_W && g_test_menu_client_h == WIN_H);
    test_menu_paint(0x40004000u);               /* green at a quarter, and no picture from the title */
    window_shows("menu, painted again", 0x40004000u);
    live_set("RECOMP_NV2A_D3D11_VSYNC", "0");
    window_frame();
    window_shows("menu, no vsync", 0x40004000u);
    CHECK(nv2a_vk_present_vsync_is() == 3);
    live_set("RECOMP_PRESENT_SMOOTHING", "fxaa");
    live_set("RECOMP_NV2A_D3D11_ANISO", "8");
    window_frame();
    window_shows("menu, smoothing", 0x40004000u);
    CHECK(nv2a_vk_present_smooth_is() == 1 && nv2a_vk_anisotropy_is() == 8);
    g_test_menu_on = 0;
    window_shows("menu closed", 0);
    nv2a_gpu_backend_register(NULL);
    run("fixed-function after the menu", scene_ffp, 4, 0.06);
}

/* own.vert is still as nv2a_vk_vsh.c knows it: else the programs would quietly be
 * interpreted, which costs the card twice the time. */
static void programs_of_their_own(void)
{
    static const struct { const uint32_t *code; size_t words; } from[2] = {
        { nv2a_vk_own_spv, sizeof nv2a_vk_own_spv / 4 },
        { nv2a_vk_w_own_spv, sizeof nv2a_vk_w_own_spv / 4 },
    };
    static const uint8_t how[16];
    static const uint32_t mov[4] = { 0, 0x0020001B, 0x0836106C, 0x2070F801 };   /* oPos = v0 */
    uint32_t ins[1][4];
    size_t words = 0;
    int i;

    memcpy(ins[0], mov, sizeof mov);
    for (i = 0; i < 2; i++) {
        uint32_t *a = nv2a_vk_vsh(ins, 1, how, from[i].code, from[i].words, &words);

        CHECK(a != NULL && words > 0);
        free(a);
    }
}

/* Memory the GPU drew into, taken by the title for something else, with no word to the back
 * end but the writes. REUSED: a part read back stores the old surface, and none of it may
 * land on the title's bytes, also where they are what memory held before. UNDER_NEWER: the
 * old surface under a newer one, which must not take the title's bytes for the old one's.
 * SAME_AGAIN: the title puts back what was there before the drawing, byte for byte, and
 * nothing is read back; SAME_SHAPE: and uses it in the drawn surface's own shape. */
enum { REUSED, UNDER_NEWER, SAME_AGAIN, SAME_SHAPE };
#define INNER_VA (RTT_VA + 0x1000u)             /* rows 16 to 47 of the one at RTT_VA */
static int s_reuse_case;

static uint32_t title_word(uint32_t i)
{
    return s_reuse_case == REUSED && i % 4 == 0 ? 0 : 0xFF000000u | i * 0x010307u;
}

static void target(uint32_t va, uint32_t h, uint32_t argb)
{
    /* Drawn, not cleared: a clear may go to memory as well (surface_fill_guest). */
    m(0x0204, h << 16);
    m(0x0210, va);
    ffp_setup();
    m(0x1B0C, 0);
    vertex(0, -1.0f,  1.0f, 0.5f, argb, 0, 0);
    vertex(1,  3.0f,  1.0f, 0.5f, argb, 0, 0);
    vertex(2, -1.0f, -3.0f, 0.5f, argb, 0, 0);
    arrays(0, 0);
    draw(5, 0, 3);
}

static void scene_reused(void)
{
    uint32_t at = s_reuse_case == UNDER_NEWER ? INNER_VA : RTT_VA;
    uint32_t h = s_reuse_case == UNDER_NEWER ? 32 : H, i;

    surface_setup();
    if (s_reuse_case >= SAME_AGAIN)
        for (i = 0; i < W * H; i++)
            put32(RTT_VA + 4 * i, title_word(i));
    else
        memset(s_mem + RTT_VA, 0, (size_t)PITCH * H);
    if (s_reuse_case == SAME_AGAIN) {           /* in strips of another pitch */
        m(0x020C, (2 * PITCH) | (2 * PITCH) << 16);
        m(0x0200, (2 * W) << 16);
        target(RTT_VA, H / 4, 0xFF208040u);
        target(RTT_VA + PITCH * H / 2, H / 4, 0xFF802040u);
        surface_setup();
    } else {
        target(RTT_VA, H, 0xFF208040u);
    }
    if (s_reuse_case == UNDER_NEWER)
        target(INNER_VA, 32, 0xFFC02080u);
    target(SURF_VA, H, 0xFF4020C0u);
    m(0x0130, 0);                               /* a later frame */
    for (i = 0; i < W * H; i++)
        put32(RTT_VA + 4 * i, title_word(i));
    if (nv2a_gpu_backend_current() && s_reuse_case < SAME_AGAIN)
        s_vk_backend->store(RTT_VA, 0x1000);
    ffp_setup();
    m(0x1B00, at);
    m(0x1B04, (0x1Eu << 8) | (1u << 16) | (2u << 4) | 8u);
    m(0x1B08, 3u | (3u << 8) | (3u << 16));
    m(0x1B0C, 0x40000000u);
    m(0x1B10, (uint32_t)PITCH << 16);
    m(0x1B14, (1u << 16) | (1u << 24));
    m(0x1B1C, ((uint32_t)W << 16) | h);
    vertex(0, -1.0f,  1.0f, 0.5f, 0xFFFFFFFFu, 0, 0);
    vertex(1,  3.0f,  1.0f, 0.5f, 0xFFFFFFFFu, 2.0f * W, 0);
    vertex(2, -1.0f, -3.0f, 0.5f, 0xFFFFFFFFu, 0, 2.0f * H);
    arrays(0, 1);
    draw(5, 0, 3);
    m(0x1B0C, 0);
    m(0x1B00, 0);
}

static void reused_memory(void)
{
    static const char *const names[] = { "reused-memory", "reused-memory-under-newer",
                                         "reused-memory-same-bytes", "reused-memory-same-shape" };
    uint32_t i, bad;

    for (s_reuse_case = REUSED; s_reuse_case <= SAME_SHAPE; s_reuse_case++) {
        nv2a_gpu_backend_register(s_vk_backend);
        for (i = 0; i < 256; i++)               /* pages written this often are not watched */
            m(0x0130, 0);                       /* (guest_writes.c): let them cool */
        if (s_reuse_case >= SAME_AGAIN && !guest_dirty_size())
            break;                              /* only the writes tell, and no one counts them */
        run(names[s_reuse_case], scene_reused, 4, 0.0);
        for (bad = i = 0; i < W * H; i++)
            bad += memcmp(s_mem + RTT_VA + 4 * i, &(uint32_t){ title_word(i) }, 4) != 0;
        printf("RESULT reused memory: %u of the title's words overwritten\n", bad);
        CHECK(bad == 0);
    }

    /* What was the GPU's still gets there: all but the page the title wrote to, and over it
     * the newer surface. */
    nv2a_gpu_backend_register(s_vk_backend);
    surface_setup();
    memset(s_mem + RTT_VA, 0, (size_t)PITCH * H);
    target(RTT_VA, H, 0xFF208040u);
    target(INNER_VA, 32, 0xFFC02080u);
    target(SURF_VA, H, 0xFF4020C0u);
    memset(s_mem + RTT_VA + 0x3000, 0x55, 0x1000);
    s_vk_backend->store(RTT_VA, 0x1000);
    s_vk_backend->store(INNER_VA, 0x2000);
    for (bad = i = 0; i < W * H; i++) {
        uint32_t page = i / 1024, want = page == 0 ? 0xFF208040u : page == 3 ? 0x55555555u : 0xFFC02080u;

        bad += memcmp(s_mem + RTT_VA + 4 * i, &want, 4) != 0;
    }
    printf("RESULT stored under a newer surface: %u wrong\n", bad);
    CHECK(bad == 0);
    m(0x0130, 0);

    /* A writer that stops right before the drawn surface leaves it the card's. */
    surface_setup();
    memset(s_mem + RTT_VA - 0x8000, 0, 0x8000 + (size_t)PITCH * H);
    target(RTT_VA, H, 0xFF208040u);
    target(SURF_VA, H, 0xFF4020C0u);
    for (i = 0; i < 0x8000; i += 4)
        put32(RTT_VA - 0x8000 + i, 0x55555555u);
    s_vk_backend->store(RTT_VA, PITCH * H);
    for (bad = i = 0; i < W * H; i++)
        bad += memcmp(s_mem + RTT_VA + 4 * i, &(uint32_t){ 0xFF208040u }, 4) != 0;
    printf("RESULT stored after a writer next to it: %u wrong\n", bad);
    CHECK(bad == 0);
    m(0x0130, 0);
    nv2a_gpu_backend_register(NULL);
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
    programs_of_their_own();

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
    run("rtt-part", scene_rtt_part, 4, 0.01);
    reused_memory();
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
    decals();
    run("blend", scene_blend, 4, 0.01);
    run("view-inside", scene_view_inside, 0, 0.0);
    printf("RESULT view-inside: wrong pixels %u CPU, %u Vulkan\n",
           view_inside_wrong(s_cpu), view_inside_wrong(s_gpu));
    CHECK(view_inside_wrong(s_cpu) == 0);
    CHECK(view_inside_wrong(s_gpu) == 0);
    pixels_over_a_clear();
    live_scale("RECOMP_RESOLUTION", "1920x1440", 3);
    live_scale("RECOMP_NV2A_D3D11_SSAA", "2", 3);
    live_scale("RECOMP_NV2A_D3D11_SSAA", "1", 3);
    live_scale("RECOMP_RESOLUTION", "640x480", 1);
    at_percent(33, 16, 0);
    at_percent(50, 24, 0);
    at_percent(59, 28, 0);
    at_percent(67, 32, 0);
    window_and_menu();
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
    at_percent(50, 24, 1);
    at_percent(59, 28, 1);
    cube_left_out();
    nv2a_vk_wait();
    flip_shows_the_framebuffer();

    if (!s_fail)
        printf("nv2a Vulkan back end matches the CPU executor: ok\n");
    fflush(stdout);
    return s_fail;
}
