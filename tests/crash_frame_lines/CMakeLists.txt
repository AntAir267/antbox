cmake_minimum_required(VERSION 3.20)
project(crash_frame_lines_test C)
# The watchdog says the frame count every 5 s in a diagnostic run, so a log
# shows a frozen game even when it froze too late for a hang report. POSIX.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(crash_frame_lines_test test_main.c)
target_include_directories(crash_frame_lines_test PRIVATE ../../src/kernel)
target_link_libraries(crash_frame_lines_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME crash_frame_lines_test COMMAND crash_frame_lines_test)
