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

# The forbidden links are generated as a cross product, so no spelling class
# is left to a hand-written list: every forbidden name, in every form an
# export can carry it (bare, in or as a namespace, as -l or -framework, as a
# static, versioned shared, macOS, text-stub, framework or Windows library
# path with either separator), unwrapped and inside each generator-expression
# wrapper. Each is linked by its own target in one export, and the refusal
# must name every one of those targets. Allowed links sit beside them in a
# target that must not be named.
set(_names skia Dawn_Native webgpu_dawn wgpu_native wgpu-native)
set(_forms
    "@N@" "vendorx::@N@" "@N@::core" "-l@N@" "-Wl,-l@N@" "-l:lib@N@.so" "-framework @N@"
    "/sdk/lib/lib@N@.a" "/sdk/lib/lib@N@.so.1.2" "/sdk/lib/lib@N@.dylib" "/sdk/lib/lib@N@.tbd"
    "/sdk/Frameworks/@N@.framework" "C:/sdk/lib/@N@.lib" "D:\\sdk\\lib\\@N@.dll.lib")
set(_wrappers "@X@" "$<LINK_ONLY:@X@>" "$<$<CONFIG:Release>:@X@>")
set(_export "${_device}")
set(_cases "")
set(_n 0)
foreach(_name IN LISTS _names)
    foreach(_form IN LISTS _forms)
        string(REPLACE "@N@" "${_name}" _item "${_form}")
        foreach(_wrapper IN LISTS _wrappers)
            string(REPLACE "@X@" "${_item}" _link "${_wrapper}")
            math(EXPR _n "${_n} + 1")
            string(REPLACE "\\" "\\\\" _escaped "${_link}")
            string(APPEND _export
                "add_library(Pulp::case-${_n} INTERFACE IMPORTED)\n"
                "set_target_properties(Pulp::case-${_n} PROPERTIES\n"
                "  INTERFACE_LINK_LIBRARIES \"Pulp::gpu-device;${_escaped}\"\n)\n")
            list(APPEND _cases "${_n}")
            set(_case_link_${_n} "${_link}")
        endforeach()
    endforeach()
endforeach()
string(APPEND _export
    "add_library(Pulp::provider-case INTERFACE IMPORTED)\n"
    "set_target_properties(Pulp::provider-case PROPERTIES\n"
    "  INTERFACE_LINK_LIBRARIES \"Vellum::skiadawnprovider\"\n)\n"
    "add_library(Pulp::config-prefix INTERFACE IMPORTED)\n"
    "set_target_properties(Pulp::config-prefix PROPERTIES\n"
    "  INTERFACE_LINK_LIBRARIES \"$<$<CONFIG:SkiaDebug>:Threads::Threads>\"\n)\n"
    "add_library(Pulp::config-nested INTERFACE IMPORTED)\n"
    "set_target_properties(Pulp::config-nested PROPERTIES\n"
    "  INTERFACE_LINK_LIBRARIES \"$<$<AND:$<CONFIG:SkiaDebug>,$<PLATFORM_ID:Darwin>>:Threads::Threads>;"
    "$<$<OR:$<CONFIG:DawnRelease>,$<CONFIG:WebGPU>>:-lm;-framework Metal>;"
    "$<$<CONFIG:Release>:-lm;$<$<CONFIG:SkiaDebug>:Threads::Threads;-framework QuartzCore>>\"\n)\n"
    "add_library(Pulp::nested-skia INTERFACE IMPORTED)\n"
    "set_target_properties(Pulp::nested-skia PROPERTIES\n"
    "  INTERFACE_LINK_LIBRARIES \"$<$<AND:$<CONFIG:Release>,$<PLATFORM_ID:Darwin>>:Threads::Threads;skia>\"\n)\n"
    "add_library(Pulp::deep-dawn INTERFACE IMPORTED)\n"
    "set_target_properties(Pulp::deep-dawn PROPERTIES\n"
    "  INTERFACE_LINK_LIBRARIES \"$<$<CONFIG:Release>:-lm;$<$<CONFIG:SkiaDebug>:Threads::Threads;dawn_native>>\"\n)\n")
set(_allowed_links
    "Pulp::gpu-device;$<LINK_ONLY:pulp::runtime>;Vellum::SkiaDawnProvider;"
    "/sdk/lib/libvellum-skia-dawn-provider-58490c5d53ce.dylib;Threads::Threads;"
    "$<$<PLATFORM_ID:Darwin>:-framework Metal>;-framework QuartzCore;-lm;C:/sdk/lib/pulp-runtime.lib;"
    "$<IF:$<CONFIG:SkiaDebug>,Threads::Threads,Pulp::gpu-device-api>")
string(APPEND _export
    "add_library(Pulp::allowed INTERFACE IMPORTED)\n"
    "set_target_properties(Pulp::allowed PROPERTIES\n"
    "  INTERFACE_LINK_LIBRARIES \"${_allowed_links}\"\n)\n")
file(WRITE "${WORK_DIR}/cross.cmake" "${_export}")
execute_process(
    COMMAND "${CMAKE_COMMAND}" "-DBUILD_DIR=${WORK_DIR}" "-DEXPORT_FILE=${WORK_DIR}/cross.cmake"
            -P "${CHECKER}"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
set(_text "${_out}${_err}")
set(_failures "")
if(_rc EQUAL 0)
    list(APPEND _failures "the cross-product export passed: ${_text}")
endif()
foreach(_k IN LISTS _cases)
    string(FIND "${_text}" "Pulp::case-${_k} links " _at)
    if(_at EQUAL -1)
        list(APPEND _failures "not refused: ${_case_link_${_k}}")
    endif()
endforeach()
string(FIND "${_text}" "Pulp::allowed links" _allowed_at)
if(NOT _allowed_at EQUAL -1)
    list(APPEND _failures "an allowed link was refused: ${_text}")
endif()
string(FIND "${_text}" "Pulp::provider-case links Vellum::skiadawnprovider" _case_provider_at)
if(_case_provider_at EQUAL -1)
    list(APPEND _failures "case-distinct provider target was not refused: ${_text}")
endif()
string(FIND "${_text}" "Pulp::config-prefix links" _config_prefix_at)
if(NOT _config_prefix_at EQUAL -1)
    list(APPEND _failures "condition operand was treated as a link: ${_text}")
endif()
string(FIND "${_text}" "Pulp::config-nested links" _config_nested_at)
if(NOT _config_nested_at EQUAL -1)
    list(APPEND _failures "a nested condition operand was treated as a link: ${_text}")
endif()
string(FIND "${_text}" "Pulp::nested-skia links" _nested_skia_at)
if(_nested_skia_at EQUAL -1)
    list(APPEND _failures "skia inside a nested condition's list value was not refused: ${_text}")
endif()
string(FIND "${_text}" "Pulp::deep-dawn links" _deep_dawn_at)
if(_deep_dawn_at EQUAL -1)
    list(APPEND _failures "dawn inside a conditional nested in a list value was not refused: ${_text}")
endif()

# An IF can link either branch: skia in the then branch, and dawn in the else
# branch, are each refused, while its condition never counts as a link.
foreach(_if_case IN ITEMS
        "if-then|skia|$<IF:$<CONFIG:Release>,skia,Threads::Threads>"
        "if-else|dawn_native|$<IF:$<CONFIG:Release>,Threads::Threads,dawn_native>")
    string(REPLACE "|" ";" _if_parts "${_if_case}")
    list(GET _if_parts 0 _if_name)
    list(GET _if_parts 1 _if_bad)
    list(GET _if_parts 2 _if_link)
    _run_case(${_if_name} "${_if_link}" _rc _text)
    # The refusal names the branch that links, not the condition.
    string(FIND "${_text}" "Pulp::gpu-compute links ${_if_bad}" _if_at)
    if(_rc EQUAL 0 OR _if_at EQUAL -1)
        list(APPEND _failures "${_if_name}: a forbidden link in one IF branch was not refused (rc ${_rc}): ${_text}")
    endif()
endforeach()

# The device control needs a real provider link. A mention in a disabled or
# conditional branch links nothing (or not always), so it must not pass; the
# bare and LINK_ONLY spellings an export writes must.
foreach(_control_case IN ITEMS
        "disabled|fail|Pulp::gpu-device-api;$<0:Vellum::SkiaDawnProvider>"
        "conditional|fail|Pulp::gpu-device-api;$<$<CONFIG:Release>:Vellum::SkiaDawnProvider>"
        "if-branch|fail|$<IF:$<CONFIG:Release>,Vellum::SkiaDawnProvider,Pulp::gpu-device-api>"
        "link-only|pass|Pulp::gpu-device-api;$<LINK_ONLY:Vellum::SkiaDawnProvider>")
    string(REPLACE "|" ";" _parts "${_control_case}")
    list(GET _parts 0 _control_name)
    list(GET _parts 1 _control_expect)
    list(SUBLIST _parts 2 -1 _control_links)
    set(_control_file "${WORK_DIR}/control-${_control_name}.cmake")
    file(WRITE "${_control_file}"
        "add_library(Pulp::gpu-device STATIC IMPORTED)\n"
        "set_target_properties(Pulp::gpu-device PROPERTIES\n"
        "  INTERFACE_LINK_LIBRARIES \"${_control_links}\"\n)\n")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" "-DBUILD_DIR=${WORK_DIR}" "-DEXPORT_FILE=${_control_file}"
                -P "${CHECKER}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(_control_expect STREQUAL "pass" AND NOT _rc EQUAL 0)
        list(APPEND _failures "control-${_control_name}: a real provider link was refused: ${_out}${_err}")
    elseif(_control_expect STREQUAL "fail" AND
           (_rc EQUAL 0 OR NOT "${_out}${_err}" MATCHES "does not link"))
        list(APPEND _failures "control-${_control_name}: a provider that is not always linked satisfied the device control (rc ${_rc}): ${_out}${_err}")
    endif()
endforeach()

# A provider lookalike must not satisfy the device control. This is a separate
# export because the cross-product export intentionally has the exact provider.
set(_bad_control "${WORK_DIR}/bad-control.cmake")
file(WRITE "${_bad_control}"
    "add_library(Pulp::gpu-device STATIC IMPORTED)\n"
    "set_target_properties(Pulp::gpu-device PROPERTIES\n"
    "  INTERFACE_LINK_LIBRARIES \"Vellum::SkiaDawnProviderLookalike\"\n)\n")
execute_process(
    COMMAND "${CMAKE_COMMAND}" "-DBUILD_DIR=${WORK_DIR}" "-DEXPORT_FILE=${_bad_control}"
            -P "${CHECKER}"
    RESULT_VARIABLE _control_rc OUTPUT_VARIABLE _control_out ERROR_VARIABLE _control_err)
if(_control_rc EQUAL 0 OR NOT "${_control_out}${_control_err}" MATCHES "does not link")
    list(APPEND _failures "provider lookalike satisfied the device control: ${_control_out}${_control_err}")
endif()

# The same allowed links alone pass, so the refusal above is not the export
# failing as a whole.
_run_case(clean
    "${_allowed_links}"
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
message(STATUS "sdk-export-single-dawn-cases: ${_n} generated forbidden links and a nested install refused, allowed links and a clean tree pass, stray script ignored")
