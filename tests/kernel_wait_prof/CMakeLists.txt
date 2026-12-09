cmake_minimum_required(VERSION 3.20)
project(kernel_wait_prof_test C)
set(CMAKE_C_STANDARD 11)
# The wait profiler's table (wait_prof.c) needs only the C library; nothing
# of the runtime is built.
add_executable(kernel_wait_prof_test test_main.c ../../src/kernel/wait_prof.c)
target_include_directories(kernel_wait_prof_test PRIVATE ../../src/kernel)
enable_testing()
add_test(NAME kernel_wait_prof COMMAND kernel_wait_prof_test)
