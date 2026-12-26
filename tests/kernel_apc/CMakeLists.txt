cmake_minimum_required(VERSION 3.20)
project(kernel_apc_test C)
# Guest APCs through the thunk table: NtQueueApcThread, KeInitializeApc /
# KeInsertQueueApc, a file read's completion routine, and the alertable
# waits that run them. Cross-platform, like tests/kernel_bridge.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_apc_test test_main.c)
target_include_directories(kernel_apc_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_apc_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_apc_test COMMAND kernel_apc_test)
