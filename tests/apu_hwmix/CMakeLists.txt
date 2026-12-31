cmake_minimum_required(VERSION 3.20)
project(apu_hwmix_test C)
set(CMAKE_C_STANDARD 11)
# The device-independent half of the host mixer is self-contained: no sound
# card, no OpenAL, no runtime.
add_executable(apu_hwmix_test test_main.c test_fx.c ../../src/apu/apu_hwmix.c
               ../../src/apu/apu_fx.c)
target_include_directories(apu_hwmix_test PRIVATE ../../src/apu)
if(MSVC)
    target_compile_options(apu_hwmix_test PRIVATE /W4)
    target_compile_definitions(apu_hwmix_test PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_link_libraries(apu_hwmix_test PRIVATE m)
endif()
enable_testing()
add_test(NAME apu_hwmix COMMAND apu_hwmix_test)
