# The Vellum SDK adapter-probe guard through the production configure: the
# Pulp project is configured with PULP_ENABLE_PULP_VELLUM=ON and tests on, so
# integrations/pulp-vellum and its tests directory run exactly as in a build.
#
# - With the SDK intact (staged as links to the real SDK), configure succeeds
#   and `ctest -N` lists both vellum-sdk-gpu-adapter-probe tests.
# - With only bin/vellum-gpu-adapter-probe left out of the staged SDK,
#   configure fails with the guard's specific message.
# - A staged SDK that reports version 0.2.4 and has no probe (Vellum shipped it
#   from 0.2.5) configures, and registers neither the probe tests nor this one.
#
# Nothing here seeds the recorded SDK version or includes the registration
# file: removing the tests directory's include, or the guard call, fails it.
#   cmake -DPULP_SOURCE_DIR=<repo> -DFIXTURE_DIR=<scratch> -DVELLUM_SDK=<sdk prefix>
#         [-DPULP_GENERATOR=<generator>] -P check_adapter_probe_configure.cmake
foreach(_required PULP_SOURCE_DIR FIXTURE_DIR VELLUM_SDK)
    if(NOT DEFINED ${_required})
        message(FATAL_ERROR "${_required} is required")
    endif()
endforeach()
set(_probe_name vellum-gpu-adapter-probe)
if(WIN32)
    string(APPEND _probe_name ".exe")
endif()
if(NOT EXISTS "${VELLUM_SDK}/bin/${_probe_name}")
    message(FATAL_ERROR "the Vellum SDK at ${VELLUM_SDK} has no bin/${_probe_name} to stage")
endif()
file(REMOVE_RECURSE "${FIXTURE_DIR}")

function(_stage_lib prefix version)
    file(MAKE_DIRECTORY "${prefix}/lib/cmake")
    file(GLOB _lib_entries RELATIVE "${VELLUM_SDK}/lib" "${VELLUM_SDK}/lib/*")
    foreach(_lib_entry IN LISTS _lib_entries)
        if(NOT _lib_entry STREQUAL "cmake")
            file(CREATE_LINK "${VELLUM_SDK}/lib/${_lib_entry}" "${prefix}/lib/${_lib_entry}" SYMBOLIC)
        endif()
    endforeach()
    file(GLOB _cmake_entries RELATIVE "${VELLUM_SDK}/lib/cmake" "${VELLUM_SDK}/lib/cmake/*")
    foreach(_cmake_entry IN LISTS _cmake_entries)
        if(_cmake_entry STREQUAL "Vellum")
            file(COPY "${VELLUM_SDK}/lib/cmake/Vellum" DESTINATION "${prefix}/lib/cmake")
        else()
            file(CREATE_LINK "${VELLUM_SDK}/lib/cmake/${_cmake_entry}"
                 "${prefix}/lib/cmake/${_cmake_entry}" SYMBOLIC)
        endif()
    endforeach()
    set(_version_file "${prefix}/lib/cmake/Vellum/VellumConfigVersion.cmake")
    file(READ "${_version_file}" _version_text)
    string(REGEX REPLACE "set\\(PACKAGE_VERSION \"[0-9.]+\"\\)"
           "set(PACKAGE_VERSION \"${version}\")" _staged_text "${_version_text}")
    if(_staged_text STREQUAL _version_text)
        message(FATAL_ERROR "could not restate the staged SDK's version in ${_version_file}")
    endif()
    file(WRITE "${_version_file}" "${_staged_text}")
endfunction()

# A staged SDK: every top-level entry links to the real one, except bin/,
# which holds links to each real binary (minus the probe when asked). Given a
# version, lib/cmake/Vellum is a copy whose VellumConfigVersion.cmake reports
# it; everything else under lib/ still links to the real SDK.
function(_stage name with_probe)
    set(_prefix "${FIXTURE_DIR}/${name}/sdk")
    file(MAKE_DIRECTORY "${_prefix}/bin")
    file(GLOB _entries RELATIVE "${VELLUM_SDK}" "${VELLUM_SDK}/*")
    foreach(_entry IN LISTS _entries)
        if(_entry STREQUAL "lib" AND ARGC GREATER 2)
            _stage_lib("${_prefix}" "${ARGV2}")
        elseif(NOT _entry STREQUAL "bin")
            file(CREATE_LINK "${VELLUM_SDK}/${_entry}" "${_prefix}/${_entry}" SYMBOLIC)
        endif()
    endforeach()
    file(GLOB _binaries RELATIVE "${VELLUM_SDK}/bin" "${VELLUM_SDK}/bin/*")
    foreach(_binary IN LISTS _binaries)
        if(with_probe OR NOT _binary STREQUAL _probe_name)
            file(CREATE_LINK "${VELLUM_SDK}/bin/${_binary}" "${_prefix}/bin/${_binary}" SYMBOLIC)
        endif()
    endforeach()
endfunction()
_stage(intact TRUE)
_stage(missing FALSE)
_stage(older FALSE 0.2.4)

set(_generator_args)
if(DEFINED PULP_GENERATOR AND NOT PULP_GENERATOR STREQUAL "")
    list(APPEND _generator_args -G "${PULP_GENERATOR}")
endif()
function(_configure name out_rc out_text)
    set(_build "${FIXTURE_DIR}/${name}/build")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${PULP_SOURCE_DIR}" -B "${_build}"
            ${_generator_args}
            -DCMAKE_BUILD_TYPE=Release
            -DPULP_BUILD_TESTS=ON
            -DPULP_BUILD_EXAMPLES=OFF
            -DPULP_ENABLE_PULP_VELLUM=ON
            "-DVellum_DIR=${FIXTURE_DIR}/${name}/sdk/lib/cmake/Vellum"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    set(${out_rc} "${_rc}" PARENT_SCOPE)
    set(${out_text} "${_out}${_err}" PARENT_SCOPE)
endfunction()

_configure(intact _rc _text)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "the intact Vellum SDK failed to configure (${_rc}):\n${_text}")
endif()
execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${FIXTURE_DIR}/intact/build" -N
        -R "^vellum-sdk-gpu-adapter-probe"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _listed ERROR_VARIABLE _err)
foreach(_test vellum-sdk-gpu-adapter-probe vellum-sdk-gpu-adapter-probe-empty-adapter)
    if(NOT _listed MATCHES "Test +#[0-9]+: ${_test}\n")
        message(FATAL_ERROR "the intact Vellum SDK did not register ${_test}:\n${_listed}${_err}")
    endif()
endforeach()

_configure(missing _rc _text)
if(_rc EQUAL 0)
    message(FATAL_ERROR "a Vellum SDK without its adapter probe configured anyway:\n${_text}")
endif()
string(REGEX REPLACE "[ \t\r\n]+" " " _flat "${_text}")
if(NOT _flat MATCHES "SDK at .* has no bin/vellum-gpu-adapter-probe, which `pulp doctor gpu` reaches through `vellum diagnose-gpu`")
    message(FATAL_ERROR "a Vellum SDK without its adapter probe failed without the guard's message:\n${_text}")
endif()
# The pre-0.2.5 control: no probe is required, so configure passes and no probe
# test, nor this configure test, is registered.
_configure(older _rc _text)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "a Vellum 0.2.4 SDK without the probe failed to configure (${_rc}):\n${_text}")
endif()
execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${FIXTURE_DIR}/older/build" -N
        -R "adapter-probe"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _listed ERROR_VARIABLE _err)
foreach(_test vellum-sdk-gpu-adapter-probe pulp-vellum-adapter-probe-configure)
    if(_listed MATCHES "Test +#[0-9]+: ${_test}\n")
        message(FATAL_ERROR "a Vellum 0.2.4 SDK registered ${_test}:\n${_listed}${_err}")
    endif()
endforeach()
if(NOT _listed MATCHES "Test +#[0-9]+: pulp-vellum-adapter-probe-result-parser\n")
    message(FATAL_ERROR "the 0.2.4 configure registered none of the bridge's tests:\n${_listed}${_err}")
endif()
file(REMOVE_RECURSE "${FIXTURE_DIR}")
message(STATUS "vellum-adapter-probe-bridge: ok")
