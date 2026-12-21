# The consumer modules (PulpUtils, PulpPlugin, PulpPluginFormats,
# PulpJsBytecode) read PULP_UI_PROVIDER instead of treating any Pulp::view as
# Pulp's own. An installed SDK that serves its UI names from Vellum marks them
# PULP_UI_PROVIDER "vellum" (integrations/pulp-vellum/cmake/PulpVellumUiCompat.cmake);
# Pulp's own targets carry no such property.
#
# Each scenario configures a throwaway project twice against the real modules:
# once with stand-ins shaped like Pulp's own UI targets ("pulp"), once with
# stand-ins shaped like the Vellum-backed compatibility targets ("vellum"),
# and asserts the behaviour each mode needs.
#
#   provider   the resolved view picks: Pulp's targets in pulp mode, none in
#              vellum mode (Pulp's editor adapters cannot compile against it).
#   editor     pulp_add_plugin() with the default editor configures on Pulp's
#              view in pulp mode and view-free in vellum mode, where its editor
#              is Processor::editor_factory()'s; a keyword that selects Pulp's
#              own view editor is refused in vellum mode.
#   no-editor  an editor-less plug-in, a UI <package> plug-in and a `UI none`
#              plug-in configure in both modes; the editor-less one's Standalone is view-free in
#              vellum mode only.
#   aax        an editor-less AAX in vellum mode links the format core by the
#              installed SDK's Pulp::format-core name.
#   bundle     pulp_add_plugin_bundle() links Pulp's view editor host in pulp
#              mode; in vellum mode it builds view-free on the UI-free format
#              core, as a plug-in with no editor keyword does.
#   script     with the Vellum bridge present, UI_SCRIPT alone selects Vellum's
#              scripted editor package in vellum mode and Pulp's own view in
#              pulp mode; beside a Pulp view editor keyword it is refused.
#   reload     thin reload logic gets the view headers in both modes: a
#              compatibility target has no include directories of its own, and
#              PulpReload's $<TARGET_PROPERTY:...,INTERFACE_INCLUDE_DIRECTORIES>
#              reaches the Vellum target it links transitively.
#              pulp_reload_host_ui() configures in pulp mode and is refused in
#              vellum mode, which has no Pulp editor surface to export.
#   objc       the per-binary macOS view ObjC cluster is compiled into a target
#              in pulp mode and skipped in vellum mode.
#   bytecode   pulp_add_js_bytecode() builds its generator against Pulp::view in
#              pulp mode and is refused in vellum mode.
#   standalone a UI <package> plug-in's Standalone configures as an app on the
#              view-free Pulp::standalone-contract in both modes.
if(NOT DEFINED PULP_SOURCE_DIR OR NOT DEFINED FIXTURE_DIR OR NOT DEFINED SCENARIO)
    message(FATAL_ERROR "PULP_SOURCE_DIR, FIXTURE_DIR and SCENARIO are required")
endif()

# Imported targets must name include directories that exist.
file(MAKE_DIRECTORY "${FIXTURE_DIR}/stand-in/pulp/include" "${FIXTURE_DIR}/stand-in/mirror/include")

# Stand-in targets for one mode. "pulp" mode exports Pulp::view and
# Pulp::view-native as Pulp's own targets. "vellum" mode defines stand-in
# Vellum mirror targets and lets the real compatibility module
# (integrations/pulp-vellum/cmake/PulpVellumUiCompat.cmake) define the Pulp
# names, so the property it sets is the one the consumer modules read.
function(_stand_ins mode out)
    if(SCENARIO STREQUAL "aax")
        # An installed SDK's names only: no source-tree lowercase alias.
        set(_text
            "add_library(Pulp::format INTERFACE IMPORTED)\n"
            "add_library(Pulp::format-core INTERFACE IMPORTED)\n")
    else()
        set(_text
            "add_library(pulp-format INTERFACE)\n"
            "add_library(pulp::format ALIAS pulp-format)\n"
            "add_library(pulp-format-core INTERFACE)\n"
            "add_library(pulp::format-core ALIAS pulp-format-core)\n")
    endif()
    list(APPEND _text
        "add_library(ui-pkg INTERFACE)\n"
        "set_target_properties(ui-pkg PROPERTIES PULP_EDITOR_FACTORY_FUNCTION ui::factory PULP_EDITOR_FACTORY_HEADER ui.hpp)\n")
    if(mode STREQUAL "vellum")
        list(APPEND _text
            "foreach(t IN ITEMS MirrorCanvas MirrorRender_2d MirrorView_core MirrorDesign_import MirrorView_script)\n"
            "  add_library(Vellum::\${t} INTERFACE IMPORTED)\n"
            "  set_property(TARGET Vellum::\${t} PROPERTY INTERFACE_INCLUDE_DIRECTORIES ${FIXTURE_DIR}/stand-in/mirror/include)\n"
            "endforeach()\n"
            "include(\"${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumUiCompat.cmake\")\n"
            "pulp_define_vellum_ui_compat_targets()\n"
            "list(LENGTH PULP_SDK_VELLUM_UI_COMPAT_TARGETS n)\n"
            "if(NOT n EQUAL 4)\n"
            "  message(FATAL_ERROR \"compat module defined [\${PULP_SDK_VELLUM_UI_COMPAT_TARGETS}]\")\n"
            "endif()\n")
    else()
        list(APPEND _text
            "add_library(Pulp::view INTERFACE IMPORTED)\n"
            "add_library(Pulp::view-native INTERFACE IMPORTED)\n"
            "set_property(TARGET Pulp::view PROPERTY INTERFACE_INCLUDE_DIRECTORIES ${FIXTURE_DIR}/stand-in/pulp/include)\n")
    endif()
    # The Vellum bridge, for the scenario that reaches its editor packages:
    # Pulp::vellum and its scripted half, and the real package module.
    if(SCENARIO STREQUAL "script")
        list(APPEND _text
            "add_library(Pulp::vellum INTERFACE IMPORTED)\n"
            "add_library(Pulp::vellum-scripted INTERFACE IMPORTED)\n"
            "if(NOT TARGET Vellum::MirrorView_script)\n"
            "  add_library(Vellum::MirrorView_script INTERFACE IMPORTED)\n"
            "endif()\n"
            "if(NOT TARGET Vellum::MirrorView_core)\n"
            "  add_library(Vellum::MirrorView_core INTERFACE IMPORTED)\n"
            "endif()\n"
            "include(\"${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumEditorPackage.cmake\")\n")
    endif()
    string(JOIN "" _text ${_text})
    set(${out} "${_text}" PARENT_SCOPE)
endfunction()

function(_configure mode name body out_result out_text)
    _stand_ins(${mode} _targets)
    set(_src "${FIXTURE_DIR}/${SCENARIO}-${mode}-${name}-src")
    set(_bin "${FIXTURE_DIR}/${SCENARIO}-${mode}-${name}-build")
    file(REMOVE_RECURSE "${_src}" "${_bin}")
    file(MAKE_DIRECTORY "${_src}")
    file(WRITE "${_src}/ui.js" "// stand-in scripted UI\n")
    file(WRITE "${_src}/logic.cpp" "int pulp_stand_in_logic() { return 0; }\n")
    file(WRITE "${_src}/CMakeLists.txt"
        "cmake_minimum_required(VERSION 3.24)\n"
        "project(UiProviderConsumer CXX)\n"
        "${_targets}"
        "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpUtils.cmake\")\n"
        "${body}\n")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_src}" -B "${_bin}"
        RESULT_VARIABLE _result OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    string(REGEX REPLACE "[ \t\r\n]+" " " _text "${_out}${_err}")
    set(${out_result} "${_result}" PARENT_SCOPE)
    set(${out_text} "${_text}" PARENT_SCOPE)
endfunction()

function(_expect_pass mode name body)
    _configure(${mode} ${name} "${body}" _result _text)
    if(NOT _result EQUAL 0)
        message(FATAL_ERROR "${SCENARIO} (${mode}): configure failed:\n${_text}")
    endif()
    set(_text "${_text}" PARENT_SCOPE)
endfunction()

function(_expect_refused mode name body needle)
    _configure(${mode} ${name} "${body}" _result _text)
    if(_result EQUAL 0)
        message(FATAL_ERROR "${SCENARIO} (${mode}): configure succeeded; expected a refusal:\n${_text}")
    endif()
    string(FIND "${_text}" "${needle}" _at)
    if(_at LESS 0)
        message(FATAL_ERROR "${SCENARIO} (${mode}): refused without '${needle}':\n${_text}")
    endif()
endfunction()

function(_expect_text needle what)
    string(FIND "${_text}" "${needle}" _at)
    if(_at LESS 0)
        message(FATAL_ERROR "${SCENARIO}: expected ${what} ('${needle}') in:\n${_text}")
    endif()
endfunction()

set(_vellum_refusal "this Pulp SDK serves Pulp::view from Vellum, so Pulp's own view editor")

if(SCENARIO STREQUAL "provider")
    set(_probe "message(STATUS \"provider=[\${_PULP_UI_PROVIDER}] view=[\${_PULP_VIEW_TARGET}] native=[\${_PULP_NATIVE_VIEW_TARGET}]\")")
    _expect_pass(pulp probe "${_probe}")
    _expect_text("provider=[pulp] view=[Pulp::view] native=[Pulp::view-native]" "Pulp's own view picks")
    _expect_pass(vellum probe "${_probe}")
    _expect_text("provider=[vellum] view=[] native=[]" "no view picks for Pulp's editor adapters")

elseif(SCENARIO STREQUAL "editor")
    set(_call "pulp_add_plugin(Peditor BUNDLE_ID dev.pulp.editor)\nmessage(STATUS \"view-target=[\${PULP_Peditor_VIEW_TARGET}]\")")
    _expect_pass(pulp plugin "${_call}")
    _expect_text("view-target=[Pulp::view]" "the default editor on Pulp's view")
    # In vellum mode the default editor builds view-free: its editor is the one
    # Processor::editor_factory() returns, with no Pulp view target picked.
    set(_default "pulp_add_plugin(Pdefault BUNDLE_ID dev.pulp.default)\nmessage(STATUS \"view-target=[\${PULP_Pdefault_VIEW_TARGET}] no-editor=[\${PULP_Pdefault_NO_EDITOR}] from-factory=[\${PULP_Pdefault_EDITOR_FROM_FACTORY}]\")")
    _expect_pass(vellum default "${_default}")
    _expect_text("view-target=[] no-editor=[TRUE] from-factory=[TRUE]" "the default editor building view-free in vellum mode")
    # Control: the same call in pulp mode keeps Pulp's own editor.
    _expect_pass(pulp default "${_default}")
    _expect_text("view-target=[Pulp::view] no-editor=[FALSE] from-factory=[FALSE]" "the default editor on Pulp's view in pulp mode")
    # An explicit NO_EDITOR is still no editor: the AU v2 contract factory is
    # not built for it.
    _expect_pass(vellum quiet "pulp_add_plugin(Pq BUNDLE_ID dev.pulp.q NO_EDITOR)\nmessage(STATUS \"from-factory=[\${PULP_Pq_EDITOR_FROM_FACTORY}]\")")
    _expect_text("from-factory=[FALSE]" "an explicit NO_EDITOR without the contract factory")
    foreach(_kw LITE_EDITOR FULL_EDITOR GPU_UI)
        _expect_refused(vellum ${_kw} "pulp_add_plugin(P${_kw} BUNDLE_ID dev.pulp.kw ${_kw})"
            "pulp_add_plugin(P${_kw}): ${_vellum_refusal}")
    endforeach()
    _expect_refused(vellum native "pulp_add_plugin(Pnative BUNDLE_ID dev.pulp.native NATIVE_UI)"
        "pulp_add_plugin(Pnative): ${_vellum_refusal}")
    # A Pulp scripted editor: UI_SCRIPT without UI_ENGINE vellum.
    _expect_refused(vellum script "pulp_add_plugin(Pscript BUNDLE_ID dev.pulp.script UI_SCRIPT ui.js)"
        "pulp_add_plugin(Pscript): ${_vellum_refusal}")
    # The format helper refuses on its own too, past its SDK check.
    _expect_refused(vellum vst3 "set(_PULP_VST3_SDK_DIR \"\${CMAKE_SOURCE_DIR}\")\nset(_PULP_VST3_SDK_TARGET stand-in)\n_pulp_add_vst3(Pfmt Pfmt dev.pulp.fmt 1.0.0 Pulp Effect)"
        "pulp_add_plugin(Pfmt) VST3: ${_vellum_refusal}")

elseif(SCENARIO STREQUAL "no-editor")
    # NO_EDITOR and UI <package> (which implies it) are the editors the
    # vellum-mode refusal recommends, so both must configure there.
    set(_call "pulp_add_plugin(Pquiet BUNDLE_ID dev.pulp.quiet NO_EDITOR)\nmessage(STATUS \"no-editor=[\${PULP_Pquiet_NO_EDITOR}] view-free-standalone=[\${PULP_Pquiet_VIEW_FREE_STANDALONE}]\")")
    set(_package "pulp_add_plugin(Ppkg BUNDLE_ID dev.pulp.pkg UI ui-pkg)\nmessage(STATUS \"no-editor=[\${PULP_Ppkg_NO_EDITOR}] package=[\${PULP_Ppkg_UI_PACKAGE}]\")")
    # Its Standalone is Pulp's view standalone in pulp mode; vellum mode has
    # none to build, so there it is the view-free one.
    set(_view_free_pulp FALSE)
    set(_view_free_vellum TRUE)
    foreach(_mode pulp vellum)
        _expect_pass(${_mode} plugin "${_call}")
        _expect_text("no-editor=[TRUE] view-free-standalone=[${_view_free_${_mode}}]"
            "an editor-less plug-in in ${_mode} mode")
        _expect_pass(${_mode} package "${_package}")
        _expect_text("no-editor=[TRUE] package=[ui-pkg]" "a UI package plug-in in ${_mode} mode")
    endforeach()
    # `UI none` selects no package: Pulp's own editor stays in pulp mode, and in
    # vellum mode, which has none, it is the view-free editor-less plug-in.
    set(_none "pulp_add_plugin(Pnone BUNDLE_ID dev.pulp.none UI none)\nmessage(STATUS \"none: no-editor=[\${PULP_Pnone_NO_EDITOR}] view-free-standalone=[\${PULP_Pnone_VIEW_FREE_STANDALONE}] package=[\${PULP_Pnone_UI_PACKAGE}]\")")
    _expect_pass(pulp none "${_none}")
    _expect_text("none: no-editor=[FALSE] view-free-standalone=[FALSE] package=[]"
        "UI none on Pulp's own editor in pulp mode")
    _expect_pass(vellum none "${_none}")
    _expect_text("none: no-editor=[TRUE] view-free-standalone=[TRUE] package=[]"
        "UI none as the view-free editor-less plug-in in vellum mode")
    # `UI none` does not swallow a keyword that asks for Pulp's own view
    # editor: vellum mode refuses it as it does without `UI none`.
    foreach(_kw GPU_UI FULL_EDITOR LITE_EDITOR)
        _expect_refused(vellum none-${_kw} "pulp_add_plugin(Pnone${_kw} BUNDLE_ID dev.pulp.none UI none ${_kw})"
            "pulp_add_plugin(Pnone${_kw}): ${_vellum_refusal}")
    endforeach()

elseif(SCENARIO STREQUAL "aax")
    # The contract-only AAX glue of a Vellum-UI SDK links the format core by
    # the name the SDK exports (Pulp::format-core), not the source tree's
    # lowercase alias, which an installed SDK need not define. The AAX SDK's
    # own targets are stand-ins; only the generated link line is read.
    if(NOT APPLE AND NOT WIN32)
        message(STATUS "SKIP: AAX builds only on macOS and Windows")
        return()
    endif()
    set(_call
        "set(PULP_ENABLE_AAX TRUE)\n"
        "unset(PULP_HAS_AAX)\n"
        "function(pulp_configure_aax_sdk)\n"
        "    set(PULP_HAS_AAX TRUE PARENT_SCOPE)\n"
        "endfunction()\n"
        "function(pulp_ensure_aax_sdk_targets)\nendfunction()\n"
        "file(WRITE \"\${CMAKE_BINARY_DIR}/aax_stub.cpp\" \"int pulp_aax_stub() { return 0; }\\n\")\n"
        "add_library(pulp-aax-library INTERFACE)\n"
        "add_library(pulp-aax-export OBJECT \"\${CMAKE_BINARY_DIR}/aax_stub.cpp\")\n"
        "file(WRITE \"\${CMAKE_CURRENT_SOURCE_DIR}/aax_entry.cpp\" \"int pulp_aax_entry() { return 0; }\\n\")\n"
        "pulp_add_plugin(Paax BUNDLE_ID dev.pulp.aax FORMATS AAX NO_EDITOR\n"
        "    MANUFACTURER_CODE Pulp AAX_PRODUCT_CODE Paax AAX_NATIVE_CODE Paxn)\n"
        "get_target_property(_aax_links Paax_AAX LINK_LIBRARIES)\n"
        "message(STATUS \"aax-links=[\${_aax_links}]\")\n")
    string(JOIN "" _call ${_call})
    _expect_pass(vellum aax "${_call}")
    _expect_text("aax-links=[Pulp::format-core;" "the AAX module on the SDK's Pulp::format-core")

elseif(SCENARIO STREQUAL "bundle")
    set(_call "pulp_add_plugin_bundle(Pbundle BUNDLE_NAME Pbundle BUNDLE_ID dev.pulp.bundle VERSION 1.0.0 MANUFACTURER Pulp)\nmessage(STATUS \"bundle-view=[\${PULP_Pbundle_VIEW_TARGET}]\")")
    _expect_pass(pulp bundle "${_call}")
    _expect_text("bundle-view=[Pulp::view]" "the bundle on Pulp's view")
    set(_core "get_target_property(_core_links Pbundle_Core INTERFACE_LINK_LIBRARIES)\nmessage(STATUS \"bundle-core=[\${_core_links}] no-editor=[\${PULP_Pbundle_NO_EDITOR}]\")")
    _expect_pass(pulp bundle-core "${_call}\n${_core}")
    _expect_text("bundle-core=[pulp::format] no-editor=[FALSE]" "the bundle core on the format umbrella in pulp mode")
    _expect_pass(vellum bundle "${_call}\n${_core}")
    _expect_text("bundle-view=[]" "no Pulp view target for the bundle in vellum mode")
    _expect_text("bundle-core=[pulp::format-core] no-editor=[TRUE]" "the bundle core on the UI-free format core in vellum mode")

elseif(SCENARIO STREQUAL "script")
    set(_call "pulp_add_plugin(Pscript BUNDLE_ID dev.pulp.script UI_SCRIPT ui.js)\nmessage(STATUS \"view-target=[\${PULP_Pscript_VIEW_TARGET}] package=[\${PULP_Pscript_UI_PACKAGE}] no-editor=[\${PULP_Pscript_NO_EDITOR}]\")")
    _expect_pass(vellum script "${_call}")
    _expect_text("view-target=[] package=[pulp-vellum-scripted-package] no-editor=[TRUE]"
        "UI_SCRIPT on Vellum's scripted editor in vellum mode")
    # Control: the same call in pulp mode keeps Pulp's own scripted view editor.
    _expect_pass(pulp script "${_call}")
    _expect_text("view-target=[Pulp::view] package=[] no-editor=[FALSE]" "UI_SCRIPT on Pulp's view in pulp mode")
    foreach(_kw GPU_UI FULL_EDITOR)
        _expect_refused(vellum script-${_kw} "pulp_add_plugin(P${_kw} BUNDLE_ID dev.pulp.kw UI_SCRIPT ui.js ${_kw})"
            "pulp_add_plugin(P${_kw}): ${_vellum_refusal}")
    endforeach()

elseif(SCENARIO STREQUAL "reload")
    if(WIN32)
        message(STATUS "SKIP: thin reload logic is not supported on Windows")
        return()
    endif()
    set(_call
        "pulp_add_reload_logic(Rlogic RESOLVE_FROM_HOST SOURCES logic.cpp)\n"
        "file(GENERATE OUTPUT \"\${CMAKE_BINARY_DIR}/includes.txt\" CONTENT \"[$<TARGET_PROPERTY:Rlogic,INCLUDE_DIRECTORIES>]\")\n")
    string(JOIN "" _call ${_call})
    foreach(_mode pulp vellum)
        _expect_pass(${_mode} reload "${_call}")
        file(READ "${FIXTURE_DIR}/${SCENARIO}-${_mode}-reload-build/includes.txt" _includes)
        if(_mode STREQUAL "pulp")
            set(_want "${FIXTURE_DIR}/stand-in/pulp/include")
        else()
            set(_want "${FIXTURE_DIR}/stand-in/mirror/include")
        endif()
        string(FIND "${_includes}" "${_want}" _at)
        if(_at LESS 0)
            message(FATAL_ERROR "reload (${_mode}): the thin logic's include directories lack ${_want}: ${_includes}")
        endif()
    endforeach()
    # A host that exports the Pulp editor surface to a UI-building logic
    # configures on Pulp's view and is refused, by name, in vellum mode.
    set(_host "add_executable(Rhost logic.cpp)\npulp_reload_host_ui(Rhost)\n")
    _expect_pass(pulp reload-host-ui "${_host}")
    _expect_refused(vellum reload-host-ui "${_host}"
        "pulp_reload_host_ui(Rhost): this Pulp SDK serves Pulp::view from Vellum")

elseif(SCENARIO STREQUAL "objc")
    if(NOT APPLE)
        message(STATUS "SKIP: the view ObjC cluster is macOS-only")
        return()
    endif()
    set(_call
        "add_library(Pobjc MODULE logic.cpp)\n"
        "_pulp_apply_view_mac_objc_suffix(Pobjc)\n"
        "get_target_property(s Pobjc SOURCES)\n"
        "get_target_property(d Pobjc COMPILE_DEFINITIONS)\n"
        "message(STATUS \"objc-sources=[\${s}] objc-defs=[\${d}]\")\n")
    string(JOIN "" _call ${_call})
    _expect_pass(pulp objc "${_call}")
    _expect_text("Pobjc_mac_objc_cluster.mm" "the per-binary ObjC cluster in pulp mode")
    _expect_pass(vellum objc "${_call}")
    _expect_text("objc-sources=[logic.cpp] objc-defs=[d-NOTFOUND]" "no Pulp ObjC cluster in vellum mode")
    if(_text MATCHES "macOS view ObjC sources not found")
        message(FATAL_ERROR "objc (vellum): warned about Pulp's ObjC sources:\n${_text}")
    endif()

elseif(SCENARIO STREQUAL "bytecode")
    set(_call "pulp_add_js_bytecode(Pscripts SOURCES ui.js)\nif(TARGET pulp-js-bytecode)\n  message(STATUS \"generator=[present]\")\nendif()")
    _expect_pass(pulp bytecode "${_call}")
    _expect_text("generator=[present]" "the generator built against Pulp::view")
    _expect_refused(vellum bytecode "${_call}"
        "pulp_add_js_bytecode(Pscripts): this Pulp SDK serves Pulp::view from Vellum")
    _expect_refused(vellum bytecode "${_call}"
        "this Vellum package has no vellum_add_js_bytecode()")
    # A Vellum package that ships the helper is named as the replacement.
    set(_stub "function(vellum_add_js_bytecode)\nendfunction()\n")
    _expect_refused(vellum bytecode "${_stub}${_call}"
        "Call vellum_add_js_bytecode() from the Vellum package instead")

elseif(SCENARIO STREQUAL "standalone")
    # A UI <package> plug-in's Standalone is the launch target that remains
    # once Pulp's view standalone is gone: in both modes it configures as an
    # app bundle on the view-free Pulp::standalone-contract and links none of
    # Pulp's view standalones. Without the contract host it is refused by
    # name, rather than falling back to a view standalone.
    set(_hosts
        "foreach(t IN ITEMS standalone standalone-native standalone-contract)\n"
        "  add_library(Pulp::\${t} INTERFACE IMPORTED)\n"
        "endforeach()\n"
        "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpRuntimeStaging.cmake\")\n")
    string(JOIN "" _hosts ${_hosts})
    # Fontconfig discovery adds a platform library independent of host selection.
    set(_call
        "pulp_add_plugin(Papp BUNDLE_ID dev.pulp.app UI ui-pkg FORMATS Standalone)\n"
        "get_target_property(_bundle Papp_Standalone MACOSX_BUNDLE)\n"
        "get_target_property(_links Papp_Standalone LINK_LIBRARIES)\n"
        "list(REMOVE_ITEM _links PkgConfig::_PULP_Papp_Standalone_FONTCONFIG)\n"
        "message(STATUS \"standalone-bundle=[\${_bundle}] links=[\${_links}]\")\n")
    string(JOIN "" _call ${_call})
    foreach(_mode pulp vellum)
        _expect_pass(${_mode} app "${_hosts}${_call}")
        _expect_text("links=[Papp_Core;Pulp::standalone-contract;ui-pkg]"
            "the view-free standalone host in ${_mode} mode")
        if(APPLE)
            _expect_text("standalone-bundle=[TRUE]" "an app bundle in ${_mode} mode")
        endif()
        _expect_refused(${_mode} nohost
            "add_library(Pulp::standalone INTERFACE IMPORTED)\ninclude(\"${PULP_SOURCE_DIR}/tools/cmake/PulpRuntimeStaging.cmake\")\n${_call}"
            "does not export the view-free Pulp::standalone-contract")
    endforeach()
    # A plug-in with no editor keyword in vellum mode takes its editor from
    # Processor::editor_factory(), so its Standalone is the view-free host too;
    # in pulp mode the same call keeps Pulp's view standalone (the control).
    set(_default
        "pulp_add_plugin(Pdef BUNDLE_ID dev.pulp.def FORMATS Standalone)\n"
        "get_target_property(_links Pdef_Standalone LINK_LIBRARIES)\n"
        "list(REMOVE_ITEM _links PkgConfig::_PULP_Pdef_Standalone_FONTCONFIG)\n"
        "message(STATUS \"default-links=[\${_links}]\")\n")
    string(JOIN "" _default ${_default})
    _expect_pass(vellum default "${_hosts}${_default}")
    _expect_text("default-links=[Pdef_Core;Pulp::standalone-contract]"
        "the view-free standalone host for an editor_factory() editor")
    _expect_pass(pulp default "${_hosts}${_default}")
    _expect_text("default-links=[Pdef_Core;Pulp::standalone]" "Pulp's view standalone in pulp mode")

else()
    message(FATAL_ERROR "unknown SCENARIO '${SCENARIO}'")
endif()
message(STATUS "${SCENARIO}: ok")
