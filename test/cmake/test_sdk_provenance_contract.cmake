cmake_minimum_required(VERSION 3.24)

if(NOT PULP_SRC_DIR OR NOT FIXTURE_DIR)
    message(FATAL_ERROR "PULP_SRC_DIR and FIXTURE_DIR are required")
endif()

set(_module "${PULP_SRC_DIR}/tools/cmake/PulpSdkProvenance.cmake")
set(_sdk "${FIXTURE_DIR}/sdk")
file(REMOVE_RECURSE "${_sdk}")
file(MAKE_DIRECTORY "${_sdk}")
file(MAKE_DIRECTORY "${_sdk}/include/pulp/view" "${_sdk}/lib")
file(WRITE "${_sdk}/include/pulp/view/widget_bridge.hpp" "header fixture\n")
file(WRITE "${_sdk}/lib/libpulp-view-script.a" "archive fixture\n")
file(WRITE "${_sdk}/lib/pulp-view-script.lib" "windows archive fixture\n")
file(SHA256 "${_sdk}/include/pulp/view/widget_bridge.hpp" _header_hash)
file(SHA256 "${_sdk}/lib/libpulp-view-script.a" _archive_hash)
file(SHA256 "${_sdk}/lib/pulp-view-script.lib" _windows_archive_hash)
string(CONCAT _integrity
    ",\"integrity\":{\"schema\":\"pulp.sdk-integrity.v1\",\"algorithm\":\"sha256\","
    "\"files\":{\"include/pulp/view/widget_bridge.hpp\":\"${_header_hash}\","
    "\"lib/libpulp-view-script.a\":\"${_archive_hash}\"}}")
string(CONCAT _windows_integrity
    ",\"integrity\":{\"schema\":\"pulp.sdk-integrity.v1\",\"algorithm\":\"sha256\","
    "\"files\":{\"include/pulp/view/widget_bridge.hpp\":\"${_header_hash}\","
    "\"lib/pulp-view-script.lib\":\"${_windows_archive_hash}\"}}")

set(PULP_SDK_DIR "${_sdk}")
include("${_module}")
if(PULP_SDK_DEVELOPMENT OR PULP_SDK_DISTRIBUTION_ELIGIBLE OR
   NOT PULP_SDK_PROVENANCE_KIND STREQUAL "unmarked")
    message(FATAL_ERROR "marker-free SDK did not fail closed for distribution")
endif()

file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"development\","
    "\"distribution_eligible\":false,\"source_git_sha\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"}")
include("${_module}")
if(NOT PULP_SDK_DEVELOPMENT OR PULP_SDK_DISTRIBUTION_ELIGIBLE OR
   NOT PULP_SDK_PROVENANCE_KIND STREQUAL "development" OR
   NOT PULP_SDK_SOURCE_GIT_SHA STREQUAL "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa")
    message(FATAL_ERROR "development SDK contract was not exported")
endif()

file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"release\","
    "\"profile\":\"official-release\",\"distribution_eligible\":true,"
    "\"sdk_version\":\"9.8.7\",\"source_git_ref\":\"v9.8.7\","
    "\"source_git_sha\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\","
    "\"source_git_dirty\":false,\"platform\":\"darwin-arm64\",\"build_type\":\"Release\","
    "\"features\":{\"audio_probes\":false,\"inspector\":true}${_integrity}}")
include("${_module}")
if(PULP_SDK_DEVELOPMENT OR NOT PULP_SDK_DISTRIBUTION_ELIGIBLE OR
   NOT PULP_SDK_PROVENANCE_KIND STREQUAL "release" OR
   PULP_SDK_AUDIO_PROBES_ENABLED OR NOT PULP_SDK_INSPECTOR_ENABLED OR
   NOT PULP_SDK_PLATFORM STREQUAL "darwin-arm64" OR
   NOT PULP_SDK_SOURCE_GIT_SHA STREQUAL "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb")
    message(FATAL_ERROR "official release SDK contract was not exported")
endif()

# A release marker that records the shell exec bridge as absent exports FALSE…
file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"release\","
    "\"profile\":\"official-release\",\"distribution_eligible\":true,"
    "\"sdk_version\":\"9.8.7\",\"source_git_ref\":\"v9.8.7\","
    "\"source_git_sha\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\","
    "\"source_git_dirty\":false,\"platform\":\"darwin-arm64\",\"build_type\":\"Release\","
    "\"features\":{\"audio_probes\":false,\"inspector\":true,\"bridge_exec\":false}${_integrity}}")
include("${_module}")
if(NOT PULP_SDK_DISTRIBUTION_ELIGIBLE OR
   NOT DEFINED PULP_SDK_BRIDGE_EXEC_ENABLED OR PULP_SDK_BRIDGE_EXEC_ENABLED OR
   PULP_SDK_BRIDGE_EXEC_ENABLED STREQUAL "")
    message(FATAL_ERROR "release SDK bridge_exec=false was not exported as FALSE")
endif()

# …and one that claims the bridge is present is refused outright.
file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"release\","
    "\"profile\":\"official-release\",\"distribution_eligible\":true,"
    "\"sdk_version\":\"9.8.7\",\"source_git_ref\":\"v9.8.7\","
    "\"source_git_sha\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\","
    "\"source_git_dirty\":false,\"platform\":\"darwin-arm64\",\"build_type\":\"Release\","
    "\"features\":{\"audio_probes\":false,\"inspector\":true,\"bridge_exec\":true}${_integrity}}")
execute_process(
    COMMAND "${CMAKE_COMMAND}"
        "-DPULP_SDK_DIR=${_sdk}"
        -P "${_module}"
    RESULT_VARIABLE _bridge_exec_result
    OUTPUT_VARIABLE _bridge_exec_stdout
    ERROR_VARIABLE _bridge_exec_stderr)
if(_bridge_exec_result EQUAL 0)
    message(FATAL_ERROR "release SDK claiming the shell exec bridge did not fail closed")
endif()
if(NOT "${_bridge_exec_stdout}\n${_bridge_exec_stderr}"
       MATCHES "unsafe release contract.*bridge_exec")
    message(FATAL_ERROR
        "shell-exec release failed without the expected diagnostic:\n"
        "${_bridge_exec_stdout}\n${_bridge_exec_stderr}")
endif()

# A release marker that records the release build profile exports it…
file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"release\","
    "\"profile\":\"official-release\",\"build_profile\":\"release\","
    "\"distribution_eligible\":true,"
    "\"sdk_version\":\"9.8.7\",\"source_git_ref\":\"v9.8.7\","
    "\"source_git_sha\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\","
    "\"source_git_dirty\":false,\"platform\":\"darwin-arm64\",\"build_type\":\"Release\","
    "\"features\":{\"audio_probes\":false,\"inspector\":true,\"bridge_exec\":false}${_integrity}}")
include("${_module}")
if(NOT PULP_SDK_DISTRIBUTION_ELIGIBLE OR NOT PULP_SDK_BUILD_PROFILE STREQUAL "release")
    message(FATAL_ERROR "release SDK build_profile=release was not exported")
endif()

# …one minted before the key existed exports nothing for it…
file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"release\","
    "\"profile\":\"official-release\",\"distribution_eligible\":true,"
    "\"sdk_version\":\"9.8.7\",\"source_git_ref\":\"v9.8.7\","
    "\"source_git_sha\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\","
    "\"source_git_dirty\":false,\"platform\":\"darwin-arm64\",\"build_type\":\"Release\","
    "\"features\":{\"audio_probes\":false,\"inspector\":true,\"bridge_exec\":false}${_integrity}}")
include("${_module}")
if(NOT PULP_SDK_DISTRIBUTION_ELIGIBLE OR NOT PULP_SDK_BUILD_PROFILE STREQUAL "")
    message(FATAL_ERROR "release SDK without build_profile did not export an empty profile")
endif()

# …and one that claims a development profile is refused outright.
file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"release\","
    "\"profile\":\"official-release\",\"build_profile\":\"dev\","
    "\"distribution_eligible\":true,"
    "\"sdk_version\":\"9.8.7\",\"source_git_ref\":\"v9.8.7\","
    "\"source_git_sha\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\","
    "\"source_git_dirty\":false,\"platform\":\"darwin-arm64\",\"build_type\":\"Release\","
    "\"features\":{\"audio_probes\":false,\"inspector\":true,\"bridge_exec\":false}${_integrity}}")
execute_process(
    COMMAND "${CMAKE_COMMAND}"
        "-DPULP_SDK_DIR=${_sdk}"
        -P "${_module}"
    RESULT_VARIABLE _build_profile_result
    OUTPUT_VARIABLE _build_profile_stdout
    ERROR_VARIABLE _build_profile_stderr)
if(_build_profile_result EQUAL 0)
    message(FATAL_ERROR "release SDK claiming a development build profile did not fail closed")
endif()
if(NOT "${_build_profile_stdout}\n${_build_profile_stderr}"
       MATCHES "unsafe release contract: build_profile is dev")
    message(FATAL_ERROR
        "dev-profile release failed without the expected diagnostic:\n"
        "${_build_profile_stdout}\n${_build_profile_stderr}")
endif()

# A development marker exports a recorded build_profile verbatim, and an
# unknown profile value is refused for every kind.
unset(PULP_SDK_BUILD_PROFILE)
file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"development\","
    "\"distribution_eligible\":false,\"source_git_sha\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
    "\"build_profile\":\"dev\"}")
include("${_module}")
if(NOT PULP_SDK_DEVELOPMENT OR NOT PULP_SDK_BUILD_PROFILE STREQUAL "dev")
    message(FATAL_ERROR "development build_profile=dev was not exported")
endif()
file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"development\","
    "\"distribution_eligible\":false,\"source_git_sha\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
    "\"build_profile\":\"ship\"}")
execute_process(
    COMMAND "${CMAKE_COMMAND}"
        "-DPULP_SDK_DIR=${_sdk}"
        -P "${_module}"
    RESULT_VARIABLE _unknown_profile_result
    OUTPUT_VARIABLE _unknown_profile_stdout
    ERROR_VARIABLE _unknown_profile_stderr)
if(_unknown_profile_result EQUAL 0 OR
   NOT "${_unknown_profile_stdout}\n${_unknown_profile_stderr}"
       MATCHES "build_profile is not dev or release")
    message(FATAL_ERROR
        "unknown build_profile was not refused:\n"
        "${_unknown_profile_stdout}\n${_unknown_profile_stderr}")
endif()

# A source-install marker exports its top-level bridge_exec verbatim.
file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"source-install\","
    "\"distribution_eligible\":false,\"source_git_sha\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
    "\"source_git_dirty\":false,\"bridge_exec\":true,\"build_profile\":\"dev\"}")
include("${_module}")
if(NOT PULP_SDK_DEVELOPMENT OR NOT PULP_SDK_BRIDGE_EXEC_ENABLED OR
   NOT PULP_SDK_BUILD_PROFILE STREQUAL "dev")
    message(FATAL_ERROR "source-install bridge_exec=true / build_profile=dev was not exported")
endif()

# A development marker carries its platform like a source-install one does, and
# a consumer reads it from either; one without it leaves the platform empty.
set(PULP_SDK_PLATFORM "stale")
file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"development\","
    "\"distribution_eligible\":false,\"source_git_sha\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
    "\"platform\":\"darwin-arm64\"}")
include("${_module}")
if(NOT PULP_SDK_DEVELOPMENT OR NOT PULP_SDK_PLATFORM STREQUAL "darwin-arm64")
    message(FATAL_ERROR "development platform was not exported (got '${PULP_SDK_PLATFORM}')")
endif()
file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"development\","
    "\"distribution_eligible\":false,\"source_git_sha\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"}")
include("${_module}")
if(NOT PULP_SDK_PLATFORM STREQUAL "")
    message(FATAL_ERROR "development marker without a platform exported '${PULP_SDK_PLATFORM}'")
endif()
file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"development\","
    "\"distribution_eligible\":false,\"source_git_sha\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
    "\"platform\":\"darwin arm64\"}")
execute_process(
    COMMAND "${CMAKE_COMMAND}" "-DPULP_SDK_DIR=${_sdk}" -P "${_module}"
    RESULT_VARIABLE _bad_platform_result
    OUTPUT_VARIABLE _bad_platform_stdout
    ERROR_VARIABLE _bad_platform_stderr)
if(_bad_platform_result EQUAL 0 OR
   NOT _bad_platform_stderr MATCHES "development provenance has an invalid platform")
    message(FATAL_ERROR "development marker with an invalid platform did not fail closed:\n${_bad_platform_stderr}")
endif()

# A dev-experiment document records bridge_exec at top level, so a development
# marker exports that key as well as features.bridge_exec.
unset(PULP_SDK_BRIDGE_EXEC_ENABLED)
file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"development\","
    "\"distribution_eligible\":false,\"source_git_sha\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
    "\"bridge_exec\":true}")
include("${_module}")
if(NOT PULP_SDK_DEVELOPMENT OR NOT DEFINED PULP_SDK_BRIDGE_EXEC_ENABLED OR
   NOT PULP_SDK_BRIDGE_EXEC_ENABLED)
    message(FATAL_ERROR "development top-level bridge_exec=true was not exported as TRUE")
endif()
unset(PULP_SDK_BRIDGE_EXEC_ENABLED)
file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"development\","
    "\"distribution_eligible\":false,\"source_git_sha\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
    "\"features\":{\"bridge_exec\":false}}")
include("${_module}")
if(NOT PULP_SDK_DEVELOPMENT OR NOT DEFINED PULP_SDK_BRIDGE_EXEC_ENABLED OR
   PULP_SDK_BRIDGE_EXEC_ENABLED)
    message(FATAL_ERROR "development features.bridge_exec=false was not exported as FALSE")
endif()

# Restore the integrity-bound release marker for the coherence check below.
file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"release\","
    "\"profile\":\"official-release\",\"distribution_eligible\":true,"
    "\"sdk_version\":\"9.8.7\",\"source_git_ref\":\"v9.8.7\","
    "\"source_git_sha\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\","
    "\"source_git_dirty\":false,\"platform\":\"darwin-arm64\",\"build_type\":\"Release\","
    "\"features\":{\"audio_probes\":false,\"inspector\":true}${_integrity}}")

file(WRITE "${_sdk}/include/pulp/view/widget_bridge.hpp" "stale header fixture\n")
execute_process(
    COMMAND "${CMAKE_COMMAND}"
        "-DPULP_SDK_DIR=${_sdk}"
        -P "${_module}"
    RESULT_VARIABLE _coherence_result
    OUTPUT_VARIABLE _coherence_stdout
    ERROR_VARIABLE _coherence_stderr)
if(_coherence_result EQUAL 0)
    message(FATAL_ERROR "mixed WidgetBridge SDK did not fail closed")
endif()
if(NOT "${_coherence_stdout}\n${_coherence_stderr}"
       MATCHES "coherence mismatch.*widget_bridge.hpp")
    message(FATAL_ERROR
        "mixed WidgetBridge SDK failed without the expected diagnostic:\n"
        "${_coherence_stdout}\n${_coherence_stderr}")
endif()
file(WRITE "${_sdk}/include/pulp/view/widget_bridge.hpp" "header fixture\n")

file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"release\","
    "\"profile\":\"official-release\",\"distribution_eligible\":true,"
    "\"sdk_version\":\"0.771.0\",\"source_git_ref\":\"v0.771.0\","
    "\"source_git_sha\":\"dddddddddddddddddddddddddddddddddddddddd\","
    "\"source_git_dirty\":false,\"platform\":\"darwin-arm64\",\"build_type\":\"Release\","
    "\"features\":{\"audio_probes\":false,\"inspector\":false}}")
include("${_module}")
if(PULP_SDK_DEVELOPMENT OR NOT PULP_SDK_DISTRIBUTION_ELIGIBLE OR
   NOT PULP_SDK_PROVENANCE_KIND STREQUAL "release" OR
   PULP_SDK_AUDIO_PROBES_ENABLED OR PULP_SDK_INSPECTOR_ENABLED OR
   NOT PULP_SDK_SOURCE_GIT_SHA STREQUAL "dddddddddddddddddddddddddddddddddddddddd")
    message(FATAL_ERROR "historical release SDK contract was not exported")
endif()

file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"development\","
    "\"distribution_eligible\":true,\"source_git_sha\":\"bad\"}")
execute_process(
    COMMAND "${CMAKE_COMMAND}"
        "-DPULP_SDK_DIR=${_sdk}"
        -P "${_module}"
    RESULT_VARIABLE _unsafe_result
    OUTPUT_VARIABLE _unsafe_stdout
    ERROR_VARIABLE _unsafe_stderr)
if(_unsafe_result EQUAL 0)
    message(FATAL_ERROR "unsafe development provenance did not fail closed")
endif()
if(NOT "${_unsafe_stdout}\n${_unsafe_stderr}" MATCHES "unknown[ \t\r\n]+or[ \t\r\n]+unsafe[ \t\r\n]+contract")
    message(FATAL_ERROR
        "unsafe provenance failed without the expected diagnostic:\n"
        "${_unsafe_stdout}\n${_unsafe_stderr}")
endif()

file(WRITE "${_sdk}/sdk-provenance.json"
    "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"release\","
    "\"profile\":\"official-release\",\"distribution_eligible\":true,"
    "\"sdk_version\":\"9.8.7\",\"source_git_ref\":\"v9.8.7\","
    "\"source_git_sha\":\"cccccccccccccccccccccccccccccccccccccccc\","
    "\"source_git_dirty\":false,\"platform\":\"darwin-arm64\",\"build_type\":\"Release\","
    "\"features\":{\"audio_probes\":false,\"inspector\":false}${_integrity}}")
execute_process(
    COMMAND "${CMAKE_COMMAND}"
        "-DPULP_SDK_DIR=${_sdk}"
        -P "${_module}"
    RESULT_VARIABLE _unsafe_release_result
    OUTPUT_VARIABLE _unsafe_release_stdout
    ERROR_VARIABLE _unsafe_release_stderr)
if(_unsafe_release_result EQUAL 0)
    message(FATAL_ERROR "unsafe release provenance did not fail closed")
endif()
if(NOT "${_unsafe_release_stdout}\n${_unsafe_release_stderr}"
       MATCHES "unknown[ \t\r\n]+or[ \t\r\n]+unsafe[ \t\r\n]+release[ \t\r\n]+contract")
    message(FATAL_ERROR
        "unsafe release failed without the expected diagnostic:\n"
        "${_unsafe_release_stdout}\n${_unsafe_release_stderr}")
endif()

# The same marker must accept a matching native ARM64 consumer and reject a
# mixed ARM64EC/ARM64X consumer.  The mixed cases can link successfully and
# later corrupt C++ objects at runtime, so they must fail during provenance
# resolution, before a consumer target is created.
function(_write_windows_release_provenance platform)
    file(WRITE "${_sdk}/sdk-provenance.json"
        "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"release\","
        "\"profile\":\"official-release\",\"distribution_eligible\":true,"
        "\"sdk_version\":\"9.8.7\",\"source_git_ref\":\"v9.8.7\","
        "\"source_git_sha\":\"eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee\","
        "\"source_git_dirty\":false,\"platform\":\"${platform}\","
        "\"build_type\":\"Release\",\"features\":{"
        "\"audio_probes\":false,\"inspector\":true}${_windows_integrity}}")
endfunction()

function(_check_windows_sdk_target platform generator expected_result)
    _write_windows_release_provenance("${platform}")
    execute_process(
        COMMAND "${CMAKE_COMMAND}"
            "-DPULP_SDK_DIR=${_sdk}"
            "-DWIN32=TRUE"
            "-DCMAKE_GENERATOR_PLATFORM=${generator}"
            -P "${_module}"
        RESULT_VARIABLE _result
        OUTPUT_VARIABLE _stdout
        ERROR_VARIABLE _stderr)
    if(expected_result STREQUAL "pass")
        if(NOT _result EQUAL 0)
            message(FATAL_ERROR
                "matching Windows ${generator} SDK failed unexpectedly:\n"
                "${_stdout}\n${_stderr}")
        endif()
    else()
        if(_result EQUAL 0)
            message(FATAL_ERROR
                "mixed Windows ${platform}/${generator} SDK provenance did not fail closed")
        endif()
        if(NOT "${_stdout}\n${_stderr}" MATCHES "Pulp SDK target mismatch")
            message(FATAL_ERROR
                "mixed Windows SDK failed without the expected target diagnostic:\n"
                "${_stdout}\n${_stderr}")
        endif()
    endif()
endfunction()

_check_windows_sdk_target("windows-arm64" "ARM64" "pass")
_check_windows_sdk_target("windows-arm64" "ARM64EC" "fail")
_check_windows_sdk_target("windows-arm64" "ARM64X" "fail")
_check_windows_sdk_target("windows-x64" "x64" "pass")
_check_windows_sdk_target("windows-x64" "ARM64" "fail")

# ARM64EC is a distinct release SDK target, never an alias for native ARM64 or x64.
_check_windows_sdk_target("windows-arm64ec" "ARM64EC" "pass")
_check_windows_sdk_target("windows-arm64ec" "ARM64" "fail")
_check_windows_sdk_target("windows-arm64ec" "x64" "fail")
_check_windows_sdk_target("windows-arm64ec" "ARM64X" "fail")

# An SDK whose UI comes from Vellum ships neither WidgetBridge file. Its release
# marker records ui_from_vellum and binds the bundled Vellum's verified
# provenance record plus the PulpConfig.cmake that records the mode.
set(_vsdk "${FIXTURE_DIR}/vellum-mode-sdk")
set(_vrecord_rel "share/pulp/vellum-sdk/4.5.6/pulp-vellum-provenance.json")
set(_vconfig_rel "lib/cmake/Pulp/PulpConfig.cmake")

function(_write_vellum_mode_sdk marker_ui record_source)
    file(REMOVE_RECURSE "${_vsdk}")
    file(MAKE_DIRECTORY "${_vsdk}/share/pulp/vellum-sdk/4.5.6" "${_vsdk}/lib/cmake/Pulp")
    file(WRITE "${_vsdk}/${_vrecord_rel}"
        "{\"schema\":\"pulp.vellum-sdk-provenance.v1\",\"source\":\"${record_source}\","
        "\"verified\":true,\"tag\":\"v4.5.6\",\"version\":\"4.5.6\"}\n")
    file(WRITE "${_vsdk}/${_vconfig_rel}" "set(PULP_SDK_UI_FROM_VELLUM \"ON\")\n")
    file(SHA256 "${_vsdk}/${_vrecord_rel}" _record_hash)
    file(SHA256 "${_vsdk}/${_vconfig_rel}" _config_hash)
    set(_ui "")
    if(NOT marker_ui STREQUAL "absent")
        set(_ui ",\"ui_from_vellum\":${marker_ui}")
    endif()
    file(WRITE "${_vsdk}/sdk-provenance.json"
        "{\"schema\":\"pulp.sdk-provenance.v1\",\"kind\":\"release\","
        "\"profile\":\"official-release\",\"distribution_eligible\":true,"
        "\"sdk_version\":\"9.8.7\",\"source_git_ref\":\"v9.8.7\","
        "\"source_git_sha\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\","
        "\"source_git_dirty\":false,\"platform\":\"darwin-arm64\",\"build_type\":\"Release\","
        "\"features\":{\"audio_probes\":false,\"inspector\":true}${_ui},"
        "\"integrity\":{\"schema\":\"pulp.sdk-integrity.v1\",\"algorithm\":\"sha256\","
        "\"files\":{\"${_vrecord_rel}\":\"${_record_hash}\","
        "\"${_vconfig_rel}\":\"${_config_hash}\"}}}")
endfunction()

# Runs the module against the Vellum-mode fixture, with `config_ui` as the mode
# its PulpConfig.cmake records (KEEP leaves the fixture's file alone), and
# checks it passes, or fails with `pattern` in its diagnostic.
function(_check_vellum_mode label config_ui pattern)
    if(NOT config_ui STREQUAL "KEEP")
        file(WRITE "${_vsdk}/${_vconfig_rel}" "set(PULP_SDK_UI_FROM_VELLUM \"${config_ui}\")\n")
    endif()
    execute_process(
        COMMAND "${CMAKE_COMMAND}"
            "-DPULP_SDK_DIR=${_vsdk}"
            -P "${_module}"
        RESULT_VARIABLE _result
        OUTPUT_VARIABLE _stdout
        ERROR_VARIABLE _stderr)
    if(pattern STREQUAL "")
        if(NOT _result EQUAL 0)
            message(FATAL_ERROR "${label} failed unexpectedly:\n${_stdout}\n${_stderr}")
        endif()
        return()
    endif()
    # CMake wraps long diagnostics, so compare with whitespace collapsed.
    string(REGEX REPLACE "[ \t\r\n]+" " " _output "${_stdout} ${_stderr}")
    if(_result EQUAL 0)
        message(FATAL_ERROR "${label} did not fail closed")
    elseif(NOT _output MATCHES "${pattern}")
        message(FATAL_ERROR
            "${label} failed without the expected diagnostic '${pattern}':\n"
            "${_stdout}\n${_stderr}")
    endif()
endfunction()

_write_vellum_mode_sdk(true "pinned-release")
_check_vellum_mode("Vellum-mode release SDK" KEEP "")

_write_vellum_mode_sdk(false "pinned-release")
_check_vellum_mode("Vellum-mode SDK whose marker claims Pulp's own UI" ON
    "records an SDK with Pulp's own UI, but PulpConfig.cmake records a UI from Vellum")

_write_vellum_mode_sdk(absent "pinned-release")
_check_vellum_mode("Vellum-mode SDK whose marker predates the mode key" ON
    "records an SDK with Pulp's own UI, but PulpConfig.cmake records a UI from Vellum")

_write_vellum_mode_sdk(true "pinned-release")
_check_vellum_mode("Pulp-UI SDK whose marker claims a UI from Vellum" OFF
    "records an SDK whose UI comes from Vellum, but PulpConfig.cmake records Pulp's own UI")

_write_vellum_mode_sdk(true "pinned-release")
file(MAKE_DIRECTORY "${_vsdk}/include/pulp/view")
file(WRITE "${_vsdk}/include/pulp/view/widget_bridge.hpp" "header fixture\n")
_check_vellum_mode("Vellum-mode SDK that still ships Pulp's view" ON
    "records a UI from Vellum but ships Pulp's own include/pulp/view/widget_bridge.hpp")

_write_vellum_mode_sdk(true "local")
_check_vellum_mode("Vellum-mode SDK with an unverified Vellum" ON
    "bundles a Vellum that is not a verified pinned release")

_write_vellum_mode_sdk(true "pinned-release")
file(WRITE "${_vsdk}/${_vrecord_rel}"
    "{\"schema\":\"pulp.vellum-sdk-provenance.v1\",\"source\":\"pinned-release\","
    "\"verified\":true,\"tag\":\"v4.5.7\",\"version\":\"4.5.6\"}\n")
_check_vellum_mode("Vellum-mode SDK with a swapped Vellum record" ON
    "Pulp SDK coherence mismatch for ${_vrecord_rel}")

_write_vellum_mode_sdk(true "pinned-release")
file(MAKE_DIRECTORY "${_vsdk}/share/pulp/vellum-sdk/4.5.7")
file(WRITE "${_vsdk}/share/pulp/vellum-sdk/4.5.7/pulp-vellum-provenance.json" "{}\n")
_check_vellum_mode("Vellum-mode SDK bundling two Vellum SDKs" ON
    "does not bundle exactly one Vellum SDK")

_write_vellum_mode_sdk(true "pinned-release")
file(APPEND "${_vsdk}/${_vconfig_rel}" "set(PULP_SDK_UI_FROM_VELLUM \"OFF\")\n")
_check_vellum_mode("SDK recording its UI mode twice" KEEP "records its UI mode 2 times")
