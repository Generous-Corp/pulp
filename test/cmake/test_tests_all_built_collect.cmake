# End to end for tests-all-built on a small project that registers its tests
# with the real catch_discover_tests(): the list the build writes, the check's
# verdict before and after building `all`, and a link that breaks.
#
# The list must record each catch-discovered executable once, as required or
# excluded the way the build resolves EXCLUDE_FROM_ALL for the configuration:
# a directory added with EXCLUDE_FROM_ALL excludes its targets through the
# target property, a target there that sets 0 is back in all, and a generator
# expression is evaluated rather than read as a nonempty string.
#   -DPULP_SOURCE_DIR  the source tree
#   -DFIXTURE_DIR      a scratch directory
#   -DCATCH_CMAKE      Catch2's extras/Catch.cmake
#   -DPYTHON           a Python 3 interpreter
#   -DGENERATOR        the CMake generator to configure the fixture with
foreach(_input PULP_SOURCE_DIR FIXTURE_DIR CATCH_CMAKE PYTHON GENERATOR)
    if(NOT ${_input})
        message(FATAL_ERROR "${_input} is required")
    endif()
endforeach()
# The fixture project is written here rather than kept in the tree, so the
# offline scans of the source tree's CMake files never mistake its stand-in
# executables for Pulp's own.
file(REMOVE_RECURSE "${FIXTURE_DIR}")
set(_src "${FIXTURE_DIR}/src")
set(_build "${FIXTURE_DIR}/build")
set(_list "${_build}/list-Release.txt")
file(MAKE_DIRECTORY "${_src}/excluded_dir")
file(WRITE "${_src}/main.c" "int main(void) { return 0; }\n")
file(WRITE "${_src}/broken.c"
    "extern int pulp_fixture_missing_symbol(void);\n"
    "int main(void) { return pulp_fixture_missing_symbol(); }\n")
file(WRITE "${_src}/CMakeLists.txt"
    "cmake_minimum_required(VERSION 3.24)\n"
    "project(TestsAllBuiltCollect C)\n"
    "enable_testing()\n"
    "include(\"${CATCH_CMAKE}\")\n"
    "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpTestsAllBuilt.cmake\")\n"
    "function(discover t)\n"
    "  catch_discover_tests(\${t} DISCOVERY_MODE PRE_TEST \${ARGN})\n"
    "endfunction()\n"
    "add_executable(in-all main.c)\n"
    "discover(in-all)\n"
    # Two registrations of one executable are one record.
    "discover(in-all TEST_SPEC [again])\n"
    "add_executable(excluded-itself EXCLUDE_FROM_ALL main.c)\n"
    "discover(excluded-itself)\n"
    "add_executable(genex-false main.c)\n"
    "set_property(TARGET genex-false PROPERTY EXCLUDE_FROM_ALL \"$<CONFIG:NoSuchConfig>\")\n"
    "discover(genex-false)\n"
    "add_executable(genex-true main.c)\n"
    "set_property(TARGET genex-true PROPERTY EXCLUDE_FROM_ALL \"$<NOT:$<CONFIG:NoSuchConfig>>\")\n"
    "discover(genex-true)\n"
    # The stand-in for a test that stops linking.
    "if(BREAK_LINK)\n"
    "  add_executable(links-later broken.c)\n"
    "else()\n"
    "  add_executable(links-later main.c)\n"
    "endif()\n"
    "discover(links-later)\n"
    # Not catch-discovered: out of scope, and never in the list.
    "add_executable(plain-test main.c)\n"
    "add_test(NAME plain-test COMMAND plain-test)\n"
    "set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES \"\${CMAKE_CURRENT_BINARY_DIR}/custom.cmake\")\n"
    "if(WITH_GHOST)\n"
    "  set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES \"\${CMAKE_CURRENT_BINARY_DIR}/ghost-0a1b2c3_include.cmake\")\n"
    "endif()\n"
    "add_subdirectory(excluded_dir EXCLUDE_FROM_ALL)\n"
    "pulp_tests_all_built_generate(\"\${CMAKE_BINARY_DIR}/list-$<CONFIG>.txt\")\n")
file(WRITE "${_src}/excluded_dir/CMakeLists.txt"
    "add_executable(excluded-with-dir ../main.c)\n"
    "discover(excluded-with-dir)\n"
    "add_executable(opted-back ../main.c)\n"
    "set_property(TARGET opted-back PROPERTY EXCLUDE_FROM_ALL 0)\n"
    "discover(opted-back)\n")

function(_configure)
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_src}" -B "${_build}" -G "${GENERATOR}"
            -DCMAKE_BUILD_TYPE=Release ${ARGN}
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "the fixture did not configure:\n${_out}${_err}")
    endif()
endfunction()

function(_check expected_rc label)
    execute_process(COMMAND "${PYTHON}" "${PULP_SOURCE_DIR}/tools/scripts/check_tests_all_built.py"
            --build-dir "${_build}" --list "${_list}" --expect in-all
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL expected_rc)
        message(FATAL_ERROR "${label}: the check exited ${_rc}, expected ${expected_rc}:\n${_out}${_err}")
    endif()
    set(_check_out "${_out}" PARENT_SCOPE)
endfunction()

function(_build)
    execute_process(COMMAND "${CMAKE_COMMAND}" --build "${_build}" --config Release ${ARGN}
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    set(_build_rc "${_rc}" PARENT_SCOPE)
    set(_build_out "${_out}${_err}" PARENT_SCOPE)
endfunction()

# 1. The list, with a Catch include file that names no target.
_configure(-DWITH_GHOST=ON)
file(STRINGS "${_list}" _records)
set(_kinds "")
foreach(_record IN LISTS _records)
    string(REPLACE "\t" ";" _fields "${_record}")
    list(GET _fields 0 _kind)
    if(_kind STREQUAL "build-dir")
        continue()
    endif()
    list(GET _fields 1 _what)
    if(_kind MATCHES "^(other|unresolved)$")
        get_filename_component(_what "${_what}" NAME)
    elseif(_kind STREQUAL "required")
        list(GET _fields 2 _file)
        get_filename_component(_stem "${_file}" NAME_WE)
        if(NOT _stem STREQUAL _what)
            message(FATAL_ERROR "required ${_what} names the file ${_file}")
        endif()
    endif()
    list(APPEND _kinds "${_kind}:${_what}")
endforeach()
list(SORT _kinds)
set(_expected
    excluded:excluded-itself excluded:excluded-with-dir excluded:genex-true
    other:custom.cmake
    required:genex-false required:in-all required:links-later required:opted-back
    unresolved:ghost-0a1b2c3_include.cmake)
if(NOT "${_kinds}" STREQUAL "${_expected}")
    string(REPLACE ";" "\n  " _got "${_kinds}")
    string(REPLACE ";" "\n  " _want "${_expected}")
    message(FATAL_ERROR "the list records\n  ${_got}\nexpected\n  ${_want}")
endif()
_check(1 "an unresolved Catch registration")

# 2. Before anything is built every required executable is missing, and only those.
_configure(-DWITH_GHOST=OFF)
_check(1 "before the build")
foreach(_target in-all genex-false links-later opted-back)
    if(NOT _check_out MATCHES "MISSING ${_target}:")
        message(FATAL_ERROR "before the build the check did not name ${_target}:\n${_check_out}")
    endif()
endforeach()
if(_check_out MATCHES "MISSING (excluded-|genex-true)")
    message(FATAL_ERROR "the check named an excluded target:\n${_check_out}")
endif()

# 3. After building all it passes, and all built none of the excluded targets,
#    so the list agrees with what the build did.
_build()
if(NOT _build_rc EQUAL 0)
    message(FATAL_ERROR "the fixture did not build:\n${_build_out}")
endif()
_check(0 "after building all")
file(GLOB_RECURSE _built "${_build}/*")
set(_built_excluded "${_built}")
list(FILTER _built_excluded INCLUDE REGEX "/(excluded-itself|excluded-with-dir|genex-true)(\\.exe)?$")
set(_built_required "${_built}")
list(FILTER _built_required INCLUDE REGEX "/excluded_dir/opted-back(\\.exe)?$")
if(NOT _built_required)
    message(FATAL_ERROR "control: opted-back was not found among the built files, so the "
        "search for excluded executables proves nothing")
endif()
if(_built_excluded)
    message(FATAL_ERROR "all built targets the list calls excluded: ${_built_excluded}")
endif()

# 4. A test executable that stops linking fails the check.
# links-later was built in step 3, so its executable is still there. A Makefile
# build compares whole-second modification times: the freshly compiled
# broken.c.o can share a second with that executable, and then make sees
# nothing to relink and the build "succeeds". Make that tie certain by touching
# the stale executable, and build from clean so the control cannot depend on
# the clock or the generator.
_configure(-DWITH_GHOST=OFF -DBREAK_LINK=ON)
foreach(_stale "${_build}/links-later" "${_build}/links-later.exe" "${_build}/Release/links-later.exe")
    if(EXISTS "${_stale}")
        file(TOUCH "${_stale}")
        set(_touched_stale TRUE)
    endif()
endforeach()
if(NOT _touched_stale)
    message(FATAL_ERROR "control: the step 3 executable of links-later was not found, "
        "so the stale-output case was not exercised")
endif()
_build(--clean-first)
if(_build_rc EQUAL 0)
    message(FATAL_ERROR "control: the broken link built, so this step proves nothing")
endif()
_check(1 "after links-later stopped linking")
if(NOT _check_out MATCHES "MISSING links-later:")
    message(FATAL_ERROR "the check did not name links-later:\n${_check_out}")
endif()
message(STATUS "tests-all-built-collect: list, before/after build and broken link all as expected")
