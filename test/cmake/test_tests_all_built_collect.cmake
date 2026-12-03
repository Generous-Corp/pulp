# The EXCLUDE_FROM_ALL collector lists exactly the executables left out of
# all: a target's own setting wins whatever its spelling, and a target with
# none takes its directory's.
#   -DPULP_SOURCE_DIR  the source tree
#   -DFIXTURE_DIR      a scratch build directory
foreach(_input PULP_SOURCE_DIR FIXTURE_DIR)
    if(NOT ${_input})
        message(FATAL_ERROR "${_input} is required")
    endif()
endforeach()
file(REMOVE_RECURSE "${FIXTURE_DIR}")
execute_process(COMMAND "${CMAKE_COMMAND}"
        -S "${PULP_SOURCE_DIR}/test/cmake/fixtures/tests_all_built_collect"
        -B "${FIXTURE_DIR}" "-DPULP_SOURCE_DIR=${PULP_SOURCE_DIR}"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "the collector fixture did not configure:\n${_out}${_err}")
endif()
file(STRINGS "${FIXTURE_DIR}/collected.txt" _collected)
list(SORT _collected)
set(_expected excluded-itself excluded-with-dir)
if(NOT "${_collected}" STREQUAL "${_expected}")
    message(FATAL_ERROR "the collector listed '${_collected}', expected '${_expected}' "
        "(opted-back sets EXCLUDE_FROM_ALL 0 in an excluded directory; in-all is in all)")
endif()
message(STATUS "tests-all-built-collect: ${_collected}")
