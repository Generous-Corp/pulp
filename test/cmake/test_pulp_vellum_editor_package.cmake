if(NOT DEFINED PULP_SOURCE_DIR OR NOT DEFINED FIXTURE_DIR)
    message(FATAL_ERROR "PULP_SOURCE_DIR and FIXTURE_DIR are required")
endif()
file(MAKE_DIRECTORY "${FIXTURE_DIR}/src")
file(WRITE "${FIXTURE_DIR}/src/root.hpp" [=[
#pragma once
namespace pulp::format { class EditorFactory; }
namespace test { struct RootView {}; }
namespace pulp::vellum { template <typename T> pulp::format::EditorFactory* editor_factory(); }
]=])
file(WRITE "${FIXTURE_DIR}/src/module.cpp" "int vellum_package_fixture_module() { return 0; }\n")
file(WRITE "${FIXTURE_DIR}/src/CMakeLists.txt" "cmake_minimum_required(VERSION 3.24)\nproject(VellumPackage CXX)\n"
    "add_library(pulp-vellum INTERFACE)\nadd_library(pulp::vellum ALIAS pulp-vellum)\n"
    "add_library(Pulp::vellum ALIAS pulp-vellum)\n"
    "add_library(vellum-dylib SHARED IMPORTED)\n"
    "set_target_properties(vellum-dylib PROPERTIES IMPORTED_LOCATION \"${FIXTURE_DIR}/libvellum-fixture.dylib\")\n"
    "add_library(vellum-static STATIC IMPORTED)\n"
    "set_target_properties(vellum-static PROPERTIES IMPORTED_LOCATION \"${FIXTURE_DIR}/libvellum-fixture.a\" "
    "INTERFACE_LINK_LIBRARIES \"\$<LINK_ONLY:vellum-dylib>\")\n"
    "add_library(vellum-view INTERFACE)\nadd_library(Vellum::MirrorView_core ALIAS vellum-view)\n"
    "target_link_libraries(vellum-view INTERFACE vellum-static)\n"
    "include(\"${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumEditorPackage.cmake\")\n"
    "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpEditorPackage.cmake\")\n"
    "pulp_add_vellum_editor_package(pulp::vellum-editor VIEW_HEADER root.hpp VIEW_TYPE test::RootView)\n"
    "get_target_property(F pulp::vellum-editor PULP_EDITOR_FACTORY_FUNCTION)\n"
    "get_target_property(H pulp::vellum-editor PULP_EDITOR_FACTORY_HEADER)\n"
    "if(NOT F STREQUAL \"pulp::vellum::generated::pulp_vellum_editor\")\n message(FATAL_ERROR \"wrong factory: \${F}\")\nendif()\n"
    "if(NOT H)\n message(FATAL_ERROR \"missing generated header\")\nendif()\n"
    "add_library(plugin INTERFACE)\ntarget_link_libraries(plugin INTERFACE pulp::vellum-editor)\n"
    "_pulp_resolve_ui_package(Plugin pulp::vellum-editor PF PH)\n"
    "if(NOT PF OR NOT PH)\n message(FATAL_ERROR \"UI package did not resolve\")\nendif()\n"
    # The package names the shared libraries in its link closure, reached
    # through a static library's LINK_ONLY edge, and nothing static.
    "get_target_property(R pulp::vellum-editor PULP_EDITOR_RUNTIME_LIBRARIES)\n"
    "if(NOT R STREQUAL \"vellum-dylib\")\n message(FATAL_ERROR \"runtime libraries: \${R}\")\nendif()\n"
    # A plug-in module stages them and finds them through @loader_path only.
    "add_library(Plugin_CLAP MODULE module.cpp)\n"
    "set(PULP_Plugin_UI_PACKAGE pulp::vellum-editor)\n"
    "_pulp_stage_ui_package_runtime(Plugin Plugin_CLAP)\n"
    "get_target_property(B Plugin_CLAP BUILD_WITH_INSTALL_RPATH)\n"
    "get_target_property(P Plugin_CLAP INSTALL_RPATH)\n"
    "get_target_property(S Plugin_CLAP PULP_UI_PACKAGE_RUNTIME_LIBRARIES)\n"
    "if(APPLE)\n set(O @loader_path)\nelse()\n set(O \"\$ORIGIN\")\nendif()\n"
    "if(NOT B OR NOT P STREQUAL O OR NOT S STREQUAL \"vellum-dylib\")\n"
    " message(FATAL_ERROR \"module staging: rpath-from-install=\${B} rpath=\${P} staged=\${S}\")\nendif()\n"
    "add_library(Plain_CLAP MODULE module.cpp)\n"
    "_pulp_stage_ui_package_runtime(Plain Plain_CLAP)\n"
    "get_target_property(B Plain_CLAP BUILD_WITH_INSTALL_RPATH)\n"
    "if(B)\n message(FATAL_ERROR \"a plug-in without a UI package was restaged\")\nendif()\n")
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${FIXTURE_DIR}/src" -B "${FIXTURE_DIR}/build"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "Vellum editor package configure failed:\n${output}${error}")
endif()
message(STATUS "Vellum editor package configure passed, and its runtime libraries stage beside a module")

# Without Vellum's view layer, the helper must stop
# with a clear message instead of a generate-time missing-target error.
file(MAKE_DIRECTORY "${FIXTURE_DIR}/noview")
file(WRITE "${FIXTURE_DIR}/noview/CMakeLists.txt" "cmake_minimum_required(VERSION 3.24)\nproject(VellumNoView CXX)\n"
    "add_library(pulp-vellum INTERFACE)\nadd_library(pulp::vellum ALIAS pulp-vellum)\n"
    "include(\"${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumEditorPackage.cmake\")\n"
    "pulp_add_vellum_editor_package(pulp::vellum-editor VIEW_HEADER root.hpp VIEW_TYPE test::RootView)\n")
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${FIXTURE_DIR}/noview" -B "${FIXTURE_DIR}/noview-build"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(result EQUAL 0)
    message(FATAL_ERROR "Vellum editor package configured without Vellum::MirrorView_core")
endif()
string(REGEX REPLACE "[ \t\r\n]+" " " error_flat "${error}")
if(NOT error_flat MATCHES "needs Vellum::MirrorView_core")
    message(FATAL_ERROR "missing-view error was not the helper's message:\n${output}${error}")
endif()
message(STATUS "Vellum editor package refuses an SDK without the view layer")

# Installed SDK: find_package(Pulp) has already imported Pulp::vellum from
# PulpTargets.cmake. The helper gives it the in-tree spelling and links it.
file(MAKE_DIRECTORY "${FIXTURE_DIR}/installed-consumer")
file(WRITE "${FIXTURE_DIR}/installed-consumer/CMakeLists.txt" "cmake_minimum_required(VERSION 3.24)\nproject(VellumInstalled CXX)\n"
    "add_library(Pulp::vellum INTERFACE IMPORTED)\n"
    "add_library(Vellum::MirrorView_core INTERFACE IMPORTED)\n"
    "include(\"${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumEditorPackage.cmake\")\n"
    "get_target_property(A pulp::vellum ALIASED_TARGET)\n"
    "if(NOT A STREQUAL \"Pulp::vellum\")\n message(FATAL_ERROR \"pulp::vellum aliases \${A}\")\nendif()\n"
    "pulp_add_vellum_editor_package(InstalledEditor VIEW_HEADER root.hpp VIEW_TYPE test::RootView)\n"
    "get_target_property(L InstalledEditor INTERFACE_LINK_LIBRARIES)\n"
    "if(NOT \"Pulp::vellum\" IN_LIST L OR NOT \"Vellum::MirrorView_core\" IN_LIST L)\n"
    " message(FATAL_ERROR \"the installed editor package links: \${L}\")\nendif()\n")
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${FIXTURE_DIR}/installed-consumer"
    -B "${FIXTURE_DIR}/installed-consumer-build"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "installed-SDK Vellum editor package configure failed:\n${output}${error}")
endif()
message(STATUS "Vellum editor package uses the installed Pulp::vellum")

# An installed SDK that did not build the optional Pulp bridge must fail with
# the same actionable explanation instead of generating an unresolved target.
file(MAKE_DIRECTORY "${FIXTURE_DIR}/nopulp")
file(WRITE "${FIXTURE_DIR}/nopulp/CMakeLists.txt" "cmake_minimum_required(VERSION 3.24)\nproject(VellumNoPulp CXX)\n"
    "add_library(Vellum::MirrorView_core INTERFACE IMPORTED)\n"
    "include(\"${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumEditorPackage.cmake\")\n"
    "pulp_add_vellum_editor_package(pulp::vellum-editor VIEW_HEADER root.hpp VIEW_TYPE test::RootView)\n")
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${FIXTURE_DIR}/nopulp" -B "${FIXTURE_DIR}/nopulp-build"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(result EQUAL 0)
    message(FATAL_ERROR "Vellum editor package configured without pulp-vellum")
endif()
string(REGEX REPLACE "[ \t\r\n]+" " " error_flat "${error}")
if(NOT error_flat MATCHES "optional pulp-vellum integration")
    message(FATAL_ERROR "missing-pulp error was not the helper's message:\n${output}${error}")
endif()
message(STATUS "Vellum editor package refuses an SDK without the Pulp bridge")

# A module's staged UI package libraries reach an assembled bundle folder and
# its build-info record. This fixture builds, so the POST_BUILD copies run.
file(MAKE_DIRECTORY "${FIXTURE_DIR}/bundle")
file(WRITE "${FIXTURE_DIR}/bundle/module.cpp" "int vellum_bundle_fixture_module() { return 0; }\n")
file(WRITE "${FIXTURE_DIR}/libvellum-bundle-fixture.dylib" "fixture\n")
file(WRITE "${FIXTURE_DIR}/bundle/root.hpp" "#pragma once\nnamespace test { struct RootView {}; }\n")
file(WRITE "${FIXTURE_DIR}/bundle/CMakeLists.txt" "cmake_minimum_required(VERSION 3.24)\nproject(VellumBundle CXX)\n"
    "set(PULP_ROOT_DIR \"${PULP_SOURCE_DIR}\")\n"
    "add_library(pulp-vellum INTERFACE)\nadd_library(pulp::vellum ALIAS pulp-vellum)\n"
    "add_library(vellum-dylib SHARED IMPORTED)\n"
    "set_target_properties(vellum-dylib PROPERTIES IMPORTED_LOCATION \"${FIXTURE_DIR}/libvellum-bundle-fixture.dylib\")\n"
    "add_library(vellum-view INTERFACE)\nadd_library(Vellum::MirrorView_core ALIAS vellum-view)\n"
    "target_link_libraries(vellum-view INTERFACE vellum-dylib)\n"
    "include(\"${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumEditorPackage.cmake\")\n"
    "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpEditorPackage.cmake\")\n"
    "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpBuildInfo.cmake\")\n"
    "pulp_add_vellum_editor_package(pulp::vellum-editor VIEW_HEADER root.hpp VIEW_TYPE test::RootView)\n"
    "set(PULP_Plugin_UI_PACKAGE pulp::vellum-editor)\n"
    "add_library(Plugin_CLAP MODULE module.cpp)\n"
    "set_target_properties(Plugin_CLAP PROPERTIES LINKER_LANGUAGE CXX)\n"
    "_pulp_stage_ui_package_runtime(Plugin Plugin_CLAP)\n"
    "_pulp_copy_ui_package_runtime(Plugin_CLAP \"\${CMAKE_BINARY_DIR}/assembled/Contents/arch\")\n"
    "_pulp_attach_build_info(Plugin Plugin_CLAP CLAP Plugin com.example.plugin 1.0.0 Example)\n")
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${FIXTURE_DIR}/bundle" -B "${FIXTURE_DIR}/bundle-build"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "bundle fixture configure failed:\n${output}${error}")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${FIXTURE_DIR}/bundle-build" --target Plugin_CLAP
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "bundle fixture build failed:\n${output}${error}")
endif()
if(NOT EXISTS "${FIXTURE_DIR}/bundle-build/assembled/Contents/arch/libvellum-bundle-fixture.dylib")
    message(FATAL_ERROR "the UI package library was not copied into the assembled bundle")
endif()
file(GLOB_RECURSE _build_info "${FIXTURE_DIR}/bundle-build/*pulp-build-info.json")
if(NOT _build_info)
    message(FATAL_ERROR "the bundle fixture wrote no pulp-build-info.json")
endif()
list(GET _build_info 0 _build_info)
file(READ "${_build_info}" _build_info_text)
if(NOT _build_info_text MATCHES "libvellum-bundle-fixture.dylib")
    message(FATAL_ERROR "build-info does not list the UI package library:\n${_build_info_text}")
endif()
message(STATUS "UI package libraries reach an assembled bundle and its build-info")

# On Windows a Vellum editor also reads ICU's data and Vellum's fonts from beside
# its module, so they travel with the libraries. WIN32 is set by hand: the rule
# is CMake code that runs the same on every host.
file(MAKE_DIRECTORY "${FIXTURE_DIR}/windows-data/fonts/noto")
file(WRITE "${FIXTURE_DIR}/windows-data/icudtl.dat" "icu\n")
file(WRITE "${FIXTURE_DIR}/windows-data/fonts/noto/font.ttf" "font\n")
file(READ "${FIXTURE_DIR}/bundle/CMakeLists.txt" _windows_fixture)
string(REPLACE "project(VellumBundle CXX)\n" "project(VellumBundle CXX)\nset(_host_win32 \"\${WIN32}\")\n\
set_property(GLOBAL PROPERTY VELLUM_PACKAGE_ICU_DATA \"${FIXTURE_DIR}/windows-data/icudtl.dat\")\n\
set_property(GLOBAL PROPERTY VELLUM_PACKAGE_FONTS \"${FIXTURE_DIR}/windows-data/fonts\")\n"
    _windows_fixture "${_windows_fixture}")
string(REPLACE "pulp_add_vellum_editor_package(pulp::vellum-editor VIEW_HEADER root.hpp VIEW_TYPE test::RootView)\n"
    "set(WIN32 \${FIXTURE_WINDOWS})\n\
pulp_add_vellum_editor_package(pulp::vellum-editor VIEW_HEADER root.hpp VIEW_TYPE test::RootView)\nset(WIN32 \"\${_host_win32}\")\n"
    _windows_fixture "${_windows_fixture}")
file(MAKE_DIRECTORY "${FIXTURE_DIR}/windows-bundle")
file(COPY "${FIXTURE_DIR}/bundle/module.cpp" "${FIXTURE_DIR}/bundle/root.hpp" DESTINATION "${FIXTURE_DIR}/windows-bundle")
file(WRITE "${FIXTURE_DIR}/windows-bundle/CMakeLists.txt" "${_windows_fixture}")
foreach(_windows IN ITEMS TRUE FALSE)
    set(_build "${FIXTURE_DIR}/windows-bundle-build-${_windows}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${FIXTURE_DIR}/windows-bundle" -B "${_build}"
            "-DFIXTURE_WINDOWS=${_windows}"
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
    if(result EQUAL 0)
        execute_process(COMMAND "${CMAKE_COMMAND}" --build "${_build}" --target Plugin_CLAP
            RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
    endif()
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "Windows data fixture (${_windows}) failed:\n${output}${error}")
    endif()
    # Beside the module, and in the assembled bundle.
    file(GLOB_RECURSE _icu "${_build}/*icudtl.dat")
    file(GLOB_RECURSE _font "${_build}/*font.ttf")
    list(LENGTH _icu _icu_count)
    list(LENGTH _font _font_count)
    file(GLOB_RECURSE _build_info "${_build}/*pulp-build-info.json")
    list(GET _build_info 0 _build_info)
    file(READ "${_build_info}" _build_info_text)
    string(JSON _listed LENGTH "${_build_info_text}" bundled_runtime_libraries)
    if(_windows)
        set(_want "2;2;2")
        if(NOT EXISTS "${_build}/assembled/Contents/arch/icudtl.dat"
           OR NOT EXISTS "${_build}/assembled/Contents/arch/share/vellum/fonts/noto/font.ttf"
           OR NOT _build_info_text MATCHES "\"file\": \"icudtl.dat\", \"component\": \"skia-icu-data\"")
            message(FATAL_ERROR "ICU's data and the fonts are not in the bundle and its build-info:\n${_build_info_text}")
        endif()
    else()
        set(_want "0;0;1")
    endif()
    if(NOT "${_icu_count};${_font_count};${_listed}" STREQUAL _want)
        message(FATAL_ERROR "Windows data (${_windows}): icudtl.dat, font and build-info entries are "
            "${_icu_count};${_font_count};${_listed}, not ${_want}")
    endif()
endforeach()
message(STATUS "ICU data and fonts reach a Windows module, its bundle and its build-info")

# The C runtime rule. MSVC and the package's facts are set by hand, for the same
# reason. <name>|<consumer runtime>|<runtime Vellum applies>|<debug libraries>|
# <build type>|<configuration types>|<expected: ok, stop text, or define>
set(_MT "MultiThreaded")
set(_MTd "MultiThreaded$<$<CONFIG:Debug>:Debug>")
file(MAKE_DIRECTORY "${FIXTURE_DIR}/crt")
file(WRITE "${FIXTURE_DIR}/crt/CMakeLists.txt" "cmake_minimum_required(VERSION 3.24)\nproject(VellumCrt LANGUAGES NONE)\n"
    "set(MSVC \"\${FIXTURE_MSVC}\")\n"
    "set(Vellum_DIR \"\${CMAKE_BINARY_DIR}/vellum\")\n"
    "if(FIXTURE_DEBUG_LIBRARIES)\n file(WRITE \"\${Vellum_DIR}/VellumTargets-debug.cmake\" \"\")\nendif()\n"
    "set(CMAKE_CONFIGURATION_TYPES \"\${FIXTURE_CONFIGS}\")\n"
    "set_property(GLOBAL PROPERTY VELLUM_PACKAGE_MSVC_RUNTIME_LIBRARY \"\${FIXTURE_VELLUM_RUNTIME}\")\n"
    "include(\"${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumEditorPackage.cmake\")\n"
    "add_library(bridge INTERFACE)\n"
    "_pulp_vellum_check_msvc_runtime(bridge)\n"
    "get_target_property(D bridge INTERFACE_COMPILE_DEFINITIONS)\n"
    "message(STATUS \"DEFINITIONS=\${D}\")\n")
function(_check_crt name msvc runtime vellum debug_libraries build_type configs expected)
    set(_build "${FIXTURE_DIR}/crt-build/${name}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${FIXTURE_DIR}/crt" -B "${_build}"
            "-DFIXTURE_MSVC=${msvc}" "-DCMAKE_MSVC_RUNTIME_LIBRARY=${runtime}" "-DFIXTURE_VELLUM_RUNTIME=${vellum}"
            "-DFIXTURE_DEBUG_LIBRARIES=${debug_libraries}" "-DCMAKE_BUILD_TYPE=${build_type}" "-DFIXTURE_CONFIGS=${configs}"
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
    string(REGEX REPLACE "[ \t\r\n]+" " " _text "${output}${error}")
    if(expected STREQUAL "ok" OR expected STREQUAL "define")
        string(FIND "${_text}" "PULP_VELLUM_NO_DEBUG_LIBRARIES" _defined)
        if(NOT result EQUAL 0 OR (expected STREQUAL "ok" AND NOT _defined EQUAL -1)
           OR (expected STREQUAL "define" AND _defined EQUAL -1))
            message(FATAL_ERROR "C runtime case ${name}: wanted ${expected}, got ${result}:\n${_text}")
        endif()
    elseif(result EQUAL 0 OR NOT _text MATCHES "${expected}")
        message(FATAL_ERROR "C runtime case ${name}: wanted '${expected}', got ${result}:\n${_text}")
    endif()
endfunction()
set(_no_debug "has no debug libraries")
_check_crt(release           TRUE  "${_MT}"  "${_MTd}" FALSE Release        ""              ok)
_check_crt(relwithdebinfo    TRUE  "${_MTd}" "${_MTd}" FALSE RelWithDebInfo ""              ok)
_check_crt(debug             TRUE  "${_MT}"  "${_MTd}" FALSE Debug          ""              "${_no_debug}")
_check_crt(debug-lowercase   TRUE  "${_MTd}" "${_MT}"  FALSE debug          ""              "${_no_debug}")
_check_crt(visual-studio     TRUE  "${_MT}"  "${_MTd}" FALSE ""             "Debug;Release" define)
# A Vellum that applies the release runtime in every configuration needs no refusal.
_check_crt(debug-fixed       TRUE  "${_MT}"  "${_MT}"  FALSE Debug          ""              ok)
_check_crt(studio-fixed      TRUE  "${_MT}"  "${_MT}"  FALSE ""             "Debug;Release" ok)
_check_crt(debug-libraries   TRUE  "${_MTd}" "${_MTd}" TRUE  Debug          ""              ok)
_check_crt(debug-crt-release TRUE  "MultiThreadedDebug" "${_MT}" FALSE Release ""           "${_no_debug}")
_check_crt(dynamic           TRUE  "MultiThreadedDLL"   "${_MT}" FALSE Release ""           "static C runtime")
_check_crt(not-msvc          FALSE "MultiThreadedDLL"   "${_MTd}" FALSE Debug  ""           ok)
message(STATUS "A Windows build that cannot match Vellum's C runtime is stopped with the reason")

# macOS AUv3 stages UI package libraries beside its framework binary. FRAMEWORK
# only changes the layout on Apple; elsewhere the same target builds as a plain
# shared library, and the copy still has to land beside it.
file(MAKE_DIRECTORY "${FIXTURE_DIR}/auv3-macos")
file(WRITE "${FIXTURE_DIR}/auv3-macos/module.cpp" "int vellum_auv3_macos_fixture_module() { return 0; }\n")
file(WRITE "${FIXTURE_DIR}/auv3-macos/root.hpp" "#pragma once\nnamespace test { struct RootView {}; }\n")
file(WRITE "${FIXTURE_DIR}/auv3-macos/CMakeLists.txt" "cmake_minimum_required(VERSION 3.24)\nproject(VellumAuv3Macos CXX)\n"
    "add_library(pulp-vellum INTERFACE)\nadd_library(pulp::vellum ALIAS pulp-vellum)\n"
    "add_library(vellum-dylib SHARED IMPORTED)\n"
    "set_target_properties(vellum-dylib PROPERTIES IMPORTED_LOCATION \"${FIXTURE_DIR}/libvellum-bundle-fixture.dylib\")\n"
    "add_library(vellum-view INTERFACE)\nadd_library(Vellum::MirrorView_core ALIAS vellum-view)\n"
    "target_link_libraries(vellum-view INTERFACE vellum-dylib)\n"
    "include(\"${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumEditorPackage.cmake\")\n"
    "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpEditorPackage.cmake\")\n"
    "pulp_add_vellum_editor_package(pulp::vellum-editor VIEW_HEADER root.hpp VIEW_TYPE test::RootView)\n"
    "set(PULP_Plugin_UI_PACKAGE pulp::vellum-editor)\n"
    "add_library(Plugin_AUv3Framework SHARED module.cpp)\n"
    "set_target_properties(Plugin_AUv3Framework PROPERTIES FRAMEWORK TRUE)\n"
    "target_include_directories(Plugin_AUv3Framework PRIVATE \"${PULP_SOURCE_DIR}/core/format/include\" \"${PULP_SOURCE_DIR}/integrations/pulp-vellum/include\" \"${CMAKE_CURRENT_SOURCE_DIR}\")\n"
    "_pulp_stage_ui_package_runtime(Plugin Plugin_AUv3Framework)\n"
    "get_target_property(B Plugin_AUv3Framework BUILD_WITH_INSTALL_RPATH)\n"
    "get_target_property(P Plugin_AUv3Framework INSTALL_RPATH)\n"
    "if(APPLE)\n set(O @loader_path)\nelse()\n set(O \"\$ORIGIN\")\nendif()\n"
    "if(NOT B OR NOT O IN_LIST P)\n message(FATAL_ERROR \"AUv3 framework staging: rpath-from-install=\${B} rpath=\${P}\")\nendif()\n"
    "file(GENERATE OUTPUT \"\${CMAKE_BINARY_DIR}/staged-path.txt\"\n"
    "    CONTENT \"$<TARGET_FILE_DIR:Plugin_AUv3Framework>/libvellum-bundle-fixture.dylib\")\n")
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${FIXTURE_DIR}/auv3-macos" -B "${FIXTURE_DIR}/auv3-macos-build"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "macOS AUv3 fixture configure failed:\n${output}${error}")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${FIXTURE_DIR}/auv3-macos-build" --target Plugin_AUv3Framework
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "macOS AUv3 fixture build failed:\n${output}${error}")
endif()
file(READ "${FIXTURE_DIR}/auv3-macos-build/staged-path.txt" _auv3_runtime)
if(NOT EXISTS "${_auv3_runtime}")
    message(FATAL_ERROR "macOS AUv3 framework did not stage the UI package library at ${_auv3_runtime}")
endif()
if(APPLE AND NOT _auv3_runtime MATCHES "Plugin_AUv3Framework.framework/")
    message(FATAL_ERROR "the AUv3 fixture did not build a framework: ${_auv3_runtime}")
endif()
message(STATUS "macOS AUv3 stages UI package libraries beside its framework binary with @loader_path")

# iOS AUv3 refuses UI-package runtime libraries because the extension is flat.
file(MAKE_DIRECTORY "${FIXTURE_DIR}/auv3-ios")
file(WRITE "${FIXTURE_DIR}/auv3-ios/module.cpp" "int vellum_auv3_ios_fixture_module() { return 0; }\n")
file(WRITE "${FIXTURE_DIR}/auv3-ios/root.hpp" "#pragma once\nnamespace test { struct RootView {}; }\n")
file(WRITE "${FIXTURE_DIR}/auv3-ios/CMakeLists.txt" "cmake_minimum_required(VERSION 3.24)\nproject(VellumAuv3Ios CXX)\n"
    "set(PULP_IOS ON)\n"
    "add_library(pulp-vellum INTERFACE)\nadd_library(pulp::vellum ALIAS pulp-vellum)\n"
    "add_library(vellum-dylib SHARED IMPORTED)\n"
    "set_target_properties(vellum-dylib PROPERTIES IMPORTED_LOCATION \"${FIXTURE_DIR}/libvellum-bundle-fixture.dylib\")\n"
    "add_library(vellum-view INTERFACE)\nadd_library(Vellum::MirrorView_core ALIAS vellum-view)\n"
    "target_link_libraries(vellum-view INTERFACE vellum-dylib)\n"
    "include(\"${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumEditorPackage.cmake\")\n"
    "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpEditorPackage.cmake\")\n"
    "pulp_add_vellum_editor_package(pulp::vellum-editor VIEW_HEADER root.hpp VIEW_TYPE test::RootView)\n"
    "set(PULP_Plugin_UI_PACKAGE pulp::vellum-editor)\n"
    "add_library(Plugin_AUv3 MODULE module.cpp)\n"
    "_pulp_attach_ui_package(Plugin pulp::vellum-editor)\n")
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${FIXTURE_DIR}/auv3-ios" -B "${FIXTURE_DIR}/auv3-ios-build"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(result EQUAL 0)
    message(FATAL_ERROR "iOS AUv3 accepted a UI package with runtime libraries")
endif()
string(REGEX REPLACE "[ \\t\\r\\n]+" " " error_flat "${error}")
if(NOT "${output}${error}" MATCHES "iOS AUv3 cannot carry")
    message(FATAL_ERROR "iOS AUv3 refusal was not the helper's message:\n${output}${error}")
endif()
message(STATUS "iOS AUv3 refuses UI package runtime libraries")

# The real macOS AUv3 wiring: _pulp_add_auv3_macos_framework and the stub
# appex must stage the UI package libraries beside the framework binary, sign
# them after the build, and let the stub resolve them through its own rpath.
# The generated build graph is where those commands are visible.
if(APPLE)
    set(_auv3_dir "${FIXTURE_DIR}/auv3-wiring")
    file(MAKE_DIRECTORY "${_auv3_dir}/format")
    foreach(_stub au_adapter.mm au_view_controller_mac.mm au_v3_contract_view.mm)
        file(WRITE "${_auv3_dir}/format/${_stub}" "// stub\n")
    endforeach()
    file(WRITE "${_auv3_dir}/core.cpp" "int vellum_auv3_wiring_core() { return 0; }\n")
    file(WRITE "${_auv3_dir}/root.hpp" "#pragma once\nnamespace test { struct RootView {}; }\n")
    file(WRITE "${_auv3_dir}/CMakeLists.txt" "cmake_minimum_required(VERSION 3.24)\nproject(VellumAuv3Wiring CXX OBJCXX)\n"
        "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpAuv3.cmake\")\n"
        "include(\"${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumEditorPackage.cmake\")\n"
        "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpEditorPackage.cmake\")\n"
        "set(_PULP_AUV3_TEMPLATE_DIR \"${PULP_SOURCE_DIR}/tools/templates/auv3\")\n"
        "set(_PULP_FORMAT_SOURCE_DIR \"${_auv3_dir}/format\")\n"
        # The runtime-staging, ObjC-suffix and manifest helpers belong to other
        # modules; only the AUv3 wiring is under test here.
        "foreach(_helper pulp_stage_runtime_dependencies pulp_assert_runtime_dependencies_staged\n"
        "        _pulp_apply_view_mac_objc_suffix _pulp_attach_plugin_runtime_manifest\n"
        "        _pulp_attach_control_shipping)\n"
        "    cmake_language(EVAL CODE \"function(\${_helper})\\nendfunction()\")\n"
        "endforeach()\n"
        "add_library(vellum-dylib SHARED IMPORTED)\n"
        "set_target_properties(vellum-dylib PROPERTIES IMPORTED_LOCATION \"${FIXTURE_DIR}/libvellum-bundle-fixture.dylib\")\n"
        "add_library(pulp-vellum INTERFACE)\nadd_library(pulp::vellum ALIAS pulp-vellum)\n"
        "add_library(vellum-view INTERFACE)\nadd_library(Vellum::MirrorView_core ALIAS vellum-view)\n"
        "target_link_libraries(vellum-view INTERFACE vellum-dylib)\n"
        "pulp_add_vellum_editor_package(pulp::vellum-editor VIEW_HEADER root.hpp VIEW_TYPE test::RootView)\n"
        "set(PULP_Plugin_UI_PACKAGE pulp::vellum-editor)\n"
        "add_library(Plugin_Core OBJECT core.cpp)\n"
        "set(PULP_Plugin_CORE_OBJECTS \"\")\n"
        "add_library(format-target INTERFACE)\nset(_PULP_FORMAT_TARGET format-target)\n"
        "add_library(view-target INTERFACE)\nset(PULP_Plugin_VIEW_TARGET view-target)\n"
        "_pulp_add_auv3_macos_framework(Plugin Plugin com.test.plugin 1.0.0 \"\")\n"
        "_pulp_add_auv3_macos_appex(Plugin Plugin com.test.plugin 1.0.0 Test Test Plug aumf aumf 65536)\n")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_auv3_dir}" -B "${_auv3_dir}/build" -G Ninja
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "macOS AUv3 wiring fixture configure failed:\n${output}${error}")
    endif()
    file(READ "${_auv3_dir}/build/build.ninja" _auv3_graph)
    if(NOT _auv3_graph MATCHES "copy_if_different [^\n]*libvellum-bundle-fixture.dylib [^\n]*PluginAUv3Framework.framework/Versions/A")
        message(FATAL_ERROR "the AUv3 framework does not stage the UI package library")
    endif()
    if(NOT _auv3_graph MATCHES "codesign --force --sign - [^\n]*PluginAUv3Framework.framework/Versions/A/libvellum-bundle-fixture.dylib")
        message(FATAL_ERROR "the AUv3 framework does not sign the staged UI package library")
    endif()
    # The stub links only its framework, so it needs no rpath into the framework.
    if(_auv3_graph MATCHES "-rpath,@executable_path/../../../../Frameworks/PluginAUv3Framework.framework/Versions/A")
        message(FATAL_ERROR "the AUv3 stub carries an rpath into the framework for UI package libraries it does not link")
    endif()
    message(STATUS "macOS AUv3 wiring stages and signs UI package libraries inside the framework")
endif()

# The Skia Dawn provider is copied beside a binary only when it is a shared
# library. The iOS SDKs export a static one, which has no install name to match.
foreach(_type IN ITEMS SHARED STATIC)
    file(MAKE_DIRECTORY "${FIXTURE_DIR}/provider-${_type}")
    file(WRITE "${FIXTURE_DIR}/provider-${_type}/CMakeLists.txt"
        "cmake_minimum_required(VERSION 3.24)\nproject(VellumProvider CXX)\nset(APPLE TRUE)\n"
        "function(pulp_register_macho_linked_runtime_dependency_target target)\n"
        " set_property(GLOBAL APPEND PROPERTY REGISTERED \"\${target}\")\nendfunction()\n"
        "add_library(Vellum::SkiaDawnProvider ${_type} IMPORTED)\n"
        "include(\"${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumEditorPackage.cmake\")\n"
        "get_property(registered GLOBAL PROPERTY REGISTERED)\n"
        "set(expected_SHARED Vellum::SkiaDawnProvider)\nset(expected_STATIC \"\")\n"
        "if(NOT \"\${registered}\" STREQUAL \"\${expected_${_type}}\")\n"
        " message(FATAL_ERROR \"${_type} provider: registered [\${registered}]\")\nendif()\n")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${FIXTURE_DIR}/provider-${_type}" -B "${FIXTURE_DIR}/provider-${_type}/build"
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "Skia Dawn provider case failed:\n${output}${error}")
    endif()
endforeach()
