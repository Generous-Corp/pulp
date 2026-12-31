# Contract for the pulp-build-info.json / runtime-pins.json machinery that does
# not need a built bundle: the build-time finalize script (commit resolution,
# overrides, embedding, invalid-JSON refusal) and the pin parsers, checked
# against oracles that are NOT the parsers' own inputs where one exists.
#
# Inputs: -DPULP_SOURCE_DIR=<repo> -DWORK_DIR=<scratch dir>

foreach(_required PULP_SOURCE_DIR WORK_DIR)
    if(NOT DEFINED ${_required})
        message(FATAL_ERROR "${_required} is required")
    endif()
endforeach()

set(_finalize "${PULP_SOURCE_DIR}/tools/cmake/PulpFinalizeBuildInfo.cmake")
include("${PULP_SOURCE_DIR}/tools/cmake/PulpRuntimePins.cmake")

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")

function(_expect label actual expected)
    if(NOT "${actual}" STREQUAL "${expected}")
        message(FATAL_ERROR "${label}: expected '${expected}', got '${actual}'")
    endif()
    message(STATUS "ok: ${label} = ${actual}")
endfunction()

function(_finalize out_json)
    cmake_parse_arguments(F "NO_GIT_HINT" "GIT_DIR;GIT_SHA;GIT_DIRTY;EMBED;EXPECT_FAIL;RETIRE_DIR" "" ${ARGN})
    set(_out "${WORK_DIR}/out.json")
    file(REMOVE "${_out}")
    find_program(_git git)
    if(F_NO_GIT_HINT)
        set(_git "")
    endif()
    # The scratch dir usually sits inside a build tree inside a checkout; the
    # ceiling keeps git from resolving that enclosing repository.
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env "GIT_CEILING_DIRECTORIES=${WORK_DIR}"
            "${CMAKE_COMMAND}"
            "-DPULP_BUILD_INFO_TEMPLATE=${WORK_DIR}/template.json"
            "-DPULP_BUILD_INFO_OUTPUT=${_out}"
            "-DPULP_BUILD_INFO_GIT_DIR=${F_GIT_DIR}"
            "-DPULP_BUILD_INFO_GIT_SHA=${F_GIT_SHA}"
            "-DPULP_BUILD_INFO_GIT_DIRTY=${F_GIT_DIRTY}"
            "-DPULP_BUILD_INFO_EMBED=${F_EMBED}"
            "-DPULP_BUILD_INFO_GIT=${_git}"
            "-DPULP_BUILD_INFO_RETIRE_DIR=${F_RETIRE_DIR}"
            -P "${_finalize}"
        RESULT_VARIABLE _result
        OUTPUT_VARIABLE _stdout
        ERROR_VARIABLE _stderr)
    if(F_EXPECT_FAIL)
        if(_result EQUAL 0)
            message(FATAL_ERROR "finalize unexpectedly succeeded")
        endif()
        set(${out_json} "" PARENT_SCOPE)
        return()
    endif()
    if(NOT _result EQUAL 0)
        message(FATAL_ERROR "finalize failed (${_result}): ${_stdout}${_stderr}")
    endif()
    file(READ "${_out}" _json)
    set(${out_json} "${_json}" PARENT_SCOPE)
endfunction()

file(WRITE "${WORK_DIR}/template.json"
"{
  \"schema\": \"pulp.build-info.v1\",
  \"product\": {\"source_git_sha\": \"__PULP_GIT_SHA__\", \"source_git_dirty\": __PULP_GIT_DIRTY__},
  \"runtime_pins\": __PULP_EMBED__
}
")

# 1. Explicit overrides win and need no git.
_finalize(_json GIT_SHA "0123abcd" GIT_DIRTY TRUE)
string(JSON _sha GET "${_json}" product source_git_sha)
string(JSON _dirty GET "${_json}" product source_git_dirty)
string(JSON _pins_type TYPE "${_json}" runtime_pins)
_expect("override sha" "${_sha}" "0123abcd")
_expect("override dirty" "${_dirty}" "ON")
_expect("missing embed is null" "${_pins_type}" "NULL")

# 2. No git checkout and no override: "unknown" / null, never a guess.
file(MAKE_DIRECTORY "${WORK_DIR}/no-git")
_finalize(_json GIT_DIR "${WORK_DIR}/no-git")
string(JSON _sha GET "${_json}" product source_git_sha)
string(JSON _dirty_type TYPE "${_json}" product source_git_dirty)
_expect("no-git sha" "${_sha}" "unknown")
_expect("no-git dirty" "${_dirty_type}" "NULL")

# 3. Git resolution reads the checkout's HEAD — oracle is git itself.
find_program(_git git)
if(_git AND EXISTS "${PULP_SOURCE_DIR}/.git")
    execute_process(COMMAND "${_git}" -C "${PULP_SOURCE_DIR}" rev-parse HEAD
        OUTPUT_VARIABLE _head OUTPUT_STRIP_TRAILING_WHITESPACE)
    _finalize(_json GIT_DIR "${PULP_SOURCE_DIR}/tools/cmake")
    string(JSON _sha GET "${_json}" product source_git_sha)
    string(JSON _dirty_type TYPE "${_json}" product source_git_dirty)
    _expect("git sha from a subdirectory" "${_sha}" "${_head}")
    _expect("git dirty is a boolean" "${_dirty_type}" "BOOLEAN")
    # A consumer configured without a Git package passes no executable; the
    # script must still find git itself.
    _finalize(_json GIT_DIR "${PULP_SOURCE_DIR}" NO_GIT_HINT)
    string(JSON _sha GET "${_json}" product source_git_sha)
    _expect("git sha without an executable hint" "${_sha}" "${_head}")
else()
    message(STATUS "skip: git checkout unavailable for HEAD resolution")
endif()

# 4. An embed file becomes a nested object.
file(WRITE "${WORK_DIR}/pins.json" "{\n  \"schema\": \"pulp.runtime-pins.v1\",\n  \"webgpu\": {\"wgpu_native_version\": \"v1.2.3\"}\n}\n")
_finalize(_json GIT_SHA "abc" GIT_DIRTY FALSE EMBED "${WORK_DIR}/pins.json")
string(JSON _embedded GET "${_json}" runtime_pins webgpu wgpu_native_version)
string(JSON _dirty GET "${_json}" product source_git_dirty)
_expect("embedded pin" "${_embedded}" "v1.2.3")
_expect("override clean" "${_dirty}" "OFF")

# 5. A malformed embed or an unsafe commit string is refused, not emitted.
file(WRITE "${WORK_DIR}/bad.json" "[1, 2]")
_finalize(_json GIT_SHA "abc" EMBED "${WORK_DIR}/bad.json" EXPECT_FAIL TRUE)
_finalize(_json GIT_SHA "a\"b" EXPECT_FAIL TRUE)

# 6. kDawnVersion decoding, against a synthetic header with a known SHA-1.
file(WRITE "${WORK_DIR}/dawn_version.h"
"static constexpr std::array<uint8_t, 20> kDawnVersion = { 0xf9, 0x1d, 0xa7, 0x5a, 0xfe, 0x31, 0xd4, 0xd6, 0xf4, 0x7a, 0x6d, 0xa3, 0x07, 0xe1, 0xfb, 0xab, 0xd1, 0xb1, 0x69, 0x1A };\n")
_pulp_runtime_pins_dawn_commit("${WORK_DIR}/dawn_version.h" _dawn)
_expect("dawn commit" "${_dawn}" "f91da75afe31d4d6f47a6da307e1fbabd1b1691a")
file(WRITE "${WORK_DIR}/short.h" "kDawnVersion = { 0x01, 0x02 };\n")
_pulp_runtime_pins_dawn_commit("${WORK_DIR}/short.h" _dawn)
_expect("truncated dawn version is empty" "${_dawn}" "")

# 7. The checked-in Skia VERSION.md parses to the release tools/deps/manifest.json
#    pins, and to the branch-tip commit the manifest's Dawn entry names — two
#    independent records of the same prebuilt.
# A shared-cache generation of the pinned archive has no VERSION.md of its own.
file(READ "${PULP_SOURCE_DIR}/tools/deps/manifest.json" _manifest)
string(JSON _count LENGTH "${_manifest}" dependencies)
math(EXPR _last "${_count} - 1")
foreach(_i RANGE ${_last})
    string(JSON _name GET "${_manifest}" dependencies ${_i} name)
    if(_name STREQUAL "Skia")
        string(JSON _pinned_sha GET "${_manifest}"
            dependencies ${_i} determinism release_assets mac-arm64 sha256)
    endif()
endforeach()
set(_checkout_md "${PULP_SOURCE_DIR}/external/skia-build/VERSION.md")
file(WRITE "${WORK_DIR}/cache/.skia-asset-sha256" "${_pinned_sha}\n")
_pulp_runtime_pins_skia_version_md("${PULP_SOURCE_DIR}" "${WORK_DIR}/cache" _md)
_expect("cached pinned archive reads the checkout VERSION.md" "${_md}" "${_checkout_md}")
file(WRITE "${WORK_DIR}/other/.skia-asset-sha256"
    "0000000000000000000000000000000000000000000000000000000000000000\n")
_pulp_runtime_pins_skia_version_md("${PULP_SOURCE_DIR}" "${WORK_DIR}/other" _md)
_expect("an unpinned archive keeps its own identity" "${_md}" "${WORK_DIR}/other/VERSION.md")
_pulp_runtime_pins_skia_version_md("${PULP_SOURCE_DIR}" "${WORK_DIR}/bare" _md)
_expect("an unstamped provider keeps its own identity" "${_md}" "${WORK_DIR}/bare/VERSION.md")
_pulp_runtime_pins_skia_version_md("${PULP_SOURCE_DIR}" "" _md)
_expect("no SKIA_DIR reads the checkout VERSION.md" "${_md}" "${_checkout_md}")

_pulp_runtime_pins_skia("${PULP_SOURCE_DIR}/external/skia-build/VERSION.md"
    _release _commit _builder_ref)
file(READ "${PULP_SOURCE_DIR}/tools/deps/manifest.json" _manifest)
string(JSON _dep_count LENGTH "${_manifest}" dependencies)
math(EXPR _last "${_dep_count} - 1")
set(_manifest_skia "")
set(_manifest_dawn_notes "")
foreach(_i RANGE ${_last})
    string(JSON _name GET "${_manifest}" dependencies ${_i} name)
    if(_name STREQUAL "Skia")
        string(JSON _manifest_skia GET "${_manifest}" dependencies ${_i} version)
    elseif(_name STREQUAL "Dawn")
        string(JSON _manifest_dawn_notes GET "${_manifest}" dependencies ${_i} notes)
    endif()
endforeach()
_expect("skia release vs manifest" "${_release}" "${_manifest_skia}")
if(NOT _manifest_dawn_notes MATCHES "DEPS file at ([0-9a-f]+)")
    message(FATAL_ERROR "manifest Dawn notes no longer name the Skia DEPS commit")
endif()
_expect("skia commit vs manifest" "${_commit}" "${CMAKE_MATCH_1}")
string(LENGTH "${_builder_ref}" _builder_ref_length)
_expect("skia-builder ref length" "${_builder_ref_length}" "40")

# 8. min_os rendering carries every platform floor from min_os.json.
_pulp_runtime_pins_min_os("${PULP_SOURCE_DIR}/tools/deps/min_os.json" _min_os)
file(READ "${PULP_SOURCE_DIR}/tools/deps/min_os.json" _min_os_source)
string(JSON _expected_mac GET "${_min_os_source}" platforms macos-arm64 floor)
string(JSON _rendered_mac GET "${_min_os}" macos-arm64 floor)
_expect("macos-arm64 floor" "${_rendered_mac}" "${_expected_mac}")
string(JSON _rendered_linux_arm_type TYPE "${_min_os}" linux-arm64 floor)
_expect("unmeasured floor stays null" "${_rendered_linux_arm_type}" "NULL")

# 9. Placement inside an Apple bundle: macOS (deep) bundles keep the file in
#    Contents/Resources; a shallow iOS-family bundle keeps it at the root,
#    because a top-level Resources/ directory makes the bundle unsignable.
include("${PULP_SOURCE_DIR}/tools/cmake/PulpBuildInfo.cmake")
foreach(_case "Darwin=Resources" "=Resources" "iOS=" "tvOS=" "watchOS=" "visionOS=")
    string(REPLACE "=" ";" _pair "${_case}")
    list(GET _pair 0 _system)
    list(LENGTH _pair _pair_length)
    set(_expected "")
    if(_pair_length GREATER 1)
        list(GET _pair 1 _expected)
    endif()
    _pulp_build_info_apple_resource_subdir("${_system}" _subdir)
    _expect("bundle resource subdir for '${_system}'" "${_subdir}" "${_expected}")
endforeach()

# 9a. A record inside an SDK cannot describe the hash of the enclosing
# archive. Only a release SDK with Vellum UI can report the bundled pin.
set(_sdk_fixture "${WORK_DIR}/installed-sdk")
set(PULP_SDK_DIR "${_sdk_fixture}")
file(MAKE_DIRECTORY "${_sdk_fixture}")
file(WRITE "${_sdk_fixture}/sdk-provenance.json"
    "{\"archive_sha256\":\"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\"}\n")
set(PULP_SDK_PROVENANCE_KIND release)
set(PULP_SDK_UI_FROM_VELLUM OFF)
_pulp_build_info_sdk_provenance(_sdk_archive _vellum_version _vellum_archive)
_expect("Pulp UI has no Vellum version" "${_vellum_version}" "")
_expect("Pulp UI has no Vellum archive" "${_vellum_archive}" "")
_expect("a marker cannot supply its archive hash" "${_sdk_archive}" "")

set(_vellum_dir "${_sdk_fixture}/share/pulp/vellum-sdk/9.8.7")
file(MAKE_DIRECTORY "${_vellum_dir}")
set(_record "${_vellum_dir}/pulp-vellum-provenance.json")
file(WRITE "${_record}" [=[{
    "schema":"pulp.vellum-sdk-provenance.v1","source":"local",
    "verified":false,"version":"9.8.7","reason":"development install"
}]=])
set(PULP_SDK_UI_FROM_VELLUM ON)
foreach(_kind IN ITEMS development unmarked)
    set(PULP_SDK_PROVENANCE_KIND "${_kind}")
    _pulp_build_info_sdk_provenance(_sdk_archive _vellum_version _vellum_archive)
    _expect("${_kind} SDK archive" "${_sdk_archive}" "")
    _expect("${_kind} Vellum version" "${_vellum_version}" "")
    _expect("${_kind} Vellum archive" "${_vellum_archive}" "")
endforeach()

set(PULP_SDK_PROVENANCE_KIND release)
string(REPEAT "b" 64 _archive)
string(REPEAT "c" 64 _manifest)
file(WRITE "${_record}"
    "{\"schema\":\"pulp.vellum-sdk-provenance.v1\",\"source\":\"pinned-release\","
    "\"verified\":true,\"tag\":\"v9.8.7\",\"version\":\"9.8.7\",\"bundled\":\".\","
    "\"archive_sha256\":\"${_archive}\",\"manifest_sha256\":\"${_manifest}\","
    "\"lock_tag\":\"v9.8.7\",\"lock_sdk_digest\":\"${_archive}\","
    "\"lock_sdk_manifest_digest\":\"${_manifest}\"}\n")
_pulp_build_info_sdk_provenance(_sdk_archive _vellum_version _vellum_archive)
_expect("installed SDK archive is pending external verification" "${_sdk_archive}" "")
_expect("installed Vellum version" "${_vellum_version}" "9.8.7")
_expect("installed Vellum archive identity" "${_vellum_archive}" "${_archive}")
# Cross-check each distinguishing field of an otherwise valid release record.
file(READ "${_record}" _pinned_json)
set(_probe "${WORK_DIR}/probe-pinned-vellum.cmake")
file(WRITE "${_probe}"
    "cmake_minimum_required(VERSION 3.24)\n"
    "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpBuildInfo.cmake\")\n"
    "set(PULP_SDK_DIR \"${_sdk_fixture}\")\n"
    "set(PULP_SDK_PROVENANCE_KIND release)\n"
    "set(PULP_SDK_UI_FROM_VELLUM ON)\n"
    "_pulp_build_info_sdk_provenance(_sdk_archive _vellum_version _vellum_archive)\n")
execute_process(COMMAND "${CMAKE_COMMAND}" -P "${_probe}" COMMAND_ERROR_IS_FATAL ANY)
foreach(_key IN ITEMS verified schema source version tag lock_tag lock_sdk_digest
                      lock_sdk_manifest_digest bundled archive_sha256 manifest_sha256)
    string(JSON _changed SET "${_pinned_json}" "${_key}" "\"wrong\"")
    file(WRITE "${_record}" "${_changed}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -P "${_probe}"
        RESULT_VARIABLE _result ERROR_VARIABLE _diagnostic)
    if(_result EQUAL 0 OR NOT _diagnostic MATCHES "Vellum")
        message(FATAL_ERROR "inconsistent Vellum ${_key} was not rejected: ${_diagnostic}")
    endif()
endforeach()
file(WRITE "${_record}" "${_pinned_json}")
unset(PULP_SDK_UI_FROM_VELLUM)
_pulp_build_info_sdk_provenance(_sdk_archive _vellum_version _vellum_archive)
_expect("no UI mode cannot claim bundled Vellum" "${_vellum_archive}" "")
unset(PULP_SDK_PROVENANCE_KIND)
unset(PULP_SDK_DIR)
file(REMOVE_RECURSE "${_sdk_fixture}")

# A record with the wrong schema/source/verification state is rejected rather
# than silently producing a partially trusted build-info record.
set(_sdk_fixture "${WORK_DIR}/installed-sdk-invalid-vellum")
file(MAKE_DIRECTORY "${_sdk_fixture}/share/pulp/vellum-sdk/9.8.7")
file(WRITE "${_sdk_fixture}/share/pulp/vellum-sdk/9.8.7/pulp-vellum-provenance.json"
    "{\"schema\":\"wrong.schema\",\"source\":\"local\",\"verified\":false,\"tag\":\"v9.8.7\",\"version\":\"9.8.7\",\"archive_sha256\":\"BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB\",\"manifest_sha256\":\"CCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCC\"}\n")
set(_invalid_script "${WORK_DIR}/invalid-vellum.cmake")
file(WRITE "${_invalid_script}"
    "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpBuildInfo.cmake\")\n"
    "set(PULP_SDK_DIR \"${_sdk_fixture}\")\n"
    "set(PULP_SDK_PROVENANCE_KIND release)\n"
    "set(PULP_SDK_UI_FROM_VELLUM ON)\n"
    "_pulp_build_info_sdk_provenance(_sdk_archive _vellum_version _vellum_archive)\n")
execute_process(COMMAND "${CMAKE_COMMAND}" -P "${_invalid_script}"
    RESULT_VARIABLE _invalid_result OUTPUT_QUIET ERROR_QUIET)
if(_invalid_result EQUAL 0)
    message(FATAL_ERROR "invalid Vellum provenance record was accepted")
endif()
file(REMOVE_RECURSE "${_sdk_fixture}")
unset(PULP_SDK_DIR)

# A second version directory cannot be ignored as stale data.  The installed
# SDK must have one authoritative Vellum release record.
set(_sdk_fixture "${WORK_DIR}/installed-sdk-stale-vellum")
file(MAKE_DIRECTORY "${_sdk_fixture}/share/pulp/vellum-sdk/9.8.7")
file(MAKE_DIRECTORY "${_sdk_fixture}/share/pulp/vellum-sdk/9.8.6")
file(WRITE "${_sdk_fixture}/share/pulp/vellum-sdk/9.8.7/pulp-vellum-provenance.json" "{}\n")
file(WRITE "${_sdk_fixture}/share/pulp/vellum-sdk/9.8.6/pulp-vellum-provenance.json" "{}\n")
set(_stale_script "${WORK_DIR}/stale-vellum.cmake")
file(WRITE "${_stale_script}"
    "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpBuildInfo.cmake\")\n"
    "set(PULP_SDK_DIR \"${_sdk_fixture}\")\n"
    "set(PULP_SDK_PROVENANCE_KIND release)\n"
    "set(PULP_SDK_UI_FROM_VELLUM ON)\n"
    "_pulp_build_info_sdk_provenance(_sdk_archive _vellum_version _vellum_archive)\n")
execute_process(COMMAND "${CMAKE_COMMAND}" -P "${_stale_script}"
    RESULT_VARIABLE _stale_result OUTPUT_QUIET ERROR_QUIET)
if(_stale_result EQUAL 0)
    message(FATAL_ERROR "stale Vellum version directories were accepted")
endif()
file(REMOVE_RECURSE "${_sdk_fixture}")
unset(PULP_SDK_DIR)

# A symlinked version directory cannot smuggle a record from outside the SDK.
set(_sdk_fixture "${WORK_DIR}/installed-sdk-symlink-vellum")
set(_vellum_real "${WORK_DIR}/vellum-real-record")
file(MAKE_DIRECTORY "${_sdk_fixture}/share/pulp/vellum-sdk" "${_vellum_real}")
file(WRITE "${_vellum_real}/pulp-vellum-provenance.json" "{}\n")
file(CREATE_LINK "${_vellum_real}" "${_sdk_fixture}/share/pulp/vellum-sdk/9.8.7" SYMBOLIC)
set(_symlink_script "${WORK_DIR}/symlink-vellum.cmake")
file(WRITE "${_symlink_script}"
    "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpBuildInfo.cmake\")\n"
    "set(PULP_SDK_DIR \"${_sdk_fixture}\")\n"
    "set(PULP_SDK_PROVENANCE_KIND release)\n"
    "set(PULP_SDK_UI_FROM_VELLUM ON)\n"
    "_pulp_build_info_sdk_provenance(_sdk_archive _vellum_version _vellum_archive)\n")
execute_process(COMMAND "${CMAKE_COMMAND}" -P "${_symlink_script}"
    RESULT_VARIABLE _symlink_result OUTPUT_QUIET ERROR_QUIET)
if(_symlink_result EQUAL 0)
    message(FATAL_ERROR "symlinked Vellum version directory was accepted")
endif()
file(REMOVE_RECURSE "${_sdk_fixture}" "${_vellum_real}")
unset(PULP_SDK_DIR)

# Source-tree builds have no installed archive marker.  They remain valid and
# emit null identities instead of borrowing a digest from another checkout.
_pulp_build_info_sdk_provenance(_sdk_archive _vellum_version _vellum_archive)
_expect("source SDK archive identity is empty" "${_sdk_archive}" "")
_expect("source Vellum archive identity is empty" "${_vellum_archive}" "")

# An external Vellum installation can set an ABI version even though no
# bundled and verified Vellum release is involved.
set_property(GLOBAL PROPERTY PULP_VELLUM_SDK_VERSION "9.8.7")
_pulp_build_info_sdk_provenance(_sdk_archive _vellum_version _vellum_archive)
_expect("external Vellum is not a bundled SDK version" "${_vellum_version}" "")
_expect("external Vellum has no bundled archive identity" "${_vellum_archive}" "")
set_property(GLOBAL PROPERTY PULP_VELLUM_SDK_VERSION)

# 10. Retiring an earlier layout's Resources/ in a shallow bundle: Pulp's own
#     records are deleted, the directory goes once that leaves it empty, and
#     anything else the bundle put there is kept.
set(_retire "${WORK_DIR}/retire/Resources")
file(MAKE_DIRECTORY "${_retire}")
file(WRITE "${_retire}/pulp-build-info.json" "{}")
file(WRITE "${_retire}/pulp.plugin-runtime.json" "{}")
_finalize(_json GIT_SHA "0123abcd" GIT_DIRTY FALSE RETIRE_DIR "${_retire}")
if(EXISTS "${_retire}")
    message(FATAL_ERROR "retire: an emptied Resources/ directory was left behind")
endif()
message(STATUS "ok: retire removes Pulp's records and the emptied directory")
file(MAKE_DIRECTORY "${_retire}")
file(WRITE "${_retire}/pulp-build-info.json" "{}")
file(WRITE "${_retire}/user-asset.txt" "keep")
_finalize(_json GIT_SHA "0123abcd" GIT_DIRTY FALSE RETIRE_DIR "${_retire}")
if(EXISTS "${_retire}/pulp-build-info.json" OR NOT EXISTS "${_retire}/user-asset.txt")
    message(FATAL_ERROR "retire: must delete only Pulp's records and keep other files")
endif()
message(STATUS "ok: retire keeps files it does not own")

# 11. Exercise the real configure-time provider selection, not only the parser.
# An explicit provider without VERSION.md must not borrow the checkout prebuilt's
# identity. The explicit positive uses distinct fixture values to catch fallback.
set(_provider_fixture "${WORK_DIR}/provider-selection")
file(MAKE_DIRECTORY "${_provider_fixture}/with-metadata" "${_provider_fixture}/without-metadata")
file(MAKE_DIRECTORY "${_provider_fixture}/without-metadata/build/win-gpu")
file(WRITE "${_provider_fixture}/without-metadata/build/win-gpu/msvc-toolchain.json"
    "{\n  \"producer\": {\"skia_builder_ref\": \"cccccccccccccccccccccccccccccccccccccccc\"}\n}\n")
file(WRITE "${_provider_fixture}/with-metadata/VERSION.md"
    "**Release:** fixture-only\nSkia branch tip is `aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa`\n**skia-builder ref:** `bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb`\n")
set(_provider_project [=[
cmake_minimum_required(VERSION 3.25)
project(ProviderPins VERSION 1.0.0 LANGUAGES NONE)
set(PROJECT_SOURCE_DIR "@PULP_SOURCE_DIR@")
set(PULP_HAS_SKIA TRUE)
include("@PULP_SOURCE_DIR@/tools/cmake/PulpRuntimePins.cmake")
pulp_configure_runtime_pins()
]=])
string(CONFIGURE "${_provider_project}" _provider_project @ONLY)
file(WRITE "${_provider_fixture}/CMakeLists.txt" "${_provider_project}")
foreach(_mode without-metadata with-metadata bundled)
    set(_provider_args)
    if(NOT _mode STREQUAL "bundled")
        list(APPEND _provider_args "-DSKIA_DIR=${_provider_fixture}/${_mode}")
    endif()
    set(_provider_build "${_provider_fixture}/build-${_mode}")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -S "${_provider_fixture}" -B "${_provider_build}"
            -G Ninja -DCMAKE_BUILD_TYPE=Release ${_provider_args}
        RESULT_VARIABLE _provider_result OUTPUT_VARIABLE _provider_stdout
        ERROR_VARIABLE _provider_stderr TIMEOUT 20)
    if(NOT _provider_result EQUAL 0)
        message(FATAL_ERROR "provider selection configure (${_mode}): ${_provider_stdout}${_provider_stderr}")
    endif()
    file(READ "${_provider_build}/pulp-runtime-pins/Release/runtime-pins.json.in" _provider_template)
    file(WRITE "${WORK_DIR}/template.json" "${_provider_template}")
    _finalize(_provider_json GIT_SHA "0123abcd" GIT_DIRTY FALSE)
    if(_mode STREQUAL "without-metadata")
        foreach(_field release commit)
            string(JSON _field_type TYPE "${_provider_json}" skia ${_field})
            _expect("explicit provider missing ${_field} is unknown" "${_field_type}" "NULL")
        endforeach()
        string(JSON _value GET "${_provider_json}" skia builder_ref)
        _expect("explicit provider receipt builder" "${_value}" "cccccccccccccccccccccccccccccccccccccccc")
    elseif(_mode STREQUAL "with-metadata")
        string(JSON _value GET "${_provider_json}" skia release)
        _expect("explicit provider release" "${_value}" "fixture-only")
        string(JSON _value GET "${_provider_json}" skia commit)
        _expect("explicit provider commit" "${_value}" "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa")
        string(JSON _value GET "${_provider_json}" skia builder_ref)
        _expect("explicit provider builder" "${_value}" "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb")
    else()
        string(JSON _value GET "${_provider_json}" skia release)
        _expect("default provider release" "${_value}" "${_release}")
        string(JSON _value GET "${_provider_json}" skia commit)
        _expect("default provider commit" "${_value}" "${_commit}")
        string(JSON _value GET "${_provider_json}" skia builder_ref)
        _expect("default provider builder" "${_value}" "${_builder_ref}")
    endif()
endforeach()

message(STATUS "bundle_build_info_contract_verified=true")
