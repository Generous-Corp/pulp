# The Vellum SDK adapter-probe guard through the production configure: the
# Pulp project is configured with PULP_ENABLE_PULP_VELLUM=ON and tests on, so
# integrations/pulp-vellum and its tests directory run exactly as in a build.
#
# - With the SDK intact (staged as links to the real SDK), configure succeeds
#   and `ctest -N` lists both vellum-sdk-gpu-adapter-probe tests.
# - With only bin/vellum-gpu-adapter-probe left out of the staged SDK,
#   configure fails with the guard's specific message.
#
# Nothing here seeds the recorded SDK version or includes the registration
# file: removing the tests directory's include, or the guard call, fails it.
#   cmake -DPULP_SOURCE_DIR=<repo> -DFIXTURE_DIR=<scratch> -DVELLUM_SDK=<sdk prefix>
#         [-DPULP_GENERATOR=<generator>] -P test_vellum_adapter_probe_bridge.cmake
foreach(_required PULP_SOURCE_DIR FIXTURE_DIR VELLUM_SDK)
    if(NOT DEFINED ${_required})
        message(FATAL_ERROR "${_required} is required")
    endif()
endforeach()
set(_probe_name vellum-gpu-adapter-probe)
if(NOT EXISTS "${VELLUM_SDK}/bin/${_probe_name}")
    message(FATAL_ERROR "the Vellum SDK at ${VELLUM_SDK} has no bin/${_probe_name} to stage")
endif()
file(REMOVE_RECURSE "${FIXTURE_DIR}")

# A staged SDK: every top-level entry links to the real one, except bin/,
# which holds links to each real binary (minus the probe when asked).
function(_stage name with_probe)
    set(_prefix "${FIXTURE_DIR}/${name}/sdk")
    file(MAKE_DIRECTORY "${_prefix}/bin")
    file(GLOB _entries RELATIVE "${VELLUM_SDK}" "${VELLUM_SDK}/*")
    foreach(_entry IN LISTS _entries)
        if(NOT _entry STREQUAL "bin")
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
file(REMOVE_RECURSE "${FIXTURE_DIR}")
message(STATUS "vellum-adapter-probe-bridge: ok")
