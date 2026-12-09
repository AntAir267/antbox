cmake_minimum_required(VERSION 3.20)
project(apu_xgscnt_test C)
# NV_PAPU_XGSCNT counts 48 kHz samples from what the title wrote
# (src/apu/apu_core.c, mcpx_apu_xgscnt_advance). From cdetv 144473ba6 (MIT).
# Two arms: samples (the model) must pass; wall (RECOMP_DEBUG=apu_xgscnt_wall,
# the old ns / 100 read) is the negative control and must fail a check.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(apu_xgscnt_test test_main.c)
target_include_directories(apu_xgscnt_test PRIVATE
    ../../src/apu ../../src/platform ../../src)
target_link_libraries(apu_xgscnt_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME apu_xgscnt_samples COMMAND apu_xgscnt_test)
add_test(NAME apu_xgscnt_wall COMMAND apu_xgscnt_test)
set_tests_properties(apu_xgscnt_wall PROPERTIES
    ENVIRONMENT "APU_XGSCNT_ARM=wall;RECOMP_DEBUG=apu_xgscnt_wall")
