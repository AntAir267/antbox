cmake_minimum_required(VERSION 3.20)
project(kernel_name_case_test C)
# Cross-platform: the xbox_Nt* file calls made directly, so it covers
# the Win32 backend on Windows/Proton and the POSIX one elsewhere.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_name_case_test test_main.c)
target_include_directories(kernel_name_case_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_name_case_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_name_case_test COMMAND kernel_name_case_test)
