cmake_minimum_required(VERSION 3.20)
project(usb_ohci_wake_test C)
# The OHCI controller thread answers a filled control list and an
# acknowledged done queue at once, not on its next 4 ms tick (src/usb/ohci.c,
# s_wake). Drives the registers through xbox_OhciDirect, so no fault is
# needed; a host where the model is off exits 77 (skipped).
set(CMAKE_C_STANDARD 11)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_subdirectory(../.. runtime)

# The guest window needs an XBE header to map; the synthetic one is enough.
set(TEST_XBE ${CMAKE_CURRENT_BINARY_DIR}/test.xbe)
add_custom_command(OUTPUT ${TEST_XBE}
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/mkxbe.py ${TEST_XBE}
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/mkxbe.py)
add_custom_target(usb_ohci_wake_xbe ALL DEPENDS ${TEST_XBE})

add_executable(usb_ohci_wake_test test_main.c)
add_dependencies(usb_ohci_wake_test usb_ohci_wake_xbe)
target_include_directories(usb_ohci_wake_test PRIVATE
    ../../src/kernel ../../src/usb ../../src)
target_link_libraries(usb_ohci_wake_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME usb_ohci_wake_test COMMAND usb_ohci_wake_test ${TEST_XBE})
set_tests_properties(usb_ohci_wake_test PROPERTIES SKIP_RETURN_CODE 77)
