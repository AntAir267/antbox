cmake_minimum_required(VERSION 3.20)
project(kernel_sched_test C)
# The guest CPU's scheduler is plain logic: this builds it alone, without the
# runtime, and feeds it event lists.
set(CMAKE_C_STANDARD 11)
add_executable(kernel_sched_test test_main.c ../../src/kernel/kernel_sched.c)
target_include_directories(kernel_sched_test PRIVATE ../../src/kernel)
if(MSVC)
    target_compile_options(kernel_sched_test PRIVATE /W4)
else()
    target_compile_options(kernel_sched_test PRIVATE -Wall -Wextra)
endif()
enable_testing()
add_test(NAME kernel_sched COMMAND kernel_sched_test)
