cmake_minimum_required(VERSION 3.20)
project(recomp_unimpl_test C)
# The game template's runtime hooks, compiled the way a game project gets them:
# recomp_unimpl() is the project's, not the library's, so this builds the
# template file itself. Cross-platform; it needs nothing but the C library.
set(CMAKE_C_STANDARD 11)
add_executable(recomp_unimpl_test test_main.c
    ../../templates/new-game/src/recomp_manual.c)
enable_testing()
add_test(NAME recomp_unimpl_default COMMAND recomp_unimpl_test default)
# RECOMP_UNIMPL_TRAP=1 prints the site and aborts, so the test ends abnormally
# by design; what it must have printed is the pass condition.
add_test(NAME recomp_unimpl_trap COMMAND recomp_unimpl_test trap)
set_tests_properties(recomp_unimpl_trap PROPERTIES
    PASS_REGULAR_EXPRESSION "REACHED: `daa` at 0x00012340")
