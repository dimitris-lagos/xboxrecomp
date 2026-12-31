cmake_minimum_required(VERSION 3.20)
project(nv2a_gpu_d3d11_regression C)
enable_testing()
# The executor and the D3D11 back end, compiled in directly like the other
# executor tests, so no game and no window are needed. Windows only (D3D11);
# the device is WARP, so no GPU is needed either.
if(NOT WIN32)
    message(FATAL_ERROR "nv2a_gpu_d3d11 needs Windows (D3D11 / WARP)")
endif()
add_executable(nv2a-gpu-d3d11-test nv2a_gpu_d3d11_test.c test_menu.c
    ../../src/platform/recomp_settings.c
    ../../src/kernel/nv2a_pb_exec.c
    ../../src/kernel/nv2a_vsh_interp.c
    ../../src/kernel/nv2a_vsh_hlsl.c
    ../../src/kernel/nv2a_combiner.c
    ../../src/kernel/nv2a_flip_hold.c
    ../../src/kernel/guest_dirty.c
    ../../src/video/frame_times.c ../../src/video/slow_frame.c ../../src/kernel/host_thread_cpu.c ../../src/video/nv2a_d3d11.c
    ../../src/video/tex_pack.c
    ../../src/platform/recomp_exit_hook.c
    ../../src/platform/recomp_log.c)
target_include_directories(nv2a-gpu-d3d11-test PRIVATE
    ../../src/kernel ../../src ../../src/video)
target_compile_definitions(nv2a-gpu-d3d11-test PRIVATE _CRT_SECURE_NO_WARNINGS
                           WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(nv2a-gpu-d3d11-test PRIVATE d3d11 dxgi dxguid d3dcompiler windowscodecs ole32 user32)
if(MSVC)
    target_compile_options(nv2a-gpu-d3d11-test PRIVATE /W4)
endif()
add_test(NAME nv2a-gpu-d3d11 COMMAND nv2a-gpu-d3d11-test)
# Drawn cube faces at 16:9, where a target's axes are scaled differently.
add_test(NAME nv2a-gpu-d3d11-wide COMMAND nv2a-gpu-d3d11-test wide)
# Indices in 16 bits, and lists the title names.
add_test(NAME nv2a-gpu-d3d11-lists COMMAND nv2a-gpu-d3d11-test lists)
# A texture pack: its images come a frame or more after they are first drawn.
add_test(NAME nv2a-gpu-d3d11-pack COMMAND nv2a-gpu-d3d11-test pack)
add_test(NAME nv2a-gpu-d3d11-pack-ahead COMMAND nv2a-gpu-d3d11-test pack-ahead)
# Settings changed while the title runs, and the settings menu over its picture.
add_test(NAME nv2a-gpu-d3d11-live COMMAND nv2a-gpu-d3d11-test live)
# Again with the combiners interpreted instead of compiled per configuration.
add_test(NAME nv2a-gpu-d3d11-interp COMMAND nv2a-gpu-d3d11-test)
add_test(NAME nv2a-gpu-d3d11-wide-interp COMMAND nv2a-gpu-d3d11-test wide)
set_tests_properties(nv2a-gpu-d3d11-interp nv2a-gpu-d3d11-wide-interp
                     PROPERTIES ENVIRONMENT "RECOMP_NV2A_D3D11_RC_INTERP=1")
# And with the title's own level of detail, which is off by default.
add_test(NAME nv2a-gpu-d3d11-title-lod COMMAND nv2a-gpu-d3d11-test)
set_tests_properties(nv2a-gpu-d3d11-title-lod PROPERTIES ENVIRONMENT "RECOMP_NV2A_D3D11_TITLE_LOD=1")
