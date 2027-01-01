# No test entry point for A2 may ship: fails when ARCHIVE holds an A2 symbol
# made for tests, or any that runs A2 without a calibration.
#
# The three allowed names read private provider state. None of them submits
# work or skips a check.
set(_allowed "a2_callbacks_for_testing|pump_a2_callbacks_for_testing|read_a2_position_for_testing")

execute_process(COMMAND "${NM}" "${ARCHIVE}"
    RESULT_VARIABLE _result OUTPUT_VARIABLE _symbols ERROR_VARIABLE _error)
if(NOT _result EQUAL 0)
    message(FATAL_ERROR "cannot read ${ARCHIVE}: ${_error}")
endif()
# An archive without the session was misread, and would pass for no reason.
if(NOT _symbols MATCHES "GpuA2Session")
    message(FATAL_ERROR "${ARCHIVE} shows no A2 session")
endif()
string(REGEX MATCHALL "[^ \n]*(_for_testing|[Uu]ncalibrated)[^ \n]*" _names "${_symbols}")
list(REMOVE_DUPLICATES _names)
set(_bad "")
foreach(_name IN LISTS _names)
    if((_name MATCHES "a2_|A2[A-Z]" OR _name MATCHES "[Uu]ncalibrated")
       AND NOT _name MATCHES "[0-9](${_allowed})E")
        string(APPEND _bad "\n  ${_name}")
    endif()
endforeach()
if(_bad)
    message(FATAL_ERROR "test-only A2 symbols in ${ARCHIVE}:${_bad}")
endif()

if(CMAKE_HOST_UNIX)
    execute_process(COMMAND strings "${ARCHIVE}" OUTPUT_VARIABLE _text COMMAND_ERROR_IS_FATAL ANY)
    if(SESSIONS)
        if(NOT _symbols MATCHES "GpuAudioSession" OR NOT _text MATCHES "arrival_due_next")
            message(FATAL_ERROR "Preview archive lacks the GPU audio writer")
        endif()
    elseif(_symbols MATCHES "GpuAudioSession|SessionArrivals|session_arrivals|gpu_audio_session[.]" OR
           _text MATCHES "PulpGPU|arrival_due_next|worst_sampled_worker_us|prepared_a2_refusal")
        message(FATAL_ERROR "Default archive contains GPU audio session diagnostics")
    endif()
endif()
