# The Vellum SDK adapter-probe guard, through the registration the pulp-vellum
# tests directory really uses (integrations/pulp-vellum/tests/
# adapter_probe_tests.cmake), configured against staged SDK trees:
# - an intact 0.2.5 SDK configures and registers both probe ctests (the
#   passing control);
# - a 0.2.5 SDK with bin/vellum-gpu-adapter-probe removed fails configure with
#   the specific message, so a missing probe can never drop the tests silently;
# - the tests directory includes that registration file.
# The guard function itself is also checked for a pre-0.2.5 SDK, an empty
# version, and the probe's name on Windows and elsewhere, whatever host runs
# this.
#   cmake -DPULP_SOURCE_DIR=<repo> -DFIXTURE_DIR=<scratch> -P test_vellum_adapter_probe_guard.cmake
foreach(_required PULP_SOURCE_DIR FIXTURE_DIR)
    if(NOT DEFINED ${_required})
        message(FATAL_ERROR "${_required} is required")
    endif()
endforeach()
set(_tests_dir "${PULP_SOURCE_DIR}/integrations/pulp-vellum/tests")
set(_registration "${_tests_dir}/adapter_probe_tests.cmake")
set(_module "${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumAdapterProbe.cmake")

if(DEFINED CASE_PREFIX)
    include("${_module}")
    if(DEFINED CASE_WIN32)
        set(WIN32 "${CASE_WIN32}")
    endif()
    pulp_vellum_sdk_adapter_probe(_probe SDK_PREFIX "${CASE_PREFIX}" VERSION "${CASE_VERSION}")
    message(STATUS "probe=[${_probe}]")
    return()
endif()

# The tests directory must register the probe through that file; a configure
# of the file alone proves nothing if the directory stops including it.
file(READ "${_tests_dir}/CMakeLists.txt" _tests_cmake)
if(NOT _tests_cmake MATCHES "include\\(\\$\\{CMAKE_CURRENT_LIST_DIR\\}/adapter_probe_tests\\.cmake\\)")
    message(FATAL_ERROR "integrations/pulp-vellum/tests/CMakeLists.txt no longer includes adapter_probe_tests.cmake")
endif()

file(REMOVE_RECURSE "${FIXTURE_DIR}")
# A staged SDK is the layout the registration reads: Vellum_DIR is
# <prefix>/lib/cmake/Vellum and the probe is <prefix>/bin.
function(_stage name with_probe)
    set(_prefix "${FIXTURE_DIR}/${name}/sdk")
    file(MAKE_DIRECTORY "${_prefix}/lib/cmake/Vellum" "${_prefix}/bin")
    if(with_probe)
        set(_probe_file vellum-gpu-adapter-probe)
        if(WIN32)
            string(APPEND _probe_file ".exe")
        endif()
        file(WRITE "${_prefix}/bin/${_probe_file}" "#!/bin/sh\n")
    endif()
endfunction()
_stage(intact TRUE)
_stage(missing FALSE)

function(_configure name version out_rc out_text)
    set(_project "${FIXTURE_DIR}/${name}/project")
    file(MAKE_DIRECTORY "${_project}")
    file(WRITE "${_project}/CMakeLists.txt"
        "cmake_minimum_required(VERSION 3.25)\n"
        "project(AdapterProbeGuard NONE)\n"
        "enable_testing()\n"
        "set(Vellum_DIR \"${FIXTURE_DIR}/${name}/sdk/lib/cmake/Vellum\")\n"
        "set_property(GLOBAL PROPERTY PULP_VELLUM_SDK_VERSION \"${version}\")\n"
        "include(\"${_registration}\")\n")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_project}" -B "${_project}/build"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    set(${out_rc} "${_rc}" PARENT_SCOPE)
    set(${out_text} "${_out}${_err}" PARENT_SCOPE)
endfunction()

_configure(intact 0.2.5 _rc _text)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "an intact 0.2.5 SDK failed to configure (${_rc}):\n${_text}")
endif()
execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${FIXTURE_DIR}/intact/project/build" -N
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _listed ERROR_VARIABLE _err)
foreach(_test vellum-sdk-gpu-adapter-probe vellum-sdk-gpu-adapter-probe-empty-adapter)
    if(NOT _listed MATCHES "Test +#[0-9]+: ${_test}\n")
        message(FATAL_ERROR "an intact 0.2.5 SDK did not register ${_test}:\n${_listed}${_err}")
    endif()
endforeach()

_configure(missing 0.2.5 _rc _text)
if(_rc EQUAL 0)
    message(FATAL_ERROR "a 0.2.5 SDK without its probe configured anyway:\n${_text}")
endif()
string(REGEX REPLACE "[ \t\r\n]+" " " _flat "${_text}")
if(NOT _flat MATCHES "The Vellum 0\\.2\\.5 SDK at .* has no bin/vellum-gpu-adapter-probe, which `pulp doctor gpu` reaches through `vellum diagnose-gpu`")
    message(FATAL_ERROR "a 0.2.5 SDK without its probe failed without the specific message:\n${_text}")
endif()

function(_run_case prefix version out_rc out_text)
    execute_process(COMMAND "${CMAKE_COMMAND}" -DPULP_SOURCE_DIR=${PULP_SOURCE_DIR}
            -DFIXTURE_DIR=${FIXTURE_DIR} -DCASE_PREFIX=${prefix} -DCASE_VERSION=${version} ${ARGN}
            -P "${CMAKE_CURRENT_LIST_FILE}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    set(${out_rc} "${_rc}" PARENT_SCOPE)
    set(${out_text} "${_out}${_err}" PARENT_SCOPE)
endfunction()

_run_case("${FIXTURE_DIR}/missing/sdk" 0.2.4 _rc _text)
if(NOT _rc EQUAL 0 OR NOT _text MATCHES "probe=\\[\\]")
    message(FATAL_ERROR "a 0.2.4 SDK without the probe should resolve to none (${_rc}):\n${_text}")
endif()
_run_case("${FIXTURE_DIR}/intact/sdk" "" _rc _text)
if(_rc EQUAL 0)
    message(FATAL_ERROR "an unknown Vellum version was accepted:\n${_text}")
endif()

# Vellum ships the probe as .exe on Windows only. A name from the other
# platform is a missing probe, not a match.
foreach(_case "windows;TRUE;vellum-gpu-adapter-probe.exe" "other;FALSE;vellum-gpu-adapter-probe")
    list(GET _case 0 _name)
    list(GET _case 1 _win32)
    list(GET _case 2 _file)
    file(WRITE "${FIXTURE_DIR}/${_name}/sdk/bin/${_file}" "")
    _run_case("${FIXTURE_DIR}/${_name}/sdk" 0.2.5 _rc _text -DCASE_WIN32=${_win32})
    if(NOT _rc EQUAL 0 OR NOT _text MATCHES "probe=\\[[^]]*/bin/([^]/]*)\\]"
            OR NOT CMAKE_MATCH_1 STREQUAL _file)
        message(FATAL_ERROR "WIN32=${_win32} did not find ${_file} (${_rc}):\n${_text}")
    endif()
    if(_win32)
        set(_other FALSE)
    else()
        set(_other TRUE)
    endif()
    _run_case("${FIXTURE_DIR}/${_name}/sdk" 0.2.5 _rc _text -DCASE_WIN32=${_other})
    if(_rc EQUAL 0)
        message(FATAL_ERROR "WIN32=${_other} accepted ${_file}:\n${_text}")
    endif()
endforeach()

message(STATUS "vellum-adapter-probe-guard: ok")
