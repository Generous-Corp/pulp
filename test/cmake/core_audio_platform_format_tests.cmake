# Core audio, platform, format, and utility test registrations.
# Included by test/CMakeLists.txt; keep related test registrations here.

# Grouped executables for this manifest (pulp_add_test_group in
# tools/cmake/PulpTestSuite.cmake): each member keeps its own registration,
# labels and properties; only the binary behind them is shared. Members are
# grouped by the compile line they already had: pulp::audio (with the
# pulp::signal resampler), pulp::midi, pulp::state, the pulp::format suites,
# and the CLAP suites that drive the adapter through its public surface with
# PULP_CLAP_GUI set. A suite stays on its own when it needs its own process or
# compile line: the audio suite that opens the real device, RT allocation
# probes and RT-trap suites, an adapter or SDK .cpp compiled into the test,
# a suite that instantiates PULP_CLAP_PLUGIN (it owns the process's
# clap_entry), fixtures wired by path (MCP, LV2), an example plug-in's
# headers on the include path, and suites whose library set no sibling
# shares.
pulp_add_test_group(pulp-test-group-cap-audio LIBRARIES pulp::audio pulp::signal)
pulp_add_test_group(pulp-test-group-cap-midi LIBRARIES pulp::midi)
pulp_add_test_group(pulp-test-group-cap-state LIBRARIES pulp::state)
set(_pulp_core_format_group_libs pulp::format pulp::state pulp::audio pulp::midi)
if(PULP_HAS_CLAP)
    list(APPEND _pulp_core_format_group_libs clap)
endif()
pulp_add_test_group(pulp-test-group-cap-format
    LIBRARIES ${_pulp_core_format_group_libs})
unset(_pulp_core_format_group_libs)

# WAV metadata round-trip tests (BWAV / iXML / ASWG / ACID — item 6.11)
pulp_add_test_suite(pulp-test-wav-metadata GROUP pulp-test-group-cap-audio
    LIBRARIES pulp::audio)

# Direct numeric coverage for the shared RIFF/RF64 chunk walk. Decoder and
# layout-report tests exercise this code indirectly; this target pins the
# cursor bounds, truncation warning and RF64 size resolution itself.
pulp_add_test_suite(pulp-test-wave-layout GROUP pulp-test-group-cap-audio
    SOURCES test_wave_layout.cpp
    LIBRARIES pulp::audio)

pulp_add_test_suite(pulp-test-offline-processor-edges GROUP pulp-test-group-cap-audio
    LIBRARIES pulp::audio)

# DSPX-07 projection is a public SDK header contract. Keep this suite on the
# ordinary format test lane so source builds exercise the same header installed
# consumers include, with explicit native/browser positives and typed refusals.
pulp_add_test_suite(pulp-test-dspx07-projection
    SOURCES test_dspx07_projection.cpp
    LIBRARIES pulp::format-core)

# Offline-render DSP tracing (Perfetto, dev-only). Config-agnostic: OFF verifies
# the no-op contract; ON byte-checks the flushed .pftrace for the dsp / dsp.node
# offline span names. Links pulp::format + the PulpCompressor example header so
# one case proves the spans wrap a real Processor::process() driven headless.
pulp_add_test_suite(pulp-test-offline-tracing
    LIBRARIES pulp::audio pulp::runtime pulp::format
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/examples/pulp-compressor)

pulp_add_test_suite(pulp-test-ogg-reader GROUP pulp-test-group-cap-audio
    LIBRARIES pulp::audio)

# AudioReader: ranged reads from a path, memory or byte source equal a full
# decode for WAV, AIFF, FLAC, MP3 and Ogg Vorbis built from one known signal.
pulp_add_test_suite(pulp-test-audio-reader GROUP pulp-test-group-cap-audio
    LIBRARIES pulp::audio)
pulp_test_data(pulp-test-audio-reader PATHS test/fixtures/fuzz/audio-decoder)

# CHOC's WAV reader as the configure-time patches leave it: Pulp reads WAV
# through dr_wav, but the patched CHOC header installs with the SDK.
pulp_add_test_suite(pulp-test-choc-wav-reader-patches
    LIBRARIES pulp::audio)
pulp_test_data(pulp-test-choc-wav-reader-patches PATHS test/fixtures/fuzz/audio-decoder)

# CHOC's JSON parser as the configure-time patches leave it: a string_view is
# read only as far as its length.
pulp_add_test_suite(pulp-test-choc-json-bounds-patch GROUP pulp-test-group-cap-audio
    LIBRARIES pulp::audio)

# System codec writer: AAC, ALAC and PCM written through ExtAudioFile (Apple)
# or Media Foundation (Windows) read back as the source signal.
pulp_add_test_suite(pulp-test-system-audio-codec GROUP pulp-test-group-cap-audio
    LIBRARIES pulp::audio)

# Format capability reports: each reader and writer describes the bit depths,
# rates, channel limits and encoder settings its codec actually has.
pulp_add_test_suite(pulp-test-audio-format-capabilities GROUP pulp-test-group-cap-audio
    LIBRARIES pulp::audio)

# DecodeLimits contract for the codec-backed readers (FLAC, MP3, OGG Vorbis).
# A container header is an untrusted size claim: the reader must refuse it
# before allocating output, and bound an unknown-length stream as it decodes.
pulp_add_test_suite(pulp-test-format-registry-limits GROUP pulp-test-group-cap-audio
    LIBRARIES pulp::audio)

# Deterministic replay of the audio decoder seed corpus through the oracle the
# libFuzzer target shares (test/fuzz/audio_decoder_fuzz_oracle.hpp). Runs on
# the required gate; it is the one lane that reaches the platform CoreAudio
# reader, which the fuzzer excludes, and it holds the CHOC-vs-dr_wav WAV
# differential.
# One executable, split by format; the shared helpers and the per-seed
# expectation table live in test/support/audio_decoder_corpus*.hpp.
pulp_add_test_suite(pulp-test-audio-decoder-corpus LIBRARIES pulp::audio
    SOURCES test_audio_decoder_corpus.cpp test_audio_decoder_corpus_wav.cpp
        test_audio_decoder_corpus_mp3.cpp test_audio_decoder_corpus_mp3_strict.cpp
        test_audio_decoder_corpus_flac_ogg.cpp
    LABELS fuzz audio)
pulp_test_data(pulp-test-audio-decoder-corpus PATHS test/fixtures/fuzz/audio-decoder)

# Developer-lane dump for the quality lab's libsndfile differential
# (tools/audio/quality-lab/tests/test_decoder_differential.py): one file in,
# a JSON header plus raw float32 interleaved samples out. Built with the tests,
# never a ctest of its own.
add_executable(pulp-audio-decode-dump fuzz/audio_decode_dump_main.cpp)
target_link_libraries(pulp-audio-decode-dump PRIVATE pulp::audio)
# The lab differential itself is registered only behind the dependency-bearing
# Quality Lab gate (declared in app_audio_host_tests.cmake), where soundfile
# and pytest are known to exist; PULP_AUDIO_DECODE_DUMP_REQUIRED turns its
# developer-lane skips into failures so a missing dependency cannot pass.
pulp_add_quality_lab_pytest(quality-lab-decoder-differential
    TEST_FILE tools/audio/quality-lab/tests/test_decoder_differential.py
    ENV "PULP_AUDIO_DECODE_DUMP_BIN=$<TARGET_FILE:pulp-audio-decode-dump>"
        PULP_AUDIO_DECODE_DUMP_REQUIRED=1
    LABELS fuzz
    TIMEOUT 300)

# Coverage-guided lane over the WAV, AIFF, FLAC, MP3 and Ogg Vorbis readers,
# one reader per input. Off by default; the timeline manifest, included
# earlier, proves the libFuzzer runtime exists before this block is reached.
if(PULP_ENABLE_FUZZING)
    pulp_add_libfuzzer_target(pulp-fuzz-audio-decoder
        SOURCES fuzz/audio_decoder_fuzz_target.cpp
        LIBRARIES pulp::audio
        CORPUS "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/fuzz/audio-decoder"
        MAX_LEN 262144)
endif()

# Impulse-response loading. The PCM entry point is fed by UNTRUSTED, already-
# decoded input (a browser hands over an AudioBuffer it just decoded, since a wasm
# build has no FormatRegistry), so its fail-closed guards — implausible rate,
# absurd duration, non-finite content — carry the same weight as a decoder's.
# Header-only over pulp::audio + pulp::signal (the resampler).
pulp_add_test_suite(pulp-test-impulse-response GROUP pulp-test-group-cap-audio
    LIBRARIES pulp::audio pulp::signal)

# Audio tests
# Isolation for suites that open the REAL CoreAudio output device.
# CoreAudioDevice::stop()/close() call AudioOutputUnitStop / AudioUnitUninitialize
# (coreaudio_device.mm), which block until the real-time I/O thread observes the
# request. Under `ctest -j8` heavy load that RT thread is CPU-starved and never
# observes it, so teardown hangs to the 120s timeout — the full-suite-only flake
# that wedged the macOS self-hosted runner. RUN_SERIAL is the capacity-independent
# contract that makes CTest schedule these alone; PROCESSORS retains the suite's
# weighted cost without assuming the runner is still exactly `-j8`.
# (Root-cause fix replacing the build.yml exclude.)
pulp_add_test_suite(pulp-test-audio LIBRARIES pulp::audio
    TEST_SPEC "~[hardware]"
    PROPERTIES PROCESSORS 8)

pulp_add_test_suite(pulp-test-external-source GROUP pulp-test-group-cap-audio
    SOURCES test_external_source.cpp
    LIBRARIES pulp::audio)
pulp_scaled_test_timeout(_pulp_audio_hardware_timeout 120)
catch_discover_tests(pulp-test-audio
    TEST_SPEC "[hardware]"
    TEST_PREFIX "hardware::"
    LABELS "audio;hardware;validation"
    PROPERTIES PROCESSORS 8 RUN_SERIAL TRUE TIMEOUT "${_pulp_audio_hardware_timeout}")

pulp_add_test_suite(pulp-test-system-volume GROUP pulp-test-group-cap-audio
    LIBRARIES pulp::audio)

# Streaming sample source: preload window + background-filled ring + RT-safe
# sequential pull. Threaded case has an internal deadline; give headroom.
pulp_add_test_suite(pulp-test-streaming-sample-source GROUP pulp-test-group-cap-audio
    LIBRARIES pulp::audio
    PROPERTIES TIMEOUT 60)

# Multi-mic / velocity-layer / round-robin layered zone selection.
pulp_add_test_suite(pulp-test-zone-layer-select GROUP pulp-test-group-cap-audio
    LIBRARIES pulp::audio)

# Excerpt window enumeration tests
pulp_add_test_suite(pulp-test-audio-excerpt GROUP pulp-test-group-cap-audio
    LIBRARIES pulp::audio)

# Repo-level audio tooling tests
pulp_add_test_suite(pulp-test-audio-tools LIBRARIES pulp::tool-audio)

# Offline render facts and gate controls use deterministic decoded WAV files.
pulp_add_test_suite(pulp-test-audio-facts SOURCES test_audio_facts.cpp
    LIBRARIES pulp::audio)
pulp_test_data(pulp-test-audio-facts PATHS test/fixtures/audio_gate)

pulp_add_test_suite(pulp-test-audio-command-table
    SOURCES test_audio_command_table.cpp ${CMAKE_SOURCE_DIR}/tools/cli/audio/audio_command_table.cpp
    LIBRARIES pulp::platform
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tools/cli
    COMPILE_DEFINITIONS PULP_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
pulp_test_data(pulp-test-audio-command-table PATHS tools/cli/audio)
pulp_test_spawns(pulp-test-audio-command-table pulp-cli)

if(NOT ANDROID AND NOT IOS AND PROJECT_IS_TOP_LEVEL)
    # MCP server protocol tests
    add_executable(pulp-test-mcp-gpu-probe-fake-cli
        fixtures/mcp_gpu_probe_fake_cli.cpp)
    add_executable(pulp-test-mcp-server
        test_mcp_server.cpp
        test_mcp_audio_tools.cpp
        test_mcp_control_adapter.cpp
        test_mcp_ui_tools.cpp)
    target_link_libraries(pulp-test-mcp-server PRIVATE
        pulp-mcp-core
        pulp::tool-gpu-health-model
        pulp::tool-gpu-probe-model
        Catch2::Catch2WithMain)
    if(TARGET pulp::inspect-runtime)
        target_link_libraries(pulp-test-mcp-server PRIVATE pulp::inspect-runtime)
        target_compile_definitions(pulp-test-mcp-server PRIVATE
            PULP_TEST_INSPECTOR_RUNTIME=1)
    else()
        target_compile_definitions(pulp-test-mcp-server PRIVATE
            PULP_TEST_INSPECTOR_RUNTIME=0)
    endif()
    target_compile_definitions(pulp-test-mcp-server PRIVATE
        PULP_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        PULP_TEST_GPU_PROBE_FAKE_CLI="$<TARGET_FILE:pulp-test-mcp-gpu-probe-fake-cli>")
    add_dependencies(pulp-test-mcp-server pulp-test-mcp-gpu-probe-fake-cli)
    target_include_directories(pulp-test-mcp-server PRIVATE
        "${CMAKE_SOURCE_DIR}/inspect/include")
    catch_discover_tests(pulp-test-mcp-server
        PROPERTIES LABELS "mcp-server")

    if(PULP_ENABLE_PROJECT_PACKAGE)
        # Timeline MCP operations have their own bounded suite so media/render
        # fixtures do not keep expanding the legacy protocol test translation
        # unit. Package-stripped MCP keeps its independent tools but omits this
        # package-publishing surface.
        add_executable(pulp-test-mcp-timeline-tools
            test_mcp_timeline_sessions.cpp
            test_mcp_timeline_tools.cpp)
        target_link_libraries(pulp-test-mcp-timeline-tools PRIVATE
            pulp-mcp-core
            pulp::audio
            pulp::interchange
            pulp::playback
            pulp::timeline
            pulp::tool-timeline
            Catch2::Catch2WithMain)
        # The sessions cases read timeline fixtures from the checkout.
        target_compile_definitions(pulp-test-mcp-timeline-tools PRIVATE
            PULP_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
        target_include_directories(pulp-test-mcp-timeline-tools PRIVATE
            ${CMAKE_SOURCE_DIR}/external/miniz)
        catch_discover_tests(pulp-test-mcp-timeline-tools)
    endif()
endif()

# MIDI tests
pulp_add_test_suite(pulp-test-midi GROUP pulp-test-group-cap-midi
    LIBRARIES pulp::midi)

# Standalone clock follower suite owns the allocation probe global operators.
pulp_add_test_suite(pulp-test-midi-clock
    SOURCES test_midi_clock_chaser.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::midi)

pulp_add_test_suite(pulp-test-midi-file GROUP pulp-test-group-cap-midi
    LIBRARIES pulp::midi)

# Background warm-up of the platform MIDI backend's slow first call.
pulp_add_test_suite(pulp-test-midi-warm-up GROUP pulp-test-group-cap-midi
    LIBRARIES pulp::midi)

# MIDI panic message generation, held-note offs and classification
pulp_add_test_suite(pulp-test-midi-panic GROUP pulp-test-group-cap-midi
    LIBRARIES pulp::midi)

pulp_add_test_suite(pulp-test-tuning GROUP pulp-test-group-cap-midi
    LIBRARIES pulp::midi)

# State tests
pulp_add_test_suite(pulp-test-state
    SOURCES test_state.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::state pulp::events pulp::dataplane)

add_test(
    NAME pulp-state-link-closure
    COMMAND ${CMAKE_COMMAND} -P ${CMAKE_BINARY_DIR}/core/state/pulp_state_link_closure.cmake
)
# The script is generated from pulp-state's link interface, so the test reads
# that target, not an artifact of it.
set_tests_properties(pulp-state-link-closure PROPERTIES LABELS "state;link-closure"
    PULP_SELECT_WITH_TARGETS "pulp-state")

# Symbol-level closure for the same archive: no object in pulp-state may call
# into pulp-content or the audio/DSP/MIDI archives, whatever its link edges say.
# The events and runtime archives are the controls: pulp-state calls into
# events (MainThreadDispatcher, EventLoop), so a run that resolves nothing
# there means nm read nothing.
if(CMAKE_NM AND NOT MSVC)
    set(_pulp_state_symbol_forbidden)
    foreach(_forbidden pulp-content pulp-audio pulp-sample-bank-manifest pulp-midi pulp-signal)
        if(TARGET ${_forbidden})
            get_target_property(_forbidden_type ${_forbidden} TYPE)
            if(_forbidden_type STREQUAL "STATIC_LIBRARY")
                list(APPEND _pulp_state_symbol_forbidden --forbidden "$<TARGET_FILE:${_forbidden}>")
            endif()
        endif()
    endforeach()
    add_test(
        NAME pulp-state-symbol-closure
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/archive_symbol_closure_check.py"
            --nm "${CMAKE_NM}"
            --subject "$<TARGET_FILE:pulp-state>"
            ${_pulp_state_symbol_forbidden}
            --control "$<TARGET_FILE:pulp-events>"
            --control "$<TARGET_FILE:pulp-runtime>")
    set_tests_properties(pulp-state-symbol-closure PROPERTIES LABELS "state;link-closure")
    unset(_pulp_state_symbol_forbidden)
    unset(_forbidden_type)

    # The format archives the plugin adapters are built from link no
    # pulp-content, so no object in them may call into it either: an adapter
    # that installed ContentRegistry's preset source again would put pulp-content
    # back in every plugin's link closure. pulp-state is the control, since the
    # adapters and the validation harness call PresetManager and StateStore.
    if(TARGET pulp-content)
        foreach(_subject pulp-format-core pulp-format-view pulp-format-clap-core)
            pulp_test_retired_in_vellum_mode(${_subject}-symbol-closure _pulp_retired)
            if(TARGET ${_subject} AND NOT _pulp_retired)
                add_test(
                    NAME ${_subject}-symbol-closure
                    COMMAND ${Python3_EXECUTABLE}
                        "${CMAKE_SOURCE_DIR}/tools/scripts/archive_symbol_closure_check.py"
                        --nm "${CMAKE_NM}"
                        --subject "$<TARGET_FILE:${_subject}>"
                        --forbidden "$<TARGET_FILE:pulp-content>"
                        --control "$<TARGET_FILE:pulp-state>")
                set_tests_properties(${_subject}-symbol-closure PROPERTIES
                    LABELS "format;link-closure")
            endif()
        endforeach()
        unset(_subject)
    endif()
endif()
add_test(
    NAME archive-symbol-closure-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_archive_symbol_closure_check.py")
set_tests_properties(archive-symbol-closure-selftest PROPERTIES LABELS "state;link-closure")
add_test(
    NAME nm-symbols-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_nm_symbols.py")
set_tests_properties(nm-symbols-selftest PROPERTIES LABELS "state;link-closure")

# The one parameter payload (param_json) and the pin that keeps its wire field
# set from drifting — the bridge and the inspector both serialize through it.
pulp_add_test_suite(pulp-test-param-json GROUP pulp-test-group-cap-state
    LIBRARIES pulp::state)

# Binding tests
pulp_add_test_suite(pulp-test-binding GROUP pulp-test-group-cap-state
    LIBRARIES pulp::state)
pulp_add_test_suite(pulp-test-external-binding GROUP pulp-test-group-cap-state
    LIBRARIES pulp::state)

# MIDI controller decoding, relative encoders, learn classification, takeover
# (pure functions; no audio or StateStore).
pulp_add_test_suite(pulp-test-midi-learn-decode GROUP pulp-test-group-cap-state
    LIBRARIES pulp::state)

# MidiLearnEngine: mapping table publication, routing of every source kind,
# relative encoders, takeover, the learn flow, real-time safety and a
# UI-versus-audio-thread hammer.
pulp_add_test_suite(pulp-test-midi-learn-engine
    SOURCES test_midi_learn_engine.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::state)

# MIDI mapping persistence (binary chunk, JSON, import modes) and undo.
pulp_add_test_suite(pulp-test-midi-learn-persistence GROUP pulp-test-group-cap-state
    LIBRARIES pulp::state)

# Format-side MIDI Learn glue: per-format feedback capabilities, the per-block
# helper, and the processor-to-engine handle.
pulp_add_test_suite(pulp-test-midi-learn-support
    LIBRARIES pulp::format pulp::state pulp::midi)

# Cross-version parameter-ordering guard (host-facing ID + index stability).
pulp_add_test_suite(pulp-test-param-ordering GROUP pulp-test-group-cap-state
    LIBRARIES pulp::state)

# Gesture thread-safety: run_gesture_on_main marshalling + off-main misuse
# detection. Needs pulp::events for the MainThreadDispatcher test backend.
pulp_add_test_suite(pulp-test-gesture-threading LIBRARIES pulp::state pulp::events)

# Structured non-param state channel (sequencer/mod-matrix transport)
pulp_add_test_suite(pulp-test-sequencer-state-channel GROUP pulp-test-group-cap-state
    LIBRARIES pulp::state)

# Freeze coverage: parametric SequencerConfig (second/non-square/custom-cell
# configs), the shared step_edit_reducer, and the neutral non-Processor producer.
pulp_add_test_suite(pulp-test-sequencer-freeze GROUP pulp-test-group-cap-state
    LIBRARIES pulp::state)

# StepGridView — the UI consumer of the sequencer state channel
pulp_add_test_suite(pulp-test-step-grid-view LIBRARIES pulp::view pulp::state)

# Headless adapter tests
pulp_add_test_suite(pulp-test-headless GROUP pulp-test-group-cap-format
    LIBRARIES pulp::format)
if(APPLE AND NOT PULP_IOS)
    pulp_add_test_suite(pulp-test-standalone-persistence-mac
        SOURCES test_standalone_persistence_mac.mm
        LIBRARIES ${PULP_TEST_STANDALONE}
        # Each case removes the shared user-defaults keys when it ends.
        PROPERTIES RESOURCE_LOCK pulp_appkit_restoration_defaults)
endif()
pulp_add_test_suite(pulp-test-format-hardening GROUP pulp-test-group-cap-format
    LIBRARIES pulp::format)
# Processor-level MIDI panic: request, service, voice reset, MIDI-out emission
pulp_add_test_suite(pulp-test-midi-panic-processor GROUP pulp-test-group-cap-format
    LIBRARIES pulp::format pulp::midi)
# Stock panic button: availability, hiding, click -> request -> next block
pulp_add_test_suite(pulp-test-panic-button LIBRARIES pulp::format pulp::midi pulp::view)

# Editor parameter-write provenance: host automation interleaved with editor
# edits during an open gesture, exact begin/value/end ordering, one normalized
# snapshot per reported edit, and no host-originated echo.
pulp_add_test_suite(pulp-test-host-parameter-edit GROUP pulp-test-group-cap-format
    LIBRARIES pulp::format pulp::state)

# Editor-host contract: the default ParamPort's begin/set/end stream as the
# host receives it, listener delivery, several editors on one port, and a
# factory building an editor and an inspector over one processor.
pulp_add_test_suite(pulp-test-editor-host GROUP pulp-test-group-cap-format
    LIBRARIES pulp::format pulp::state)

# The cancellable main-thread timer behind contract editors' idle ticks.
pulp_add_test_suite(pulp-test-main-thread-timer GROUP pulp-test-group-cap-format
    LIBRARIES pulp::format)

# MainThreadScope and MainThreadTimer through a host's run loop (HostRunLoop),
# driven by a fake loop, where the main thread is the host's.
if(UNIX AND NOT APPLE)
    pulp_add_test_suite(pulp-test-platform-host-run-loop
        LIBRARIES pulp::platform)
endif()

if(WIN32)
    # MainThreadScope and MainThreadTimer with no host loop registered: the
    # message-only window fallback, pumped by the test thread.
    pulp_add_test_suite(pulp-test-platform-win32-main-thread
        SOURCES test_platform_win32_main_thread.cpp
        LIBRARIES pulp::platform)
endif()

if(UNIX AND NOT APPLE)
    # Stopping the hosted idle timer off-thread after the host loop is withdrawn.
    pulp_add_test_suite(pulp-test-main-thread-timer-host-loop
        LIBRARIES pulp::format)
    if(PULP_HAS_VST3)
        # The VST3 host run loop's handlers when a callback destroys the loop.
        add_executable(pulp-test-vst3-host-run-loop-lifetime
            test_vst3_host_run_loop_lifetime.cpp)
        target_include_directories(pulp-test-vst3-host-run-loop-lifetime PRIVATE
            ${CMAKE_SOURCE_DIR}/core/format/src)
        target_link_libraries(pulp-test-vst3-host-run-loop-lifetime PRIVATE
            pulp::format-core Catch2::Catch2WithMain)
        catch_discover_tests(pulp-test-vst3-host-run-loop-lifetime)
    endif()
endif()

# The same timer, and post_to_main_thread, inside AppKit's nested run loops
# (menu tracking, modal panels) entered from a main-queue block. Its own
# process: it creates the shared NSApplication and runs nested loops.
if(APPLE AND NOT PULP_IOS)
    pulp_add_test_suite(pulp-test-main-thread-timer-nested-modes
        SOURCES test_main_thread_timer_nested_modes.mm
        LIBRARIES pulp::format)
    target_link_libraries(pulp-test-main-thread-timer-nested-modes PRIVATE
        "-framework AppKit" "-framework CoreFoundation")
endif()

# Plugin registry: legacy single global slot + keyed multi-plugin-bundle table.
pulp_add_test_suite(pulp-test-plugin-registry GROUP pulp-test-group-cap-format
    LIBRARIES pulp::format)

# The device quota table: monotonicity across both axes, clamping of values cast
# in from outside the enumerators, and that the row is keyed by capability rung
# rather than by the lane that observed it. Header-only over pulp::format —
# linked for the include path only.
pulp_add_test_suite(pulp-test-device-quotas GROUP pulp-test-group-cap-format
    LIBRARIES pulp::format)

# Where a generation job runs, given what the device can carry. Sits beside the
# quota table because both are policy over the same capability vocabulary: the
# quota table says how much is granted at a rung, this says where the work goes.
# Header-only over pulp::format — linked for the include path only.
pulp_add_test_suite(pulp-test-generation-routing GROUP pulp-test-group-cap-format
    LIBRARIES pulp::format)

# Standalone host render-path RT-safety guard. Drives the extracted
# StandaloneApp::render_audio_block() seam for one steady-state block under
# ScopedRtProcessProbe. Links the RT interposition trap TU + sets
# PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS (UNIX-only: strong operator-new +
# pthread overrides) so an allocation / blocking lock on the render path ABORTS
# the test. Mirrors the CLAP/AU-v2 RT-trap targets.
add_executable(pulp-test-standalone-rt test_standalone_rt.cpp)
# The RT-trap interception is UNIX-only, but the test still constructs an
# RtAllocationProbe on every platform — so non-UNIX needs the probe's definition
# or the link fails with an unresolved external. Same pairing as
# pulp-test-host-signal-graph.
target_sources(pulp-test-standalone-rt PRIVATE
    $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
    $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>)
target_link_libraries(pulp-test-standalone-rt PRIVATE
    ${PULP_TEST_STANDALONE} Catch2::Catch2WithMain ${CMAKE_DL_LIBS})
target_compile_definitions(pulp-test-standalone-rt PRIVATE
    $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)
catch_discover_tests(pulp-test-standalone-rt)
# Relinks pulp-test-standalone-rt from its own link line and requires one hash:
# its ObjC selector stubs once made two links of identical objects differ.
# Skips (77) only when the configure found the linker without the
# deterministic stub option, naming that linker.
if(APPLE AND CMAKE_GENERATOR MATCHES "Ninja" AND Python3_Interpreter_FOUND)
    add_test(NAME test-link-determinism COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_link_determinism.py"
        --build-dir "${CMAKE_BINARY_DIR}" --target pulp-test-standalone-rt)
    set_tests_properties(test-link-determinism PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77)
endif()
pulp_add_test_suite(pulp-test-audio-inspector-demo-processor GROUP pulp-test-group-cap-format
    SOURCES test_audio_inspector_demo_processor.cpp
    LIBRARIES pulp::format pulp::audio pulp::midi)
# .pulpset render/replay harness (G4)
pulp_add_test_suite(pulp-test-pulpset-replay GROUP pulp-test-group-cap-format
    SOURCES test_pulpset_replay.cpp
    LIBRARIES pulp::format)

# Diagnostic reporter tests
pulp_add_test_suite(pulp-test-diagnostic GROUP pulp-test-group-cap-format
    SOURCES test_diagnostic_reporter.cpp
    LIBRARIES pulp::format)

pulp_add_test_suite(pulp-test-third-party-notices GROUP pulp-test-group-cap-format
    SOURCES test_third_party_notices.cpp
    LIBRARIES pulp::format)

# CLAP entry point macro test
if(PULP_HAS_CLAP)
    pulp_add_test_suite(pulp-test-clap-param-flags GROUP pulp-test-group-cap-format
        LIBRARIES pulp::format clap)

    pulp_add_test_group(pulp-test-group-cap-clap
        LIBRARIES pulp::format clap
        COMPILE_DEFINITIONS PULP_CLAP_GUI=1)

    # CLAP slot channel-width negotiation: a CLAP plugin's audio ports are
    # static, so prepare() must refuse a width the ports cannot serve rather
    # than let the plugin return without writing and present silence as a
    # successful render. Reaches into core/host/src for the slot factory that
    # skips dlopen, so the contract is pinned against a fake plugin.
    add_executable(pulp-test-clap-slot-channel-width test_clap_slot_channel_width.cpp)
    target_link_libraries(pulp-test-clap-slot-channel-width
        PRIVATE pulp::host clap Catch2::Catch2WithMain)
    target_include_directories(pulp-test-clap-slot-channel-width
        PRIVATE ${PULP_ROOT_DIR}/core/host/src)
    catch_discover_tests(pulp-test-clap-slot-channel-width)

    # What a hosted CLAP plugin sees from the CLAP slot: host identity and
    # extensions, transport, offline render mode, every declared audio port,
    # note/MIDI/sysex both ways, parameter feedback, and restart requests
    # reaching SignalGraph latency compensation. Fake plugin, no bundle.
    add_executable(pulp-test-clap-slot-process-fidelity test_clap_slot_process_fidelity.cpp)
    target_link_libraries(pulp-test-clap-slot-process-fidelity
        PRIVATE pulp::host clap Catch2::Catch2WithMain)
    target_include_directories(pulp-test-clap-slot-process-fidelity
        PRIVATE ${PULP_ROOT_DIR}/core/host/src)
    catch_discover_tests(pulp-test-clap-slot-process-fidelity)

    # The CLAP adapter opening a processor's editor through the editor-host
    # contract, built the way a UI-package plug-in is: no PULP_CLAP_GUI, and
    # the view-free pulp-format-clap-core.
    add_executable(pulp-test-clap-contract-editor test_clap_contract_editor.cpp)
    target_link_libraries(pulp-test-clap-contract-editor PRIVATE
        pulp::format-clap-core clap Catch2::Catch2WithMain)
    catch_discover_tests(pulp-test-clap-contract-editor)

    # A real .clap module that a test loads, uses and closes at once.
    if(APPLE)
        add_library(pulp-test-clap-unload-module MODULE fixtures/clap_unload_module.cpp)
        target_link_libraries(pulp-test-clap-unload-module PRIVATE pulp::format-clap-core clap)
        add_library(pulp-test-unload-control-module MODULE fixtures/unload_control_module.cpp)
        add_executable(pulp-test-clap-unload test_clap_unload.cpp)
        target_link_libraries(pulp-test-clap-unload PRIVATE
            clap Catch2::Catch2WithMain "-framework CoreFoundation")
        target_compile_definitions(pulp-test-clap-unload PRIVATE
            PULP_CLAP_UNLOAD_MODULE="$<TARGET_FILE:pulp-test-clap-unload-module>"
            PULP_UNLOAD_CONTROL_MODULE="$<TARGET_FILE:pulp-test-unload-control-module>")
        add_dependencies(pulp-test-clap-unload
            pulp-test-clap-unload-module pulp-test-unload-control-module)
        catch_discover_tests(pulp-test-clap-unload)
    endif()

    # The same source built with the opt-in editor-automation extension, which
    # the plain executable above proves absent.
    add_executable(pulp-test-clap-contract-editor-automation test_clap_contract_editor.cpp)
    target_link_libraries(pulp-test-clap-contract-editor-automation PRIVATE
        pulp::format-clap-core clap Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-clap-contract-editor-automation PRIVATE
        PULP_EDITOR_AUTOMATION_EXTENSION=1)
    # Only the extension's own cases: the plain executable above already
    # registers every other case of this source, and a ctest name must be
    # registered once.
    catch_discover_tests(pulp-test-clap-contract-editor-automation
        TEST_SPEC "[editor-automation]")

    # The editor-automation ABI header compiles and runs as C, with only the
    # CLAP headers on the include path.
    add_executable(pulp-test-clap-editor-automation-c-abi clap_editor_automation_c_abi.c)
    target_include_directories(pulp-test-clap-editor-automation-c-abi PRIVATE
        ${PULP_ROOT_DIR}/core/format/include)
    target_link_libraries(pulp-test-clap-editor-automation-c-abi PRIVATE clap)
    set_target_properties(pulp-test-clap-editor-automation-c-abi PROPERTIES
        C_STANDARD 11 C_STANDARD_REQUIRED ON)
    add_test(NAME clap-editor-automation-c-abi COMMAND pulp-test-clap-editor-automation-c-abi)
    set_tests_properties(clap-editor-automation-c-abi PROPERTIES LABELS "format;clap")

    # The create-template CLAP probe, the host side of that ABI, driven through
    # its --editor, --tree and --drag paths against a module that implements
    # both extensions with no Pulp code, so a probe whose calls do not match
    # the header fails here rather than only in the slow template test.
    if(UNIX)
        add_executable(pulp-test-create-template-clap-probe
            ${CMAKE_SOURCE_DIR}/test/fixtures/create_templates_in_tree/clap_editor_probe.cpp)
        target_include_directories(pulp-test-create-template-clap-probe PRIVATE
            ${PULP_ROOT_DIR}/core/format/include)
        target_link_libraries(pulp-test-create-template-clap-probe PRIVATE clap ${CMAKE_DL_LIBS})
        add_library(pulp-test-fake-automation-clap MODULE
            ${CMAKE_SOURCE_DIR}/test/fixtures/create_templates_in_tree/fake_automation_plugin.cpp)
        target_include_directories(pulp-test-fake-automation-clap PRIVATE
            ${PULP_ROOT_DIR}/core/format/include)
        target_link_libraries(pulp-test-fake-automation-clap PRIVATE clap)
        add_dependencies(pulp-test-create-template-clap-probe pulp-test-fake-automation-clap)
        add_test(NAME create-template-clap-probe-automation
            COMMAND ${CMAKE_COMMAND}
                -DPROBE=$<TARGET_FILE:pulp-test-create-template-clap-probe>
                -DMODULE=$<TARGET_FILE:pulp-test-fake-automation-clap>
                -DOUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/create-template-clap-probe
                -P ${CMAKE_SOURCE_DIR}/test/fixtures/create_templates_in_tree/check_clap_probe.cmake)
        set_tests_properties(create-template-clap-probe-automation PROPERTIES
            LABELS "format;clap" TIMEOUT 60)
    endif()

    add_executable(pulp-test-clap-entry test_clap_entry.cpp
        ${CMAKE_SOURCE_DIR}/core/format/src/clap_adapter.cpp
        ${CMAKE_SOURCE_DIR}/core/format/src/clap_remote_controls.cpp
    )
    target_link_libraries(pulp-test-clap-entry PRIVATE pulp::format clap Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-clap-entry PRIVATE ${PULP_TEST_CLAP_GUI_DEFINITIONS})
    catch_discover_tests(pulp-test-clap-entry)

    add_executable(pulp-test-dspx07-clap-baked-projection
        test_dspx07_clap_baked_projection.cpp
        ${CMAKE_SOURCE_DIR}/core/format/src/clap_adapter.cpp
        ${CMAKE_SOURCE_DIR}/core/format/src/clap_remote_controls.cpp)
    target_link_libraries(pulp-test-dspx07-clap-baked-projection
        PRIVATE pulp::format pulp::host clap Catch2::Catch2WithMain)
    catch_discover_tests(pulp-test-dspx07-clap-baked-projection)

    # Multi-plugin-bundle entry: two plugins from one clap_entry via
    # PULP_CLAP_BUNDLE_PLUGIN + PULP_CLAP_BUNDLE_ENTRY. Compiles the adapter TU
    # so it owns its own clap_entry symbol generator, mirroring pulp-test-clap-entry.
    add_executable(pulp-test-clap-bundle-entry test_clap_bundle_entry.cpp
        ${CMAKE_SOURCE_DIR}/core/format/src/clap_adapter.cpp
        ${CMAKE_SOURCE_DIR}/core/format/src/clap_remote_controls.cpp
    )
    target_link_libraries(pulp-test-clap-bundle-entry PRIVATE pulp::format clap Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-clap-bundle-entry PRIVATE ${PULP_TEST_CLAP_GUI_DEFINITIONS})
    catch_discover_tests(pulp-test-clap-bundle-entry)

    # Host scan without a Processor: a static descriptor answers module init and
    # descriptor reads; the fallback path still builds one.
    add_executable(pulp-test-clap-scan-without-processor test_clap_scan_without_processor.cpp
        ${CMAKE_SOURCE_DIR}/core/format/src/clap_adapter.cpp
        ${CMAKE_SOURCE_DIR}/core/format/src/clap_remote_controls.cpp
    )
    target_link_libraries(pulp-test-clap-scan-without-processor PRIVATE pulp::format clap Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-clap-scan-without-processor PRIVATE ${PULP_TEST_CLAP_GUI_DEFINITIONS})
    catch_discover_tests(pulp-test-clap-scan-without-processor)

    # The single-plugin macro emits clap_entry and needs a separate executable.
    add_executable(pulp-test-clap-single-scan-without-processor test_clap_single_scan_without_processor.cpp
        ${CMAKE_SOURCE_DIR}/core/format/src/clap_adapter.cpp
        ${CMAKE_SOURCE_DIR}/core/format/src/clap_remote_controls.cpp
    )
    target_link_libraries(pulp-test-clap-single-scan-without-processor PRIVATE pulp::format clap Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-clap-single-scan-without-processor PRIVATE ${PULP_TEST_CLAP_GUI_DEFINITIONS})
    catch_discover_tests(pulp-test-clap-single-scan-without-processor)

    # CLAP host-conformance checker, proven against one well-behaved Pulp-built
    # module and one fixture per check that deliberately breaks it.
    if(TARGET pulp-clap-conformance AND TARGET pulp::format-clap-core AND NOT WIN32)
        set(_conf_dir ${CMAKE_SOURCE_DIR}/tools/audio/clap-conformance)
        add_library(pulp-test-clap-conf-pulp MODULE ${_conf_dir}/pulp_conformance_fixture_clap.cpp)
        target_link_libraries(pulp-test-clap-conf-pulp PRIVATE pulp::format-clap-core clap)
        set_target_properties(pulp-test-clap-conf-pulp PROPERTIES
            OUTPUT_NAME "ConfPulp" PREFIX "" SUFFIX ".clap")
        set(_conf_modules pulp-test-clap-conf-pulp)
        set(_conf_variants good HEAVY_MEMORY HEAVY_CPU ECHO NULL_INPUT STATE CRASH_TEARDOWN HANG_INIT HANG_PROCESS CONTROL_CHARS NULL_DESCRIPTOR)
        if(APPLE)
            list(APPEND _conf_variants ECHO_MAIN)
        endif()
        foreach(_v ${_conf_variants})
            string(TOLOWER ${_v} _lv)
            add_library(pulp-test-clap-conf-${_lv} MODULE ${_conf_dir}/conformance_fixture_clap.cpp)
            target_link_libraries(pulp-test-clap-conf-${_lv} PRIVATE clap)
            if(NOT _v STREQUAL "good")
                target_compile_definitions(pulp-test-clap-conf-${_lv} PRIVATE BREAK_${_v}=1)
            endif()
            set_target_properties(pulp-test-clap-conf-${_lv} PROPERTIES
                OUTPUT_NAME "Conf_${_lv}" PREFIX "" SUFFIX ".clap")
            list(APPEND _conf_modules pulp-test-clap-conf-${_lv})
        endforeach()
        if(APPLE)
            # A macOS bundle: Contents/MacOS/<exe>, handed to the checker by its
            # bundle path.
            add_custom_target(pulp-test-clap-conf-bundle ALL
                COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/ConfBundle.clap/Contents/MacOS
                COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:pulp-test-clap-conf-good>
                    ${CMAKE_CURRENT_BINARY_DIR}/ConfBundle.clap/Contents/MacOS/ConfBundle
                DEPENDS pulp-test-clap-conf-good)
        endif()
        find_package(Python3 COMPONENTS Interpreter QUIET)
        if(Python3_Interpreter_FOUND)
            add_test(NAME clap-conformance-checker
                COMMAND ${Python3_EXECUTABLE}
                    "${CMAKE_SOURCE_DIR}/tools/audio/clap-conformance/test_clap_conformance.py"
                    $<TARGET_FILE:pulp-clap-conformance>
                    pulp=$<TARGET_FILE:pulp-test-clap-conf-pulp>
                    good=$<TARGET_FILE:pulp-test-clap-conf-good>
                    heavy_memory=$<TARGET_FILE:pulp-test-clap-conf-heavy_memory>
                    heavy_cpu=$<TARGET_FILE:pulp-test-clap-conf-heavy_cpu>
                    echo=$<TARGET_FILE:pulp-test-clap-conf-echo>
                    $<$<BOOL:${APPLE}>:echo_main=$<TARGET_FILE:pulp-test-clap-conf-echo_main>>
                    null_input=$<TARGET_FILE:pulp-test-clap-conf-null_input>
                    crash_teardown=$<TARGET_FILE:pulp-test-clap-conf-crash_teardown>
                    $<$<BOOL:${APPLE}>:bundle=${CMAKE_CURRENT_BINARY_DIR}/ConfBundle.clap>
                    state=$<TARGET_FILE:pulp-test-clap-conf-state>)
            # Each fixture module costs a few seconds of host-side warm-up, so
            # the full matrix is a slow lane; the robustness test below is the
            # fast per-PR proof of the checker's own deadline and JSON output.
            set_tests_properties(clap-conformance-checker PROPERTIES
                LABELS "format;clap;tools;slow" TIMEOUT 120
                # A virtual Mac cannot count instructions; see the script.
                SKIP_RETURN_CODE 77)
            add_test(NAME clap-conformance-checker-robustness
                COMMAND ${Python3_EXECUTABLE}
                    "${CMAKE_SOURCE_DIR}/tools/audio/clap-conformance/test_clap_conformance.py"
                    $<TARGET_FILE:pulp-clap-conformance>
                    hang_init=$<TARGET_FILE:pulp-test-clap-conf-hang_init>
                    hang_process=$<TARGET_FILE:pulp-test-clap-conf-hang_process>
                    control_chars=$<TARGET_FILE:pulp-test-clap-conf-control_chars>
                    null_descriptor=$<TARGET_FILE:pulp-test-clap-conf-null_descriptor>)
            set_tests_properties(clap-conformance-checker-robustness PROPERTIES
                LABELS "format;clap;tools" TIMEOUT 120)
        endif()
    endif()

    # CLAP inbound/outbound MIDI event coverage + steady-state RT process guard.
    #
    # Unlike `pulp-test-clap-entry` above, this test DOES NOT re-compile
    # clap_adapter.cpp into its own TU. The test drives the adapter via
    # its public header surface (clap_init / clap_activate / clap_process
    # — see core/format/include/pulp/format/clap_adapter.hpp), so linking
    # against pulp::format is sufficient. Keeping the direct compilation
    # out means the coverage artifact reports exactly one TU for
    # clap_adapter.cpp (the library's), which is what CI's diff-cover
    # gate reads — avoids the split-TU problem that produced "96% local
    # / 62% CI" reports.
    add_executable(pulp-test-clap-midi-events test_clap_midi_events.cpp)
    # rt_intercept_test_support.cpp defines RtAllocationProbe on UNIX; elsewhere
    # the plain probe provides it, as the other host tests that use it do.
    target_sources(pulp-test-clap-midi-events PRIVATE
        $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
        $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>)
    target_link_libraries(pulp-test-clap-midi-events PRIVATE pulp::format clap Catch2::Catch2WithMain ${CMAKE_DL_LIBS})
    target_compile_definitions(pulp-test-clap-midi-events PRIVATE ${PULP_TEST_CLAP_GUI_DEFINITIONS} $<$<BOOL:${UNIX}>:PULP_CLAP_PROCESS_RT_TRAP_TESTS=1>)
    catch_discover_tests(pulp-test-clap-midi-events)
    catch_discover_tests(pulp-test-clap-midi-events
        TEST_SPEC "[lifecycle]"
        TEST_PREFIX "lifecycle::"
        PROPERTIES LABELS lifecycle)

    # Pin the CLAP host-facing API contract that Bitwig / Reaper /
    # FL Studio / Studio One depend on. Re-compiles the
    # adapter TU into its own executable so the test owns the
    # PULP_CLAP_PLUGIN(...) entry-symbol generator.
    add_executable(pulp-test-clap-host-validation test_clap_host_validation.cpp
        ${CMAKE_SOURCE_DIR}/core/format/src/clap_adapter.cpp
        ${CMAKE_SOURCE_DIR}/core/format/src/clap_remote_controls.cpp
    )
    target_link_libraries(pulp-test-clap-host-validation PRIVATE pulp::format clap Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-clap-host-validation PRIVATE ${PULP_TEST_CLAP_GUI_DEFINITIONS})
    catch_discover_tests(pulp-test-clap-host-validation)

    # A Processor may reach its StateStore from its destructor, and from a worker
    # thread that destructor is about to join. Pin that every host destroys the
    # store after the Processor, not before.
    pulp_add_test_suite(pulp-test-store-lifetime GROUP pulp-test-group-cap-clap
        LIBRARIES pulp::format clap)

    # An in-place host can hand the adapter an output buffer still carrying the
    # constant_mask of the input it aliases. Pin that the adapter clears it, so a
    # varying (CV-rate) output is never read back as one held sample. Link-only
    # against pulp::format, keeping the diff-cover TU attribution single.
    pulp_add_test_suite(pulp-test-clap-constant-mask GROUP pulp-test-group-cap-clap
        LIBRARIES pulp::format clap)

    # Empirical proof the CLAP adapter respects clamp_latency_to_nonneg
    # end-to-end (negative latency → 0 when the
    # quirk is enforced, raw-wrapped when PULP_HOST_QUIRKS=off). Drives the
    # adapter through its public header surface (init() caches the resolved
    # quirks), so link-only — no clap_adapter.cpp re-compile, keeping the
    # diff-cover TU attribution single (same rationale as the MIDI test).
    add_executable(pulp-test-clap-latency-quirk test_clap_latency_quirk.cpp)
    target_link_libraries(pulp-test-clap-latency-quirk PRIVATE pulp::format clap Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-clap-latency-quirk PRIVATE ${PULP_TEST_CLAP_GUI_DEFINITIONS})
    catch_discover_tests(pulp-test-clap-latency-quirk)

    # The CLAP adapter publishes the processor's runtime context (wrapper,
    # embedding, host-reported name/version) before the first callback.
    add_executable(pulp-test-clap-runtime-context test_clap_runtime_context.cpp)
    target_link_libraries(pulp-test-clap-runtime-context PRIVATE pulp::format clap Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-clap-runtime-context PRIVATE ${PULP_TEST_CLAP_GUI_DEFINITIONS})
    catch_discover_tests(pulp-test-clap-runtime-context)

    # Shared boundary-helper normalization plus production CLAP anchors.
    # Format-shaped transport fixtures do not stand in for other adapters.
    # Link-only against pulp::format so adapter coverage is attributed to the
    # library's single translation unit.
    pulp_add_test_suite(pulp-test-adapter-boundary-parity GROUP pulp-test-group-cap-clap
        LIBRARIES pulp::format clap)
endif()

# Includes the legacy view's header first, which builds without the old view
# layer do not have. PulpVellumUiInTreeTests.cmake retires it when the UI comes
# from Vellum, so this site must ask there too.
if(PULP_HAS_VST3 AND NOT PULP_ANDROID_UI_OFF)
    add_executable(pulp-test-vst3-plug-view-header test_vst3_plug_view_header.cpp)
    target_link_libraries(pulp-test-vst3-plug-view-header PRIVATE
        pulp::format Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-vst3-plug-view-header PRIVATE
        PULP_VST3_GUI=1)
    catch_discover_tests(pulp-test-vst3-plug-view-header)
endif()

if(PULP_HAS_VST3)
    # The VST3 adapter opening a processor's editor through the editor-host
    # contract. Links format-core alone: the test defines make_plug_view()
    # itself to tell the create_view() path apart.
    add_executable(pulp-test-vst3-contract-editor test_vst3_contract_editor.cpp)
    target_link_libraries(pulp-test-vst3-contract-editor PRIVATE
        pulp::format-core Catch2::Catch2WithMain)
    catch_discover_tests(pulp-test-vst3-contract-editor)

    add_executable(pulp-test-vst3-plugin-state
        test_vst3_plugin_state.cpp harness/rt_allocation_probe.cpp
        ${PULP_TEST_VST3_VIEW_SOURCE}
    )
    target_link_libraries(pulp-test-vst3-plugin-state PRIVATE pulp::format Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-vst3-plugin-state PRIVATE
        PULP_VST3=1
        PULP_VST3_GUI=1
    )
    catch_discover_tests(pulp-test-vst3-plugin-state)
    catch_discover_tests(pulp-test-vst3-plugin-state
        TEST_SPEC "[lifecycle]"
        TEST_PREFIX "lifecycle::"
        PROPERTIES LABELS lifecycle)

    # VST3 parameter display-string round-trip (getParamStringByValue /
    # getParamValueByString -> ParamInfo::to_string / from_string). Compiles
    # vst3_plug_view.cpp for the GUI symbols createView() references, mirroring
    # the plugin-state target above.
    add_executable(pulp-test-vst3-param-display
        test_vst3_param_display.cpp
        ${PULP_TEST_VST3_VIEW_SOURCE}
    )
    target_link_libraries(pulp-test-vst3-param-display PRIVATE pulp::format Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-vst3-param-display PRIVATE
        PULP_VST3=1
        PULP_VST3_GUI=1
    )
    catch_discover_tests(pulp-test-vst3-param-display)

    # Multi-plugin-bundle entry macros: two plugins from one VST3 factory via
    # PULP_VST3_BUNDLE_PLUGIN + PULP_VST3_FACTORY_BEGIN/_BUNDLE_CLASS/_END.
    # Drives the generated GetPluginFactory() to assert both classes register,
    # plus the keyed registry + factory_fn-authoritative wiring. Compiles
    # vst3_plug_view.cpp for the GUI symbols PulpVst3Processor references,
    # mirroring the plugin-state target.
    # The factory macros reference the SDK's CPluginFactory / gPluginFactory
    # (pluginfactory.cpp), the module-init registry (moduleinit.cpp), and the
    # platform module handle (macmain.cpp defines moduleHandle) — the same SDK
    # sources a real VST3 plugin target compiles in. macmain's bundleEntry/
    # bundleExit are simply unused defined symbols in a test executable and do
    # not conflict with Catch2's main.
    add_executable(pulp-test-vst3-bundle-entry
        test_vst3_bundle_entry.cpp
        ${PULP_TEST_VST3_VIEW_SOURCE}
        ${VST3_SDK_DIR}/public.sdk/source/main/pluginfactory.cpp
        ${VST3_SDK_DIR}/public.sdk/source/main/moduleinit.cpp
        $<$<PLATFORM_ID:Darwin>:${VST3_SDK_DIR}/public.sdk/source/main/macmain.cpp>
        $<$<PLATFORM_ID:Linux>:${VST3_SDK_DIR}/public.sdk/source/main/linuxmain.cpp>
        $<$<PLATFORM_ID:Windows>:${VST3_SDK_DIR}/public.sdk/source/main/dllmain.cpp>
    )
    target_link_libraries(pulp-test-vst3-bundle-entry PRIVATE pulp::format Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-vst3-bundle-entry PRIVATE
        PULP_VST3=1
        PULP_VST3_GUI=1
    )
    catch_discover_tests(pulp-test-vst3-bundle-entry)
endif()

if(APPLE AND PULP_HAS_AUSDK)
    add_executable(pulp-test-dspx07-au-baked-projection
        test_dspx07_au_baked_projection.mm
        ${CMAKE_SOURCE_DIR}/core/format/src/au_adapter.mm
        ${CMAKE_SOURCE_DIR}/core/format/src/au_v2_adapter.cpp
    )
    target_link_libraries(pulp-test-dspx07-au-baked-projection PRIVATE
        pulp::format pulp::host ausdk Catch2::Catch2WithMain
        "-framework AudioToolbox"
        "-framework AVFoundation"
        "-framework CoreAudioKit"
        "-framework Foundation"
    )
    set_target_properties(pulp-test-dspx07-au-baked-projection PROPERTIES
        CXX_STANDARD 23
        OBJCXX_STANDARD 23
    )
    catch_discover_tests(pulp-test-dspx07-au-baked-projection)

    add_executable(pulp-test-au-plugin-state
        test_au_plugin_state.mm
        ${CMAKE_SOURCE_DIR}/core/format/src/au_adapter.mm
    )
    target_link_libraries(pulp-test-au-plugin-state PRIVATE
        pulp::format
        ausdk
        Catch2::Catch2WithMain
        "-framework AudioToolbox"
        "-framework AVFoundation"
        "-framework CoreAudioKit"
        "-framework Foundation"
    )
    set_target_properties(pulp-test-au-plugin-state PROPERTIES
        CXX_STANDARD 23
        OBJCXX_STANDARD 23
    )
    # The macOS AU v3 view controller (the extension's principal class) bound to
    # a real PulpAudioUnit: a processor with an editor factory gets a contract
    # editor, one without keeps the ViewBridge path.
    if(NOT PULP_IOS)
        add_executable(pulp-test-au-v3-view-controller
            test_au_v3_view_controller.mm
            ${CMAKE_SOURCE_DIR}/core/format/src/au_adapter.mm
            ${CMAKE_SOURCE_DIR}/core/format/src/au_view_controller_mac.mm
            ${CMAKE_SOURCE_DIR}/core/format/src/au_v3_contract_view.mm
        )
        target_link_libraries(pulp-test-au-v3-view-controller PRIVATE
            pulp::format
            pulp::view
            ausdk
            Catch2::Catch2WithMain
            "-framework AppKit"
            "-framework AudioToolbox"
            "-framework AVFoundation"
            "-framework CoreAudioKit"
            "-framework Foundation"
        )
        set_target_properties(pulp-test-au-v3-view-controller PROPERTIES
            CXX_STANDARD 23
            OBJCXX_STANDARD 23
        )
        catch_discover_tests(pulp-test-au-v3-view-controller)
    endif()

    catch_discover_tests(pulp-test-au-plugin-state)
    catch_discover_tests(pulp-test-au-plugin-state
        TEST_SPEC "[lifecycle]"
        TEST_PREFIX "lifecycle::"
        PROPERTIES LABELS lifecycle)

    # AU projection of the shared hidden / read-only / non-automatable
    # ParamInfo attributes — the v2 AudioUnitParameterInfo flags from the real
    # GetParameterInfo entry point, and the v3 AUParameter.flags on the tree a
    # host observes. Compiles au_adapter.mm for the AUv3 half, mirroring the
    # plugin-state target above.
    add_executable(pulp-test-au-param-visibility
        test_au_param_visibility.mm
        ${CMAKE_SOURCE_DIR}/core/format/src/au_adapter.mm
    )
    target_link_libraries(pulp-test-au-param-visibility PRIVATE
        pulp::format
        ausdk
        Catch2::Catch2WithMain
        "-framework AudioToolbox"
        "-framework AVFoundation"
        "-framework CoreAudioKit"
        "-framework Foundation"
    )
    set_target_properties(pulp-test-au-param-visibility PROPERTIES
        CXX_STANDARD 23
        OBJCXX_STANDARD 23
    )
    catch_discover_tests(pulp-test-au-param-visibility)

    # AUv3 MIDI output declaration: MIDIOutputNames gates the host's
    # MIDIOutputEventBlock, and a producing processor's MIDI reaches that block.
    # Compiles au_adapter.mm, mirroring the targets above.
    add_executable(pulp-test-au-midi-output
        test_au_midi_output.mm
        ${CMAKE_SOURCE_DIR}/core/format/src/au_adapter.mm
    )
    target_link_libraries(pulp-test-au-midi-output PRIVATE
        pulp::format
        ausdk
        Catch2::Catch2WithMain
        "-framework AudioToolbox"
        "-framework AVFoundation"
        "-framework CoreAudioKit"
        "-framework Foundation"
    )
    set_target_properties(pulp-test-au-midi-output PROPERTIES
        CXX_STANDARD 23
        OBJCXX_STANDARD 23
    )
    catch_discover_tests(pulp-test-au-midi-output)

    
    # one host bus per declared bus, mono/stereo negotiation through the bus
    # objects, and every output bus rendered from one process() call. Compiles
    # au_adapter.mm, mirroring the targets above.
    add_executable(pulp-test-au-multibus
        test_au_multibus.mm
        ${CMAKE_SOURCE_DIR}/core/format/src/au_adapter.mm
    )
    target_link_libraries(pulp-test-au-multibus PRIVATE
        pulp::format
        ausdk
        Catch2::Catch2WithMain
        "-framework AudioToolbox"
        "-framework AVFoundation"
        "-framework CoreAudioKit"
        "-framework Foundation"
    )
    set_target_properties(pulp-test-au-multibus PROPERTIES
        CXX_STANDARD 23
        OBJCXX_STANDARD 23
    )
    catch_discover_tests(pulp-test-au-multibus)

    # AU v2 instrument (aumu) render-path RT-safety guard. Drives
    # PulpAUInstrument::Render for one steady-state block under
    # ScopedRtProcessProbe. Links the RT interposition trap TU and sets
    # PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS so an allocation / blocking lock on
    # the render path ABORTS the test (mirrors the CLAP MIDI RT-trap target
    # above). Trap TU is UNIX-only (strong operator-new + pthread overrides);
    # APPLE satisfies ${UNIX}.
    add_executable(pulp-test-au-v2-instrument-rt
        test_au_v2_instrument_rt.mm
    )
    target_sources(pulp-test-au-v2-instrument-rt PRIVATE
        $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>)
    target_link_libraries(pulp-test-au-v2-instrument-rt PRIVATE
        pulp::format
        ausdk
        Catch2::Catch2WithMain
        ${CMAKE_DL_LIBS}
        "-framework AudioToolbox"
        "-framework Foundation"
    )
    target_compile_definitions(pulp-test-au-v2-instrument-rt PRIVATE
        $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)
    set_target_properties(pulp-test-au-v2-instrument-rt PROPERTIES
        CXX_STANDARD 23
        OBJCXX_STANDARD 23
    )
    catch_discover_tests(pulp-test-au-v2-instrument-rt)

    # Multi-plugin-bundle entry macros: two `aumf` plugins in one binary via
    # PULP_AU_BUNDLE_MIDI_PLUGIN. Proves N-per-binary AUSDK_COMPONENT_ENTRY +
    # keyed registration + lexical per-component factory binding compile and
    # wire correctly. Needs the AudioUnitSDK the macro pulls in.
    add_executable(pulp-test-au-bundle-entry test_au_bundle_entry.cpp)
    target_link_libraries(pulp-test-au-bundle-entry PRIVATE
        pulp::format
        ausdk
        Catch2::Catch2WithMain
        "-framework AudioToolbox"
        "-framework Foundation"
    )
    set_target_properties(pulp-test-au-bundle-entry PROPERTIES
        CXX_STANDARD 23
    )
    catch_discover_tests(pulp-test-au-bundle-entry)
endif()

# LV2 adapter tests
if(PULP_HAS_LV2)
    add_executable(pulp-test-lv2-adapter test_lv2_adapter.cpp
        ${CMAKE_SOURCE_DIR}/core/format/src/lv2_adapter.cpp
    )
    target_link_libraries(pulp-test-lv2-adapter PRIVATE pulp::format pulp::host lv2-headers Catch2::Catch2WithMain)
    target_include_directories(pulp-test-lv2-adapter PRIVATE
        "${PULP_ROOT_DIR}/examples/sample-region-allpass")
    catch_discover_tests(pulp-test-lv2-adapter)

    # LV2 run() RT-safety guard (MF-2): asserts the render path neither
    # allocates nor takes a blocking lock, and reports latency. Links the RT
    # interposition trap TU + sets PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS
    # (UNIX-only) so an allocation / blocking lock in run() ABORTS the test.
    # Mirrors pulp-test-standalone-rt / the CLAP/AU-v2 RT-trap targets.
    add_executable(pulp-test-lv2-rt test_lv2_rt.cpp
        ${CMAKE_SOURCE_DIR}/core/format/src/lv2_adapter.cpp
    )
    # See pulp-test-standalone-rt: the RT trap is UNIX-only, but RtAllocationProbe
    # is constructed on every platform and needs its definition linked in.
    target_sources(pulp-test-lv2-rt PRIVATE
        $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
        $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>)
    target_link_libraries(pulp-test-lv2-rt PRIVATE
        pulp::format lv2-headers Catch2::Catch2WithMain ${CMAKE_DL_LIBS})
    target_compile_definitions(pulp-test-lv2-rt PRIVATE
        $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)
    catch_discover_tests(pulp-test-lv2-rt)

    add_executable(pulp-test-lv2-host-discovery test_lv2_host_discovery.cpp)
    target_include_directories(pulp-test-lv2-host-discovery PRIVATE
        ${CMAKE_SOURCE_DIR}/core/host/src)
    target_link_libraries(pulp-test-lv2-host-discovery PRIVATE
        pulp::host
        lv2-headers
        Catch2::Catch2WithMain)

    if(UNIX)
        set(_pulp_lv2_slot_probe_bundle
            "${CMAKE_CURRENT_BINARY_DIR}/Lv2SlotProbe.lv2")
        set(_pulp_lv2_slot_probe_binary
            "${_pulp_lv2_slot_probe_bundle}/lv2-slot-probe${CMAKE_SHARED_MODULE_SUFFIX}")

        add_library(pulp-test-lv2-slot-probe MODULE
            fixtures/lv2_slot_probe.cpp)
        target_link_libraries(pulp-test-lv2-slot-probe PRIVATE lv2-headers)
        set_target_properties(pulp-test-lv2-slot-probe PROPERTIES
            PREFIX ""
            OUTPUT_NAME "lv2-slot-probe"
            LIBRARY_OUTPUT_DIRECTORY "${_pulp_lv2_slot_probe_bundle}")

        file(MAKE_DIRECTORY "${_pulp_lv2_slot_probe_bundle}")
        # LV2 requires a plugin to have a doap:name; the slot refuses one
        # without it, as it refuses any description lilv cannot verify.
        string(CONCAT _pulp_lv2_slot_probe_ttl [=[
@prefix doap: <http://usefulinc.com/ns/doap#> .
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .

<http://example.com/pulp/lv2-slot-probe>
    a lv2:Plugin ;
    doap:name "Pulp LV2 Slot Probe" ;
    lv2:binary <lv2-slot-probe]=]
    "${CMAKE_SHARED_MODULE_SUFFIX}"
    [=[> ;
    lv2:port
    [
        a lv2:InputPort , lv2:AudioPort ;
        lv2:index 0 ;
        lv2:symbol "in_l" ;
        lv2:name "Input L"
    ] ,
    [
        a lv2:InputPort , lv2:AudioPort ;
        lv2:index 1 ;
        lv2:symbol "in_r" ;
        lv2:name "Input R"
    ] ,
    [
        a lv2:OutputPort , lv2:AudioPort ;
        lv2:index 2 ;
        lv2:symbol "out_l" ;
        lv2:name "Output L"
    ] ,
    [
        a lv2:OutputPort , lv2:AudioPort ;
        lv2:index 3 ;
        lv2:symbol "out_r" ;
        lv2:name "Output R"
    ] ,
    [
        a lv2:InputPort , lv2:ControlPort ;
        lv2:index 4 ;
        lv2:symbol "gain" ;
        lv2:name "Probe Gain" ;
        lv2:default 0.5 ;
        lv2:minimum -2.0 ;
        lv2:maximum 4.0
    ] .
]=])
        file(WRITE "${_pulp_lv2_slot_probe_bundle}/plugin.ttl"
            "${_pulp_lv2_slot_probe_ttl}")
        # Every LV2 host starts from manifest.ttl; the plugin's ports live in
        # plugin.ttl, which the manifest points at.
        string(CONCAT _pulp_lv2_slot_probe_manifest [=[
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix rdfs: <http://www.w3.org/2000/01/rdf-schema#> .

<http://example.com/pulp/lv2-slot-probe>
    a lv2:Plugin ;
    lv2:binary <lv2-slot-probe]=]
    "${CMAKE_SHARED_MODULE_SUFFIX}"
    [=[> ;
    rdfs:seeAlso <plugin.ttl> .
]=])
        file(WRITE "${_pulp_lv2_slot_probe_bundle}/manifest.ttl"
            "${_pulp_lv2_slot_probe_manifest}")

        add_dependencies(pulp-test-lv2-host-discovery
            pulp-test-lv2-slot-probe)
        target_compile_definitions(pulp-test-lv2-host-discovery PRIVATE
            PULP_TEST_LV2_SLOT_PROBE_BUNDLE="${_pulp_lv2_slot_probe_bundle}"
            PULP_TEST_LV2_SLOT_PROBE_BINARY="${_pulp_lv2_slot_probe_binary}")
    endif()

    catch_discover_tests(pulp-test-lv2-host-discovery)

    # A real LV2 instrument bundle (test/fixtures/lv2_host_instrument) hosted
    # through the lilv-backed LV2 slot: note input, MIDI out, time:Position,
    # options, worker, state, patch:Set, latency. Runs wherever LV2 modules
    # load (macOS and Linux).
    if(UNIX)
        set(_pulp_lv2_host_instrument_bundle
            "${CMAKE_CURRENT_BINARY_DIR}/Lv2HostInstrument.lv2")
        add_library(pulp-test-lv2-host-instrument MODULE
            fixtures/lv2_host_instrument/lv2_host_instrument.cpp)
        target_link_libraries(pulp-test-lv2-host-instrument PRIVATE lv2-headers)
        set_target_properties(pulp-test-lv2-host-instrument PROPERTIES
            PREFIX ""
            OUTPUT_NAME "lv2_host_instrument"
            CXX_VISIBILITY_PRESET hidden
            LIBRARY_OUTPUT_DIRECTORY "${_pulp_lv2_host_instrument_bundle}")
        set(LV2_BINARY "lv2_host_instrument${CMAKE_SHARED_MODULE_SUFFIX}")
        configure_file(fixtures/lv2_host_instrument/manifest.ttl.in
            "${_pulp_lv2_host_instrument_bundle}/manifest.ttl" @ONLY)
        configure_file(fixtures/lv2_host_instrument/plugin.ttl
            "${_pulp_lv2_host_instrument_bundle}/plugin.ttl" COPYONLY)
        unset(LV2_BINARY)

        add_executable(pulp-test-lv2-host-slot test_lv2_host_slot.cpp
            harness/rt_allocation_probe.cpp)
        target_include_directories(pulp-test-lv2-host-slot PRIVATE
            ${CMAKE_SOURCE_DIR}/core/host/src
            ${CMAKE_SOURCE_DIR}/test)
        target_link_libraries(pulp-test-lv2-host-slot PRIVATE
            pulp::host lv2-headers Catch2::Catch2WithMain)
        add_dependencies(pulp-test-lv2-host-slot pulp-test-lv2-host-instrument)
        target_compile_definitions(pulp-test-lv2-host-slot PRIVATE
            PULP_TEST_LV2_HOST_INSTRUMENT_BUNDLE="${_pulp_lv2_host_instrument_bundle}"
            PULP_TEST_LV2_MODULE_SUFFIX="${CMAKE_SHARED_MODULE_SUFFIX}")
        catch_discover_tests(pulp-test-lv2-host-slot)
    endif()

    # End-to-end: build a real LV2 module, let the SAME POST_BUILD path every
    # plugin uses describe it, then read the result back through pulp::host's
    # discovery. The generator and the reader were only ever tested apart --
    # generated strings on one side, hand-authored TTL on the other -- so
    # nothing failed when a bundle carried no manifest at all and no host could
    # see it. Needs the driver, so it follows the same availability rule the
    # build wiring does.
    if(UNIX AND TARGET pulp-lv2-ttlgen)
        set(_pulp_lv2_ttl_fixture_bundle
            "${CMAKE_CURRENT_BINARY_DIR}/Lv2TtlFixture.lv2")

        add_library(pulp-test-lv2-ttl-fixture MODULE
            native_components/lv2_ttl_fixture_plugin.cpp
            ${CMAKE_SOURCE_DIR}/core/format/src/lv2_adapter.cpp)
        target_link_libraries(pulp-test-lv2-ttl-fixture PRIVATE pulp::format lv2-headers)
        target_include_directories(pulp-test-lv2-ttl-fixture PRIVATE
            ${CMAKE_SOURCE_DIR}/core/format/src)
        set_target_properties(pulp-test-lv2-ttl-fixture PROPERTIES
            PREFIX ""
            OUTPUT_NAME "lv2-ttl-fixture"
            LIBRARY_OUTPUT_DIRECTORY "${_pulp_lv2_ttl_fixture_bundle}")

        # Deliberately the same invocation _pulp_add_lv2 makes. A test that
        # called the generator directly would prove the generator works and
        # nothing about whether the build ever runs it.
        add_custom_command(TARGET pulp-test-lv2-ttl-fixture POST_BUILD
            COMMAND pulp-lv2-ttlgen
                "$<TARGET_FILE:pulp-test-lv2-ttl-fixture>"
                "$<TARGET_FILE_DIR:pulp-test-lv2-ttl-fixture>"
                "$<TARGET_FILE_NAME:pulp-test-lv2-ttl-fixture>"
            COMMENT "Describing the LV2 end-to-end fixture bundle"
            VERBATIM)

        add_executable(pulp-test-lv2-bundle-discovery-e2e test_lv2_bundle_discovery_e2e.cpp)
        add_dependencies(pulp-test-lv2-bundle-discovery-e2e pulp-test-lv2-ttl-fixture)
        target_include_directories(pulp-test-lv2-bundle-discovery-e2e PRIVATE
            ${CMAKE_SOURCE_DIR}/core/host/src)
        target_compile_definitions(pulp-test-lv2-bundle-discovery-e2e PRIVATE
            PULP_LV2_TTL_FIXTURE_BUNDLE_DIR="${_pulp_lv2_ttl_fixture_bundle}")
        target_link_libraries(pulp-test-lv2-bundle-discovery-e2e PRIVATE
            pulp::host
            lv2-headers
            Catch2::Catch2WithMain)
        catch_discover_tests(pulp-test-lv2-bundle-discovery-e2e)
    endif()
endif()

# NSIS installer script generation tests (cross-platform — pure string output)
add_executable(pulp-test-nsis-installer test_nsis_installer.cpp
    ${CMAKE_SOURCE_DIR}/ship/platform/win/installer_win.cpp
)
target_link_libraries(pulp-test-nsis-installer PRIVATE pulp::ship Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-nsis-installer)

# Enforces the pulp-format-core / pulp-format-view header boundary: no header
# classified to the core half may reach pulp/view, pulp/canvas or pulp/render at
# any include depth. Static analysis, so it needs no build artifacts and cannot
# be defeated by dead stripping. Reports INCONCLUSIVE rather than a verdict when
# it cannot resolve the include graph, so a broken resolver never reads as a
# clean tree.
add_test(NAME format-header-view-boundary
    COMMAND ${CMAKE_COMMAND} -E env python3
        ${CMAKE_SOURCE_DIR}/tools/scripts/format_header_view_boundary.py
        --repo ${CMAKE_SOURCE_DIR})
# It walks the two halves' headers, so an edit that selects either half selects it.
set_tests_properties(format-header-view-boundary PROPERTIES
    PULP_SELECT_WITH_TARGETS "pulp-format-core;pulp-format-view")

# Core-only link proof: a Processor authored, constructed, exercised and
# destroyed against pulp::format-core with no view layer in the link at all.
#
# This is the split's central promise and nothing else in the tree exercises it.
# Every other test executable reaches pulp::format transitively, so a residual
# undefined symbol in a core-only link would first surface for an out-of-tree
# consumer building just the DSP against the SDK. It also catches what a
# filtered nm sweep structurally cannot: a core object referencing a
# pulp::format-namespaced symbol that is DEFINED on the view side, such as
# pulp::format::ViewBridge::~ViewBridge, is invisible to a `pulp::view::`
# pattern and fully visible to the linker.
#
# Links pulp::format-core and nothing else, on purpose. Adding pulp::format or
# pulp::format-view here would make the link succeed for the wrong reason and
# silently retire the proof.
add_executable(pulp-test-format-core-only-consumer
    ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/format_core_only_consumer/main.cpp)
target_link_libraries(pulp-test-format-core-only-consumer PRIVATE pulp::format-core)
add_test(NAME pulp-format-core-only-consumer
    COMMAND pulp-test-format-core-only-consumer)

# Guards the guard: if someone adds the umbrella or the view half to the target
# above, the link proof still passes but proves nothing. Assert the link
# interface stays clean at configure time.
get_target_property(_pulp_core_only_links
    pulp-test-format-core-only-consumer LINK_LIBRARIES)
if("${_pulp_core_only_links}" MATCHES "pulp(::|-)format-view"
   OR "${_pulp_core_only_links}" MATCHES "pulp(::|-)format$"
   OR "${_pulp_core_only_links}" MATCHES "pulp(::|-)view")
    message(FATAL_ERROR
        "pulp-test-format-core-only-consumer must link ONLY pulp::format-core; "
        "linking the umbrella or the view half voids the proof: "
        "${_pulp_core_only_links}")
endif()
unset(_pulp_core_only_links)

# The default VisualPort over a processor's ValueChannelSet, against
# pulp::format-core alone. NO_PCH because the shared test PCH is built with the
# view headers on its include path.
pulp_add_test_suite(pulp-test-value-channel-visual-port NO_PCH
    LIBRARIES pulp::format-core)

# The two format-core-only targets must reach no view, canvas or render target
# through any edge. Run after the whole configure so a link a later directory
# adds is seen; the walk reads resolved link properties, so a PRIVATE link to a
# static archive (which still lands on the link line) is counted.
include(${CMAKE_SOURCE_DIR}/tools/cmake/PulpConsumerClosure.cmake)
function(_pulp_assert_format_core_consumers_ui_free)
    # Controls: the walk must follow edges (view-core reaches canvas) and must
    # see the data plane these consumers are supposed to reach.
    # In the in-tree Vellum UI mode the UI names are Vellum's imported targets,
    # so the control walks the Vellum-backed Pulp::view to Vellum's view core
    # and the forbidden set includes Vellum's targets.
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        set(_control_root Pulp::view)
        set(_control_reached Vellum::MirrorView_core)
        set(_forbidden "^(pulp-(view|canvas|render|vellum)|Pulp::(view|canvas|render|design-import|vellum)|Vellum::)")
    else()
        set(_control_root pulp-view-core)
        set(_control_reached pulp-canvas)
        set(_forbidden "^pulp-(view|canvas|render)")
    endif()
    pulp_consumer_link_closure(_control ${_control_root})
    if(NOT "${_control_reached}" IN_LIST _control)
        message(FATAL_ERROR
            "format-core consumer closure: the walk did not reach ${_control_reached} from "
            "${_control_root}, so it cannot be trusted to find a UI edge")
    endif()
    pulp_consumer_link_closure(_closure
        pulp-test-format-core-only-consumer pulp-test-value-channel-visual-port)
    if(NOT "pulp-dataplane" IN_LIST _closure)
        message(FATAL_ERROR
            "format-core consumer closure: pulp-dataplane is not reached, so the "
            "VisualPort proof is not exercising the data plane: ${_closure}")
    endif()
    foreach(_target IN LISTS _closure)
        if(_target MATCHES "${_forbidden}")
            message(FATAL_ERROR
                "format-core consumer closure reaches ${_target}; the data plane and "
                "the editor-host contract must link no UI layer: ${_closure}")
        endif()
    endforeach()
endfunction()
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR}
    CALL _pulp_assert_format_core_consumers_ui_free)

# Reviewed process API calls: each of these starts only system tools or a
# fork of itself, never a target this tree builds (tools/cmake/PulpTestData.cmake).
pulp_test_spawns(pulp-test-nsis-installer NONE REASON "runs the system makensis, nothing the tree builds")

# The MCP server tests read the root CMakeLists.txt (pulp_compat), the server's
# own source (a tool-list contract), the generated timeline tool schema, the
# GPU UX evidence fixtures and two timeline fixtures from the checkout.
if(TARGET pulp-test-mcp-server)
    pulp_test_data(pulp-test-mcp-server NO_DEFINE PATHS
        CMakeLists.txt
        tools/mcp/pulp_mcp.cpp
        core/timeline/schema/timeline_mcp_tools.json
        test/fixtures/gpu-ux
        test/fixtures/timeline/v1/minimal.json
        test/fixtures/timeline/v4/sequence-markers.json
        # pulp_compat checks the root for an SDK-pinning pulp.toml first.
        ABSENT pulp.toml)
endif()

# The session cases read two timeline fixtures from the checkout.
if(TARGET pulp-test-mcp-timeline-tools)
    pulp_test_data(pulp-test-mcp-timeline-tools NO_DEFINE PATHS
        test/fixtures/timeline/v1/minimal.json
        test/fixtures/timeline/v4/sequence-markers.json)
endif()

# The install and screenshot cases stage fakes at the real tools' names.
pulp_test_spawns(pulp-test-mcp-server NOT_RUN pulp-mcp pulp-screenshot)

# The editor-host slice (opt-in; configures only with an installed Vellum SDK).
include("${CMAKE_CURRENT_LIST_DIR}/editor_host_slice_tests.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/format_legacy_view_tests.cmake")
