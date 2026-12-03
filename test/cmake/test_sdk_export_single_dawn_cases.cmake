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
    "linker-flag|Pulp::gpu-device^-lwgpu_native|-lwgpu_native"
    "linker-flag-via-wl|Pulp::gpu-device^-Wl,-lwebgpu|-lwebgpu"
    "linker-flag-file|$<LINK_ONLY:-l:libwgpu_native.so>|libwgpu_native.so"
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

# The install check reads the scripts `cmake --install` runs: the root
# cmake_install.cmake and what it includes, at any depth. A validator
# installed two includes down is refused and the script named; a script
# under the tree that nothing includes (as this test's own trees are, inside
# the real build tree) is not read; an include of a missing script gives no
# verdict.
function(_run_tree name mode out_rc out_text)
    set(_tree "${WORK_DIR}/${name}")
    # file(WRITE) creates missing parents too; made explicit for the reader.
    file(MAKE_DIRECTORY "${_tree}/CMakeFiles/Export/0a1b" "${_tree}/core/render" "${_tree}/stray")
    file(WRITE "${_tree}/CMakeFiles/Export/0a1b/PulpTargets.cmake" "${_device}")
    file(WRITE "${_tree}/cmake_install.cmake"
        "if(NOT CMAKE_INSTALL_LOCAL_ONLY)\n  include(\"${_tree}/core/cmake_install.cmake\")\nendif()\n")
    set(_render "# nothing installed here\n")
    if(mode STREQUAL "nested")
        set(_render "file(INSTALL DESTINATION \"bin\" TYPE EXECUTABLE FILES \"${_tree}/core/render/pulp-wgsl-validate\")\n")
    endif()
    set(_core "include(\"${_tree}/core/render/cmake_install.cmake\")\n")
    if(mode STREQUAL "dangling")
        string(APPEND _core "include(\"${_tree}/core/gone/cmake_install.cmake\")\n")
    endif()
    file(WRITE "${_tree}/core/cmake_install.cmake" "${_core}")
    file(WRITE "${_tree}/core/render/cmake_install.cmake" "${_render}")
    file(WRITE "${_tree}/stray/cmake_install.cmake"
        "file(INSTALL DESTINATION \"bin\" FILES \"${_tree}/stray/pulp-wgsl-validate\")\n")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" "-DBUILD_DIR=${_tree}" -P "${CHECKER}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    set(${out_rc} "${_rc}" PARENT_SCOPE)
    set(${out_text} "${_out}${_err}" PARENT_SCOPE)
endfunction()
_run_tree(nested-install nested _rc _text)
string(FIND "${_text}" "core/render/cmake_install.cmake installs pulp-wgsl-validate" _at)
string(FIND "${_text}" "stray/cmake_install.cmake" _stray)
if(_rc EQUAL 0 OR _at EQUAL -1 OR NOT _stray EQUAL -1)
    list(APPEND _failures "nested-install: expected a refusal naming core/render/cmake_install.cmake and not stray/ (rc ${_rc}): ${_text}")
endif()
_run_tree(clean-tree clean _rc _text)
if(NOT _rc EQUAL 0 OR NOT _text MATCHES "any of 3 install script")
    list(APPEND _failures "clean-tree: expected a pass reading the 3 included scripts (rc ${_rc}): ${_text}")
endif()
_run_tree(dangling-include dangling _rc _text)
if(_rc EQUAL 0 OR NOT _text MATCHES "core/gone/cmake_install.cmake" OR NOT _text MATCHES "does not exist")
    list(APPEND _failures "dangling-include: expected no verdict naming core/gone (rc ${_rc}): ${_text}")
endif()

if(_failures)
    list(JOIN _failures "\n  " _joined)
    message(FATAL_ERROR "sdk-export-single-dawn-cases:\n  ${_joined}")
endif()
list(LENGTH _refused _n)
message(STATUS "sdk-export-single-dawn-cases: ${_n} forbidden spellings and a nested install refused, clean export and tree pass, stray script ignored")
