cmake_minimum_required(VERSION 3.20)
project(nv2a_cpu_read_regression C)
enable_testing()
# A surface the GPU drew, read by the title's CPU: one program for each back
# end, through the executor. Windows only, as the back ends. Vulkan needs the
# Khronos headers (-DXBOXRECOMP_VULKAN_INCLUDE=<folder of vulkan/vulkan_core.h>)
# and is left out without them. A test returns 77, skipped, without a driver.
if(NOT WIN32)
    message(FATAL_ERROR "nv2a_cpu_read needs Windows")
endif()
set(S ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
set(RUNTIME ${S}/kernel/nv2a_cpu_read.c
    ${S}/kernel/nv2a_pb_exec.c ${S}/kernel/nv2a_vsh_interp.c ${S}/kernel/nv2a_combiner.c
    ${S}/kernel/nv2a_flip_hold.c ${S}/kernel/guest_dirty.c ${S}/video/frame_times.c
    ${S}/video/slow_frame.c ${S}/kernel/host_thread_cpu.c ${S}/platform/recomp_exit_hook.c
    ${S}/platform/recomp_log.c ${S}/platform/recomp_settings.c ../nv2a_gpu_d3d11/test_menu.c)
set(LEGACY ${S}/video/nv2a_d3d9_verts.c ${S}/video/nv2a_d3d9_vs11.c ${S}/video/nv2a_ffp_vsh.c
    ${S}/video/nv2a_gl_rcfp.c)

# The executor on its own thread or in front of a submit thread
# (RECOMP_PB_PIPELINE), at the guest's size, at whole and at broken scales, and
# with guest memory's writes not tracked (guest_dirty.h).
function(cpu_read_test backend define pipeline)
    set(exe nv2a-cpu-read-${backend})
    add_executable(${exe} nv2a_cpu_read_test.c ${RUNTIME} ${ARGN})
    target_include_directories(${exe} PRIVATE ${S}/kernel ${S} ${S}/video ../nv2a_gpu_d3d11)
    target_compile_definitions(${exe} PRIVATE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN
                               NOMINMAX ${define})
    set(runs "plain 640x480 0 1" "twice 1280x960 0 1" "half-more 960x720 0 1"
             "untracked 640x480 0 0")
    if(pipeline)
        list(APPEND runs "pipeline 1280x960 1 1")
    endif()
    foreach(run ${runs})
        separate_arguments(run)
        list(GET run 0 name)
        list(GET run 1 size)
        list(GET run 2 pipe)
        list(GET run 3 dirty)
        add_test(NAME ${exe}-${name} COMMAND ${exe})
        set_tests_properties(${exe}-${name} PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT
            "RECOMP_NV2A_BACKEND=vk;RECOMP_RESOLUTION=${size};RECOMP_PB_PIPELINE=${pipe};RECOMP_GUEST_DIRTY=${dirty};RECOMP_NV2A_VK_SHADER_COMPILE=sync;RECOMP_NV2A_VK_PIPELINE_CACHE=${CMAKE_CURRENT_BINARY_DIR}/pipelines-${name}.cache")
    endforeach()
endfunction()

cpu_read_test(d3d11 READ_D3D11 1 ${S}/video/nv2a_d3d11.c ${S}/video/tex_pack.c
              ${S}/kernel/nv2a_vsh_hlsl.c)
target_link_libraries(nv2a-cpu-read-d3d11 PRIVATE d3d11 dxgi dxguid d3dcompiler windowscodecs
                      ole32 user32 gdi32)
cpu_read_test(d3d9 READ_D3D9 1 ${LEGACY} ${S}/video/nv2a_d3d9.c ${S}/video/nv2a_d3d9_ps11.c
              ${S}/video/nv2a_d3d9_ps2x.c ../nv2a_gpu_d3d9/no_overlay.c)
target_link_libraries(nv2a-cpu-read-d3d9 PRIVATE d3d9 user32 gdi32)
cpu_read_test(gl READ_GL 0 ${LEGACY} ${S}/video/nv2a_gl.c ${S}/video/nv2a_gl_nvemu.c)
target_link_libraries(nv2a-cpu-read-gl PRIVATE opengl32 user32 gdi32)

find_path(XBOXRECOMP_VULKAN_INCLUDE vulkan/vulkan_core.h PATHS "$ENV{VULKAN_SDK}/Include")
if(XBOXRECOMP_VULKAN_INCLUDE)
    file(GLOB VK ${S}/nv2a_vk/*.c)
    add_library(vk OBJECT ${VK} ${S}/nv2a_vk/host/nv2a_vk_host.c
        ${S}/nv2a_vk/host/guest_writes.c)
    target_include_directories(vk PRIVATE ${S}/nv2a_vk/host/inc ${S}/nv2a_vk/host
        ${S}/nv2a_vk ${S} ${S}/kernel ${XBOXRECOMP_VULKAN_INCLUDE})
    target_compile_definitions(vk PRIVATE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN)
    cpu_read_test(vk READ_VK 1 $<TARGET_OBJECTS:vk>)
    target_link_libraries(nv2a-cpu-read-vk PRIVATE user32 gdi32)
endif()
