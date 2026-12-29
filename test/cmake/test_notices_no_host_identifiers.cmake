# The third-party notices installed with the SDK pass check_no_host_identifiers,
# and its allowance for their public links lets nothing else through.
cmake_minimum_required(VERSION 3.20)

set(_out "${WORK_DIR}/share/pulp/notices")
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${_out}")
execute_process(
    COMMAND "${PYTHON}" "${PULP_SOURCE_DIR}/tools/deps/notices.py" --out "${_out}"
    COMMAND_ERROR_IS_FATAL ANY)

function(scan _result _dir)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" "-DSCAN_DIR=${_dir}"
                -P "${CMAKE_CURRENT_LIST_DIR}/check_no_host_identifiers.cmake"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _stdout ERROR_VARIABLE _stderr)
    set(${_result} "${_rc}" PARENT_SCOPE)
    set(_scan_output "${_stdout}${_stderr}" PARENT_SCOPE)
endfunction()

scan(_rc "${_out}")
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "the generated notices were refused:\n${_scan_output}")
endif()

# Each line is one a notice must not carry, in each file the allowance names.
foreach(_bad IN ITEMS
        "[danielraffel/pulp-planning](https://github.com/danielraffel/pulp-planning)"
        "[danielraffel/v8-builder](https://github.com/danielraffel/pulp-planning)"
        "\"source\": \"https://github.com/danielraffel/choc-private\""
        "built by danielraffel"
        "built in /Users/someone/v8-builder")
    foreach(_file IN ITEMS licenses/v8.txt notices.json)
        set(_probe "${WORK_DIR}/probe")
        file(REMOVE_RECURSE "${_probe}")
        file(MAKE_DIRECTORY "${_probe}/notices/licenses")
        file(WRITE "${_probe}/notices/${_file}" "${_bad}\n")
        scan(_rc "${_probe}")
        if(_rc EQUAL 0)
            message(FATAL_ERROR "accepted in ${_file}: ${_bad}")
        endif()
    endforeach()
endforeach()
message(STATUS "the notices name no host, path or user, and every planted line was refused")
