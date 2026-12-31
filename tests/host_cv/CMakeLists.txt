cmake_minimum_required(VERSION 3.20)
project(host_cv_test C)
# The condition variables of host_cv.h under a race of timed waits and late
# wakes. host_cv_test uses events (HOST_CV_EVENTS), host_cv_native the host's
# own. With HOST_CV_XP_THUNKS=<YY_Thunks_for_WinXP.obj> (32-bit) both also run
# on Windows XP, where host_cv_native hangs: that is the fault the events avoid.
if(NOT WIN32)
    message(FATAL_ERROR "host_cv tests the Windows host's condition variables")
endif()
set(CMAKE_C_STANDARD 11)
set(HOST_CV_XP_THUNKS "" CACHE FILEPATH "Thunk object for a build that runs on Windows XP")
enable_testing()
foreach(t host_cv_test host_cv_native)
    add_executable(${t} test_main.c)
    target_include_directories(${t} PRIVATE ../../src/platform)
    target_link_libraries(${t} PRIVATE winmm)
    if(HOST_CV_XP_THUNKS)
        set_property(TARGET ${t} PROPERTY MSVC_RUNTIME_LIBRARY MultiThreaded)
        target_link_options(${t} PRIVATE /SUBSYSTEM:CONSOLE,5.01 "${HOST_CV_XP_THUNKS}")
    endif()
    add_test(NAME ${t} COMMAND ${t})
endforeach()
target_compile_definitions(host_cv_test PRIVATE HOST_CV_EVENTS=1)
