cmake_minimum_required(VERSION 3.20)
project(kernel_nt_timer_test C)
# NtCreateTimer / NtSetTimerEx through the bridge seam (kernel_bridge.c) and
# the waitable timer behind them (win32_compat.c on POSIX). Cross-platform.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_nt_timer_test test_main.c)
target_include_directories(kernel_nt_timer_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_nt_timer_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_nt_timer_test COMMAND kernel_nt_timer_test)
xboxrecomp_check_tls_refs(kernel_nt_timer_test)
