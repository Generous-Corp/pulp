# test_control_capability_markers_nested.cmake: the marker guard sees a marker
# in a nested directory and in a non-.cpp file.
#
# Copies inspect/ into the build tree, then runs test_control_capability_markers
# against the copy twice: unchanged it must pass (the control), and with a
# misspelled marker in inspect/src/nested/deeper/host.mm it must fail and name
# that file.
#
# Inputs: PULP_SOURCE_DIR, WORK_DIR.

cmake_minimum_required(VERSION 3.25)

foreach(_input PULP_SOURCE_DIR WORK_DIR)
    if(NOT ${_input})
        message(FATAL_ERROR "test_control_capability_markers_nested: ${_input} is required")
    endif()
endforeach()

set(_root "${WORK_DIR}/inspect")
file(REMOVE_RECURSE "${WORK_DIR}")
file(COPY "${PULP_SOURCE_DIR}/inspect" DESTINATION "${WORK_DIR}")
set(_guard "${PULP_SOURCE_DIR}/test/cmake/test_control_capability_markers.cmake")

function(_run_guard out_rc out_text)
    execute_process(COMMAND "${CMAKE_COMMAND}" -DPULP_SOURCE_DIR=${PULP_SOURCE_DIR}
            -DMARKER_SCAN_ROOT=${_root} -P "${_guard}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    set(${out_rc} "${_rc}" PARENT_SCOPE)
    set(${out_text} "${_out}${_err}" PARENT_SCOPE)
endfunction()

_run_guard(_rc _text)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "control: the guard failed on an unchanged copy of inspect/:\n${_text}")
endif()

file(MAKE_DIRECTORY "${_root}/src/nested/deeper")
file(WRITE "${_root}/src/nested/deeper/host.mm"
    "static const char markers[] = \"PULP_INSPECT_CAPABILITY_SEQUENCER_TRANSPORT_READ_V1\\0\";\n")
_run_guard(_rc _text)
if(_rc EQUAL 0)
    message(FATAL_ERROR "the guard passed with a misspelled marker in src/nested/deeper/host.mm")
endif()
if(NOT _text MATCHES "src/nested/deeper/host\\.mm: PULP_INSPECT_CAPABILITY_SEQUENCER_TRANSPORT_READ_V1")
    message(FATAL_ERROR "the guard failed without naming the nested file:\n${_text}")
endif()
file(REMOVE_RECURSE "${WORK_DIR}")
message(STATUS "control capability markers: a nested .mm marker is checked")
