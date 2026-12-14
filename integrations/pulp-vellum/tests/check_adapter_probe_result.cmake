# run_adapter_probe.cmake against recorded probe output: a well-formed pass
# and empty-adapter fail are accepted, and output that only resembles one
# (a count that merely starts with 0, a string where a number belongs, two
# result lines, a wrong verdict or reason, no JSON at all) is refused.
#   cmake -DRUNNER=<run_adapter_probe.cmake> -DFIXTURE_DIR=<scratch> -P check_adapter_probe_result.cmake
foreach(_required RUNNER FIXTURE_DIR)
    if(NOT DEFINED ${_required})
        message(FATAL_ERROR "${_required} is required")
    endif()
endforeach()
file(REMOVE_RECURSE "${FIXTURE_DIR}")
file(MAKE_DIRECTORY "${FIXTURE_DIR}")
set(_ok_evidence [=["evidence":{"available":true,"fallback":false,"adapter":"GPU"}]=])
set(_pass [=[{"schema":"pulp.gpu-adapter-probe.v1","verdict":"pass","reason":"ok",]=])
string(APPEND _pass "${_ok_evidence}" [=[,"swatches_checked":3,"swatches_mismatched":0}]=])

set(_n 0)
function(_check expect_ok verdict reason body)
    math(EXPR _index "${_n} + 1")
    set(_n ${_index} PARENT_SCOPE)
    set(_file "${FIXTURE_DIR}/case-${_index}.txt")
    file(WRITE "${_file}" "${body}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -DOUTPUT_FILE=${_file} -DEXPECT_RC=0
            -DEXPECT_VERDICT=${verdict} -DEXPECT_REASON=${reason} -P "${RUNNER}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(expect_ok AND NOT _rc EQUAL 0)
        message(FATAL_ERROR "case ${_index} should be accepted:\n${body}\n${_out}${_err}")
    elseif(NOT expect_ok AND _rc EQUAL 0)
        message(FATAL_ERROR "case ${_index} should be refused:\n${body}\n${_out}${_err}")
    endif()
endfunction()

_check(TRUE pass ok "${_pass}\n")
string(REPLACE [=["verdict":"pass","reason":"ok"]=] [=["verdict":"fail","reason":"empty-adapter"]=]
    _fail "${_pass}")
_check(TRUE fail empty-adapter "${_fail}\n")
string(REPLACE [=["swatches_mismatched":0]=] [=["swatches_mismatched":01]=] _bad "${_pass}")
_check(FALSE pass ok "${_bad}")
string(REPLACE [=["swatches_mismatched":0]=] [=["swatches_mismatched":"0"]=] _bad "${_pass}")
_check(FALSE pass ok "${_bad}")
string(REPLACE [=["swatches_mismatched":0]=] [=["swatches_mismatched":2]=] _bad "${_pass}")
_check(FALSE pass ok "${_bad}")
string(REPLACE [=["swatches_checked":3]=] [=["swatches_checked":0]=] _bad "${_pass}")
_check(FALSE pass ok "${_bad}")
# A pass that checked fewer than the probe's three swatches is incomplete.
string(REPLACE [=["swatches_checked":3]=] [=["swatches_checked":1]=] _bad "${_pass}")
_check(FALSE pass ok "${_bad}")
string(REPLACE [=["swatches_checked":3]=] [=["swatches_checked":4]=] _bad "${_pass}")
_check(FALSE pass ok "${_bad}")
# The whole line must be the one object: no trailing tokens or second object.
_check(FALSE pass ok "${_pass} trailing")
_check(FALSE pass ok "${_pass}${_pass}")
_check(FALSE pass ok "${_pass},{}")
# A key may occur once; CMake's reader would keep the last of two.
string(REPLACE [=["verdict":"pass"]=] [=["verdict":"fail","verdict":"pass"]=] _bad "${_pass}")
_check(FALSE pass ok "${_bad}")
string(REPLACE [=["swatches_mismatched":0]=] [=["swatches_mismatched":2,"swatches_mismatched":0]=]
    _bad "${_pass}")
_check(FALSE pass ok "${_bad}")
string(REPLACE [=["adapter":"GPU"]=] [=["adapter":"","adapter":"GPU"]=] _bad "${_pass}")
_check(FALSE pass ok "${_bad}")
_check(FALSE pass ok "${_pass}\n${_pass}\n")
_check(FALSE pass ok "${_fail}")
_check(FALSE fail empty-adapter "${_pass}")
string(REPLACE [=["reason":"ok"]=] [=["reason":"okay"]=] _bad "${_pass}")
_check(FALSE pass ok "${_bad}")
string(REPLACE [=["pulp.gpu-adapter-probe.v1"]=] [=["pulp.gpu-adapter-probe.v2"]=] _bad "${_pass}")
_check(FALSE pass ok "${_bad}")
_check(FALSE pass ok [=[verdict":"pass","swatches_mismatched":0]=])
_check(FALSE pass ok "")
message(STATUS "vellum-adapter-probe-result: ok (${_n} cases)")
