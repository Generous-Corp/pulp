# PulpTone — oscillator synth with MIDI input
# Validates: audio output, MIDI handling, note-on/off, polyphony, envelopes
# Uses pulp_add_plugin() for all format targets

# ── Tests ──────────────────────────────────────────────────────────────────
if(PULP_BUILD_TESTS)
    add_executable(pulp-tone-test test_pulp_tone.cpp)
    target_link_libraries(pulp-tone-test PRIVATE pulp::format Catch2::Catch2WithMain)
    target_include_directories(pulp-tone-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    catch_discover_tests(pulp-tone-test)
endif()

# ── Plugin (all formats) ──────────────────────────────────────────────────
pulp_add_plugin(PulpTone
    FORMATS         VST3 AU CLAP Standalone
    PLUGIN_NAME     "PulpTone"
    BUNDLE_ID       "com.pulp.tone"
    MANUFACTURER    "Pulp"
    VERSION         "1.0.0"
    CATEGORY        Instrument
    PLUGIN_CODE     "PTon"
    MANUFACTURER_CODE "Pulp"
)

option(PULP_BUILD_VELLUM_PRODUCT_SMOKE "Enable the hosted Vellum PulpTone smoke targets" OFF)
if(PULP_BUILD_VELLUM_PRODUCT_SMOKE)
    if(NOT (WIN32 OR APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
       OR NOT (PULP_UI_FROM_VELLUM_IN_TREE AND PULP_EDITOR_AUTOMATION_EXTENSION
               AND PULP_BUILD_TESTS AND PULP_ENABLE_GPU))
        message(FATAL_ERROR
            "The Vellum product smoke requires Windows, Linux or Apple, Vellum UI, editor automation, tests and GPU")
    endif()
    if(NOT TARGET PulpTone_CLAP OR NOT TARGET pulp-cli)
        message(FATAL_ERROR "The Vellum product smoke requires PulpTone_CLAP and pulp-cli")
    endif()
    add_executable(pulp-tone-editor-probe EXCLUDE_FROM_ALL
        "${CMAKE_SOURCE_DIR}/test/fixtures/create_templates_in_tree/clap_editor_probe.cpp")
    target_include_directories(pulp-tone-editor-probe PRIVATE
        "${CMAKE_SOURCE_DIR}/core/format/include")
    target_link_libraries(pulp-tone-editor-probe PRIVATE clap ${CMAKE_DL_LIBS})
    add_executable(pulp-tone-clap-render-probe EXCLUDE_FROM_ALL clap_render_probe.cpp)
    target_link_libraries(pulp-tone-clap-render-probe PRIVATE
        pulp::format-core pulp::host pulp::audio-analysis)
    file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/pulp-tone-smoke-$<CONFIG>.txt"
        CONTENT "$<TARGET_FILE:PulpTone_CLAP>\n$<TARGET_FILE:pulp-tone-editor-probe>\n$<TARGET_FILE:pulp-tone-clap-render-probe>\n$<TARGET_FILE:pulp-cli>\n")
endif()

# ── Validation Tests ──────────────────────────────────────────────────────

if(PULP_HAS_CLAP AND APPLE)
    add_test(
        NAME clap-dlopen-PulpTone
        COMMAND bash -c "python3 -c \"import ctypes; ctypes.CDLL('${CMAKE_BINARY_DIR}/CLAP/PulpTone.clap/Contents/MacOS/PulpTone'); print('OK')\""
    )
    set_tests_properties(clap-dlopen-PulpTone PROPERTIES LABELS "validation;clap" TIMEOUT 10)
endif()

if(APPLE AND PULP_HAS_AUSDK)
    add_test(
        NAME auval-PulpTone
        COMMAND ${CMAKE_COMMAND} -E env
            bash "${CMAKE_SOURCE_DIR}/tools/ci/run-auval-component.sh"
                "${CMAKE_BINARY_DIR}/AU/PulpTone.component" aumu PTon Pulp
    )
    set_tests_properties(auval-PulpTone PROPERTIES
        LABELS "validation;au"
        TIMEOUT 90
        RESOURCE_LOCK pulp_au_discovery
        SKIP_RETURN_CODE 77
        ENVIRONMENT "PULP_DISABLE_PLUGIN_EDITOR=1;PULP_HEADLESS=1;PULP_TEST_MODE=1")
endif()

if(PULP_HAS_VST3)
    _pulp_find_pluginval(PLUGINVAL)
    if(PLUGINVAL)
        add_test(
            NAME pluginval-PulpTone-VST3
            COMMAND ${PLUGINVAL} --validate ${CMAKE_BINARY_DIR}/VST3/PulpTone.vst3 --strictness-level 5 --timeout-ms 10000
        )
        set_tests_properties(pluginval-PulpTone-VST3 PROPERTIES
            LABELS "validation;vst3"
            TIMEOUT 30
            ENVIRONMENT "PULP_DISABLE_PLUGIN_EDITOR=1;PULP_HEADLESS=1;PULP_TEST_MODE=1")
    endif()
endif()
