cmake_minimum_required(VERSION 3.20)
project(win32_event_posix_test C)
# The Win32 event shim on a POSIX host (src/platform/win32_compat.c): only
# the platform library, no guest memory and no kernel.
if(WIN32)
    message(FATAL_ERROR "This regression covers the POSIX event shim")
endif()
set(CMAKE_C_STANDARD 11)
add_subdirectory(../../src/platform platform)
add_executable(win32_event_posix_test test_main.c)
target_include_directories(win32_event_posix_test PRIVATE ../../src/platform)
target_link_libraries(win32_event_posix_test PRIVATE platform m)
enable_testing()
add_test(NAME win32_event_posix_test COMMAND win32_event_posix_test)
