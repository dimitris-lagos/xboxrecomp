cmake_minimum_required(VERSION 3.20)
project(nv2a_swmethod_test C)
# Cross-platform: the register semantics are plain C on a copy of the page;
# only the trap around them is Windows-only.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(nv2a_swmethod_test test_main.c)
target_include_directories(nv2a_swmethod_test PRIVATE ../../src/kernel)
target_link_libraries(nv2a_swmethod_test PRIVATE xboxrecomp)
if(WIN32)
    target_link_libraries(nv2a_swmethod_test PRIVATE winmm)
endif()
enable_testing()
add_test(NAME nv2a_swmethod_test COMMAND nv2a_swmethod_test)
