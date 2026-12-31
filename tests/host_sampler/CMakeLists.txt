cmake_minimum_required(VERSION 3.20)
project(host_sampler_test C)

# RECOMP_SAMPLE=ran (src/platform/host_sampler.c): only threads that ran are
# counted, also on one busy processor. Win32 only.

add_executable(host_sampler_test
    test_host_sampler.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/platform/host_sampler.c)
target_include_directories(host_sampler_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/platform)
target_link_libraries(host_sampler_test PRIVATE winmm)
if(MSVC)
    set_source_files_properties(test_host_sampler.c PROPERTIES COMPILE_OPTIONS "/Od")
endif()

enable_testing()
add_test(NAME host_sampler COMMAND host_sampler_test)

# The sampler turned on and off while the program runs.
add_executable(host_sampler_follow_test
    test_follow.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/platform/host_sampler.c)
target_include_directories(host_sampler_follow_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/platform)
target_link_libraries(host_sampler_follow_test PRIVATE winmm)
add_test(NAME host_sampler_follow COMMAND host_sampler_follow_test)
