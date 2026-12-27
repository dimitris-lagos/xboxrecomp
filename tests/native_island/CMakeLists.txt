cmake_minimum_required(VERSION 3.20)
project(native_island_regression C)
enable_testing()
# The bridges are x86-32 MSVC inline assembly (RECOMP_NATIVE_ISLANDS).
if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(STATUS "native_island: needs a 32-bit MSVC build (-A Win32); skipped")
    return()
endif()
add_executable(native-island-test native_island_test.c ../../src/kernel/recomp_native_island.c)
target_include_directories(native-island-test PRIVATE ../../src)
target_compile_definitions(native-island-test PRIVATE RECOMP_NATIVE_ISLANDS=1)
# The synthetic guest code runs from a page the test allocates executable.
target_compile_options(native-island-test PRIVATE /arch:SSE)
add_test(NAME native-island-bridges COMMAND native-island-test)
