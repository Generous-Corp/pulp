# pulp_add_header_weight_test (test/support/PulpHeaderWeight.cmake) keeps the
# forbidden-header check in every build and skips only the preprocessed-line
# budget under AddressSanitizer or on a macOS SDK older than 26, which
# preprocesses the same headers to more lines. Script mode: each case configures a tiny project that
# registers one over-budget test and one forbidden-header test, reads the
# registered tests back from CTest's JSON, and runs them.
cmake_minimum_required(VERSION 3.20)

get_filename_component(_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(_base "$ENV{TMPDIR}")
if(NOT _base)
    set(_base "/tmp")
endif()
# A private directory: keep drawing names until mkdir creates a new one.
set(_work "")
foreach(_try RANGE 20)
    string(RANDOM LENGTH 12 _id)
    set(_candidate "${_base}/pulp-header-weight-${_id}")
    if(NOT EXISTS "${_candidate}")
        file(MAKE_DIRECTORY "${_candidate}")
        set(_work "${_candidate}")
        break()
    endif()
endforeach()
if(NOT _work)
    message(FATAL_ERROR "could not create a private scratch directory under ${_base}")
endif()
file(MAKE_DIRECTORY "${_work}/src" "${_work}/inc/bits")
# Stands in for libstdc++, which the check recognises by this header.
file(WRITE "${_work}/inc/bits/c++config.h" "#pragma once\n")
file(WRITE "${_work}/inc/on_libstdcxx.hpp" "#pragma once\n#include <bits/c++config.h>\nint a;\n")
file(WRITE "${_work}/inc/forbidden_probe.hpp" "#pragma once\n")
file(WRITE "${_work}/inc/heavy.hpp" "#pragma once\nint a;\nint b;\nint c;\nint d;\n")
file(WRITE "${_work}/inc/uses_forbidden.hpp" "#pragma once\n#include <forbidden_probe.hpp>\n")
file(WRITE "${_work}/src/CMakeLists.txt" "
cmake_minimum_required(VERSION 3.20)
project(hw_probe CXX)
enable_testing()
set(PULP_ROOT_DIR \"${_root}\")
add_library(hw_usage INTERFACE)
target_include_directories(hw_usage INTERFACE \"${_work}/inc\")
include(\"${_root}/test/support/PulpHeaderWeight.cmake\")
pulp_add_header_weight_test(hw-over-budget HEADER heavy.hpp USAGE hw_usage FORBID nothing-matches MAX_LINES 1)
pulp_add_header_weight_test(hw-forbidden HEADER uses_forbidden.hpp USAGE hw_usage FORBID forbidden_probe MAX_LINES 100000)
pulp_add_header_weight_test(hw-libstdcxx-budget HEADER on_libstdcxx.hpp USAGE hw_usage FORBID nothing-matches MAX_LINES 1 MAX_LINES_LIBSTDCXX 100000)
pulp_add_header_weight_test(hw-libstdcxx-over HEADER on_libstdcxx.hpp USAGE hw_usage FORBID nothing-matches MAX_LINES 100000 MAX_LINES_LIBSTDCXX 1)
pulp_add_header_weight_test(hw-other-library HEADER heavy.hpp USAGE hw_usage FORBID nothing-matches MAX_LINES 1 MAX_LINES_LIBSTDCXX 100000)
")

set_property(GLOBAL PROPERTY HW_FAILURES 0)

# The state of NAME in CTest's JSON listing: ABSENT, or ENABLED or DISABLED.
function(registered_state json name out)
    string(JSON _count ERROR_VARIABLE _e LENGTH "${json}" tests)
    if(_e OR _count EQUAL 0)
        set(${out} ABSENT PARENT_SCOPE)
        return()
    endif()
    math(EXPR _last "${_count} - 1")
    foreach(_i RANGE ${_last})
        string(JSON _name GET "${json}" tests ${_i} name)
        if(_name STREQUAL name)
            set(_state ENABLED)
            string(JSON _plen ERROR_VARIABLE _e2 LENGTH "${json}" tests ${_i} properties)
            if(NOT _e2 AND _plen GREATER 0)
                math(EXPR _plast "${_plen} - 1")
                foreach(_j RANGE ${_plast})
                    string(JSON _pname GET "${json}" tests ${_i} properties ${_j} name)
                    if(_pname STREQUAL "DISABLED")
                        string(JSON _pvalue GET "${json}" tests ${_i} properties ${_j} value)
                        if(_pvalue)
                            set(_state DISABLED)
                        endif()
                    endif()
                endforeach()
            endif()
            set(${out} ${_state} PARENT_SCOPE)
            return()
        endif()
    endforeach()
    set(${out} ABSENT PARENT_SCOPE)
endfunction()

function(fail what why)
    message(STATUS "  FAIL ${what}: ${why}")
    get_property(_f GLOBAL PROPERTY HW_FAILURES)
    math(EXPR _f "${_f} + 1")
    set_property(GLOBAL PROPERTY HW_FAILURES "${_f}")
endfunction()

# Configure with SANITIZER, require both tests registered and enabled, and run
# each: EXPECT_OVER and EXPECT_FORBIDDEN are PASS or FAIL.
# The SDK version is pinned so the verdicts do not depend on the host's SDK.
function(case what sanitizer sdk expect_over expect_forbidden)
    set(_b "${_work}/build-${what}")
    execute_process(COMMAND ${CMAKE_COMMAND} -S ${_work}/src -B ${_b} -DPULP_SANITIZER=${sanitizer}
            -DPULP_HEADER_WEIGHT_SDK_VERSION=${sdk}
        RESULT_VARIABLE _rc OUTPUT_QUIET ERROR_VARIABLE _err)
    execute_process(COMMAND ${CMAKE_CTEST_COMMAND} --test-dir ${_b} --show-only=json-v1
        OUTPUT_VARIABLE _json RESULT_VARIABLE _rc2)
    if(NOT _rc EQUAL 0 OR NOT _rc2 EQUAL 0)
        fail("${what}" "configure/ctest failed: ${_err}")
        return()
    endif()
    foreach(_t hw-over-budget hw-forbidden)
        registered_state("${_json}" ${_t} _state)
        if(NOT _state STREQUAL ENABLED)
            fail("${what}" "${_t} is ${_state}, expected ENABLED")
            return()
        endif()
    endforeach()
    foreach(_t over-budget forbidden)
        execute_process(COMMAND ${CMAKE_CTEST_COMMAND} --test-dir ${_b} -R "^hw-${_t}$"
            RESULT_VARIABLE _run OUTPUT_QUIET ERROR_QUIET)
        if(_run EQUAL 0)
            set(_got PASS)
        else()
            set(_got FAIL)
        endif()
        if(_t STREQUAL over-budget)
            set(_want ${expect_over})
        else()
            set(_want ${expect_forbidden})
        endif()
        if(NOT _got STREQUAL _want)
            fail("${what}" "hw-${_t} ${_got}, expected ${_want}")
            return()
        endif()
    endforeach()
    # A skipped budget has to say that it skipped and why.
    if(ARGC GREATER 5)
        execute_process(COMMAND ${CMAKE_CTEST_COMMAND} --test-dir ${_b} -R "^hw-over-budget$" -V
            OUTPUT_VARIABLE _log ERROR_QUIET)
        if(NOT _log MATCHES "line budget of 1 skipped: ${ARGV5}")
            fail("${what}" "the skip did not print its reason '${ARGV5}'")
            return()
        endif()
    endif()
    message(STATUS "  ok   ${what}")
endfunction()

# Release keeps the line budget and the forbidden-header check.
case("ordinary-build-enforces-both" "" 26.0 FAIL FAIL)
# Under AddressSanitizer only the line budget is skipped. The forbidden-header
# negative control must still fail.
case("address-sanitizer-skips-only-the-line-budget" "address" 26.0 PASS FAIL
    "AddressSanitizer build")
# Other sanitizers keep the budget.
case("undefined-sanitizer-enforces-both" "undefined" 26.0 FAIL FAIL)
# An older macOS SDK skips only the line budget; other platforms never do.
if(APPLE OR CMAKE_HOST_APPLE)
    case("old-macos-sdk-skips-only-the-line-budget" "" 15.5 PASS FAIL
        "macOS SDK 15.5 is older than 26")
endif()

# The libstdc++ budget replaces MAX_LINES only for a libstdc++ TU, in both
# directions.
foreach(_probe "libstdcxx-budget;PASS" "libstdcxx-over;FAIL" "other-library;FAIL")
    list(GET _probe 0 _t)
    list(GET _probe 1 _want)
    execute_process(COMMAND ${CMAKE_CTEST_COMMAND} --test-dir ${_work}/build-ordinary-build-enforces-both
        --no-tests=error -R "^hw-${_t}$" RESULT_VARIABLE _run OUTPUT_QUIET ERROR_QUIET)
    if(_run EQUAL 0)
        set(_got PASS)
    else()
        set(_got FAIL)
    endif()
    if(_got STREQUAL _want)
        message(STATUS "  ok   hw-${_t}")
    else()
        fail("hw-${_t}" "${_got}, expected ${_want}")
    endif()
endforeach()

# The listing reader itself: a test that is not registered is reported absent,
# and an empty listing is never read as a successful case.
execute_process(COMMAND ${CMAKE_CTEST_COMMAND} --test-dir ${_work}/build-ordinary-build-enforces-both
    --show-only=json-v1 OUTPUT_VARIABLE _json)
registered_state("${_json}" hw-not-registered _missing)
if(NOT _missing STREQUAL ABSENT)
    fail("listing-reader" "an unregistered test read as ${_missing}")
endif()
registered_state("{\"tests\": []}" hw-over-budget _empty)
if(NOT _empty STREQUAL ABSENT)
    fail("listing-reader" "an empty listing read as ${_empty}")
endif()

file(REMOVE_RECURSE "${_work}")
get_property(_failures GLOBAL PROPERTY HW_FAILURES)
if(_failures GREATER 0)
    message(FATAL_ERROR "${_failures} header-weight case(s) failed")
endif()
message(STATUS "PASS: PulpHeaderWeight.cmake")
