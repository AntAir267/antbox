# xbox_nv2a: the frozen D3D11 push-buffer path (nv2a_pgraph_d3d11.c) and the
# reference title's menu push-buffer replay (nv2a_pb_replay.c). Nothing in
# the live runtime calls into it; the Vulkan path is src/kernel/nv2a_pb_*.
# The xemu-derived register handlers, state and register file that used to
# live here (LGPL) were dead code and were removed on 2026-12-09.

add_library(xbox_nv2a STATIC
    nv2a_pgraph_d3d11.c
    nv2a_pb_replay.c
)

target_include_directories(xbox_nv2a PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

if(MSVC)
    target_compile_options(xbox_nv2a PRIVATE
        /W3
        /wd4244
        /wd4146
        /wd4267
    )
    target_compile_definitions(xbox_nv2a PRIVATE
        _CRT_SECURE_NO_WARNINGS
    )
else()
    target_compile_options(xbox_nv2a PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
endif()

target_link_libraries(xbox_nv2a PRIVATE platform)
if(WIN32)
    target_link_libraries(xbox_nv2a PRIVATE kernel32)
endif()

# Built with -fwrapv -fno-strict-aliasing as before (the D3D11 path was
# written against that dialect; frozen code is not re-audited).
if(NOT MSVC)
    target_compile_options(xbox_nv2a PRIVATE -fwrapv -fno-strict-aliasing)
endif()
