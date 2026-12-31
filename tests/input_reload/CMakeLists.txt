cmake_minimum_required(VERSION 3.20)
project(input_reload_test C)
# The [controller] section read again while the title runs
# (xbox_InputReloadSettings): against a pad made up here, and the real reader
# of the host's pads (pad_host_win32.c) on a made-up XInput. Windows only.
set(CMAKE_C_STANDARD 11)
enable_testing()
if(WIN32)
    set(in ../../src/input)
    add_subdirectory(${in}/mapping mapping)
    add_executable(input_reload_test test_map.c ${in}/xinput_device.c ${in}/keyboard.c
                   ${in}/mkb_input.c ${in}/input_latch.c)
    target_include_directories(input_reload_test PRIVATE ../../src ${in})
    target_link_libraries(input_reload_test PRIVATE xbox_input_map user32)
    add_test(NAME input_reload COMMAND input_reload_test ${CMAKE_CURRENT_BINARY_DIR}/pad)
    add_executable(input_pad_host_test test_pad_host.c)
    target_include_directories(input_pad_host_test PRIVATE ../../src ${in})
    target_link_libraries(input_pad_host_test PRIVATE xbox_input_map)
    add_test(NAME input_pad_host COMMAND input_pad_host_test)
endif()
