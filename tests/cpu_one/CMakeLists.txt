cmake_minimum_required(VERSION 3.20)
project(cpu_one_test C)
# Guest threads on the one guest CPU (RECOMP_DEBUG=cpu=one): real host threads
# through the runtime's entry points, each case ordered by the scheduler.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(cpu_one_test test_main.c)
target_include_directories(cpu_one_test PRIVATE ../../src/kernel ../../src)
target_link_libraries(cpu_one_test PRIVATE xboxrecomp)
if(WIN32)
    target_link_libraries(cpu_one_test PRIVATE winmm)
endif()
enable_testing()
add_test(NAME cpu_one_test COMMAND cpu_one_test)
