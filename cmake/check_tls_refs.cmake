# xboxrecomp_check_tls_refs(<target>): after a MinGW link, fail the build if
# the executable reads a thread-local variable through its global address
# (tools/check_tls_refs.py: a `.refptr.<name>` load of a .tls symbol reads
# the TLS template, not the thread's copy; MinGW GCC 16 did that at -O3 for
# g_fp_stack in HP3-Recompiled, MIT). A port calls it on its game target:
#
#     target_link_libraries(my_game PRIVATE xboxrecomp)
#     xboxrecomp_check_tls_refs(my_game)
#
# A no-op except on MinGW (MSVC reaches TLS through its own sequence, and
# ELF/Mach-O have no .refptr), without Python 3, or with
# XBOXRECOMP_CHECK_TLS_REFS=OFF. Uses the toolchain's objdump and nm
# (CMAKE_OBJDUMP, CMAKE_NM: the x86_64-w64-mingw32- ones when cross-building).
option(XBOXRECOMP_CHECK_TLS_REFS
       "MinGW: fail a port's build on .refptr reads of thread-local variables" ON)

function(xboxrecomp_check_tls_refs target)
    if(NOT MINGW OR NOT XBOXRECOMP_CHECK_TLS_REFS)
        return()
    endif()
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(NOT Python3_Interpreter_FOUND OR NOT CMAKE_OBJDUMP OR NOT CMAKE_NM)
        message(STATUS "xboxrecomp: no .tls check for ${target} "
                       "(needs Python 3, objdump and nm)")
        return()
    endif()
    get_filename_component(script
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../tools/check_tls_refs.py" ABSOLUTE)
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${Python3_EXECUTABLE} ${script}
                --objdump ${CMAKE_OBJDUMP} --nm ${CMAKE_NM}
                $<TARGET_FILE:${target}>
        COMMENT "check_tls_refs: ${target}"
        VERBATIM)
endfunction()
