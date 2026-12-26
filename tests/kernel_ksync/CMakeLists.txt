cmake_minimum_required(VERSION 3.20)
project(kernel_ksync_test C)
# SLists, KQUEUE, KDEVICE_QUEUE, ERWLOCK and KeGetCurrentThread through the
# thunk table (kernel_ksync.c). Cross-platform, like tests/kernel_bridge.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_ksync_test test_main.c)
target_include_directories(kernel_ksync_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_ksync_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_ksync_test COMMAND kernel_ksync_test)
