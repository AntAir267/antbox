cmake_minimum_required(VERSION 3.20)
project(thread_prio_posix_test C)
# RECOMP_DEBUG=thread_prio (kernel_thread.c, win32_compat.c): a guest thread
# at priority -2 spinning on the guest core gets almost none of it while a
# normal guest thread there runs. Linux only (SCHED_IDLE).
if(WIN32)
    message(FATAL_ERROR "This regression covers the Linux host classes")
endif()
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(thread_prio_posix_test test_main.c)
target_include_directories(thread_prio_posix_test PRIVATE ../../src/kernel ../../src)
target_link_libraries(thread_prio_posix_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME thread_prio_posix_test COMMAND thread_prio_posix_test)
