# pulp_scratch_temp_dir.cmake: the system temporary directory for a test's
# scratch files that must live outside the source tree.
#
# pulp_pick_temp_dir(<out> <error_out> WINDOWS <bool> TMPDIR <v> TEMP <v> TMP <v>)
# picks from the given environment values in order: TMPDIR, then TEMP, then
# TMP, with backslashes normalised. When none is set it falls back to /tmp on
# POSIX only; on Windows it sets <error_out> instead of guessing a directory
# that may not exist there. The values are passed in rather than read here, so
# the choice can be checked for either platform on any host.
#
# pulp_scratch_temp_dir(<out>) applies that to this process's environment and
# platform, and stops with the reason when no directory can be chosen.

function(pulp_pick_temp_dir out error_out)
    cmake_parse_arguments(T "" "WINDOWS;TMPDIR;TEMP;TMP" "" ${ARGN})
    set(${error_out} "" PARENT_SCOPE)
    foreach(_value IN ITEMS "${T_TMPDIR}" "${T_TEMP}" "${T_TMP}")
        if(NOT _value STREQUAL "")
            # Not file(TO_CMAKE_PATH): off Windows it reads `:` as a list
            # separator and turns `C:\x` into `C;/x`.
            string(REPLACE "\\" "/" _value "${_value}")
            set(${out} "${_value}" PARENT_SCOPE)
            return()
        endif()
    endforeach()
    if(T_WINDOWS)
        set(${out} "" PARENT_SCOPE)
        set(${error_out}
            "none of TMPDIR, TEMP or TMP is set, so there is no temporary directory to use"
            PARENT_SCOPE)
        return()
    endif()
    set(${out} "/tmp" PARENT_SCOPE)
endfunction()

function(pulp_scratch_temp_dir out)
    pulp_pick_temp_dir(_dir _error WINDOWS "${WIN32}"
        TMPDIR "$ENV{TMPDIR}" TEMP "$ENV{TEMP}" TMP "$ENV{TMP}")
    if(_error)
        message(FATAL_ERROR "pulp_scratch_temp_dir: ${_error}")
    endif()
    set(${out} "${_dir}" PARENT_SCOPE)
endfunction()
