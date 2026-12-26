cmake_minimum_required(VERSION 3.20)
project(win32_lazy_cs_posix_test C)
# The POSIX shim's first use of a zeroed CRITICAL_SECTION from many threads
# at once (win32_compat.c cs_lazy).
if(WIN32)
    message(FATAL_ERROR "This regression covers the POSIX shim")
endif()
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(win32_lazy_cs_posix_test test_main.c)
target_include_directories(win32_lazy_cs_posix_test PRIVATE ../../src/kernel)
target_link_libraries(win32_lazy_cs_posix_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME win32_lazy_cs_posix_test COMMAND win32_lazy_cs_posix_test)
