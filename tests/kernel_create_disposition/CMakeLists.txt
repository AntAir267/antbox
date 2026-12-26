cmake_minimum_required(VERSION 3.20)
project(kernel_create_disposition_test C)
# Cross-platform: xbox_NtCreateFile called directly, so it covers
# the Win32 backend on Windows/Proton and the POSIX one elsewhere.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_create_disposition_test test_main.c)
target_include_directories(kernel_create_disposition_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_create_disposition_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_create_disposition_test COMMAND kernel_create_disposition_test)
