# The Motion-less installed host carries no Motion or view code and loads no
# third-party library; the Motion-composing fixture, built from the same host,
# is the control that shows the check can see Motion when it is there.
foreach(_var MOTIONLESS CONTROL)
    if(NOT EXISTS "${${_var}}")
        message(FATAL_ERROR "${_var} binary is missing: ${${_var}}")
    endif()
endforeach()

function(_symbols binary out)
    execute_process(COMMAND nm -U -j "${binary}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "nm failed on ${binary}:\n${_err}")
    endif()
    set(${out} "${_out}" PARENT_SCOPE)
endfunction()

# Members of the Motion classes as they appear in mangled names; a signature
# that only names ControlMotionExecutorConfig is not Motion code.
set(_motion_pattern
    "N4pulp7inspect15MotionInspector[0-9CD]|N4pulp7inspect21ControlMotionExecutor[0-9CD]|N4pulp7inspect14MotionScrubber[0-9CD]")
_symbols("${CONTROL}" _control)
if(NOT _control MATCHES "${_motion_pattern}")
    message(FATAL_ERROR "control: the Motion-composing fixture shows no Motion symbol, so this check cannot see Motion")
endif()
_symbols("${MOTIONLESS}" _motionless)
if(_motionless MATCHES "${_motion_pattern}")
    string(REGEX MATCH "[^\n]*(${_motion_pattern})[^\n]*" _hit "${_motionless}")
    message(FATAL_ERROR "the Motion-less installed host carries Motion code: ${_hit}")
endif()
# pulp::view and vellum:: as they appear in mangled names.
set(_view_pattern "4pulp4view|6vellum")
if(NOT _control MATCHES "${_view_pattern}")
    message(FATAL_ERROR "control: the Motion-composing fixture shows no view symbol, so this check cannot see view code")
endif()
if(_motionless MATCHES "${_view_pattern}")
    string(REGEX MATCH "[^\n]*(${_view_pattern})[^\n]*" _hit "${_motionless}")
    message(FATAL_ERROR "the Motion-less installed host carries view code: ${_hit}")
endif()

execute_process(COMMAND otool -L "${MOTIONLESS}"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _loads ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "otool failed on ${MOTIONLESS}:\n${_err}")
endif()
string(REPLACE "\n" ";" _lines "${_loads}")
list(REMOVE_AT _lines 0)
foreach(_line IN LISTS _lines)
    string(STRIP "${_line}" _line)
    if(_line STREQUAL "")
        continue()
    endif()
    if(NOT _line MATCHES "^(/usr/lib/|/System/Library/)")
        message(FATAL_ERROR "the Motion-less installed host loads a non-system library: ${_line}")
    endif()
endforeach()
message(STATUS "the Motion-less installed host carries no Motion or view code and loads system libraries only")
