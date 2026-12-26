# Every C test folder in one build, on Linux: the runtime once, then each folder,
# those that build alone too. tools/ci/stub.sh builds and runs it:
#   cmake -S tests -B build/tests -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang
#   ninja -C build/tests && ctest --test-dir build/tests
# A new folder is in it by being there. One that cannot be has a line and a reason in
# LEFT_OUT; a test that cannot be relied on yet, one in tools/ci/stub.sh (NOT_RUN).
cmake_minimum_required(VERSION 3.20)
project(xboxrecomp_tests C CXX)
enable_testing()
set(LEFT_OUT
    stubgame                      # tests/stubgame/run.sh: needs the recompiler's output
    hdr_equiv                     # Objective-C, on a Mac
    idex_channel kernel_dispatch kernel_irql_abi kernel_physical_address mmio_decode
    xaudio2)                      # Windows
find_package(Vulkan QUIET)
if(NOT Vulkan_FOUND)
    list(APPEND LEFT_OUT vk_dyn)    # Vulkan's headers
endif()
# tests/fuzz runs its regress/ inputs, by the replay engine, which any compiler has; the
# sanitizers are a package of their own (libclang-rt-*-dev), so it is left out without them.
set(FUZZ_ENGINE replay CACHE STRING "libfuzzer or replay")
include(CheckCSourceCompiles)
set(CMAKE_REQUIRED_FLAGS "-fsanitize=address,undefined")
check_c_source_compiles("int main(void) { return 0; }" XR_HAVE_SANITIZERS)
unset(CMAKE_REQUIRED_FLAGS)
if(NOT XR_HAVE_SANITIZERS)
    list(APPEND LEFT_OUT fuzz)
endif()
get_filename_component(XR_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
add_subdirectory(${XR_ROOT} runtime)

# The folders the runtime's own lists have already.
function(xr_added dir out)
    get_property(xr_subs DIRECTORY ${dir} PROPERTY SUBDIRECTORIES)
    set(xr_all ${xr_subs})
    foreach(xr_sub ${xr_subs})
        xr_added(${xr_sub} xr_more)
        list(APPEND xr_all ${xr_more})
    endforeach()
    set(${out} ${xr_all} PARENT_SCOPE)
endfunction()
xr_added(${XR_ROOT} XR_ADDED)

# A folder that builds alone adds the runtime, or a part of it, itself: it is there.
macro(add_subdirectory dir)
    get_filename_component(xr_dir "${dir}" ABSOLUTE)
    string(FIND "${xr_dir}/" "${XR_ROOT}/tests/" xr_at)
    if(xr_at EQUAL 0)
        _add_subdirectory(${dir} ${ARGN})
    endif()
endmacro()

# Folders with no project() that the runtime's lists add only on some machines.
set(SOMETIMES
    d3d11_backend_smoke d3d8_smoke d3dcompile_smoke                      # Windows
    overlay_shot                                                         # a Mac
    nv2a_backend_smoke d3d8_glsl_split hdr_present vk_prewarm            # Vulkan's or glslang's headers
    input_joystick input_keyboard_sdl input_pad_claim input_rumble_sdl)  # SDL2
file(GLOB xr_lists CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/*/CMakeLists.txt)
foreach(xr_list ${xr_lists})
    get_filename_component(xr_dir ${xr_list} DIRECTORY)
    get_filename_component(xr_name ${xr_dir} NAME)
    file(STRINGS ${xr_list} xr_alone REGEX "^[ \t]*[Pp][Rr][Oo][Jj][Ee][Cc][Tt][ \t]*\\(")
    if(xr_alone AND NOT xr_dir IN_LIST XR_ADDED AND NOT xr_name IN_LIST LEFT_OUT)
        add_subdirectory(${xr_dir} ${xr_name})
    elseif(NOT xr_alone AND NOT xr_dir IN_LIST XR_ADDED)
        if(NOT xr_name IN_LIST SOMETIMES)
            message(FATAL_ERROR "tests/${xr_name} is in no build: it has no project(), and the"
                                " runtime's lists do not add it here (see SOMETIMES)")
        endif()
        list(APPEND LEFT_OUT ${xr_name})
    endif()
endforeach()
message(STATUS "test folders left out: ${LEFT_OUT}")
