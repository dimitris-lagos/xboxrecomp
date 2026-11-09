cmake_minimum_required(VERSION 3.20)
project(input_keyboard_bindings_regression C)
# The bindings in force (src/input/keyboard.c): a port's own map, the map
# text RECOMP_KEYBOARD_MAP reads, and the RECOMP_KEY_SCRIPT timeline, on the
# same resolver as the built-in map. No SDL and no window, so it builds and
# runs on every host.
set(CMAKE_C_STANDARD 11)
enable_testing()
add_executable(input_keyboard_bindings_test test_main.c
    ../../src/input/keyboard.c ../../src/input/input_map.c)
target_include_directories(input_keyboard_bindings_test PRIVATE ../../src/input ../../src)
if(NOT MSVC)
    target_link_libraries(input_keyboard_bindings_test PRIVATE m)   # input_map.c's sqrt
endif()
add_test(NAME input_keyboard_bindings COMMAND input_keyboard_bindings_test)
