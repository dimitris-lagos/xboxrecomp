cmake_minimum_required(VERSION 3.20)
project(host_wait_test C)
# How long xbox_HostWaitEventNs waits. Windows only, as the function is: a
# timeout there ends on the system tick, which comes every 15.6 ms by default.
# Built from host_time.c alone, so nothing else in the process has asked for a
# faster tick.
if(NOT WIN32)
    message(FATAL_ERROR "host_wait tests a Windows-only function")
endif()
set(CMAKE_C_STANDARD 11)
add_executable(host_wait_test test_main.c ../../src/platform/host_time.c)
target_include_directories(host_wait_test PRIVATE ../../src/platform)
enable_testing()
add_test(NAME host_wait COMMAND host_wait_test)
