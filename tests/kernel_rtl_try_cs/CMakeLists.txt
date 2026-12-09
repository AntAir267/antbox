cmake_minimum_required(VERSION 3.20)
project(kernel_rtl_try_cs_test C)
# RtlTryEnterCriticalSection against Enter and Leave through the bridge.
# Cross-platform: the bridge and the critical-section shadows are the same
# code on both hosts. From apexJCL/xboxrecomp 86658bc (MIT).
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_rtl_try_cs_test test_main.c)
target_include_directories(kernel_rtl_try_cs_test PRIVATE ../../src/kernel ../../src)
target_link_libraries(kernel_rtl_try_cs_test PRIVATE xboxrecomp)
if(WIN32)
    target_link_libraries(kernel_rtl_try_cs_test PRIVATE winmm)
endif()
enable_testing()
add_test(NAME kernel_rtl_try_cs_test COMMAND kernel_rtl_try_cs_test)
