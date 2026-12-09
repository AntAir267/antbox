cmake_minimum_required(VERSION 3.20)
project(kernel_timer_race_test C)
# KeSetTimerEx against the timer thread's expiry (kernel_bridge.c,
# kernel_set_timer / kernel_fire_timers). Cross-platform, like
# tests/kernel_bridge: the bridge seam and host threads, nothing POSIX-only.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_timer_race_test test_main.c)
target_include_directories(kernel_timer_race_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_timer_race_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_timer_race_test COMMAND kernel_timer_race_test)
# MinGW cross builds: the runtime's own thread-locals (g_eax, g_esp) are
# read in this binary too (cmake/check_tls_refs.cmake; a no-op elsewhere).
xboxrecomp_check_tls_refs(kernel_timer_race_test)
