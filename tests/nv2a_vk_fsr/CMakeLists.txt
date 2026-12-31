cmake_minimum_required(VERSION 3.20)
project(nv2a_vk_fsr_test C CXX)
# cmake -S . -B <build> -DXBOXRECOMP_VULKAN_INCLUDE=<headers> -DNV2A_VK_FSR_SDK=<FidelityFX SDK>/Kits/FidelityFX
# Skips (77) without a card or the DLLs. A real card is needed.
set(CMAKE_CXX_STANDARD 17)
set(R ${CMAKE_CURRENT_SOURCE_DIR}/../..)
add_executable(nv2a-vk-fsr-test fsr_test.cpp ${R}/src/nv2a_vk/nv2a_vk_fsr.cpp)
target_include_directories(nv2a-vk-fsr-test PRIVATE ${R}/src/nv2a_vk ${XBOXRECOMP_VULKAN_INCLUDE}
    ${NV2A_VK_FSR_SDK}/api/include ${NV2A_VK_FSR_SDK}/upscalers/include)
target_compile_definitions(nv2a-vk-fsr-test PRIVATE NV2A_VK_FSR WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
add_custom_command(TARGET nv2a-vk-fsr-test POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
    ${NV2A_VK_FSR_SDK}/signedbin/amd_fidelityfx_loader_vk.dll
    ${NV2A_VK_FSR_SDK}/signedbin/amd_fidelityfx_upscaler_vk.dll $<TARGET_FILE_DIR:nv2a-vk-fsr-test>)
