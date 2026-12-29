cmake_minimum_required(VERSION 3.20)
project(frame_pace_test C)
# The pacer's rule (frame_pace.h) is pure: times are arguments, so the test
# builds it alone, on every host.
set(CMAKE_C_STANDARD 11)
add_executable(frame_pace_test test_main.c)
target_include_directories(frame_pace_test PRIVATE ../../src/video)
enable_testing()
add_test(NAME frame_pace_test COMMAND frame_pace_test)
