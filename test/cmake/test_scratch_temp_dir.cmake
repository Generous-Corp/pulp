# test_scratch_temp_dir.cmake: pulp_pick_temp_dir() chooses TMPDIR, then
# TEMP, then TMP, falls back to /tmp only on POSIX, and refuses on Windows
# when none is set. Run with cmake -P on any host; the platform is a parameter.

cmake_minimum_required(VERSION 3.25)
include("${CMAKE_CURRENT_LIST_DIR}/pulp_scratch_temp_dir.cmake")

function(_expect name expected_dir expected_error)
    pulp_pick_temp_dir(_dir _error ${ARGN})
    if(NOT _dir STREQUAL expected_dir OR NOT _error STREQUAL expected_error)
        message(FATAL_ERROR "${name}: got dir '${_dir}' error '${_error}', "
            "expected dir '${expected_dir}' error '${expected_error}'")
    endif()
    message(STATUS "scratch temp dir: ${name}: ok")
endfunction()

set(_none_error "none of TMPDIR, TEMP or TMP is set, so there is no temporary directory to use")
_expect("Windows, TMPDIR unset, TEMP set" "C:/Users/pulp/AppData/Local/Temp" ""
    WINDOWS TRUE TMPDIR "" TEMP "C:\\Users\\pulp\\AppData\\Local\\Temp" TMP "")
_expect("Windows, only TMP set" "D:/scratch" ""
    WINDOWS TRUE TMPDIR "" TEMP "" TMP "D:\\scratch")
_expect("Windows, none set, refuses" "" "${_none_error}"
    WINDOWS TRUE TMPDIR "" TEMP "" TMP "")
_expect("POSIX, TMPDIR wins over TEMP" "/var/folders/xy/T" ""
    WINDOWS FALSE TMPDIR "/var/folders/xy/T" TEMP "/other" TMP "")
_expect("POSIX, none set, /tmp" "/tmp" ""
    WINDOWS FALSE TMPDIR "" TEMP "" TMP "")
message(STATUS "scratch temp dir: ok")
