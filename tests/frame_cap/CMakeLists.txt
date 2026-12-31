cmake_minimum_required(VERSION 3.20)
project(frame_cap_test C)
# RECOMP_FPS_CAP (frame_times.h) held on the title's thread and on the
# presenting one.
if(NOT WIN32)
    message(FATAL_ERROR "frame_cap needs Windows")
endif()
set(CMAKE_C_STANDARD 11)
add_executable(frame_cap_test test_main.c ../../src/video/frame_times.c
    ../../src/platform/recomp_settings.c)
target_include_directories(frame_cap_test PRIVATE ../../src/video ../../src)
target_compile_definitions(frame_cap_test PRIVATE _CRT_SECURE_NO_WARNINGS)
if(MSVC)
    target_compile_options(frame_cap_test PRIVATE /W4)
endif()
enable_testing()
add_test(NAME frame_cap_test COMMAND frame_cap_test)
