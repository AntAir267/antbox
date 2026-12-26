cmake_minimum_required(VERSION 3.20)
project(win32_clock_posix_test C)
# The POSIX shim's timed waits against a wall clock that is set back
# (win32_compat.c, W32_CLOCK). Linux: the test supplies its own
# clock_gettime to move CLOCK_REALTIME.
if(WIN32 OR APPLE)
    message(FATAL_ERROR "This regression covers the Linux POSIX shim")
endif()
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(win32_clock_posix_test test_main.c)
target_include_directories(win32_clock_posix_test PRIVATE ../../src/kernel)
target_link_libraries(win32_clock_posix_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME win32_clock_posix_test COMMAND win32_clock_posix_test)
