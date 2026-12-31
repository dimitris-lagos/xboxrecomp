# MCPX APU Emulation Library
# Extracted from xemu (https://github.com/xemu-project/xemu)
#
# Voice Processor (VP): ADPCM/PCM decode, sample mixing, envelopes, filters
# Global Processor (GP): Stub - effects bypass
# Encode Processor (EP): Stub - direct mixbin passthrough
# Host mixer (RECOMP_APU_HWMIX): voices on an OpenAL device, loaded at run
# time (apu_openal.c); nothing to link. fx (approximate effects) stands in
# for the GP's effects image (apu_fx.c, apu_fx_stage.c).

add_library(xbox_apu STATIC
    apu_core.c
    apu_vp.c
    apu_dsp.c
    apu_mmio_hook.c
    apu_xaudio2.c
    apu_waveout.c
    apu_sdl2.c
    apu_wav.c
    apu_hwmix.c
    apu_openal.c
    apu_fx.c
    apu_fx_stage.c
)

target_include_directories(xbox_apu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# The GP's DSP56300 core and the GP model (apu_gp.c, RECOMP_APU_GP=1).
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/dsp56k.c)
    target_sources(xbox_apu PRIVATE apu_gp.c dsp56k.c)
    target_compile_definitions(xbox_apu PRIVATE APU_HAVE_GP=1)
endif()

# qemu_shim.h lives in nv2a/ - shared QEMU type abstraction
target_include_directories(xbox_apu PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../nv2a
)

if(MSVC)
    target_compile_options(xbox_apu PRIVATE
        /W3
        /wd4244  # conversion warnings (float/double/int)
        /wd4146  # unary minus on unsigned
        /wd4267  # size_t to int conversion
    )
    target_compile_definitions(xbox_apu PRIVATE
        _CRT_SECURE_NO_WARNINGS
        _USE_MATH_DEFINES
    )
endif()

if(WIN32)
    # XAudio2 is not linked: apu_xaudio2.c loads xaudio2_8.dll (or
    # xaudio2_9.dll) when it starts, so the program also starts on systems
    # without XAudio2 2.8 (Windows XP and 7).
    target_link_libraries(xbox_apu PRIVATE platform kernel32 winmm ole32)
else()
    # POSIX (macOS, Linux): platform layer (Win32 primitives on POSIX),
    # SDL2 for the audio device (apu_sdl2.c) and libm
    find_package(SDL2 REQUIRED)
    target_link_libraries(xbox_apu PRIVATE platform SDL2::SDL2 m)
endif()
