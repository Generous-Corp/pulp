# pulp_scratch_temp_dir.cmake: a private scratch directory in the system
# temporary directory, for test files that must live outside the source tree.
#
# The temporary root is shared with other local users, so a scratch directory
# there is created atomically under a name nobody can predict and checked to be
# this user's own, mode 0700, before anything is written into it.
#
# Each path is taken as one argument, never expanded as a list, so a path that
# holds a `;` stays whole.

# pulp_pick_temp_dir(<out> <error_out> <windows> <tmpdir> <temp> <tmp>)
# picks TMPDIR, then TEMP, then TMP. On Windows the backslashes of the chosen
# value become `/`; elsewhere a backslash is an ordinary character and is kept.
# With none set it falls back to /tmp on POSIX only; on Windows it sets
# <error_out> instead of guessing a directory that may not exist there. The
# values are passed in rather than read here, so the choice can be checked for
# either platform on any host.
function(pulp_pick_temp_dir out error_out windows tmpdir temp tmp)
    set(${error_out} "" PARENT_SCOPE)
    foreach(_name tmpdir temp tmp)
        set(_value "${${_name}}")
        if(NOT "${_value}" STREQUAL "")
            if(windows)
                # Not file(TO_CMAKE_PATH): it would read `;` and, off Windows,
                # `:` as list separators.
                string(REPLACE "\\" "/" _value "${_value}")
            endif()
            set(${out} "${_value}" PARENT_SCOPE)
            return()
        endif()
    endforeach()
    if(windows)
        set(${out} "" PARENT_SCOPE)
        set(${error_out}
            "none of TMPDIR, TEMP or TMP is set, so there is no temporary directory to use"
            PARENT_SCOPE)
        return()
    endif()
    set(${out} "/tmp" PARENT_SCOPE)
endfunction()

# pulp_temp_root_outside(<error_out> <root> <source>): empty when the
# canonical temporary root is outside the canonical source tree, else why not.
# Checked before anything is created under the root.
function(pulp_temp_root_outside error_out root source)
    set(${error_out} "" PARENT_SCOPE)
    file(REAL_PATH "${root}" _root)
    file(REAL_PATH "${source}" _source)
    string(FIND "${_root}/" "${_source}/" _at)
    if(_at EQUAL 0)
        set(${error_out} "the temporary root ${_root} is inside the source tree ${_source}"
            PARENT_SCOPE)
    endif()
endfunction()

# pulp_verify_private_dir(<error_out> <dir>): empty when <dir> is a real
# directory owned by the current user with mode 0700 (POSIX), else why not.
function(pulp_verify_private_dir error_out dir)
    set(${error_out} "" PARENT_SCOPE)
    if(IS_SYMLINK "${dir}" OR NOT IS_DIRECTORY "${dir}")
        set(${error_out} "${dir} is not a real directory" PARENT_SCOPE)
        return()
    endif()
    if(WIN32)
        return()
    endif()
    execute_process(COMMAND id -u OUTPUT_VARIABLE _uid OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _rc)
    if(APPLE)
        set(_stat stat -f "%u %Lp" "${dir}")
    else()
        set(_stat stat -c "%u %a" "${dir}")
    endif()
    execute_process(COMMAND ${_stat} OUTPUT_VARIABLE _info OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _rc2)
    if(NOT _rc EQUAL 0 OR NOT _rc2 EQUAL 0)
        set(${error_out} "cannot read the owner and mode of ${dir}" PARENT_SCOPE)
        return()
    endif()
    if(NOT _info STREQUAL "${_uid} 700")
        set(${error_out}
            "${dir} is not private: owner and mode '${_info}', expected '${_uid} 700'"
            PARENT_SCOPE)
    endif()
endfunction()

# pulp_make_private_dir(<out> <error_out> <root> <prefix>): creates a new
# directory <root>/<prefix>XXXXXX that did not exist before, under a random
# name, and checks it is private. POSIX uses mktemp -d (atomic, mode 0700).
# Windows creates a random name only after checking it does not exist; the
# temporary root there is per user.
function(pulp_make_private_dir out error_out root prefix)
    set(${out} "" PARENT_SCOPE)
    set(${error_out} "" PARENT_SCOPE)
    if(WIN32)
        foreach(_attempt RANGE 1 20)
            string(RANDOM LENGTH 12 ALPHABET "abcdefghijklmnopqrstuvwxyz0123456789" _suffix)
            set(_dir "${root}/${prefix}${_suffix}")
            if(NOT EXISTS "${_dir}")
                file(MAKE_DIRECTORY "${_dir}")
                break()
            endif()
            set(_dir "")
        endforeach()
        if(NOT _dir)
            set(${error_out} "could not create a new directory in ${root}" PARENT_SCOPE)
            return()
        endif()
    else()
        execute_process(COMMAND mktemp -d "${root}/${prefix}XXXXXX"
            OUTPUT_VARIABLE _dir ERROR_VARIABLE _err RESULT_VARIABLE _rc
            OUTPUT_STRIP_TRAILING_WHITESPACE)
        if(NOT _rc EQUAL 0 OR "${_dir}" STREQUAL "")
            set(${error_out} "mktemp -d in ${root} failed: ${_err}" PARENT_SCOPE)
            return()
        endif()
    endif()
    pulp_verify_private_dir(_why "${_dir}")
    if(_why)
        set(${error_out} "${_why}" PARENT_SCOPE)
        return()
    endif()
    set(${out} "${_dir}" PARENT_SCOPE)
endfunction()

# pulp_scratch_temp_dir(<out> <source>): a new private scratch directory in
# this process's temporary root, which must be outside <source>. Stops with
# the reason when it cannot be made.
function(pulp_scratch_temp_dir out source)
    pulp_pick_temp_dir(_root _error "${WIN32}" "$ENV{TMPDIR}" "$ENV{TEMP}" "$ENV{TMP}")
    if(_error)
        message(FATAL_ERROR "pulp_scratch_temp_dir: ${_error}")
    endif()
    pulp_temp_root_outside(_error "${_root}" "${source}")
    if(_error)
        message(FATAL_ERROR "pulp_scratch_temp_dir: ${_error}")
    endif()
    file(REAL_PATH "${_root}" _root)
    pulp_make_private_dir(_dir _error "${_root}" "pulp-create-")
    if(_error)
        message(FATAL_ERROR "pulp_scratch_temp_dir: ${_error}")
    endif()
    set(${out} "${_dir}" PARENT_SCOPE)
endfunction()
