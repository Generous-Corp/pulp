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
# The fixture project is written here rather than kept in the tree, so the
# offline scans of the source tree's CMake files never mistake its stand-in
# executables for Pulp's own.
file(REMOVE_RECURSE "${FIXTURE_DIR}")
set(_src "${FIXTURE_DIR}/src")
file(MAKE_DIRECTORY "${_src}/excluded_dir")
file(WRITE "${_src}/main.c" "int main(void) { return 0; }\n")
file(WRITE "${_src}/CMakeLists.txt"
    "cmake_minimum_required(VERSION 3.24)\n"
    "project(TestsAllBuiltCollect C)\n"
    "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpTestsAllBuilt.cmake\")\n"
    "add_executable(in-all main.c)\n"
    "add_executable(excluded-itself EXCLUDE_FROM_ALL main.c)\n"
    "add_subdirectory(excluded_dir)\n"
    "set_property(GLOBAL PROPERTY PULP_TESTS_ALL_BUILT_EXCLUDED_FILE \"\${CMAKE_BINARY_DIR}/collected.txt\")\n"
    "cmake_language(DEFER DIRECTORY \"\${CMAKE_SOURCE_DIR}\" CALL _pulp_tests_all_built_write)\n")
# A target that opts back into all with a false value (0) from an excluded
# directory.
file(WRITE "${_src}/excluded_dir/CMakeLists.txt"
    "set_property(DIRECTORY PROPERTY EXCLUDE_FROM_ALL TRUE)\n"
    "add_executable(excluded-with-dir ../main.c)\n"
    "add_executable(opted-back ../main.c)\n"
    "set_property(TARGET opted-back PROPERTY EXCLUDE_FROM_ALL 0)\n")
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_src}"
        -B "${FIXTURE_DIR}/build"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "the collector fixture did not configure:\n${_out}${_err}")
endif()
file(STRINGS "${FIXTURE_DIR}/build/collected.txt" _collected)
list(SORT _collected)
set(_expected excluded-itself excluded-with-dir)
if(NOT "${_collected}" STREQUAL "${_expected}")
    message(FATAL_ERROR "the collector listed '${_collected}', expected '${_expected}' "
        "(opted-back sets EXCLUDE_FROM_ALL 0 in an excluded directory; in-all is in all)")
endif()
message(STATUS "tests-all-built-collect: ${_collected}")
