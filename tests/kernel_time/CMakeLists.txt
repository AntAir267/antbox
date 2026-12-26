cmake_minimum_required(VERSION 3.20)
project(kernel_time_test C)
# KeTickCount, KeInterruptTime, KeSystemTime: one clock, 1 ms steps, and the
# time data exports as data. Cross-platform, like tests/kernel_bridge.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_time_test test_main.c)
target_include_directories(kernel_time_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_time_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_time_test COMMAND kernel_time_test)
# On a made host clock (Linux), each in a process of its own: a clock starts at
# its first read.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    foreach(mode uptime sleep detseed)
        add_test(NAME kernel_time_${mode} COMMAND kernel_time_test ${mode})
        # Wrong, an absolute wait lasts hours.
        set_tests_properties(kernel_time_${mode} PROPERTIES TIMEOUT 60)
    endforeach()
endif()
