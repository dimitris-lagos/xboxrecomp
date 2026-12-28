cmake_minimum_required(VERSION 3.20)
project(cache_keep_test C)

# Which runs leave a cache that the next one may keep (src/kernel/cache_keep.c).
# Its files go to a folder given on the command line. Windows only.
enable_testing()
add_executable(cache_keep_test test_main.c ../../src/kernel/cache_keep.c)
target_include_directories(cache_keep_test PRIVATE ../../src/kernel)
add_test(NAME cache_keep COMMAND cache_keep_test ${CMAKE_CURRENT_BINARY_DIR}/cache)
