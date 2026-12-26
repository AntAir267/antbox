# Cross-compile for Windows x86-64 with Zig's bundled clang, lld and mingw-w64 (UCRT): one
# download-free folder instead of a MinGW install. tools/win/deps.sh writes the small wrapper
# programs this names (CMake wants a compiler that is one program, not "zig cc").
#
#   cmake -S . -B build-win -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/zig-mingw-x86_64.cmake
#         -DXR_WINDEPS=<the prefix tools/win/deps.sh made>
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
if(NOT XR_WINDEPS AND DEFINED ENV{XR_WINDEPS})
    set(XR_WINDEPS "$ENV{XR_WINDEPS}")
endif()
set(XR_WINDEPS "${XR_WINDEPS}" CACHE PATH "tools/win/deps.sh's prefix")
# try_compile projects read this file again.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES XR_WINDEPS)
set(CMAKE_C_COMPILER "${XR_WINDEPS}/bin/zig-cc")
set(CMAKE_CXX_COMPILER "${XR_WINDEPS}/bin/zig-c++")
set(CMAKE_AR "${XR_WINDEPS}/bin/zig-ar" CACHE FILEPATH "")
set(CMAKE_RANLIB "${XR_WINDEPS}/bin/zig-ranlib" CACHE FILEPATH "")
set(CMAKE_RC_COMPILER "${XR_WINDEPS}/bin/zig-rc" CACHE FILEPATH "")
# Nothing of the build machine's own /usr may be found for the target.
set(CMAKE_FIND_ROOT_PATH "${XR_WINDEPS}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
