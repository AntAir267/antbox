cmake_minimum_required(VERSION 3.20)
project(kernel_timer_period_posix_test C)
# A periodic KeSetTimerEx keeps its rate when it fires late. Moves the
# guest clock (xbox_TimeWarpTo); the real memory model, hence POSIX.
if(WIN32)
    message(FATAL_ERROR "This regression uses the POSIX mapping path")
endif()
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_timer_period_posix_test test_main.c)
target_include_directories(kernel_timer_period_posix_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_timer_period_posix_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_timer_period_posix_test
         COMMAND kernel_timer_period_posix_test
                 ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
