cmake_minimum_required(VERSION 3.20)
project(recomp_profile_test C)
# The timing profile (src/kernel/recomp_profile.c) is compiled only with
# RECOMP_PROFILE, so this test turns the toolkit's option on for its own
# runtime build; the define reaches test_main.c through the xboxrecomp target,
# as it reaches a game's generated code.
set(CMAKE_C_STANDARD 11)
set(RECOMP_PROFILE ON CACHE BOOL "Time every call between lifted functions" FORCE)
add_subdirectory(../.. runtime)
add_executable(recomp_profile_test test_main.c)
target_include_directories(recomp_profile_test PRIVATE
    ../../templates/runtime ../../src/kernel ../../src)
target_link_libraries(recomp_profile_test PRIVATE xboxrecomp)
if(MSVC)
    target_compile_options(recomp_profile_test PRIVATE /W4)
    target_compile_definitions(recomp_profile_test PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(recomp_profile_test PRIVATE Threads::Threads)
endif()
enable_testing()
add_test(NAME recomp_profile_test COMMAND recomp_profile_test)
