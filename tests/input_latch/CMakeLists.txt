cmake_minimum_required(VERSION 3.20)
project(input_latch_test C)

# The press counter a title's slow reads go through (src/input/input_latch.c):
# no host pad, no window.
enable_testing()
add_executable(input_latch_test test_main.c ../../src/input/input_latch.c)
target_include_directories(input_latch_test PRIVATE ../../src ../../src/input)
add_test(NAME input_latch COMMAND input_latch_test)
