# test_scratch_temp_dir.cmake: the private scratch directory the
# standalone-template consumer test uses (pulp_scratch_temp_dir.cmake).
#
#   - pulp_pick_temp_dir() takes TMPDIR, then TEMP, then TMP; turns
#     backslashes into `/` on Windows only; keeps a path holding `;` whole;
#     falls back to /tmp on POSIX only and refuses on Windows when none is set.
#     The platform is a parameter, so both are checked on any host.
#   - pulp_temp_root_outside() refuses a temporary root inside the source tree,
#     and nothing is created there.
#   - pulp_make_private_dir() makes a new mode-0700 directory of this user's
#     under a fresh random name; pulp_verify_private_dir() refuses a directory
#     others can write and a symlink.
#   - A failure in the consumer test removes its scratch directory after
#     keeping its diagnostics in the build tree.
#
# Inputs: PULP_SOURCE_DIR, WORK_DIR (a build-tree directory this test owns,
# which may be inside the checkout). The fixtures that must sit outside the
# source tree go in a private directory in the system temporary root, removed
# at the end.

cmake_minimum_required(VERSION 3.25)
foreach(_required PULP_SOURCE_DIR WORK_DIR)
    if(NOT ${_required})
        message(FATAL_ERROR "test_scratch_temp_dir: ${_required} is required")
    endif()
endforeach()
include("${CMAKE_CURRENT_LIST_DIR}/pulp_scratch_temp_dir.cmake")
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")
# WORK_DIR is in the build tree, which can be inside the checkout, so the
# acceptance and allocation fixtures go in a private directory of their own
# in the system temporary root. WORK_DIR keeps only build-tree files.
pulp_scratch_temp_dir(_private "${PULP_SOURCE_DIR}")

# <condition> is if() syntax in one string, evaluated as written.
function(_check name condition)
    cmake_language(EVAL CODE "
        if(${condition})
            set(_ok TRUE)
        else()
            set(_ok FALSE)
        endif()")
    if(NOT _ok)
        message(FATAL_ERROR "scratch temp dir: ${name}: failed (${condition})")
    endif()
    message(STATUS "scratch temp dir: ${name}: ok")
endfunction()

function(_expect_pick name expected_dir expected_error windows tmpdir temp tmp)
    pulp_pick_temp_dir(_dir _error "${windows}" "${tmpdir}" "${temp}" "${tmp}")
    if(NOT "${_dir}" STREQUAL "${expected_dir}" OR NOT "${_error}" STREQUAL "${expected_error}")
        message(FATAL_ERROR "scratch temp dir: ${name}: got dir '${_dir}' error '${_error}', "
            "expected dir '${expected_dir}' error '${expected_error}'")
    endif()
    message(STATUS "scratch temp dir: ${name}: ok")
endfunction()

# ── Choosing the temporary root ─────────────────────────────────────────────
set(_none "none of TMPDIR, TEMP or TMP is set, so there is no temporary directory to use")
_expect_pick("Windows, TMPDIR unset, TEMP set" "C:/Users/pulp/AppData/Local/Temp" ""
    TRUE "" "C:\\Users\\pulp\\AppData\\Local\\Temp" "")
_expect_pick("Windows, only TMP set" "D:/scratch" "" TRUE "" "" "D:\\scratch")
_expect_pick("Windows, none set, refuses" "" "${_none}" TRUE "" "" "")
_expect_pick("POSIX, TMPDIR wins over TEMP" "/var/folders/xy/T" "" FALSE "/var/folders/xy/T" "/other" "")
_expect_pick("POSIX, none set, /tmp" "/tmp" "" FALSE "" "" "")
_expect_pick("POSIX, a backslash is kept" "/tmp/odd\\name" "" FALSE "/tmp/odd\\name" "" "")
pulp_pick_temp_dir(_semi _semi_error FALSE "/tmp/a;b" "" "")
string(LENGTH "${_semi}" _semi_length)
_check("POSIX, a path holding ';' stays whole" "_semi_length EQUAL 8")

# ── The root must be outside the source tree, checked before creating ───────
set(_inside_root "${PULP_SOURCE_DIR}/test")
file(GLOB _before "${_inside_root}/pulp-create-*")
pulp_temp_root_outside(_why "${_inside_root}" "${PULP_SOURCE_DIR}")
string(FIND "${_why}" "is inside the source tree" _found)
_check("a root inside the source tree is refused" "NOT _found EQUAL -1")
file(GLOB _after "${_inside_root}/pulp-create-*")
_check("nothing was created under a refused root" "\"${_before}\" STREQUAL \"${_after}\"")
pulp_temp_root_outside(_why "${_private}" "${PULP_SOURCE_DIR}")
_check("a root outside the source tree is accepted" "\"${_why}\" STREQUAL \"\"")

# ── A new private directory, and refusing one that is not ───────────────────
pulp_make_private_dir(_a _error_a "${_private}" "pulp-create-")
pulp_make_private_dir(_b _error_b "${_private}" "pulp-create-")
_check("a private directory is created" "_a AND NOT _error_a AND IS_DIRECTORY \"${_a}\"")
_check("each allocation gets a new name" "NOT \"${_a}\" STREQUAL \"${_b}\"")
pulp_verify_private_dir(_why "${_a}")
_check("it is this user's, mode 0700" "\"${_why}\" STREQUAL \"\"")
if(NOT WIN32)
    set(_open "${_private}/open")
    file(MAKE_DIRECTORY "${_open}")
    execute_process(COMMAND chmod 0777 "${_open}")
    pulp_verify_private_dir(_why "${_open}")
    string(FIND "${_why}" "is not private" _found)
    _check("a directory others can write is refused" "NOT _found EQUAL -1")
    file(CREATE_LINK "${_a}" "${_private}/link" SYMBOLIC)
    pulp_verify_private_dir(_why "${_private}/link")
    string(FIND "${_why}" "is not a real directory" _found)
    _check("a symlink to a private directory is refused" "NOT _found EQUAL -1")
endif()

# ── The consumer test cleans up after a failure ─────────────────────────────
# Forced to fail right after it made its scratch directory, before any SDK
# work; PULP_CLI only has to exist for that.
set(_build "${WORK_DIR}/build")
file(MAKE_DIRECTORY "${_build}")
execute_process(COMMAND "${CMAKE_COMMAND}"
        -DPULP_BUILD_DIR=${_build} -DPULP_SOURCE_DIR=${PULP_SOURCE_DIR}
        -DPULP_CLI=${CMAKE_COMMAND} -DPULP_TEST_FAIL_AFTER_SCRATCH=1
        -P "${CMAKE_CURRENT_LIST_DIR}/test_create_standalone_templates_sdk_consumer.cmake"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
string(REGEX MATCH "scratch projects in ([^\n]+)" _match "${_out}${_err}")
set(_scratch "${CMAKE_MATCH_1}")
_check("the forced failure fails the test" "NOT _rc EQUAL 0")
_check("it named its scratch directory" "NOT \"${_scratch}\" STREQUAL \"\"")
_check("the scratch directory is removed after the failure" "NOT EXISTS \"${_scratch}\"")
set(_kept "${_build}/create-standalone-templates-sdk-consumer")
file(READ "${_kept}/failure.log" _failure)
string(FIND "${_failure}" "forced failure" _found)
_check("the failure message is kept in the build tree" "NOT _found EQUAL -1")
_check("the scratch logs are kept in the build tree" "EXISTS \"${_kept}/scratch-marker.log\"")

file(REMOVE_RECURSE "${WORK_DIR}" "${_private}")
message(STATUS "scratch temp dir: ok")
