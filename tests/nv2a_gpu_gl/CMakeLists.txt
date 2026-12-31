cmake_minimum_required(VERSION 3.20)
project(nv2a_gpu_gl_regression C)
enable_testing()
# The OpenGL back end compiled from nv2a_gl.c (and the CPU vertex path it
# draws with). nv2a_gpu_backend_register and the texture decoders are stubbed.
# Needs an OpenGL driver with WGL_ARB_pbuffer and WGL_ARB_render_texture;
# without one the test prints "skip" and returns 77.
if(NOT WIN32)
    message(FATAL_ERROR "nv2a_gpu_gl needs Windows (WGL)")
endif()
add_executable(nv2a-gpu-gl-test nv2a_gpu_gl_test.c
    ../../src/video/frame_times.c ../../src/video/slow_frame.c ../../src/kernel/host_thread_cpu.c ../../src/video/nv2a_gl.c ../../src/video/nv2a_gl_rcfp.c ../../src/video/nv2a_gl_nvemu.c ../../src/video/nv2a_d3d9_verts.c ../../src/video/nv2a_d3d9_vs11.c ../../src/video/nv2a_ffp_vsh.c
    ../../src/kernel/nv2a_vsh_interp.c ../../src/kernel/nv2a_combiner.c
    ../nv2a_gpu_d3d11/test_menu.c ../../src/platform/recomp_settings.c
    ../../src/platform/host_time.c ../../src/platform/recomp_log.c)
target_include_directories(nv2a-gpu-gl-test PRIVATE
    ../../src/kernel ../../src ../../src/video)
target_compile_definitions(nv2a-gpu-gl-test PRIVATE _CRT_SECURE_NO_WARNINGS
                           WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(nv2a-gpu-gl-test PRIVATE opengl32 gdi32 user32)
if(MSVC)
    target_compile_options(nv2a-gpu-gl-test PRIVATE /W4)
endif()
add_test(NAME nv2a-gpu-gl COMMAND nv2a-gpu-gl-test)
set_tests_properties(nv2a-gpu-gl PROPERTIES SKIP_RETURN_CODE 77)
# The same checks at twice the guest's resolution.
add_test(NAME nv2a-gpu-gl-960 COMMAND nv2a-gpu-gl-test 960)
set_tests_properties(nv2a-gpu-gl-960 PROPERTIES SKIP_RETURN_CODE 77)
# The path of a GeForce3/4, its register combiners and texture shader emulated.
add_test(NAME nv2a-gpu-gl-nv COMMAND nv2a-gpu-gl-test)
set_tests_properties(nv2a-gpu-gl-nv PROPERTIES SKIP_RETURN_CODE 77
                     ENVIRONMENT "RECOMP_NV2A_GL_NVRC=emu")
# A card without 3D textures: a volume is its first slice, on both paths.
add_test(NAME nv2a-gpu-gl-first-slice COMMAND nv2a-gpu-gl-test)
set_tests_properties(nv2a-gpu-gl-first-slice PROPERTIES SKIP_RETURN_CODE 77
                     ENVIRONMENT "RECOMP_NV2A_GL_VOLUME=0")
add_test(NAME nv2a-gpu-gl-first-slice-nv COMMAND nv2a-gpu-gl-test)
set_tests_properties(nv2a-gpu-gl-first-slice-nv PROPERTIES SKIP_RETURN_CODE 77
                     ENVIRONMENT "RECOMP_NV2A_GL_VOLUME=0;RECOMP_NV2A_GL_NVRC=emu")
# Normalised shorts scaled by the vertex program, as on a GeForce3/4.
add_test(NAME nv2a-gpu-gl-shorts COMMAND nv2a-gpu-gl-test)
set_tests_properties(nv2a-gpu-gl-shorts PROPERTIES SKIP_RETURN_CODE 77
                     ENVIRONMENT "RECOMP_NV2A_GL_NORM_SHORTS=1")
add_test(NAME nv2a-gpu-gl-shorts-nv COMMAND nv2a-gpu-gl-test)
set_tests_properties(nv2a-gpu-gl-shorts-nv PROPERTIES SKIP_RETURN_CODE 77
                     ENVIRONMENT "RECOMP_NV2A_GL_NORM_SHORTS=1;RECOMP_NV2A_GL_NVRC=emu")
# ... and as that card runs it, without the shared buffers.
add_test(NAME nv2a-gpu-gl-shorts-nv-own COMMAND nv2a-gpu-gl-test)
set_tests_properties(nv2a-gpu-gl-shorts-nv-own PROPERTIES SKIP_RETURN_CODE 77
                     ENVIRONMENT "RECOMP_NV2A_GL_LEAN=0;RECOMP_NV2A_GL_NORM_SHORTS=1;RECOMP_NV2A_GL_NVRC=emu")
# Index lists in 16 bits, on the shared buffers' path and on that card's.
add_test(NAME nv2a-gpu-gl-indices16 COMMAND nv2a-gpu-gl-test)
set_tests_properties(nv2a-gpu-gl-indices16 PROPERTIES SKIP_RETURN_CODE 77
                     ENVIRONMENT "NV2A_TEST_INDICES16=1")
add_test(NAME nv2a-gpu-gl-indices16-nv-own COMMAND nv2a-gpu-gl-test)
set_tests_properties(nv2a-gpu-gl-indices16-nv-own PROPERTIES SKIP_RETURN_CODE 77
                     ENVIRONMENT "NV2A_TEST_INDICES16=1;RECOMP_NV2A_GL_LEAN=0;RECOMP_NV2A_GL_IBO=0;RECOMP_NV2A_GL_NORM_SHORTS=1;RECOMP_NV2A_GL_NVRC=emu")

# The D3D11 test's scenes, through the executor, against its CPU path.
set(S ../../src)
add_executable(nv2a-gpu-gl-scenes ../nv2a_gpu_gl/nv2a_gpu_legacy_scenes_test.c
    ${S}/kernel/nv2a_pb_exec.c ${S}/kernel/nv2a_vsh_interp.c ${S}/kernel/nv2a_combiner.c
    ${S}/kernel/nv2a_flip_hold.c ${S}/kernel/guest_dirty.c ${S}/video/frame_times.c
    ${S}/video/slow_frame.c ${S}/kernel/host_thread_cpu.c ${S}/platform/recomp_exit_hook.c
    ${S}/platform/recomp_log.c ${S}/video/nv2a_d3d9_verts.c ${S}/video/nv2a_d3d9_vs11.c
    ${S}/video/nv2a_ffp_vsh.c
    ../nv2a_gpu_d3d11/test_menu.c ${S}/platform/recomp_settings.c
    ${S}/video/nv2a_gl.c ${S}/video/nv2a_gl_rcfp.c ${S}/video/nv2a_gl_nvemu.c)
target_include_directories(nv2a-gpu-gl-scenes PRIVATE
    ${S}/kernel ${S} ${S}/video ../nv2a_gpu_d3d11)
target_compile_definitions(nv2a-gpu-gl-scenes PRIVATE _CRT_SECURE_NO_WARNINGS
                           WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(nv2a-gpu-gl-scenes PRIVATE opengl32 gdi32 user32)
add_test(NAME nv2a-gpu-gl-scenes COMMAND nv2a-gpu-gl-scenes)
set_tests_properties(nv2a-gpu-gl-scenes PROPERTIES SKIP_RETURN_CODE 77)
add_test(NAME nv2a-gpu-gl-scenes-nv COMMAND nv2a-gpu-gl-scenes)
set_tests_properties(nv2a-gpu-gl-scenes-nv PROPERTIES SKIP_RETURN_CODE 77
                     ENVIRONMENT "RECOMP_NV2A_GL_NVRC=emu")
add_test(NAME nv2a-gpu-gl-scenes-first-slice COMMAND nv2a-gpu-gl-scenes)
set_tests_properties(nv2a-gpu-gl-scenes-first-slice PROPERTIES SKIP_RETURN_CODE 77
                     ENVIRONMENT "RECOMP_NV2A_GL_VOLUME=0")
add_test(NAME nv2a-gpu-gl-scenes-first-slice-nv COMMAND nv2a-gpu-gl-scenes)
set_tests_properties(nv2a-gpu-gl-scenes-first-slice-nv PROPERTIES SKIP_RETURN_CODE 77
                     ENVIRONMENT "RECOMP_NV2A_GL_VOLUME=0;RECOMP_NV2A_GL_NVRC=emu")
add_test(NAME nv2a-gpu-gl-scenes-shorts-nv COMMAND nv2a-gpu-gl-scenes)
set_tests_properties(nv2a-gpu-gl-scenes-shorts-nv PROPERTIES SKIP_RETURN_CODE 77
                     ENVIRONMENT "RECOMP_NV2A_GL_NORM_SHORTS=1;RECOMP_NV2A_GL_NVRC=emu")
