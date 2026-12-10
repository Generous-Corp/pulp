# Creative Timeline model, playback, host-binding, architecture, and example
# validation. Keeping these registrations together prevents timeline changes
# from invalidating evidence bundles owned by unrelated subsystems.

# Grouped executables for this manifest (pulp_add_test_group in
# tools/cmake/PulpTestSuite.cmake): each member keeps its own registration,
# labels and properties; only the binary behind them is shared. Members are
# grouped by the compile line they already had: pulp::timeline, the
# pulp::playback line (pulp::dawproject-import adds nothing to it), the
# pulp::timeline-editor line, the pulp::timeline-view line and the
# timeline-session example sources. A suite stays on its own when it needs its
# own process or compile line: the RT allocation probes and RT-intercept suites
# (harness/rt_allocation_probe.cpp, native_components/rt_intercept_test_support.cpp),
# the fixture-runner CLI (spawns $<TARGET_FILE:pulp-fixture-runner>), the
# phase1 examples, the document fuzz replay (built by name in
# timeline-fuzz.yml), the project-package suites (their target names are
# checked by the compile-out fixture), the performance-labelled scale suite,
# and suites whose library set no sibling shares.
pulp_add_test_group(pulp-test-group-timeline LIBRARIES pulp::timeline)
pulp_add_test_group(pulp-test-group-timeline-playback
    LIBRARIES pulp::playback pulp::dawproject-import)
pulp_add_test_group(pulp-test-group-timeline-editor
    LIBRARIES pulp::timeline-editor pulp::timeline)
pulp_add_test_group(pulp-test-group-timeline-view
    LIBRARIES pulp::timeline-view pulp::timeline-editor pulp::timeline pulp::view
        pulp::canvas)
pulp_add_test_group(pulp-test-group-timeline-session
    LIBRARIES pulp::playback pulp::timeline pulp::timebase
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/examples/timeline-session)

pulp_add_test_suite(pulp-test-timeline-model GROUP pulp-test-group-timeline
    SOURCES test_timeline_model.cpp test_timeline_device_placement.cpp
        test_timeline_automation_attachment.cpp
        test_timeline_note_modifiers.cpp
        test_timeline_take_comp.cpp
    LIBRARIES pulp::timeline)
# Modulation asserts against the interchange census as well as the model, so it
# is its own suite rather than a source in the model one: the census is what
# proves a macro's fan-out is observable rather than merely stored.
pulp_add_test_suite(pulp-test-timeline-modulation
    SOURCES test_timeline_modulation.cpp
    LIBRARIES pulp::timeline pulp::interchange)
pulp_add_test_suite(pulp-test-timeline-dawproject-import GROUP pulp-test-group-timeline-playback
    SOURCES test_timeline_dawproject_import.cpp
        test_timeline_dawproject_import_runtime.cpp
    LIBRARIES pulp::playback pulp::dawproject-import
    COMPILE_DEFINITIONS PULP_TIMELINE_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/timeline")

# Bounded DAWproject export. Registered with the dawproject subsystem rather
# than the interchange hub: a format adapter owns its own tests, and this one
# needs the importer as its round-trip oracle.
pulp_add_test_suite(pulp-test-dawproject-export
    SOURCES test_dawproject_export.cpp
    LIBRARIES pulp::dawproject-export pulp::dawproject-import pulp::interchange
        pulp::timeline)
# pulp::midi supplies the shared MIDI 2.0 velocity scaling the SMF interop
# module reimplements under its -fno-exceptions contract; linking it here keeps
# the two provably in agreement.
pulp_add_test_suite(pulp-test-timeline-smf
    SOURCES test_timeline_smf.cpp
    LIBRARIES pulp::smf-interop pulp::midi)
pulp_add_test_suite(pulp-test-smf-interchange
    SOURCES test_smf_interchange.cpp
    LIBRARIES pulp::smf-interchange pulp::smf-interop pulp::interchange
    INCLUDE_DIRS ${choc_SOURCE_DIR})
pulp_add_test_suite(pulp-test-timeline-production-mode GROUP pulp-test-group-timeline
    SOURCES test_timeline_production_mode.cpp
    LIBRARIES pulp::timeline)
# SequencerUiHost is the editor rung's only coupling toward playback, so the
# link list is part of what this suite proves: it names the editor interface and
# the document model, and never pulp::playback. A member of the interface that
# grew into an engine type would fail to build here.
pulp_add_test_suite(pulp-test-sequencer-ui-host GROUP pulp-test-group-timeline-editor
    SOURCES test_sequencer_ui_host.cpp test_timeline_grid_lines.cpp test_timeline_snap_grid.cpp
            test_timeline_viewport_projection.cpp
    LIBRARIES pulp::timeline-editor pulp::timeline)
# Names both rungs at once, which neither rung may do for itself. The link list
# is the point: standing above the transport and the editor is what makes "both
# describe a loop with one type" a statement the build checks, rather than a
# claim two headers make separately and can drift apart on.
pulp_add_test_suite(pulp-test-timebase-loop-region
    LIBRARIES pulp::playback pulp::timeline-editor pulp::timeline)
pulp_add_test_suite(pulp-test-playback-production
    SOURCES test_playback_production_class.cpp
        test_playback_buffered_content_source.cpp
        test_playback_generated_event_source.cpp
        $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
        $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::playback pulp::audio pulp::timeline pulp::native-components
        ${CMAKE_DL_LIBS}
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)
# Links the view layer as well: the mouse/touch parity fixture drives the
# device-dependent hit metrics through the pointer-neutral intent seam. That
# link is the test's alone — it stands where a front-end stands, above both
# rungs, and is exactly what neither pulp::timeline-editor nor pulp::timeline
# is allowed to name.
# The track channel stands beside the clip one rather than inside it, so the two
# are proven by separate suites: a link list naming only the editor rung and the
# document model is what shows an arranger needs no view layer to rearrange
# tracks, unlike the clip parity fixture below.
pulp_add_test_suite(pulp-test-timeline-track-edit-intents GROUP pulp-test-group-timeline-editor
    SOURCES test_timeline_track_edit_intents.cpp
    LIBRARIES pulp::timeline-editor pulp::timeline)
pulp_add_test_suite(pulp-test-timeline-edit-intents
    SOURCES test_timeline_edit_intents.cpp
    LIBRARIES pulp::timeline-editor pulp::timeline pulp::view)
# The editor rung predicts a ceiling the document model enforces, so the two must
# be named together: the prediction is only worth anything if a real session
# refuses at exactly the step it names. Linking the model alone would leave the
# prediction untested, and the editor alone could not reach a session at all.
pulp_add_test_suite(pulp-test-timeline-gesture-budget GROUP pulp-test-group-timeline-editor
    SOURCES test_timeline_gesture_budget.cpp
    LIBRARIES pulp::timeline-editor pulp::timeline)
# The arranger rung. It links pulp::timeline-view and nothing from playback or
# project_package: the acceptance vehicle here is a serialize round trip, which
# is what makes the editor stack usable without a package format underneath it.
pulp_add_test_suite(pulp-test-timeline-arranger-view GROUP pulp-test-group-timeline-view
    SOURCES test_timeline_arranger_view.cpp
    LIBRARIES pulp::timeline-view pulp::timeline-editor pulp::timeline pulp::view
        pulp::canvas)
# The piano roll: the same rung as the arranger, over one MIDI clip's notes.
# Its acceptance vehicle is likewise a serialize round trip, so the editor stack
# is proven durable without a package format underneath it.
pulp_add_test_suite(pulp-test-timeline-piano-roll-view GROUP pulp-test-group-timeline-view
    SOURCES test_timeline_piano_roll_view.cpp
    LIBRARIES pulp::timeline-view pulp::timeline-editor pulp::timeline pulp::view
        pulp::canvas)
pulp_add_test_suite(pulp-test-timeline-automation-curve GROUP pulp-test-group-timeline LIBRARIES pulp::timeline)
pulp_add_test_suite(pulp-test-timeline-automation-lane GROUP pulp-test-group-timeline LIBRARIES pulp::timeline)
pulp_add_test_suite(pulp-test-playback-transport
    SOURCES test_playback_transport.cpp test_playback_transport_epoch.cpp
        $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
        $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::playback pulp::format ${CMAKE_DL_LIBS}
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)
pulp_add_test_suite(pulp-test-playback-metronome
    LIBRARIES pulp::playback pulp::host)
pulp_add_test_suite(pulp-test-playback-capture-engine
    SOURCES test_playback_capture_engine.cpp test_playback_recording_commit.cpp
        test_playback_automation_recording.cpp
        $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
        $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::playback pulp::native-components ${CMAKE_DL_LIBS}
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)
if(TARGET pulp::project-package)
    target_sources(pulp-test-playback-capture-engine PRIVATE
        test_playback_recording_coordinator.cpp)
    target_link_libraries(pulp-test-playback-capture-engine PRIVATE pulp::host pulp::project-package)
endif()
pulp_add_test_suite(pulp-test-standalone-recording
    SOURCES test_standalone_recording.cpp
        $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
        $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::standalone pulp::playback pulp::native-components ${CMAKE_DL_LIBS}
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)
pulp_add_test_suite(pulp-test-playback-program-wire
    SOURCES test_playback_program_wire.cpp
        $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
        $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::playback pulp::native-components ${CMAKE_DL_LIBS}
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)
pulp_add_test_suite(pulp-test-playback-external-sync GROUP pulp-test-group-timeline-playback
    SOURCES test_playback_external_sync.cpp
    LIBRARIES pulp::playback)
pulp_add_test_suite(pulp-test-playback-tempo-sync GROUP pulp-test-group-timeline-playback
    SOURCES test_playback_tempo_sync.cpp
    LIBRARIES pulp::playback)

# The SDK-present lane is always visible in ctest. A stock build returns 77 and
# is reported as SKIPPED with the exact opt-in knobs; an SDK-enabled build links
# and executes the real adapter instead of silently omitting the test.
add_executable(pulp-test-ableton-link-sdk test_ableton_link_sdk.cpp)
if(TARGET pulp::ableton-link)
    target_link_libraries(pulp-test-ableton-link-sdk PRIVATE pulp::ableton-link)
else()
    target_link_libraries(pulp-test-ableton-link-sdk PRIVATE pulp::playback)
endif()
add_test(NAME playback-ableton-link-sdk-present COMMAND pulp-test-ableton-link-sdk)
set_tests_properties(playback-ableton-link-sdk-present PROPERTIES
    LABELS "playback;vendor-sdk"
    SKIP_RETURN_CODE 77)
pulp_add_test_suite(pulp-test-playback-program
    SOURCES test_playback_program.cpp
        $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
        $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::playback pulp::native-components ${CMAKE_DL_LIBS}
    COMPILE_DEFINITIONS
        $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>
        $<$<BOOL:${PULP_SANITIZER}>:PULP_TEST_WITH_SANITIZER=1>)
pulp_add_test_suite(pulp-test-timeline-nesting
    SOURCES test_timeline_nesting_model.cpp
        test_timeline_nesting_playback.cpp
        harness/rt_allocation_probe.cpp
    LIBRARIES pulp::playback pulp::audio-analysis pulp::audio pulp::timeline pulp::timebase
        pulp::runtime)
if(PULP_BENCHMARK)
    set(PULP_TIMELINE_SCALE_SANITIZED OFF)
    if(PULP_SANITIZER OR CMAKE_CXX_FLAGS MATCHES "(^|[ ;])-fsanitize")
        set(PULP_TIMELINE_SCALE_SANITIZED ON)
    endif()
    pulp_add_test_suite(pulp-test-timeline-scale
        SOURCES test_timeline_scale.cpp
        LIBRARIES pulp::playback
        LABELS performance
        # The growth cases run each scale operation at two sizes, several
        # rounds, so the suite costs a few times what a single-size pass did.
        TIMEOUT 900
        COMPILE_DEFINITIONS
            $<$<BOOL:${PULP_TIMELINE_SCALE_SANITIZED}>:PULP_TEST_WITH_SANITIZER=1>)
endif()
pulp_add_test_suite(pulp-test-playback-note-renderer
    SOURCES test_playback_note_renderer.cpp
        test_playback_note_modifiers.cpp
        test_playback_event_pdc.cpp
        $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
        $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::playback pulp::native-components ${CMAKE_DL_LIBS}
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)
pulp_add_test_suite(pulp-test-playback-audio-renderer
    SOURCES test_playback_audio_renderer.cpp
        test_playback_audio_asset_decode.cpp
        test_playback_audio_renderer_conversion.cpp
        test_playback_offline_stretch.cpp
        test_playback_stretch_lifecycle.cpp
        test_playback_realtime_stretch_state_bank.cpp
        test_playback_track_freeze.cpp
        test_playback_track_mixer.cpp
        $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
        $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::playback pulp::audio-analysis pulp::audio pulp::timeline pulp::timebase
        pulp::runtime pulp::native-components ${CMAKE_DL_LIBS}
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)
pulp_test_data(pulp-test-playback-audio-renderer SOURCES test_playback_audio_asset_decode.cpp
    PATHS test/fixtures/fuzz/audio-decoder)
pulp_add_test_suite(pulp-test-playback-continuous-host-clock
    SOURCES test_playback_continuous_host_clock.cpp
        $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
        $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::playback pulp::format pulp::audio-analysis pulp::native-components ${CMAKE_DL_LIBS}
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)
pulp_add_test_suite(pulp-test-playback-host-callback-continuity
    SOURCES test_playback_host_callback_continuity.cpp
        $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
        $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::playback pulp::audio-analysis pulp::native-components ${CMAKE_DL_LIBS}
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)
pulp_add_test_suite(pulp-test-playback-automation-cursor
    SOURCES test_playback_automation_cursor.cpp
        $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
        $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::playback pulp::native-components ${CMAKE_DL_LIBS}
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)
pulp_add_test_suite(pulp-test-playback-track-automation-program GROUP pulp-test-group-timeline-playback
    SOURCES test_playback_track_automation_program.cpp
    LIBRARIES pulp::playback)
pulp_add_test_suite(pulp-test-playback-track-automation-renderer
    SOURCES test_playback_track_automation_renderer.cpp
        $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
        $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::playback pulp::native-components ${CMAKE_DL_LIBS}
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)
pulp_add_test_suite(pulp-test-playback-clip-launch
    SOURCES test_playback_clip_launch.cpp
        $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
        $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::playback pulp::native-components ${CMAKE_DL_LIBS}
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)

if(Python3_Interpreter_FOUND)
    add_test(NAME timeline-transaction-launcher-complexity
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/verify_timeline_transaction_launcher_complexity.py
            ${CMAKE_SOURCE_DIR}/core/timeline/src/transaction_scene_internal.cpp)
    add_test(NAME timeline-transaction-launcher-complexity-mutation-control
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/verify_timeline_transaction_launcher_complexity.py
            --self-test)
    add_test(NAME timeline-launcher-bulk-build-contract
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/verify_timeline_launcher_resource_contract.py
            --launcher-source
            ${CMAKE_SOURCE_DIR}/core/timeline/src/sequence_scene_internal.cpp)
    add_test(NAME timeline-launcher-retained-size-contract
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/verify_timeline_launcher_resource_contract.py
            --command-source
            ${CMAKE_SOURCE_DIR}/core/timeline/src/command.cpp)
    add_test(NAME timeline-launcher-resource-contract-mutation-control
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/verify_timeline_launcher_resource_contract.py
            --self-test)
    add_test(NAME timeline-live-capture-verifier-self-test
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/verify_timeline_live_capture.py
            --self-test)
    add_test(NAME timeline-live-capture-hardware
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/verify_timeline_live_capture.py)
    set_tests_properties(timeline-live-capture-hardware PROPERTIES
        LABELS "hardware;validation"
        SKIP_RETURN_CODE 77)
    add_test(NAME timeline-sync-soak-verifier-self-test
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/verify_timeline_sync_soak.py
            --self-test)
    add_test(NAME timeline-sync-hardware-soak
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/verify_timeline_sync_soak.py)
    set_tests_properties(timeline-sync-hardware-soak PROPERTIES
        LABELS "hardware;validation"
        SKIP_RETURN_CODE 77)
endif()

pulp_add_test_suite(pulp-test-timeline-commands GROUP pulp-test-group-timeline
    SOURCES test_timeline_commands.cpp test_timeline_automation_commands.cpp
        test_timeline_take_commands.cpp test_timeline_track_freeze.cpp
        test_timeline_marker_commands.cpp test_timeline_track_mixer.cpp
        test_timeline_track_commands.cpp
    LIBRARIES pulp::timeline)
pulp_add_test_suite(pulp-test-timeline-transactions GROUP pulp-test-group-timeline LIBRARIES pulp::timeline)
pulp_add_test_suite(pulp-test-timeline-writer-capabilities GROUP pulp-test-group-timeline LIBRARIES pulp::timeline)
pulp_add_test_suite(pulp-test-timeline-note-transform GROUP pulp-test-group-timeline LIBRARIES pulp::timeline)
pulp_add_test_suite(pulp-test-timeline-journal
    SOURCES test_timeline_journal.cpp test_timeline_file_journal.cpp
        harness/rt_allocation_probe.cpp
    LIBRARIES pulp::timeline)
pulp_add_test_suite(pulp-test-timeline-undo GROUP pulp-test-group-timeline LIBRARIES pulp::timeline)
pulp_add_test_suite(pulp-test-timeline-schema-registry GROUP pulp-test-group-timeline LIBRARIES pulp::timeline)
pulp_add_test_suite(pulp-test-timeline-schema-codegen GROUP pulp-test-group-timeline LIBRARIES pulp::timeline)
if(PULP_ENABLE_PROJECT_PACKAGE)
    pulp_add_test_suite(pulp-test-timeline-agent
        SOURCES test_timeline_agent.cpp
        LIBRARIES pulp::tool-timeline pulp::audio pulp::timeline)
    pulp_test_data(pulp-test-timeline-agent PATHS test/fixtures/fuzz/audio-decoder)
    # The render verb's side of the offline-render contract: its output must
    # equal a direct library render, and every renderer outcome must reach the
    # caller as its own message. Separate from the agent suite because it
    # reaches into the tool's internals and links the host graph.
    pulp_add_test_suite(pulp-test-timeline-cli-offline-render
        SOURCES test_timeline_cli_offline_render.cpp
        LIBRARIES pulp::tool-timeline pulp::host pulp::playback pulp::audio pulp::timeline
            pulp::runtime)
    if(NOT ANDROID AND NOT IOS AND PULP_ENABLE_GPU AND PROJECT_IS_TOP_LEVEL)
        pulp_bind_cli_shellout_target(pulp-test-timeline-cli-offline-render)
        target_link_libraries(pulp-test-timeline-cli-offline-render PRIVATE pulp::platform)
        if(Python3_Interpreter_FOUND)
            find_program(PULP_TIMELINE_TEST_NODE NAMES node nodejs)
        endif()
        if(Python3_Interpreter_FOUND AND PULP_TIMELINE_TEST_NODE)
            target_compile_definitions(pulp-test-timeline-cli-offline-render PRIVATE
                PULP_TIMELINE_TEST_PYTHON="${Python3_EXECUTABLE}"
                PULP_TIMELINE_TEST_NODE="${PULP_TIMELINE_TEST_NODE}"
                PULP_TIMELINE_TEST_MCP="$<TARGET_FILE:pulp-mcp>")
            pulp_test_data(pulp-test-timeline-cli-offline-render PATHS
                core/timeline/schema/timeline_schema.json
                core/timeline/tools/schema_js_emit.py
                core/timeline/tools/schema_mcp_emit.py
                core/timeline/tools/test_schema_js_emit.py)
            pulp_test_spawns(pulp-test-timeline-cli-offline-render pulp-cli pulp-mcp)
        else()
            pulp_test_spawns(pulp-test-timeline-cli-offline-render pulp-cli)
        endif()
    endif()
    if(PULP_ENABLE_INSPECTOR)
        # The live mutable-document control surface driven end to end over a real
        # DocumentSession. It links the offline writer-profile library as well as
        # the broker so each refusal is asserted from both sides in one vocabulary:
        # the session's own ConflictCode and the broker's projection of it.
        pulp_add_test_suite(pulp-test-control-timeline-document-session
            SOURCES test_control_timeline_document_session.cpp
            LIBRARIES pulp::inspect-runtime pulp::inspect-control pulp::tool-timeline
                pulp::timeline
            LABELS "inspect;control;timeline;document-session")
    endif()
endif()
# The chord/scale context lane plus the compile-context subscription contract
# it carries: the document type, its schema migrations, and the read side that
# only resolves context a renderer declared.
pulp_add_test_suite(pulp-test-timeline-context-lane GROUP pulp-test-group-timeline
    SOURCES test_timeline_context_lane.cpp
    LIBRARIES pulp::timeline)
# The intensity context lane on the same contract: its validation and curve
# resolution, the read side that resolves it only for a renderer that declared
# Dynamics, and the rebuild paths that must carry it.
pulp_add_test_suite(pulp-test-timeline-dynamics-lane GROUP pulp-test-group-timeline
    SOURCES test_timeline_dynamics_lane.cpp
    LIBRARIES pulp::timeline)
# The clip-scoped controller/expression lane commands: insert, remove, and the
# gated point edit, plus the authority split that lets a non-destructive writer
# author and edit a stream without being able to abandon one.
pulp_add_test_suite(pulp-test-timeline-midi-expression-commands GROUP pulp-test-group-timeline
    SOURCES test_timeline_midi_expression_commands.cpp
    LIBRARIES pulp::timeline)
# Document tuning on both its owners, and the region edit that makes a section
# role correctable by the writer profile that authored it.
pulp_add_test_suite(pulp-test-timeline-tuning-region-commands GROUP pulp-test-group-timeline
    SOURCES test_timeline_tuning_region_commands.cpp
    LIBRARIES pulp::timeline)
# Track-owned modulation sources and macros: the insert/remove pair, the whole
# value gate, the narrow position gate beside it, and the identity pinning that
# keeps a Modify from performing the removal a proposal writer is denied.
pulp_add_test_suite(pulp-test-timeline-modulation-commands GROUP pulp-test-group-timeline
    SOURCES test_timeline_modulation_commands.cpp
    LIBRARIES pulp::timeline)
# The connections those sources drive: the insert/remove pair, the whole-route
# gate that covers the bypass as well as the depth, the source reference a route
# may not dangle or mistype, and the identity pinning that keeps a Modify from
# performing the removal a proposal writer is denied.
pulp_add_test_suite(pulp-test-timeline-modulation-route-commands GROUP pulp-test-group-timeline
    SOURCES test_timeline_modulation_route_commands.cpp
    LIBRARIES pulp::timeline)
# The groove a sequence plays with, carried on the same contract: the swing and
# step-table transform, the document type and its migrations, and the read side
# that resolves a groove only for a renderer that declared it.
pulp_add_test_suite(pulp-test-timeline-groove GROUP pulp-test-group-timeline
    SOURCES test_timeline_groove.cpp
    LIBRARIES pulp::timeline)
# The invalidation side of the same contract, driven through the real program
# compiler so "did not recompile" is observed rather than assumed.
pulp_add_test_suite(pulp-test-playback-compile-context GROUP pulp-test-group-timeline-playback
    SOURCES test_playback_compile_context.cpp
    LIBRARIES pulp::playback)
pulp_add_test_suite(pulp-test-playback-chord-pattern-renderer GROUP pulp-test-group-timeline-playback
    SOURCES test_playback_chord_pattern_renderer.cpp
    LIBRARIES pulp::playback)
pulp_add_test_suite(pulp-test-timeline-persistence GROUP pulp-test-group-timeline
    SOURCES test_timeline_persistence.cpp
        test_timeline_automation_persistence.cpp
        test_timeline_asset_loop_info.cpp
        test_timeline_command_persistence.cpp
        test_timeline_device_placement_persistence.cpp
        test_timeline_midi_content.cpp
        test_timeline_note_modifier_persistence.cpp
        test_timeline_marker_persistence.cpp
        test_timeline_session_persistence.cpp
        test_timeline_persistence_limits.cpp
        test_timeline_persistence_registry.cpp
        test_timeline_release_serialization.cpp
        test_timeline_take_comp_persistence.cpp
        test_timeline_tuning.cpp
    LIBRARIES pulp::timeline
    COMPILE_DEFINITIONS PULP_TIMELINE_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/timeline")
pulp_add_test_suite(pulp-test-timeline-replay-golden GROUP pulp-test-group-timeline-playback
    SOURCES test_timeline_replay_golden.cpp
    LIBRARIES pulp::playback
    COMPILE_DEFINITIONS PULP_TIMELINE_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/timeline")

# Transport-aware offline render (P1-7). Separate suite rather than a case in
# the binding suite: it drives its own MasterTransport across a whole region and
# compares full bounces, so it is slow relative to the per-block binding cases
# and benefits from failing on its own.
pulp_add_test_suite(pulp-test-timeline-offline-renderer
    SOURCES test_timeline_offline_renderer.cpp
    LIBRARIES pulp::host pulp::sequence
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)

pulp_add_test_suite(pulp-test-timeline-monitor-session
    SOURCES test_timeline_monitor_session.cpp
    LIBRARIES pulp::host
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)

add_test(NAME cmake-installed-monitor-click-consumer
    COMMAND ${CMAKE_COMMAND}
        "-DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}"
        "-DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}"
        "-DPULP_PARENT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
        "-DPULP_PARENT_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
        "-DPULP_PARENT_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}"
        "-DPULP_PARENT_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
        "-DPULP_PARENT_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
        "-DPULP_PARENT_SANITIZER=${PULP_SANITIZER}"
        "-DPULP_PARENT_INSTRUMENTATION_CXX_FLAGS=${PULP_INSTRUMENTATION_CXX_FLAGS}"
        "-DPULP_PARENT_INSTRUMENTATION_LINKER_FLAGS=${PULP_INSTRUMENTATION_LINKER_FLAGS}"
        -P "${CMAKE_CURRENT_LIST_DIR}/test_installed_monitor_click_consumer.cmake")

pulp_add_test_suite(pulp-test-timeline-graph-binding
    SOURCES test_timeline_graph_binding.cpp
        test_timeline_event_device_chain.cpp
        test_timeline_event_pdc_admission.cpp
        test_timeline_graph_automation_delivery.cpp
        test_timeline_graph_binding_lifecycle.cpp
        test_timeline_graph_binding_publication.cpp
        test_host_transport_projector.cpp
        test_sequence_processor.cpp
        test_sequence_stretch_alignment.cpp
        $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
        $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::host pulp::sequence pulp::native-components ${CMAKE_DL_LIBS}
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)

# MIDI controller -> parameter value scaling, and the DoD proof that a hardware
# CC maps to any parameter with zero driver code. The routing/learn foundation
# lives in core/state (pulp::state); the proof links pulp::timeline to drive the
# engine's own DeviceParameterTarget parameter identity, showing the engine's
# automatable parameters are the same ParamID space the map already reaches.
pulp_add_test_suite(pulp-test-midi-parameter-map-scaling
    SOURCES test_midi_parameter_map_scaling.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::state pulp::timeline)

# The OSC counterpart of the same surface: an OSC address (literal or OSC 1.0
# wildcard pattern) binds to the same ParamID space, so a tablet control surface
# reaches the engine's DeviceParameterTarget parameters with zero driver code.
# The binding lives in core/osc (pulp::osc) because it needs the OSC address
# matcher; pulp::timeline is linked to drive the engine's own parameter identity.
pulp_add_test_suite(pulp-test-osc-parameter-map
    SOURCES test_osc_parameter_map.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::osc pulp::state pulp::timeline)

# The multitrack/PDC proof is also registered separately from the aggregate
# example suite. That keeps the Phase-2 gate independent of standalone-editor
# linkage and lets no-JS engine builds exercise the proof directly.
pulp_add_test_suite(pulp-test-timeline-multitrack-pdc
    SOURCES
        ${CMAKE_SOURCE_DIR}/examples/timeline-phase1/timeline_multitrack_arrangement.cpp
        ${CMAKE_SOURCE_DIR}/examples/timeline-phase1/test_timeline_multitrack_arrangement.cpp
        harness/rt_allocation_probe.cpp
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/examples/timeline-phase1
        ${CMAKE_SOURCE_DIR}/test
    LIBRARIES pulp::format pulp::host pulp::playback pulp::timeline
        pulp::timebase pulp::native-components ${CMAKE_DL_LIBS})

# Worked example (d): the clip-launching session. Engine-only (no pulp::host),
# so it exercises launch quantization, per-track provider arbitration, and the
# capture flatten on every platform the document model builds on.
pulp_add_test_suite(pulp-test-timeline-launch-session GROUP pulp-test-group-timeline-session
    SOURCES
        ${CMAKE_SOURCE_DIR}/examples/timeline-session/timeline_launch_session.cpp
        ${CMAKE_SOURCE_DIR}/examples/timeline-session/test_timeline_launch_session.cpp
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/examples/timeline-session
    LIBRARIES pulp::playback pulp::timeline pulp::timebase)

# Worked example (e): the full DAW-style project. Hybrid per-track arbitration,
# nested SequenceRef with one diverged copy, take lanes with a comp, an agent
# batch, and journal-backed autosave — all on one document.
pulp_add_test_suite(pulp-test-timeline-daw-project GROUP pulp-test-group-timeline-session
    SOURCES
        ${CMAKE_SOURCE_DIR}/examples/timeline-session/timeline_daw_project.cpp
        ${CMAKE_SOURCE_DIR}/examples/timeline-session/test_timeline_daw_project.cpp
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/examples/timeline-session
    LIBRARIES pulp::playback pulp::timeline pulp::timebase)

# The portable conformance runner over this corpus is built by
# core/interchange, which is configured on every platform — including the mobile
# lanes where this test directory is not added at all. Only the ctest wiring and
# the corpus itself live here; the corpus stays under test/ because it is the
# fixture data the rest of this suite already loads.
if(NOT TARGET pulp-fixture-runner)
    # Dropping these two registrations silently would remove the corpus gate
    # while every lane stayed green, which is the exact blindness the gate
    # exists to prevent. Fail the configure instead.
    message(FATAL_ERROR
        "pulp-fixture-runner is missing: core/interchange must be configured "
        "before test/ for the timeline fixture corpus gate to be registered.")
endif()
add_test(NAME timeline-fixture-corpus
    COMMAND pulp-fixture-runner --corpus "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/timeline")
# The runner reads the corpus it is handed; ctest runs it directly, so its own
# entry carries the read for a selector that keys on the program.
pulp_test_data(pulp-fixture-runner NO_DEFINE PATHS test/fixtures/timeline)

# The corpus run above proves the runner passes on a good corpus. It cannot
# prove the runner FAILS on a bad one, and a conformance gate that cannot go red
# is indistinguishable from no gate. This suite shells out to the binary against
# deliberately broken temporary corpora and asserts each exit code and message.
pulp_add_test_suite(pulp-test-fixture-runner-cli
    SOURCES test_fixture_runner_cli.cpp
    LIBRARIES pulp::platform)
add_dependencies(pulp-test-fixture-runner-cli pulp-fixture-runner)
target_compile_definitions(pulp-test-fixture-runner-cli PRIVATE
    PULP_FIXTURE_RUNNER_BINARY="$<TARGET_FILE:pulp-fixture-runner>"
    PULP_TIMELINE_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/timeline")

if(Python3_Interpreter_FOUND)
    # Playback is engine-core: format/host/view may consume it, but it may not
    # include or link back upward. The selftest proves every forbidden layer is
    # detected in both source includes and CMake linkage.
    add_test(NAME timeline-engine-dependency-floor COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/timeline_engine_dependency_floor_check.py")
    add_test(NAME timeline-engine-dependency-floor-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/timeline_engine_dependency_floor_check.py"
        --selftest)

    # A construct a user can author and the compiler then refuses leaves the
    # document unplayable with nothing saying so at authoring time, which is
    # worse than the construct not existing. Every such refusal must carry a
    # written reason and an owner. The selftest proves the check names a
    # refusal dropped from the allowlist, names a newly added one, still
    # passes a refusal that reads nothing a document can carry, and reads a
    # `case` label as the destination it is rather than as a raise while
    # still naming a refusal constructed in the arm's body.
    add_test(NAME playback-negative-capability COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/negative_capability_check.py"
        --repo-root "${CMAKE_SOURCE_DIR}")
    add_test(NAME playback-negative-capability-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/negative_capability_check.py"
        --selftest)

    add_test(NAME web-timeline-source-closure
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/web_timeline_source_closure_check.py
            --root ${CMAKE_SOURCE_DIR})
    add_test(NAME web-timeline-source-closure-selftest
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/test_web_timeline_source_closure_check.py)

    # Schema-drift gate: the committed manifest must match a fresh emission from
    # the registry. The selftest proves the gate catches a stale artifact.
    add_test(NAME timeline-schema-drift
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/schema_drift_check.py
            --artifact ${CMAKE_SOURCE_DIR}/core/timeline/schema/timeline_schema.json
            --emit-cmd $<TARGET_FILE:pulp-timeline-schema-emit>)
    add_test(NAME timeline-schema-drift-selftest
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/test_schema_drift_check.py)

    # TypeScript-type surface: a pure projection of the committed schema
    # manifest into a .d.ts, guarded by the same shared drift gate. The
    # committed .d.ts must match a fresh emission from the manifest; the
    # selftest proves the projection is complete and that the gate catches a
    # mutated artifact.
    add_test(NAME timeline-schema-ts-drift
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/schema_drift_check.py
            --artifact ${CMAKE_SOURCE_DIR}/core/timeline/schema/timeline_types.d.ts
            --emit-cmd "${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/core/timeline/tools/schema_ts_emit.py --manifest ${CMAKE_SOURCE_DIR}/core/timeline/schema/timeline_schema.json")
    add_test(NAME timeline-schema-ts-selftest
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/core/timeline/tools/test_schema_ts_emit.py)

    # CLI-verb surface: a pure projection of the committed schema manifest into a
    # verb/flag JSON table, guarded by the same shared drift gate. The committed
    # artifact must match a fresh emission from the manifest; the selftest proves
    # the projection is complete and that the gate catches a mutated artifact.
    add_test(NAME timeline-schema-cli-drift
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/schema_drift_check.py
            --artifact ${CMAKE_SOURCE_DIR}/core/timeline/schema/timeline_cli_verbs.json
            --emit-cmd "${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/core/timeline/tools/schema_cli_emit.py --manifest ${CMAKE_SOURCE_DIR}/core/timeline/schema/timeline_schema.json")
    add_test(NAME timeline-schema-cli-selftest
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/core/timeline/tools/test_schema_cli_emit.py)

    # JS-facade surface: a pure projection of the committed schema manifest into
    # a frozen ES module (the runtime-JS counterpart to the .d.ts), guarded by
    # the same shared drift gate. The committed module must match a fresh
    # emission from the manifest; the selftest proves the projection is complete
    # and that the gate catches a mutated artifact.
    add_test(NAME timeline-schema-js-drift
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/core/timeline/tools/test_schema_js_emit.py --check-drift)
    add_test(NAME timeline-schema-js-selftest
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/core/timeline/tools/test_schema_js_emit.py)

    # MCP tool-defs drift gate: same shared drift check, pointed at the MCP
    # projection's emitter + committed artifact.
    add_test(NAME timeline-mcp-drift
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/schema_drift_check.py
            --artifact ${CMAKE_SOURCE_DIR}/core/timeline/schema/timeline_mcp_tools.json
            --emit-cmd "${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/core/timeline/tools/schema_mcp_emit.py --manifest ${CMAKE_SOURCE_DIR}/core/timeline/schema/timeline_schema.json")
    add_test(NAME timeline-mcp-selftest
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/core/timeline/tools/test_schema_mcp_emit.py)
    add_test(NAME mcp-cpp-string-chunks-selftest
        COMMAND ${CMAKE_COMMAND} -P
            ${CMAKE_SOURCE_DIR}/test/cmake/test_pulp_cpp_string_chunks.cmake)

    # Corpus-coverage gate: every persisted pulp.timeline.sequence schema
    # version must carry at least one indexed document fixture. A schema bump
    # without one leaves a version the corpus can never exercise -- the v5 gap
    # stood unenforced for weeks. The selftest proves the gate goes red on a
    # synthetic corpus missing a version, on a version dir carrying only
    # non-document kinds, and on an unindexed fixture, and that operational
    # errors stay exit 2 rather than reading as coverage verdicts.
    add_test(NAME timeline-fixture-coverage
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/timeline_fixture_coverage_check.py)
    add_test(NAME timeline-fixture-coverage-selftest
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/test_timeline_fixture_coverage_check.py)
endif()

include(${CMAKE_SOURCE_DIR}/core/timeline/PulpTimelineSources.cmake)
pulp_resolve_timeline_sources(
    "${CMAKE_SOURCE_DIR}" _PULP_TIMELINE_NO_EXCEPTIONS_SOURCES)
add_library(pulp-test-timeline-no-exceptions OBJECT
    ${_PULP_TIMELINE_NO_EXCEPTIONS_SOURCES})
target_link_libraries(pulp-test-timeline-no-exceptions PRIVATE
    pulp::runtime pulp::timebase pulp::music)
target_include_directories(pulp-test-timeline-no-exceptions PRIVATE
    ${CMAKE_SOURCE_DIR}/core/timeline/include)
if(MSVC)
    target_compile_options(pulp-test-timeline-no-exceptions PRIVATE /EHs-c- /GR-)
else()
    target_compile_options(pulp-test-timeline-no-exceptions PRIVATE
        -fno-exceptions -fno-rtti)
endif()

# Compile the worked examples even when PULP_BUILD_EXAMPLES=OFF so ordinary PR
# and coverage lanes continue to exercise their real implementation sources.
add_executable(pulp-test-timeline-phase1-examples
    ${CMAKE_SOURCE_DIR}/examples/timeline-phase1/timeline_example_engine.cpp
    ${CMAKE_SOURCE_DIR}/examples/timeline-phase1/timeline_audio_player.cpp
    ${CMAKE_SOURCE_DIR}/examples/timeline-phase1/timeline_multitrack_arrangement.cpp
    ${CMAKE_SOURCE_DIR}/examples/timeline-phase1/timeline_step_pattern_content.cpp
    ${CMAKE_SOURCE_DIR}/examples/timeline-phase1/timeline_step_sequencer.cpp
    ${CMAKE_SOURCE_DIR}/examples/timeline-phase1/test_timeline_phase1_examples.cpp
    ${CMAKE_SOURCE_DIR}/examples/timeline-phase1/test_timeline_phase1_codec.cpp
    ${CMAKE_SOURCE_DIR}/examples/timeline-phase1/test_timeline_phase1_edits.cpp
    ${CMAKE_SOURCE_DIR}/examples/timeline-phase1/test_timeline_phase1_standalone.cpp
    ${CMAKE_SOURCE_DIR}/test/harness/rt_allocation_probe.cpp)
# test_timeline_multitrack_arrangement.cpp runs in pulp-test-timeline-multitrack-pdc
# above; the implementation source stays here so the example still compiles in
# this aggregate, but its cases must register under one ctest name only.
target_link_libraries(pulp-test-timeline-phase1-examples PRIVATE
    pulp::format pulp::host pulp::playback pulp::timeline pulp::timebase
    pulp::standalone Catch2::Catch2WithMain)
target_include_directories(pulp-test-timeline-phase1-examples PRIVATE
    ${CMAKE_SOURCE_DIR}/examples/timeline-phase1
    ${CMAKE_SOURCE_DIR}/test)
# A step-sequencer processor is about 400 KB, so a test case holding a few on
# its stack overflows the 1 MB main-thread stack MSVC links by default while
# passing under the 8 MB macOS default. Linking this binary with the Windows
# size makes the required macOS lane fail the same way.
if(APPLE)
    target_link_options(pulp-test-timeline-phase1-examples PRIVATE
        -Wl,-stack_size,0x100000)
endif()
catch_discover_tests(pulp-test-timeline-phase1-examples)
pulp_test_data(pulp-test-timeline-phase1-examples
    SOURCES ${CMAKE_SOURCE_DIR}/examples/timeline-phase1/test_timeline_phase1_examples.cpp
    PATHS test/fixtures/fuzz/audio-decoder)

# The Timeline API-contract checker only ever runs inside build-api-docs.sh,
# which needs Doxygen and therefore runs in the docs lanes rather than the test
# suite. That left the checker's own logic — the exemptions for internal
# namespaces, destructors, defaulted and deleted members, and the public-header
# path filter — with nothing asserting it still discriminates. An exemption that
# widens by accident turns the gate silent while every lane stays green.
#
# The self-test needs no Doxygen: it drives check() over synthetic compounddef
# XML and asserts both directions, so it belongs in the normal suite.
add_test(NAME timeline-api-docs-check-selftest
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tools/scripts/timeline_api_docs_check.py --self-test)

# Untrusted-document parsing. The oracles live in test/fuzz/ because two
# drivers share them: this deterministic replay, which runs everywhere and
# reproduces any case from a (seed, index) pair, and an optional coverage-guided
# libFuzzer target. Keeping one oracle implementation is what stops the two
# lanes from drifting into disagreeing about what a finding is.
pulp_add_test_suite(pulp-test-timeline-document-fuzz
    SOURCES test_timeline_document_fuzz.cpp
        fuzz/timeline_document_oracle.cpp
        fuzz/timeline_document_corpus.cpp
    LIBRARIES pulp::timeline
    LABELS fuzz)
target_include_directories(pulp-test-timeline-document-fuzz PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(pulp-test-timeline-document-fuzz PRIVATE
    PULP_TIMELINE_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/timeline")

# Coverage-guided lane. Off by default; pulp_fuzz_instrument_target() proves
# the toolchain can produce a libFuzzer binary (driver from the compiler, or
# from PULP_FUZZ_RUNTIME_ARCHIVE) so a missing runtime fails at configure time
# with a named cause rather than at link time with a missing-library error.
if(PULP_ENABLE_FUZZING)
    add_executable(pulp-fuzz-timeline-document
        fuzz/timeline_document_fuzz_target.cpp
        fuzz/timeline_document_oracle.cpp)
    target_link_libraries(pulp-fuzz-timeline-document PRIVATE pulp::timeline)
    target_include_directories(pulp-fuzz-timeline-document PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR})
    pulp_fuzz_instrument_target(pulp-fuzz-timeline-document)

    # Standard MIDI File import: chunk framing, variable-length quantities,
    # running status and meta payload lengths all come from the file.
    pulp_add_libfuzzer_target(pulp-fuzz-smf
        SOURCES fuzz/smf_fuzz_target.cpp
        LIBRARIES pulp::smf-interop
        CORPUS "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/fuzz/smf")
endif()

# Engine-side half of the reference-clock sync soak, owned by this subsystem.
include("${CMAKE_CURRENT_LIST_DIR}/sync_soak_engine.cmake")

# Durable project packages sit immediately above the timeline model and keep
# their crash-recovery fixtures with the owning timeline test manifest.
if(PULP_ENABLE_PROJECT_PACKAGE)
    include("${CMAKE_CURRENT_LIST_DIR}/project_package_tests.cmake")
endif()
# The timeline skill is the surface an agent reads before touching sequencer
# work, and it is the one sequencer surface with no generator behind it. This
# derives every `dev.pulp.sequencer/` operation from the frozen control registry
# and fails when the skill omits one or records the wrong result kind, so a
# live sequencer capability cannot ship agent-invisible.
# Registered unconditionally, as the other Python-driven tests in this tree
# are. Wrapping the registration in `if(Python3_EXECUTABLE)` deletes the gate
# on a host without an interpreter instead of failing it, and `ctest -R` on a
# name nothing registered exits 0 -- so the lane that can least afford to skip
# this check is the one that silently would.
add_test(NAME sequencer-control-skill-coverage COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_SOURCE_DIR}/tools/scripts/sequencer_control_skill_check.py")

# Calibrated controls for the gate above: each proves the checker returns
# non-zero on a registry/skill pair it must reject.
add_test(NAME sequencer-control-skill-coverage-selftest COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_SOURCE_DIR}/tools/scripts/test_sequencer_control_skill_check.py")

# The same surface, for the durable command vocabulary. The schema drift gate
# proves `timeline_cli_verbs.json` still matches the manifest, but nothing
# requires anyone to be told a command exists. This derives every
# `Command`-domain verb from that artifact and fails when the skill omits one or
# names it without the wire type a caller writes, so a reachable mutation cannot
# ship agent-invisible.
if(Python3_EXECUTABLE)
    add_test(NAME timeline-command-doc-coverage COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/timeline_command_doc_check.py")
endif()

# Keep focused Timeline submodule registrations beneath this owner hub.
include("${CMAKE_CURRENT_LIST_DIR}/timeline_agent_view_tests.cmake")

# Reviewed process API calls (tools/cmake/PulpTestData.cmake). The file journal
# test forks without exec. The graph-binding suite loads PulpGain.clap only where
# the top-level CMakeLists.txt gives it that edge (examples builds), and loads
# nothing built otherwise.
pulp_test_spawns(pulp-test-timeline-journal NONE REASON "forks itself without exec and loads nothing the tree builds")
if(NOT PULP_BUILD_EXAMPLES)
    pulp_test_spawns(pulp-test-timeline-graph-binding NONE REASON "without examples it loads nothing the tree builds")
endif()

# Runtime data: these read the timeline fixture corpus and nothing else from
# the checkout (PULP_TIMELINE_FIXTURE_DIR / PULP_TIMELINE_CORPUS_DIR).
pulp_test_data(pulp-test-timeline-persistence NO_DEFINE PATHS test/fixtures/timeline)
pulp_test_data(pulp-test-timeline-replay-golden NO_DEFINE PATHS test/fixtures/timeline)
pulp_test_data(pulp-test-fixture-runner-cli NO_DEFINE PATHS test/fixtures/timeline)
pulp_test_data(pulp-test-timeline-document-fuzz NO_DEFINE PATHS test/fixtures/timeline)

# Reviewed plugin-loader calls (tools/cmake/PulpTestData.cmake).
pulp_test_spawns(pulp-test-timeline-multitrack-pdc NONE REASON "adds only in-memory PluginSlot instances through add_plugin_node's slot overload, which loads nothing the tree builds")
pulp_test_spawns(pulp-test-timeline-offline-renderer NONE REASON "adds only in-memory PluginSlot instances through add_plugin_node's slot overload, which loads nothing the tree builds")
pulp_test_spawns(pulp-test-timeline-phase1-examples NONE REASON "adds only in-memory PluginSlot instances through add_plugin_node's slot overload, which loads nothing the tree builds")

pulp_add_test_suite(pulp-test-external-plugin-graph-fixture
    SOURCES test_external_plugin_graph_fixture.cpp
    LIBRARIES pulp::host)
