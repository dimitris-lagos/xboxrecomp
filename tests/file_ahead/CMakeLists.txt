cmake_minimum_required(VERSION 3.20)
project(file_ahead_test C)
set(CMAKE_C_STANDARD 11)
# file_ahead.c needs nothing else of the runtime.
add_executable(file_ahead_test test_main.c ../../src/kernel/file_ahead.c)
target_include_directories(file_ahead_test PRIVATE ../../src/kernel)
enable_testing()
add_test(NAME file_ahead_test COMMAND file_ahead_test)
