cmake_minimum_required(VERSION 3.24)

# test_installed_host_runtime_consumer.cmake: an installed SDK that exports
# Pulp::inspect-installed-host-runtime also installs the headers its API needs.
#
# With the inspector on and GPU off there is no pulp-inspect, so the installer
# takes the selective header branch rather than installing inspect/include
# whole. That branch must still carry control_installed_host.hpp and everything
# it includes. The consumer includes the header from the installed prefix only,
# links Pulp::inspect-installed-host-runtime alone, and calls start_composed, so
# a missing header fails the compile and a missing object fails the link.
#
# Inputs: PULP_BUILD_DIR; optional PULP_PARENT_BUILD_TYPE,
# PULP_PARENT_OSX_ARCHITECTURES, PULP_PARENT_CXX_FLAGS,
# PULP_PARENT_EXE_LINKER_FLAGS, PULP_PARENT_SANITIZER and the
# PULP_PARENT_INSTRUMENTATION_* flags.

if(NOT DEFINED PULP_BUILD_DIR)
    message(FATAL_ERROR "PULP_BUILD_DIR is required")
endif()

set(_root "${PULP_BUILD_DIR}/installed-host-runtime-consumer")
set(_prefix "${_root}/prefix")
set(_source "${_root}/src")
set(_build "${_root}/build")
file(REMOVE_RECURSE "${_root}")
file(MAKE_DIRECTORY "${_source}")

set(_config Release)
if(PULP_PARENT_BUILD_TYPE)
    set(_config "${PULP_PARENT_BUILD_TYPE}")
endif()
string(TOLOWER "${_config}" _config_lower)

# The SDK install script includes FetchContent targets such as SheenBidi.
# Targeted PR-head builds may configure those targets without building them,
# leaving cmake --install unable to stage a declared archive. Build the same
# aggregate used by the install rules before staging the external consumer.
execute_process(
    COMMAND "${CMAKE_COMMAND}" --build "${PULP_BUILD_DIR}"
            --target pulp-sdk-install-dependencies
            --config "${_config}" --parallel 2
    RESULT_VARIABLE _dependency_build_result
    OUTPUT_VARIABLE _dependency_build_output
    ERROR_VARIABLE _dependency_build_error)
if(NOT _dependency_build_result EQUAL 0)
    message(FATAL_ERROR
        "Installed host runtime SDK dependency build failed (${_dependency_build_result})\n"
        "${_dependency_build_output}\n${_dependency_build_error}")
endif()

function(_consumer_run description)
    execute_process(COMMAND ${ARGN}
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR
            "installed host runtime consumer: ${description} failed (${_rc})\n${_out}\n${_err}")
    endif()
endfunction()

_consumer_run("SDK install"
    "${CMAKE_COMMAND}" --install "${PULP_BUILD_DIR}" --prefix "${_prefix}" --config "${_config}")
if(NOT EXISTS "${_prefix}/include/pulp/inspect/control_installed_host.hpp")
    message(FATAL_ERROR
        "installed host runtime consumer: the SDK exports the archive but not "
        "pulp/inspect/control_installed_host.hpp")
endif()

file(WRITE "${_source}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.24)
project(PulpInstalledHostRuntimeConsumer LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(Pulp REQUIRED COMPONENTS inspect-installed-host-runtime)
add_executable(installed-host-consumer main.cpp)
target_link_libraries(installed-host-consumer PRIVATE Pulp::inspect-installed-host-runtime)
]=])

file(WRITE "${_source}/main.cpp" [=[
#include <pulp/inspect/control_installed_host.hpp>

#include <utility>

int main() {
    // A config with no enrollment is refused before any connection, so this
    // proves the call links without needing a broker.
    pulp::inspect::ControlInstalledHostConfig config;
    const auto host = pulp::inspect::ControlInstalledHost::start_composed(std::move(config), {});
    return host ? 1 : 0;
}
]=])

set(_configure_args
    -S "${_source}" -B "${_build}"
    "-DCMAKE_PREFIX_PATH=${_prefix}"
    "-DPulp_DIR=${_prefix}/lib/cmake/Pulp"
    "-DCMAKE_BUILD_TYPE=${_config}")
if(PULP_PARENT_OSX_ARCHITECTURES)
    list(APPEND _configure_args "-DCMAKE_OSX_ARCHITECTURES=${PULP_PARENT_OSX_ARCHITECTURES}")
endif()
if(_config_lower STREQUAL "debug")
    list(APPEND _configure_args -DPULP_ALLOW_DEBUG_SDK=ON)
endif()
# An instrumented SDK archive needs the same instrumentation in the consumer.
set(_cxx_flags "${PULP_PARENT_CXX_FLAGS} ${PULP_PARENT_INSTRUMENTATION_CXX_FLAGS}")
set(_linker_flags "${PULP_PARENT_EXE_LINKER_FLAGS} ${PULP_PARENT_INSTRUMENTATION_LINKER_FLAGS}")
string(STRIP "${_cxx_flags}" _cxx_flags)
string(STRIP "${_linker_flags}" _linker_flags)
if(PULP_PARENT_SANITIZER)
    list(APPEND _configure_args "-DPULP_SANITIZER=${PULP_PARENT_SANITIZER}")
endif()
if(_cxx_flags)
    list(APPEND _configure_args "-DCMAKE_CXX_FLAGS=${_cxx_flags}")
endif()
if(_linker_flags)
    list(APPEND _configure_args "-DCMAKE_EXE_LINKER_FLAGS=${_linker_flags}")
endif()

_consumer_run("configure" "${CMAKE_COMMAND}" ${_configure_args})
_consumer_run("build" "${CMAKE_COMMAND}" --build "${_build}" --config "${_config}" -j2)

set(_executable "${_build}/installed-host-consumer")
if(NOT EXISTS "${_executable}")
    set(_executable "${_build}/${_config}/installed-host-consumer")
endif()
_consumer_run("run" "${_executable}")
message(STATUS "installed host runtime consumer: built and ran against ${_prefix}")

# The staged SDK is the bulk of the fixture and a Debug one is large. Drop it
# once the proof has passed; a failed run stops above and keeps it.
file(REMOVE_RECURSE "${_prefix}")
