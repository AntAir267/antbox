cmake_minimum_required(VERSION 3.20)
project(thread_end_posix_test C)
# What an ended thread leaves behind, read from /proc: Linux only.
# From spriteice/xboxrecomp 703b5e8, tests/thread_end (MIT).
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "This regression covers the POSIX thread shim on Linux")
endif()
set(CMAKE_C_STANDARD 11)
add_subdirectory(../../src/platform platform)
add_executable(thread_end_posix_test test_main.c)
target_include_directories(thread_end_posix_test PRIVATE ../../src/platform)
target_link_libraries(thread_end_posix_test PRIVATE platform m)
enable_testing()
add_test(NAME thread_end_posix_test COMMAND thread_end_posix_test)
