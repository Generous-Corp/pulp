cmake_minimum_required(VERSION 3.24)

if(NOT PULP_BUILD_DIR OR NOT PULP_SOURCE_DIR)
    message(FATAL_ERROR "PULP_BUILD_DIR and PULP_SOURCE_DIR are required")
endif()

set(_fixture_root "${PULP_BUILD_DIR}/device-package-sdk-consumer-smoke")
set(_prefix "${_fixture_root}/prefix")
set(_consumer_build "${_fixture_root}/build")
file(REMOVE_RECURSE "${_fixture_root}")

set(_config "${PULP_PARENT_BUILD_TYPE}")
if(NOT _config)
    set(_config Release)
endif()
if(NOT PULP_INSTALL_LIBDIR)
    set(PULP_INSTALL_LIBDIR lib)
endif()

execute_process(
    COMMAND "${CMAKE_COMMAND}" --install "${PULP_BUILD_DIR}" --prefix "${_prefix}" --config "${_config}"
    OUTPUT_QUIET
    COMMAND_ERROR_IS_FATAL ANY)

set(_pulp_config_dir "${_prefix}/${PULP_INSTALL_LIBDIR}/cmake/Pulp")
if(NOT EXISTS "${_pulp_config_dir}/PulpConfig.cmake")
    message(FATAL_ERROR "The staged SDK is missing PulpConfig.cmake at ${_pulp_config_dir}")
endif()

execute_process(
    COMMAND "${CMAKE_COMMAND}" -S "${PULP_SOURCE_DIR}/examples/device-package-consumer"
            -B "${_consumer_build}"
            "-DPulp_DIR=${_pulp_config_dir}"
            "-DCMAKE_PREFIX_PATH=${_prefix}"
            -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
            "-DCMAKE_BUILD_TYPE=${_config}"
            "-DCMAKE_OSX_ARCHITECTURES=${PULP_PARENT_OSX_ARCHITECTURES}"
            "-DCMAKE_CXX_FLAGS=${PULP_PARENT_CXX_FLAGS}"
            "-DCMAKE_EXE_LINKER_FLAGS=${PULP_PARENT_EXE_LINKER_FLAGS}"
            -DPULP_ALLOW_DEBUG_SDK=ON
    COMMAND_ERROR_IS_FATAL ANY)

execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env PULP_BUILD_JOBS=2 bash
            "${PULP_SOURCE_DIR}/tools/ci/governed-build.sh"
            "${CMAKE_COMMAND}" --build "${_consumer_build}" --config "${_config}"
    COMMAND_ERROR_IS_FATAL ANY)

execute_process(
    COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${_consumer_build}" -C "${_config}"
            --output-on-failure --no-tests=error
    COMMAND_ERROR_IS_FATAL ANY)

# The staged SDK is the bulk of the fixture and a Debug one is large. Drop it
# once the proof has passed; a failed run stops above and keeps it.
file(REMOVE_RECURSE "${_prefix}")
