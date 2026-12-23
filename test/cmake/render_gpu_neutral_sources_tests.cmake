cmake_minimum_required(VERSION 3.20)

include("${PULP_ROOT_DIR}/tools/cmake/PulpGpuNeutralSources.cmake")

set(_test_dir "${TEST_BINARY_DIR}/gpu-neutral-source-scan")
file(MAKE_DIRECTORY "${_test_dir}")
set(_clean_source "${_test_dir}/clean.cpp")
set(_banned_source "${_test_dir}/banned.cpp")
set(_gpu_pass_header "${PULP_ROOT_DIR}/core/render/src/gpu_pass_internal.hpp")
file(READ "${_gpu_pass_header}" _gpu_pass_contents)
if(_gpu_pass_contents MATCHES "GPU_GPU_PASS_HAS_DAWN")
    message(FATAL_ERROR "GPU pass Dawn feature macro has a duplicated GPU prefix")
endif()
if(NOT _gpu_pass_contents MATCHES "GPU_PASS_HAS_DAWN")
    message(FATAL_ERROR "GPU pass Dawn feature macro is missing")
endif()
file(WRITE "${_clean_source}" "void clean_gpu_source() {}\n")
file(WRITE "${_banned_source}" "const char* banned = \"PULP_GPU_BAD\";\n")

if(GPU_NEUTRAL_SOURCE_SCAN_CHILD)
    pulp_check_gpu_neutral_sources("${_test_dir}" banned.cpp)
    return()
endif()

pulp_check_gpu_neutral_sources("${_test_dir}" clean.cpp)
execute_process(
    COMMAND "${CMAKE_COMMAND}"
        -DPULP_ROOT_DIR=${PULP_ROOT_DIR}
        -DTEST_BINARY_DIR=${TEST_BINARY_DIR}
        -DGPU_NEUTRAL_SOURCE_SCAN_CHILD=ON
        -P "${CMAKE_CURRENT_LIST_FILE}"
    RESULT_VARIABLE _banned_result)
if(_banned_result EQUAL 0)
    message(FATAL_ERROR "GPU-neutral source scan accepted a banned spelling")
endif()
