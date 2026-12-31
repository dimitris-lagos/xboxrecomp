cmake_minimum_required(VERSION 3.20)

# Xbox Kernel Replacement Layer
# Replaces 147 Xbox kernel imports with Win32 equivalents.
# Memory layout, file I/O, threading, synchronization, crypto, HAL.

set(KERNEL_SOURCES
    kernel_path.c
    cache_keep.c
    file_ahead.c
    kernel_pool.c
    kernel_rtl.c
    kernel_memory.c
    kernel_file.c
    kernel_missing.c
    kernel_thread.c
    kernel_sync.c
    kernel_hal.c
    kernel_guest_cpu.c
    kernel_xbox.c
    kernel_ob.c
    kernel_io.c
    kernel_crypto.c
    kernel_keys.c
    kernel_thunks.c
    kernel_bridge.c
    host_thread_cpu.c
    xbox_memory_layout.c
    recomp_fiber.c
    recomp_snapshot.c
    recomp_incident.c
    recomp_debug_view.c
    recomp_debug_window.c
    guest_vmem.c
    guest_dirty.c
    nv2a_index_lists.c
    icall_feedback.c
    recomp_trace.c
    recomp_profile.c
    recomp_diff.c
    nv2a_pb_scan.c
    nv2a_pb_exec.c
    nv2a_cpu_read.c
    nv2a_flip_hold.c
    nv2a_swmethod.c
    nv2a_vsh_interp.c
    nv2a_vsh_hlsl.c
    nv2a_combiner.c
)

add_library(xbox_kernel STATIC ${KERNEL_SOURCES})

# Kernel export names for the debug window (recomp_debug_view.c), taken from
# the comments of the argument-size table in kernel_bridge.c
# ("case 159: return 20;  /* KeWaitForSingleObject (5) */") so the names
# keep a single source. The semicolons go first: CMake would read them as
# list separators. configure_file only rewrites the header when it changes.
set(XBOX_KERNEL_BRIDGE_C "${CMAKE_CURRENT_SOURCE_DIR}/kernel_bridge.c")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${XBOX_KERNEL_BRIDGE_C}")
file(READ "${XBOX_KERNEL_BRIDGE_C}" _bridge_text)
string(REPLACE ";" "" _bridge_text "${_bridge_text}")
string(REGEX MATCHALL "case +[0-9]+: return +[0-9]+ +/\\* [A-Za-z_][A-Za-z0-9_]*"
       _ordinal_lines "${_bridge_text}")
set(_ordinal_table "/* Generated from kernel_bridge.c by src/kernel/CMakeLists.txt. */\n")
foreach(_line IN LISTS _ordinal_lines)
    string(REGEX REPLACE "case +([0-9]+): return +[0-9]+ +/\\* ([A-Za-z0-9_]+)"
           "    { \\1, \"\\2\" },\n" _entry "${_line}")
    string(APPEND _ordinal_table "${_entry}")
endforeach()
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/kernel_ordinal_names.inc.tmp" "${_ordinal_table}")
configure_file("${CMAKE_CURRENT_BINARY_DIR}/kernel_ordinal_names.inc.tmp"
               "${CMAKE_CURRENT_BINARY_DIR}/kernel_ordinal_names.inc" COPYONLY)
target_include_directories(xbox_kernel PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

# See src/platform/CMakeLists.txt: resolve src/ relative to this file, not via
# CMAKE_SOURCE_DIR, which is the consuming project's root under add_subdirectory().
get_filename_component(XBOXRECOMP_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

target_include_directories(xbox_kernel PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${XBOXRECOMP_SRC_DIR}
)

if(WIN32)
    # platform is an INTERFACE target on Windows: it contributes the src/
    # include path that "platform/xbox_winnt.h" resolves against.
    target_link_libraries(xbox_kernel PUBLIC platform kernel32 bcrypt user32 gdi32)
else()
    # Linux: platform layer (POSIX host primitives) + OpenSSL for crypto.
    find_package(OpenSSL REQUIRED)
    target_link_libraries(xbox_kernel PUBLIC platform OpenSSL::Crypto)
endif()

if(MSVC)
    target_compile_options(xbox_kernel PRIVATE /W4 /WX- /O2 /GS- /Gy)
    target_compile_definitions(xbox_kernel PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(xbox_kernel PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
endif()

# The trapped-MMIO dispatch (xbox_VehMmioFault, xbox_PosixMmioFault) routes
# to the APU and the USB OHCI models. Link-only: both already call back into
# the kernel, and CMake repeats static libraries in such a cycle.
target_link_libraries(xbox_kernel PRIVATE xbox_apu xbox_usb)

target_compile_definitions(xbox_kernel PRIVATE $<$<CONFIG:Debug>:_DEBUG>)
