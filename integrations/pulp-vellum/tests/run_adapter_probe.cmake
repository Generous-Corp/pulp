# Runs the Vellum SDK's GPU adapter probe and checks both its exit status and
# its one-line JSON result, since a ctest PASS_REGULAR_EXPRESSION alone ignores
# the exit status callers rely on.
#   cmake -DPROBE=<path> -DEXPECT_RC=<n> -DEXPECT_REGEX=<regex> [-DARGS=<arg>] -P run_adapter_probe.cmake
foreach(_required PROBE EXPECT_RC EXPECT_REGEX)
    if(NOT DEFINED ${_required})
        message(FATAL_ERROR "run_adapter_probe: ${_required} is required")
    endif()
endforeach()
execute_process(COMMAND "${PROBE}" ${ARGS}
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc STREQUAL "${EXPECT_RC}")
    message(FATAL_ERROR "${PROBE} ${ARGS} exited ${_rc}, expected ${EXPECT_RC}:\n${_out}${_err}")
endif()
if(NOT _out MATCHES "${EXPECT_REGEX}")
    message(FATAL_ERROR "${PROBE} ${ARGS} printed no /${EXPECT_REGEX}/:\n${_out}${_err}")
endif()
message(STATUS "${PROBE} ${ARGS}: exit ${_rc}, ${_out}")
