cmake_minimum_required(VERSION 3.20)
project(addr_mask_test C)
# Folded guest addresses: the runtime and this harness are built with
# XBOXRECOMP_ADDR_MASK, so XBOX_PTR folds as lifted code would.
set(CMAKE_C_STANDARD 11)
set(XBOXRECOMP_ADDR_MASK ON CACHE BOOL "Fold guest addresses" FORCE)
add_subdirectory(../.. runtime)
add_executable(addr_mask_test test_main.c)
target_include_directories(addr_mask_test PRIVATE ../../templates/runtime ../../src/kernel ../../src)
target_link_libraries(addr_mask_test PRIVATE xboxrecomp)
enable_testing()

set(XBE ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
add_test(NAME addr_mask_64mb COMMAND addr_mask_test ${XBE})
add_test(NAME addr_mask_128mb COMMAND addr_mask_test ${XBE} 128)
