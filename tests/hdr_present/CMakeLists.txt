# hdr_present - the Vulkan presenter's frame on its way to the window
# (fb_present_vulkan.c: fbv_upload, post_run), without a window: the video
# overlay and the title's gamma ramp over HDR10 and SDR frames, and a frame of
# the other kind just after an HDR switch. Built in by src/video; exit 77
# (skipped) without a Vulkan device.
add_executable(hdr_present_test test_main.c)
target_link_libraries(hdr_present_test PRIVATE xboxrecomp)
target_include_directories(hdr_present_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/../../src/video
    ${CMAKE_CURRENT_LIST_DIR}/../../src
    ${CMAKE_CURRENT_LIST_DIR}/../../src/platform
    ${CMAKE_CURRENT_LIST_DIR}/../../src/kernel
    ${CMAKE_CURRENT_LIST_DIR}/../../third_party/smaa)
target_compile_options(hdr_present_test PRIVATE -include ${XR_VK_DYN_H})
enable_testing()
add_test(NAME hdr_present COMMAND hdr_present_test)
set_tests_properties(hdr_present PROPERTIES SKIP_RETURN_CODE 77)
