cmake_minimum_required(VERSION 3.20)
project(nv2a_gpu_vk_regression C)
enable_testing()
# The executor and the Vulkan back end (src/nv2a_vk through its host bridge),
# with the D3D11 test's scenes. Needs the Khronos headers
# (-DXBOXRECOMP_VULKAN_INCLUDE=<folder of vulkan/vulkan_core.h>) and, to run, a
# Vulkan 1.3 driver: without one the test returns 77, skipped.
if(NOT WIN32)
    message(FATAL_ERROR "nv2a_gpu_vk needs Windows")
endif()
find_path(XBOXRECOMP_VULKAN_INCLUDE vulkan/vulkan_core.h PATHS "$ENV{VULKAN_SDK}/Include")
if(NOT XBOXRECOMP_VULKAN_INCLUDE)
    message(FATAL_ERROR "set XBOXRECOMP_VULKAN_INCLUDE (Vulkan-Headers)")
endif()
set(S ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
file(GLOB VK ${S}/nv2a_vk/*.c)
add_library(vk OBJECT ${VK} ${S}/nv2a_vk/host/nv2a_vk_host.c
    ${S}/nv2a_vk/host/guest_writes.c)
target_include_directories(vk PRIVATE ${S}/nv2a_vk/host/inc ${S}/nv2a_vk/host
    ${S}/nv2a_vk ${S} ${S}/kernel ${XBOXRECOMP_VULKAN_INCLUDE})
target_compile_definitions(vk PRIVATE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN)
add_executable(nv2a-gpu-vk-test nv2a_gpu_vk_test.c $<TARGET_OBJECTS:vk>
    ../nv2a_gpu_d3d11/test_menu.c ${S}/platform/recomp_settings.c
    ${S}/kernel/nv2a_pb_exec.c ${S}/kernel/nv2a_vsh_interp.c ${S}/kernel/nv2a_combiner.c
    ${S}/kernel/nv2a_flip_hold.c ${S}/kernel/guest_dirty.c ${S}/video/frame_times.c
    ${S}/video/slow_frame.c ${S}/kernel/host_thread_cpu.c ${S}/platform/recomp_exit_hook.c
    ${S}/platform/recomp_log.c)
target_include_directories(nv2a-gpu-vk-test PRIVATE ${S}/kernel ${S} ${S}/video
    ${CMAKE_CURRENT_SOURCE_DIR}/../nv2a_gpu_d3d11)
target_compile_definitions(nv2a-gpu-vk-test PRIVATE _CRT_SECURE_NO_WARNINGS
    WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(nv2a-gpu-vk-test PRIVATE user32 gdi32)
# Once as in a title's run, where a general shader draws until a state's own is
# compiled, and once with each state's own from its first draw.
# "untracked": guest memory's writes are not told (guest_dirty.h), all of it is looked at.
foreach(run "async 1 async" "sync 1 sync" "untracked 0 sync")
    separate_arguments(run)
    list(GET run 0 name)
    list(GET run 1 dirty)
    list(GET run 2 how)
    add_test(NAME nv2a-gpu-vk-${name} COMMAND nv2a-gpu-vk-test)
    set_tests_properties(nv2a-gpu-vk-${name} PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT
        "RECOMP_NV2A_BACKEND=vk;RECOMP_RESOLUTION=640x480;RECOMP_GUEST_DIRTY=${dirty};RECOMP_NV2A_VK_SHADER_COMPILE=${how};RECOMP_NV2A_VK_PIPELINE_CACHE=${CMAKE_CURRENT_BINARY_DIR}/pipelines-${name}.cache")
endforeach()
# The renderer's parts that need no Vulkan device.
foreach(part projection shrink quirks tex motion)
    add_executable(nv2a-vk-${part}-test nv2a_vk_${part}_test.c ${S}/nv2a_vk/nv2a_vk_${part}.c)
    target_include_directories(nv2a-vk-${part}-test PRIVATE ${S}/nv2a_vk/host/inc ${S}/nv2a_vk
        ${S}/kernel ${S}/d3d ${XBOXRECOMP_VULKAN_INCLUDE})
    target_compile_definitions(nv2a-vk-${part}-test PRIVATE _CRT_SECURE_NO_WARNINGS)
    add_test(NAME nv2a-vk-${part} COMMAND nv2a-vk-${part}-test)
endforeach()
