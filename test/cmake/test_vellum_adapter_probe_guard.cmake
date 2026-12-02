# pulp_vellum_sdk_adapter_probe() against staged Vellum SDK trees: an intact
# 0.2.5 SDK resolves its probe (the passing control), a 0.2.5 SDK with
# bin/vellum-gpu-adapter-probe removed fails configure with the specific
# message, and a pre-0.2.5 SDK without it resolves to no probe.
#   cmake -DPULP_SOURCE_DIR=<repo> -DFIXTURE_DIR=<scratch> -P test_vellum_adapter_probe_guard.cmake
set(_module "${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumAdapterProbe.cmake")

if(DEFINED CASE_PREFIX)
    include("${_module}")
    pulp_vellum_sdk_adapter_probe(_probe SDK_PREFIX "${CASE_PREFIX}" VERSION "${CASE_VERSION}")
    message(STATUS "probe=[${_probe}]")
    return()
endif()

foreach(_required PULP_SOURCE_DIR FIXTURE_DIR)
    if(NOT DEFINED ${_required})
        message(FATAL_ERROR "${_required} is required")
    endif()
endforeach()
file(REMOVE_RECURSE "${FIXTURE_DIR}")
set(_intact "${FIXTURE_DIR}/intact/sdk")
set(_missing "${FIXTURE_DIR}/missing/sdk")
file(MAKE_DIRECTORY "${_intact}/bin" "${_missing}/bin")
file(WRITE "${_intact}/bin/vellum-gpu-adapter-probe" "#!/bin/sh\n")

function(_run_case prefix version out_rc out_text)
    execute_process(COMMAND "${CMAKE_COMMAND}" -DPULP_SOURCE_DIR=${PULP_SOURCE_DIR}
            -DCASE_PREFIX=${prefix} -DCASE_VERSION=${version}
            -P "${CMAKE_CURRENT_LIST_FILE}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    set(${out_rc} "${_rc}" PARENT_SCOPE)
    set(${out_text} "${_out}${_err}" PARENT_SCOPE)
endfunction()

_run_case("${_intact}" 0.2.5 _rc _text)
if(NOT _rc EQUAL 0 OR NOT _text MATCHES "probe=\\[${_intact}/bin/vellum-gpu-adapter-probe\\]")
    message(FATAL_ERROR "intact 0.2.5 SDK did not resolve its probe (${_rc}):\n${_text}")
endif()

_run_case("${_missing}" 0.2.5 _rc _text)
if(_rc EQUAL 0)
    message(FATAL_ERROR "a 0.2.5 SDK without its probe configured anyway:\n${_text}")
endif()
string(REGEX REPLACE "[ \t\r\n]+" " " _flat "${_text}")
if(NOT _flat MATCHES "The Vellum 0\\.2\\.5 SDK at .* has no bin/vellum-gpu-adapter-probe, which `pulp doctor gpu` reaches through `vellum diagnose-gpu`")
    message(FATAL_ERROR "a 0.2.5 SDK without its probe failed without the specific message:\n${_text}")
endif()

_run_case("${_missing}" 0.2.4 _rc _text)
if(NOT _rc EQUAL 0 OR NOT _text MATCHES "probe=\\[\\]")
    message(FATAL_ERROR "a 0.2.4 SDK without the probe should resolve to none (${_rc}):\n${_text}")
endif()

_run_case("${_intact}" "" _rc _text)
if(_rc EQUAL 0)
    message(FATAL_ERROR "an unknown Vellum version was accepted:\n${_text}")
endif()

message(STATUS "vellum-adapter-probe-guard: ok")
