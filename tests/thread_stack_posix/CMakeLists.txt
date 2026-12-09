cmake_minimum_required(VERSION 3.20)
project(thread_stack_posix_test C)
# A guest thread's host stack and alternate signal stack: Linux only.
# From BeyondTomrrow/xboxrecomp 62057cf1 (MIT).
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "This regression covers the POSIX thread shim on Linux")
endif()
set(CMAKE_C_STANDARD 11)
add_subdirectory(../../src/platform platform)
add_executable(thread_stack_posix_test test_main.c)
target_include_directories(thread_stack_posix_test PRIVATE ../../src/platform)
target_link_libraries(thread_stack_posix_test PRIVATE platform m)
enable_testing()
add_test(NAME thread_stack_posix_test COMMAND thread_stack_posix_test)
