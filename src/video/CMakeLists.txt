# Shared FMV player: Media Foundation decode onto a D3D8 texture.
add_library(xbox_video STATIC
    video_player.c
    video_pump.c
    fb_present.c
)
target_include_directories(xbox_video PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)
# xbox_input: the windows record keys in its key table (keyboard.c).
# xbox_nv2a: the window scans out the PVIDEO overlay (nv2a_mmio_hook.c).
target_link_libraries(xbox_video PUBLIC xbox_input xbox_nv2a)
if(TARGET xbox_d3d8)
    target_link_libraries(xbox_video PUBLIC xbox_d3d8)
endif()
if(WIN32)
    # gpu_present.c: the framebuffer window's D3D11 presenter.
    # tex_pack.c: its texture dumps and replacement packs (WIC: windowscodecs).
    # nv2a_d3d11.c: the pushbuffer executor's D3D11 back end
    # (RECOMP_NV2A_BACKEND=d3d11); it implements src/kernel/nv2a_gpu_backend.h
    # and calls back into xbox_kernel, which the umbrella target links.
    # nv2a_d3d9.c: the pushbuffer executor's D3D9 back end
    # (RECOMP_NV2A_BACKEND=d3d9), fixed-function for old GPUs.
    # nv2a_gl.c: the OpenGL back end (RECOMP_NV2A_BACKEND=gl), for
    # GeForce3/4-class GPUs (pbuffer targets, NVIDIA's extensions).
    # launcher_win32.c: the settings window shown before a title starts
    # (launcher_pad_win32.c: its Controller tab; tab control from comctl32;
    # the Files tab's folder and file pickers from shell32 and comdlg32).
    # perf_overlay.cpp: the performance overlay (Direct2D / DirectWrite, C++).
    # XBOXRECOMP_NV2A_D3D9 / XBOXRECOMP_NV2A_GL=OFF leave a back end out: the
    # settings window then does not offer it, and nv2a_backend_absent.c stands
    # in for its calls.
    option(XBOXRECOMP_NV2A_D3D9 "Build the NV2A executor's Direct3D 9 back end" ON)
    option(XBOXRECOMP_NV2A_GL "Build the NV2A executor's OpenGL back end" ON)
    enable_language(CXX)
    target_sources(xbox_video PRIVATE gpu_present.c frame_times.c slow_frame.c nv2a_d3d11.c
                                       nv2a_backend_absent.c tex_pack.c launcher_win32.c
                                       launcher_pad_win32.c perf_overlay.cpp)
    if(XBOXRECOMP_NV2A_D3D9)
        target_sources(xbox_video PRIVATE nv2a_d3d9.c nv2a_d3d9_ps11.c)
        target_compile_definitions(xbox_video PRIVATE XBOXRECOMP_NV2A_D3D9=1)
        target_link_libraries(xbox_video PUBLIC d3d9)
    endif()
    if(XBOXRECOMP_NV2A_GL)
        target_sources(xbox_video PRIVATE nv2a_gl.c nv2a_gl_rcfp.c nv2a_gl_nvemu.c)
        target_compile_definitions(xbox_video PRIVATE XBOXRECOMP_NV2A_GL=1)
        target_link_libraries(xbox_video PUBLIC opengl32)
    endif()
    if(XBOXRECOMP_NV2A_D3D9 OR XBOXRECOMP_NV2A_GL)
        # The vertex paths both of them draw with.
        target_sources(xbox_video PRIVATE nv2a_d3d9_verts.c nv2a_d3d9_vs11.c)
    endif()
    target_include_directories(xbox_video PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../kernel)
    target_link_libraries(xbox_video PUBLIC mfplat mfreadwrite mfuuid mf ole32
                          d3d11 dxgi dxguid d3dcompiler d2d1 dwrite pdh comctl32 windowscodecs
                          shell32 comdlg32)
else()
    # The framebuffer window on POSIX hosts: SDL2, on the process main thread
    # (fb_present_sdl.c), which then also pumps the events the game
    # controllers are read from.
    find_package(SDL2 REQUIRED)
    target_sources(xbox_video PRIVATE fb_present_sdl.c)
    target_link_libraries(xbox_video PUBLIC SDL2::SDL2)
endif()
