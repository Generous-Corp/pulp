cmake_minimum_required(VERSION 3.24)

# A bundle that contains another image must carry that image's third-party
# notices. The macOS AUv3 extension is a stub over an embedded framework, and
# the AUv3 container apps on macOS and iOS link no plug-in code at all, so a
# plain link closure finds nothing for them.
#
# Runs with the source tree's closure walk and with the installed SDK's, then
# builds the macOS app to check the files in the bundles. Apple hosts only.
if(NOT DEFINED PULP_SOURCE_DIR OR NOT DEFINED FIXTURE_DIR)
    message(FATAL_ERROR "PULP_SOURCE_DIR and FIXTURE_DIR are required")
endif()
file(REMOVE_RECURSE "${FIXTURE_DIR}")
set(_source "${FIXTURE_DIR}/source")
file(MAKE_DIRECTORY "${_source}")
file(WRITE "${_source}/main.cpp" "int main() { return 0; }\n")
file(WRITE "${_source}/license.txt" "Fixture license text\n")
file(WRITE "${_source}/notices.json" [=[
{"schema": "pulp.notices.v1", "sdk": "Fixture", "sdk_version": "1", "namespaces": [],
 "entries": [
  {"name": "Private Renderer", "version": "1", "license": "MIT", "license_text": "license.txt",
   "required_by": ["fixture-renderer"]},
  {"name": "Host Library", "version": "1", "license": "MIT", "license_text": "license.txt",
   "required_by": ["fixture-host-library"]},
  {"name": "Unlinked", "version": "1", "license": "MIT", "license_text": "license.txt",
   "required_by": ["fixture-unlinked"]}]}
]=])
file(WRITE "${_source}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.24)
project(NoticesEmbedded LANGUAGES CXX OBJCXX)
set(_cmake "${PULP_SOURCE_DIR}/tools/cmake")
if(SOURCE_CLOSURE)
    include("${_cmake}/PulpLinkFloor.cmake")
endif()
include("${_cmake}/PulpControlShipping.cmake")
include("${_cmake}/PulpAuv3.cmake")
include("${_cmake}/PulpIosHostApp.cmake")
set(_PULP_AUV3_TEMPLATE_DIR "${PULP_SOURCE_DIR}/tools/templates/auv3")
set(_PULP_IOS_AUV3_TEMPLATE_DIR "${PULP_SOURCE_DIR}/templates/ios-auv3")
pulp_add_notice_manifest("${CMAKE_CURRENT_SOURCE_DIR}/notices.json")
foreach(_library renderer host-library unlinked)
    add_library(fixture-${_library} INTERFACE)
endforeach()

# macOS: the framework links the plug-in's code PRIVATE, the extension links
# the framework, and the app only embeds both. The app is Pulp's own helper.
_pulp_cache_control_declarations(Gain production-stripped "" FALSE)
_pulp_configure_control_shipping(Gain com.pulp.test.gain Gain)
add_library(Gain_AUv3Framework SHARED main.cpp)
target_link_libraries(Gain_AUv3Framework PRIVATE fixture-renderer)
add_executable(Gain_AUv3 main.cpp)
target_link_libraries(Gain_AUv3 PRIVATE Gain_AUv3Framework)
set_target_properties(Gain_AUv3Framework PROPERTIES
    FRAMEWORK TRUE OUTPUT_NAME GainAUv3Framework)
set_target_properties(Gain_AUv3 PROPERTIES
    MACOSX_BUNDLE TRUE BUNDLE_EXTENSION appex OUTPUT_NAME Gain)
_pulp_add_auv3_macos_host(Gain Gain com.pulp.test.gain 1.0.0)
_pulp_attach_third_party_notices(Gain "Gain")

# iOS: both public helpers, with the extension's heavyweight target stubbed.
set(PULP_IOS TRUE)
add_library(pulp-format-fixture INTERFACE)
target_link_libraries(pulp-format-fixture INTERFACE fixture-renderer)
set(_PULP_FORMAT_TARGET pulp-format-fixture)
function(_pulp_metadata_require_fourcc)
endfunction()
function(_pulp_add_auv3 target)
    add_executable(${target}_AUv3 main.cpp)
    set_target_properties(${target}_AUv3 PROPERTIES
        MACOSX_BUNDLE TRUE BUNDLE_EXTENSION appex
        PULP_AUV3_PLUGIN_NAME Pad PULP_AUV3_MANUFACTURER_NAME Pulp
        PULP_AUV3_MANUFACTURER_CODE Pulp PULP_AUV3_SUBTYPE_CODE Fxtr
        PULP_AUV3_AU_TYPE aufx PULP_AUV3_VERSION_INT 65536
        PULP_AUV3_BUNDLE_ID com.pulp.test.pad.extension)
endfunction()
pulp_add_ios_auv3(NAME Pad BUNDLE_ID com.pulp.test.pad.extension MANUFACTURER Pulp
    MANUFACTURER_CODE Pulp SUBTYPE_CODE Fxtr VERSION 1.0.0)
pulp_add_ios_host_app(PadApp AUV3_EXTENSION Pad_AUv3 BUNDLE_ID com.pulp.test.pad
    NAME "Pad App" SOURCES main.cpp)
target_link_libraries(PadApp PRIVATE fixture-host-library)
]=])

function(_expect build target)
    file(READ "${build}/pulp-notices/${target}/ThirdPartyNotices.json" _doc)
    string(JSON _count LENGTH "${_doc}" notices)
    set(_names "")
    if(_count GREATER 0)
        math(EXPR _last "${_count} - 1")
        foreach(_i RANGE ${_last})
            string(JSON _name GET "${_doc}" notices ${_i} name)
            list(APPEND _names "${_name}")
        endforeach()
    endif()
    list(SORT _names)
    if(NOT _names STREQUAL "${ARGN}")
        message(FATAL_ERROR "${build}: ${target} names [${_names}], expected [${ARGN}]")
    endif()
    file(READ "${build}/pulp-notices/${target}/ThirdPartyNotices.report.json" _report)
    string(JSON _count LENGTH "${_report}" unattributed_targets)
    if(_count GREATER 0)
        message(FATAL_ERROR "${target}: the report lists the product's own targets: ${_report}")
    endif()
endfunction()

foreach(_mode ON OFF)
    set(_build "${FIXTURE_DIR}/build-${_mode}")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -S "${_source}" -B "${_build}"
            "-DPULP_SOURCE_DIR=${PULP_SOURCE_DIR}" -DSOURCE_CLOSURE=${_mode}
        RESULT_VARIABLE _result OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _result EQUAL 0)
        message(FATAL_ERROR "SOURCE_CLOSURE=${_mode} failed to configure:\n${_out}${_err}")
    endif()
    _expect("${_build}" Gain_AUv3 "Private Renderer")
    _expect("${_build}" Gain_AUv3Host "Private Renderer")
    _expect("${_build}" Pad_AUv3 "Private Renderer")
    _expect("${_build}" PadApp "Host Library" "Private Renderer")
endforeach()

execute_process(
    COMMAND "${CMAKE_COMMAND}" --build "${FIXTURE_DIR}/build-OFF" --target Gain_AUv3Host
    RESULT_VARIABLE _result OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _result EQUAL 0)
    message(FATAL_ERROR "the container app failed to build:\n${_out}${_err}")
endif()
set(_app "${FIXTURE_DIR}/build-OFF/AUv3/Gain.app/Contents")
foreach(_resources "${_app}/Resources" "${_app}/PlugIns/Gain.appex/Contents/Resources")
    foreach(_ext json txt)
        set(_file "${_resources}/ThirdPartyNotices.${_ext}")
        if(NOT EXISTS "${_file}")
            message(FATAL_ERROR "missing from the bundle: ${_file}")
        endif()
        file(READ "${_file}" _content)
        if(NOT _content MATCHES "Private Renderer" OR NOT _content MATCHES "Fixture license text")
            message(FATAL_ERROR "${_file} lacks the framework's notice:\n${_content}")
        endif()
    endforeach()
endforeach()
