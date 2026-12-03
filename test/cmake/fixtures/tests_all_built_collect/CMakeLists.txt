# Configure-only fixture for the EXCLUDE_FROM_ALL collector in
# tools/cmake/PulpTestsAllBuilt.cmake: one executable in all, one excluded by
# its own property, one excluded with its directory, and one that opts back
# into all from an excluded directory with a false value (0).
cmake_minimum_required(VERSION 3.24)
project(TestsAllBuiltCollect C)
include("${PULP_SOURCE_DIR}/tools/cmake/PulpTestsAllBuilt.cmake")
add_executable(in-all main.c)
add_executable(excluded-itself EXCLUDE_FROM_ALL main.c)
add_subdirectory(excluded_dir)
set_property(GLOBAL PROPERTY PULP_TESTS_ALL_BUILT_EXCLUDED_FILE "${CMAKE_BINARY_DIR}/collected.txt")
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _pulp_tests_all_built_write)
