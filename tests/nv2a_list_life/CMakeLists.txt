cmake_minimum_required(VERSION 3.20)
project(nv2a_list_life_test C)
enable_testing()
# The real store of index lists and the real page watch with the real executor
# and pipeline; the runtime around them is the packet test's (pb_path.c).
if(NOT WIN32)
    message(FATAL_ERROR "nv2a_list_life needs Windows (guest_dirty, the pipeline)")
endif()
set(K ${CMAKE_CURRENT_SOURCE_DIR}/../../src/kernel)
add_executable(nv2a_list_life_test test_main.c ${K}/nv2a_index_lists.c ${K}/guest_dirty.c
    ${K}/nv2a_pb_scan.c ${K}/nv2a_vsh_interp.c ${K}/nv2a_combiner.c ${K}/nv2a_flip_hold.c)
target_include_directories(nv2a_list_life_test PRIVATE ../nv2a_pb_packets ${K} ../../src)
target_compile_definitions(nv2a_list_life_test PRIVATE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX)
# With the submit thread; by turns with and without it; without one from the
# start; and where it could not be started.
foreach(how piped alt direct failed)
    add_test(NAME nv2a-list-life-${how} COMMAND nv2a_list_life_test ${how})
    set_tests_properties(nv2a-list-life-${how} PROPERTIES TIMEOUT 120)
endforeach()
