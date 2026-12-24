cmake_minimum_required(VERSION 3.20)
project(launcher_settings_regression C)
# The settings window's rows (src/video/launcher_win32.c, compiled into the
# test): a title's settings placed in the runtime's sections, rows listed only
# with another choice, and the Graphics API list of builds with and without
# the Vulkan, OpenGL and Direct3D 9 back ends. No window opens.
if(NOT WIN32)
    message(FATAL_ERROR "launcher_settings needs Windows")
endif()
set(CMAKE_C_STANDARD 11)
enable_testing()
function(launcher_settings_test name)
    add_executable(${name} test_main.c ../../src/video/nv2a_backend_absent.c)
    target_include_directories(${name} PRIVATE
        ../../src/video ../../src ../../src/platform ../../src/kernel)
    target_compile_definitions(${name} PRIVATE _CRT_SECURE_NO_WARNINGS
                               WIN32_LEAN_AND_MEAN NOMINMAX ${ARGN})
    target_link_libraries(${name} PRIVATE user32 gdi32 comctl32 comdlg32 shell32 ole32)
    if(MSVC)
        target_compile_options(${name} PRIVATE /W4)
    endif()
    add_test(NAME ${name} COMMAND ${name})
endfunction()
launcher_settings_test(launcher_settings_all XBOXRECOMP_NV2A_VK=1 XBOXRECOMP_NV2A_GL=1
                       XBOXRECOMP_NV2A_D3D9=1)
launcher_settings_test(launcher_settings_vk XBOXRECOMP_NV2A_VK=1)
launcher_settings_test(launcher_settings_old_gpus XBOXRECOMP_NV2A_GL=1 XBOXRECOMP_NV2A_D3D9=1)
launcher_settings_test(launcher_settings_gl XBOXRECOMP_NV2A_GL=1)
launcher_settings_test(launcher_settings_d3d9 XBOXRECOMP_NV2A_D3D9=1)
launcher_settings_test(launcher_settings_d3d11)
