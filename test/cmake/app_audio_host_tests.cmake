# Application UI, audio harness, platform, WebView, MPE, host, WAM, WebCLAP, and web demo tests.
# Included by test/CMakeLists.txt; keep related test registrations here.

# Grouped executables for this manifest (pulp_add_test_group in
# tools/cmake/PulpTestSuite.cmake): each member keeps its own registration,
# labels and properties; only the binary behind them is shared. Members are
# grouped by the compile line they already had: the pulp::view widget and app
# suites, pulp::audio, pulp::signal, pulp::midi, pulp::state, the pulp::host
# suites, and the audio-harness support library. A suite stays on its own
# when it needs its own process or compile line: RT allocation probes and the
# RT-intercept host suites, a library or SDK .cpp compiled into the test
# (WAM/WebCLAP bridges, render loop, VST3 plug view), a fixture wired by path
# or from the root CMakeLists (host, host-regression, CLI shell-outs, LV2),
# the example-plugin suites (each includes one example's headers), the real
# CoreAudio device suites, the suites whose build target the audio-harness
# and design-debugging guides name, and suites whose library set no sibling
# shares.
pulp_add_test_group(pulp-test-group-app-view
    LIBRARIES pulp::view pulp::state pulp::content pulp::platform)
pulp_add_test_group(pulp-test-group-app-audio LIBRARIES pulp::audio)
pulp_add_test_group(pulp-test-group-app-signal LIBRARIES pulp::signal)
pulp_add_test_group(pulp-test-group-app-midi LIBRARIES pulp::midi)
pulp_add_test_group(pulp-test-group-app-state LIBRARIES pulp::state pulp::content)
pulp_add_test_group(pulp-test-group-app-host LIBRARIES pulp::host pulp::signal)

# WAMv2 Processor->WASM bridge: native coverage of the -fno-exceptions bridge TU (compiled directly; links real pulp libs; PulpWam.cmake's lib target can replace this later).
add_executable(pulp-test-wam-adapter test_wam_adapter.cpp ${CMAKE_SOURCE_DIR}/core/format/src/wasm/wam_adapter.cpp)
target_link_libraries(pulp-test-wam-adapter PRIVATE Catch2::Catch2WithMain pulp::format pulp::state pulp::runtime pulp::events pulp::midi pulp::audio)
catch_discover_tests(pulp-test-wam-adapter)

pulp_add_test_suite(pulp-test-signal-graph-control-authority
    SOURCES test_signal_graph_control_authority.cpp
    LIBRARIES pulp::host pulp::signal pulp::inspect-graph-runtime)

# Parameter attachment tests
pulp_add_test_suite(pulp-test-param-attachment GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

# The value engine the continuous controls share: range, interval, skew, drag
# law, gesture bracketing, and the notify policy.
pulp_add_test_suite(pulp-test-slider-core GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

# The paint delegate: subtree inheritance, partial override, and the units each
# control shape reasons in.
pulp_add_test_suite(pulp-test-widget-painter GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

# Bugs that shipped: a button face that never rendered, a wheel notch that moved
# a quantized control by zero, a field that collapsed to no height in a flex
# tree, and caret/selection colors no skin could reach.
pulp_add_test_suite(pulp-test-widget-regressions GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

# App framework tests (KeyMapping, MenuBar, Toolbar, AppSettings)
pulp_add_test_suite(pulp-test-app-framework GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

# Preset manager tests
pulp_add_test_suite(pulp-test-example-param-ids
    SOURCES test_example_param_ids.cpp example_param_ids/gain.cpp
            example_param_ids/effect.cpp example_param_ids/drums.cpp
    LIBRARIES pulp::format)

pulp_add_test_suite(pulp-test-preset-manager GROUP pulp-test-group-app-state
    LIBRARIES pulp::state)

pulp_add_test_suite(pulp-test-preset-library GROUP pulp-test-group-app-state
    LIBRARIES pulp::state)

pulp_add_test_suite(pulp-test-preset-program-map GROUP pulp-test-group-app-state
    LIBRARIES pulp::state)

# Not in a group: it replaces operator new to make one memory request fail.
pulp_add_test_suite(pulp-test-json-text SOURCES test_json_text.cpp
    LIBRARIES pulp::standalone-contract pulp::state pulp::host pulp::audio pulp::runtime)

# Waveform editor tests
pulp_add_test_suite(pulp-test-waveform-editor GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

# FastMath approximation tests
pulp_add_test_suite(pulp-test-fast-math GROUP pulp-test-group-app-signal
    LIBRARIES pulp::signal)
# The same accuracy contracts with multiply-add contraction disabled, as GCC
# (Pulp's policy), MSVC and x86-64 without FMA compile them. Its own binary:
# sharing inline functions with a contracting TU would let the linker pick
# either version.
pulp_add_test_suite(pulp-test-fast-math-no-contract
    SOURCES test_fast_math_no_contract.cpp
    LIBRARIES pulp::signal)
target_compile_options(pulp-test-fast-math-no-contract PRIVATE
    $<$<COMPILE_LANG_AND_ID:CXX,AppleClang,Clang,GNU>:-ffp-contract=off>)
# How the ladder-saturator macros select the default, each configuration in
# its own translation unit (they define the same inline variable differently,
# so they are compiled but never linked together). A wrong selection, or a
# PULP_SIGNAL_LADDER_SATURATION outside 0..2, is a static_assert failure at
# build time.
add_library(pulp-ladder-saturation-selection-checks OBJECT
    header_compile/ladder_saturation_default.cpp
    header_compile/ladder_saturation_fast0.cpp
    header_compile/ladder_saturation_fast1.cpp
    header_compile/ladder_saturation_sel0.cpp
    header_compile/ladder_saturation_sel1.cpp
    header_compile/ladder_saturation_sel2.cpp
    header_compile/ladder_saturation_bool_shim.cpp)
target_link_libraries(pulp-ladder-saturation-selection-checks PRIVATE pulp::signal)

# Polynomial/Matrix math tests
pulp_add_test_suite(pulp-test-poly-math GROUP pulp-test-group-app-signal
    LIBRARIES pulp::signal)

# Preset browser UI tests
pulp_add_test_suite(pulp-test-preset-browser GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

pulp_add_test_suite(pulp-test-preset-program-editor GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

# Plugin manager panel UI tests
add_executable(pulp-test-plugin-manager-panel test_plugin_manager_panel.cpp)
target_link_libraries(pulp-test-plugin-manager-panel PRIVATE
    pulp::view pulp::host Catch2::Catch2WithMain)

# PluginManagerPanel is deliberately absent from the view-only binary surface.
# Require direct dependencies so unrelated transitive links cannot hide the
# public consumer contract.
get_target_property(_pulp_plugin_manager_links
    pulp-test-plugin-manager-panel LINK_LIBRARIES)
foreach(_pulp_plugin_manager_dependency IN ITEMS pulp::view pulp::host)
    list(FIND _pulp_plugin_manager_links
        ${_pulp_plugin_manager_dependency} _pulp_plugin_manager_link_index)
    if(_pulp_plugin_manager_link_index EQUAL -1)
        message(FATAL_ERROR
            "pulp-test-plugin-manager-panel must link ${_pulp_plugin_manager_dependency} directly")
    endif()
endforeach()
unset(_pulp_plugin_manager_dependency)
unset(_pulp_plugin_manager_link_index)
unset(_pulp_plugin_manager_links)
catch_discover_tests(pulp-test-plugin-manager-panel)

# DSP expansion tests (FIR, Ballistics, LogRamp, ProcessorChain, LookupTable, TPT)
pulp_add_test_suite(pulp-test-dsp-expansion GROUP pulp-test-group-app-signal
    LIBRARIES pulp::signal)

# Interpolator tests (Hermite, Lagrange, windowed-sinc)
pulp_add_test_suite(pulp-test-interpolator GROUP pulp-test-group-app-signal
    LIBRARIES pulp::signal)

# MIDI expansion tests (RPN/NRPN parser, MidiKeyboardState)
pulp_add_test_suite(pulp-test-midi-expansion GROUP pulp-test-group-app-midi
    LIBRARIES pulp::midi)

# MidiOutput::send_sysex: framing, the mock backend, large messages, the default
# for a backend without SysEx output, and (macOS) real CoreMIDI delivery to an
# in-process virtual destination. Every suite that registers CoreMIDI endpoints
# holds RESOURCE_LOCK pulp_coremidi: endpoints are server-global, so two suites
# running at once see each other's.
pulp_add_test_suite(pulp-test-midi-output-sysex
    SOURCES test_midi_output_sysex.cpp
    LIBRARIES pulp::midi
    PROPERTIES RESOURCE_LOCK pulp_coremidi)
if(APPLE)
    target_link_libraries(pulp-test-midi-output-sysex PRIVATE
        "-framework CoreMIDI" "-framework CoreFoundation")
endif()

# Audio process load measurer tests
pulp_add_test_suite(pulp-test-load-measurer
    SOURCES test_load_measurer.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::audio)

# Live per-node DSP telemetry: fixed-slot ring, drain, percentiles, RT-safety
pulp_add_test_suite(pulp-test-live-dsp-telemetry
    SOURCES test_live_dsp_telemetry.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::audio pulp::runtime)

# MIDI port identity: the enumerated id is the key open() takes, stable across
# systems and processes; unknown ids fail; resolve_port() rebinds a saved port.
pulp_add_test_suite(pulp-test-midi-port-identity
    SOURCES test_midi_port_identity.cpp
    LIBRARIES pulp::midi
    PROPERTIES RESOURCE_LOCK pulp_coremidi)
target_include_directories(pulp-test-midi-port-identity PRIVATE
    ${PROJECT_SOURCE_DIR}/tools/midi-ports)
if(APPLE)
    target_link_libraries(pulp-test-midi-port-identity PRIVATE
        "-framework CoreMIDI" "-framework CoreFoundation")
endif()

# Live per-node DSP telemetry snapshot → JSON serializer (schema contract)
pulp_add_test_suite(pulp-test-live-dsp-telemetry-json GROUP pulp-test-group-app-audio
    SOURCES test_live_dsp_telemetry_json.cpp
    LIBRARIES pulp::audio)

# FilterDesign tests
pulp_add_test_suite(pulp-test-filter-design GROUP pulp-test-group-app-signal
    LIBRARIES pulp::signal)

# IIR design tests (Chebyshev I/II, Elliptic)
pulp_add_test_suite(pulp-test-iir-design GROUP pulp-test-group-app-signal
    LIBRARIES pulp::signal)

# Fixed-capacity runtime executor for designed second-order-section cascades.
pulp_add_test_suite(pulp-test-sos-cascade
    SOURCES test_sos_cascade.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal)

# TreeView tests
pulp_add_test_suite(pulp-test-tree-view GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

# Toolbar tests (UTF-8 icon-label extraction, custom-item width, hit-testing)
pulp_add_test_suite(pulp-test-toolbar GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

# File browser, file tree, and multi-document panel tests
pulp_add_test_suite(pulp-test-file-browser GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

# FileChooser widget builder wrapper over pulp::platform::FileDialog
# with async callback delivery.
pulp_add_test_suite(pulp-test-file-chooser GROUP pulp-test-group-app-view
    LIBRARIES pulp::view pulp::platform)

# Undo manager tests
pulp_add_test_suite(pulp-test-undo-manager GROUP pulp-test-group-app-state
    LIBRARIES pulp::state)

# BufferingReader tests
pulp_add_test_suite(pulp-test-buffering-reader GROUP pulp-test-group-app-audio
    LIBRARIES pulp::audio)

# BufferingReader / StreamingSampleSource wake through runtime::WakeSignal.
# The prompt-refill cases gate; the idle-wakeup measurement
# ([idle-wakeups], test/support/idle_wakeups.hpp) runs in the advisory
# `performance` lane until it has flake evidence for the required gate.
pulp_add_test_suite(pulp-test-audio-reader-idle-wakeups
    LIBRARIES pulp::audio
    TEST_SPEC "~[idle-wakeups]"
    PROPERTIES RUN_SERIAL TRUE)
catch_discover_tests(pulp-test-audio-reader-idle-wakeups
    TEST_SPEC "[idle-wakeups]"
    TEST_PREFIX "performance::"
    LABELS performance
    PROPERTIES RUN_SERIAL TRUE)

# AudioWorkgroup tests
pulp_add_test_suite(pulp-test-workgroup GROUP pulp-test-group-app-audio
    LIBRARIES pulp::audio)

# Public route-timing contract and control-thread latency composition.
# A grouped member's INCLUDE_DIRS become a per-source property, and CMake
# strips the compiler's implicit include directories only from target-level
# includes. pkg-config reports JACK under /usr/include, and an explicit
# -I/usr/include breaks libstdc++'s #include_next <stdlib.h>, so drop the
# implicit directories before handing the rest to the member.
set(_pulp_audio_io_timing_jack_args "")
if(PULP_JACK_AVAILABLE)
    set(_pulp_audio_io_timing_jack_dirs ${JACK_INCLUDE_DIRS})
    if(_pulp_audio_io_timing_jack_dirs AND CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES)
        list(REMOVE_ITEM _pulp_audio_io_timing_jack_dirs
            ${CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES})
    endif()
    if(_pulp_audio_io_timing_jack_dirs)
        list(APPEND _pulp_audio_io_timing_jack_args
            INCLUDE_DIRS ${_pulp_audio_io_timing_jack_dirs})
    endif()
    list(APPEND _pulp_audio_io_timing_jack_args COMPILE_DEFINITIONS PULP_HAS_JACK=1)
    unset(_pulp_audio_io_timing_jack_dirs)
endif()
pulp_add_test_suite(pulp-test-audio-io-timing GROUP pulp-test-group-app-audio
    LIBRARIES pulp::audio
    ${_pulp_audio_io_timing_jack_args})
unset(_pulp_audio_io_timing_jack_args)

# AudioWorkgroup ↔ AudioDevice wiring.
pulp_add_test_suite(pulp-test-audio-workgroup-wiring
    SOURCES test_audio_workgroup_wiring.cpp
    LIBRARIES pulp::audio pulp::format)

# CoreAudio follow-default output-device live switch (macOS only). These two
# suites normally skip their hardware-opening cases, but their explicit opt-ins
# open/start a real device (and the first changes the system default). Keep the
# whole registered suites isolated so an opt-in run cannot overlap any other
# CTest work, regardless of the dynamically granted width.
if(APPLE AND NOT PULP_IOS)
    pulp_add_test_suite(pulp-test-coreaudio-native-lifetime
        SOURCES test_coreaudio_native_lifetime.mm harness/rt_allocation_probe.cpp
        LIBRARIES pulp::audio
        PROPERTIES TIMEOUT 30)
    target_link_libraries(pulp-test-coreaudio-native-lifetime PRIVATE "-framework CoreAudio")
    pulp_add_test_suite(pulp-test-coreaudio-default-follow
        SOURCES test_coreaudio_default_follow.mm
        LIBRARIES pulp::audio
        PROPERTIES RUN_SERIAL TRUE)
    target_link_libraries(pulp-test-coreaudio-default-follow PRIVATE "-framework CoreAudio")

    # CoreAudio input-only open (capture without opening any output).
    pulp_add_test_suite(pulp-test-coreaudio-input-only
        SOURCES test_coreaudio_input_only.mm
        LIBRARIES pulp::audio
        PROPERTIES RUN_SERIAL TRUE)
    pulp_test_data(pulp-test-coreaudio-input-only NO_DEFINE
        PATHS core/audio/platform/mac/coreaudio_device.mm)
    target_link_libraries(pulp-test-coreaudio-input-only PRIVATE "-framework CoreAudio")
    # The RT-safety case reads the device source to assert the render callback
    # actually USES the clamp — arithmetic alone would keep passing if the call
    # site went back to requesting the raw frame count, which is the bug.
    target_include_directories(pulp-test-coreaudio-input-only PRIVATE
        ${CMAKE_SOURCE_DIR}/core/audio/platform/mac)
    target_compile_definitions(pulp-test-coreaudio-input-only PRIVATE
        PULP_COREAUDIO_DEVICE_SOURCE="${CMAKE_SOURCE_DIR}/core/audio/platform/mac/coreaudio_device.mm")
endif()

# Plugin matrix tests (sample rate/buffer size/edge case sweep)
add_executable(pulp-test-matrix test_plugin_matrix.cpp)
target_link_libraries(pulp-test-matrix PRIVATE pulp::format Catch2::Catch2WithMain)
target_include_directories(pulp-test-matrix PRIVATE ${CMAKE_SOURCE_DIR}/examples/pulp-gain)
catch_discover_tests(pulp-test-matrix)

# Per-plugin matrix tests (separate TUs to avoid enum collisions)
add_executable(pulp-test-matrix-effect test_matrix_effect.cpp)
target_link_libraries(pulp-test-matrix-effect PRIVATE pulp::format Catch2::Catch2WithMain)
target_include_directories(pulp-test-matrix-effect PRIVATE ${CMAKE_SOURCE_DIR}/examples/pulp-effect)
catch_discover_tests(pulp-test-matrix-effect)
add_executable(pulp-test-matrix-compressor test_matrix_compressor.cpp)
target_link_libraries(pulp-test-matrix-compressor PRIVATE pulp::format Catch2::Catch2WithMain)
target_include_directories(pulp-test-matrix-compressor PRIVATE ${CMAKE_SOURCE_DIR}/examples/pulp-compressor)
catch_discover_tests(pulp-test-matrix-compressor)
add_executable(pulp-test-matrix-tone test_matrix_tone.cpp)
target_link_libraries(pulp-test-matrix-tone PRIVATE pulp::format pulp::signal Catch2::Catch2WithMain)
target_include_directories(pulp-test-matrix-tone PRIVATE ${CMAKE_SOURCE_DIR}/examples/pulp-tone)
catch_discover_tests(pulp-test-matrix-tone)
add_executable(pulp-test-matrix-drums test_matrix_drums.cpp)
target_link_libraries(pulp-test-matrix-drums PRIVATE pulp::format pulp::signal Catch2::Catch2WithMain)
target_include_directories(pulp-test-matrix-drums PRIVATE ${CMAKE_SOURCE_DIR}/examples/PulpDrums)
catch_discover_tests(pulp-test-matrix-drums)
add_executable(pulp-test-matrix-synth test_matrix_synth.cpp)
target_link_libraries(pulp-test-matrix-synth PRIVATE pulp::format pulp::signal Catch2::Catch2WithMain)
target_include_directories(pulp-test-matrix-synth PRIVATE ${CMAKE_SOURCE_DIR}/examples/PulpSynth)
catch_discover_tests(pulp-test-matrix-synth)
include(${CMAKE_SOURCE_DIR}/examples/PulpSampler/pulp_sampler_sources.cmake)
add_executable(pulp-test-matrix-sampler
    test_matrix_sampler.cpp
    ${PULP_SAMPLER_IMPLEMENTATION})
target_link_libraries(pulp-test-matrix-sampler PRIVATE
    pulp::format pulp::audio pulp::signal Catch2::Catch2WithMain)
target_include_directories(pulp-test-matrix-sampler PRIVATE ${CMAKE_SOURCE_DIR}/examples/PulpSampler)
catch_discover_tests(pulp-test-matrix-sampler)
# Harness support lib: Processor-driven helpers; file-analysis lives in pulp::audio-analysis (tools/audio/analysis). See test/support/README.md.
add_library(pulp-audio-test-support STATIC support/audio_signal_generators.cpp support/render_scenario.cpp support/callback_cost_probe.cpp support/transition_scenario.cpp support/audio_contracts.cpp support/audio_doctor.cpp support/wav_bridge.cpp support/osc_wav_scenario.cpp)
target_link_libraries(pulp-audio-test-support PUBLIC pulp::format pulp::signal pulp::audio-analysis pulp::audio)
add_executable(pulp-test-golden test_golden_audio.cpp)
target_link_libraries(pulp-test-golden PRIVATE pulp-audio-test-support Catch2::Catch2WithMain)
target_include_directories(pulp-test-golden PRIVATE ${CMAKE_SOURCE_DIR}/examples/pulp-gain ${CMAKE_SOURCE_DIR}/examples/pulp-tone)
catch_discover_tests(pulp-test-golden)
add_executable(pulp-test-audio-tone-regression test_audio_tone_regression.cpp)
target_link_libraries(pulp-test-audio-tone-regression PRIVATE pulp-audio-test-support Catch2::Catch2WithMain)
target_include_directories(pulp-test-audio-tone-regression PRIVATE ${CMAKE_SOURCE_DIR}/examples/pulp-tone)
catch_discover_tests(pulp-test-audio-tone-regression)
add_executable(pulp-test-render-scenario test_render_scenario.cpp)
target_link_libraries(pulp-test-render-scenario PRIVATE pulp-audio-test-support Catch2::Catch2WithMain)
target_include_directories(pulp-test-render-scenario PRIVATE ${CMAKE_SOURCE_DIR}/examples/pulp-gain ${CMAKE_SOURCE_DIR}/examples/pulp-tone)
catch_discover_tests(pulp-test-render-scenario)
# Per-callback cost at state transitions. The operation-count gate is
# deterministic and stays on the required lane; its CPU-time twin
# ([performance]-tagged cases) is load-sensitive and carries the
# `performance` label.
pulp_add_test_suite(pulp-test-transition-cost
    SOURCES test_transition_cost.cpp test_transition_cost_timing.cpp
    LIBRARIES pulp-audio-test-support pulp::signal-fft-backend
    TEST_SPEC "~[performance]")
catch_discover_tests(pulp-test-transition-cost
    TEST_SPEC "[performance]"
    TEST_PREFIX "performance::"
    LABELS performance)
add_executable(pulp-test-audio-support test_audio_support.cpp)
target_link_libraries(pulp-test-audio-support PRIVATE pulp-audio-test-support Catch2::Catch2WithMain)
target_include_directories(pulp-test-audio-support PRIVATE ${CMAKE_SOURCE_DIR}/examples/pulp-gain)
catch_discover_tests(pulp-test-audio-support)
add_executable(pulp-test-audio-contracts test_audio_contracts.cpp test_audio_contracts_effect.cpp)
target_link_libraries(pulp-test-audio-contracts PRIVATE pulp-audio-test-support Catch2::Catch2WithMain)
target_include_directories(pulp-test-audio-contracts PRIVATE ${CMAKE_SOURCE_DIR}/examples/pulp-gain ${CMAKE_SOURCE_DIR}/examples/pulp-tone ${CMAKE_SOURCE_DIR}/examples/pulp-effect)
catch_discover_tests(pulp-test-audio-contracts)
add_executable(pulp-test-audio-doctor test_audio_doctor.cpp test_audio_spectral_compare.cpp)
target_link_libraries(pulp-test-audio-doctor PRIVATE pulp-audio-test-support Catch2::Catch2WithMain)
target_include_directories(pulp-test-audio-doctor PRIVATE ${CMAKE_SOURCE_DIR}/examples/pulp-effect)
catch_discover_tests(pulp-test-audio-doctor)
# WAV bridge: render an in-tree oscillator to a WAV the offline Python lane can
# read. The test proves the file round-trips the samples; the tool is the
# argv surface the Quality Lab shells out to.
pulp_add_test_group(pulp-test-group-app-audio-support
    LIBRARIES pulp-audio-test-support)
# Keep the bridge source directly on the grouped executable as well. The
# shared archive can otherwise retain an unextractable member on warm Apple
# linker invocations, even though the grouped tests reference it.
target_sources(pulp-test-group-app-audio-support PRIVATE support/wav_bridge.cpp)
pulp_add_test_suite(pulp-test-wav-bridge GROUP pulp-test-group-app-audio-support
    LIBRARIES pulp-audio-test-support)
# Keep the bridge source on the executable as well as the shared support
# archive. Some Apple linker invocations do not extract this archive member
# when the grouped test target is present, leaving the standalone tool's
# required writer unresolved.
add_executable(pulp-osc-render-wav osc_render_wav.cpp support/wav_bridge.cpp)
target_link_libraries(pulp-osc-render-wav PRIVATE pulp-audio-test-support)
# CLI argv smoke for the tool above: shells out per --engine and for --seed,
# asserting exit code + a non-empty WAV. See test_osc_render_wav_cli.cpp.
add_executable(pulp-test-osc-render-wav-cli test_osc_render_wav_cli.cpp)
target_link_libraries(pulp-test-osc-render-wav-cli PRIVATE
    pulp::platform Catch2::Catch2WithMain)
add_dependencies(pulp-test-osc-render-wav-cli pulp-osc-render-wav)
target_compile_definitions(pulp-test-osc-render-wav-cli PRIVATE
    PULP_OSC_RENDER_WAV_BINARY="$<TARGET_FILE:pulp-osc-render-wav>")
catch_discover_tests(pulp-test-osc-render-wav-cli)

# Exact sampler interpolation quality gates share Audio Doctor's projection and
# spectrum primitives. The sibling WAV tool exposes the same production
# interpolation path to the independent Python Quality Lab reference.
add_executable(pulp-test-sample-interpolation-quality
    test_sample_interpolation_quality.cpp)
target_link_libraries(pulp-test-sample-interpolation-quality PRIVATE
    pulp::audio-analysis Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-sample-interpolation-quality)
add_executable(pulp-sampler-render-wav sample_interpolation_render_wav.cpp)
target_link_libraries(pulp-sampler-render-wav PRIVATE pulp::audio)
add_executable(pulp-sampler-heritage-render-wav sample_heritage_render_wav.cpp)
target_link_libraries(pulp-sampler-heritage-render-wav PRIVATE pulp::audio)
option(PULP_AUDIO_QUALITY_LAB_GATE
    "Register the dependency-bearing Audio Quality Lab gates" OFF)
set(PULP_AUDIO_QUALITY_LAB_PYTHON "" CACHE FILEPATH
    "Python from an environment containing Quality Lab plus pytest dependencies")
if(PULP_AUDIO_QUALITY_LAB_GATE)
    if(NOT PULP_AUDIO_QUALITY_LAB_PYTHON OR
       NOT EXISTS "${PULP_AUDIO_QUALITY_LAB_PYTHON}")
        message(FATAL_ERROR
            "PULP_AUDIO_QUALITY_LAB_GATE requires "
            "-DPULP_AUDIO_QUALITY_LAB_PYTHON=/path/to/python with numpy, "
            "soundfile, quality_lab, and pytest available")
    endif()
    foreach(_pulp_sampler_aql_case IN ITEMS reference negative-control)
        if(_pulp_sampler_aql_case STREQUAL "reference")
            set(_pulp_sampler_aql_expression
                "test_ratio_sinc_matches_independent_offline_reference")
        else()
            set(_pulp_sampler_aql_expression
                "test_reference_comparison_has_a_working_negative_control")
        endif()
        pulp_add_quality_lab_pytest(sampler-quality-lab-${_pulp_sampler_aql_case}
            TEST_FILE tools/audio/quality-lab/tests/test_sampler_interpolation_reference.py
            FILTER "${_pulp_sampler_aql_expression}"
            ENV "PULP_SAMPLER_RENDER_WAV=$<TARGET_FILE:pulp-sampler-render-wav>"
                PULP_SAMPLER_AQL_REQUIRED=1
            LABELS sampler)
    endforeach()
    foreach(_pulp_sampler_heritage_case IN ITEMS reference negative-control)
        if(_pulp_sampler_heritage_case STREQUAL "reference")
            set(_pulp_sampler_heritage_expression "not negative_control")
        else()
            set(_pulp_sampler_heritage_expression "negative_control")
        endif()
        pulp_add_quality_lab_pytest(sampler-heritage-quality-lab-${_pulp_sampler_heritage_case}
            TEST_FILE tools/audio/quality-lab/tests/test_sampler_heritage_reference.py
            FILTER "${_pulp_sampler_heritage_expression}"
            ENV "PULP_SAMPLER_HERITAGE_RENDER_WAV=$<TARGET_FILE:pulp-sampler-heritage-render-wav>"
                PULP_SAMPLER_AQL_REQUIRED=1
            LABELS sampler heritage)
    endforeach()
    pulp_add_quality_lab_pytest(quality-lab-reference-free
        TEST_FILE tools/audio/quality-lab/tests/test_reference_free.py)
    # Display-only image artifacts: a report with and without them has an
    # identical gate view, no verdict module imports the exporter, and the
    # attached block carries no absolute paths. Uses a fake CLI; needs no build.
    pulp_add_quality_lab_pytest(quality-lab-artifacts
        TEST_FILE tools/audio/quality-lab/tests/test_artifacts.py
        TIMEOUT 300)
endif()
if(PULP_HAS_VST3)
    # The VST3 sibling of the CLAP null above: same deterministic Processor,
    # same stimulus, driven through the real PulpVst3Processor::process()
    # IAudioProcessor surface (ProcessData / AudioBusBuffers / IEventList /
    # IParameterChanges) instead of a C struct, and required to match the
    # HeadlessHost render bit-for-bit. Compiles vst3_plug_view.cpp for the GUI
    # symbols PulpVst3Processor::createView() references, mirroring
    # pulp-test-vst3-plugin-state.
    add_executable(pulp-test-vst3-audio-parity
        test_vst3_audio_parity.cpp
        ${PULP_TEST_VST3_VIEW_SOURCE}
    )
    target_link_libraries(pulp-test-vst3-audio-parity
        PRIVATE pulp-audio-test-support pulp::format Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-vst3-audio-parity PRIVATE
        PULP_VST3=1
        PULP_VST3_GUI=1
    )
    catch_discover_tests(pulp-test-vst3-audio-parity)

    # Note names published through IKeyswitchController — the VST3 surface a
    # host uses to label individual keys instead of showing bare pitches.
    # Compiles vst3_plug_view.cpp for the GUI symbols
    # PulpVst3Processor::createView() references, as above.
    add_executable(pulp-test-vst3-note-names
        test_vst3_note_names.cpp
        ${PULP_TEST_VST3_VIEW_SOURCE}
    )
    target_link_libraries(pulp-test-vst3-note-names
        PRIVATE pulp::format Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-vst3-note-names PRIVATE
        PULP_VST3=1
        PULP_VST3_GUI=1
    )
    catch_discover_tests(pulp-test-vst3-note-names)

    # The factory-preset program list (IUnitInfo) and the program-change
    # parameter that selects within it. Compiles vst3_plug_view.cpp for the GUI
    # symbols PulpVst3Processor::createView() references, as above.
    add_executable(pulp-test-vst3-program-list
        test_vst3_program_list.cpp
        ${PULP_TEST_VST3_VIEW_SOURCE}
    )
    target_link_libraries(pulp-test-vst3-program-list
        PRIVATE pulp::format Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-vst3-program-list PRIVATE
        PULP_VST3=1
        PULP_VST3_GUI=1
    )
    catch_discover_tests(pulp-test-vst3-program-list)
endif()

if(PULP_HAS_VST3)
    # The in-process VST3 host must publish a continuous sample timeline. A
    # stationary projectTimeSamples value while kPlaying is set is decoded by
    # conforming plug-ins as a transport jump on every block.
    add_executable(pulp-test-vst3-host-process-clock
        test_vst3_host_process_clock.cpp)
    target_link_libraries(pulp-test-vst3-host-process-clock
        PRIVATE pulp::host vst3-sdk Catch2::Catch2WithMain)
    target_include_directories(pulp-test-vst3-host-process-clock
        PRIVATE ${PULP_ROOT_DIR}/core/host/src)
    catch_discover_tests(pulp-test-vst3-host-process-clock)

    # Host-side VST3 separated-controller state sync
    # (pulp::host::detail::vst3_serialize_state / vst3_restore_state). The fakes
    # inherit the SDK's Component / EditController; vsteditcontroller.cpp is
    # compiled in directly because the vst3-sdk convenience library does not
    # include it.
    add_executable(pulp-test-vst3-state-sync
        test_vst3_state_sync.cpp
        ${VST3_SDK_DIR}/public.sdk/source/vst/vsteditcontroller.cpp
    )
    target_link_libraries(pulp-test-vst3-state-sync
        PRIVATE pulp::host vst3-sdk Catch2::Catch2WithMain)
    catch_discover_tests(pulp-test-vst3-state-sync)
endif()

if(PULP_HAS_VST3)
    # Host-side VST3 separated-model wiring: combined-vs-separated identity,
    # IConnectionPoint join/unwind, and the load-time controller state push
    # (pulp::host::detail::vst3_connection.hpp + vst3_push_component_state).
    # The fakes inherit the SDK's EditController and the combined-plug-in case
    # uses SingleComponentEffect; both come from the vst3-sdk library, so unlike
    # the sibling VST3 suites this one must NOT also compile
    # vsteditcontroller.cpp — that would duplicate every EditController symbol
    # vstsinglecomponenteffect.cpp.o already carries.
    add_executable(pulp-test-vst3-connection test_vst3_connection.cpp)
    target_link_libraries(pulp-test-vst3-connection
        PRIVATE pulp::host vst3-sdk Catch2::Catch2WithMain)
    catch_discover_tests(pulp-test-vst3-connection)

    # What a hosted VST3 plug-in sees from the VST3 slot: host name,
    # ProcessContext transport, offline and 64-bit setup, sidechain and aux
    # buses, the MIDI map both ways (IMidiMapping for controllers),
    # IComponentHandler feedback, and latency restarts reaching SignalGraph.
    # The EditController fake needs vsteditcontroller.cpp compiled in; this
    # suite uses no SingleComponentEffect, so nothing duplicates its symbols.
    add_executable(pulp-test-vst3-slot-process-fidelity
        test_vst3_slot_process_fidelity.cpp
        ${VST3_SDK_DIR}/public.sdk/source/vst/vsteditcontroller.cpp)
    target_link_libraries(pulp-test-vst3-slot-process-fidelity
        PRIVATE pulp::host vst3-sdk Catch2::Catch2WithMain)
    target_include_directories(pulp-test-vst3-slot-process-fidelity
        PRIVATE ${PULP_ROOT_DIR}/core/host/src)
    catch_discover_tests(pulp-test-vst3-slot-process-fidelity)
endif()

# The format-independent layer every hosted-plugin slot shares: bus binding,
# the MIDI view, the plugin-edit inbox, and transport validity.
add_executable(pulp-test-hosted-slot-process-request test_hosted_slot_process_request.cpp)
target_link_libraries(pulp-test-hosted-slot-process-request
    PRIVATE pulp::host Catch2::Catch2WithMain)
target_include_directories(pulp-test-hosted-slot-process-request
    PRIVATE ${PULP_ROOT_DIR}/core/host/src)
catch_discover_tests(pulp-test-hosted-slot-process-request)

if(PULP_HAS_VST3)
    # Host-side VST3 editor (IPlugView) negotiation seam
    # (pulp::host::detail::vst3_editor.hpp). The fake IPlugView inherits the SDK
    # CPluginView (in the vst3-sdk lib) and the fake controller inherits
    # EditController; vsteditcontroller.cpp is compiled in directly.
    add_executable(pulp-test-vst3-editor
        test_vst3_editor.cpp
        ${VST3_SDK_DIR}/public.sdk/source/vst/vsteditcontroller.cpp
    )
    target_link_libraries(pulp-test-vst3-editor
        PRIVATE pulp::host vst3-sdk Catch2::Catch2WithMain)
    catch_discover_tests(pulp-test-vst3-editor)
endif()

if(PULP_HAS_VST3 AND APPLE)
    # The real Vst3Slot editor path against a real NSView parent, via
    # make_vst3_slot (core/host/src is on the include path for that internal
    # header). Covers what no free-function seam can: a plug-in calling
    # IPlugFrame::resizeView from inside attached(). macOS-only because
    # create_editor_container is a stub elsewhere, so there is no parent to
    # hand a plug-in.
    add_executable(pulp-test-vst3-hosted-editor
        test_vst3_hosted_editor.mm
        ${VST3_SDK_DIR}/public.sdk/source/vst/vsteditcontroller.cpp
    )
    target_link_libraries(pulp-test-vst3-hosted-editor
        PRIVATE pulp::host vst3-sdk Catch2::Catch2WithMain "-framework AppKit")
    target_include_directories(pulp-test-vst3-hosted-editor
        PRIVATE ${PULP_ROOT_DIR}/core/host/src)
    catch_discover_tests(pulp-test-vst3-hosted-editor)
endif()

if(PULP_HAS_CLAP)
    # Adapter-vs-direct audio null: renders one deterministic Processor through
    # HeadlessHost and through the real CLAP adapter and requires the bits to
    # match across a sample-rate x block-size sweep, plus the output-parameter
    # publication the audio itself cannot observe. HeadlessHost shares no adapter
    # code, so the reference cannot drift with the thing it is checking.
    add_executable(pulp-test-adapter-audio-parity test_adapter_audio_parity.cpp)
    target_link_libraries(pulp-test-adapter-audio-parity PRIVATE pulp-audio-test-support clap Catch2::Catch2WithMain)
    # PulpClapPlugin gates members on PULP_CLAP_GUI; a TU that disagrees with
    # libpulp-format about the struct size gets clap_init writing past the object.
    target_compile_definitions(pulp-test-adapter-audio-parity PRIVATE PULP_CLAP_GUI=1)
    catch_discover_tests(pulp-test-adapter-audio-parity)
endif()

# Mode-estimator calibration: renders known modes and measures them back, so its
# fixtures are source-owned and it needs no example plugin.
pulp_add_test_suite(pulp-test-modal-analysis GROUP pulp-test-group-app-audio-support
    LIBRARIES pulp-audio-test-support
    TIMEOUT 300)
# Measured-versus-reported latency. Its fixture is a source-owned delay line, so
# it needs no example plugin.
add_executable(pulp-test-latency-contract test_latency_contract.cpp)
target_link_libraries(pulp-test-latency-contract PRIVATE pulp-audio-test-support Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-latency-contract)
# DSPX-06 graph timing evaluator. This is a direct host contract proof, kept
# separate from the measured audio latency fixture so its refusal vocabulary and
# graph-state preservation are exercised through the public host API.
add_executable(pulp-test-dspx06-graph-timing test_dspx06_graph_timing.cpp)
target_link_libraries(pulp-test-dspx06-graph-timing PRIVATE pulp::host Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-dspx06-graph-timing)
# Stream-start fidelity of the STFT/WOLA engine: the first samples after
# prepare()/reset() must come back at full strength, delayed by the reported
# latency. Rendered through RenderScenario, so it shares the audio test support.
add_executable(pulp-test-spectral-stream-start test_spectral_frame_engine_stream_start.cpp)
add_executable(pulp-test-routed-spectral-ports test_routed_spectral_ports.cpp test_routed_spectral_faults.cpp harness/rt_allocation_probe.cpp)
add_executable(pulp-test-routed-spectral-allocation-failure
    test_routed_spectral_allocation_failure.cpp)
target_link_libraries(pulp-test-routed-spectral-ports PRIVATE pulp::host Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-routed-spectral-ports
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)
target_link_libraries(pulp-test-routed-spectral-allocation-failure PRIVATE
    pulp::host Catch2::Catch2WithMain)
pulp_scaled_test_timeout(_pulp_routed_spectral_allocation_failure_timeout 120)
catch_discover_tests(pulp-test-routed-spectral-allocation-failure
    PROPERTIES TIMEOUT "${_pulp_routed_spectral_allocation_failure_timeout}"
               RESOURCE_LOCK pulp_realtime_worker_pool)
target_link_libraries(pulp-test-spectral-stream-start PRIVATE pulp-audio-test-support Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-spectral-stream-start)
# Finite spectral stream end-of-stream rule (internal host header) checked
# against the analysis frame grid at several codec geometries.
add_executable(pulp-test-spectral-finite-stream-rule test_spectral_finite_stream_rule.cpp)
target_link_libraries(pulp-test-spectral-finite-stream-rule PRIVATE pulp::host Catch2::Catch2WithMain)
target_include_directories(pulp-test-spectral-finite-stream-rule
    PRIVATE ${PULP_ROOT_DIR}/core/host/src)
catch_discover_tests(pulp-test-spectral-finite-stream-rule)

# Two-asset spectral source at non-default codec geometries, checked against an
# independent double-precision analysis grid and inverse DFT/OLA oracle.
add_executable(pulp-test-spectral-asset-geometry test_spectral_asset_geometry.cpp
    harness/rt_allocation_probe.cpp)
target_link_libraries(pulp-test-spectral-asset-geometry PRIVATE pulp::host Catch2::Catch2WithMain)
target_include_directories(pulp-test-spectral-asset-geometry
    PRIVATE ${PULP_ROOT_DIR}/core/host/src)
catch_discover_tests(pulp-test-spectral-asset-geometry
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)

# Single-stream spectral asset source at dividing and non-dividing hops,
# checked against an independent analysis grid, inverse DFT/OLA oracle and
# direct guarded synthesis of the stored frames.
add_executable(pulp-test-spectral-asset-source test_spectral_asset_source.cpp
    harness/rt_allocation_probe.cpp)
target_link_libraries(pulp-test-spectral-asset-source PRIVATE pulp::host Catch2::Catch2WithMain)
target_include_directories(pulp-test-spectral-asset-source
    PRIVATE ${PULP_ROOT_DIR}/core/host/src)
catch_discover_tests(pulp-test-spectral-asset-source
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)

pulp_add_test_suite(pulp-test-oversampling-latency-contract
    GROUP pulp-test-group-app-audio-support
    LIBRARIES pulp-audio-test-support)
add_executable(pulp-test-cli-audio-validate test_cli_audio_validate.cpp)
target_link_libraries(pulp-test-cli-audio-validate PRIVATE pulp::audio pulp::platform Catch2::Catch2WithMain)
pulp_bind_cli_shellout_target(pulp-test-cli-audio-validate)
catch_discover_tests(pulp-test-cli-audio-validate)

# `pulp audio inspect` shell-out: raw-PCM refusal, schema ids, basename
# redaction, decode-limit facts, extension-blind sniffing, exit codes.
add_executable(pulp-test-cli-audio-inspect test_cli_audio_inspect.cpp)
target_link_libraries(pulp-test-cli-audio-inspect PRIVATE pulp::audio pulp::platform Catch2::Catch2WithMain)
pulp_bind_cli_shellout_target(pulp-test-cli-audio-inspect)
catch_discover_tests(pulp-test-cli-audio-inspect)

if(NOT ANDROID AND NOT IOS AND PULP_ENABLE_GPU AND PROJECT_IS_TOP_LEVEL)
    add_executable(pulp-test-cli-audio-analyze test_cli_audio_analyze.cpp)
    target_link_libraries(pulp-test-cli-audio-analyze PRIVATE
        pulp::audio pulp::platform Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-cli-audio-analyze PRIVATE
        PULP_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    pulp_bind_cli_shellout_target(pulp-test-cli-audio-analyze)
    pulp_test_spawns(pulp-test-cli-audio-analyze pulp-cli)
    pulp_test_data(pulp-test-cli-audio-analyze NO_DEFINE PATHS docs/status/cli-commands.yaml)
    catch_discover_tests(pulp-test-cli-audio-analyze)
endif()

add_executable(pulp-test-cli-audio-compare test_cli_audio_compare.cpp)
target_link_libraries(pulp-test-cli-audio-compare PRIVATE pulp::platform Catch2::Catch2WithMain)
pulp_bind_cli_shellout_target(pulp-test-cli-audio-compare)
# The spawned pulp-cpp reads the shipped tool registry to resolve the tool.
pulp_test_data(pulp-test-cli-audio-compare NO_DEFINE PATHS tools/packages/tool-registry.json)
catch_discover_tests(pulp-test-cli-audio-compare)

# Spectrogram and waveform image pipelines (tools/audio/analysis rasterizers).
# Golden PNG comparison and regeneration both go through ImageIO, so those cases
# run on macOS and skip elsewhere; the render layer is not linked here.
add_executable(pulp-test-audio-image-raster test_audio_image_raster.cpp)
target_link_libraries(pulp-test-audio-image-raster PRIVATE pulp::audio-analysis Catch2::Catch2WithMain)
if(APPLE)
    target_sources(pulp-test-audio-image-raster PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/png_rgba_decode_apple.cpp)
    target_link_libraries(pulp-test-audio-image-raster PRIVATE
        "-framework ImageIO" "-framework CoreGraphics" "-framework CoreFoundation")
endif()
pulp_test_data(pulp-test-audio-image-raster PATHS test/fixtures/audio/images)
catch_discover_tests(pulp-test-audio-image-raster)

# The PNG writer behind the `pulp audio` image verbs: dependency-free, so the
# test compiles it directly and links only the runtime for zlib.
add_executable(pulp-test-audio-png-encoder
    test_audio_png_encoder.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/audio_png_encoder.cpp)
target_include_directories(pulp-test-audio-png-encoder PRIVATE ${CMAKE_SOURCE_DIR}/tools/cli)
target_link_libraries(pulp-test-audio-png-encoder PRIVATE pulp::runtime Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-audio-png-encoder)

# Shell-out coverage for `pulp audio spectrogram` and `pulp audio waveform`.
add_executable(pulp-test-cli-audio-image test_cli_audio_image.cpp)
target_link_libraries(pulp-test-cli-audio-image PRIVATE pulp::audio pulp::runtime pulp::platform Catch2::Catch2WithMain)
pulp_bind_cli_shellout_target(pulp-test-cli-audio-image)
catch_discover_tests(pulp-test-cli-audio-image)

add_executable(pulp-test-cli-audio-latency test_cli_audio_latency.cpp)
target_link_libraries(pulp-test-cli-audio-latency PRIVATE pulp::platform Catch2::Catch2WithMain)
# The optional CLAP fixture is declared after test/ by the top-level project.
function(pulp_bind_render_fixture)
    if(TARGET pulp-isolated-clap-fixture)
        target_compile_definitions(pulp-test-cli-audio-latency PRIVATE
            PULP_STIMULUS_PLUGIN="$<TARGET_FILE:pulp-isolated-clap-fixture>")
        target_link_libraries(pulp-test-cli-audio-latency PRIVATE pulp::audio)
        add_dependencies(pulp-test-cli-audio-latency pulp-isolated-clap-fixture)
    endif()
endfunction()
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL pulp_bind_render_fixture)
pulp_bind_cli_shellout_target(pulp-test-cli-audio-latency)
catch_discover_tests(pulp-test-cli-audio-latency)
# Audio-probe RT output-boundary allocation counters.
add_executable(pulp-test-audio-probe test_audio_probe.cpp harness/rt_allocation_probe.cpp)
target_link_libraries(pulp-test-audio-probe PRIVATE pulp::audio pulp::runtime Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-audio-probe)
# Audio determinism matrix: SR × block sweep, framework invariants (pass-through, silence, block invariance, re-prepare).
add_executable(pulp-test-audio-matrix test_audio_determinism_matrix.cpp)
target_link_libraries(pulp-test-audio-matrix PRIVATE pulp::format pulp::signal Catch2::Catch2WithMain)
target_include_directories(pulp-test-audio-matrix PRIVATE ${CMAKE_SOURCE_DIR}/examples/pulp-gain ${CMAKE_SOURCE_DIR}/examples/pulp-tone)
catch_discover_tests(pulp-test-audio-matrix)

add_executable(pulp-test-performance-gesture test_performance_gesture.cpp)
target_link_libraries(pulp-test-performance-gesture PRIVATE pulp::audio Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-performance-gesture)
# Cross-platform byte golden. Keep contraction policy target-local: this test
# owns a deliberately exact arithmetic contract; unrelated production/test
# targets retain the project's normal optimization policy. It is stricter than
# tools/cmake/PulpFloatingPointContraction.cmake, which turns contraction off
# only for GCC and leaves Clang/AppleClang contracting within one expression.
# It is not load-bearing on AppleClang today: removing it leaves the golden
# byte-exact (measured 2026-10-05). It guards the golden
# (test/fixtures/audio/cross_platform_signal_chain.wav) against a future
# in-expression a*b+c that AppleClang's default `on` would fuse, because the
# golden's contract is byte stability across compilers. GCC gets `off` from the
# project policy; MSVC keeps /fp:strict.
add_executable(pulp-test-cross-platform-audio-golden
    test_cross_platform_audio_golden.cpp)
target_link_libraries(pulp-test-cross-platform-audio-golden
    PRIVATE pulp::audio pulp::signal Catch2::Catch2WithMain)
pulp_test_data(pulp-test-cross-platform-audio-golden
    PATHS test/fixtures/audio/cross_platform_signal_chain.wav)
target_compile_options(pulp-test-cross-platform-audio-golden PRIVATE
    $<$<COMPILE_LANG_AND_ID:CXX,AppleClang,Clang,GNU>:-ffp-contract=off>
    $<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/fp:strict>)
catch_discover_tests(pulp-test-cross-platform-audio-golden)
# Audio edge-case corpus: zero blocks, denormals, impulse pos, DC extremes, mid-block param change, re-prepare. Framework contract only.
add_executable(pulp-test-audio-edge-cases test_audio_edge_cases.cpp)
target_link_libraries(pulp-test-audio-edge-cases PRIVATE pulp::format pulp::signal Catch2::Catch2WithMain)
target_include_directories(pulp-test-audio-edge-cases PRIVATE ${CMAKE_SOURCE_DIR}/examples/pulp-gain)
catch_discover_tests(pulp-test-audio-edge-cases)
# Golden-file tests for PulpEffect (separate to avoid enum collision with PulpGain)
add_executable(pulp-test-golden-effect test_golden_effect.cpp)
target_link_libraries(pulp-test-golden-effect PRIVATE pulp-audio-test-support Catch2::Catch2WithMain)
target_include_directories(pulp-test-golden-effect PRIVATE ${CMAKE_SOURCE_DIR}/examples/pulp-effect)
catch_discover_tests(pulp-test-golden-effect)
# Negative-path tests (NaN, Inf, extreme sample rates, edge cases)
add_executable(pulp-test-negative-path test_negative_path.cpp)
target_link_libraries(pulp-test-negative-path PRIVATE pulp::format Catch2::Catch2WithMain)
target_include_directories(pulp-test-negative-path PRIVATE ${CMAKE_SOURCE_DIR}/examples/pulp-gain ${CMAKE_SOURCE_DIR}/examples/pulp-tone)
catch_discover_tests(pulp-test-negative-path)
# iOS foundation tests (platform detection, safe area geometry, touch events,
# AUv3 HostApp template shape).
pulp_add_test_suite(pulp-test-ios-foundation GROUP pulp-test-group-app-view
    LIBRARIES pulp::view pulp::platform)
pulp_test_data(pulp-test-ios-foundation PATHS templates/ios-auv3/HostApp/ContentView.swift
    templates/ios-auv3/HostApp/Info.plist.in templates/ios-auv3/Info.plist.in)
# Identity/UUID tests
pulp_add_test_suite(pulp-test-identity LIBRARIES pulp::runtime)
# WebView tests (requires PULP_BUILD_WEBVIEW — WebViewPanel::create is only compiled when ON)
if(PULP_BUILD_WEBVIEW)
    add_executable(pulp-test-webview test_web_view.cpp)
    target_link_libraries(pulp-test-webview PRIVATE pulp::view pulp::view-webview Catch2::Catch2WithMain)
    catch_discover_tests(pulp-test-webview)

    # G2: examples/webview-plugin native-editor retention + host-agnostic attach.
    # Links pulp::format (ViewBridge lifecycle) + pulp::view (NativeViewHost /
    # WebViewPanel) and includes the example header directly.
    pulp_add_test_suite(pulp-test-webview-plugin-example
        SOURCES test_webview_plugin_example.cpp
        LIBRARIES pulp::format pulp::view pulp::view-webview pulp::state)
endif()

# WebView backend detection smoke — always built. Validates that
# `pulp::view::detect_webview_backend()` returns one of the documented
# identifiers ("wkwebview", "webview2", "webkitgtk", "chromium", "none")
# on every supported OS and keeps the native WebView backend identifier
# contract aligned with the public WebView guide.
if(WIN32)
    pulp_add_test_suite(pulp-test-webview-backend-detect GROUP pulp-test-group-app-view
        LIBRARIES pulp::view
        LABELS "windows-pr-quarantine")
else()
    pulp_add_test_suite(pulp-test-webview-backend-detect GROUP pulp-test-group-app-view
        LIBRARIES pulp::view)
endif()

# Linked alone, view-platform has no WebView provider, so it reports "none".
pulp_add_test_suite(pulp-test-webview-backend-platform
    LIBRARIES pulp::view-platform)

# The detector and each per-OS probe are compiled by exactly one core/view
# target, so no binary can link two disagreeing definitions.
pulp_test_retired_in_vellum_mode(view-webview-detector-owner _pulp_retired)
if(NOT _pulp_retired)
    get_property(_pulp_view_dir_targets DIRECTORY "${CMAKE_SOURCE_DIR}/core/view" PROPERTY BUILDSYSTEM_TARGETS)
    set(_pulp_view_target_sources "")
    foreach(_pulp_view_dir_target IN LISTS _pulp_view_dir_targets)
        get_target_property(_pulp_view_dir_sources ${_pulp_view_dir_target} SOURCES)
        if(_pulp_view_dir_sources)
            string(REPLACE ";" "|" _pulp_view_dir_sources "${_pulp_view_dir_sources}")
            list(APPEND _pulp_view_target_sources "${_pulp_view_dir_target}=${_pulp_view_dir_sources}")
        endif()
    endforeach()
    string(REPLACE ";" "," _pulp_view_target_sources "${_pulp_view_target_sources}")
    add_test(NAME view-webview-detector-owner
        COMMAND ${CMAKE_COMMAND} "-DVIEW_TARGET_SOURCES=${_pulp_view_target_sources}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_view_webview_detector_owner.cmake")
    set_tests_properties(view-webview-detector-owner PROPERTIES LABELS "pr;view")
    unset(_pulp_view_dir_targets)
    unset(_pulp_view_target_sources)
endif()

# MIDI 2.0 UMP/MPE tests
pulp_add_test_suite(pulp-test-ump-mpe GROUP pulp-test-group-app-midi
    LIBRARIES pulp::midi)

# MPE voice tracker tests
if(WIN32)
    pulp_add_test_suite(pulp-test-mpe-voice-tracker GROUP pulp-test-group-app-midi
        LIBRARIES pulp::midi
        LABELS "windows-pr-quarantine")
else()
    pulp_add_test_suite(pulp-test-mpe-voice-tracker GROUP pulp-test-group-app-midi
        LIBRARIES pulp::midi)
endif()

pulp_add_test_suite(pulp-test-midi-parameter-write GROUP pulp-test-group-app-midi
    LIBRARIES pulp::midi)
if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    include("${PULP_ROOT_DIR}/test/support/PulpHeaderWeight.cmake")
    pulp_add_header_weight_test(pulp-midi-parameter-write-header-weight
        HEADER pulp/midi/parameter_write.hpp
        USAGE pulp::midi
        FORBID "choc/|pulp/(view|render|canvas|host)/|CoreMIDI/|filesystem"
        MAX_LINES 65000)
endif()

# MPE configuration from incoming MIDI (MCM, pitch-bend-range RPN) and builders
pulp_add_test_suite(pulp-test-mpe-configuration-messages GROUP pulp-test-group-app-midi
    LIBRARIES pulp::midi)

# MPE synth voice helpers (voice, allocator, glide detector)
pulp_add_test_suite(pulp-test-mpe-synth-voice
    SOURCES test_mpe_synth_voice.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::midi)

# Plugin hosting tests (scanner, signal graph)
add_executable(pulp-test-host test_host.cpp harness/rt_allocation_probe.cpp)
target_link_libraries(pulp-test-host PRIVATE pulp::host Catch2::Catch2WithMain)
# On Apple, the AU host-slot tests (test_plugin_slot_au.mm) ride along — they
# reuse pulp::host + rt_allocation_probe here and must stay off non-Apple (.mm/MSVC).
if(APPLE)
  target_sources(pulp-test-host PRIVATE test_plugin_slot_au.mm)
endif()
# The AUAudioUnit slot hosting Apple's own Audio Units out of process: real
# plugin binaries present on every Mac, so nothing is installed.
if(APPLE)
  add_executable(pulp-test-auv3-slot test_plugin_slot_auv3.mm)
  target_link_libraries(pulp-test-auv3-slot PRIVATE pulp::host Catch2::Catch2WithMain
      "-framework AudioToolbox" "-framework AVFoundation" "-framework Foundation")
  # The embedded-editor case launches the application and a remote view, which
  # can end a menu another test process is tracking; it shares that suite's lock.
  catch_discover_tests(pulp-test-auv3-slot TEST_SPEC "~[editor]")
  catch_discover_tests(pulp-test-auv3-slot
      TEST_SPEC "[editor]"
      PROPERTIES RESOURCE_LOCK pulp_native_menu_tracking)
endif()
# PulpGain_CLAP fixture wiring lives in the ROOT CMakeLists.txt after
# add_subdirectory(examples) (test/ registered first, so a TARGET guard here
# never sees it). The stress case stays in the binary for manual replay, out
# of the default CTest set (flaky; gated target below).
catch_discover_tests(pulp-test-host TEST_SPEC "~[flaky]")

# SignalGraph tests carved out of test_host.cpp to keep the parent
# Focused. No CLAP fixture needed — these exercise pure graph
# routing/topology, not plugin loading.
add_executable(pulp-test-host-signal-graph test_host_signal_graph.cpp
    test_host_signal_graph_prepared_edit.cpp
    test_custom_node_diagnostics.cpp)
target_sources(pulp-test-host-signal-graph PRIVATE
    $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
    $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>)
target_link_libraries(pulp-test-host-signal-graph PRIVATE pulp::host Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-host-signal-graph
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)

pulp_add_test_suite(pulp-test-custom-node-enumeration GROUP pulp-test-group-app-host
    LIBRARIES pulp::host)

pulp_add_test_suite(pulp-test-dspx01-descriptor-registry GROUP pulp-test-group-app-host
    SOURCES test_dspx01_descriptor_registry.cpp
    LIBRARIES pulp::host)

pulp_add_test_suite(pulp-test-bounded-delay-descriptor GROUP pulp-test-group-app-host
    SOURCES test_bounded_delay_descriptor.cpp
    LIBRARIES pulp::host)

pulp_add_test_suite(pulp-test-sample-kernel-registry GROUP pulp-test-group-app-host
    LIBRARIES pulp::host)

pulp_add_test_suite(pulp-test-sample-region-planner GROUP pulp-test-group-app-host
    SOURCES test_sample_region_plan.cpp
            test_sample_region_proof.cpp
    LIBRARIES pulp::host)

# Exercise the same public API from an installed SDK, outside the source tree.
add_test(NAME cmake-custom-node-enumeration-sdk-consumer
    COMMAND ${CMAKE_COMMAND}
        -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
        "-DPULP_PARENT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
        "-DPULP_PARENT_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
        "-DPULP_PARENT_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
        "-DPULP_PARENT_INSTRUMENTATION_CXX_FLAGS=${_sdk_consumer_instrumentation_compile_flags}"
        "-DPULP_PARENT_INSTRUMENTATION_LINKER_FLAGS=${_sdk_consumer_instrumentation_link_flags}"
        "-DPULP_PARENT_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_custom_node_enumeration_sdk_consumer.cmake)
set_tests_properties(cmake-custom-node-enumeration-sdk-consumer PROPERTIES
    LABELS "cmake;sdk;host;custom-node;slow"
    TIMEOUT 300)

add_test(NAME cmake-sample-kernel-sdk-consumer
    COMMAND ${CMAKE_COMMAND}
        -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
        "-DPULP_PARENT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
        "-DPULP_PARENT_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
        "-DPULP_PARENT_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
        "-DPULP_PARENT_INSTRUMENTATION_CXX_FLAGS=${_sdk_consumer_instrumentation_compile_flags}"
        "-DPULP_PARENT_INSTRUMENTATION_LINKER_FLAGS=${_sdk_consumer_instrumentation_link_flags}"
        "-DPULP_PARENT_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_sample_kernel_sdk_consumer.cmake)
set_tests_properties(cmake-sample-kernel-sdk-consumer PROPERTIES
    LABELS "cmake;sdk;host;sample-kernel;slow"
    TIMEOUT 300)

# Each public SignalGraph contract must compile from a clean translation unit.
# This catches accidental transitive-include dependencies without adding a
# runtime test binary.
add_library(pulp-test-host-signal-graph-headers OBJECT
    header_compile/host_custom_node_type.cpp
    header_compile/host_signal_graph_authoring.cpp
    header_compile/host_signal_graph_node.cpp
    header_compile/host_signal_graph_connection.cpp
    header_compile/host_signal_graph_runtime.cpp
    header_compile/host_signal_graph_execution_snapshot.cpp
    header_compile/host_signal_graph_execution_status.cpp
    header_compile/host_signal_graph_executor_contract.cpp
    header_compile/host_signal_graph_executor_routing.cpp
    header_compile/host_signal_graph_prepared_topology_edit.cpp
    header_compile/host_signal_graph_control.cpp
    header_compile/host_processor_signal_graph_binding.cpp
    header_compile/host_signal_graph_umbrella.cpp)
target_link_libraries(pulp-test-host-signal-graph-headers PRIVATE pulp::host)

# Bake-layer parameter injection (Forge Probe A, production path). Exercises the
# BakedGraphProcessor injection mailbox + ParamCursor over the routed executor;
# reuses the same RT-allocation probe wiring as the signal-graph suite.
add_executable(pulp-test-baked-graph-param-injection test_baked_graph_param_injection.cpp)
target_sources(pulp-test-baked-graph-param-injection PRIVATE
    $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
    $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>)
target_link_libraries(pulp-test-baked-graph-param-injection
    PRIVATE pulp::host pulp::signal Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-baked-graph-param-injection)

# Forge lo-fi DSP catalog (F2-b). Bakes each catalog node (filter / waveshaper /
# dry-wet / noise / bitcrush) and proves injecting its macro knob changes the
# baked output over the same production injection path; same RT-probe wiring.
add_executable(pulp-test-forge-lofi-catalog test_forge_lofi_catalog.cpp)
target_sources(pulp-test-forge-lofi-catalog PRIVATE
    $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
    $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>)
target_link_libraries(pulp-test-forge-lofi-catalog
    PRIVATE pulp::host pulp::signal Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-forge-lofi-catalog)

# Focused host-boundary contract for the separately owned analog VCF adapter.
add_executable(pulp-test-forge-analog-vcf-catalog
    test_forge_analog_vcf_catalog.cpp)
target_sources(pulp-test-forge-analog-vcf-catalog PRIVATE
    $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
    $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>)
target_link_libraries(pulp-test-forge-analog-vcf-catalog
    PRIVATE pulp::host pulp::signal Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-forge-analog-vcf-catalog)

# License-clean percussion engines at the Forge bake boundary: stable node and
# parameter contracts, lowering, injection, determinism, and RT behavior.
add_executable(pulp-test-forge-drum-catalog
    test_forge_drum_catalog.cpp)
target_sources(pulp-test-forge-drum-catalog PRIVATE
    $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
    $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>)
target_link_libraries(pulp-test-forge-drum-catalog
    PRIVATE pulp::host pulp::signal Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-forge-drum-catalog)

pulp_add_test_suite(pulp-test-forge-drum-param-efficacy GROUP pulp-test-group-app-host
    LIBRARIES pulp::host pulp::signal)

# Analog-modelled VCF core + four measured voicings. The dedicated executable
# keeps its render-heavy calibration/stability suite isolated from the smaller
# Forge lo-fi catalog contract tests while sharing the production RT probe.
add_executable(pulp-test-analog-vcf test_analog_vcf.cpp)
target_sources(pulp-test-analog-vcf PRIVATE
    $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
    $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>)
target_link_libraries(pulp-test-analog-vcf
    PRIVATE pulp::signal pulp::audio-analysis pulp::native-components Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-analog-vcf TEST_SPEC "~[slow]")
catch_discover_tests(pulp-test-analog-vcf
    TEST_SPEC "[slow]"
    TEST_PREFIX "slow::"
    LABELS slow)

# NativeHandleVisitor pure-header pattern test. No plugin loading
# required; uses lightweight mock slots to exercise dispatch.
pulp_add_test_suite(pulp-test-native-handle-visitor GROUP pulp-test-group-app-host
    LIBRARIES pulp::host)

# Opt-in real-plugin integration runner. Builds only when
# PULP_REAL_PLUGIN_TESTS=ON. Even when built, individual TEST_CASEs SKIP
# (via WARN + return) when their fixture binary is not on disk, so the
# binary is safe to run on machines that haven't populated the cache.
# Drive the cache with: python3 tools/scripts/fetch_real_plugins.py
if(PULP_REAL_PLUGIN_TESTS)
    add_executable(pulp-test-real-plugins integration/real_plugin_runner.cpp)
    target_link_libraries(pulp-test-real-plugins
        PRIVATE pulp::host Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-real-plugins PRIVATE
        PULP_REAL_PLUGINS_TOML="${CMAKE_CURRENT_SOURCE_DIR}/integration/real_plugins.toml")
    catch_discover_tests(pulp-test-real-plugins)
endif()

# Fixture-resolver unit test. Always built (no real plugin binaries
# required, no pulp::host link), exercises the
# pinned-vs-developer-supplied lane logic that
# `pulp-test-real-plugins` shares via integration/real_plugin_fixture.hpp.
add_executable(pulp-test-real-plugin-runner-cache
    integration/test_real_plugin_fixture.cpp)
pulp_test_data(pulp-test-real-plugin-runner-cache NO_DEFINE
    PATHS test/integration/real_plugins.toml)
target_link_libraries(pulp-test-real-plugin-runner-cache
    PRIVATE Catch2::Catch2WithMain)
target_compile_definitions(pulp-test-real-plugin-runner-cache PRIVATE
    PULP_REAL_PLUGINS_TOML="${CMAKE_CURRENT_SOURCE_DIR}/integration/real_plugins.toml")
catch_discover_tests(pulp-test-real-plugin-runner-cache)

# Host regression coverage — end-to-end scan / load / process /
# unload lifecycle, scanner failure modes (moduleinfo.json + manifest.ttl),
# state round-trip, and hot-reload race-cleanliness. Separate binary so a
# failing regression case fingers the guilty surface without clouding
# pulp-test-host's scope.
add_executable(pulp-test-host-regression test_host_regression.cpp)
target_link_libraries(pulp-test-host-regression
    PRIVATE pulp::host Catch2::Catch2WithMain)
# PulpGain_CLAP fixture wiring for pulp-test-host-regression lives in the ROOT
# CMakeLists.txt block after add_subdirectory(examples) (see note above).
catch_discover_tests(pulp-test-host-regression)

# Stress test for the SignalGraph hot-reload race (the tracked issue). Runs the
# specific Catch2 case 100 times in a row via a shell wrapper, exiting
# at the first failure. Gated behind PULP_STRESS_FLAKY_TESTS so routine
# CI doesn't pay the ~5s cost; nightly cron / on-demand runs flip the
# flag on. Repeated failures under stress would prove the race is real
# (vs once-in-50-runs Namespace timing-noise) and unblock a
# deterministic-repro fix.
#
# Why a wrapper instead of CTest's REPEAT property: REPEAT only takes
# effect when ctest is invoked with `--repeat until-fail:N` on the
# command line — a property alone is silently a no-op. A shell loop
# inside the test command guarantees repetition without depending on
# how the caller invokes ctest.
if(DEFINED ENV{PULP_STRESS_FLAKY_TESTS} AND NOT "$ENV{PULP_STRESS_FLAKY_TESTS}" STREQUAL "")
    if(WIN32)
        # PowerShell branch already shows full stdout; that's intentional —
        # the failing iteration's Catch2 assertion context + RNG seed need
        # to land in the ctest log so the failure is replayable. Per-
        # success noise is the cost.
        add_test(NAME pulp-test-signal-graph-hot-reload-stress
            COMMAND powershell -Command
                "for ($i = 1; $i -le 100; $i++) { & '$<TARGET_FILE:pulp-test-host-regression>' 'SignalGraph hot-reload mid-audio is race-free via snapshot publish' --rng-seed=time; if ($LASTEXITCODE -ne 0) { Write-Host \"stress failed on iteration $i\"; exit 1 } } Write-Host 'stress ok (100/100)'")
    else()
        # POSIX branch buffers each iteration's stdout into a temp file
        # and only prints it on failure. The earlier `>/dev/null` shape
        # discarded failure diagnostics; the whole point of the stress
        # harness is to capture a replayable seed when an iteration
        # fails, so silently dropping Catch2's assertion context defeats
        # it.
        # On success, the per-iteration buffer is overwritten on the
        # next loop; only the final iteration's (or first failure's)
        # contents survive in /tmp, with the loop's own "stress ok"
        # / "stress failed on iteration N" line as the visible signal.
        add_test(NAME pulp-test-signal-graph-hot-reload-stress
            COMMAND bash -c
                "set -e; out=$(mktemp); trap 'rm -f \"$out\"' EXIT; for i in $(seq 1 100); do if ! '$<TARGET_FILE:pulp-test-host-regression>' 'SignalGraph hot-reload mid-audio is race-free via snapshot publish' --rng-seed=time >\"$out\" 2>&1; then echo \"stress failed on iteration $i — Catch2 output:\"; cat \"$out\"; exit 1; fi; done; echo 'stress ok (100/100)'")
    endif()
    set_tests_properties(pulp-test-signal-graph-hot-reload-stress PROPERTIES
        LABELS "host;graph;hot-reload;race;stress;issue-669"
        TIMEOUT 600)
endif()

# GraphSerializer round-trip tests
pulp_add_test_suite(pulp-test-graph-serializer GROUP pulp-test-group-app-host
    LIBRARIES pulp::host)

# GraphSerializer plugin-node resolution against the known plugin roots. Its
# own process: the fixture paths are baked in with $<TARGET_FILE:...>, it
# loads a real CLAP, and it runs the scan worker, none of which the grouped
# serializer suite declares it does. The editor-less link-floor CLAP is the
# loadable plugin; it is not built on Windows, where those cases skip.
if(PULP_HAS_CLAP AND NOT IOS AND NOT ANDROID)
    pulp_add_test_suite(pulp-test-graph-plugin-resolution
        LIBRARIES pulp::host
        COMPILE_DEFINITIONS
            PULP_SCAN_FIXTURE_PROBE_CLAP="$<TARGET_FILE:pulp-test-fixture-clap-probe>"
            PULP_SCAN_FIXTURE_ABORT_CLAP="$<TARGET_FILE:pulp-test-fixture-clap-abort>"
            PULP_SCAN_WORKER_PATH="$<TARGET_FILE:pulp-scan-worker>"
            PULP_TEST_NO_EDITOR_CLAP="${CMAKE_BINARY_DIR}/CLAP/Pulp No Editor Link Floor.clap")
    pulp_test_spawns(pulp-test-graph-plugin-resolution
        pulp-test-fixture-clap-probe
        pulp-test-fixture-clap-abort
        pulp-scan-worker
        PulpNoEditorLinkFloor_CLAP)
endif()

# Real VST3 and CLAP bundles of the Pulp Host Probe fixture
# (test/fixtures/host_probe), loaded through PluginSlot::load. The probe reports
# what its host delivered (transport, offline mode, sample rate, block size,
# sidechain, mapped MIDI) and, on command, edits its own parameter or changes
# its latency, so the test checks host behavior from inside a real plug-in.
# The fixture directory is configured after test/, so gate on the same flags
# it uses; target dependencies resolve at generate time.
if((PULP_HAS_VST3 OR PULP_HAS_CLAP) AND NOT (PULP_IOS OR ANDROID OR EMSCRIPTEN OR WIN32))
    add_executable(pulp-test-host-probe-bundles test_host_probe_bundles.cpp)
    target_link_libraries(pulp-test-host-probe-bundles
        PRIVATE pulp::host pulp::format pulp::events Catch2::Catch2WithMain)
    target_include_directories(pulp-test-host-probe-bundles PRIVATE ${PULP_ROOT_DIR}/test)
    if(PULP_HAS_VST3)
        add_dependencies(pulp-test-host-probe-bundles PulpHostProbe_VST3)
        # CMake's BUNDLE property is Apple-only: on macOS the VST3 is the
        # .vst3 bundle directory, on Linux the build assembles the SDK-layout
        # bundle, and PluginSlot's VST3 loader opens either.
        if(APPLE OR UNIX)
            # Linux loads the SDK-layout bundle the build assembles.
            set(_pulp_host_probe_vst3 "${CMAKE_BINARY_DIR}/VST3/Pulp Host Probe.vst3")
        else()
            set(_pulp_host_probe_vst3 "$<TARGET_FILE:PulpHostProbe_VST3>")
        endif()
        target_compile_definitions(pulp-test-host-probe-bundles PRIVATE
            PULP_TEST_HOST_PROBE_VST3="${_pulp_host_probe_vst3}")
    endif()
    if(PULP_HAS_CLAP)
        add_dependencies(pulp-test-host-probe-bundles PulpHostProbe_CLAP)
        target_compile_definitions(pulp-test-host-probe-bundles PRIVATE
            PULP_TEST_HOST_PROBE_CLAP="$<IF:$<BOOL:${APPLE}>,${CMAKE_BINARY_DIR}/CLAP/Pulp Host Probe.clap,$<TARGET_FILE:PulpHostProbe_CLAP>>")
    endif()
    # The AU component, hosted through the AUAudioUnit slot.
    if(APPLE AND PULP_HAS_AUSDK)
        add_dependencies(pulp-test-host-probe-bundles PulpHostProbe_AU PulpHostMidiProbe_AU)
        target_compile_definitions(pulp-test-host-probe-bundles PRIVATE
            PULP_TEST_HOST_PROBE_AU="${CMAKE_BINARY_DIR}/AU/Pulp Host Probe.component"
            PULP_TEST_HOST_MIDI_PROBE_AU="${CMAKE_BINARY_DIR}/AU/Pulp Host MIDI Probe.component")
        target_link_libraries(pulp-test-host-probe-bundles PRIVATE
            "-framework AudioToolbox" "-framework CoreFoundation")
    endif()
    catch_discover_tests(pulp-test-host-probe-bundles)
endif()

# The format adapters at product scale: the Pulp Scale Probe fixture
# (test/fixtures/scale_probe, 2,000 parameters, six stereo outputs and a stereo
# input) loaded as each format's real bundle through PluginSlot. The bundles
# test checks IDs, state, the format's own bus reports, per-bus tones and a
# zero-allocation audio callback; its [performance] case times the per-block
# parameter sync and is registered under that label (outside the required gate).
if((PULP_HAS_VST3 OR PULP_HAS_CLAP) AND NOT (PULP_IOS OR ANDROID OR EMSCRIPTEN OR WIN32))
    add_executable(pulp-test-host-scale-probe-bundles
        test_host_scale_probe_bundles.cpp test_host_scale_probe_sync_cost.cpp
        harness/rt_allocation_probe.cpp)
    target_link_libraries(pulp-test-host-scale-probe-bundles PRIVATE pulp::audio-analysis)
    foreach(_scale_test pulp-test-host-scale-probe-bundles)
        target_link_libraries(${_scale_test}
            PRIVATE pulp::host pulp::format Catch2::Catch2WithMain)
        target_include_directories(${_scale_test} PRIVATE ${PULP_ROOT_DIR}/test)
        if(PULP_HAS_VST3)
            add_dependencies(${_scale_test} PulpScaleProbe_VST3)
            if(APPLE)
                set(_pulp_scale_probe_vst3 "${CMAKE_BINARY_DIR}/VST3/Pulp Scale Probe.vst3")
            else()
                set(_pulp_scale_probe_vst3 "$<TARGET_FILE:PulpScaleProbe_VST3>")
            endif()
            target_compile_definitions(${_scale_test} PRIVATE
                PULP_TEST_SCALE_PROBE_VST3="${_pulp_scale_probe_vst3}")
        endif()
        if(PULP_HAS_CLAP)
            add_dependencies(${_scale_test} PulpScaleProbe_CLAP)
            target_compile_definitions(${_scale_test} PRIVATE
                PULP_TEST_SCALE_PROBE_CLAP="$<IF:$<BOOL:${APPLE}>,${CMAKE_BINARY_DIR}/CLAP/Pulp Scale Probe.clap,$<TARGET_FILE:PulpScaleProbe_CLAP>>")
        endif()
        if(APPLE AND PULP_HAS_AUSDK)
            add_dependencies(${_scale_test} PulpScaleProbe_AU)
            target_compile_definitions(${_scale_test} PRIVATE
                PULP_TEST_SCALE_PROBE_AU="${CMAKE_BINARY_DIR}/AU/Pulp Scale Probe.component")
            target_link_libraries(${_scale_test} PRIVATE
                "-framework AudioToolbox" "-framework CoreFoundation")
        endif()
    endforeach()
    # The native VST3 bus query reaches the SDK interfaces and the host
    # application the slots initialize plug-ins with.
    if(PULP_HAS_VST3)
        target_link_libraries(pulp-test-host-scale-probe-bundles PRIVATE vst3-sdk)
        target_include_directories(pulp-test-host-scale-probe-bundles
            PRIVATE ${PULP_ROOT_DIR}/core/host/src)
    endif()
    # The timing case is tagged [performance]: it gets its own registration
    # under that label, and every other case stays on the required lane.
    catch_discover_tests(pulp-test-host-scale-probe-bundles TEST_SPEC "~[performance]")
    catch_discover_tests(pulp-test-host-scale-probe-bundles
        TEST_SPEC "[performance]"
        TEST_PREFIX "performance::"
        PROPERTIES LABELS performance)
endif()

# The same per-block parameter sync, counted instead of timed: the CLAP and
# VST3 adapters run in this process around the scale probe processor, so the
# counters in adapter_boundary.hpp are theirs. Required lane: counts cannot
# flake.
if(PULP_HAS_CLAP AND PULP_HAS_VST3 AND TARGET pulp-format-clap-core
   AND NOT (PULP_IOS OR ANDROID OR EMSCRIPTEN OR WIN32))
    add_executable(pulp-test-scale-param-sync-ops
        test_scale_param_sync_ops.cpp
        ${PULP_TEST_VST3_VIEW_SOURCE})
    target_link_libraries(pulp-test-scale-param-sync-ops PRIVATE
        pulp::host pulp::format pulp::format-clap-core clap vst3-sdk Catch2::Catch2WithMain)
    target_include_directories(pulp-test-scale-param-sync-ops PRIVATE
        ${PULP_ROOT_DIR}/test ${PULP_ROOT_DIR}/core/host/src)
    target_compile_definitions(pulp-test-scale-param-sync-ops PRIVATE PULP_VST3=1 PULP_VST3_GUI=1)
    catch_discover_tests(pulp-test-scale-param-sync-ops)
endif()

# NetworkServiceDiscovery backend-dispatch tests
pulp_add_test_suite(pulp-test-network-service-discovery LIBRARIES pulp::events)

# WAMv2 + WebCLAP format adapter tests
add_executable(pulp-test-wam-wclap test_wam_wclap.cpp
    ${CMAKE_SOURCE_DIR}/core/format/src/wasm/wam_adapter.cpp
)
target_link_libraries(pulp-test-wam-wclap PRIVATE pulp::format Catch2::Catch2WithMain)
target_include_directories(pulp-test-wam-wclap PRIVATE
    ${CMAKE_SOURCE_DIR}/core/format/include
)
catch_discover_tests(pulp-test-wam-wclap)

# CLAP webview extension tests
add_executable(pulp-test-clap-webview test_clap_webview.cpp
    ${CMAKE_SOURCE_DIR}/core/format/src/wasm/clap_webview.cpp
)
target_link_libraries(pulp-test-clap-webview PRIVATE pulp::format Catch2::Catch2WithMain)
target_include_directories(pulp-test-clap-webview PRIVATE
    ${CMAKE_SOURCE_DIR}/core/format/include
)
catch_discover_tests(pulp-test-clap-webview)

# Web demo plugin tests (PulpPluck, PulpChorus)
add_executable(pulp-test-web-demos test_web_demos.cpp)
target_link_libraries(pulp-test-web-demos PRIVATE pulp::format Catch2::Catch2WithMain)
target_include_directories(pulp-test-web-demos PRIVATE
    ${CMAKE_SOURCE_DIR}/examples/web-demos
    ${CMAKE_SOURCE_DIR}/examples/pulp-pluck
)
catch_discover_tests(pulp-test-web-demos)

# AI Designer: design tool layout/parity tests
pulp_add_test_suite(pulp-test-design-tool-layout GROUP pulp-test-group-app-view
    LIBRARIES pulp::view pulp::state)
pulp_test_data(pulp-test-design-tool-layout PATHS examples/design-tool/*.js)

add_executable(pulp-test-design-debug-contracts test_design_debug_contracts.cpp)
target_link_libraries(pulp-test-design-debug-contracts PRIVATE
    pulp::view
    pulp::state
    Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-design-debug-contracts)

# AI Designer: style pack tests
pulp_add_test_suite(pulp-test-style-pack GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

# Removed: pulp-test-token-diff (test_token_diff.cpp) and pulp-test-showcase
# (test_showcase.cpp) were placeholder TEST_CASE("...") { REQUIRE(true); }
# stubs for design-tool C++ classes that never shipped. The design tool
# landed as JS via core/view/js/web-compat* and widget_bridge's
# applyTokenDiff JS binding; there is no C++ surface to verify here.
# File a new focused test if a C++
# token-diff or Showcase class is ever added.

# WindowManager multi-window framework tests
pulp_add_test_suite(pulp-test-window-manager GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

# Multi-window rendering fairness + per-window RenderLoop isolation
# Mirrors pulp-test-render-loop:
# compiles render_loop.cpp directly with PULP_RENDER_LOOP_FORCE_TIMER=1 so
# the test runs headlessly on every host (GPU off / no native vsync source).
add_executable(pulp-test-multi-window
    test_multi_window.cpp
    ${CMAKE_SOURCE_DIR}/core/render/src/render_loop.cpp)
target_compile_definitions(pulp-test-multi-window PRIVATE
    PULP_RENDER_LOOP_FORCE_TIMER=1)
target_include_directories(pulp-test-multi-window PRIVATE
    ${CMAKE_SOURCE_DIR}/core/render/include
    ${CMAKE_SOURCE_DIR}/core/render/src)
target_link_libraries(pulp-test-multi-window PRIVATE
    pulp::view
    pulp::runtime
    Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-multi-window)

# ── Theme management, widgets, asset system ─────────────────────────────────

# Theme contrast utilities (WCAG AA)
pulp_add_test_suite(pulp-test-theme-contrast GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

# Theme preset library (38 tweakcn + derivation)
pulp_add_test_suite(pulp-test-theme-presets GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

# Button widgets — theme-token wiring + rgba()-clamp bug-fix regression guard
pulp_add_test_suite(pulp-test-buttons GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

# Gap widgets — Badge/Banner/Toast/EmptyState/Stepper/Pan/Popover/Dialog/ChannelStrip
pulp_add_test_suite(pulp-test-gap-widgets GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

# Widget gallery — themed board of every primitive; builds + renders
pulp_add_test_suite(pulp-test-widget-gallery GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

# The sizing delegate, and the two widgets reworked to consult it: a menu that
# can compute its whole geometry with no canvas and no paint, and a label whose
# inline editor is a real child view.
pulp_add_test_suite(pulp-test-widget-metrics GROUP pulp-test-group-app-view
    LIBRARIES pulp::view)

# The Forge semantic-descriptor contract: descriptors must agree with the DSP
# they annotate, in both directions. Carries the negative controls that prove
# the audit fails closed on a grown, shrunk, or mislabelled catalog node.
pulp_add_test_suite(pulp-test-forge-descriptor-audit GROUP pulp-test-group-app-host
    LIBRARIES pulp::host)
pulp_test_data(pulp-test-forge-descriptor-audit PATHS docs/status/forge-catalog.json)

# Reviewed process API calls: each of these starts only system tools or a
# fork of itself, never a target this tree builds (tools/cmake/PulpTestData.cmake).
pulp_test_spawns(pulp-test-coreaudio-native-lifetime NONE REASON "forks itself without exec and loads nothing the tree builds")

# pulp-test-host loads PulpGain.clap and PulpSynth.clap when examples are
# built (the edges and paths are added in the top-level CMakeLists.txt, after
# examples/); without examples those cases skip and it loads only system or
# temp plugins.
# pulp-test-host-regression loads PulpGain.clap the same way and otherwise only
# fake bundles in a scratch directory; pulp-test-group-app-host loads the
# in-process built-in instrument.
if(NOT PULP_BUILD_EXAMPLES)
    pulp_test_spawns(pulp-test-host NONE REASON "without examples its bundle cases skip, it loads only system or temp plugins, nothing the tree builds")
    pulp_test_spawns(pulp-test-host-regression NONE REASON "without examples it loads only fake bundles in a scratch directory, nothing the tree builds")
endif()
pulp_test_spawns(pulp-test-group-app-host NONE REASON "loads the in-process built-in instrument, nothing the tree builds as a separate bundle")

# Reviewed plugin-loader calls (tools/cmake/PulpTestData.cmake).
pulp_test_spawns(pulp-test-plugin-manager-panel NONE REASON "drops rows whose paths under /plugins, /p and /nonexistent do not exist, so the loader loads nothing the tree builds")
pulp_test_spawns(pulp-test-host-signal-graph NONE REASON "adds in-memory PluginSlot instances and one PluginInfo whose path /tmp/not-a-plugin.clap does not exist, so it loads nothing the tree builds")

# Spectral asset save/replay persistence and its installed-SDK consumer.
include("${CMAKE_CURRENT_LIST_DIR}/a3_spectral_replay_tests.cmake")

# The host's link closure must stay free of Pulp's view stack.
include("${CMAKE_CURRENT_LIST_DIR}/host_link_edge_tests.cmake")
