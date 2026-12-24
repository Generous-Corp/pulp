# A control host installs under the prefix the caller names at install time. In
# an installed SDK it installs beside the SDK's broker instead, which reads only
# the catalog under its own prefix.
cmake_minimum_required(VERSION 3.24)
if(NOT DEFINED PULP_SOURCE_DIR OR NOT DEFINED PULP_BUILD_DIR)
    message(FATAL_ERROR "PULP_SOURCE_DIR and PULP_BUILD_DIR are required")
endif()
set(_root "${PULP_BUILD_DIR}/control-host-install-prefix")
file(REMOVE_RECURSE "${_root}")
file(MAKE_DIRECTORY "${_root}/src")
file(WRITE "${_root}/src/main.c" "int main(void) { return 0; }\n")
file(WRITE "${_root}/src/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.24)
project(ControlHostInstallPrefix LANGUAGES C)
include("${PULP_SOURCE_DIR}/tools/cmake/PulpAppTargets.cmake")
add_executable(Probe_ControlHost main.c)
set_target_properties(Probe_ControlHost PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/host-$<CONFIG>")
file(GENERATE OUTPUT
    "$<TARGET_FILE_DIR:Probe_ControlHost>/Probe.inspector-capabilities.json" CONTENT "{}")
_pulp_install_control_host(Probe probe-host)
]=])

function(_run)
    execute_process(COMMAND ${ARGN} WORKING_DIRECTORY "${_root}"
        RESULT_VARIABLE _result OUTPUT_VARIABLE _output ERROR_VARIABLE _output)
    if(NOT _result EQUAL 0)
        message(FATAL_ERROR "failed: ${ARGN}\n${_output}")
    endif()
endfunction()
function(_expect_host prefix expected)
    set(_active "${prefix}/libexec/pulp/control-hosts/probe-host/active")
    if(expected AND NOT EXISTS "${_active}")
        message(FATAL_ERROR "no control host under ${prefix}")
    elseif(NOT expected AND EXISTS "${prefix}")
        message(FATAL_ERROR "the install wrote to ${prefix}, which the caller did not name")
    endif()
endfunction()
function(_build name)
    _run("${CMAKE_COMMAND}" -S "${_root}/src" -B "${_root}/${name}"
        "-DPULP_SOURCE_DIR=${PULP_SOURCE_DIR}" -DCMAKE_BUILD_TYPE=Release
        "-DCMAKE_INSTALL_PREFIX=${_root}/${name}-configured" ${ARGN})
    _run("${CMAKE_COMMAND}" --build "${_root}/${name}" --config Release)
endfunction()

# Source build: --prefix wins over the configured prefix, and without --prefix
# the configured one is used.
_build(source)
_run("${CMAKE_COMMAND}" --install "${_root}/source" --config Release
    --prefix "${_root}/chosen")
_expect_host("${_root}/chosen" TRUE)
_run("${CMAKE_COMMAND}" --install "${_root}/source" --config Release --prefix relative)
_expect_host("${_root}/relative" TRUE)
_expect_host("${_root}/source-configured" FALSE)
_run("${CMAKE_COMMAND}" --install "${_root}/source" --config Release)
_expect_host("${_root}/source-configured" TRUE)

# Installed SDK: the host goes to the SDK's broker whatever the prefix is.
_build(sdk "-DPULP_CONTROL_BROKER_PREFIX=${_root}/sdk-dir")
_run("${CMAKE_COMMAND}" --install "${_root}/sdk" --config Release
    --prefix "${_root}/sdk-chosen")
_expect_host("${_root}/sdk-dir" TRUE)
_expect_host("${_root}/sdk-chosen" FALSE)
_expect_host("${_root}/sdk-configured" FALSE)
