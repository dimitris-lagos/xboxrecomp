# Settings of the runtime for hosts other than a 64-bit PC, and diagnostics.
#
# CMakeLists.txt includes this before the runtime libraries, so that the
# directory's options reach them, and calls xboxrecomp_port_interface() once
# the xboxrecomp target exists, so that they reach the game's own targets.

# One switch for a kind of host. It gives the settings below their defaults;
# one given with -D wins, and so does an option() the parent project has set.
#
#   xp   32-bit Windows XP on a processor with SSE1: folded addresses at a
#        fixed base, /arch:SSE, an executable XP loads. For code generated
#        with `tools.recomp.optimize --profile xp`. The thunk object stays an
#        argument (XBOXRECOMP_XP_THUNKS_OBJ).
#
# Only for a new build directory: in one that was configured before, CMake
# cannot tell yesterday's default from a setting somebody gave.
set(XBOXRECOMP_PRESET "" CACHE STRING "Defaults for a kind of host: empty (64-bit PC) or xp")
set_property(CACHE XBOXRECOMP_PRESET PROPERTY STRINGS "" xp)
set(_xbr_preset_was "${XBOXRECOMP_PRESET}")
if(DEFINED CACHE{XBOXRECOMP_PRESET_CONFIGURED})
    set(_xbr_preset_was "$CACHE{XBOXRECOMP_PRESET_CONFIGURED}")
elseif(DEFINED CACHE{RECOMP_PROFILE})
    # A build directory from before there were presets has the option with its
    # own help text; one given with -D has not been through option() yet.
    get_property(_xbr_help CACHE RECOMP_PROFILE PROPERTY HELPSTRING)
    if(_xbr_help STREQUAL "Time every call between lifted functions")
        set(_xbr_preset_was "")
    endif()
endif()
if(NOT _xbr_preset_was STREQUAL XBOXRECOMP_PRESET)
    message(FATAL_ERROR "XBOXRECOMP_PRESET is '${XBOXRECOMP_PRESET}', but this build directory was"
        " configured with '${_xbr_preset_was}'; use a new build directory")
endif()
set(XBOXRECOMP_PRESET_CONFIGURED "${XBOXRECOMP_PRESET}" CACHE INTERNAL "")
macro(_xbr_default name type value)
    if(NOT DEFINED ${name})
        set(${name} "${value}" CACHE ${type} "")
    endif()
endmacro()
if(XBOXRECOMP_PRESET STREQUAL "xp")
    _xbr_default(XBOXRECOMP_ADDR_MASK BOOL ON)
    if(NOT XBOXRECOMP_IDENTITY_LAYOUT)      # which sets the base itself
        _xbr_default(XBOXRECOMP_FIXED_BASE STRING 0x10010000)
    endif()
    _xbr_default(XBOXRECOMP_X86_ARCH STRING SSE)
    _xbr_default(XBOXRECOMP_XP_TARGET BOOL ON)
elseif(NOT XBOXRECOMP_PRESET STREQUAL "")
    message(FATAL_ERROR "XBOXRECOMP_PRESET must be empty or xp, got '${XBOXRECOMP_PRESET}'")
endif()

# Per-function timing profile of lifted code (src/kernel/recomp_profile.c).
# Off by default: on, every call between lifted functions is timed, which
# costs a few tens of nanoseconds per call. The define reaches the runtime
# through the directory below and the game's generated code through the
# xboxrecomp target, so a game only builds a second tree with
# -DRECOMP_PROFILE=ON (templates/new-game/CMakeLists.txt).
option(RECOMP_PROFILE "Time every call between lifted functions" OFF)
if(RECOMP_PROFILE)
    add_compile_definitions(RECOMP_PROFILE=1)
endif()

# Folded guest addresses (templates/runtime/recomp_types.h RECOMP_ADDR_MASK):
# every lifted access becomes base + (address & 0x8FFFFFFF), so the RAM
# mirrors fold into the low 256 MB and the tiled aperture onto the contiguous
# window. The step towards a 32-bit host, which cannot hold a 4 GB guest
# window. Off by default, and off changes nothing. Device registers must then
# be reached through the MMIO accessors (--mmio-functions): folded, they land
# in the unmapped 128 MB above the contiguous window and fault, instead of
# writing into contiguous memory. XBOXRECOMP_ADDR_MASK_CHECK
# counts what lifted code reaches above RAM and names device sites the list
# misses. Like RECOMP_PROFILE, the define reaches the runtime through this
# directory and the generated code through the xboxrecomp target.
option(XBOXRECOMP_ADDR_MASK "Fold guest addresses with an AND mask (32-bit groundwork)" OFF)
option(XBOXRECOMP_ADDR_MASK_CHECK "With XBOXRECOMP_ADDR_MASK: census of accesses above RAM" OFF)
set(_xbr_addr_mask_defs)
if(XBOXRECOMP_ADDR_MASK)
    list(APPEND _xbr_addr_mask_defs RECOMP_ADDR_MASK=0x8FFFFFFFu)
    if(XBOXRECOMP_ADDR_MASK_CHECK)
        list(APPEND _xbr_addr_mask_defs RECOMP_ADDR_MASK_CHECK=1)
    endif()
    # A 32-bit host only: guest address 0 always at this host address, a constant
    # in every lifted access instead of a variable held in a register. The program
    # stops with a message if the range is taken.
    set(XBOXRECOMP_FIXED_BASE "" CACHE STRING
        "With XBOXRECOMP_ADDR_MASK, 32-bit: host address of guest address 0 (e.g. 0x10010000)")
    # Not if(XBOXRECOMP_FIXED_BASE): CMake reads a literal 0 as false and
    # would silently drop the define.
    if(NOT XBOXRECOMP_FIXED_BASE STREQUAL "" AND CMAKE_SIZEOF_VOID_P EQUAL 4)
        if(XBOXRECOMP_IDENTITY_LAYOUT)
            message(FATAL_ERROR "XBOXRECOMP_IDENTITY_LAYOUT sets the base itself (0);"
                " leave XBOXRECOMP_FIXED_BASE empty")
        endif()
        list(APPEND _xbr_addr_mask_defs RECOMP_FIXED_BASE=${XBOXRECOMP_FIXED_BASE}u)
    endif()
endif()

# Identity layout (32-bit Windows, folded addresses): guest address = host
# address. The executable is based at 0x10000 and its first section is a
# zero-fill window up to 0x10000000 (src/kernel/identity_window.c, which the
# game links first), so guest RAM and the guest's pool live inside the image,
# at their own addresses, and the title's own x86 code can run there
# unchanged. The contiguous window is mapped at 0x80000000 itself; the device
# apertures go anywhere, as on every 32-bit host. Off by default; off changes
# nothing.
option(XBOXRECOMP_IDENTITY_LAYOUT
    "32-bit: guest addresses are host addresses (executable at 0x10000)" OFF)
if(XBOXRECOMP_IDENTITY_LAYOUT)
    if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 4 OR NOT XBOXRECOMP_ADDR_MASK)
        message(FATAL_ERROR
            "XBOXRECOMP_IDENTITY_LAYOUT needs a 32-bit MSVC build with XBOXRECOMP_ADDR_MASK=ON")
    endif()
    list(APPEND _xbr_addr_mask_defs RECOMP_FIXED_BASE=0u RECOMP_IDENTITY_LAYOUT=1)
endif()
if(_xbr_addr_mask_defs)
    add_compile_definitions(${_xbr_addr_mask_defs})
endif()

# A 32-bit executable is capped at 2 GB of address space unless linked /LARGEADDRESSAWARE;
# on 64-bit Windows it then gets 4 GB, which the runtime needs to map Xbox RAM at a base address and the contiguous window at base + 0x80000000.
if(MSVC AND CMAKE_SIZEOF_VOID_P EQUAL 4)
    add_link_options($<$<STREQUAL:$<TARGET_PROPERTY:TYPE>,EXECUTABLE>:/LARGEADDRESSAWARE>)
    set(_xbr_large_address_aware ON)
endif()

# 32-bit x86 instruction set. MSVC's x86 default is /arch:SSE2; /arch:SSE
# drops the SSE2 intrinsics the runtime avoids on such a host (templates/
# runtime/recomp_types.h RECOMP_HOST_SSE2) for CPUs with MMX + SSE1 only
# (Athlon XP, Pentium III), /arch:IA32 is the no-SSE baseline. SSE2
# (the default) changes nothing; SSE and IA32 apply /arch:SSE or
# /arch:IA32 to the whole tree and, as an INTERFACE compile option on
# xboxrecomp, to game projects that add_subdirectory() this root -- the
# directory-scoped add_compile_options above does not cross into their
# scope, the same reason the LARGEADDRESSAWARE option above is mirrored.
# 64-bit builds (and non-MSVC) are untouched.
set(XBOXRECOMP_X86_ARCH "SSE2" CACHE STRING
    "32-bit x86 instruction set: SSE2 (default), SSE (Athlon XP, Pentium III) or IA32")
if(MSVC AND CMAKE_SIZEOF_VOID_P EQUAL 4)
    if(XBOXRECOMP_X86_ARCH STREQUAL "SSE")
        add_compile_options(/arch:SSE)
        set(_xbr_x86_arch_opt /arch:SSE)
    elseif(XBOXRECOMP_X86_ARCH STREQUAL "IA32")
        add_compile_options(/arch:IA32)
        set(_xbr_x86_arch_opt /arch:IA32)
    elseif(NOT XBOXRECOMP_X86_ARCH STREQUAL "SSE2")
        message(FATAL_ERROR
            "XBOXRECOMP_X86_ARCH must be SSE2, SSE or IA32, got '${XBOXRECOMP_X86_ARCH}'")
    endif()
endif()

# Windows XP as the host (32-bit MSVC only). Current toolsets (v142) target
# Vista and later in three ways, all fixed here: the PE subsystem version
# (6.00; XP loads 5.01 only), the CRT (the UCRT and VCRUNTIME140 DLLs are not
# on XP, so it is linked statically) and Vista-or-later imports, made by the
# static CRT and by the runtime itself (SRW locks, condition variables,
# InitOnce, GetTickCount64, ...). Those come from a thunk object named by
# XBOXRECOMP_XP_THUNKS_OBJ, such as YY_Thunks_for_WinXP.obj from YY-Thunks
# (MIT, https://github.com/Chuyu-Team/YY-Thunks), which resolves each one at
# run time and falls back to an XP implementation. DLLs that XP lacks are
# delay-loaded; the code asks for them first (src/platform/host_dll.h), so
# their features turn off instead of the process failing to start.
option(XBOXRECOMP_XP_TARGET "32-bit build that loads on Windows XP" OFF)
set(XBOXRECOMP_XP_THUNKS_OBJ "" CACHE FILEPATH
    "With XBOXRECOMP_XP_TARGET: object file providing Vista+ API thunks for XP")
set(_xbr_xp_link_opts)
if(XBOXRECOMP_XP_TARGET)
    if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
        message(FATAL_ERROR "XBOXRECOMP_XP_TARGET needs a 32-bit MSVC build")
    endif()
    if(NOT XBOXRECOMP_XP_THUNKS_OBJ OR NOT EXISTS "${XBOXRECOMP_XP_THUNKS_OBJ}")
        message(FATAL_ERROR
            "XBOXRECOMP_XP_TARGET needs XBOXRECOMP_XP_THUNKS_OBJ (e.g. YY_Thunks_for_WinXP.obj)")
    endif()
    # A cache entry, so that it also reaches the targets of a game project
    # that add_subdirectory()s this root.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>" CACHE STRING
        "MSVC runtime library" FORCE)
    list(APPEND _xbr_xp_link_opts
        "$<IF:$<BOOL:$<TARGET_PROPERTY:WIN32_EXECUTABLE>>,/SUBSYSTEM:WINDOWS$<COMMA>5.01,/SUBSYSTEM:CONSOLE$<COMMA>5.01>"
        "${XBOXRECOMP_XP_THUNKS_OBJ}"
        delayimp.lib
        /DELAYLOAD:d3d11.dll
        /DELAYLOAD:dxgi.dll
        /DELAYLOAD:d2d1.dll
        /DELAYLOAD:dwrite.dll
        /DELAYLOAD:d3dcompiler_47.dll
        /DELAYLOAD:mfplat.dll
        /DELAYLOAD:mfreadwrite.dll
        /DELAYLOAD:windowscodecs.dll
        /IGNORE:4199)   # "no imports found from <dll>" when a target does not use one
    add_link_options(${_xbr_xp_link_opts})
endif()

# What a game's own targets need of the above, on the xboxrecomp target.
function(xboxrecomp_port_interface)
    if(XBOXRECOMP_PRESET STREQUAL "xp")
        # Generated code of another profile stops the build (recomp_opt_mem.h).
        target_compile_definitions(xboxrecomp INTERFACE RECOMP_NEEDS_OPTIMIZE_XP=1)
    endif()
    if(XBOXRECOMP_IDENTITY_LAYOUT)
        # First of all the interface items: the window object goes to the game's
        # link as its first input (see src/kernel/identity_window.c). As an
        # interface item it lands among the linker's dependencies, which MSBuild
        # places before the target's own objects and before the link options
        # (where the XP thunk object is), and ahead of the runtime libraries.
        add_library(xbr_identity_window OBJECT src/kernel/identity_window.c)
        target_compile_options(xbr_identity_window PRIVATE /Gy /GL-)
        add_dependencies(xboxrecomp xbr_identity_window)
        target_link_libraries(xboxrecomp INTERFACE $<TARGET_OBJECTS:xbr_identity_window>)
        # /OPT:REF drops the window's anchor function; kept, it would give the
        # section file data and the executable 256 MB of zeros. It is the
        # linker's default without /DEBUG, and saying it there anyway breaks a
        # profile-guided link whose training build did not (LNK1268), so only
        # the configurations with debug information name it.
        target_link_options(xboxrecomp INTERFACE
            /BASE:0x10000 /FIXED /DYNAMICBASE:NO
            $<$<CONFIG:Debug,RelWithDebInfo>:/OPT:REF>
            /IGNORE:4254)   # .idbss merged into .idwin with other attributes: intended
    endif()
    if(_xbr_large_address_aware)
        # Reaches executables of projects that add_subdirectory() this root
        # (directory-scoped link options above do not cross into their scope).
        target_link_options(xboxrecomp INTERFACE /LARGEADDRESSAWARE)
    endif()
    if(_xbr_x86_arch_opt)
        # Same reason: directory-scoped add_compile_options does not cross
        # into a consuming game project's scope, so /arch:SSE (or /arch:IA32)
        # must ride along as an INTERFACE compile option on xboxrecomp.
        target_compile_options(xboxrecomp INTERFACE ${_xbr_x86_arch_opt})
    endif()
    if(_xbr_xp_link_opts)
        # Same reason as /LARGEADDRESSAWARE above: a game project's executable.
        target_link_options(xboxrecomp INTERFACE ${_xbr_xp_link_opts})
    endif()
    if(RECOMP_PROFILE)
        target_compile_definitions(xboxrecomp INTERFACE RECOMP_PROFILE=1)
    endif()
    if(_xbr_addr_mask_defs)
        target_compile_definitions(xboxrecomp INTERFACE ${_xbr_addr_mask_defs})
    endif()
endfunction()
