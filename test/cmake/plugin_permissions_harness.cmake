#[[
Configure-only harness for the plug-in permission tests. It drives the real
pulp_add_plugin(), pulp_add_ios_auv3() and pulp_add_ios_host_app() against
stand-in SDK targets, so the generated plists and entitlements come from the
production code path. Nothing is built.

Requires PULP_SOURCE_DIR and FIXTURE_DIR.
]]

if(NOT DEFINED PULP_SOURCE_DIR OR NOT DEFINED FIXTURE_DIR)
    message(FATAL_ERROR "PULP_SOURCE_DIR and FIXTURE_DIR are required")
endif()

# Files each case renders from a Pulp template, relative to its build directory.
set(_PERM_MACOS_FILES
    FixtureFx_Info.plist.au
    AUv3/FixtureFx_AUv3-Info.plist
    AUv3/FixtureFx_AUv3.entitlements
    AUv3/FixtureFx_AUv3Host-Info.plist
    AUv3/FixtureFx_AUv3Host.entitlements)
set(_PERM_IOS_FILES
    AUv3/Ext.appex/Info.plist
    AUv3/Ext.entitlements
    AUv3/ExtHost-Info.plist
    AUv3/ExtHost.entitlements)

# Configure one fixture. `platform` is macos or ios; `plugin_args` is appended
# to the plug-in declaration. Sets <out>_RESULT, <out>_LOG and <out>_BUILD.
function(_perm_configure name platform plugin_args out)
    set(dir "${FIXTURE_DIR}/${name}")
    # _PERM_KEEP_BUILD reconfigures the same build directory.
    if(NOT _PERM_KEEP_BUILD)
        file(REMOVE_RECURSE "${dir}")
    endif()
    file(MAKE_DIRECTORY "${dir}/src")
    file(WRITE "${dir}/src/main.cpp" "int main() { return 0; }\n")
    if(_PERM_AU_PLIST)
        file(WRITE "${dir}/src/Info.plist.au" "${_PERM_AU_PLIST}")
    endif()

    set(head [=[
cmake_minimum_required(VERSION 3.24)
project(PluginPermissionsFixture LANGUAGES C CXX OBJC OBJCXX)
foreach(t format format-core view standalone standalone-contract ausdk)
    add_library(pulp-fixture-${t} INTERFACE)
    add_library(Pulp::${t} ALIAS pulp-fixture-${t})
endforeach()
set(PULP_HAS_AUSDK TRUE)
set(_PULP_FORMAT_SOURCE_DIR "@SOURCE@/core/format/src")
function(pulp_stage_runtime_dependencies)
endfunction()
function(pulp_assert_runtime_dependencies_staged)
endfunction()
]=])
    string(REPLACE "@SOURCE@" "${PULP_SOURCE_DIR}" head "${head}")

    if(platform STREQUAL "ios")
        set(body "set(PULP_IOS TRUE)
set(CMAKE_MACOSX_BUNDLE ON)
include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpUtils.cmake\")
pulp_add_ios_auv3(NAME Ext BUNDLE_ID com.pulp.test.ext.plugin MANUFACTURER Pulp
    MANUFACTURER_CODE Pulp SUBTYPE_CODE Fxtr VERSION 1.0.0 ${plugin_args})
pulp_add_ios_host_app(ExtHost AUV3_EXTENSION Ext_AUv3
    BUNDLE_ID com.pulp.test.ext SOURCES main.cpp)
")
    else()
        set(body "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpUtils.cmake\")
pulp_add_plugin(FixtureFx FORMATS AU AUv3 Standalone NO_EDITOR PLUGIN_NAME FixtureFx
    BUNDLE_ID com.pulp.test.fixturefx MANUFACTURER Pulp PLUGIN_CODE Fxtr
    MANUFACTURER_CODE Pulp PROCESSOR_FACTORY fixture::make ${plugin_args})
get_target_property(standalone_plist FixtureFx_Standalone MACOSX_BUNDLE_INFO_PLIST)
message(STATUS \"STANDALONE-PLIST=\${standalone_plist}\")
")
    endif()
    file(WRITE "${dir}/src/CMakeLists.txt" "${head}${body}")

    execute_process(
        COMMAND "${CMAKE_COMMAND}" -S "${dir}/src" -B "${dir}/build"
                -DCMAKE_OSX_DEPLOYMENT_TARGET=13.0 ${ARGN}
        RESULT_VARIABLE result OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr)
    set(${out}_RESULT "${result}" PARENT_SCOPE)
    set(${out}_LOG "${stdout}${stderr}" PARENT_SCOPE)
    set(${out}_BUILD "${dir}/build" PARENT_SCOPE)
endfunction()
