# PulpSdkProvenance.cmake — canonical installed-SDK distribution contract.
#
# Marker-free SDKs remain usable for local compatibility, but are never
# distribution-eligible. A present marker is authoritative; malformed or
# unknown release/development polarity fails closed during find_package(Pulp).

set(PULP_SDK_PROVENANCE_KIND "unmarked")
set(PULP_SDK_DEVELOPMENT FALSE)
set(PULP_SDK_DISTRIBUTION_ELIGIBLE FALSE)
set(PULP_SDK_SOURCE_GIT_SHA "")
set(PULP_SDK_PLATFORM "")
set(PULP_SDK_AUDIO_PROBES_ENABLED "")
set(PULP_SDK_INSPECTOR_ENABLED "")
# Whether the installed pulp-view-script carries the shell exec/execAsync JS
# bridge (`features.bridge_exec` on a release or profile marker, top-level
# `bridge_exec` on a source install). Empty when the marker predates the key.
set(PULP_SDK_BRIDGE_EXEC_ENABLED "")
# The PULP_PROFILE the SDK was configured under (top-level `build_profile` on
# every marker kind). Empty when the marker predates the key; a release marker
# that carries it must say `release`.
set(PULP_SDK_BUILD_PROFILE "")

set(_pulp_sdk_provenance "${PULP_SDK_DIR}/sdk-provenance.json")
if(EXISTS "${_pulp_sdk_provenance}")
    file(READ "${_pulp_sdk_provenance}" _pulp_sdk_provenance_json)
    string(JSON _pulp_sdk_schema ERROR_VARIABLE _pulp_sdk_schema_error
           GET "${_pulp_sdk_provenance_json}" schema)
    string(JSON _pulp_sdk_kind ERROR_VARIABLE _pulp_sdk_kind_error
           GET "${_pulp_sdk_provenance_json}" kind)
    string(JSON _pulp_sdk_eligible ERROR_VARIABLE _pulp_sdk_eligible_error
           GET "${_pulp_sdk_provenance_json}" distribution_eligible)
    string(JSON _pulp_sdk_source_sha ERROR_VARIABLE _pulp_sdk_sha_error
           GET "${_pulp_sdk_provenance_json}" source_git_sha)
    string(JSON _pulp_sdk_schema_type ERROR_VARIABLE _pulp_sdk_schema_type_error
           TYPE "${_pulp_sdk_provenance_json}" schema)
    string(JSON _pulp_sdk_kind_type ERROR_VARIABLE _pulp_sdk_kind_type_error
           TYPE "${_pulp_sdk_provenance_json}" kind)
    string(JSON _pulp_sdk_eligible_type ERROR_VARIABLE _pulp_sdk_eligible_type_error
           TYPE "${_pulp_sdk_provenance_json}" distribution_eligible)
    string(JSON _pulp_sdk_sha_type ERROR_VARIABLE _pulp_sdk_sha_type_error
           TYPE "${_pulp_sdk_provenance_json}" source_git_sha)
    if(_pulp_sdk_schema_error OR _pulp_sdk_kind_error OR
       _pulp_sdk_eligible_error OR _pulp_sdk_sha_error OR
       _pulp_sdk_schema_type_error OR _pulp_sdk_kind_type_error OR
       _pulp_sdk_eligible_type_error OR _pulp_sdk_sha_type_error)
        message(FATAL_ERROR
            "Pulp SDK provenance is malformed at ${_pulp_sdk_provenance}; "
            "refusing to guess whether this SDK can be distributed.")
    endif()
    string(LENGTH "${_pulp_sdk_source_sha}" _pulp_sdk_source_sha_length)
    if(NOT _pulp_sdk_schema_type STREQUAL "STRING" OR
       NOT _pulp_sdk_kind_type STREQUAL "STRING" OR
       NOT _pulp_sdk_eligible_type STREQUAL "BOOLEAN" OR
       NOT _pulp_sdk_sha_type STREQUAL "STRING" OR
       NOT _pulp_sdk_source_sha MATCHES "^[0-9a-f]+$" OR
       NOT _pulp_sdk_source_sha_length EQUAL 40 OR
       NOT _pulp_sdk_schema STREQUAL "pulp.sdk-provenance.v1")
        message(FATAL_ERROR
            "Pulp SDK provenance at ${_pulp_sdk_provenance} has an unknown "
            "or unsafe contract; refusing to consume it.")
    endif()

    # Development and source-install markers are not distribution eligible,
    # but they carry the target platform: older markers may not, and are still
    # accepted locally, while a present field gets the same ABI guard as an
    # official SDK below.
    if(_pulp_sdk_kind MATCHES "^(development|source-install)$")
        string(JSON _pulp_sdk_platform ERROR_VARIABLE _pulp_sdk_platform_error
               GET "${_pulp_sdk_provenance_json}" platform)
        string(JSON _pulp_sdk_platform_type ERROR_VARIABLE _pulp_sdk_platform_type_error
               TYPE "${_pulp_sdk_provenance_json}" platform)
        if(NOT _pulp_sdk_platform_error)
            if(_pulp_sdk_platform_type_error OR
               NOT _pulp_sdk_platform_type STREQUAL "STRING" OR
               NOT _pulp_sdk_platform MATCHES "^(android|darwin|ios|linux|windows)-[a-z0-9-]+$")
                message(FATAL_ERROR
                    "Pulp ${_pulp_sdk_kind} provenance has an invalid platform; refusing to consume it.")
            endif()
            set(PULP_SDK_PLATFORM "${_pulp_sdk_platform}")
        endif()
    endif()

    if(_pulp_sdk_kind STREQUAL "development")
        if(_pulp_sdk_eligible)
            message(FATAL_ERROR
                "Pulp SDK provenance at ${_pulp_sdk_provenance} has an unknown "
                "or unsafe contract; refusing to consume it.")
        endif()
        set(PULP_SDK_DEVELOPMENT TRUE)
        # Development profiles may legitimately carry either value; export it so
        # a consumer can refuse a shell-capable SDK for its own reasons. The
        # forge-dev/trace profiles record it under features; the dev-experiment
        # document records it at top level, so read either.
        string(JSON _pulp_sdk_bridge_exec_type ERROR_VARIABLE _pulp_sdk_bridge_exec_error
               TYPE "${_pulp_sdk_provenance_json}" features bridge_exec)
        if(NOT _pulp_sdk_bridge_exec_error AND _pulp_sdk_bridge_exec_type STREQUAL "BOOLEAN")
            string(JSON PULP_SDK_BRIDGE_EXEC_ENABLED
                   GET "${_pulp_sdk_provenance_json}" features bridge_exec)
        else()
            string(JSON _pulp_sdk_bridge_exec_type ERROR_VARIABLE _pulp_sdk_bridge_exec_error
                   TYPE "${_pulp_sdk_provenance_json}" bridge_exec)
            if(NOT _pulp_sdk_bridge_exec_error AND _pulp_sdk_bridge_exec_type STREQUAL "BOOLEAN")
                string(JSON PULP_SDK_BRIDGE_EXEC_ENABLED
                       GET "${_pulp_sdk_provenance_json}" bridge_exec)
            endif()
        endif()
    elseif(_pulp_sdk_kind STREQUAL "source-install")
        string(JSON _pulp_sdk_dirty ERROR_VARIABLE _pulp_sdk_dirty_error
               GET "${_pulp_sdk_provenance_json}" source_git_dirty)
        string(JSON _pulp_sdk_dirty_type ERROR_VARIABLE _pulp_sdk_dirty_type_error
               TYPE "${_pulp_sdk_provenance_json}" source_git_dirty)
        if(_pulp_sdk_eligible OR _pulp_sdk_dirty_error OR
           _pulp_sdk_dirty_type_error OR
           NOT _pulp_sdk_dirty_type STREQUAL "BOOLEAN")
            message(FATAL_ERROR "Pulp source install provenance is unsafe at ${_pulp_sdk_provenance}")
        endif()
        string(JSON _pulp_sdk_bridge_exec_type ERROR_VARIABLE _pulp_sdk_bridge_exec_error
               TYPE "${_pulp_sdk_provenance_json}" bridge_exec)
        if(NOT _pulp_sdk_bridge_exec_error AND _pulp_sdk_bridge_exec_type STREQUAL "BOOLEAN")
            string(JSON PULP_SDK_BRIDGE_EXEC_ENABLED
                   GET "${_pulp_sdk_provenance_json}" bridge_exec)
        endif()
        set(PULP_SDK_DEVELOPMENT TRUE)
    elseif(_pulp_sdk_kind STREQUAL "release")
        string(JSON _pulp_sdk_profile ERROR_VARIABLE _pulp_sdk_profile_error
               GET "${_pulp_sdk_provenance_json}" profile)
        string(JSON _pulp_sdk_dirty ERROR_VARIABLE _pulp_sdk_dirty_error
               GET "${_pulp_sdk_provenance_json}" source_git_dirty)
        string(JSON _pulp_sdk_build_type ERROR_VARIABLE _pulp_sdk_build_type_error
               GET "${_pulp_sdk_provenance_json}" build_type)
        string(JSON _pulp_sdk_audio_probes ERROR_VARIABLE _pulp_sdk_audio_probes_error
               GET "${_pulp_sdk_provenance_json}" features audio_probes)
        string(JSON _pulp_sdk_inspector ERROR_VARIABLE _pulp_sdk_inspector_error
               GET "${_pulp_sdk_provenance_json}" features inspector)
        string(JSON _pulp_sdk_version ERROR_VARIABLE _pulp_sdk_version_error
               GET "${_pulp_sdk_provenance_json}" sdk_version)
        string(JSON _pulp_sdk_source_ref ERROR_VARIABLE _pulp_sdk_source_ref_error
               GET "${_pulp_sdk_provenance_json}" source_git_ref)
        string(JSON _pulp_sdk_platform ERROR_VARIABLE _pulp_sdk_platform_error
               GET "${_pulp_sdk_provenance_json}" platform)
        string(JSON _pulp_sdk_profile_type ERROR_VARIABLE _pulp_sdk_profile_type_error
               TYPE "${_pulp_sdk_provenance_json}" profile)
        string(JSON _pulp_sdk_dirty_type ERROR_VARIABLE _pulp_sdk_dirty_type_error
               TYPE "${_pulp_sdk_provenance_json}" source_git_dirty)
        string(JSON _pulp_sdk_build_type_type ERROR_VARIABLE _pulp_sdk_build_type_type_error
               TYPE "${_pulp_sdk_provenance_json}" build_type)
        string(JSON _pulp_sdk_audio_probes_type
               ERROR_VARIABLE _pulp_sdk_audio_probes_type_error
               TYPE "${_pulp_sdk_provenance_json}" features audio_probes)
        string(JSON _pulp_sdk_inspector_type ERROR_VARIABLE _pulp_sdk_inspector_type_error
               TYPE "${_pulp_sdk_provenance_json}" features inspector)
        string(JSON _pulp_sdk_version_type ERROR_VARIABLE _pulp_sdk_version_type_error
               TYPE "${_pulp_sdk_provenance_json}" sdk_version)
        string(JSON _pulp_sdk_source_ref_type ERROR_VARIABLE _pulp_sdk_source_ref_type_error
               TYPE "${_pulp_sdk_provenance_json}" source_git_ref)
        string(JSON _pulp_sdk_platform_type ERROR_VARIABLE _pulp_sdk_platform_type_error
               TYPE "${_pulp_sdk_provenance_json}" platform)
        set(_pulp_sdk_expected_inspector TRUE)
        if(_pulp_sdk_version VERSION_LESS "0.772.0")
            set(_pulp_sdk_expected_inspector FALSE)
        endif()
        if(_pulp_sdk_profile_error OR _pulp_sdk_dirty_error OR
           _pulp_sdk_build_type_error OR _pulp_sdk_audio_probes_error OR
           _pulp_sdk_inspector_error OR _pulp_sdk_version_error OR
           _pulp_sdk_source_ref_error OR _pulp_sdk_platform_error OR
           _pulp_sdk_profile_type_error OR _pulp_sdk_dirty_type_error OR
           _pulp_sdk_build_type_type_error OR _pulp_sdk_audio_probes_type_error OR
           _pulp_sdk_inspector_type_error OR _pulp_sdk_version_type_error OR
           _pulp_sdk_source_ref_type_error OR _pulp_sdk_platform_type_error OR
           NOT _pulp_sdk_profile_type STREQUAL "STRING" OR
           NOT _pulp_sdk_dirty_type STREQUAL "BOOLEAN" OR
           NOT _pulp_sdk_build_type_type STREQUAL "STRING" OR
           NOT _pulp_sdk_audio_probes_type STREQUAL "BOOLEAN" OR
           NOT _pulp_sdk_inspector_type STREQUAL "BOOLEAN" OR
           NOT _pulp_sdk_version_type STREQUAL "STRING" OR
           NOT _pulp_sdk_source_ref_type STREQUAL "STRING" OR
           NOT _pulp_sdk_platform_type STREQUAL "STRING" OR
           NOT _pulp_sdk_profile STREQUAL "official-release" OR
           NOT _pulp_sdk_eligible OR _pulp_sdk_dirty OR
           NOT _pulp_sdk_build_type STREQUAL "Release" OR
           _pulp_sdk_audio_probes OR
           (_pulp_sdk_expected_inspector AND NOT _pulp_sdk_inspector) OR
           (NOT _pulp_sdk_expected_inspector AND _pulp_sdk_inspector) OR
           NOT _pulp_sdk_version MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$" OR
           NOT _pulp_sdk_source_ref STREQUAL "v${_pulp_sdk_version}" OR
           NOT _pulp_sdk_platform MATCHES "^((darwin|linux|windows)-(arm64|x64)|windows-arm64ec)$" OR
           (DEFINED PULP_VERSION AND NOT _pulp_sdk_version STREQUAL PULP_VERSION))
            message(FATAL_ERROR
                "Pulp SDK provenance at ${_pulp_sdk_provenance} has an unknown "
                "or unsafe release contract; refusing to consume it.")
        endif()
        # Markers minted before the key existed carry no claim; a present key
        # must be a boolean false, because an official SDK never ships the
        # shell bridge.
        string(JSON _pulp_sdk_bridge_exec_type ERROR_VARIABLE _pulp_sdk_bridge_exec_error
               TYPE "${_pulp_sdk_provenance_json}" features bridge_exec)
        if(NOT _pulp_sdk_bridge_exec_error)
            string(JSON _pulp_sdk_bridge_exec
                   GET "${_pulp_sdk_provenance_json}" features bridge_exec)
            if(NOT _pulp_sdk_bridge_exec_type STREQUAL "BOOLEAN" OR _pulp_sdk_bridge_exec)
                message(FATAL_ERROR
                    "Pulp SDK provenance at ${_pulp_sdk_provenance} has an unknown "
                    "or unsafe release contract: it claims the shell exec bridge "
                    "(features.bridge_exec); refusing to consume it.")
            endif()
            set(PULP_SDK_BRIDGE_EXEC_ENABLED FALSE)
        endif()
        set(PULP_SDK_DISTRIBUTION_ELIGIBLE TRUE)
        set(PULP_SDK_PLATFORM "${_pulp_sdk_platform}")
        set(PULP_SDK_AUDIO_PROBES_ENABLED FALSE)
        set(PULP_SDK_INSPECTOR_ENABLED "${_pulp_sdk_inspector}")

        # The marker records whether the SDK's UI comes from Vellum; markers
        # minted before the key existed describe Pulp's own UI. It must agree
        # with the one set(PULP_SDK_UI_FROM_VELLUM "ON"|"OFF") line the
        # installed PulpConfig.cmake carries. That line runs after this module,
        # so it is read from the file, which an SDK from before the flag lacks.
        string(JSON _pulp_sdk_ui_type ERROR_VARIABLE _pulp_sdk_ui_error
               TYPE "${_pulp_sdk_provenance_json}" ui_from_vellum)
        if(_pulp_sdk_ui_error)
            set(_pulp_sdk_marker_ui FALSE)
        elseif(_pulp_sdk_ui_type STREQUAL "BOOLEAN")
            string(JSON _pulp_sdk_marker_ui GET "${_pulp_sdk_provenance_json}" ui_from_vellum)
        else()
            message(FATAL_ERROR
                "Pulp SDK provenance at ${_pulp_sdk_provenance} records a non-boolean "
                "ui_from_vellum; refusing to consume it.")
        endif()
        set(_pulp_sdk_config_ui FALSE)
        set(_pulp_sdk_config "${PULP_SDK_DIR}/lib/cmake/Pulp/PulpConfig.cmake")
        if(EXISTS "${_pulp_sdk_config}")
            file(STRINGS "${_pulp_sdk_config}" _pulp_sdk_config_modes
                 REGEX "^set\\(PULP_SDK_UI_FROM_VELLUM \"[^\"]*\"\\)$")
            list(LENGTH _pulp_sdk_config_modes _pulp_sdk_config_mode_count)
            string(REGEX REPLACE "^set\\(PULP_SDK_UI_FROM_VELLUM \"([^\"]*)\"\\)$" "\\1"
                   _pulp_sdk_config_mode "${_pulp_sdk_config_modes}")
            if(_pulp_sdk_config_mode_count GREATER 1)
                message(FATAL_ERROR
                    "Pulp SDK at ${PULP_SDK_DIR} records its UI mode "
                    "${_pulp_sdk_config_mode_count} times in PulpConfig.cmake; "
                    "refusing to consume it.")
            elseif(_pulp_sdk_config_mode STREQUAL "ON")
                set(_pulp_sdk_config_ui TRUE)
            elseif(_pulp_sdk_config_mode_count EQUAL 1 AND
                   NOT _pulp_sdk_config_mode STREQUAL "OFF")
                message(FATAL_ERROR
                    "Pulp SDK at ${PULP_SDK_DIR} records an unknown UI mode "
                    "'${_pulp_sdk_config_mode}'; refusing to consume it.")
            endif()
        endif()
        if(_pulp_sdk_marker_ui AND NOT _pulp_sdk_config_ui)
            message(FATAL_ERROR
                "Pulp SDK provenance at ${_pulp_sdk_provenance} records an SDK whose UI "
                "comes from Vellum, but PulpConfig.cmake records Pulp's own UI; "
                "refusing to consume it.")
        elseif(_pulp_sdk_config_ui AND NOT _pulp_sdk_marker_ui)
            message(FATAL_ERROR
                "Pulp SDK provenance at ${_pulp_sdk_provenance} records an SDK with "
                "Pulp's own UI, but PulpConfig.cmake records a UI from Vellum; "
                "refusing to consume it.")
        endif()

        # WidgetBridge owns callback-lifetime state in its public class layout,
        # while event dispatch is implemented by pulp-view-script. Mixing a
        # stale installed header with a fresh archive can therefore link cleanly
        # and crash on the first click. Official SDKs bind those two files in
        # the release provenance marker and fail before any consumer compiles.
        # An SDK whose UI comes from Vellum ships neither; it binds the bundled
        # Vellum's verified provenance record and the PulpConfig.cmake that
        # records the mode instead.
        if(NOT _pulp_sdk_version VERSION_LESS "0.807.0" AND
           _pulp_sdk_platform MATCHES "^windows-")
            set(_pulp_sdk_view_script_path "lib/pulp-view-script.lib")
        elseif(NOT _pulp_sdk_version VERSION_LESS "0.807.0")
            set(_pulp_sdk_view_script_path "lib/libpulp-view-script.a")
        endif()
        if(NOT _pulp_sdk_version VERSION_LESS "0.807.0" AND _pulp_sdk_config_ui)
            foreach(_pulp_sdk_view_path IN ITEMS
                    "include/pulp/view/widget_bridge.hpp" "${_pulp_sdk_view_script_path}")
                if(EXISTS "${PULP_SDK_DIR}/${_pulp_sdk_view_path}")
                    message(FATAL_ERROR
                        "Pulp SDK at ${PULP_SDK_DIR} records a UI from Vellum but ships "
                        "Pulp's own ${_pulp_sdk_view_path}; refusing to consume it.")
                endif()
            endforeach()
            file(GLOB _pulp_sdk_vellum_records LIST_DIRECTORIES false RELATIVE "${PULP_SDK_DIR}"
                 "${PULP_SDK_DIR}/share/pulp/vellum-sdk/*/pulp-vellum-provenance.json")
            list(LENGTH _pulp_sdk_vellum_records _pulp_sdk_vellum_record_count)
            if(NOT _pulp_sdk_vellum_record_count EQUAL 1)
                message(FATAL_ERROR
                    "Pulp SDK at ${PULP_SDK_DIR} records a UI from Vellum but does not "
                    "bundle exactly one Vellum SDK under share/pulp/vellum-sdk; "
                    "refusing to consume it.")
            endif()
            file(READ "${PULP_SDK_DIR}/${_pulp_sdk_vellum_records}" _pulp_sdk_vellum_record)
            string(JSON _pulp_sdk_vellum_verified ERROR_VARIABLE _pulp_sdk_vellum_verified_error
                   GET "${_pulp_sdk_vellum_record}" verified)
            string(JSON _pulp_sdk_vellum_source ERROR_VARIABLE _pulp_sdk_vellum_source_error
                   GET "${_pulp_sdk_vellum_record}" source)
            if(_pulp_sdk_vellum_verified_error OR _pulp_sdk_vellum_source_error OR
               NOT _pulp_sdk_vellum_verified STREQUAL "ON" OR
               NOT _pulp_sdk_vellum_source STREQUAL "pinned-release")
                message(FATAL_ERROR
                    "Pulp SDK at ${PULP_SDK_DIR} bundles a Vellum that is not a verified "
                    "pinned release (${_pulp_sdk_vellum_records}); refusing to consume it.")
            endif()
            set(_pulp_sdk_integrity_paths
                "${_pulp_sdk_vellum_records}"
                "lib/cmake/Pulp/PulpConfig.cmake")
        elseif(NOT _pulp_sdk_version VERSION_LESS "0.807.0")
            set(_pulp_sdk_integrity_paths
                "include/pulp/view/widget_bridge.hpp"
                "${_pulp_sdk_view_script_path}")
        endif()
        if(NOT _pulp_sdk_version VERSION_LESS "0.807.0")
            string(JSON _pulp_sdk_integrity_schema ERROR_VARIABLE _pulp_sdk_integrity_schema_error
                   GET "${_pulp_sdk_provenance_json}" integrity schema)
            string(JSON _pulp_sdk_integrity_algorithm ERROR_VARIABLE _pulp_sdk_integrity_algorithm_error
                   GET "${_pulp_sdk_provenance_json}" integrity algorithm)
            if(_pulp_sdk_integrity_schema_error OR _pulp_sdk_integrity_algorithm_error OR
               NOT _pulp_sdk_integrity_schema STREQUAL "pulp.sdk-integrity.v1" OR
               NOT _pulp_sdk_integrity_algorithm STREQUAL "sha256")
                message(FATAL_ERROR
                    "Pulp SDK provenance at ${_pulp_sdk_provenance} has no valid "
                    "SDK coherence contract; refusing to consume it.")
            endif()
            foreach(_pulp_sdk_integrity_path IN LISTS _pulp_sdk_integrity_paths)
                string(JSON _pulp_sdk_expected_hash ERROR_VARIABLE _pulp_sdk_hash_error
                       GET "${_pulp_sdk_provenance_json}" integrity files
                       "${_pulp_sdk_integrity_path}")
                set(_pulp_sdk_integrity_file "${PULP_SDK_DIR}/${_pulp_sdk_integrity_path}")
                if(_pulp_sdk_hash_error OR
                   NOT _pulp_sdk_expected_hash MATCHES "^[0-9a-f]+$" OR
                   NOT EXISTS "${_pulp_sdk_integrity_file}")
                    message(FATAL_ERROR
                        "Pulp SDK coherence member ${_pulp_sdk_integrity_path} is "
                        "missing or unauthenticated; refusing to consume it.")
                endif()
                string(LENGTH "${_pulp_sdk_expected_hash}" _pulp_sdk_expected_hash_length)
                file(SHA256 "${_pulp_sdk_integrity_file}" _pulp_sdk_actual_hash)
                if(NOT _pulp_sdk_expected_hash_length EQUAL 64 OR
                   NOT _pulp_sdk_actual_hash STREQUAL _pulp_sdk_expected_hash)
                    message(FATAL_ERROR
                        "Pulp SDK coherence mismatch for ${_pulp_sdk_integrity_path}; "
                        "reinstall the complete SDK instead of swapping headers or libraries.")
                endif()
            endforeach()
        endif()
    else()
        message(FATAL_ERROR
            "Pulp SDK provenance at ${_pulp_sdk_provenance} has an unknown "
            "or unsafe contract; refusing to consume it.")
    endif()
    string(JSON _pulp_sdk_build_profile_type ERROR_VARIABLE _pulp_sdk_build_profile_error
           TYPE "${_pulp_sdk_provenance_json}" build_profile)
    if(NOT _pulp_sdk_build_profile_error)
        string(JSON _pulp_sdk_build_profile
               GET "${_pulp_sdk_provenance_json}" build_profile)
        if(NOT _pulp_sdk_build_profile_type STREQUAL "STRING" OR
           NOT _pulp_sdk_build_profile MATCHES "^(dev|release)$")
            message(FATAL_ERROR
                "Pulp SDK provenance at ${_pulp_sdk_provenance} has an unknown "
                "or unsafe contract: build_profile is not dev or release; "
                "refusing to consume it.")
        endif()
        if(_pulp_sdk_kind STREQUAL "release" AND NOT _pulp_sdk_build_profile STREQUAL "release")
            message(FATAL_ERROR
                "Pulp SDK provenance at ${_pulp_sdk_provenance} has an unknown "
                "or unsafe release contract: build_profile is "
                "${_pulp_sdk_build_profile}, not release; refusing to consume it.")
        endif()
        set(PULP_SDK_BUILD_PROFILE "${_pulp_sdk_build_profile}")
    endif()
    set(PULP_SDK_PROVENANCE_KIND "${_pulp_sdk_kind}")
    set(PULP_SDK_SOURCE_GIT_SHA "${_pulp_sdk_source_sha}")
endif()

# A Windows host can target native ARM64, ARM64EC/ARM64X, or x64 from the same
# ARM machine.  The compiler can therefore produce a plausible PE even when a
# consumer links a static SDK built for a different ABI.  That mix is unsafe
# for C++ object layout and CRT ownership (and has caused a std::string
# fail-fast in REAPER).  Reject it while resolving find_package(Pulp), before
# any plugin target is created.  Legacy source-install markers without a
# platform remain usable but are not distribution eligible.
if(WIN32 AND PULP_SDK_PLATFORM MATCHES "^windows-")
    include("${CMAKE_CURRENT_LIST_DIR}/PulpWindowsTargetArch.cmake")
    pulp_windows_target_arch(_pulp_consumer_arch)
    if(_pulp_consumer_arch STREQUAL "arm64-win")
        set(_pulp_consumer_platform "windows-arm64")
    elseif(_pulp_consumer_arch STREQUAL "x86_64-win")
        set(_pulp_consumer_platform "windows-x64")
    elseif(_pulp_consumer_arch STREQUAL "arm64ec-win")
        set(_pulp_consumer_platform "windows-arm64ec")
    elseif(_pulp_consumer_arch STREQUAL "arm64x-win")
        set(_pulp_consumer_platform "windows-arm64x")
    else()
        set(_pulp_consumer_platform "windows-${_pulp_consumer_arch}")
    endif()
    if(NOT PULP_SDK_PLATFORM STREQUAL _pulp_consumer_platform)
        message(FATAL_ERROR
            "Pulp SDK target mismatch: SDK platform '${PULP_SDK_PLATFORM}' "
            "cannot be consumed by Windows target '${_pulp_consumer_arch}' "
            "(expected '${_pulp_consumer_platform}'). Rebuild or select a "
            "matching Pulp SDK; refusing a mixed-ABI C++ link.")
    endif()
    unset(_pulp_consumer_arch)
    unset(_pulp_consumer_platform)
endif()

# Cache the resolved contract so release tools inspecting the consumer build
# tree can reject development SDKs without rediscovering the package path.
set(PULP_SDK_PROVENANCE_KIND "${PULP_SDK_PROVENANCE_KIND}" CACHE INTERNAL
    "Resolved Pulp SDK provenance kind" FORCE)
set(PULP_SDK_DEVELOPMENT "${PULP_SDK_DEVELOPMENT}" CACHE INTERNAL
    "Whether the selected Pulp SDK is development-only" FORCE)
set(PULP_SDK_DISTRIBUTION_ELIGIBLE "${PULP_SDK_DISTRIBUTION_ELIGIBLE}" CACHE INTERNAL
    "Whether artifacts built against the selected Pulp SDK may be distributed" FORCE)
set(PULP_SDK_SOURCE_GIT_SHA "${PULP_SDK_SOURCE_GIT_SHA}" CACHE INTERNAL
    "Source commit recorded by the selected Pulp SDK" FORCE)
set(PULP_SDK_PLATFORM "${PULP_SDK_PLATFORM}" CACHE INTERNAL
    "Release platform recorded by the selected Pulp SDK" FORCE)
set(PULP_SDK_AUDIO_PROBES_ENABLED "${PULP_SDK_AUDIO_PROBES_ENABLED}" CACHE INTERNAL
    "Whether the selected SDK was built with audio probes" FORCE)
set(PULP_SDK_INSPECTOR_ENABLED "${PULP_SDK_INSPECTOR_ENABLED}" CACHE INTERNAL
    "Whether the selected SDK was built with the inspector" FORCE)
set(PULP_SDK_BUILD_PROFILE "${PULP_SDK_BUILD_PROFILE}" CACHE INTERNAL
    "PULP_PROFILE the selected SDK was configured under (empty when unrecorded)" FORCE)

unset(_pulp_sdk_provenance)
unset(_pulp_sdk_provenance_json)
unset(_pulp_sdk_schema)
unset(_pulp_sdk_schema_error)
unset(_pulp_sdk_kind)
unset(_pulp_sdk_kind_error)
unset(_pulp_sdk_eligible)
unset(_pulp_sdk_eligible_error)
unset(_pulp_sdk_source_sha)
unset(_pulp_sdk_sha_error)
unset(_pulp_sdk_schema_type)
unset(_pulp_sdk_schema_type_error)
unset(_pulp_sdk_kind_type)
unset(_pulp_sdk_kind_type_error)
unset(_pulp_sdk_eligible_type)
unset(_pulp_sdk_eligible_type_error)
unset(_pulp_sdk_sha_type)
unset(_pulp_sdk_sha_type_error)
unset(_pulp_sdk_source_sha_length)
unset(_pulp_sdk_profile)
unset(_pulp_sdk_profile_error)
unset(_pulp_sdk_dirty)
unset(_pulp_sdk_dirty_error)
unset(_pulp_sdk_build_type)
unset(_pulp_sdk_build_type_error)
unset(_pulp_sdk_audio_probes)
unset(_pulp_sdk_audio_probes_error)
unset(_pulp_sdk_inspector)
unset(_pulp_sdk_inspector_error)
unset(_pulp_sdk_version)
unset(_pulp_sdk_version_error)
unset(_pulp_sdk_source_ref)
unset(_pulp_sdk_source_ref_error)
unset(_pulp_sdk_platform)
unset(_pulp_sdk_platform_error)
unset(_pulp_sdk_profile_type)
unset(_pulp_sdk_profile_type_error)
unset(_pulp_sdk_dirty_type)
unset(_pulp_sdk_dirty_type_error)
unset(_pulp_sdk_build_type_type)
unset(_pulp_sdk_build_type_type_error)
unset(_pulp_sdk_audio_probes_type)
unset(_pulp_sdk_audio_probes_type_error)
unset(_pulp_sdk_inspector_type)
unset(_pulp_sdk_inspector_type_error)
unset(_pulp_sdk_expected_inspector)
unset(_pulp_sdk_version_type)
unset(_pulp_sdk_version_type_error)
unset(_pulp_sdk_source_ref_type)
unset(_pulp_sdk_source_ref_type_error)
unset(_pulp_sdk_platform_type)
unset(_pulp_sdk_platform_type_error)
unset(_pulp_sdk_view_script_path)
unset(_pulp_sdk_integrity_paths)
unset(_pulp_sdk_integrity_schema)
unset(_pulp_sdk_integrity_schema_error)
unset(_pulp_sdk_integrity_algorithm)
unset(_pulp_sdk_integrity_algorithm_error)
unset(_pulp_sdk_integrity_path)
unset(_pulp_sdk_expected_hash)
unset(_pulp_sdk_hash_error)
unset(_pulp_sdk_integrity_file)
unset(_pulp_sdk_expected_hash_length)
unset(_pulp_sdk_actual_hash)
unset(_pulp_sdk_build_profile)
unset(_pulp_sdk_build_profile_error)
unset(_pulp_sdk_build_profile_type)
