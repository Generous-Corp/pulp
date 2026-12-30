cmake_minimum_required(VERSION 3.24)

# SOURCE LINT — every format helper that produces a loadable module or app must
# call pulp_stage_runtime_dependencies() (WAH-11).
#
# Deliberately labelled a lint, not a proof. It greps helper text, exactly like
# the ICU sidecar check it sits beside, and it inherits that check's limits: it
# cannot tell you the call reached a target or that a file landed. The
# behavioral proof is cmake-installed-sdk-runtime-staging, which builds a real
# consumer against a real installed SDK.
#
# It exists because a missing call is otherwise invisible until a bundle is
# shipped. `pulp_stage_runtime_dependencies()` is now defined in BOTH builds
# (PulpRuntimeStaging.cmake, included by the root CMakeLists and by
# PulpConfig.cmake.in), so the call sites are unguarded and a forgotten call is
# a configure error via pulp_assert_runtime_dependencies_staged(). This lint is
# the belt to that braces: it catches a helper that drops BOTH lines together,
# which the assertion cannot see because the assertion is one of them.

if(NOT DEFINED PULP_SOURCE_DIR)
    message(FATAL_ERROR "PULP_SOURCE_DIR is required")
endif()

set(_failures "")
file(READ "${PULP_SOURCE_DIR}/tools/cmake/PulpRuntimeStaging.cmake" _staging_module)
foreach(_needle
        "function(pulp_register_runtime_dependency_target runtime_target)"
        "function(pulp_register_macho_linked_runtime_dependency_target runtime_target)"
        "PULP_RUNTIME_DEPENDENCY_TARGETS"
        "$<TARGET_FILE:\${_runtime_target}>"
        "$<TARGET_FILE_NAME:\${_runtime_target}>")
    string(FIND "${_staging_module}" "${_needle}" _found)
    if(_found EQUAL -1)
        list(APPEND _failures
            "PulpRuntimeStaging.cmake: missing registered-runtime contract ${_needle}")
    endif()
endforeach()

file(READ "${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumEditorPackage.cmake"
    _vellum_integration)
string(FIND "${_vellum_integration}"
    "pulp_register_macho_linked_runtime_dependency_target(Vellum::SkiaDawnProvider)"
    _vellum_provider_registration)
if(_vellum_provider_registration EQUAL -1)
    list(APPEND _failures
        "PulpVellumEditorPackage.cmake: Vellum's Mach-O provider is not registered for runtime staging")
endif()

# The retired Vellum D15 provider leaves no linked-runtime staging behind: no
# Vellum::Gpu runtime is registered, installed or recreated for consumers.
foreach(_pulp_d15_file core/gpu_audio/CMakeLists.txt tools/cmake/PulpInstallRules.cmake
        tools/cmake/PulpConfig.cmake.in)
    file(READ "${PULP_SOURCE_DIR}/${_pulp_d15_file}" _pulp_d15_text)
    foreach(_needle "Vellum::Gpu" "Pulp::gpu-audio-vellum-provider")
        string(FIND "${_pulp_d15_text}" "${_needle}" _found)
        if(NOT _found EQUAL -1)
            list(APPEND _failures "${_pulp_d15_file}: the retired D15 provider is still wired (${_needle})")
        endif()
    endforeach()
endforeach()

file(READ "${PULP_SOURCE_DIR}/tools/cmake/PulpInstallRules.cmake" _install_rules)
string(FIND "${_install_rules}" "PulpStageMachOLinkedRuntime.cmake" _found)
if(_found EQUAL -1)
    list(APPEND _failures "PulpInstallRules.cmake: missing PulpStageMachOLinkedRuntime.cmake")
endif()

# Each entry: <helper file>|<target expression the helper creates>
set(_expected_sites
    "tools/cmake/PulpPluginFormats.cmake|\${target}_VST3"
    "tools/cmake/PulpPluginFormats.cmake|\${target}_CLAP"
    # LV2 is a loadable module too: dropping this entry lets its bundle build
    # successfully while omitting renderer sidecars from editor-enabled builds.
    "tools/cmake/PulpPluginFormats.cmake|\${target}_LV2"
    "tools/cmake/PulpPluginFormats.cmake|\${target}_AAX"
    "tools/cmake/PulpPluginFormats.cmake|\${target}_AU"
    "tools/cmake/PulpAppTargets.cmake|\${target}_Standalone"
    "tools/cmake/PulpAuv3.cmake|\${fw_target}"
    "tools/cmake/PulpAuv3.cmake|\${target}_AUv3"
)

foreach(_site IN LISTS _expected_sites)
    string(REPLACE "|" ";" _parts "${_site}")
    list(GET _parts 0 _rel_path)
    list(GET _parts 1 _target_expr)

    set(_abs "${PULP_SOURCE_DIR}/${_rel_path}")
    if(NOT EXISTS "${_abs}")
        list(APPEND _failures "${_rel_path}: file not found")
        continue()
    endif()
    file(READ "${_abs}" _content)

    # Match the literal call text. `${...}` is not a regex metasequence here
    # because the file is read as data, but the braces and dollar are, so quote
    # by searching for the plain substring via string(FIND).
    set(_needle "pulp_stage_runtime_dependencies(${_target_expr})")
    string(FIND "${_content}" "${_needle}" _found)
    if(_found EQUAL -1)
        list(APPEND _failures
            "${_rel_path}: no ${_needle}")
    endif()

    set(_assert_needle
        "pulp_assert_runtime_dependencies_staged(${_target_expr})")
    string(FIND "${_content}" "${_assert_needle}" _found_assert)
    if(_found_assert EQUAL -1)
        list(APPEND _failures
            "${_rel_path}: no ${_assert_needle}")
    endif()
endforeach()

# Every macOS bundle is also checked for libraries it loads but does not carry.
# The iOS extension is left out: its flat layout is not what the check reads.
foreach(_site
        "PulpPluginFormats.cmake|_pulp_check_format_bundle(\${target}_VST3)"
        "PulpPluginFormats.cmake|_pulp_check_format_bundle(\${target}_CLAP)"
        "PulpPluginFormats.cmake|_pulp_check_format_bundle(\${target}_LV2 BINARY_ONLY)"
        "PulpPluginFormats.cmake|_pulp_check_format_bundle(\${target}_AAX)"
        "PulpPluginFormats.cmake|pulp_validate_bundle_relocatable(\${target}_AU)"
        "PulpAppTargets.cmake|_pulp_check_format_bundle(\${target}_Standalone)"
        "PulpAuv3.cmake|_pulp_check_format_bundle(\${fw_target} BINARY_ONLY)"
        "PulpAuv3.cmake|_pulp_check_format_bundle(\${host_target})")
    string(REPLACE "|" ";" _parts "${_site}")
    list(GET _parts 0 _file)
    list(GET _parts 1 _needle)
    file(READ "${PULP_SOURCE_DIR}/tools/cmake/${_file}" _content)
    string(FIND "${_content}" "${_needle}" _found)
    if(_found EQUAL -1)
        list(APPEND _failures "${_file}: no ${_needle}")
    endif()
endforeach()

# LV2 has an editorless branch in addition to its hosted path. Keep a focused
# regression for that branch: the generic call-site check above catches a
# removed staging call, while this assertion catches a change that would make
# NO_EDITOR LV2 targets fail their configure-time staging contract.
file(READ "${PULP_SOURCE_DIR}/tools/cmake/PulpPluginFormats.cmake" _plugin_formats)
string(FIND "${_plugin_formats}"
    "_pulp_mark_editorless_runtime(\${target}_LV2)" _lv2_editorless)
if(_lv2_editorless EQUAL -1)
    list(APPEND _failures
        "PulpPluginFormats.cmake: LV2 editorless path no longer marks runtime staging")
endif()

# Windows VST3 assembly must retain the module for NO_EDITOR targets while
# skipping editor-only sidecars.  The latter are not staged by the deliberate
# editorless path, so an unconditional copy would fail only on Windows.
string(FIND "${_plugin_formats}"
    "if(NOT PULP_\${target}_NO_EDITOR)\n            pulp_expected_runtime_dependencies(_pulp_vst3_runtime_files)"
    _vst3_editorless_sidecar_guard)
if(_vst3_editorless_sidecar_guard EQUAL -1)
    list(APPEND _failures
        "PulpPluginFormats.cmake: Windows VST3 sidecar assembly is not guarded for NO_EDITOR")
endif()

# Reused build directories must not retain runtime sidecars from an earlier
# editor/provider configuration.  The assembly step removes the managed
# Windows names before copying the current module and sidecars.
foreach(_needle
        "-E rm -f"
        "${_pulp_vst3_windows_contents}/wgpu_native.dll"
        "${_pulp_vst3_windows_contents}/libwgpu_native.dll"
        "${_pulp_vst3_windows_contents}/icudtl.dat")
    string(FIND "${_plugin_formats}" "${_needle}" _found)
    if(_found EQUAL -1)
        list(APPEND _failures
            "PulpPluginFormats.cmake: Windows VST3 assembly does not clear managed stale sidecars (${_needle})")
    endif()
endforeach()

file(READ "${PULP_SOURCE_DIR}/tools/cmake/PulpBuildInfo.cmake" _build_info)
foreach(_needle
        "PULP_EDITORLESS_RUNTIME TRUE"
        "get_target_property(_editorless \${format_target} PULP_EDITORLESS_RUNTIME)"
        "if(_staged AND NOT _editorless AND WIN32 AND SKIA_FOUND)")
    string(FIND "${_plugin_formats}${_build_info}" "${_needle}" _found)
    if(_found EQUAL -1)
        list(APPEND _failures
            "editorless build-info metadata is not excluded from runtime sidecars: ${_needle}")
    endif()
endforeach()

# VST3 build-info reads PULP_RUNTIME_DEPENDENCIES_STAGED to declare the
# sidecars that the target carries.  Keep the attach after staging so a
# Windows GPU bundle cannot contain wgpu_native.dll while its metadata claims
# only ICU (the old order produced exactly that portable-package mismatch).
string(FIND "${_plugin_formats}" "_pulp_attach_plugin_runtime_manifest(\${target} \${target}_VST3)" _vst3_manifest_pos)
string(FIND "${_plugin_formats}" "pulp_stage_runtime_dependencies(\${target}_VST3)" _vst3_stage_pos)
if(_vst3_manifest_pos GREATER -1 AND _vst3_stage_pos GREATER -1
   AND _vst3_manifest_pos LESS _vst3_stage_pos)
    list(APPEND _failures
        "PulpPluginFormats.cmake: VST3 build-info is attached before runtime staging")
endif()

# No format helper may call the wgpu primitive directly. It copies ONLY the wgpu
# runtime — no Apple @loader_path rpath, no Windows ICU data — so a call site
# left on it produces a module that builds clean and then fails once shared or
# once it renders text. Two files legitimately reference it and are exempt
# below: the consumer-side fallback definition, and the delegating entry point.
file(GLOB_RECURSE _helper_files "${PULP_SOURCE_DIR}/tools/cmake/*.cmake")
foreach(_helper IN LISTS _helper_files)
    get_filename_component(_helper_name "${_helper}" NAME)
    if(_helper_name STREQUAL "PulpWebGpuImportedTarget.cmake")
        continue()  # supplies the consumer-side fallback definition
    endif()
    if(_helper_name STREQUAL "PulpRuntimeStaging.cmake")
        continue()  # DELEGATES the wgpu copy to it, which is the design
    endif()
    file(READ "${_helper}" _content)
    string(FIND "${_content}" "target_copy_webgpu_binaries(" _legacy)
    if(NOT _legacy EQUAL -1)
        list(APPEND _failures
            "${_helper_name}: still calls target_copy_webgpu_binaries(); use "
            "pulp_stage_runtime_dependencies()")
    endif()
endforeach()

if(_failures)
    string(REPLACE ";" "\n  " _rendered "${_failures}")
    message(FATAL_ERROR
        "Runtime-staging call sites are incomplete:\n  ${_rendered}\n"
        "A format helper that skips pulp_stage_runtime_dependencies() produces "
        "a module with no wgpu runtime, no Apple @loader_path rpath, and — on "
        "Windows — no icudtl.dat, which traps the host process on the first "
        "text render.")
endif()

message(STATUS "runtime_staging_call_sites_verified=true")
