cmake_minimum_required(VERSION 3.20)
project(host_stacks_test C)
# host_stacks_log (host_sampler.c): the stack of a named thread blocked in a
# wait, as a watchdog logs it. The sampler file builds alone; on hosts where
# stacks cannot be walked the test only checks that the call is harmless.
set(CMAKE_C_STANDARD 11)
add_executable(host_stacks_test test_main.c ../../src/platform/host_sampler.c)
target_include_directories(host_stacks_test PRIVATE ../../src/platform)
if(WIN32)
    target_link_libraries(host_stacks_test PRIVATE winmm)
endif()
enable_testing()
add_test(NAME host_stacks_test COMMAND host_stacks_test)
