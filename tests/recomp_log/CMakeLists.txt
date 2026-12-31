cmake_minimum_required(VERSION 3.20)
project(recomp_log_test C)
set(CMAKE_C_STANDARD 11)
# The run log's switches (src/platform/recomp_log.c), with the gate header
# included ahead of the test's sources as the runtime's build does. game.c
# stands for a title's own code (RECOMP_LOG_TU_CAT=RECOMP_LOG_GAME).
add_library(recomp_log_lib STATIC ../../src/platform/recomp_log.c)
target_include_directories(recomp_log_lib PUBLIC ../../src/platform)
get_filename_component(gate ../../src/platform/recomp_log_gate.h ABSOLUTE)
if(MSVC)
    set(gate_opt "/FI${gate}")
else()
    set(gate_opt "SHELL:-include \"${gate}\"")
endif()
add_executable(recomp_log_test test_main.c game.c)
target_compile_options(recomp_log_test PRIVATE ${gate_opt})
set_source_files_properties(game.c PROPERTIES COMPILE_DEFINITIONS RECOMP_LOG_TU_CAT=3)
target_link_libraries(recomp_log_test PRIVATE recomp_log_lib)
enable_testing()
set(dir ${CMAKE_CURRENT_BINARY_DIR})

# Each case sends stderr to its own file, writes, reads it back.
foreach(c tags all_on category master continuation reload streams game ini async switch)
    add_test(NAME recomp_log_${c} COMMAND recomp_log_test ${c} ${dir}/${c}.log)
endforeach()
