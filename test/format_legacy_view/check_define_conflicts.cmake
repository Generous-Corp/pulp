# Proves pulp_legacy_view_check_definitions() refuses the conflicting cases and
# accepts the consistent ones, by configuring define_check/ once per case.
#   -DFIXTURE_DIR=<scratch dir>
if(NOT FIXTURE_DIR)
    message(FATAL_ERROR "FIXTURE_DIR is required")
endif()
set(_src "${CMAKE_CURRENT_LIST_DIR}/define_check")
# name | core interface value | consumer values | expected (pass/refuse)
foreach(_case IN ITEMS
        "core0-consumer1|0|1|refuse"
        "core1-consumer0|1|0|refuse"
        "consumer-both|-|0,1|refuse"
        "core0-consumer0|0|0|pass"
        "no-core-consumer1|-|1|pass")
    string(REPLACE "|" ";" _f "${_case}")
    list(GET _f 0 _name)
    list(GET _f 1 _core)
    list(GET _f 2 _consumer)
    list(GET _f 3 _expected)
    if(_core STREQUAL "-")
        set(_core "")
    endif()
    file(REMOVE_RECURSE "${FIXTURE_DIR}/${_name}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_src}" -B "${FIXTURE_DIR}/${_name}"
            "-DCORE_MODE=${_core}" "-DCONSUMER_MODE=${_consumer}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(_expected STREQUAL "refuse")
        if(_rc EQUAL 0)
            message(FATAL_ERROR "${_name}: configured; expected the conflict to be refused:\n${_out}${_err}")
        endif()
        if(NOT "${_err}" MATCHES "conflicting PULP_FORMAT_LEGACY_VIEW definitions")
            message(FATAL_ERROR "${_name}: failed, but not on the conflict check:\n${_out}${_err}")
        endif()
    elseif(NOT _rc EQUAL 0)
        message(FATAL_ERROR "${_name}: refused a consistent configuration:\n${_out}${_err}")
    endif()
    message(STATUS "${_name}: ${_expected} as expected")
endforeach()
