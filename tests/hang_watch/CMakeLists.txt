# hang_watch - src/kernel/hang_watch.h: when the hang watchdog reports.
cmake_minimum_required(VERSION 3.20)
project(hang_watch_test C)
set(CMAKE_C_STANDARD 11)
add_executable(hang_watch_test test_main.c)
target_include_directories(hang_watch_test PRIVATE ../../src/kernel)
enable_testing()
add_test(NAME hang_watch_test COMMAND hang_watch_test)
