cmake_minimum_required(VERSION 3.20)
project(identity_layout_test C)
# The identity layout (XBOXRECOMP_IDENTITY_LAYOUT): a 32-bit executable based
# at 0x10000 whose first section is the guest window, so guest address =
# host address. Windows, 32-bit MSVC only.
set(CMAKE_C_STANDARD 11)
set(XBOXRECOMP_ADDR_MASK ON CACHE BOOL "Fold guest addresses" FORCE)
set(XBOXRECOMP_IDENTITY_LAYOUT ON CACHE BOOL "Guest address = host address" FORCE)
add_subdirectory(../.. runtime)
add_executable(identity_layout_test test_main.c)
target_include_directories(identity_layout_test PRIVATE ../../templates/runtime ../../src/kernel ../../src)
target_link_libraries(identity_layout_test PRIVATE xboxrecomp)
enable_testing()

set(XBE ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
add_test(NAME identity_layout_64mb COMMAND identity_layout_test ${XBE})
add_test(NAME identity_layout_128mb COMMAND identity_layout_test ${XBE} 128)
