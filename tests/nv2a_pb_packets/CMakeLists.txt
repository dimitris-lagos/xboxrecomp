cmake_minimum_required(VERSION 3.20)
project(nv2a_pb_packets_regression C)
enable_testing()
# pb-path.dll: the walker and executor of -DRUNTIME=<checkout> (this one) in a
# DLL with a C library of its own, so that two copies share no state.
set(RUNTIME ${CMAKE_CURRENT_SOURCE_DIR}/../.. CACHE PATH "the sources to test")
set(K ${RUNTIME}/src/kernel)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
if(CMAKE_SIZEOF_VOID_P EQUAL 4)
    add_compile_options(/arch:SSE)              # what an Athlon XP has
endif()
add_library(pb-path SHARED pb_path.c ${K}/nv2a_pb_scan.c ${K}/nv2a_vsh_interp.c
    ${K}/nv2a_combiner.c ${K}/nv2a_flip_hold.c)
target_include_directories(pb-path PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${K} ${RUNTIME}/src)
target_compile_definitions(pb-path PRIVATE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(pb-path PRIVATE /Zi)
target_link_options(pb-path PRIVATE /DEBUG /OPT:REF /OPT:ICF)
add_executable(nv2a-pb-packets-test nv2a_pb_packets_test.c)
target_include_directories(nv2a-pb-packets-test PRIVATE ${K})
target_compile_definitions(nv2a-pb-packets-test PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
target_link_libraries(nv2a-pb-packets-test PRIVATE dbghelp)
target_link_options(nv2a-pb-packets-test PRIVATE /LARGEADDRESSAWARE)
add_test(NAME nv2a-pushbuffer-packets COMMAND nv2a-pb-packets-test)
add_test(NAME nv2a-pushbuffer-lists COMMAND nv2a-pb-packets-test --lists)
