# A macOS AUv3 plug-in with a Vellum editor package. The editor view's
# lifecycle hooks live in a static library the plug-in's audio code links, so
# the AUv3 framework holds them and the appex stub does not. The appex must
# link without the generated editor-package source, and the checker reads the
# built images' symbol tables to prove where the editor code ended up.

add_library(pulp-test-auv3-editor-view STATIC editor_view.cpp)
target_link_libraries(pulp-test-auv3-editor-view PUBLIC pulp::vellum Vellum::MirrorView_core)
target_include_directories(pulp-test-auv3-editor-view PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(pulp-test-auv3-editor-view PROPERTIES POSITION_INDEPENDENT_CODE ON)

pulp_add_vellum_editor_package(pulp-test-auv3-editor-package
    VIEW_HEADER editor_view.hpp
    VIEW_TYPE ::pulp::test_fixtures::Auv3EditorView
    VIEW_INCLUDE_DIRS ${CMAKE_CURRENT_SOURCE_DIR})

# The processor and the AUv3 entry are PulpGain's, so this fixture adds no
# translation unit that includes the processor headers. The entry includes
# pulp_gain.hpp from the include path below.
set(PULP_AUV3_ENTRY_SOURCE ${PULP_ROOT_DIR}/examples/pulp-gain/au_v3_entry.cpp)
pulp_add_plugin(PulpAuv3VellumEditor
    UI                pulp-test-auv3-editor-package
    FORMATS           AUv3
    PLUGIN_NAME       "Pulp AUv3 Vellum Editor"
    BUNDLE_ID         "dev.pulp.test.auv3-vellum-editor"
    MANUFACTURER      "Pulp"
    VERSION           "1.0.0"
    CATEGORY          Effect
    PLUGIN_CODE       "PAvE"
    MANUFACTURER_CODE "PlEu")
unset(PULP_AUV3_ENTRY_SOURCE)
target_link_libraries(PulpAuv3VellumEditor_Core INTERFACE pulp-test-auv3-editor-view)
target_include_directories(PulpAuv3VellumEditor_Core INTERFACE
    ${PULP_ROOT_DIR}/examples/pulp-gain)

if(CMAKE_NM AND TARGET PulpAuv3VellumEditor_AUv3 AND TARGET PulpAuv3VellumEditor_AUv3Framework)
    add_test(NAME vellum-auv3-appex-editor-package
        COMMAND ${CMAKE_COMMAND}
            -DNM=${CMAKE_NM}
            -DFRAMEWORK=$<TARGET_FILE:PulpAuv3VellumEditor_AUv3Framework>
            -DAPPEX=$<TARGET_FILE:PulpAuv3VellumEditor_AUv3>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/check_appex_editor_package.cmake)
    set_tests_properties(vellum-auv3-appex-editor-package PROPERTIES
        LABELS pulp-vellum TIMEOUT 60)
endif()

# The same AUv3 shape declared through UI_ENGINE vellum, once with a UI_SCRIPT
# and once with the generated parameter editor. Each test signs a copy of the
# host app ad hoc, verifies the app, appex and framework, loads the signed
# framework into a probe process, creates the audio unit through the
# framework's own factory (no pluginkit) and opens and captures the editor with
# no window.
add_executable(pulp-test-auv3-vellum-engine-probe engine_editor_probe.mm)
# The probe reaches the editor only through EditorAutomation's virtuals, so it
# takes that one header and links nothing of Pulp.
target_include_directories(pulp-test-auv3-vellum-engine-probe PRIVATE
    ${PULP_ROOT_DIR}/core/format/include)
target_link_libraries(pulp-test-auv3-vellum-engine-probe PRIVATE
    "-framework AppKit" "-framework AudioToolbox" "-framework CoreAudioKit")

find_program(_pulp_auv3_codesign codesign)
set(_pulp_auv3_engine_plugins "")
if(TARGET pulp-vellum-scripted)
    list(APPEND _pulp_auv3_engine_plugins "PulpAuv3VellumScripted;PAvS;scripted")
endif()
list(APPEND _pulp_auv3_engine_plugins "PulpAuv3VellumAuto;PAvA;auto")
while(_pulp_auv3_engine_plugins)
    list(POP_FRONT _pulp_auv3_engine_plugins _plugin _code _expect)
    set(_script_args "")
    if(_expect STREQUAL "scripted")
        set(_script_args UI_SCRIPT ui/main.js)
    endif()
    set(PULP_AUV3_ENTRY_SOURCE ${PULP_ROOT_DIR}/examples/pulp-gain/au_v3_entry.cpp)
    pulp_add_plugin(${_plugin}
        UI_ENGINE         vellum
        ${_script_args}
        FORMATS           AUv3
        PLUGIN_NAME       "${_plugin}"
        BUNDLE_ID         "dev.pulp.test.${_expect}-auv3-vellum-engine"
        MANUFACTURER      "Pulp"
        VERSION           "1.0.0"
        CATEGORY          Effect
        PLUGIN_CODE       "${_code}"
        MANUFACTURER_CODE "PlEu")
    unset(PULP_AUV3_ENTRY_SOURCE)
    target_include_directories(${_plugin}_Core INTERFACE ${PULP_ROOT_DIR}/examples/pulp-gain)
    if(NOT _pulp_auv3_codesign OR NOT TARGET ${_plugin}_AUv3Host)
        continue()
    endif()
    add_test(NAME vellum-auv3-engine-editor-${_expect}
        COMMAND ${CMAKE_COMMAND}
            -DCODESIGN=${_pulp_auv3_codesign}
            -DPROBE=$<TARGET_FILE:pulp-test-auv3-vellum-engine-probe>
            -DAPP=$<TARGET_BUNDLE_DIR:${_plugin}_AUv3Host>
            -DNAME=${_plugin}
            -DTYPE=aufx -DSUBTYPE=${_code} -DMANUFACTURER=PlEu
            -DEXPECT=${_expect}
            -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/engine-editor-${_expect}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/check_engine_editor.cmake)
    # The AU v3 controller opens no editor under CI, PULP_HEADLESS,
    # PULP_TEST_MODE or PULP_DISABLE_PLUGIN_EDITOR; the probe opens it in an
    # off-screen window.
    set_tests_properties(vellum-auv3-engine-editor-${_expect} PROPERTIES
        LABELS pulp-vellum TIMEOUT 120
        ENVIRONMENT_MODIFICATION
            "CI=unset:;PULP_HEADLESS=unset:;PULP_TEST_MODE=unset:;PULP_DISABLE_PLUGIN_EDITOR=unset:")
    if(_expect STREQUAL "scripted")
        # Negative control: with the view in no window the host presents no
        # frame, and the probe must fail on its capture bound rather than pass.
        add_test(NAME vellum-auv3-engine-editor-no-window-control
            COMMAND ${CMAKE_COMMAND}
                -DCODESIGN=${_pulp_auv3_codesign}
                -DPROBE=$<TARGET_FILE:pulp-test-auv3-vellum-engine-probe>
                -DAPP=$<TARGET_BUNDLE_DIR:${_plugin}_AUv3Host>
                -DNAME=${_plugin}
                -DTYPE=aufx -DSUBTYPE=${_code} -DMANUFACTURER=PlEu
                -DEXPECT=${_expect} -DPROBE_MODE=no-window
                -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/engine-editor-no-window
                -P ${CMAKE_CURRENT_SOURCE_DIR}/check_engine_editor.cmake)
        set_tests_properties(vellum-auv3-engine-editor-no-window-control PROPERTIES
            LABELS pulp-vellum TIMEOUT 120
            PASS_REGULAR_EXPRESSION "auv3-vellum-engine-probe: no frame presented within 10 s"
            ENVIRONMENT_MODIFICATION
                "CI=unset:;PULP_HEADLESS=unset:;PULP_TEST_MODE=unset:;PULP_DISABLE_PLUGIN_EDITOR=unset:")
    endif()
    if(_expect STREQUAL "scripted" AND CMAKE_NM)
        # The framework holds the Vellum scripted editor and none of Pulp's
        # own view stack.
        add_test(NAME vellum-auv3-engine-route-scripted
            COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM}
                "-DBINARY=$<TARGET_FILE:${_plugin}_AUv3Framework>" -DROUTE=vellum
                -P ${PULP_ROOT_DIR}/test/fixtures/ui_script_plugin/check_vellum_route.cmake)
        set_tests_properties(vellum-auv3-engine-route-scripted PROPERTIES
            LABELS pulp-vellum TIMEOUT 60)
    endif()
endwhile()

# The control for the view-free frameworks above: in the default build an AUv3
# whose editor is Pulp's own (here a Pulp UI_SCRIPT editor) still links Pulp's
# view stack, ViewBridge and the scripted editor builder into its framework.
# The in-tree Vellum UI mode refuses Pulp's own editor, so it retires this
# control by name (PulpVellumUiInTreeTests.cmake).
pulp_test_retired_in_vellum_mode(vellum-auv3-legacy-editor-route _pulp_auv3_legacy_retired)
if(NOT _pulp_auv3_legacy_retired AND CMAKE_NM)
    set(PULP_AUV3_ENTRY_SOURCE ${PULP_ROOT_DIR}/examples/pulp-gain/au_v3_entry.cpp)
    pulp_add_plugin(PulpAuv3LegacyEditor
        UI_SCRIPT         ui/main.js
        FORMATS           AUv3
        PLUGIN_NAME       "PulpAuv3LegacyEditor"
        BUNDLE_ID         "dev.pulp.test.legacy-auv3-editor"
        MANUFACTURER      "Pulp"
        VERSION           "1.0.0"
        CATEGORY          Effect
        PLUGIN_CODE       "PAvL"
        MANUFACTURER_CODE "PlEu")
    unset(PULP_AUV3_ENTRY_SOURCE)
    target_include_directories(PulpAuv3LegacyEditor_Core INTERFACE ${PULP_ROOT_DIR}/examples/pulp-gain)
    if(TARGET PulpAuv3LegacyEditor_AUv3Framework)
        add_test(NAME vellum-auv3-legacy-editor-route
            COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM}
                "-DBINARY=$<TARGET_FILE:PulpAuv3LegacyEditor_AUv3Framework>" -DROUTE=legacy
                -P ${PULP_ROOT_DIR}/test/fixtures/ui_script_plugin/check_vellum_route.cmake)
        set_tests_properties(vellum-auv3-legacy-editor-route PROPERTIES
            LABELS pulp-vellum TIMEOUT 60)
    endif()
endif()
