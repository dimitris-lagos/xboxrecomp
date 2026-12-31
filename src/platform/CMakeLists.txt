cmake_minimum_required(VERSION 3.20)
project(platform C)

# Platform layer
#   xbox_winnt.h   - Win32 / NT type vocabulary (header only)
#   win32_compat.* - POSIX implementation of generic Win32 host primitives
#
# On Windows the real <windows.h> is used, so this is an INTERFACE library
# that only contributes the src/ include path. On Linux it is a real static
# library carrying the POSIX primitive implementations.

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# src/, the directory this one lives in. Resolved relative to here rather than
# via CMAKE_SOURCE_DIR, which points at the *consuming* project's root when a
# game project pulls xboxrecomp in with add_subdirectory() -- the documented
# integration pattern -- and would send "platform/xbox_winnt.h" looking in the
# game's own src/ tree. PROJECT_SOURCE_DIR is no good either: this file
# declares its own project().
get_filename_component(XBOXRECOMP_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

# recomp_exit_hook: work that must run when a window ends the process with
# ExitProcess, which skips atexit (recomp_exit_hook.h). A real library on
# every host, carried by platform, so the D3D windows can call it without
# linking the kernel.
add_library(recomp_exit_hook STATIC recomp_exit_hook.c)
target_include_directories(recomp_exit_hook PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# recomp_snapshot_hook: frame progress and snapshot requests from the D3D and
# video libraries to the kernel's state snapshot (recomp_snapshot_hook.h),
# for the same reason: those libraries link without the kernel.
add_library(recomp_snapshot_hook STATIC recomp_snapshot_hook.c)
target_include_directories(recomp_snapshot_hook PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# recomp_settings: the number that changes when the settings menu set the
# environment variables again (recomp_settings.h).
add_library(recomp_settings STATIC recomp_settings.c)
target_include_directories(recomp_settings PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# host_time: the host's monotonic clock and the timer thread's sleep
# (host_time.h). A real library on every host, carried by platform to every
# library of the runtime.
add_library(host_time STATIC host_time.c)
target_include_directories(host_time PUBLIC
    ${XBOXRECOMP_SRC_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}
)

# host_sampler: RECOMP_SAMPLE, a sampling profile of every host thread
# (host_sampler.h). A real library on every host; elsewhere than Windows it
# does nothing.
add_library(host_sampler STATIC host_sampler.c)
target_include_directories(host_sampler PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
if(WIN32)
    target_link_libraries(host_sampler PRIVATE winmm)
endif()

# recomp_log: the switches of the run log (recomp_log.h). Every target that
# links platform, and the small libraries above, are built with
# recomp_log_gate.h included ahead of each source, so every line they write to
# stderr passes the switches (the settings window's Diagnostics page). The
# library itself is built without it.
add_library(recomp_log STATIC recomp_log.c)
target_include_directories(recomp_log PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
if(MSVC)
    set(RECOMP_LOG_GATE_OPT "/FI${CMAKE_CURRENT_SOURCE_DIR}/recomp_log_gate.h")
else()
    set(RECOMP_LOG_GATE_OPT "SHELL:-include \"${CMAKE_CURRENT_SOURCE_DIR}/recomp_log_gate.h\"")
endif()
foreach(lib recomp_exit_hook recomp_snapshot_hook host_time host_sampler)
    target_compile_options(${lib} PRIVATE ${RECOMP_LOG_GATE_OPT})
    target_link_libraries(${lib} PRIVATE recomp_log)
endforeach()

# host_cv.h: the condition variables the thunk object of an XP build provides
# can hang a waker of a timed wait; events do not. An option of its own so
# that the events can be tested on any Windows.
option(XBOXRECOMP_HOST_CV_EVENTS "Condition variables made of events (host_cv.h)"
       ${XBOXRECOMP_XP_TARGET})

if(WIN32)
    add_library(platform INTERFACE)
    target_link_libraries(platform INTERFACE host_time host_sampler)
    target_include_directories(platform INTERFACE ${XBOXRECOMP_SRC_DIR})
    target_link_libraries(platform INTERFACE recomp_exit_hook recomp_snapshot_hook recomp_settings recomp_log)
    target_compile_options(platform INTERFACE ${RECOMP_LOG_GATE_OPT})
    if(XBOXRECOMP_HOST_CV_EVENTS)
        target_compile_definitions(platform INTERFACE HOST_CV_EVENTS=1)
    endif()
else()
    add_library(platform STATIC win32_compat.c)
    target_include_directories(platform PUBLIC
        ${XBOXRECOMP_SRC_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    find_package(Threads REQUIRED)
    target_link_libraries(platform PUBLIC Threads::Threads recomp_exit_hook recomp_snapshot_hook recomp_settings host_time host_sampler recomp_log)
    target_compile_options(platform PUBLIC ${RECOMP_LOG_GATE_OPT})
    if(NOT APPLE)
        target_link_libraries(platform PUBLIC m)   # feclearexcept etc.; libSystem has them on macOS
    endif()
    target_compile_options(platform PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
endif()
