cmake_minimum_required(VERSION 3.24)

execute_process(
    COMMAND "${CONSUMER}" "${PACKAGE}"
    RESULT_VARIABLE _result
    OUTPUT_VARIABLE _stdout
    ERROR_VARIABLE _stderr
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_STRIP_TRAILING_WHITESPACE)
if(NOT _result STREQUAL EXPECTED_EXIT OR NOT _stdout STREQUAL EXPECTED_STDOUT
        OR NOT _stderr STREQUAL EXPECTED_STDERR)
    message(FATAL_ERROR
        "${PACKAGE} returned '${_result}' (expected '${EXPECTED_EXIT}'), "
        "stdout '${_stdout}' (expected '${EXPECTED_STDOUT}'), "
        "stderr '${_stderr}' (expected '${EXPECTED_STDERR}')")
endif()
