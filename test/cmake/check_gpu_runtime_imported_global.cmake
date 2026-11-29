# pulp_promote_imported_targets_global() lets a directory added before the
# gpu-runtime package is found resolve the package's imported targets. The
# fixture adds such a directory first, then defines an imported target the way
# a package config does. With the promotion the project generates; the control
# without it must fail on the same missing target, or the fixture does not
# reproduce the problem the promotion fixes. A target imported before the
# snapshot must stay local.
#   cmake -DMODULE=<PulpGpuRuntimeRecord.cmake> -DMODULE_DIR=<tools/cmake>
#         -DLOCK_FILE=<pulp.lock> -DWORK_DIR=<dir> "-DGENERATOR=<gen>"
#         -P check_gpu_runtime_imported_global.cmake
cmake_minimum_required(VERSION 3.24)
if(NOT MODULE OR NOT MODULE_DIR OR NOT LOCK_FILE OR NOT WORK_DIR)
    message(FATAL_ERROR "MODULE, MODULE_DIR, LOCK_FILE and WORK_DIR are required")
endif()
set(_src "${WORK_DIR}/src")
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${_src}/early")
file(WRITE "${_src}/early/early.c" "int early_value(void) { return 1; }\n")
file(WRITE "${_src}/early/CMakeLists.txt"
    "add_library(early STATIC early.c)\n"
    "target_link_libraries(early PUBLIC Fake::DeviceApi)\n")
file(WRITE "${_src}/CMakeLists.txt"
    "cmake_minimum_required(VERSION 3.24)\n"
    "project(imported_global LANGUAGES C)\n"
    "include(\"${MODULE}\")\n"
    "add_library(Fake::Earlier INTERFACE IMPORTED)\n"
    "add_subdirectory(early)\n"
    "get_directory_property(_before IMPORTED_TARGETS)\n"
    "add_library(Fake::DeviceApi INTERFACE IMPORTED)\n"
    "if(PROMOTE)\n"
    "  pulp_promote_imported_targets_global(\"\${_before}\")\n"
    "endif()\n"
    "get_target_property(_g Fake::DeviceApi IMPORTED_GLOBAL)\n"
    "get_target_property(_e Fake::Earlier IMPORTED_GLOBAL)\n"
    "message(STATUS \"imported-global device=\${_g} earlier=\${_e}\")\n")
set(_gen_args "")
if(GENERATOR)
    set(_gen_args -G "${GENERATOR}")
endif()
foreach(_case promote control)
    if(_case STREQUAL "promote")
        set(_promote ON)
    else()
        set(_promote OFF)
    endif()
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -S "${_src}" -B "${WORK_DIR}/build-${_case}" ${_gen_args}
            -DPROMOTE=${_promote}
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    set(_text "${_out}${_err}")
    if(_case STREQUAL "promote")
        if(NOT _rc EQUAL 0)
            message(FATAL_ERROR "promote: the project did not generate:\n${_text}")
        endif()
        if(NOT _text MATCHES "imported-global device=TRUE earlier=FALSE")
            message(FATAL_ERROR "promote: expected only the new target to be global:\n${_text}")
        endif()
    else()
        if(_rc EQUAL 0)
            message(FATAL_ERROR "control: the project generated without the promotion, so "
                "the fixture does not reproduce a directory-local imported target")
        endif()
        if(NOT _text MATCHES "Fake::DeviceApi")
            message(FATAL_ERROR "control: failed for another reason:\n${_text}")
        endif()
    endif()
endforeach()

# The production entry point: PulpGpuRuntime.cmake itself, configured in prefix
# mode after a subsystem directory that links pulp-platform, as the root
# CMakeLists.txt does. The archive and record checks and the package find are
# replaced by stubs (the real ones need the published archive); the find stub
# defines the package's targets as directory-local imported targets, the way a
# package config does. Removing the promotion call from PulpGpuRuntime.cmake
# makes this generate fail on VellumGpuRuntime::DeviceApi.
block()
    set(_entry "${WORK_DIR}/entry")
    file(MAKE_DIRECTORY "${_entry}/cmake" "${_entry}/src/platform" "${_entry}/prefix")
    foreach(_module PulpGpuRuntime.cmake PulpVellumLock.cmake)
        file(COPY "${MODULE_DIR}/${_module}" DESTINATION "${_entry}/cmake")
    endforeach()
    file(WRITE "${_entry}/cmake/PulpGpuRuntimeRecord.cmake"
        "include(\"${MODULE_DIR}/PulpGpuRuntimeRecord.cmake\")\n"
        "function(pulp_check_gpu_runtime_record prefix commit)\nendfunction()\n"
        "function(pulp_check_gpu_runtime_archive prefix archive digest)\nendfunction()\n"
        "function(pulp_find_gpu_runtime_package version dir out_error)\n"
        "  foreach(_t DeviceApi Bootstrap Device SkiaLogBridge)\n"
        "    add_library(VellumGpuRuntime::\${_t} INTERFACE IMPORTED)\n"
        "  endforeach()\n"
        "  set(\${out_error} \"\" PARENT_SCOPE)\n"
        "endfunction()\n")
    file(WRITE "${_entry}/src/platform/platform.c" "int pulp_platform_value(void) { return 1; }\n")
    file(WRITE "${_entry}/src/platform/CMakeLists.txt"
        "add_library(pulp-platform STATIC platform.c)\n"
        "add_library(platform-consumer STATIC platform.c)\n"
        "target_link_libraries(platform-consumer PRIVATE pulp-platform)\n")
    file(WRITE "${_entry}/src/CMakeLists.txt"
        "cmake_minimum_required(VERSION 3.24)\n"
        "project(gpu_runtime_entry LANGUAGES C)\n"
        "add_subdirectory(platform)\n"
        "set(APPLE 1)\n"
        "set(PULP_SKIA_PROVIDES_DAWN ON)\n"
        "set(SKIA_DIR \"${_entry}/no-skia-tree\")\n"
        "set(PULP_BENCHMARK OFF)\n"
        "set(PULP_GPU_RUNTIME_PREFIX \"${_entry}/prefix\" CACHE PATH \"\" FORCE)\n"
        "set(PULP_VELLUM_LOCK_FILE \"${LOCK_FILE}\" CACHE FILEPATH \"\" FORCE)\n"
        "include(\"${_entry}/cmake/PulpGpuRuntime.cmake\")\n"
        "message(STATUS \"entry PULP_HAS_GPU_RUNTIME=\${PULP_HAS_GPU_RUNTIME}\")\n")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -S "${_entry}/src" -B "${_entry}/build" ${_gen_args}
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "entry: a prefix configure through PulpGpuRuntime.cmake did not generate:\n${_out}${_err}")
    endif()
    if(NOT "${_out}${_err}" MATCHES "entry PULP_HAS_GPU_RUNTIME=TRUE")
        message(FATAL_ERROR "entry: PulpGpuRuntime.cmake did not reach the prefix path:\n${_out}${_err}")
    endif()
endblock()
message(STATUS "gpu-runtime-imported-global: ok (the control fails without the promotion)")
