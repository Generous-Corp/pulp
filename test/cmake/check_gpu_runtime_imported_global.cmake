# pulp_promote_imported_targets_global() lets a directory added before the
# gpu-runtime package is found resolve the package's imported targets. The
# fixture adds such a directory first, then defines an imported target the way
# a package config does. With the promotion the project generates; the control
# without it must fail on the same missing target, or the fixture does not
# reproduce the problem the promotion fixes. A target imported before the
# snapshot must stay local.
#   cmake -DMODULE=<PulpGpuRuntimeRecord.cmake> -DWORK_DIR=<dir> "-DGENERATOR=<gen>"
#         -P check_gpu_runtime_imported_global.cmake
cmake_minimum_required(VERSION 3.24)
if(NOT MODULE OR NOT WORK_DIR)
    message(FATAL_ERROR "MODULE and WORK_DIR are required")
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
message(STATUS "gpu-runtime-imported-global: ok (the control fails without the promotion)")
