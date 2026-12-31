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
    ../../src/video/frame_times.c ../../src/video/slow_frame.c ../../src/kernel/host_thread_cpu.c ../../src/video/nv2a_d3d9.c ../../src/video/nv2a_d3d9_verts.c ../../src/video/nv2a_d3d9_vs11.c ../../src/video/nv2a_ffp_vsh.c ../../src/video/nv2a_d3d9_ps11.c
    ../nv2a_gpu_d3d11/test_menu.c ../../src/platform/recomp_settings.c
    no_overlay.c ../../src/video/nv2a_d3d9_ps2x.c ../../src/video/nv2a_gl_rcfp.c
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
# The same checks at twice the guest's resolution.
add_test(NAME nv2a-gpu-d3d9-960 COMMAND nv2a-gpu-d3d9-test 960)

# The D3D11 test's scenes, through the executor, against its CPU path.
set(S ../../src)
set(RUNTIME
    ${S}/kernel/nv2a_pb_exec.c ${S}/kernel/nv2a_vsh_interp.c ${S}/kernel/nv2a_combiner.c
    ${S}/kernel/nv2a_flip_hold.c ${S}/kernel/guest_dirty.c ${S}/video/frame_times.c
    ${S}/video/slow_frame.c ${S}/kernel/host_thread_cpu.c ${S}/platform/recomp_exit_hook.c
    ${S}/platform/recomp_log.c ${S}/video/nv2a_d3d9_verts.c ${S}/video/nv2a_d3d9_vs11.c
    ${S}/video/nv2a_ffp_vsh.c
    ${S}/video/nv2a_d3d9.c ${S}/video/nv2a_d3d9_ps11.c
    ../nv2a_gpu_d3d11/test_menu.c ${S}/platform/recomp_settings.c
    no_overlay.c ${S}/video/nv2a_d3d9_ps2x.c ${S}/video/nv2a_gl_rcfp.c)
add_executable(nv2a-gpu-d3d9-scenes ../nv2a_gpu_gl/nv2a_gpu_legacy_scenes_test.c ${RUNTIME})
target_include_directories(nv2a-gpu-d3d9-scenes PRIVATE
    ${S}/kernel ${S} ${S}/video ../nv2a_gpu_d3d11)
target_compile_definitions(nv2a-gpu-d3d9-scenes PRIVATE _CRT_SECURE_NO_WARNINGS
                           WIN32_LEAN_AND_MEAN NOMINMAX
                           SCENES_D3D9)
target_link_libraries(nv2a-gpu-d3d9-scenes PRIVATE d3d9 user32 gdi32)
add_test(NAME nv2a-gpu-d3d9-scenes COMMAND nv2a-gpu-d3d9-scenes)
# The same as a GeForce3/4 draws them: combiners as ps_1_1 to ps_1_3.
add_test(NAME nv2a-gpu-d3d9-scenes-ps1x COMMAND nv2a-gpu-d3d9-scenes)
set_tests_properties(nv2a-gpu-d3d9-scenes nv2a-gpu-d3d9-scenes-ps1x PROPERTIES SKIP_RETURN_CODE 77)
set_tests_properties(nv2a-gpu-d3d9-scenes-ps1x PROPERTIES ENVIRONMENT "RECOMP_NV2A_D3D9_PS=11")

# The ps_1_x compiler by itself, no GPU.
add_executable(nv2a-ps11-test nv2a_ps11_test.c ${S}/video/nv2a_d3d9_ps11.c
    ${S}/kernel/nv2a_combiner.c)
target_include_directories(nv2a-ps11-test PRIVATE ${S}/video ${S}/kernel)
target_compile_definitions(nv2a-ps11-test PRIVATE _CRT_SECURE_NO_WARNINGS)
add_test(NAME nv2a-ps11 COMMAND nv2a-ps11-test)

# When a texture is read from guest memory again, and DXT as stored.
add_executable(nv2a-d3d9-texcache-test nv2a_d3d9_texcache_test.c ${RUNTIME})
target_include_directories(nv2a-d3d9-texcache-test PRIVATE
    ${S}/kernel ${S} ${S}/video ../nv2a_gpu_d3d11)
target_compile_definitions(nv2a-d3d9-texcache-test PRIVATE _CRT_SECURE_NO_WARNINGS
                           WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(nv2a-d3d9-texcache-test PRIVATE d3d9 user32 gdi32)
add_test(NAME nv2a-d3d9-texcache COMMAND nv2a-d3d9-texcache-test)
add_test(NAME nv2a-d3d9-no-volumes COMMAND nv2a-d3d9-texcache-test no-volumes)
# What a draw keeps of the one before it: ps_2_x, ps_1_x, and nothing kept.
add_test(NAME nv2a-d3d9-setup COMMAND nv2a-d3d9-texcache-test setup)
add_test(NAME nv2a-d3d9-setup-ps1x COMMAND nv2a-d3d9-texcache-test setup)
add_test(NAME nv2a-d3d9-setup-off COMMAND nv2a-d3d9-texcache-test setup)
set_tests_properties(nv2a-d3d9-setup-ps1x PROPERTIES ENVIRONMENT "RECOMP_NV2A_D3D9_PS=11")
set_tests_properties(nv2a-d3d9-setup-off PROPERTIES ENVIRONMENT "RECOMP_NV2A_D3D9_REUSE=0")
set_tests_properties(nv2a-d3d9-texcache nv2a-d3d9-no-volumes nv2a-d3d9-setup nv2a-d3d9-setup-ps1x
                     nv2a-d3d9-setup-off PROPERTIES SKIP_RETURN_CODE 77)

# Index lists into 16 bits, four or eight at a time.
add_executable(nv2a-index-pack-test nv2a_index_pack_test.c)
target_include_directories(nv2a-index-pack-test PRIVATE ${S}/video)
add_test(NAME nv2a-index-pack COMMAND nv2a-index-pack-test)

# Where meshes lie in the pool: the rules, without a card.
add_executable(nv2a-mesh-pool-test nv2a_mesh_pool_test.c)
target_include_directories(nv2a-mesh-pool-test PRIVATE ${S}/video)
add_test(NAME nv2a-mesh-pool COMMAND nv2a-mesh-pool-test)
# The pool scene of nv2a-gpu-d3d9-test, with a pool smaller than its meshes, both rules.
add_test(NAME nv2a-gpu-d3d9-pool COMMAND nv2a-gpu-d3d9-test)
add_test(NAME nv2a-gpu-d3d9-pool-fifo COMMAND nv2a-gpu-d3d9-test)
set_tests_properties(nv2a-gpu-d3d9-pool PROPERTIES ENVIRONMENT "RECOMP_NV2A_D3D9_POOL_MB=16")
set_tests_properties(nv2a-gpu-d3d9-pool-fifo PROPERTIES
                     ENVIRONMENT "RECOMP_NV2A_D3D9_POOL_MB=16;RECOMP_NV2A_D3D9_POOL=fifo")

# Vertices in rows against one input after the other: random draws, byte for byte.
add_executable(nv2a-vertex-pack-test nv2a_vertex_pack_test.c)
target_include_directories(nv2a-vertex-pack-test PRIVATE ${S}/video ${S}/kernel)
target_compile_definitions(nv2a-vertex-pack-test PRIVATE _CRT_SECURE_NO_WARNINGS)
add_test(NAME nv2a-vertex-pack COMMAND nv2a-vertex-pack-test)

# The title's movies over the frame, converted by the card and by the CPU.
add_executable(nv2a-d3d9-overlay-test nv2a_d3d9_overlay_test.c ${S}/video/nv2a_d3d9_overlay.c)
target_include_directories(nv2a-d3d9-overlay-test PRIVATE ${S}/kernel ${S} ${S}/video)
target_compile_definitions(nv2a-d3d9-overlay-test PRIVATE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN)
target_link_libraries(nv2a-d3d9-overlay-test PRIVATE d3d9 user32)
add_test(NAME nv2a-d3d9-overlay COMMAND nv2a-d3d9-overlay-test)
add_test(NAME nv2a-d3d9-overlay-cpu COMMAND nv2a-d3d9-overlay-test)
set_tests_properties(nv2a-d3d9-overlay-cpu PROPERTIES ENVIRONMENT "RECOMP_NV2A_D3D9_YUY2=0")
set_tests_properties(nv2a-d3d9-overlay nv2a-d3d9-overlay-cpu PROPERTIES SKIP_RETURN_CODE 77)

# A card without room for the targets, alone and in the scenes with a mesh pool.
get_target_property(BACK_END nv2a-gpu-d3d9-test SOURCES)
list(REMOVE_ITEM BACK_END nv2a_gpu_d3d9_test.c)
add_executable(nv2a-d3d9-room-test nv2a_d3d9_room_test.c ${BACK_END})
target_include_directories(nv2a-d3d9-room-test PRIVATE ${S}/kernel ${S} ${S}/video)
target_compile_definitions(nv2a-d3d9-room-test PRIVATE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(nv2a-d3d9-room-test PRIVATE d3d9 user32 gdi32)
add_test(NAME nv2a-d3d9-room COMMAND nv2a-d3d9-room-test)
add_test(NAME nv2a-gpu-d3d9-scenes-short COMMAND nv2a-gpu-d3d9-scenes)
set_tests_properties(nv2a-gpu-d3d9-scenes-short PROPERTIES
    ENVIRONMENT "RECOMP_NV2A_D3D9_BUDGET_MB=8;RECOMP_NV2A_D3D9_POOL_MB=16")
set_tests_properties(nv2a-d3d9-room nv2a-gpu-d3d9-scenes-short PROPERTIES SKIP_RETURN_CODE 77)
