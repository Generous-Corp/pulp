# Provider decision contract: a real Dawn archive inside Skia suppresses the
# separate wgpu-native link; a missing archive keeps the fallback provider.

set(_fixture_dir "${CMAKE_CURRENT_BINARY_DIR}/gpu-provider-decision")
file(MAKE_DIRECTORY "${_fixture_dir}")
set(_helper "${CMAKE_CURRENT_LIST_DIR}/../../tools/cmake/PulpGpuProvider.cmake")
file(WRITE "${_fixture_dir}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.24)
project(gpu_provider_decision NONE)
include("@HELPER@")
set(PULP_HAS_WEBGPU TRUE)
add_library(webgpu INTERFACE)
file(WRITE "${CMAKE_BINARY_DIR}/dawn_combined.lib" "fixture")
add_library(provider-with-dawn INTERFACE)
set(PULP_HAS_SKIA TRUE)
set(PULP_SKIA_PROVIDES_DAWN TRUE)
set(PULP_SKIA_DAWN_ARCHIVE "${CMAKE_BINARY_DIR}/dawn_combined.lib")
pulp_link_gpu_provider(provider-with-dawn INTERFACE INTERFACE)
get_target_property(_with_dawn_links provider-with-dawn INTERFACE_LINK_LIBRARIES)
if(_with_dawn_links MATCHES "(^|;)webgpu(;|$)")
  message(FATAL_ERROR "provider-with-dawn incorrectly links wgpu-native")
endif()
add_library(provider-without-dawn INTERFACE)
set(PULP_SKIA_PROVIDES_DAWN FALSE)
set(PULP_SKIA_DAWN_ARCHIVE "")
pulp_link_gpu_provider(provider-without-dawn INTERFACE INTERFACE)
get_target_property(_without_dawn_links provider-without-dawn INTERFACE_LINK_LIBRARIES)
if(NOT _without_dawn_links MATCHES "(^|;)webgpu(;|$)")
  message(FATAL_ERROR "provider-without-dawn did not link wgpu-native")
endif()
]=])
file(READ "${_fixture_dir}/CMakeLists.txt" _fixture)
string(REPLACE "@HELPER@" "${_helper}" _fixture "${_fixture}")
file(WRITE "${_fixture_dir}/CMakeLists.txt" "${_fixture}")
execute_process(
    COMMAND "${CMAKE_COMMAND}" -S "${_fixture_dir}" -B "${_fixture_dir}/build"
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "GPU provider decision fixture failed:\n${_out}\n${_err}")
endif()
message(STATUS "PASS: GPU provider decision follows canonical Skia Dawn state")

file(MAKE_DIRECTORY "${_fixture_dir}/link-guard")
file(WRITE "${_fixture_dir}/link-guard/stub.c" "int stub(void) { return 0; }\n")
file(WRITE "${_fixture_dir}/link-guard/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.24)
project(webgpu_link_guard C)
add_library(webgpu INTERFACE IMPORTED)
add_library(skia::skia INTERFACE IMPORTED)
target_link_libraries(skia::skia INTERFACE "${CMAKE_BINARY_DIR}/libdawn_combined.a")
add_library(Vellum::SkiaDawnProvider INTERFACE IMPORTED)
add_library(VellumGpuRuntime::Device INTERFACE IMPORTED)
add_library(audio STATIC stub.c)
add_library(image MODULE stub.c)
target_link_libraries(audio PRIVATE "${DAWN_PROVIDER}")
target_link_libraries(image PRIVATE audio)
if(MIX_PROVIDERS)
    target_link_libraries(image PRIVATE webgpu)
else()
    add_library(other_image MODULE stub.c)
    target_link_libraries(other_image PRIVATE webgpu)
endif()
include("${GUARD}")
_pulp_check_webgpu_link_providers("${CMAKE_CURRENT_SOURCE_DIR}")
]=])
foreach(_provider IN ITEMS skia::skia Vellum::SkiaDawnProvider VellumGpuRuntime::Device)
    foreach(_mix IN ITEMS OFF ON)
        string(MAKE_C_IDENTIFIER "${_provider}" _name)
        execute_process(
            COMMAND "${CMAKE_COMMAND}" -S "${_fixture_dir}/link-guard"
                -B "${_fixture_dir}/link-guard/${_name}-${_mix}"
                "-DGUARD=${CMAKE_CURRENT_LIST_DIR}/../../tools/cmake/PulpWebGpuLinkGuard.cmake"
                "-DDAWN_PROVIDER=${_provider}" "-DMIX_PROVIDERS=${_mix}"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        if(_mix)
            if(_rc EQUAL 0 OR NOT _err MATCHES "image links both wgpu-native .* and Dawn")
                message(FATAL_ERROR "Mixed WebGPU control (${_provider}) escaped or failed unexpectedly:\n${_out}${_err}")
            endif()
        elseif(NOT _rc EQUAL 0)
            message(FATAL_ERROR "Separate WebGPU images (${_provider}) failed:\n${_out}${_err}")
        endif()
    endforeach()
endforeach()
message(STATUS "PASS: separate WebGPU images configure and mixed-provider images are refused")

file(MAKE_DIRECTORY "${_fixture_dir}/group-guard")
file(WRITE "${_fixture_dir}/group-guard/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.24)
project(webgpu_group_guard C)
set(CMAKE_C_LINK_GROUP_USING_fixture_SUPPORTED TRUE)
set(CMAKE_C_LINK_GROUP_USING_fixture "" "")
add_library(image MODULE ../link-guard/stub.c)
target_link_libraries(image PRIVATE
    "$<LINK_GROUP:fixture,${CMAKE_BINARY_DIR}/libwgpu_native.a,${CMAKE_BINARY_DIR}/lib${SECOND_ARCHIVE}.a$<COMPILE_ONLY:${CMAKE_BINARY_DIR}/libaudio_stub.a>>")
include("${GUARD}")
_pulp_check_webgpu_link_providers("${CMAKE_CURRENT_SOURCE_DIR}")
]=])
foreach(_second_archive IN ITEMS audio_stub dawn_combined)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -S "${_fixture_dir}/group-guard"
            -B "${_fixture_dir}/group-guard/${_second_archive}"
            "-DGUARD=${CMAKE_CURRENT_LIST_DIR}/../../tools/cmake/PulpWebGpuLinkGuard.cmake"
            "-DSECOND_ARCHIVE=${_second_archive}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(_second_archive STREQUAL "dawn_combined")
        if(_rc EQUAL 0 OR NOT _err MATCHES "image links both wgpu-native")
            message(FATAL_ERROR "Mixed WebGPU link group escaped or failed unexpectedly:\n${_out}${_err}")
        endif()
    elseif(NOT _rc EQUAL 0)
        message(FATAL_ERROR "Single-provider WebGPU link group failed:\n${_out}${_err}")
    endif()
endforeach()
message(STATUS "PASS: one link group cannot name both WebGPU providers")
