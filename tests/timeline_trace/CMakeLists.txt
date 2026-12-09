cmake_minimum_required(VERSION 3.20)
project(timeline_trace_test C)
# RECOMP_TRACE=timeline (src/platform/timeline_trace.c) with the platform
# layer's recomp_env library it lives in; tools/perf/timeline.py --check
# then parses the file and verifies the spans nest.
set(CMAKE_C_STANDARD 11)
set(XR_SRC ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
add_subdirectory(${XR_SRC}/platform platform EXCLUDE_FROM_ALL)
add_executable(timeline_trace_test test_main.c)
target_link_libraries(timeline_trace_test PRIVATE recomp_env)
find_package(Python3 COMPONENTS Interpreter)
enable_testing()
set(OUT ${CMAKE_CURRENT_BINARY_DIR}/timeline_test.json)
add_test(NAME timeline_trace_test
         COMMAND timeline_trace_test ${OUT} ${CMAKE_CURRENT_BINARY_DIR}/timeline_wrap.json)
if(Python3_FOUND)
    add_test(NAME timeline_trace_check
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/perf/timeline.py
                     ${OUT} --check --require walk --require hold --require frame --require flip)
    set_tests_properties(timeline_trace_check PROPERTIES DEPENDS timeline_trace_test)
endif()
