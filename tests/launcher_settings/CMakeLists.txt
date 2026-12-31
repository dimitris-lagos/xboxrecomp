cmake_minimum_required(VERSION 3.20)
project(launcher_settings_regression C)
# The settings window's rows (src/video/launcher_win32.c, compiled into the
# test): a title's settings placed in the runtime's sections, rows listed only
# with another choice, and the Graphics API list of builds with and without
# the Vulkan, OpenGL and Direct3D 9 back ends. No window opens.
# launcher_import: the page that imports content (launcher_import_win32.c), in a
# window that is not shown, against fake_converter.py; needs Python.
if(NOT WIN32)
    message(FATAL_ERROR "launcher_settings needs Windows")
endif()
set(CMAKE_C_STANDARD 11)
enable_testing()
function(launcher_settings_test name)
    add_executable(${name} test_main.c ../../src/video/nv2a_backend_absent.c
                   ../../src/video/launcher_import_win32.c ../../src/platform/recomp_settings.c)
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
launcher_settings_test(launcher_settings_fsr XBOXRECOMP_NV2A_VK=1 NV2A_VK_FSR=1)
launcher_settings_test(launcher_settings_old_gpus XBOXRECOMP_NV2A_GL=1 XBOXRECOMP_NV2A_D3D9=1)
launcher_settings_test(launcher_settings_gl XBOXRECOMP_NV2A_GL=1)
launcher_settings_test(launcher_settings_d3d9 XBOXRECOMP_NV2A_D3D9=1)
launcher_settings_test(launcher_settings_d3d11)
add_executable(launcher_import test_import.c)
target_include_directories(launcher_import PRIVATE ../../src/video)
target_compile_definitions(launcher_import PRIVATE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(launcher_import PRIVATE user32 gdi32 comctl32)
if(MSVC)
    target_compile_options(launcher_import PRIVATE /W4)
endif()
add_test(NAME launcher_import COMMAND launcher_import ${CMAKE_CURRENT_SOURCE_DIR}/fake_converter.py
         ${CMAKE_CURRENT_BINARY_DIR}/import_work)
# settings_menu: the same settings as a menu over the running title
# (settings_menu.c), driven by a pad that is made up; with a folder as its
# argument it writes each page there as a picture.
add_executable(settings_menu test_menu.c ../../src/video/launcher_win32.c
               ../../src/video/launcher_import_win32.c ../../src/platform/recomp_settings.c)
target_include_directories(settings_menu PRIVATE
    ../../src/video ../../src ../../src/platform ../../src/kernel ../../src/input)
target_compile_definitions(settings_menu PRIVATE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX
                           XBOXRECOMP_NV2A_VK=1 XBOXRECOMP_NV2A_D3D9=1 NV2A_VK_FSR NV2A_VK_DLSS)
target_link_libraries(settings_menu PRIVATE user32 gdi32 comctl32 comdlg32 shell32 ole32)
if(MSVC)
    target_compile_options(settings_menu PRIVATE /W4)
endif()
add_test(NAME settings_menu COMMAND settings_menu)
# Its row for what makes the scene larger, in a run with Vulkan.
add_test(NAME settings_menu_upscaling COMMAND settings_menu --upscaling)
add_test(NAME settings_menu_upscaling_script COMMAND settings_menu --upscaling-script)
