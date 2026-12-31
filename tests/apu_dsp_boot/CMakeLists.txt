cmake_minimum_required(VERSION 3.20)
project(apu_dsp_boot_test C)
# The DSP boot ROM's program load: at each release from reset, whatever P
# memory holds. One process per setting, because each is read once: neither DSP
# modelled, the GP on its DSP56300 core, and the GP on its core and thread with
# the doorbell stub on, in the order a title starts it.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(apu_dsp_boot_test test_main.c)
target_include_directories(apu_dsp_boot_test PRIVATE ../../src ../../src/apu ../../src/kernel)
target_link_libraries(apu_dsp_boot_test PRIVATE xboxrecomp)
enable_testing()
set(XBE ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
add_test(NAME apu_dsp_boot COMMAND apu_dsp_boot_test stub ${XBE})
set_tests_properties(apu_dsp_boot PROPERTIES ENVIRONMENT "RECOMP_APU_DSP_ACK=off;RECOMP_APU_GP=0")
# As src/apu/CMakeLists.txt decides whether the GP's core is built.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../../src/apu/dsp56k.c)
    target_compile_definitions(apu_dsp_boot_test PRIVATE APU_HAVE_GP=1)
    add_test(NAME apu_dsp_boot_gp COMMAND apu_dsp_boot_test gp ${XBE})
    add_test(NAME apu_dsp_boot_start COMMAND apu_dsp_boot_test start ${XBE})
    set_tests_properties(apu_dsp_boot_gp PROPERTIES ENVIRONMENT "RECOMP_APU_DSP_ACK=off;RECOMP_APU_GP=1")
    add_test(NAME apu_dsp_boot_switch COMMAND apu_dsp_boot_test switch ${XBE})
    add_test(NAME apu_dsp_boot_switch_unthreaded COMMAND apu_dsp_boot_test switch ${XBE})
    set_tests_properties(apu_dsp_boot_switch PROPERTIES ENVIRONMENT "RECOMP_APU_DSP_ACK=auto;RECOMP_APU_GP=1")
    set_tests_properties(apu_dsp_boot_switch_unthreaded PROPERTIES ENVIRONMENT
                         "RECOMP_APU_DSP_ACK=auto;RECOMP_APU_GP=1;RECOMP_APU_GP_THREAD=0")
    set_tests_properties(apu_dsp_boot_start PROPERTIES ENVIRONMENT "RECOMP_APU_DSP_ACK=auto;RECOMP_APU_GP=1")
endif()
