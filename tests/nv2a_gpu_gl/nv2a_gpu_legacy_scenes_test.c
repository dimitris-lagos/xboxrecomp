/* The OpenGL or the Direct3D 9 back end against the CPU executor, image for
 * image, with the scenes of the D3D11 back end's test: what a title sends,
 * through the executor, to the back end. Built once for each: SCENES_D3D9, else
 * OpenGL. 77, skipped, where the driver cannot run it. Synthetic data only. */
#include "nv2a_gpu_scenes.h"
#include "guest_dirty.h"
#if defined(SCENES_D3D9)
#include "nv2a_d3d9.h"
#define BACKEND()  nv2a_d3d9_backend()
#define READ(out)  nv2a_d3d9_read_surface(SURF_VA, 0, 0, W, H, out)
#else
#include "nv2a_gl.h"
#define BACKEND()  nv2a_gl_backend()
#define READ(out)  nv2a_gl_read_surface(SURF_VA, 0, 0, W, H, out)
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
    run("vertex-program", scene_program, 4, 0.01);
    run("program-starts", scene_program_starts, 4, 0.01);
    run("rewritten-arrays", scene_rewritten_arrays, 4, 0.01);
    run("immediate", scene_immediate, 4, 0.01);
    run("fixed-function", scene_ffp, 4, 0.01);
    run("ffp-lit", scene_ffp_lit, 4, 0.01);
    run("texture-swz", scene_texture, 4, 0.01);
    run_texgen(s_texgen_plain, COUNT(s_texgen_plain));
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
    run_texgen(s_texgen_combiners, COUNT(s_texgen_combiners));
    run("cube-stage0", scene_cube_stage0, 4, 0.01);

    if (!s_fail)
        printf("the back end matches the CPU executor: ok\n");
    fflush(stdout);
    return s_fail;
}
