cmake_minimum_required(VERSION 3.20)
project(kernel_console_keys_test C)
# Cross-platform, like tests/kernel_bridge: the key file, the derivation and
# the data exports are the same code on both hosts.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_console_keys_test test_main.c)
target_include_directories(kernel_console_keys_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_console_keys_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_console_keys_test COMMAND kernel_console_keys_test)
