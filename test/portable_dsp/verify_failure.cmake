execute_process(COMMAND ${EMULATOR} "${RUNNER}" --inject-coefficient-error
    RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE summary TIMEOUT 30)
if(NOT status STREQUAL "1" OR NOT output MATCHES "fir-convolution,44100,impulse,FAIL,0.125,")
    message(FATAL_ERROR "Coefficient error was not rejected: ${status}\n${output}\n${summary}")
endif()
execute_process(COMMAND ${EMULATOR} "${RUNNER}" --unknown
    RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE summary TIMEOUT 30)
if(NOT status STREQUAL "2" OR NOT summary MATCHES "usage:")
    message(FATAL_ERROR "Unknown option was not rejected: ${status}")
endif()
