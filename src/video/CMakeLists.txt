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
if(XBOXRECOMP_XP_TARGET)
    # No frame rate and draws in the title bar (fb_present.c).
    target_compile_definitions(xbox_video PRIVATE XBOXRECOMP_XP_TARGET=1)
endif()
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
    # the Files tab's folder and file pickers from shell32 and comdlg32;
    # launcher_import_win32.c: the page a title can add to import content).
    # settings_menu.c: the same settings as a menu over the running title.
    # perf_overlay.cpp: the performance overlay (Direct2D / DirectWrite, C++).
    # XBOXRECOMP_NV2A_D3D9 / XBOXRECOMP_NV2A_GL=OFF leave a back end out: the
    # settings window then does not offer it, and nv2a_backend_absent.c stands
    # in for its calls.
    option(XBOXRECOMP_NV2A_D3D9 "Build the NV2A executor's Direct3D 9 back end" ON)
    option(XBOXRECOMP_NV2A_GL "Build the NV2A executor's OpenGL back end" ON)
    enable_language(CXX)
    target_sources(xbox_video PRIVATE gpu_present.c frame_times.c slow_frame.c nv2a_d3d11.c
                                       nv2a_backend_absent.c tex_pack.c launcher_win32.c
                                       launcher_pad_win32.c launcher_import_win32.c settings_menu.c
                                       perf_overlay.cpp)
    if(XBOXRECOMP_NV2A_D3D9)
        target_sources(xbox_video PRIVATE nv2a_d3d9.c nv2a_d3d9_ps11.c nv2a_d3d9_ps2x.c
                                           nv2a_d3d9_overlay.c)
        target_compile_definitions(xbox_video PRIVATE XBOXRECOMP_NV2A_D3D9=1)
        target_link_libraries(xbox_video PUBLIC d3d9)
    endif()
    if(XBOXRECOMP_NV2A_GL)
        target_sources(xbox_video PRIVATE nv2a_gl.c nv2a_gl_nvemu.c)
        target_compile_definitions(xbox_video PRIVATE XBOXRECOMP_NV2A_GL=1)
        target_link_libraries(xbox_video PUBLIC opengl32)
    endif()
    # nv2a_vk: the Vulkan back end (RECOMP_NV2A_BACKEND=vk), 64-bit hosts
    # only. The loader is opened at run time, so nothing is linked and the
    # program starts without one; building needs the Khronos headers. In the
    # build by default where those are found (the Vulkan SDK, or
    # XBOXRECOMP_VULKAN_INCLUDE).
    find_path(XBOXRECOMP_VULKAN_INCLUDE vulkan/vulkan_core.h
        PATHS "$ENV{VULKAN_SDK}/Include")
    if(XBOXRECOMP_VULKAN_INCLUDE AND CMAKE_SIZEOF_VOID_P EQUAL 8)
        option(XBOXRECOMP_NV2A_VK "Build the NV2A executor's Vulkan back end" ON)
    else()
        option(XBOXRECOMP_NV2A_VK "Build the NV2A executor's Vulkan back end" OFF)
    endif()
    if(XBOXRECOMP_NV2A_VK)
        if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
            message(FATAL_ERROR "XBOXRECOMP_NV2A_VK needs a 64-bit build")
        endif()
        if(NOT XBOXRECOMP_VULKAN_INCLUDE)
            message(FATAL_ERROR "XBOXRECOMP_NV2A_VK: set XBOXRECOMP_VULKAN_INCLUDE to the "
                                "folder that holds vulkan/vulkan_core.h (Vulkan-Headers)")
        endif()
        set(_vk ${CMAKE_CURRENT_SOURCE_DIR}/../nv2a_vk)
        # A library of its own: its interface headers share names with
        # src/kernel's (nv2a_vk/host/nv2a_vk_host.c).
        add_library(xbox_nv2a_vk OBJECT
            ${_vk}/nv2a_vk.c ${_vk}/nv2a_vk_api.c ${_vk}/nv2a_vk_tex.c
            ${_vk}/nv2a_vk_vtx.c ${_vk}/nv2a_vk_edges.c ${_vk}/nv2a_vk_shrink.c
            ${_vk}/nv2a_vk_vsh.c ${_vk}/nv2a_vk_projection.c ${_vk}/nv2a_vk_present.c
            ${_vk}/nv2a_vk_record.c ${_vk}/nv2a_vk_settings.c ${_vk}/nv2a_vk_pipeline_cache.c
            ${_vk}/nv2a_vk_pipelines.c ${_vk}/nv2a_vk_quirks.c ${_vk}/nv2a_vk_progress.c
            ${_vk}/nv2a_vk_smooth.c ${_vk}/nv2a_vk_window_draw.c ${_vk}/nv2a_vk_mods.c
            ${_vk}/nv2a_vk_upscaled.c ${_vk}/nv2a_vk_scene.c ${_vk}/nv2a_vk_motion.c
            ${_vk}/nv2a_vk_upscale.c ${_vk}/nv2a_vk_dlss.c
            ${_vk}/host/nv2a_vk_host.c ${_vk}/host/guest_writes.c)
        target_include_directories(xbox_nv2a_vk PRIVATE
            ${_vk}/host/inc ${_vk}/host ${_vk} ${CMAKE_CURRENT_SOURCE_DIR}/..
            ${CMAKE_CURRENT_SOURCE_DIR}/../kernel ${XBOXRECOMP_VULKAN_INCLUDE})
        target_compile_definitions(xbox_nv2a_vk PRIVATE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN)
        # FSR 3.1 (nv2a_vk_fsr.h): needs only the headers of AMD's FidelityFX SDK 2.4.0, the
        # folder Kits/FidelityFX. Its DLLs are looked for beside the exe as it runs.
        set(XBOXRECOMP_FSR_SDK "" CACHE PATH "FidelityFX SDK, Kits/FidelityFX: FSR in the Vulkan back end")
        if(XBOXRECOMP_FSR_SDK)
            if(NOT EXISTS ${XBOXRECOMP_FSR_SDK}/upscalers/include/ffx_upscale.h)
                message(FATAL_ERROR "XBOXRECOMP_FSR_SDK has no upscalers/include/ffx_upscale.h")
            endif()
            target_sources(xbox_nv2a_vk PRIVATE ${_vk}/nv2a_vk_fsr.cpp)
            target_include_directories(xbox_nv2a_vk PRIVATE ${XBOXRECOMP_FSR_SDK}/api/include
                ${XBOXRECOMP_FSR_SDK}/upscalers/include)
            target_compile_definitions(xbox_nv2a_vk PRIVATE NV2A_VK_FSR NOMINMAX)
            target_compile_definitions(xbox_video PRIVATE NV2A_VK_FSR)      # the launcher lists it
        endif()
        # DLSS (nv2a_vk_dlss.h): NVIDIA's DLSS SDK 310.9.16 with its static library, which links into
        # the exe. nvngx_dlss.dll is looked for beside the exe as it runs.
        set(XBOXRECOMP_DLSS_SDK "" CACHE PATH "DLSS SDK: DLSS in the Vulkan back end")
        if(XBOXRECOMP_DLSS_SDK)
            set(_ngx ${XBOXRECOMP_DLSS_SDK}/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib)
            if(NOT EXISTS ${_ngx})
                message(FATAL_ERROR "XBOXRECOMP_DLSS_SDK has no ${_ngx}")
            endif()
            if(NOT XBOXRECOMP_FSR_SDK)          # the jitter
                target_sources(xbox_nv2a_vk PRIVATE ${_vk}/nv2a_vk_fsr.cpp)
            endif()
            target_include_directories(xbox_nv2a_vk PRIVATE ${XBOXRECOMP_DLSS_SDK}/include)
            target_compile_definitions(xbox_nv2a_vk PRIVATE NV2A_VK_DLSS)
            target_compile_definitions(xbox_video PRIVATE NV2A_VK_DLSS)
            target_link_libraries(xbox_video PUBLIC ${_ngx})
        endif()
        target_sources(xbox_video PRIVATE $<TARGET_OBJECTS:xbox_nv2a_vk>)
        target_compile_definitions(xbox_video PRIVATE XBOXRECOMP_NV2A_VK=1)
    endif()
    if(XBOXRECOMP_NV2A_D3D9 OR XBOXRECOMP_NV2A_GL)
        # The vertex paths both of them draw with, and the constants their
        # combiner shaders share (nv2a_gl_rcfp.c).
        target_sources(xbox_video PRIVATE nv2a_d3d9_verts.c nv2a_d3d9_vs11.c
                                           nv2a_ffp_vsh.c nv2a_gl_rcfp.c)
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
