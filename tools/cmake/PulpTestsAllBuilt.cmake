# Registers tests-all-built (tools/scripts/check_tests_all_built.py): after a
# full build, every catch_discover_tests() executable that `all` builds must
# exist, so a test target that fails to compile or link fails the check
# instead of reading as "Not Run".
#
# Scope: catch-discovered executables only. They are found through CTest's own
# registration: catch_discover_tests(<target>) appends
# <binary dir>/<target>-<hash>_include.cmake to that directory's
# TEST_INCLUDE_FILES. When the top-level directory finishes configuring, every
# directory's list is read and the build system writes, per configuration,
# which of those targets `all` builds and where each one's file lands:
#
#   build-dir<TAB><CMAKE_BINARY_DIR>
#   required<TAB><target><TAB>$<TARGET_FILE:target>   in all for this config
#   excluded<TAB><target>                             EXCLUDE_FROM_ALL true
#   unresolved<TAB><include file>   a Catch include file naming no executable
#   other<TAB><include file>        another kind of test include file
#
# Exclusion is resolved for the configuration the way the build resolves it
# (_pulp_tests_all_built_excluded): a directory added with EXCLUDE_FROM_ALL, a
# target's own false value such as 0 there, and a generator expression in the
# property each land where `all` puts them.
include_guard(GLOBAL)

function(_pulp_tests_all_built_includes dir out)
    get_property(_files DIRECTORY "${dir}" PROPERTY TEST_INCLUDE_FILES)
    get_property(_children DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    foreach(_child IN LISTS _children)
        _pulp_tests_all_built_includes("${_child}" _below)
        list(APPEND _files ${_below})
    endforeach()
    set(${out} "${_files}" PARENT_SCOPE)
endfunction()

# Whether `all` leaves the target out, as a condition for the configuration,
# resolved the way the generators resolve it: the target's own
# EXCLUDE_FROM_ALL decides when it is set, whatever its value (0 in an excluded
# directory is back in all), and is evaluated as a generator expression, which
# $<TARGET_PROPERTY> alone does not do. Unset, the target is out of all when
# its directory or any directory above it is EXCLUDE_FROM_ALL; a directory
# added that way does not set the property on its targets.
function(_pulp_tests_all_built_excluded target out)
    get_property(_own_set TARGET "${target}" PROPERTY EXCLUDE_FROM_ALL SET)
    if(_own_set)
        set(${out}
            "$<BOOL:$<TARGET_GENEX_EVAL:${target},$<TARGET_PROPERTY:${target},EXCLUDE_FROM_ALL>>>"
            PARENT_SCOPE)
        return()
    endif()
    get_target_property(_dir "${target}" SOURCE_DIR)
    set(_excluded 0)
    while(_dir)
        get_property(_dir_excluded DIRECTORY "${_dir}" PROPERTY EXCLUDE_FROM_ALL)
        if(_dir_excluded)
            set(_excluded 1)
            break()
        endif()
        get_property(_dir DIRECTORY "${_dir}" PROPERTY PARENT_DIRECTORY)
    endwhile()
    set(${out} "${_excluded}" PARENT_SCOPE)
endfunction()

# Deferred calls expand their arguments when they run, not when they are
# scheduled, so the output path travels in a global property.
function(_pulp_tests_all_built_write)
    get_property(_output GLOBAL PROPERTY PULP_TESTS_ALL_BUILT_LIST)
    _pulp_tests_all_built_includes("${CMAKE_SOURCE_DIR}" _includes)
    list(REMOVE_DUPLICATES _includes)
    set(_targets "")
    set(_content "build-dir\t${CMAKE_BINARY_DIR}\n")
    foreach(_file IN LISTS _includes)
        get_filename_component(_name "${_file}" NAME)
        if(NOT _name MATCHES "^(.+)-[0-9a-f]+_include\\.cmake$")
            string(APPEND _content "other\t${_file}\n")
            continue()
        endif()
        set(_target "${CMAKE_MATCH_1}")
        if(NOT TARGET "${_target}")
            string(APPEND _content "unresolved\t${_file}\n")
            continue()
        endif()
        get_target_property(_type "${_target}" TYPE)
        if(NOT _type STREQUAL "EXECUTABLE")
            string(APPEND _content "unresolved\t${_file}\n")
            continue()
        endif()
        list(APPEND _targets "${_target}")
    endforeach()
    list(REMOVE_DUPLICATES _targets)
    list(SORT _targets)
    foreach(_target IN LISTS _targets)
        _pulp_tests_all_built_excluded("${_target}" _excluded)
        string(APPEND _content
            "$<${_excluded}:excluded\t${_target}\n>"
            "$<$<NOT:${_excluded}>:required\t${_target}\t$<TARGET_FILE:${_target}>\n>")
    endforeach()
    file(GENERATE OUTPUT "${_output}" CONTENT "${_content}")
endfunction()

# Schedules the list for the whole tree. The output path may carry $<CONFIG>.
function(pulp_tests_all_built_generate output)
    set_property(GLOBAL PROPERTY PULP_TESTS_ALL_BUILT_LIST "${output}")
    cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _pulp_tests_all_built_write)
endfunction()

# The list for this build tree; any tree with tests writes it, so the check can
# also be run by hand where it is not registered.
set(PULP_TESTS_ALL_BUILT_LIST "${CMAKE_BINARY_DIR}/tests-all-built-$<CONFIG>.txt")

function(pulp_register_tests_all_built)
    set(_list "${PULP_TESTS_ALL_BUILT_LIST}")
    add_test(NAME tests-all-built
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_SOURCE_DIR}/tools/scripts/check_tests_all_built.py"
            --build-dir "${CMAKE_BINARY_DIR}" --list "${_list}"
            --expect pulp-test-state)
    add_test(NAME check-tests-all-built-selftest
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_check_tests_all_built.py")
    set_tests_properties(tests-all-built check-tests-all-built-selftest PROPERTIES
        LABELS "cmake" TIMEOUT 120)
endfunction()
