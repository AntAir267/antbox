cmake_minimum_required(VERSION 3.20)
project(kernel_cache_partitions_test C)
# Cross-platform: the path and file layers
# called directly, so it covers the Win32 backend on Windows/Proton and the
# POSIX one elsewhere.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_cache_partitions_test test_main.c)
target_include_directories(kernel_cache_partitions_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_cache_partitions_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_cache_partitions_test COMMAND kernel_cache_partitions_test)
