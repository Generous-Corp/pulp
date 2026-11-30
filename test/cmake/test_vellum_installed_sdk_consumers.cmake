# Runs every installed-SDK consumer test (cmake-*-sdk-consumer) against a tree
# built with PULP_UI_FROM_VELLUM_IN_TREE, so each one installs a Vellum-mode SDK
# and builds its consumer from it.
#
# A tree configured in that mode cannot register those tests yet: they need the
# test suite, and a tests-on configure in the mode is still refused. So the
# commands are read from REGISTRY_DIR, a default-mode tree configured from the
# same source with tests on (configure only), and run with MODE_BUILD_DIR in
# place of its build directory. Once the mode configures with tests on, the
# ctest registrations run there directly and this driver goes.
#
#   -DPULP_SOURCE_DIR   the source tree both build directories were configured from
#   -DMODE_BUILD_DIR    a fully built tree configured with PULP_UI_FROM_VELLUM_IN_TREE
#   -DREGISTRY_DIR      a default-mode tree configured with PULP_BUILD_TESTS=ON
#
# Every consumer must pass, except the ones listed below, each with the reason
# it cannot run in the mode yet. A listed consumer that is no longer registered
# fails the driver, so the list cannot go stale.
foreach(_input PULP_SOURCE_DIR MODE_BUILD_DIR REGISTRY_DIR)
    if(NOT DEFINED ${_input} OR "${${_input}}" STREQUAL "")
        message(FATAL_ERROR "${_input} is required")
    endif()
endforeach()

function(_cache_value dir name out)
    file(STRINGS "${dir}/CMakeCache.txt" _line REGEX "^${name}:[A-Z]+=")
    string(REGEX REPLACE "^[^=]*=" "" _value "${_line}")
    set(${out} "${_value}" PARENT_SCOPE)
endfunction()

_cache_value("${MODE_BUILD_DIR}" PULP_UI_FROM_VELLUM_IN_TREE _mode)
if(NOT _mode)
    message(FATAL_ERROR "MODE_BUILD_DIR '${MODE_BUILD_DIR}' is not configured with PULP_UI_FROM_VELLUM_IN_TREE")
endif()
_cache_value("${REGISTRY_DIR}" PULP_BUILD_TESTS _tests)
_cache_value("${REGISTRY_DIR}" PULP_UI_FROM_VELLUM_IN_TREE _registry_mode)
if(NOT _tests OR _registry_mode)
    message(FATAL_ERROR "REGISTRY_DIR '${REGISTRY_DIR}' must be a default-mode tree configured with tests on")
endif()
foreach(_dir "${MODE_BUILD_DIR}" "${REGISTRY_DIR}")
    _cache_value("${_dir}" CMAKE_HOME_DIRECTORY _home)
    get_filename_component(_home "${_home}" REALPATH)
    get_filename_component(_source "${PULP_SOURCE_DIR}" REALPATH)
    if(NOT _home STREQUAL _source)
        message(FATAL_ERROR "'${_dir}' was configured from '${_home}', not from PULP_SOURCE_DIR")
    endif()
endforeach()

# <test>|<lift>|<reason>[|<unbuilt target>]. Consumers that do not run against
# the mode tree yet. <lift> names the cutover row or fix that brings each back,
# or "permanent". When an entry names an unbuilt target, the exclusion holds
# only while that target is on PULP_VELLUM_IN_TREE_UNBUILT_TARGETS: once it
# leaves, the driver fails until the consumer runs. Entries must not contain a
# semicolon, which would split them.
set(_not_in_mode
    "cmake-view-audio-sdk-consumer|permanent|registers only when Pulp's own pulp-view-audio is built, which the mode serves from Vellum. The mode SDK's Pulp::vellum-audio link is covered by the installed-SDK smoke, but nothing in the mode covers this test's subject, a design-imported meter after register_audio_widgets"
    "cmake-gpu-audio-sdk-consumer|the GPU owner-walk fix (vellum-move/plans/2026-11-30-gpunam-vellum-editor-port.md)|a GPU-audio plug-in with the default Vellum editor links two GPU device layers, which the owner walk refuses"
    "cmake-control-sdk-consumer|row 2b follow-up (pulp#13146)|requires Pulp::inspect-ui-runtime, which the mode does not build yet, and then the control broker daemon test binary, which only a tests-on build produces. The installed-SDK smoke checks the exported control composition instead|pulp-inspect-ui-runtime"
    "cmake-g2-processor-restore-sdk-consumer|row 7 (tests-on in the mode)|its consumer test reads fixtures that only a tests-on build produces (it fails the same way against a default-mode tests-off build)"
    "cmake-graph-patch-sdk-consumer|row 7 (tests-on in the mode)|its parity step reads fixtures that only a tests-on build produces (it fails the same way against a default-mode tests-off build)"
    "cmake-g9-isolated-clap-sdk-consumer|row 7 (tests-on in the mode)|needs pulp-isolated-clap-fixture.clap, which only a tests-on build produces")
include("${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumUiInTree.cmake")
set(_unbuilt_names "")
foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_UNBUILT_TARGETS)
    string(REGEX REPLACE "\\|.*" "" _unbuilt_name "${_entry}")
    list(APPEND _unbuilt_names "${_unbuilt_name}")
endforeach()
foreach(_entry IN LISTS _not_in_mode)
    string(REPLACE "|" ";" _fields "${_entry}")
    list(LENGTH _fields _field_count)
    if(_field_count LESS 3 OR _field_count GREATER 4)
        message(FATAL_ERROR "malformed exclusion '${_entry}' (a semicolon in a reason?)")
    endif()
    if(_field_count EQUAL 4)
        list(GET _fields 0 _name)
        list(GET _fields 3 _waits_on)
        if(NOT _waits_on IN_LIST _unbuilt_names)
            message(FATAL_ERROR "${_name} is excluded while ${_waits_on} does not build in the "
                "mode, but ${_waits_on} is no longer on PULP_VELLUM_IN_TREE_UNBUILT_TARGETS: run it "
                "and remove the exclusion")
        endif()
    endif()
endforeach()

execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --show-only=json-v1
    WORKING_DIRECTORY "${REGISTRY_DIR}"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _json ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "ctest could not list the registry's tests:\n${_err}")
endif()
string(JSON _count LENGTH "${_json}" tests)
math(EXPR _last "${_count} - 1")
set(_consumers "")
foreach(_i RANGE 0 ${_last})
    string(JSON _name GET "${_json}" tests ${_i} name)
    if(_name MATCHES "^cmake-.*sdk-consumer$")
        list(APPEND _consumers "${_i}|${_name}")
    endif()
endforeach()
list(LENGTH _consumers _consumer_count)
# Control: the registry lists the consumers at all (20 when this was written).
if(_consumer_count LESS 10)
    message(FATAL_ERROR "the registry lists only ${_consumer_count} sdk-consumer tests; it is not a tests-on tree")
endif()

set(_names "")
foreach(_entry IN LISTS _consumers)
    string(REGEX REPLACE "^[0-9]+\\|" "" _name "${_entry}")
    list(APPEND _names "${_name}")
endforeach()
foreach(_entry IN LISTS _not_in_mode)
    string(REGEX REPLACE "\\|.*" "" _name "${_entry}")
    if(NOT _name IN_LIST _names)
        message(FATAL_ERROR "${_name} is listed as not running in the mode but is no longer registered; remove it from the list")
    endif()
endforeach()

set(_passed "")
set(_failed "")
set(_skipped "")
foreach(_entry IN LISTS _consumers)
    string(REGEX MATCH "^[0-9]+" _i "${_entry}")
    string(REGEX REPLACE "^[0-9]+\\|" "" _name "${_entry}")
    set(_reason "")
    foreach(_listed IN LISTS _not_in_mode)
        if(_listed MATCHES "^${_name}\\|([^|]*)\\|([^|]*)")
            set(_reason "${CMAKE_MATCH_2} (lifts with: ${CMAKE_MATCH_1})")
        endif()
    endforeach()
    if(_reason)
        message(STATUS "not run in the mode: ${_name}: ${_reason}")
        list(APPEND _skipped "${_name}")
        continue()
    endif()
    string(JSON _argc LENGTH "${_json}" tests ${_i} command)
    math(EXPR _argl "${_argc} - 1")
    set(_command "")
    foreach(_a RANGE 0 ${_argl})
        string(JSON _arg GET "${_json}" tests ${_i} command ${_a})
        string(REPLACE "${REGISTRY_DIR}" "${MODE_BUILD_DIR}" _arg "${_arg}")
        list(APPEND _command "${_arg}")
    endforeach()
    set(_workdir "${MODE_BUILD_DIR}")
    string(JSON _props ERROR_VARIABLE _no_props GET "${_json}" tests ${_i} properties)
    if(NOT _no_props)
        string(JSON _propc LENGTH "${_props}")
        math(EXPR _propl "${_propc} - 1")
        foreach(_p RANGE 0 ${_propl})
            string(JSON _pname GET "${_props}" ${_p} name)
            if(_pname STREQUAL "WORKING_DIRECTORY")
                string(JSON _workdir GET "${_props}" ${_p} value)
                string(REPLACE "${REGISTRY_DIR}" "${MODE_BUILD_DIR}" _workdir "${_workdir}")
            endif()
        endforeach()
    endif()
    file(MAKE_DIRECTORY "${_workdir}")
    string(TIMESTAMP _start "%s")
    execute_process(COMMAND ${_command} WORKING_DIRECTORY "${_workdir}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    string(TIMESTAMP _end "%s")
    math(EXPR _secs "${_end} - ${_start}")
    if(_rc EQUAL 0)
        message(STATUS "pass: ${_name} (${_secs} s)")
        list(APPEND _passed "${_name}")
    else()
        message(STATUS "FAIL: ${_name} (${_secs} s):\n${_out}${_err}")
        list(APPEND _failed "${_name}")
    endif()
endforeach()

list(LENGTH _passed _pass_count)
list(LENGTH _skipped _skip_count)
if(_failed)
    message(FATAL_ERROR "sdk-consumer tests failed against the Vellum-mode SDK: ${_failed}")
endif()
message(STATUS "vellum-mode sdk consumers: ${_pass_count} of ${_consumer_count} passed, ${_skip_count} not run in the mode (listed)")
