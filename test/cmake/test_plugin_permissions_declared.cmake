#[[
Each declared permission reaches the files of the formats that can express it,
nothing else is added, and a request that cannot be honoured stops configure.
]]

include("${CMAKE_CURRENT_LIST_DIR}/plugin_permissions_harness.cmake")

set(_failures "")
set(_defaults "${CMAKE_CURRENT_LIST_DIR}/fixtures/plugin-permissions-defaults/macos")
set(_client "com.apple.security.network.client")
set(_server "com.apple.security.network.server")

function(_fail message)
    set(_failures "${_failures};${message}" PARENT_SCOPE)
endfunction()

# Number of times `text` occurs literally in `file`.
function(_count file text out)
    file(READ "${file}" _content)
    string(REPLACE "${text}" "" _without "${_content}")
    string(LENGTH "${_content}" _a)
    string(LENGTH "${_without}" _b)
    string(LENGTH "${text}" _n)
    math(EXPR _c "(${_a} - ${_b}) / ${_n}")
    set(${out} ${_c} PARENT_SCOPE)
endfunction()

macro(_expect label file text times)
    _count("${file}" "${text}" _seen)
    if(NOT _seen EQUAL ${times})
        _fail("${label}: expected '${text}' ${times} time(s), found ${_seen}")
    endif()
endmacro()

macro(_expect_default label build file)
    string(REPLACE "/" "__" _flat "${file}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files
        "${build}/${file}" "${_defaults}/${_flat}" RESULT_VARIABLE _differs)
    if(_differs)
        _fail("${label}: ${file} should not have changed")
    endif()
endmacro()

macro(_configured name platform args)
    _perm_configure("${name}" "${platform}" "${args}" _run)
    if(NOT _run_RESULT EQUAL 0)
        message(FATAL_ERROR "${name}: expected to configure:\n${_run_LOG}")
    endif()
    find_program(_plutil plutil)
    if(_plutil)
        file(GLOB_RECURSE _plists "${_run_BUILD}/*plist*" "${_run_BUILD}/*.entitlements")
        foreach(_plist IN LISTS _plists)
            if(NOT _plist MATCHES "CMakeFiles|/templates/|\\.in$")
                execute_process(COMMAND "${_plutil}" -lint -s "${_plist}"
                    RESULT_VARIABLE _lint)
                if(_lint)
                    _fail("${name}: ${_plist} is not a valid plist")
                endif()
            endif()
        endforeach()
    endif()
endmacro()

macro(_expect_manifest label path value)
    set(_path_list "${path}")
    file(READ "${_run_BUILD}/pulp-permissions/${_json}" _manifest)
    string(JSON _got ERROR_VARIABLE _json_error GET "${_manifest}" bundles ${_path_list})
    string(REGEX REPLACE "[ \n]" "" _got "${_got}")
    if(NOT _got STREQUAL "${value}")
        _fail("${label}: manifest ${path} is '${_got}', not '${value}' ${_json_error}")
    endif()
endmacro()

macro(_refused_on name platform args regex)
    _perm_configure("${name}" "${platform}" "${args}" _run)
    string(REGEX REPLACE "[ \n]+" " " _flat_log "${_run_LOG}")
    if(_run_RESULT EQUAL 0)
        _fail("${name}: expected a refusal")
    elseif(NOT _flat_log MATCHES "${regex}")
        _fail("${name}: refusal does not match '${regex}': ${_flat_log}")
    endif()
endmacro()

macro(_refused name args regex)
    _refused_on("${name}" macos "${args}" "${regex}")
endmacro()

set(_au FixtureFx_Info.plist.au)
set(_appex AUv3/FixtureFx_AUv3.entitlements)
set(_appex_info AUv3/FixtureFx_AUv3-Info.plist)
set(_app Standalone/FixtureFx.entitlements)

# The cases are split so each CTest stays short; PART names one group.
if(NOT PART MATCHES "^(formats|variants|refusals|cleanup)$")
    message(FATAL_ERROR "PART must be formats, variants, refusals or cleanup")
endif()

if(PART STREQUAL "formats")
_configured(client macos "PERMISSIONS network-client")
_expect(client "${_run_BUILD}/${_au}" "sandboxSafe" 0)
_expect(client "${_run_BUILD}/${_au}" "<key>resourceUsage</key>" 1)
_expect(client "${_run_BUILD}/${_au}" "<key>network.client</key>" 1)
_expect(client "${_run_BUILD}/${_appex}" "${_client}" 1)
_expect(client "${_run_BUILD}/${_appex}" "${_server}" 0)
_expect(client "${_run_BUILD}/${_appex}" "com.apple.security.app-sandbox</key>" 1)
_expect(client "${_run_BUILD}/${_app}" "${_client}" 1)
_expect(client "${_run_BUILD}/${_app}" "app-sandbox" 0)
_expect_default(client "${_run_BUILD}" ${_appex_info})
_expect_default(client "${_run_BUILD}" AUv3/FixtureFx_AUv3Host.entitlements)
set(_json FixtureFx.json)
_expect_manifest(client "au;sandbox_declaration" "resource-usage")
_expect_manifest(client "au;resource_usage;0" "network.client")
_expect_manifest(client "au;bundle_identifier" "com.pulp.test.fixturefx.au")
_expect_manifest(client "auv3_macos;bundle_identifier" "com.pulp.test.fixturefx.auv3")
_expect_manifest(client "auv3_macos;entitlements;0" "${_client}")
_expect_manifest(client "standalone_macos;bundle_identifier" "com.pulp.test.fixturefx")
_expect_manifest(client "standalone_macos;runtime_entitlements" "[]")
if(NOT _run_LOG MATCHES "file[ \n]+has[ \n]+no[ \n]+audio[ \n]+input")
    _fail("client: no warning that the standalone loses audio input")
endif()

# Callers pass lists in quotes too, as in FORMATS "${formats}"; those still split.
_configured(quoted-lists macos
    "PERMISSIONS \"network-client;microphone\" MICROPHONE_USAGE Record FORMATS \"AU;Standalone\"")
_expect(quoted-lists "${_run_BUILD}/${_app}" "${_client}" 1)
_expect_manifest(quoted-lists "au;resource_usage;0" "network.client")

# local-network never grants a listening right, and shares the client key.
_configured(lan macos "PERMISSIONS local-network network-client LOCAL_NETWORK_USAGE \"Find A & B <here> at $HOME @home\"")
_expect(lan "${_run_BUILD}/${_appex}" "${_client}" 1)
_expect(lan "${_run_BUILD}/${_appex}" "${_server}" 0)
_expect(lan "${_run_BUILD}/${_au}" "<key>network.client</key>" 1)
set(_json FixtureFx.json)
_expect_manifest(lan "au;resource_usage" "[\"network.client\"]")
_expect(lan "${_run_BUILD}/${_appex_info}" "<key>NSLocalNetworkUsageDescription</key>" 1)
_expect(lan "${_run_BUILD}/${_appex_info}" "Find A &amp; B &lt;here&gt; at &#36;HOME &#64;home" 1)
_expect(lan "${_run_BUILD}/FixtureFx.app/Contents/Info.plist" "<key>NSLocalNetworkUsageDescription</key>" 1)
_expect(lan "${_run_BUILD}/FixtureFx.app/Contents/Info.plist" "<key>CFBundleIdentifier</key>" 1)

_configured(server macos "PERMISSIONS network-server")
_expect(server "${_run_BUILD}/${_appex}" "${_server}" 1)
_expect(server "${_run_BUILD}/${_appex}" "${_client}" 0)
_expect_default(server "${_run_BUILD}" ${_au})

# AU v2 cannot declare a microphone, so its plist stays as it was.
_configured(mic macos "PERMISSIONS microphone MICROPHONE_USAGE \"Records the room.\"")
_expect_default(mic "${_run_BUILD}" ${_au})
_expect(mic "${_run_BUILD}/${_appex}" "com.apple.security.device.microphone" 1)
_expect(mic "${_run_BUILD}/${_appex}" "com.apple.security.device.audio-input" 1)
_expect(mic "${_run_BUILD}/${_appex}" "network" 0)
_expect(mic "${_run_BUILD}/${_appex_info}" "<string>Records the room.</string>" 1)
_expect_manifest(mic "auv3_macos;usage_keys;0" "NSMicrophoneUsageDescription")
_expect_manifest(mic "au;resource_usage" "[]")

# A JIT engine needs its runtime key, kept apart from what was declared.
_perm_configure(jit-v8 macos "PERMISSIONS network-client" _run -DPULP_JS_ENGINE=v8)
_expect(jit "${_run_BUILD}/${_app}" "com.apple.security.cs.allow-jit" 1)
_expect_manifest(jit "standalone_macos;runtime_entitlements;0" "com.apple.security.cs.allow-jit")
_expect_manifest(jit "standalone_macos;entitlements" "[\"${_client}\"]")
endif()

if(PART STREQUAL "variants")
set(_json FixtureFx.json)
_configured(au-none macos "PERMISSIONS network-client AU_SANDBOX_DECLARATION none")
_expect(au-none "${_run_BUILD}/${_au}" "sandboxSafe" 0)
_expect(au-none "${_run_BUILD}/${_au}" "resourceUsage" 0)
_expect_manifest(au-none "au;resource_usage" "[]")
_configured(au-safe macos "PERMISSIONS network-client AU_SANDBOX_DECLARATION safe")
_expect_default(au-safe "${_run_BUILD}" ${_au})
_expect_manifest(au-safe "au;resource_usage" "[]")

_configured(ios ios "PERMISSIONS network-client microphone MICROPHONE_USAGE \"Records the room.\"")
_expect(ios "${_run_BUILD}/AUv3/Ext.appex/Info.plist" "<key>NSMicrophoneUsageDescription</key>" 1)
_expect(ios "${_run_BUILD}/AUv3/ExtHost-Info.plist" "<key>NSMicrophoneUsageDescription</key>" 1)
_expect(ios "${_run_BUILD}/AUv3/ExtHost-Info.plist" "<string>Records the room.</string>" 1)
_expect(ios "${_run_BUILD}/AUv3/Ext.entitlements" "network" 0)
set(_json Ext.json)
_expect_manifest(ios "auv3_ios;bundle_identifier" "com.pulp.test.ext.plugin.appex")
_expect_manifest(ios "auv3_ios;entitlements" "[]")
_expect_manifest(ios "auv3_ios;usage_keys;0" "NSMicrophoneUsageDescription")
file(READ "${_run_BUILD}/pulp-permissions/Ext.json" _manifest)
if(_manifest MATCHES "auv3_macos|standalone")
    _fail("ios: the manifest lists a bundle iOS does not build")
endif()

set(_PERM_AU_PLIST "<plist version=\"1.0\"><dict/></plist>\n")
# Nothing to write for AU v2, or an explicit `safe`: the project's plist stays.
_configured(own-au-plist-mic macos "PERMISSIONS microphone MICROPHONE_USAGE x")
_configured(own-au-plist-safe macos "PERMISSIONS network-client AU_SANDBOX_DECLARATION safe")
unset(_PERM_AU_PLIST)
endif()

if(PART STREQUAL "refusals")
_refused(unknown "PERMISSIONS internet" "unknown permission 'internet'")
_refused(no-usage "PERMISSIONS microphone" "needs MICROPHONE_USAGE")
_refused(auv3-files "PERMISSIONS files-unrestricted" "impossible for AUv3")
_refused(no-v2-key "PERMISSIONS microphone MICROPHONE_USAGE x AU_SANDBOX_DECLARATION resource-usage"
    "needs a permission that AU v2 can declare")
_refused(bad-mode "AU_SANDBOX_DECLARATION yes" "must be auto, safe")
# CMake reads these words as false; they must not pass as `auto`.
_refused(false-mode "AU_SANDBOX_DECLARATION NO" "must be auto, safe")
_refused(off-mode "AU_SANDBOX_DECLARATION OFF" "must be auto, safe")
# A semicolon would cut the sentence short; it is refused instead.
_refused(semicolon "PERMISSIONS microphone MICROPHONE_USAGE \"one;two\"" "MICROPHONE_USAGE cannot contain")

# The suffix is a recognized keyword and repeats an already declared permission.
# It must stay part of the rejected sentence, never become more parser input.
foreach(_platform macos ios)
    foreach(_usage MICROPHONE_USAGE LOCAL_NETWORK_USAGE)
        _refused_on("${_platform}-${_usage}-semicolon" "${_platform}"
            "PERMISSIONS microphone local-network MICROPHONE_USAGE Record LOCAL_NETWORK_USAGE Discover ${_usage} \"one;PERMISSIONS;microphone\""
            "${_usage} cannot contain")
        # The same sentence hidden behind a later clean one is refused as well.
        _refused_on("${_platform}-${_usage}-semicolon-first" "${_platform}"
            "${_usage} \"one;PERMISSIONS;microphone\" ${_usage} Clean"
            "${_usage} cannot contain")
        _refused_on("${_platform}-${_usage}-twice" "${_platform}"
            "${_usage} One ${_usage} Two" "${_usage} is given twice")
    endforeach()
    _refused_on("${_platform}-keyword-in-list" "${_platform}"
        "MICROPHONE_USAGE Record SOURCES \"extra.cpp;PERMISSIONS;microphone\""
        "PERMISSIONS must be an argument of its own")
endforeach()

set(_PERM_AU_PLIST "<plist version=\"1.0\"><dict/></plist>\n")
_refused(own-au-plist "PERMISSIONS network-client" "own Info.plist.au")
unset(_PERM_AU_PLIST)
endif()

if(PART STREQUAL "cleanup")
include("${CMAKE_CURRENT_LIST_DIR}/plugin_permissions_incremental.cmake")
# Dropping PERMISSIONS must not leave the earlier declaration on disk: ship and
# validate trust these files.
set(_stale_files pulp-permissions/FixtureFx.json Standalone/FixtureFx.entitlements)
_perm_configure(dropped macos "PERMISSIONS network-client" _first)
foreach(_file IN LISTS _stale_files)
    if(NOT EXISTS "${_first_BUILD}/${_file}")
        _fail("declaring configure did not write ${_file}")
    endif()
endforeach()
set(_PERM_KEEP_BUILD TRUE)
_perm_configure(dropped macos "" _second)
unset(_PERM_KEEP_BUILD)
if(NOT _second_RESULT EQUAL 0)
    _fail("reconfigure without PERMISSIONS failed: ${_second_LOG}")
endif()
foreach(_file IN LISTS _stale_files)
    if(EXISTS "${_second_BUILD}/${_file}")
        _fail("${_file} survived dropping PERMISSIONS")
    endif()
endforeach()

# The installed SDK keeps the module and its mapping in one directory.
set(_installed "${FIXTURE_DIR}/installed")
file(COPY "${PULP_SOURCE_DIR}/tools/cmake/PulpPermissions.cmake"
    "${PULP_SOURCE_DIR}/tools/permissions/permissions.json"
    DESTINATION "${_installed}")
file(WRITE "${_installed}/check.cmake" "cmake_minimum_required(VERSION 3.24)
include(\"${_installed}/PulpPermissions.cmake\")
if(NOT _PULP_PERMISSIONS_JSON STREQUAL \"${_installed}/permissions.json\")
    message(FATAL_ERROR \"resolved \${_PULP_PERMISSIONS_JSON}\")
endif()
")
execute_process(COMMAND "${CMAKE_COMMAND}" -P "${_installed}/check.cmake"
    RESULT_VARIABLE _installed_result ERROR_VARIABLE _installed_error)
if(NOT _installed_result EQUAL 0)
    _fail("installed layout: ${_installed_error}")
endif()
endif()

list(FILTER _failures EXCLUDE REGEX "^$")
if(_failures)
    string(REPLACE ";" "\n  " _report "${_failures}")
    message(FATAL_ERROR "Plug-in permissions:\n  ${_report}")
endif()
message(STATUS "Declared plug-in permissions reach the generated files")
