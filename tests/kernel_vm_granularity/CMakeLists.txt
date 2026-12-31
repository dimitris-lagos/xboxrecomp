cmake_minimum_required(VERSION 3.20)
project(kernel_vm_granularity_test C)
# Cross-platform, like tests/memory_regressions: the bridge and the guest heap
# are the same code on both hosts.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_vm_granularity_test test_main.c)
target_include_directories(kernel_vm_granularity_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_vm_granularity_test PRIVATE xboxrecomp)
enable_testing()

set(XBE ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
add_test(NAME kernel_vm_granularity_test COMMAND kernel_vm_granularity_test ${XBE})
# The same calls with the address tracker above RAM: small reservations then
# get whole granules of their own, NT's rule.
add_test(NAME kernel_vm_granularity_ext_vma COMMAND kernel_vm_granularity_test ${XBE})
set_tests_properties(kernel_vm_granularity_ext_vma PROPERTIES ENVIRONMENT RECOMP_EXT_VMA=1)
