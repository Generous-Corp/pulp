# PulpPermissions.cmake: what a plug-in asks for beyond the default.
#
# A project declares PERMISSIONS on pulp_add_plugin() or pulp_add_ios_auv3().
# The mapping from each name to each format lives in permissions.json. Nothing
# is added that was not declared, and a project that declares nothing gets the
# templates untouched.
include_guard(GLOBAL)

set(_PULP_PERMISSIONS_JSON "${CMAKE_CURRENT_LIST_DIR}/permissions.json")
if(NOT EXISTS "${_PULP_PERMISSIONS_JSON}")
    set(_PULP_PERMISSIONS_JSON
        "${CMAKE_CURRENT_LIST_DIR}/../permissions/permissions.json")
endif()
set(_PULP_PERMISSIONS_JSON "${_PULP_PERMISSIONS_JSON}" CACHE INTERNAL "")

function(_pulp_permissions_table out)
    if(NOT EXISTS "${_PULP_PERMISSIONS_JSON}")
        message(FATAL_ERROR "Pulp: permissions.json is missing from this SDK")
    endif()
    file(READ "${_PULP_PERMISSIONS_JSON}" _json)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${_PULP_PERMISSIONS_JSON}")
    set(${out} "${_json}" PARENT_SCOPE)
endfunction()

function(_pulp_permissions_names out)
    _pulp_permissions_table(_json)
    string(JSON _count LENGTH "${_json}" permissions)
    math(EXPR _last "${_count} - 1")
    set(_names "")
    foreach(_i RANGE ${_last})
        string(JSON _name MEMBER "${_json}" permissions ${_i})
        list(APPEND _names "${_name}")
    endforeach()
    set(${out} "${_names}" PARENT_SCOPE)
endfunction()

# A string member of one permission, or "" when it is absent.
function(_pulp_permissions_get out)
    _pulp_permissions_table(_json)
    string(JSON _value ERROR_VARIABLE _error GET "${_json}" permissions ${ARGN})
    if(_error)
        set(_value "")
    endif()
    set(${out} "${_value}" PARENT_SCOPE)
endfunction()

# The entitlement keys the declared permissions need on one platform, each once.
function(_pulp_permissions_entitlements target platform out)
    set(_keys "")
    foreach(_permission IN LISTS PULP_${target}_PERMISSIONS)
        _pulp_permissions_get(_list "${_permission}" ${platform} entitlements)
        if(_list)
            string(JSON _count LENGTH "${_list}")
            math(EXPR _last "${_count} - 1")
            foreach(_i RANGE ${_last})
                string(JSON _key GET "${_list}" ${_i})
                list(APPEND _keys "${_key}")
            endforeach()
        endif()
    endforeach()
    list(REMOVE_DUPLICATES _keys)
    set(${out} "${_keys}" PARENT_SCOPE)
endfunction()

# Plist text that survives configure_file(@ONLY) and CMake's generate step.
function(_pulp_permissions_escape out text)
    string(REPLACE "&" "&amp;" text "${text}")
    string(REPLACE "<" "&lt;" text "${text}")
    string(REPLACE ">" "&gt;" text "${text}")
    string(REPLACE "@" "&#64;" text "${text}")
    string(REPLACE "$" "&#36;" text "${text}")
    set(${out} "${text}" PARENT_SCOPE)
endfunction()

function(_pulp_permissions_usage_entries target platform indent out)
    set(_xml "")
    foreach(_permission IN LISTS PULP_${target}_PERMISSIONS)
        _pulp_permissions_get(_key "${_permission}" ${platform} usage_key)
        if(_key)
            _pulp_permissions_get(_argument "${_permission}" usage_argument)
            _pulp_permissions_escape(_text "${PULP_${target}_${_argument}}")
            string(APPEND _xml
                "${indent}<key>${_key}</key>\n${indent}<string>${_text}</string>\n")
        endif()
    endforeach()
    set(${out} "${_xml}" PARENT_SCOPE)
endfunction()

# Check a public helper's original arguments before ${ARGN} splits them. A usage
# sentence with a semicolon, or a permission keyword inside a quoted list, would
# otherwise become further keywords. This is a macro so that ${ARGV<n>} names the
# calling function's arguments. Every occurrence is checked, not only the last.
#   _pulp_permissions_check_arguments(<context> <first index> ${ARGC})
macro(_pulp_permissions_check_arguments context first count)
    set(_perm_seen "")
    set(_perm_index ${first})
    while(_perm_index LESS ${count})
        set(_perm_argument "${ARGV${_perm_index}}")
        math(EXPR _perm_index "${_perm_index} + 1")
        foreach(_perm_keyword IN ITEMS PERMISSIONS MICROPHONE_USAGE
                LOCAL_NETWORK_USAGE AU_SANDBOX_DECLARATION)
            if(NOT _perm_keyword IN_LIST _perm_argument)
                continue()
            endif()
            if(_perm_argument MATCHES ";")
                message(FATAL_ERROR
                    "${context}: ${_perm_keyword} must be an argument of its own, "
                    "not part of a quoted list")
            endif()
            if(_perm_keyword MATCHES "_USAGE$")
                if(_perm_index LESS ${count} AND "${ARGV${_perm_index}}" MATCHES ";")
                    message(FATAL_ERROR "${context}: ${_perm_keyword} cannot contain ';'")
                endif()
                if(_perm_keyword IN_LIST _perm_seen)
                    message(FATAL_ERROR "${context}: ${_perm_keyword} is given twice")
                endif()
                list(APPEND _perm_seen "${_perm_keyword}")
            endif()
        endforeach()
    endwhile()
endmacro()

# Validate a declaration and record it for the format helpers. Always called, so
# a reconfigure that drops PERMISSIONS also drops the recorded values.
#   _pulp_permissions_declare(<target> <context> <formats> <permissions>
#                             <microphone usage> <local network usage>
#                             <AU sandbox declaration>)
function(_pulp_permissions_declare target context formats permissions
         microphone_usage local_network_usage au_declaration)
    set(PULP_${target}_PERMISSIONS "" CACHE INTERNAL "")
    set(PULP_${target}_MICROPHONE_USAGE "${microphone_usage}" CACHE INTERNAL "")
    set(PULP_${target}_LOCAL_NETWORK_USAGE "${local_network_usage}" CACHE INTERNAL "")
    set(PULP_${target}_AU_SANDBOX_DECLARATION "" CACHE INTERNAL "")

    if(NOT au_declaration STREQUAL "" AND NOT au_declaration MATCHES "^(auto|safe|resource-usage|none)$")
        message(FATAL_ERROR
            "${context}: AU_SANDBOX_DECLARATION must be auto, safe, "
            "resource-usage or none, not '${au_declaration}'")
    endif()

    set(_declared ${permissions})
    list(REMOVE_DUPLICATES _declared)
    if(_declared)
        _pulp_permissions_names(_known)
    endif()
    foreach(_permission IN LISTS _declared)
        if(NOT _permission IN_LIST _known)
            string(REPLACE ";" ", " _known_text "${_known}")
            message(FATAL_ERROR
                "${context}: unknown permission '${_permission}'. "
                "Known permissions: ${_known_text}")
        endif()
        _pulp_permissions_get(_argument "${_permission}" usage_argument)
        if(_argument AND "${PULP_${target}_${_argument}}" STREQUAL "")
            message(FATAL_ERROR
                "${context}: PERMISSIONS ${_permission} needs ${_argument} \"...\", "
                "the sentence shown to the user when access is requested")
        endif()
        set(_platforms "")
        if("AUv3" IN_LIST formats)
            if(PULP_IOS)
                list(APPEND _platforms auv3_ios)
            else()
                list(APPEND _platforms auv3_macos)
            endif()
        endif()
        foreach(_platform IN LISTS _platforms)
            _pulp_permissions_get(_why "${_permission}" ${_platform} impossible)
            if(_why)
                message(FATAL_ERROR
                    "${context}: PERMISSIONS ${_permission} is impossible for AUv3: ${_why}")
            endif()
        endforeach()
    endforeach()
    set(PULP_${target}_PERMISSIONS "${_declared}" CACHE INTERNAL "")

    # AU v2: `auto` changes the plist only when a declared permission has a v2
    # key. This mapping is provisional until it is measured in a host.
    set(_resource_keys "")
    foreach(_permission IN LISTS _declared)
        _pulp_permissions_get(_key "${_permission}" au resource_usage)
        if(_key)
            list(APPEND _resource_keys "${_key}")
        endif()
    endforeach()
    list(REMOVE_DUPLICATES _resource_keys)
    set(_mode "${au_declaration}")
    if(_mode STREQUAL "" OR _mode STREQUAL "auto")
        if(_resource_keys)
            set(_mode resource-usage)
        else()
            set(_mode safe)
        endif()
    elseif(_mode STREQUAL "resource-usage" AND NOT _resource_keys)
        message(FATAL_ERROR
            "${context}: AU_SANDBOX_DECLARATION resource-usage needs a permission "
            "that AU v2 can declare")
    endif()
    set(PULP_${target}_AU_SANDBOX_DECLARATION "${_mode}" CACHE INTERNAL "")
    set(PULP_${target}_AU_RESOURCE_KEYS "${_resource_keys}" CACHE INTERNAL "")

    if(NOT _declared)
        return()
    endif()
    string(REPLACE ";" ", " _text "${_declared}")
    set(_host_formats "")
    foreach(_format VST3 CLAP LV2 AAX)
        if(_format IN_LIST formats)
            list(APPEND _host_formats ${_format})
        endif()
    endforeach()
    if(_host_formats)
        string(REPLACE ";" ", " _host_text "${_host_formats}")
        message(STATUS
            "${context}: ${_host_text} run with the host's rights; nothing is "
            "written for ${_text}")
    endif()
    if("AU" IN_LIST formats)
        set(_host_only "")
        foreach(_permission IN LISTS _declared)
            _pulp_permissions_get(_key "${_permission}" au resource_usage)
            if(NOT _key)
                list(APPEND _host_only ${_permission})
            endif()
        endforeach()
        if(_host_only)
            string(REPLACE ";" ", " _host_only_text "${_host_only}")
            message(STATUS
                "${context}: AU v2 cannot declare ${_host_only_text}; the host decides")
        endif()
        if(_mode STREQUAL "resource-usage")
            message(STATUS
                "${context}: AU v2 declares resourceUsage (provisional: not yet "
                "measured in a host)")
        endif()
    endif()
endfunction()

# Write `text` with `anchor` replaced to a per-target template. An anchor that
# is not found stops configure, so a declaration can never be dropped silently.
function(_pulp_permissions_patch text_var anchor replacement)
    string(FIND "${${text_var}}" "${anchor}" _at)
    if(_at LESS 0)
        message(FATAL_ERROR
            "Pulp: a plist template no longer contains '${anchor}', so the "
            "declared permissions cannot be written")
    endif()
    string(REPLACE "${anchor}" "${replacement}" _patched "${${text_var}}")
    set(${text_var} "${_patched}" PARENT_SCOPE)
endfunction()

# The template to configure for `kind`. Returns `template` itself when the
# declaration changes nothing, so default output cannot differ.
#   kind: au | auv3-entitlements | auv3-info | ios-info | ios-host-info
function(_pulp_permissions_template target kind template out)
    set(${out} "${template}" PARENT_SCOPE)
    set(_permissions "${PULP_${target}_PERMISSIONS}")
    set(_mode "${PULP_${target}_AU_SANDBOX_DECLARATION}")
    if(kind STREQUAL "au")
        if(NOT _mode OR _mode STREQUAL "safe")
            return()
        endif()
    elseif(NOT _permissions)
        return()
    endif()

    # configure_file will see our generated copy, so track its source here.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${template}")
    file(READ "${template}" _text)
    set(_original "${_text}")
    if(kind STREQUAL "au")
        set(_usage "")
        if(_mode STREQUAL "resource-usage")
            set(_usage "            <key>resourceUsage</key>\n            <dict>\n")
            foreach(_key IN LISTS PULP_${target}_AU_RESOURCE_KEYS)
                string(APPEND _usage
                    "                <key>${_key}</key>\n                <true/>\n")
            endforeach()
            string(APPEND _usage "            </dict>\n")
        endif()
        _pulp_permissions_patch(_text
            "            <key>sandboxSafe</key>\n            <true/>\n" "${_usage}")
    elseif(kind STREQUAL "auv3-entitlements")
        _pulp_permissions_entitlements(${target} auv3_macos _keys)
        set(_xml "")
        foreach(_key IN LISTS _keys)
            string(APPEND _xml "    <key>${_key}</key>\n    <true/>\n")
        endforeach()
        if(_xml)
            _pulp_permissions_patch(_text "</dict>\n</plist>" "${_xml}</dict>\n</plist>")
        endif()
    elseif(kind STREQUAL "auv3-info" OR kind STREQUAL "ios-info")
        if(kind STREQUAL "ios-info")
            set(_platform auv3_ios)
        else()
            set(_platform auv3_macos)
        endif()
        _pulp_permissions_usage_entries(${target} ${_platform} "    " _xml)
        if(_xml)
            _pulp_permissions_patch(_text
                "    <key>NSExtension</key>\n" "${_xml}    <key>NSExtension</key>\n")
        endif()
    elseif(kind STREQUAL "ios-host-info")
        # The host app template already states a microphone sentence; a declared
        # one replaces it rather than adding a second key.
        if("microphone" IN_LIST _permissions)
            _pulp_permissions_escape(_mic "${PULP_${target}_MICROPHONE_USAGE}")
            _pulp_permissions_patch(_text
                "<string>@PLUGIN_NAME@ uses the microphone to feed audio through the loaded Audio Unit.</string>"
                "<string>${_mic}</string>")
        endif()
        if("local-network" IN_LIST _permissions)
            _pulp_permissions_escape(_lan "${PULP_${target}_LOCAL_NETWORK_USAGE}")
            _pulp_permissions_patch(_text "</dict>\n</plist>"
                "    <key>NSLocalNetworkUsageDescription</key>\n    <string>${_lan}</string>\n</dict>\n</plist>")
        endif()
    else()
        message(FATAL_ERROR "Pulp: unknown permission template kind '${kind}'")
    endif()

    if(_text STREQUAL _original)
        return()
    endif()
    set(_patched "${CMAKE_BINARY_DIR}/pulp-permissions/templates/${target}-${kind}.in")
    set(_previous "")
    if(EXISTS "${_patched}")
        file(READ "${_patched}" _previous)
    endif()
    if(NOT _previous STREQUAL _text)
        file(WRITE "${_patched}" "${_text}")
    endif()
    set(${out} "${_patched}" PARENT_SCOPE)
endfunction()

# Keys the hardened runtime needs to run the app at all. They follow the JS
# engine, not a declared permission, and are listed apart from them.
function(_pulp_permissions_runtime_entitlements out)
    set(_keys "")
    if(COMMAND pulp_js_engine_needs_jit)
        pulp_js_engine_needs_jit("${PULP_JS_ENGINE}" _needs_jit)
        if(_needs_jit)
            list(APPEND _keys com.apple.security.cs.allow-jit)
        endif()
    endif()
    set(${out} "${_keys}" PARENT_SCOPE)
endfunction()

# Standalone macOS app: a per-target entitlements file and the usage sentences.
# The app is not sandboxed by this; the file states only what was declared.
function(_pulp_permissions_standalone target)
    set(_out "${CMAKE_BINARY_DIR}/Standalone/${target}.entitlements")
    if(NOT PULP_${target}_PERMISSIONS)
        file(REMOVE "${_out}")
        return()
    endif()
    _pulp_permissions_entitlements(${target} standalone_macos _keys)
    if(NOT "com.apple.security.device.audio-input" IN_LIST _keys)
        message(STATUS
            "pulp_add_plugin(${target}): the standalone entitlements file has no "
            "audio input. Declare PERMISSIONS microphone if it records from one. "
            "pulp ship does not sign with this file yet.")
    endif()
    _pulp_permissions_runtime_entitlements(_runtime)
    set(_xml "")
    foreach(_key IN LISTS _runtime _keys)
        string(APPEND _xml "    <key>${_key}</key>\n    <true/>\n")
    endforeach()
    file(CONFIGURE OUTPUT "${_out}" CONTENT
"<?xml version=\"1.0\" encoding=\"UTF-8\"?>
<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">
<plist version=\"1.0\">
<dict>
${_xml}</dict>
</plist>
" @ONLY)
    _pulp_permissions_usage_entries(${target} standalone_macos "\t" _usage)
    if(_usage)
        set_target_properties(${target}_Standalone PROPERTIES
            PULP_PERMISSION_PLIST_XML "${_usage}")
        # Deferred so it edits whatever Info.plist template the project settled
        # on, including one set by pulp_app_document_types().
        cmake_language(EVAL CODE
            "cmake_language(DEFER DIRECTORY [[${CMAKE_SOURCE_DIR}]] CALL _pulp_permissions_finalize_plist [[${target}_Standalone]])")
    endif()
endfunction()

function(_pulp_permissions_finalize_plist target)
    get_target_property(_template ${target} MACOSX_BUNDLE_INFO_PLIST)
    if(NOT _template)
        set(_template "${CMAKE_ROOT}/Modules/MacOSXBundleInfo.plist.in")
    endif()
    # A project's own template: editing it must configure again, or the copy
    # made here would keep shipping the old text.
    set_property(DIRECTORY "${CMAKE_SOURCE_DIR}" APPEND PROPERTY
        CMAKE_CONFIGURE_DEPENDS "${_template}")
    file(READ "${_template}" _text)
    get_target_property(_keys ${target} PULP_PERMISSION_PLIST_XML)
    string(REGEX MATCHALL "<key>NS[A-Za-z]+UsageDescription</key>" _adding "${_keys}")
    foreach(_key IN LISTS _adding)
        string(FIND "${_text}" "${_key}" _at)
        if(_at GREATER_EQUAL 0)
            message(FATAL_ERROR
                "Pulp: ${target}'s Info.plist already states ${_key}; state it "
                "in PERMISSIONS or in that file, not both")
        endif()
    endforeach()
    string(FIND "${_text}" "</dict>" _close REVERSE)
    if(_close LESS 0)
        message(FATAL_ERROR "Pulp: no </dict> in ${_template}")
    endif()
    string(SUBSTRING "${_text}" 0 ${_close} _head)
    string(SUBSTRING "${_text}" ${_close} -1 _tail)
    set(_out "${CMAKE_BINARY_DIR}/pulp-permissions/templates/${target}-Info.plist.in")
    file(WRITE "${_out}" "${_head}${_keys}${_tail}")
    set_target_properties(${target} PROPERTIES MACOSX_BUNDLE_INFO_PLIST "${_out}")
endfunction()

function(_pulp_permissions_json_array out)
    set(_items "")
    foreach(_item IN LISTS ARGN)
        list(APPEND _items "\"${_item}\"")
    endforeach()
    list(JOIN _items ", " _joined)
    set(${out} "[${_joined}]" PARENT_SCOPE)
endfunction()

# The usage-description keys the declared permissions write on one platform.
function(_pulp_permissions_usage_keys target platform out)
    set(_keys "")
    foreach(_permission IN LISTS PULP_${target}_PERMISSIONS)
        _pulp_permissions_get(_key "${_permission}" ${platform} usage_key)
        if(_key)
            list(APPEND _keys "${_key}")
        endif()
    endforeach()
    set(${out} "${_keys}" PARENT_SCOPE)
endfunction()

# Record what each bundle should declare, so a later check can compare it with
# what was built and signed. A bundle is found by its identifier, because the
# target name and the product name can differ. Written only for a target that
# declares something.
function(_pulp_permissions_manifest target bundle_id formats)
    set(_out "${CMAKE_BINARY_DIR}/pulp-permissions/${target}.json")
    if(NOT PULP_${target}_PERMISSIONS)
        file(REMOVE "${_out}")
        return()
    endif()
    _pulp_permissions_json_array(_permissions ${PULP_${target}_PERMISSIONS})
    set(_bundles "")
    if("AU" IN_LIST formats AND APPLE AND NOT PULP_IOS)
        set(_mode "${PULP_${target}_AU_SANDBOX_DECLARATION}")
        set(_keys "")
        if(_mode STREQUAL "resource-usage")
            set(_keys ${PULP_${target}_AU_RESOURCE_KEYS})
        endif()
        _pulp_permissions_json_array(_keys ${_keys})
        list(APPEND _bundles
            "\"au\": {\"bundle_identifier\": \"${bundle_id}.au\", \"sandbox_declaration\": \"${_mode}\", \"resource_usage\": ${_keys}}")
    endif()
    if("AUv3" IN_LIST formats AND (APPLE OR PULP_IOS))
        if(PULP_IOS)
            set(_platform auv3_ios)
            set(_suffix appex)
        else()
            set(_platform auv3_macos)
            set(_suffix auv3)
        endif()
        _pulp_permissions_entitlements(${target} ${_platform} _entitlements)
        _pulp_permissions_json_array(_entitlements ${_entitlements})
        _pulp_permissions_usage_keys(${target} ${_platform} _usage)
        _pulp_permissions_json_array(_usage ${_usage})
        list(APPEND _bundles
            "\"${_platform}\": {\"bundle_identifier\": \"${bundle_id}.${_suffix}\", \"entitlements\": ${_entitlements}, \"usage_keys\": ${_usage}}")
    endif()
    if("Standalone" IN_LIST formats AND APPLE AND NOT PULP_IOS)
        _pulp_permissions_entitlements(${target} standalone_macos _entitlements)
        _pulp_permissions_json_array(_entitlements ${_entitlements})
        _pulp_permissions_usage_keys(${target} standalone_macos _usage)
        _pulp_permissions_json_array(_usage ${_usage})
        _pulp_permissions_runtime_entitlements(_runtime)
        _pulp_permissions_json_array(_runtime ${_runtime})
        list(APPEND _bundles
            "\"standalone_macos\": {\"bundle_identifier\": \"${bundle_id}\", \"entitlements\": ${_entitlements}, \"runtime_entitlements\": ${_runtime}, \"usage_keys\": ${_usage}}")
    endif()
    list(JOIN _bundles ",\n    " _bundles_text)
    file(CONFIGURE OUTPUT "${_out}" CONTENT
"{
  \"schema\": \"pulp.plugin-permissions-declared/1\",
  \"target\": \"${target}\",
  \"bundle_identifier\": \"${bundle_id}\",
  \"permissions\": ${_permissions},
  \"bundles\": {
    ${_bundles_text}
  }
}
" @ONLY)
endfunction()
