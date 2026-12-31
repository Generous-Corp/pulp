cmake_minimum_required(VERSION 3.24)

foreach(_input PULP_SOURCE_DIR PULP_BUILD_DIR)
    if(NOT DEFINED ${_input} OR "${${_input}}" STREQUAL "")
        message(FATAL_ERROR "${_input} is required")
    endif()
endforeach()

set(_root "${PULP_BUILD_DIR}/cli-vellum-runtime-staging-smoke")
if(NOT DEFINED PULP_RUNTIME_MODULE OR "${PULP_RUNTIME_MODULE}" STREQUAL "")
    set(PULP_RUNTIME_MODULE "${PULP_SOURCE_DIR}/tools/cmake/PulpVellumRuntime.cmake")
endif()
file(REMOVE_RECURSE "${_root}")
file(MAKE_DIRECTORY "${_root}/src" "${_root}/fake-bin" "${_root}/sdk/lib/cmake/Vellum")
file(WRITE "${_root}/src/main.c" "int main(void) { return 0; }\n")
file(WRITE "${_root}/sdk/lib/libvellum-skia-dawn-provider-fixture.dylib" "fake provider\n")
file(WRITE "${_root}/fake-bin/otool" [=[#!/bin/sh
printf '%s:\n' "$2"
printf '\t@rpath/libvellum-skia-dawn-provider-fixture.dylib (compatibility version 1.0.0, current version 1.0.0)\n'
]=])
file(CHMOD "${_root}/fake-bin/otool"
    PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)

file(WRITE "${_root}/src/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.24)
project(cli_vellum_runtime_staging LANGUAGES C)
include("${PULP_RUNTIME_MODULE}")

set_property(GLOBAL PROPERTY PULP_VELLUM_SDK_VERSION "1.2.3")
set_property(GLOBAL PROPERTY PULP_VELLUM_SDK_DIR "${PULP_VELLUM_SDK_DIR}")
add_executable(ordinary main.c)
add_executable(libexec_tool main.c)
install(TARGETS ordinary RUNTIME DESTINATION bin)
install(TARGETS libexec_tool RUNTIME DESTINATION libexec/pulp)
pulp_set_vellum_runtime_rpath(ordinary bin)
pulp_set_vellum_runtime_rpath(libexec_tool libexec/pulp)
pulp_cli_stage_vellum_provider(ordinary bin)

get_target_property(_ordinary_rpath ordinary INSTALL_RPATH)
get_target_property(_libexec_rpath libexec_tool INSTALL_RPATH)
if(APPLE)
    set(_rpath_origin "@executable_path")
else()
    set(_rpath_origin "$ORIGIN")
endif()
foreach(_needle "${_rpath_origin}/../lib" "${_rpath_origin}/../share/pulp/vellum-sdk/1.2.3/sdk/lib")
    string(FIND "${_ordinary_rpath}" "${_needle}" _ordinary_at)
    if(_ordinary_at EQUAL -1)
        message(FATAL_ERROR "ordinary tool lacks INSTALL_RPATH entry ${_needle}: ${_ordinary_rpath}")
    endif()
endforeach()
foreach(_needle "${_rpath_origin}/../../lib" "${_rpath_origin}/../../share/pulp/vellum-sdk/1.2.3/sdk/lib")
    string(FIND "${_libexec_rpath}" "${_needle}" _libexec_at)
    if(_libexec_at EQUAL -1)
        message(FATAL_ERROR "libexec tool lacks INSTALL_RPATH entry ${_needle}: ${_libexec_rpath}")
    endif()
endforeach()
]=])

set(_env_path "$ENV{PATH}")
set(ENV{PATH} "${_root}/fake-bin:${_env_path}")
execute_process(
    COMMAND "${CMAKE_COMMAND}" -S "${_root}/src" -B "${_root}/build"
        "-DPULP_RUNTIME_MODULE=${PULP_RUNTIME_MODULE}"
        "-DPULP_VELLUM_SDK_DIR=${_root}/sdk/lib/cmake/Vellum"
    RESULT_VARIABLE _configure_rc OUTPUT_VARIABLE _configure_out ERROR_VARIABLE _configure_err)
set(ENV{PATH} "${_env_path}")
if(NOT _configure_rc EQUAL 0)
    message(FATAL_ERROR "CLI Vellum staging fixture configure failed (${_configure_rc})\n${_configure_out}\n${_configure_err}")
endif()

file(READ "${_root}/build/cmake_install.cmake" _install_script)
string(FIND "${_install_script}" "/share/pulp/vellum-sdk/1.2.3/sdk" _sdk_destination)
if(_sdk_destination EQUAL -1)
    message(FATAL_ERROR "CLI staging install script omits the bundled Vellum SDK destination")
endif()
set(_bad_destination [=[set(_pulp_vellum_dest "$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}/")]=])
string(FIND "${_install_script}" "${_bad_destination}" _root_destination)
if(NOT _root_destination EQUAL -1)
    message(FATAL_ERROR "CLI staging install script puts a Vellum library in the prefix root")
endif()
message(STATUS "cli_vellum_runtime_staging_verified=true")
