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

foreach(fault IN ITEMS fft-scale alias)
    execute_process(COMMAND ${EMULATOR} "${RUNNER}" "--inject-${fault}-error"
        RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE summary TIMEOUT 30)
    if(fault STREQUAL "fft-scale")
        set(pattern "fft-builtin-dft-scale,44100,n2,FAIL,")
    else()
        set(pattern "halfband-gain,44100,stop30,FAIL,")
    endif()
    if(NOT status STREQUAL "1" OR NOT output MATCHES "${pattern}")
        message(FATAL_ERROR "${fault} error was not rejected: ${status}\n${summary}")
    endif()
endforeach()
