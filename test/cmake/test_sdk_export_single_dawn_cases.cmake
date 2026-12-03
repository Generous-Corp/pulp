# Drives check_sdk_export_single_dawn.cmake over generated exports: each
# spelling of a forbidden link must be refused and named, and an export whose
# only Dawn is Vellum's provider (with generator expressions and namespaced
# Pulp targets around it) must pass, so the match is neither blind to a form
# nor so broad that a clean export fails.
#
#   -DCHECKER   path to check_sdk_export_single_dawn.cmake
#   -DWORK_DIR  scratch directory for the generated exports
if(NOT CHECKER OR NOT WORK_DIR)
    message(FATAL_ERROR "CHECKER and WORK_DIR are required")
endif()
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")

string(CONCAT _device "add_library(Pulp::gpu-device STATIC IMPORTED)\n"
    "set_target_properties(Pulp::gpu-device PROPERTIES\n"
    "  INTERFACE_LINK_LIBRARIES \"Pulp::gpu-device-api;Vellum::SkiaDawnProvider\"\n)\n")

function(_run_case name links out_rc out_text)
    set(_file "${WORK_DIR}/${name}.cmake")
    string(REPLACE "^" ";" links "${links}")
    file(WRITE "${_file}" "${_device}"
        "add_library(Pulp::gpu-compute INTERFACE IMPORTED)\n"
        "set_target_properties(Pulp::gpu-compute PROPERTIES\n"
        "  INTERFACE_LINK_LIBRARIES \"${links}\"\n)\n")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" "-DBUILD_DIR=${WORK_DIR}" "-DEXPORT_FILE=${_file}"
                -P "${CHECKER}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    set(${out_rc} "${_rc}" PARENT_SCOPE)
    set(${out_text} "${_out}${_err}" PARENT_SCOPE)
endfunction()

# name | link list, with ^ for ; | the item the refusal must name
set(_refused
    "bare-target|Pulp::gpu-device^webgpu|webgpu"
    "link-only|Pulp::gpu-device^$<LINK_ONLY:webgpu>|webgpu"
    "namespaced-dawn|Pulp::gpu-device^dawn::webgpu_dawn|dawn::webgpu_dawn"
    "wgpu-dylib-in-config-genex|$<$<CONFIG:Release>:/sdk/lib/libwgpu_native.dylib>|/sdk/lib/libwgpu_native.dylib"
    "wgpu-implib|Pulp::gpu-device^C:/sdk/lib/wgpu_native.dll.lib|C:/sdk/lib/wgpu_native.dll.lib"
    "wgpu-implib-in-genex|$<LINK_ONLY:D:\\sdk\\lib\\wgpu_native.lib>|D:\\sdk\\lib\\wgpu_native.lib"
    "wgpu-so|/sdk/lib/libwgpu_native.so|/sdk/lib/libwgpu_native.so"
    "dawn-archive|Pulp::gpu-device^/sdk/lib/libdawn_proc_compat.a|/sdk/lib/libdawn_proc_compat.a"
    "wgpu-hyphenated-target|Pulp::gpu-device^wgpu-native|wgpu-native"
    "wgpu-namespaced-target|Pulp::gpu-device^$<LINK_ONLY:wgpu::native>|wgpu::native"
    "dawn-namespace|Pulp::gpu-device^Dawn::dawn_native|Dawn::dawn_native"
    "skia-target|Pulp::gpu-device^skia::skia|skia::skia"
    "skia-archive|$<LINK_ONLY:/sdk/lib/libskia.a>|/sdk/lib/libskia.a")

set(_failures "")
foreach(_case IN LISTS _refused)
    string(REPLACE "|" ";" _parts "${_case}")
    list(GET _parts 0 _name)
    list(GET _parts 1 _links)
    list(GET _parts 2 _item)
    _run_case("${_name}" "${_links}" _rc _text)
    string(FIND "${_text}" "Pulp::gpu-compute links ${_item}" _at)
    if(_rc EQUAL 0 OR _at EQUAL -1)
        list(APPEND _failures "${_name}: expected a refusal naming '${_item}' (rc ${_rc}): ${_text}")
    endif()
endforeach()

_run_case(clean
    "Pulp::gpu-device^$<LINK_ONLY:pulp::runtime>^Vellum::SkiaDawnProvider^$<$<PLATFORM_ID:Darwin>:-framework Metal>"
    _rc _text)
if(NOT _rc EQUAL 0)
    list(APPEND _failures "clean: an export linking only the provider was refused: ${_text}")
endif()

if(_failures)
    list(JOIN _failures "\n  " _joined)
    message(FATAL_ERROR "sdk-export-single-dawn-cases:\n  ${_joined}")
endif()
list(LENGTH _refused _n)
message(STATUS "sdk-export-single-dawn-cases: ${_n} forbidden spellings refused, clean export passes")
