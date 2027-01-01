# Exercise the shared template helper with only declared consumers, so no
# default consumer's configure_file dependency can hide a missing dependency.
set(_incremental "${FIXTURE_DIR}/incremental")
file(REMOVE_RECURSE "${_incremental}")
file(MAKE_DIRECTORY "${_incremental}/src")
set(_kinds au auv3-entitlements auv3-info ios-info ios-host-info)
set(_templates
    tools/cmake/PulpInfoPlist.au.in
    tools/templates/auv3/Appex-Entitlements.plist.template
    tools/templates/auv3/Info.plist.template
    templates/ios-auv3/Info.plist.in
    templates/ios-auv3/HostApp/Info.plist.in)
set(_revoked "    <key>com.apple.security.network.server</key>\n    <true/>\n")
foreach(_kind _template IN ZIP_LISTS _kinds _templates)
    file(READ "${PULP_SOURCE_DIR}/${_template}" _text)
    if(_kind STREQUAL "auv3-entitlements")
        string(REPLACE "</dict>\n</plist>" "${_revoked}</dict>\n</plist>" _text "${_text}")
    endif()
    file(WRITE "${_incremental}/src/${_kind}.in" "${_text}\n<!-- before-edit -->\n")
endforeach()

set(_project [=[
cmake_minimum_required(VERSION 3.24)
project(PermissionTemplateDependencies LANGUAGES NONE)
include("@PULP_SOURCE_DIR@/tools/cmake/PulpPermissions.cmake")
_pulp_permissions_declare(Fixture fixture "AU;AUv3"
    "network-client;microphone;local-network" Record Discover auto)
foreach(kind au auv3-entitlements auv3-info ios-info ios-host-info)
    _pulp_permissions_template(Fixture "${kind}" "${CMAKE_CURRENT_SOURCE_DIR}/${kind}.in" input)
    configure_file("${input}" "${CMAKE_CURRENT_BINARY_DIR}/${kind}.plist" @ONLY)
endforeach()
add_custom_target(permission-templates)
]=])
string(CONFIGURE "${_project}" _project @ONLY)
file(WRITE "${_incremental}/src/CMakeLists.txt" "${_project}")
execute_process(COMMAND "${CMAKE_COMMAND}" -G Ninja
    -S "${_incremental}/src" -B "${_incremental}/build" -DCMAKE_BUILD_TYPE=Release
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "incremental fixture configure failed: ${_out}${_err}")
endif()
foreach(_kind IN LISTS _kinds)
    file(READ "${_incremental}/build/${_kind}.plist" _text)
    if(NOT _text MATCHES "before-edit")
        message(FATAL_ERROR "${_kind}: initial template was not rendered")
    endif()
    if(_kind STREQUAL "auv3-entitlements" AND NOT _text MATCHES "com.apple.security.network.server")
        message(FATAL_ERROR "initial entitlement fixture is missing its revocable grant")
    endif()
endforeach()

# Ensure a strictly newer mtime even on filesystems with coarse timestamps.
execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 1)
foreach(_kind IN LISTS _kinds)
    file(READ "${_incremental}/src/${_kind}.in" _text)
    string(REPLACE "before-edit" "after-edit" _text "${_text}")
    if(_kind STREQUAL "auv3-entitlements")
        string(REPLACE "${_revoked}" "" _text "${_text}")
    endif()
    file(WRITE "${_incremental}/src/${_kind}.in" "${_text}")
endforeach()
# Build only: an explicit configure here would mask the missing dependency.
execute_process(COMMAND "${PULP_SOURCE_DIR}/tools/ci/governed-build.sh"
    "${CMAKE_COMMAND}" --build "${_incremental}/build" --target permission-templates
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "incremental fixture build failed: ${_out}${_err}")
endif()
foreach(_kind IN LISTS _kinds)
    file(READ "${_incremental}/build/${_kind}.plist" _text)
    if(NOT _text MATCHES "after-edit" OR _text MATCHES "before-edit")
        message(FATAL_ERROR "${_kind}: editing the original template did not regenerate its output")
    endif()
    if(_kind STREQUAL "auv3-entitlements" AND _text MATCHES "com.apple.security.network.server")
        message(FATAL_ERROR "the revoked template entitlement survived the incremental build")
    endif()
endforeach()
