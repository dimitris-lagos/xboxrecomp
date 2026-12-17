cmake_minimum_required(VERSION 3.20)
project(nv2a_gpu_d3d9_regression C)
enable_testing()
# The D3D9 back end compiled from nv2a_d3d9.c only (D3D9 fixed-function).
# The test stubs nv2a_gpu_backend_register and uses HAL/REF
# so no GPU is strictly needed (uses REF when no HAL device).
if(NOT WIN32)
    message(FATAL_ERROR "nv2a_gpu_d3d9 needs Windows (D3D9 / WARP)")
endif()
add_executable(nv2a-gpu-d3d9-test nv2a_gpu_d3d9_test.c
    ../../src/video/frame_times.c ../../src/video/slow_frame.c ../../src/kernel/host_thread_cpu.c ../../src/video/nv2a_d3d9.c ../../src/video/nv2a_d3d9_verts.c ../../src/video/nv2a_d3d9_vs11.c ../../src/video/nv2a_d3d9_ps11.c
    ../../src/kernel/nv2a_vsh_interp.c ../../src/kernel/nv2a_combiner.c
    ../../src/kernel/guest_dirty.c)
target_include_directories(nv2a-gpu-d3d9-test PRIVATE
    ../../src/kernel ../../src ../../src/video)
target_compile_definitions(nv2a-gpu-d3d9-test PRIVATE _CRT_SECURE_NO_WARNINGS
                           WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(nv2a-gpu-d3d9-test PRIVATE d3d9)
if(MSVC)
    target_compile_options(nv2a-gpu-d3d9-test PRIVATE /W4)
endif()
add_test(NAME nv2a-gpu-d3d9 COMMAND nv2a-gpu-d3d9-test)
