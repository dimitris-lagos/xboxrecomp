cmake_minimum_required(VERSION 3.20)
project(tex_pack_test C)
enable_testing()
# Texture dump / pack names (src/video/tex_pack.c). Windows only (WIC).
if(NOT WIN32)
    message(FATAL_ERROR "tex_pack needs Windows (WIC)")
endif()
add_executable(tex_pack_test test_main.c
    ../../src/video/tex_pack.c
    ../../src/platform/recomp_exit_hook.c)
target_include_directories(tex_pack_test PRIVATE ../../src/video ../../src/platform)
# Images made and not taken are dropped beyond 8 MB here, 512 in the runtime.
target_compile_definitions(tex_pack_test PRIVATE _CRT_SECURE_NO_WARNINGS TEX_PACK_HOLD_MB=8)
target_link_libraries(tex_pack_test PRIVATE windowscodecs ole32)
add_test(NAME tex_pack COMMAND tex_pack_test)
