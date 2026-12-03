# Registers tests-all-built (tools/scripts/check_tests_all_built.py): after a
# full build, every registered test must have an executable to run, so a test
# whose target fails to compile or link fails instead of reading as "Not Run".
# Targets left out of `all` are written to a file when the top-level directory
# finishes, so the check can ignore them.
include_guard(GLOBAL)

function(_pulp_tests_all_built_collect dir out)
    set(_excluded "")
    get_property(_dir_excluded DIRECTORY "${dir}" PROPERTY EXCLUDE_FROM_ALL)
    get_property(_targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
    foreach(_target IN LISTS _targets)
        get_target_property(_type "${_target}" TYPE)
        if(NOT _type STREQUAL "EXECUTABLE")
            continue()
        endif()
        get_target_property(_flag "${_target}" EXCLUDE_FROM_ALL)
        if(_flag OR (_dir_excluded AND NOT _flag STREQUAL "OFF" AND NOT _flag STREQUAL "FALSE"))
            list(APPEND _excluded "${_target}")
        endif()
    endforeach()
    get_property(_children DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    foreach(_child IN LISTS _children)
        _pulp_tests_all_built_collect("${_child}" _below)
        list(APPEND _excluded ${_below})
    endforeach()
    set(${out} "${_excluded}" PARENT_SCOPE)
endfunction()

# Deferred calls expand their arguments when they run, not when they are
# scheduled, so the file name travels in a global property.
function(_pulp_tests_all_built_write)
    get_property(file GLOBAL PROPERTY PULP_TESTS_ALL_BUILT_EXCLUDED_FILE)
    _pulp_tests_all_built_collect("${CMAKE_SOURCE_DIR}" _excluded)
    list(SORT _excluded)
    list(JOIN _excluded "\n" _text)
    file(WRITE "${file}.tmp" "${_text}\n")
    file(COPY_FILE "${file}.tmp" "${file}" ONLY_IF_DIFFERENT)
endfunction()

function(pulp_register_tests_all_built)
    set(_file "${CMAKE_BINARY_DIR}/tests-all-built-excluded.txt")
    set_property(GLOBAL PROPERTY PULP_TESTS_ALL_BUILT_EXCLUDED_FILE "${_file}")
    cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _pulp_tests_all_built_write)
    add_test(NAME tests-all-built
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_SOURCE_DIR}/tools/scripts/check_tests_all_built.py"
            --build-dir "${CMAKE_BINARY_DIR}" --excluded "${_file}")
    add_test(NAME check-tests-all-built-selftest
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_check_tests_all_built.py")
    set_tests_properties(tests-all-built check-tests-all-built-selftest PROPERTIES
        LABELS "cmake" TIMEOUT 120)
endfunction()
