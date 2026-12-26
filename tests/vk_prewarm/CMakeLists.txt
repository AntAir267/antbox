# vk_prewarm - the pipeline pre-warm of the Vulkan backend (test_vk.c) and of
# the native renderer (test_nvr.c), and the caches they save: what is read
# again for a new program, a full shader table, the way out while the pre-warm
# runs, a save that fails. Each test compiles its backend in, with small
# tables. Built in by src/d3d; exit 77 (skipped) without a Vulkan device.
foreach(t vk nvr)
    add_executable(vk_prewarm_${t} test_${t}.c)
    target_link_libraries(vk_prewarm_${t} PRIVATE xboxrecomp)
    target_include_directories(vk_prewarm_${t} PRIVATE
        ${CMAKE_CURRENT_LIST_DIR}/../../src/d3d
        ${CMAKE_CURRENT_LIST_DIR}/../../src/kernel
        ${CMAKE_CURRENT_LIST_DIR}/../../src
        ${CMAKE_CURRENT_LIST_DIR}/../../src/platform)
    target_compile_options(vk_prewarm_${t} PRIVATE -include ${XR_VK_DYN_H})
endforeach()
enable_testing()
set(W ${CMAKE_CURRENT_BINARY_DIR}/work)
add_test(NAME vk_prewarm_tables COMMAND vk_prewarm_vk tables ${W})
add_test(NAME vk_prewarm_quit COMMAND vk_prewarm_vk quit ${W})
add_test(NAME vk_prewarm_quit_slow COMMAND vk_prewarm_vk slow ${W})
add_test(NAME vk_prewarm_native COMMAND vk_prewarm_nvr ${CMAKE_CURRENT_BINARY_DIR}/work_nvr)
# "tables" leaves the key list the other two start from.
set_tests_properties(vk_prewarm_tables PROPERTIES FIXTURES_SETUP vk_prewarm_list)
set_tests_properties(vk_prewarm_quit vk_prewarm_quit_slow PROPERTIES
    FIXTURES_REQUIRED vk_prewarm_list RESOURCE_LOCK vk_prewarm_list)
set_tests_properties(vk_prewarm_tables vk_prewarm_quit vk_prewarm_quit_slow vk_prewarm_native
    PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
