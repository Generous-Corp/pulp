# Core runtime, canvas, scheduler, and signal-graph test registrations.
# Included by test/CMakeLists.txt; keep related test registrations here.

include(${CMAKE_SOURCE_DIR}/tools/cmake/PulpControlShipping.cmake)

# Whether a GPU test may skip for lack of a GPU, from the operating system rather
# than Pulp's own GPU stack (support/gpu_device_expectation.hpp). Every GPU-audio
# and GPU-compute suite that would otherwise skip on a failed device links it.
add_library(pulp-test-gpu-expectation STATIC support/gpu_device_expectation.cpp)
if(APPLE)
    target_sources(pulp-test-gpu-expectation PRIVATE support/gpu_device_expectation_mac.mm)
    target_link_libraries(pulp-test-gpu-expectation PRIVATE "-framework Metal" "-framework Foundation")
endif()
target_include_directories(pulp-test-gpu-expectation PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(pulp-test-gpu-expectation PUBLIC Catch2::Catch2)
set_target_properties(pulp-test-gpu-expectation PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
pulp_add_test_suite(pulp-test-gpu-device-expectation
    SOURCES test_gpu_device_expectation.cpp
    LIBRARIES pulp-test-gpu-expectation)

# GPU-audio hardware-evidence targets (PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF). The
# required macOS gate compiles them but never runs them: their tests carry the
# gpu-proof label, which every CI ctest selection excludes
# (tools/ci/ctest_gate_args.py), and their executables carry PULP_GPU_PROOF so
# the script-input inventory does not track them (tools/scripts/script_test_inputs.py).
# Hardware receipts stay owner-run on a physical GPU. Bracket each proof block
# with pulp_gpu_proof_begin() and pulp_gpu_proof_end().
macro(pulp_gpu_proof_begin)
    get_property(_pulp_gpu_proof_tests_before DIRECTORY PROPERTY TESTS)
    get_property(_pulp_gpu_proof_targets_before DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    get_property(_pulp_gpu_proof_includes_before DIRECTORY PROPERTY TEST_INCLUDE_FILES)
endmacro()
function(pulp_gpu_proof_end)
    if(NOT PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF)
        message(FATAL_ERROR "pulp_gpu_proof_end() outside an exact-provider proof block: "
                            "only PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF targets are gpu-proof")
    endif()
    # Catch discovery (pulp_add_test_suite, catch_discover_tests) registers its
    # cases from a TEST_INCLUDE_FILES script after the build, so they are not
    # in the TESTS property below and would reach every gate selection without
    # the gpu-proof label. Proof blocks register with add_test instead.
    get_property(_includes DIRECTORY PROPERTY TEST_INCLUDE_FILES)
    foreach(_include IN LISTS _includes)
        if(NOT _include IN_LIST _pulp_gpu_proof_includes_before)
            message(FATAL_ERROR "pulp_gpu_proof_end(): a proof block registered "
                                "build-time discovered tests (${_include}), which cannot carry "
                                "the gpu-proof label; register the proof binary with add_test")
        endif()
    endforeach()
    get_property(_tests DIRECTORY PROPERTY TESTS)
    foreach(_test IN LISTS _tests)
        if(_test IN_LIST _pulp_gpu_proof_tests_before)
            continue()
        endif()
        set_property(TEST "${_test}" APPEND PROPERTY LABELS gpu-proof)
        get_test_property("${_test}" SKIP_RETURN_CODE _skip)
        get_test_property("${_test}" FIXTURES_SETUP _setup)
        if(NOT _skip AND NOT _setup)
            set_tests_properties("${_test}" PROPERTIES SKIP_RETURN_CODE 77)
        endif()
    endforeach()
    get_property(_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    foreach(_target IN LISTS _targets)
        if(NOT _target IN_LIST _pulp_gpu_proof_targets_before)
            set_property(TARGET "${_target}" PROPERTY PULP_GPU_PROOF TRUE)
        endif()
    endforeach()
endfunction()

if(TARGET pulp::inspect-control)
    add_executable(pulp-test-control-shipping-real-component
        control_shipping_real_component_fixture.cpp)
    target_link_libraries(pulp-test-control-shipping-real-component
        PRIVATE pulp::inspect-control)
    _pulp_cache_control_declarations(pulp-test-control-shipping-real-component
        developer-local "dev.pulp.instance/read@1" FALSE)
    _pulp_configure_control_shipping(pulp-test-control-shipping-real-component
        "dev.pulp.test.control-shipping-real-component"
        "Control Shipping Real Component")
    _pulp_attach_control_shipping(pulp-test-control-shipping-real-component
        pulp-test-control-shipping-real-component Standalone)
    add_test(NAME control-shipping-real-component-runs
        COMMAND pulp-test-control-shipping-real-component)
    set_tests_properties(control-shipping-real-component-runs PROPERTIES
        LABELS "control;ship;commit-bound")
endif()

# Grouped executables for this manifest (pulp_add_test_group in
# tools/cmake/PulpTestSuite.cmake): each member keeps its own registration
# and properties; only the binary behind them is shared. Members are grouped
# by the compile line they already had: pulp::signal, pulp::runtime,
# pulp::view (pulp::audio, pulp::canvas and pulp::runtime add nothing to it),
# pulp::signal + pulp::audio-analysis, pulp::standalone (the one C++23 line
# here), pulp::events, pulp::platform, pulp::canvas, pulp::gpu-audio with and
# without the private source root on the include path, the two private
# gpu_audio TUs compiled without a library, pulp::audio (+ pulp::signal),
# pulp::runtime + httplib, pulp::osc and pulp::state. A suite stays on its
# own when it needs its own process or compile line: the RT allocation
# probes (harness/rt_allocation_probe.cpp, incl. the three shared-io
# session suites), the RT-intercept dsl-processor, the two -fno-exceptions
# header probes, the tracing guard whose binary is nm-scanned after the
# build, ipc (its fixture path is baked in with $<TARGET_FILE:...>), the
# wav-memory-decoder POST_BUILD symbol check, and the suites whose line no
# sibling shares (simd, crossfade, live-kernel-crossfade-null).
pulp_add_test_group(pulp-test-group-core-signal
    LIBRARIES pulp::signal pulp::signal-fft-backend pulp::dataplane-audio)
pulp_add_test_group(pulp-test-group-core-runtime LIBRARIES pulp::runtime)
pulp_add_test_group(pulp-test-group-core-view
    LIBRARIES pulp::view pulp::audio pulp::canvas pulp::runtime)
pulp_add_test_group(pulp-test-group-core-analysis
    LIBRARIES pulp::signal pulp::audio-analysis pulp::signal-modal-spec)
# The Standalone suites below test the view-free Standalone core, so in the
# in-tree Vellum UI mode the group links PULP_TEST_STANDALONE without a view;
# the suites that test the Standalone chrome itself are retired from that mode.
if(PULP_UI_FROM_VELLUM_IN_TREE)
    set(_pulp_test_standalone_group_libs ${PULP_TEST_STANDALONE} pulp::audio)
else()
    set(_pulp_test_standalone_group_libs ${PULP_TEST_STANDALONE} pulp::audio pulp::view)
endif()
pulp_add_test_group(pulp-test-group-core-standalone
    LIBRARIES ${_pulp_test_standalone_group_libs})
pulp_add_test_group(pulp-test-group-core-events LIBRARIES pulp::events pulp::runtime)
pulp_add_test_group(pulp-test-group-core-platform LIBRARIES pulp::platform)
pulp_add_test_group(pulp-test-group-core-canvas LIBRARIES pulp::canvas)
pulp_add_test_group(pulp-test-group-core-gpu-audio-signal
    LIBRARIES pulp::gpu-audio pulp::audio pulp::signal pulp-test-gpu-expectation)
pulp_add_test_group(pulp-test-group-core-gpu-audio-private
    LIBRARIES pulp::gpu-audio pulp::audio pulp-test-gpu-expectation
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)
pulp_add_test_group(pulp-test-group-core-gpu-shared-io-private
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)
pulp_add_test_group(pulp-test-group-core-audio LIBRARIES pulp::audio pulp::signal)
pulp_add_test_group(pulp-test-group-core-runtime-http
    LIBRARIES pulp::runtime pulp-cpp-httplib)
pulp_add_test_group(pulp-test-group-core-osc LIBRARIES pulp::osc)
pulp_add_test_group(pulp-test-group-core-state LIBRARIES pulp::state pulp::runtime)

# Analytics tests
pulp_add_test_suite(pulp-test-analytics GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime)

# runtime::Slot<T> / runtime::Handoff<T> — the two real-time publication modes.
# Includes N-thread hammer tests that assert reclamation never runs on the
# reader/consumer thread.
pulp_add_test_suite(pulp-test-runtime-slot
    SOURCES test_runtime_slot.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::runtime)

# Tracing subsystem guard (Perfetto, dev-only). Asserts a default build has
# tracing OFF. When PULP_TRACING=OFF, also nm-scan the binary to prove no
# Perfetto symbols leaked (best-effort; mirrors the AssertNoJsSymbols guard).
pulp_add_test_suite(pulp-test-tracing LIBRARIES pulp::runtime)
# Session lifecycle + macro smoke. Config-agnostic: OFF verifies the no-op
# contract; ON emits spans from two threads and byte-checks the flushed trace.
pulp_add_test_suite(pulp-test-tracing-session GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime)

# The canvas trace category must stay populated. Drives a compositing layer
# through a RecordingCanvas, so it needs no GPU and runs in the PULP_TRACING=ON
# lane, which configures GPU off. test_trace_frame_pipeline asserts the same
# spans but requires GPU capture, so it can never be the guard.
pulp_add_test_suite(pulp-test-tracing-canvas-layers GROUP pulp-test-group-core-view
    LIBRARIES pulp::runtime pulp::view pulp::canvas)

# Perfetto auto-flush timeout: cancel-before-deadline, join-on-cancel (the
# property that makes plug-in module unload safe), re-arm replacing rather than
# adding a timer, and the session-generation guard that stops a stale timer
# truncating a later capture. Runs in the DEFAULT PULP_TRACING=OFF build.
pulp_add_test_suite(pulp-test-trace-timeout GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime)
if(NOT PULP_TRACING AND NOT WIN32)
    add_custom_command(TARGET pulp-test-tracing POST_BUILD
        COMMAND ${CMAKE_COMMAND}
            -DBIN=$<TARGET_FILE:pulp-test-tracing>
            -P ${CMAKE_SOURCE_DIR}/tools/cmake/AssertNoTracingSymbols.cmake
        VERBATIM
        COMMENT "Verifying default build has no Perfetto symbols")
endif()

# Crypto tests (SHA-256, MD5, AES, machine ID)
pulp_add_test_suite(pulp-test-crypto GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime)

# Ed25519 (RFC 8032).
pulp_add_test_suite(pulp-test-ed25519 GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime)
pulp_add_test_suite(pulp-test-x25519 GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime)

# IPC (InterprocessConnection) tests
add_executable(pulp-connected-child-process-fixture
    fixtures/connected_child_process_fixture.cpp)
target_link_libraries(pulp-connected-child-process-fixture PRIVATE pulp::events)

if(WIN32)
    pulp_add_test_suite(pulp-test-ipc
        LIBRARIES pulp::events pulp::runtime
        LABELS "windows-pr-quarantine")
else()
    pulp_add_test_suite(pulp-test-ipc LIBRARIES pulp::events pulp::runtime)
endif()
add_dependencies(pulp-test-ipc pulp-connected-child-process-fixture)
target_compile_definitions(pulp-test-ipc PRIVATE
    "PULP_TEST_CONNECTED_CHILD_FIXTURE=\"$<TARGET_FILE:pulp-connected-child-process-fixture>\"")
catch_discover_tests(pulp-test-ipc
    TEST_SPEC "[lifecycle]"
    TEST_PREFIX "lifecycle::"
    PROPERTIES LABELS lifecycle)

pulp_add_test_suite(pulp-test-ipc-endpoints GROUP pulp-test-group-core-events
    LIBRARIES pulp::events pulp::runtime)

# AttributedString and TextLayout tests
pulp_add_test_suite(pulp-test-attributed-string GROUP pulp-test-group-core-canvas
    LIBRARIES pulp::canvas)

# i18n translation tests
pulp_add_test_suite(pulp-test-i18n GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime)

# StateTree and ObservableValue tests
pulp_add_test_suite(pulp-test-state-tree GROUP pulp-test-group-core-state
    LIBRARIES pulp::state pulp::runtime)

# StateTree transactions, undo recording, moves and checked edits
pulp_add_test_suite(pulp-test-state-tree-transaction GROUP pulp-test-group-core-state
    LIBRARIES pulp::state pulp::runtime)
pulp_add_test_suite(pulp-test-state-tree-undo GROUP pulp-test-group-core-state
    LIBRARIES pulp::state pulp::runtime)
pulp_add_test_suite(pulp-test-state-tree-move GROUP pulp-test-group-core-state
    LIBRARIES pulp::state pulp::runtime)
pulp_add_test_suite(pulp-test-state-tree-validated GROUP pulp-test-group-core-state
    LIBRARIES pulp::state pulp::runtime)

# GUI component tests (table, toolbar, concertina, buttons, lasso)
pulp_add_test_suite(pulp-test-gui-components GROUP pulp-test-group-core-view
    LIBRARIES pulp::view)

pulp_add_test_suite(pulp-test-table-list-box GROUP pulp-test-group-core-view
    LIBRARIES pulp::view)

# CodeEditor / FileBasedDocument / RecentlyOpenedFilesList tests
pulp_add_test_suite(pulp-test-code-editor GROUP pulp-test-group-core-view
    LIBRARIES pulp::view)

# CodeEditor per-language tokenizer coverage.
pulp_add_test_suite(pulp-test-code-editor-tokenizer GROUP pulp-test-group-core-view
    LIBRARIES pulp::view)

# PropertiesFile JSON persistence tests
pulp_add_test_suite(pulp-test-properties GROUP pulp-test-group-core-state
    SOURCES test_properties_file.cpp LIBRARIES pulp::state pulp::runtime)

# XmlPropertiesFile: canonical bytes, tolerant reads, fail-closed loads,
# atomic save and no-change-no-write.
pulp_add_test_suite(pulp-test-xml-properties-file GROUP pulp-test-group-core-state
    SOURCES test_xml_properties_file.cpp LIBRARIES pulp::state pulp::runtime)

# AudioDeviceManager persistence + MIDI hub.
pulp_add_test_suite(pulp-test-audio-device-manager
    SOURCES test_audio_device_manager.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::audio pulp::midi pulp::state pulp::runtime)

# OutputDeviceSession: follow-default, named choice, unplug/replug.
pulp_add_test_suite(pulp-test-output-device-session
    SOURCES test_output_device_session.cpp
    LIBRARIES pulp::audio pulp::runtime)

# DSP enhancement tests (dry/wet mixer, processor duplicator, matrix, special functions)
pulp_add_test_suite(pulp-test-dsp-enhancements GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)

# Product-independent spectrum-weighted loudness compensation and its RT contract.
pulp_add_test_suite(pulp-test-loudness-compensation
    SOURCES test_loudness_compensation.cpp
    LIBRARIES pulp::signal)

# Elliptic / Jacobi special functions (pulp::signal::special). Kept in its
# own binary so future elliptic IIR design tests can live
# beside it without bloating pulp-test-dsp-enhancements.
pulp_add_test_suite(pulp-test-special-functions GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)

# Animation & 3D math tests
pulp_add_test_suite(pulp-test-animation-3d GROUP pulp-test-group-core-view
    LIBRARIES pulp::view)

# AnimatorSet / 3D types tests
pulp_add_test_suite(pulp-test-animator-set GROUP pulp-test-group-core-view
    LIBRARIES pulp::view)

# Runtime utility tests (mmap, temp file, dynlib, base64, range, child process)
pulp_add_test_suite(pulp-test-runtime-utils GROUP pulp-test-group-core-runtime-http
    LIBRARIES pulp::runtime pulp-cpp-httplib)

# HTTP headers, incremental response delivery, cancellation, and compatibility.
pulp_add_test_suite(pulp-test-http GROUP pulp-test-group-core-runtime-http
    LIBRARIES pulp::runtime pulp-cpp-httplib)

# Dropped connections. Starts itself as a child process, so it needs POSIX.
if(NOT WIN32)
    pulp_add_test_suite(pulp-test-http-reset
        LIBRARIES pulp::runtime pulp-cpp-httplib
        INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/runtime/src)

    # Uploads that wait for the server's go-ahead.
    pulp_add_test_suite(pulp-test-http-expect
        LIBRARIES pulp::runtime pulp-cpp-httplib)
endif()

# MAC address parser/formatter.
pulp_add_test_suite(pulp-test-mac-address GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime)

# URL parser + percent-encoding + query helpers.
pulp_add_test_suite(pulp-test-url GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime)

# Result<T,E> header-only utility.
pulp_add_test_suite(pulp-test-runtime-result GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime)

# Untrusted relative-path screening shared by every archive, manifest and
# asset guard.
pulp_add_test_suite(pulp-test-safe-relative-path GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime)

# XML and ZIP/GZIP compression tests
pulp_add_test_suite(pulp-test-xml-zip GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime)

# pulp_add_binary_data(COMPRESS) round trip through zlib_decompress. The module
# is included here because GPU-off configures never load the app/UI modules
# that otherwise bring it in.
include(${CMAKE_SOURCE_DIR}/tools/cmake/PulpEmbedData.cmake)
pulp_add_binary_data(pulp-test-embed-compress-data
    SOURCES ${CMAKE_SOURCE_DIR}/core/view/js/css-colors.js
    NAMESPACE embed_compress_fixture
    COMPRESS)
pulp_add_test_suite(pulp-test-embed-compress
    LIBRARIES pulp::runtime pulp-test-embed-compress-data
    COMPILE_DEFINITIONS
        "PULP_TEST_EMBED_COMPRESS_SOURCE=\"${CMAKE_SOURCE_DIR}/core/view/js/css-colors.js\"")
pulp_test_data(pulp-test-embed-compress NO_DEFINE PATHS core/view/js/css-colors.js)

add_subdirectory(portable_dsp)

# SIMD operations and aligned buffer tests
pulp_add_test_suite(pulp-test-simd LIBRARIES pulp::runtime pulp::signal)

# The DSP layer's kernel library must stay reachable from pulp::signal without
# pulp-runtime, whose archive carries the HTTP/TLS stack. The binary proves the
# symbols resolve; a closure walk proves nothing heavier came with them.
pulp_add_test_suite(pulp-test-simd-signal-link LIBRARIES pulp::signal)
# The closure assertion runs from the root CMakeLists.txt, after
# PulpLinkFloor is loaded.

# Every pulp::simd kernel on every compiled backend against the scalar
# reference (bit-exact where one rounding is involved, a derived bound where
# the accumulation order differs), flush-to-zero on and off, plus a
# zero-allocation check.
pulp_add_test_suite(pulp-test-simd-parity
    SOURCES test_simd_parity.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal pulp::audio pulp::audio-analysis)

# Complex kernels (interleaved and split multiply, conjugate multiply,
# multiply-accumulate, magnitude, phase, power spectrum) on every compiled
# backend against the scalar reference, and the reference against long double.
pulp_add_test_suite(pulp-test-simd-complex
    SOURCES test_simd_complex.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal)

# Vector math (exp, log, sin, cos, sincos, tanh, sqrt, wrap_phase) and the
# precise / fast accuracy tiers: measured error against the documented bounds on
# every compiled backend, special values, position independence and no
# allocation. "pulp-test-simd-math [accuracy-report]" prints the measured maxima.
pulp_add_test_suite(pulp-test-simd-math
    SOURCES test_simd_math.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal)

# The header's inline scalar fallback for builds that list sources by hand:
# only the include directory, deliberately no pulp::simd link.
add_executable(pulp-test-simd-header-fallback test_simd_header_fallback.cpp)
target_include_directories(pulp-test-simd-header-fallback PRIVATE
    "${PULP_ROOT_DIR}/core/simd/include")
target_compile_features(pulp-test-simd-header-fallback PRIVATE cxx_std_20)
target_link_libraries(pulp-test-simd-header-fallback PRIVATE Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-simd-header-fallback)

# FirFilterT on a linear history over pulp::simd::correlate/dot, against a
# sequential reference across compactions and block sizes.
pulp_add_test_suite(pulp-test-fir-filter
    SOURCES test_fir_filter.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal pulp::audio pulp::audio-analysis)

# Drag-and-drop tests
pulp_add_test_suite(pulp-test-dnd GROUP pulp-test-group-core-view
    SOURCES test_drag_drop.cpp test_drag_session_lifetime.cpp
    LIBRARIES pulp::view)
pulp_add_test_suite(pulp-test-musical-typing GROUP pulp-test-group-core-view
    SOURCES test_musical_typing.cpp LIBRARIES pulp::view)

# OSC tests
pulp_add_test_suite(pulp-test-osc GROUP pulp-test-group-core-osc
    LIBRARIES pulp::osc)

pulp_add_test_suite(pulp-test-external-input-ingress
    SOURCES test_external_input_ingress.cpp
    LIBRARIES pulp::osc pulp::events pulp::format)

# ImageConvolutionKernel tests
pulp_add_test_suite(pulp-test-image-convolution GROUP pulp-test-group-core-canvas
    LIBRARIES pulp::canvas)

# RectangleList geometry tests
pulp_add_test_suite(pulp-test-rectangle-list GROUP pulp-test-group-core-canvas
    LIBRARIES pulp::canvas)

# OSC Bundle serialization tests
pulp_add_test_suite(pulp-test-osc-bundle GROUP pulp-test-group-core-osc
    LIBRARIES pulp::osc)

# SVG tests
pulp_add_test_suite(pulp-test-svg GROUP pulp-test-group-core-canvas
    LIBRARIES pulp::canvas)

# VectorScene retained scene graph. Pulp-native names; covers
# SceneRect/SceneTransform math, every SceneNode kind's local_bounds +
# paint command stream, SVG ingest into a SceneGroup, and the dirty-rect
# contract (mutating one child's opacity reports a rect bounded by that
# sub-tree only).
pulp_add_test_suite(pulp-test-vector-scene GROUP pulp-test-group-core-canvas
    LIBRARIES pulp::canvas)

# Coverage-guided lane over SVG ingest (nanosvg plus the scene lowering). Off
# by default; the libFuzzer runtime probe lives in timeline_tests.cmake.
if(PULP_ENABLE_FUZZING)
    pulp_add_libfuzzer_target(pulp-fuzz-svg
        SOURCES fuzz/svg_fuzz_target.cpp
        LIBRARIES pulp::canvas
        CORPUS "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/fuzz/svg")
endif()

# Canvas image placement: affine transform, preserve-aspect fit, tiled fill.
pulp_add_test_suite(pulp-test-canvas-image-fit GROUP pulp-test-group-core-canvas
    LIBRARIES pulp::canvas)

# Signal/DSP tests
pulp_add_test_suite(pulp-test-signal GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
# The editor data plane's meter bridge (UI-free, in pulp::dataplane-audio).
pulp_add_test_suite(pulp-test-audio-bridge GROUP pulp-test-group-core-signal)
pulp_add_test_suite(pulp-test-parametric-eq
    SOURCES test_parametric_eq.cpp
    LIBRARIES pulp::signal)
# Bounded off-thread body-shaped excitation with independent FIR/string
# commutation oracles and an allocation-free per-voice cursor.
pulp_add_test_suite(pulp-test-commuted-string-excitation
    SOURCES test_commuted_string_excitation.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-signal-unison
    SOURCES test_signal_unison.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal pulp::audio-analysis)
pulp_add_test_suite(pulp-test-modal-extraction GROUP pulp-test-group-core-analysis
    LIBRARIES pulp::audio-analysis pulp::signal-modal-spec)
# Modulation and utility toolkit. Contracts, sources, control tools, events,
# and voice-level compositions have separate owners so the alias inventory and
# behavioral suites can evolve without recreating a mixed test hotspot.
pulp_add_test_suite(pulp-test-signal-mod-contract GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-signal-mod-event-api GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-signal-mod-sources GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-signal-mod-source-api GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-signal-mod-tools GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-analysis-frontends
    SOURCES test_analysis_frontends.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-modulation-language
    SOURCES test_modulation_language.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal)
# Sustain point, release and legato retrigger of the breakpoint envelope, and
# their interaction with loops.
pulp_add_test_suite(pulp-test-signal-breakpoint-sustain
    SOURCES test_signal_breakpoint_sustain.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-signal-units GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-signal-mod-events GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-signal-mod-voice GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
# Alias/passband claims here are measured with the shared tone-projection
# analyzers, hence the analysis lib alongside the DSP under test.
pulp_add_test_suite(pulp-test-oversampling-quality GROUP pulp-test-group-core-analysis
    LIBRARIES pulp::signal pulp::audio-analysis)
pulp_add_test_suite(pulp-test-oversampling-polyphase GROUP pulp-test-group-core-analysis
    LIBRARIES pulp::signal pulp::audio-analysis)
# True-peak look-ahead limiting: independent higher-rate reconstruction oracle,
# latency, channel-link, deterministic partitioning, and realtime storage.
pulp_add_test_suite(pulp-test-true-peak-limiter
    SOURCES test_true_peak_limiter.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal)
target_compile_definitions(pulp-test-true-peak-limiter
    PRIVATE PULP_TRUE_PEAK_LIMITER_TEST_SEAMS=1)
# Fundamental-frequency estimator for harmonically-dense oscillator output plus
# the f0(t) trajectory extractor — proven accurate to well under a cent, and
# proven to beat the shipped zero-crossing detector on dense material.
pulp_add_test_suite(pulp-test-pitch-track GROUP pulp-test-group-core-analysis
    LIBRARIES pulp::audio-analysis)
pulp_add_test_suite(pulp-test-transition-mixer GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-routing-primitives
    SOURCES test_routing_primitives.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal)
# Signal filter tests extracted from test_signal.cpp.
# Biquad / SVF / LadderFilter / LinkwitzRiley TEST_CASE clusters moved
# verbatim into a sibling TU to keep test_signal.cpp under ~1,200 lines.
pulp_add_test_suite(pulp-test-signal-filters GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
# Every response of the multi-output state-variable filter against the analytic
# prototype.
pulp_add_test_suite(pulp-test-signal-svf-outputs GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
# TptFilter and the lockstep voice banks (LadderBank, SvfBank), split from
# the signal filter tests above.
pulp_add_test_suite(pulp-test-filter-banks GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
# Fixed-state, pivot-normalized tilt EQ with independent response and
# time-domain oracles, deterministic block processing, and RT proof.
pulp_add_test_suite(pulp-test-tilt-eq
    SOURCES test_tilt_eq.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal)

add_library(pulp-tilt-eq-header-self-containment OBJECT
    header_compile/tilt_eq.cpp)
target_link_libraries(pulp-tilt-eq-header-self-containment PRIVATE pulp::signal)

add_executable(pulp-test-tilt-eq-no-exceptions test_tilt_eq_no_exceptions.cpp)
target_link_libraries(pulp-test-tilt-eq-no-exceptions PRIVATE pulp::signal)
if(MSVC)
    target_compile_options(pulp-test-tilt-eq-no-exceptions PRIVATE /EHs-c- /GR-)
else()
    target_compile_options(pulp-test-tilt-eq-no-exceptions PRIVATE
        -fno-exceptions -fno-rtti)
endif()
add_test(NAME tilt-eq-public-header-no-exceptions
    COMMAND pulp-test-tilt-eq-no-exceptions)
# Fixed-capacity N-way LR4 crossover: independent complex-response and
# time-domain reconstruction oracles, automation, fault recovery, and RT proof.
pulp_add_test_suite(pulp-test-nway-linkwitz-riley
    SOURCES test_nway_linkwitz_riley.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal)
# Configurable fixed-capacity peaking-band cascade: transactional replacement,
# independent response/runtime oracles, partition determinism, and RT proof.
pulp_add_test_suite(pulp-test-graphic-eq
    SOURCES test_graphic_eq.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal)
# Filter analysis: coefficients -> magnitude response -> sampled curve. Asserts
# the SHAPE of each filter type (a lowpass rolls off, a notch nulls, a shelf
# plateaus), which is what distinguishes a real response from an approximation.
pulp_add_test_suite(pulp-test-frequency-response GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
# Signal spectral tests extracted from test_signal.cpp.
# WindowFunction / FFT / Convolver TEST_CASE clusters moved verbatim.
pulp_add_test_suite(pulp-test-signal-spectral GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
# FftT accuracy against a double reference, once per backend: the build's own
# (vDSP on Apple, muFFT elsewhere), the built-in radix-2, and muFFT forced on
# where it builds. The backend macros change inline definitions, so each
# variant is its own binary and never shares an object with another.
pulp_add_test_suite(pulp-test-fft-backend-accuracy
    SOURCES test_fft_backend_accuracy.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-fft-backend-accuracy-builtin
    SOURCES test_fft_backend_accuracy.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal
    TEST_PREFIX "builtin: ")
target_compile_definitions(pulp-test-fft-backend-accuracy-builtin PRIVATE
    PULP_FFT_FORCE_PORTABLE PULP_FFT_FORCE_BUILTIN)
if(TARGET pulp-signal-mufft)
    pulp_add_test_suite(pulp-test-fft-backend-accuracy-mufft
        SOURCES test_fft_backend_accuracy.cpp harness/rt_allocation_probe.cpp
        LIBRARIES pulp::signal pulp::signal-mufft
        TEST_PREFIX "mufft: ")
    target_compile_definitions(pulp-test-fft-backend-accuracy-mufft PRIVATE
        PULP_FFT_FORCE_PORTABLE PULP_FFT_HAS_MUFFT=1)
endif()
# FftT conventions (sign, scaling, layout, exactness, determinism), once per
# backend like the accuracy suite above.
pulp_add_test_suite(pulp-test-fft-scaling-contract
    SOURCES test_fft_scaling_contract.cpp
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-fft-scaling-contract-builtin
    SOURCES test_fft_scaling_contract.cpp
    LIBRARIES pulp::signal
    TEST_PREFIX "builtin: ")
target_compile_definitions(pulp-test-fft-scaling-contract-builtin PRIVATE
    PULP_FFT_FORCE_PORTABLE PULP_FFT_FORCE_BUILTIN)
if(TARGET pulp-signal-mufft)
    pulp_add_test_suite(pulp-test-fft-scaling-contract-mufft
        SOURCES test_fft_scaling_contract.cpp
        LIBRARIES pulp::signal pulp::signal-mufft
        TEST_PREFIX "mufft: ")
    target_compile_definitions(pulp-test-fft-scaling-contract-mufft PRIVATE
        PULP_FFT_FORCE_PORTABLE PULP_FFT_HAS_MUFFT=1)
endif()
# Window coefficient, spectral-shape, STFT-consumer, and RT apply contracts.
pulp_add_test_suite(pulp-test-windowing
    SOURCES test_windowing.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal)
# FftT<double> against a committed golden, bit for bit. The hosted Linux and
# Windows lanes run it, so a difference in compiler, libm or contraction shows up
# here as the cross-platform answer.
pulp_add_test_suite(pulp-test-fft-double-golden
    SOURCES test_fft_double_golden.cpp
    LIBRARIES pulp::signal)
# FFT parity recipe: assert_null_near between two FFT implementations, with a
# negative control that the comparison can fail.
pulp_add_test_suite(pulp-test-fft-parity-recipe
    SOURCES test_fft_parity_recipe.cpp
    LIBRARIES pulp::signal pulp-audio-analysis)
# Fixed-capacity single-thread history and its STFT consumer contract.
pulp_add_test_suite(pulp-test-mirrored-history-buffer
    SOURCES test_mirrored_history_buffer.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal)

# Public signal headers are consumed by WAM/WebCLAP translation units compiled
# without an exception runtime. This small executable instantiates allocating
# prepare paths so exception-only syntax in template bodies fails natively too.
add_executable(pulp-test-signal-no-exceptions test_signal_no_exceptions.cpp)
target_link_libraries(pulp-test-signal-no-exceptions PRIVATE pulp::signal)
if(MSVC)
    target_compile_options(pulp-test-signal-no-exceptions PRIVATE /EHs-c- /GR-)
else()
    target_compile_options(pulp-test-signal-no-exceptions PRIVATE
        -fno-exceptions -fno-rtti)
endif()
add_test(NAME signal-public-headers-no-exceptions
    COMMAND pulp-test-signal-no-exceptions)
pulp_add_test_suite(pulp-test-spectral-codec
    SOURCES test_spectral_frame_codec.cpp
    LIBRARIES pulp::signal pulp::runtime)
target_compile_definitions(pulp-test-spectral-codec PRIVATE
    SPECTRAL_CODEC_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/spectral-frame-codec")
pulp_test_data(pulp-test-spectral-codec NO_DEFINE
    PATHS test/fixtures/spectral-frame-codec/zero.hex
          test/fixtures/spectral-frame-codec/asymmetric.hex)

pulp_add_test_suite(pulp-test-wavenet-cpu-reference
    SOURCES test_wavenet_cpu_reference.cpp)

# Spectral primitives: STFT/WOLA engine, pitch/time, formant, smoothing.
pulp_add_test_suite(pulp-test-spectral-guarded-split
    SOURCES test_spectral_frame_engine_guarded.cpp
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-spectral-primitives GROUP pulp-test-group-core-signal
    SOURCES test_spectral_frame_engine.cpp test_spectral_band_mask.cpp
            test_spectral_mask_processor.cpp
            test_realtime_pitch_time.cpp
            test_realtime_pitch_time_stream_contract.cpp test_finite_stretch_builder.cpp
            test_transient_freeze_delay.cpp test_freeze_hold.cpp test_staged_transition.cpp
            test_spectral_matrix.cpp test_stn_stretch.cpp
            test_sinc_pitch.cpp
    LIBRARIES pulp::signal)
# Frame-domain spectral gate and bounded causal magnitude blur. The test owns
# hand-computed oracles and an allocation probe rather than reusing production
# FFT or smoothing code as its reference.
pulp_add_test_suite(pulp-test-spectral-gate-blur
    SOURCES test_spectral_gate_blur.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal)
# Live two-input frame-domain magnitude/phase morph with independent arithmetic
# oracles, wrap-seam negative controls, partition equivalence, and RT proof.
pulp_add_test_suite(pulp-test-spectral-morph
    SOURCES test_spectral_morph.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal)
# Cepstral source-filter cross-synthesis with independent envelope-transfer,
# normalization, phase, temporal-history, negative-control, and RT proof.
pulp_add_test_suite(pulp-test-spectral-cross-synthesis
    SOURCES test_spectral_cross_synthesis.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-stn-decomposer GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
# Offline time-stretch/pitch engine (orchestrates the spectral primitives).
pulp_add_test_suite(pulp-test-offline-stretch GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-noise-morpher GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-sinc-resampler GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-freeze-loop-sampler GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
# Multi-backend FFT facade (vdsp / kissfft / fftw3 / mkl). Verifies
# selector helpers, env-var routing, round-trip on each available
# backend, and cross-backend numerical equivalence.
pulp_add_test_suite(pulp-test-fft-backends GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal-fft-backend)
# Signal meter tests extracted from test_signal.cpp.
# MultiChannelMeter / MultiChannelBallistics TEST_CASE clusters moved
# verbatim. Distinct from pulp-test-multi-channel-meter (test_multi_
# channel_meter.cpp), which keeps its own focused edge-case coverage.
pulp_add_test_suite(pulp-test-signal-meter GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
# Biquad filter tests
pulp_add_test_suite(pulp-test-biquad GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
# The stereo Biquad and cascade paths with vector lanes disabled (the MSVC
# fallback). Its own binary: the macro changes inline definitions, so it must
# not share them with a build that has lanes.
pulp_add_test_suite(pulp-test-biquad-scalar-lanes
    SOURCES test_biquad_scalar_lanes.cpp
    LIBRARIES pulp::signal)
target_compile_definitions(pulp-test-biquad-scalar-lanes PRIVATE PULP_SIMD_DISABLE_VECTOR_LANES)
pulp_add_test_suite(pulp-test-osc-phase GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
# The BLEP/BLAMP kernels are gated on measured alias rejection, so this suite
# links the analysis lib for the shared tone-projection analyzers.
pulp_add_test_suite(pulp-test-osc-blep GROUP pulp-test-group-core-analysis
    LIBRARIES pulp::signal pulp::audio-analysis)
# The causal minBLEP accumulator is gated on deterministic RT behavior and
# measured alias residuals against the current polyBLEP path.
pulp_add_test_suite(pulp-test-osc-minblep
    SOURCES test_osc_minblep.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal pulp::audio-analysis)
if(Python3_Interpreter_FOUND)
    add_test(NAME minblep-table-reproducible
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/generate_minblep_table.py
            --check
            --output ${CMAKE_SOURCE_DIR}/core/signal/include/pulp/signal/osc/detail/minblep_table.hpp)
endif()
# The VA shapes are gated on measured alias rejection, hence the analysis lib.
pulp_add_test_suite(pulp-test-osc-va GROUP pulp-test-group-core-analysis
    LIBRARIES pulp::signal pulp::audio-analysis)
# Sync and through-zero FM are gated on measured alias rejection too.
pulp_add_test_suite(pulp-test-osc-sync GROUP pulp-test-group-core-analysis
    LIBRARIES pulp::signal pulp::audio-analysis)
# The circuit-flavored VCO's core is gated on measured alias rejection, and its
# deterministic character stages on level/DC/pitch correctness.
pulp_add_test_suite(pulp-test-osc-vco GROUP pulp-test-group-core-analysis
    LIBRARIES pulp::signal pulp::audio-analysis)
# The divider-clocked DCO front-end: pitch quantization asserted on the derived
# integer N / rational period AND on the rendered pitch (hence the analysis lib),
# with the fractional-N jitter and the shared-path alias rejection measured too.
pulp_add_test_suite(pulp-test-osc-dco GROUP pulp-test-group-core-analysis
    LIBRARIES pulp::signal pulp::audio-analysis)
# The modern wavetable tier is gated on alias rejection swept to the top of every
# band, a click-free band-switch seam, and a zipper-free scan.
pulp_add_test_suite(pulp-test-osc-wt GROUP pulp-test-group-core-analysis
    LIBRARIES pulp::signal pulp::audio-analysis
    TEST_SPEC "~[slow]")
# The two exhaustive alias-floor proofs render and analyze complete frequency
# sweeps.  Keep that valuable evidence in full/nightly validation, but outside
# the required PR gate: a loaded hosted macOS runner can exceed the generic
# 120-second hang guard even though the exact tests complete normally.  This is
# the same explicit slow-test split used by the FDN and CharacterDelay suites.
pulp_add_test_suite(pulp-test-osc-wt GROUP pulp-test-group-core-analysis
    LIBRARIES pulp::signal pulp::audio-analysis
    TEST_SPEC "[slow]"
    TEST_PREFIX "slow::"
    LABELS slow
    TIMEOUT 300)
# The lo-fi wavetable tier is a dedicated variable-clock ZOH engine, gated on the
# pitch-tracking n·L·f0 image ladder matching the analytic sinc model, odd-
# harmonic 8-bit grit, a reconstruction stage that kills the naive in-band fold,
# and a faithful stepped wave-scan.
pulp_add_test_suite(pulp-test-osc-wt-lofi GROUP pulp-test-group-core-analysis
    LIBRARIES pulp::signal pulp::audio-analysis)
# SF-2 crossfade unification: live_kernel structural-swap fade now matches the
# native signal::TransitionMixer (EqualPower) law bit-for-bit — an intended,
# documented behavior change (the fade previously used a linear theta).
pulp_add_test_suite(pulp-test-live-kernel-crossfade-null
    SOURCES test_live_kernel_crossfade_null.cpp
    LIBRARIES pulp::signal
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/experimental)
# SF-2 crossfade unification: the ONE fixture covering every SIGNAL-side fade —
# shared-law invariants + TransitionMixer / live_kernel / LoopRenderer parity.
pulp_add_test_suite(pulp-test-crossfade
    SOURCES test_crossfade.cpp
    LIBRARIES pulp::signal pulp::audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/experimental)
# DSL processor contract tests (FaustProcessor + PulpFaustUI + PulpFaustMeta)
add_executable(pulp-test-dsl-processor test_dsl_processor.cpp)
target_sources(pulp-test-dsl-processor PRIVATE
    $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
    $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>)
target_compile_definitions(pulp-test-dsl-processor PRIVATE
    $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)
target_link_libraries(pulp-test-dsl-processor PRIVATE
    pulp::dsl pulp::format pulp::state pulp::audio pulp::midi
    Catch2::Catch2WithMain ${CMAKE_DL_LIBS})
catch_discover_tests(pulp-test-dsl-processor)

# Build a standalone example strictly through the staged SDK. Its numerical
# oracle is H1's installed public proof; authored SignalGraph reachability stays
# owned by H4 and is rechecked with this processor at H4/Z5 integration.
add_test(NAME cmake-faust-rt-sdk-consumer
    COMMAND ${CMAKE_COMMAND}
        -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        "-DPULP_PARENT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
        "-DPULP_PARENT_SANITIZER=${PULP_SANITIZER}"
        "-DPULP_PARENT_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
        "-DPULP_PARENT_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_faust_rt_sdk_consumer.cmake)
set_tests_properties(cmake-faust-rt-sdk-consumer PROPERTIES
    LABELS "cmake;sdk;dsl;faust;slow"
    TIMEOUT 300)

# Convolution engine tests
pulp_add_test_suite(pulp-test-convolver GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)

# FixedIrConvolver's direct-engine table must be the one its committed
# crossover receipts give (docs/validation/convolver-crossover/).
if(Python3_Interpreter_FOUND)
    add_test(NAME convolver-crossover-table
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/convolver_crossover_check.py"
            --repo-root "${CMAKE_SOURCE_DIR}")
    set_tests_properties(convolver-crossover-table PROPERTIES LABELS "signal;convolver;docs")
    # NonUniformPartitionedConvolver's tail-multiplier table must be the one
    # its committed receipts give (docs/validation/nonuniform-head/).
    add_test(NAME nonuniform-head-table
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/nonuniform_head_check.py"
            --repo-root "${CMAKE_SOURCE_DIR}")
    set_tests_properties(nonuniform-head-table PROPERTIES LABELS "signal;convolver;docs")
endif()

# Background-IR-swap tests for PartitionedConvolver. Lock-free
# pointer-shuttle hand-off from worker thread → audio thread, including
# a concurrent stage/swap hammer test.
pulp_add_test_suite(pulp-test-convolver-bg-swap
    SOURCES test_convolver_bg_swap.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::signal pulp::runtime)

# Non-uniform partitioned convolver tests. Two-stage Gardner-style
# head (small block) + tail (K× larger block) with zero-latency mixing.
pulp_add_test_suite(pulp-test-convolver-non-uniform GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)

# GPU audio runtime: real-time transport (fixed-latency proxy + non-RT worker
# pump + lock-free rings + miss policy). GPU-agnostic scheduling logic, so it
# runs on no-GPU CI too.
# On UNIX the callback probe traps locks as well as allocations.
pulp_add_test_suite(pulp-test-gpu-audio-transport
    SOURCES test_gpu_audio_transport.cpp
            $<$<BOOL:${PULP_GPU_AUDIO_SESSIONS}>:${CMAKE_SOURCE_DIR}/core/gpu_audio/src/detail/shared_io_convolution_executor.cpp>
            $<$<BOOL:${PULP_GPU_AUDIO_SESSIONS}>:${CMAKE_SOURCE_DIR}/core/gpu_audio/src/detail/a2_running_facts.cpp>
            $<$<BOOL:${PULP_GPU_AUDIO_SESSIONS}>:${CMAKE_SOURCE_DIR}/core/gpu_audio/src/detail/a2_calibration_record.cpp>
            $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
            $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
            ${CMAKE_SOURCE_DIR}/core/gpu_audio/src/gpu_audio_transport.cpp
            ${CMAKE_SOURCE_DIR}/core/gpu_audio/src/detail/realtime_gpu_audio_path.cpp
    LIBRARIES pulp::audio pulp::runtime Threads::Threads
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/include
                 ${CMAKE_SOURCE_DIR}/core/gpu_audio/src
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>
                        $<$<BOOL:${PULP_GPU_AUDIO_SESSIONS}>:PULP_GPU_AUDIO_SESSIONS=1>)
pulp_test_spawns(pulp-test-gpu-audio-transport NONE REASON "runs another copy of itself to test concurrent log writers")

# Capability and program validators, plus the transport's refusal of a
# shape those validators would reject. GPU-agnostic, like the transport suite.
pulp_add_test_suite(pulp-test-gpu-audio-capability-validation
    SOURCES test_gpu_audio_capability_validation.cpp
            ${CMAKE_SOURCE_DIR}/core/gpu_audio/src/gpu_audio_transport.cpp
            ${CMAKE_SOURCE_DIR}/core/gpu_audio/src/detail/realtime_gpu_audio_path.cpp
    LIBRARIES pulp::audio pulp::runtime Threads::Threads
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/include
                 ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)

# Dawn-free configuration/lifecycle coverage for the public convolution route.
# These cases stop before provider creation, so malformed configuration and
# fail-closed behavior remain testable on every CPU-only builder.
pulp_add_test_suite(pulp-test-gpu-convolution-reverb-contract
    SOURCES test_gpu_convolution_reverb_contract.cpp
    GROUP pulp-test-group-core-gpu-audio-private)

# Dawn-free validation and capability coverage for the public spectral mask
# route. Valid configurations remain fail-closed on CPU-only builders.
pulp_add_test_suite(pulp-test-gpu-spectral-mask-contract
    SOURCES test_gpu_spectral_mask_contract.cpp
    GROUP pulp-test-group-core-gpu-audio-private
    LIBRARIES pulp::gpu-audio)

# Public A2 session boundary. Malformed-config cases need no provider. The
# stream runs when an authenticated provider is available.
pulp_add_test_suite(pulp-test-gpu-a2-session
    SOURCES test_gpu_a2_session.cpp
    LIBRARIES pulp::gpu-audio
    INCLUDE_DIRS
        ${CMAKE_SOURCE_DIR}/core/gpu_audio/include
        ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)
if(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    target_compile_definitions(pulp-test-gpu-a2-session PRIVATE
        PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO=1)
endif()

pulp_add_test_suite(pulp-test-gpu-shared-io-a2-execution-proof
    GROUP pulp-test-group-core-gpu-audio-private
    SOURCES test_gpu_shared_io_a2_execution_proof.cpp
    INCLUDE_DIRS
        ${CMAKE_SOURCE_DIR}/core/gpu_audio/include
        ${CMAKE_SOURCE_DIR}/core/gpu_audio/src
    LIBRARIES pulp::gpu-audio)

# Dawn-free private contract for P2's explicit algorithmic lead, typed
# fallback, and bridge telemetry. This is a CPU/fake lane; it intentionally
# does not expose or link raw provider handles.
pulp_add_test_suite(pulp-test-gpu-audio-execution-contract GROUP pulp-test-group-core-gpu-audio-private
    SOURCES test_gpu_audio_execution_contract.cpp
    LIBRARIES pulp::gpu-audio pulp::audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)

# Private minimum-lead proxy: complete admission, prediction, terminal, and
# delivery evidence is required before a one-block lead can be accepted.
pulp_add_test_suite(pulp-test-gpu-audio-minimum-lead-proxy
    SOURCES test_gpu_audio_minimum_lead_proxy.cpp
    GROUP pulp-test-group-core-gpu-audio-private
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)

# Private G1 contract: width>1 batching and provider-resource residency must
# be authenticated per receipt; malformed width, identity, and sequence rows
# are fail-closed on CPU-only builders.
pulp_add_test_suite(pulp-test-gpu-audio-batch-residency
    SOURCES test_gpu_audio_batch_residency.cpp
    GROUP pulp-test-group-core-gpu-audio-private
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)

pulp_add_test_suite(pulp-test-streaming-model-contract
    SOURCES test_streaming_model_contract.cpp
            $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
            $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::gpu-audio pulp::audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)

pulp_add_test_suite(pulp-test-neural-model-manifest GROUP pulp-test-group-core-gpu-audio-private
    SOURCES test_neural_model_manifest.cpp
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)

# This build and this machine, as a calibration record must name them.
pulp_add_test_suite(pulp-test-gpu-a2-running-facts GROUP pulp-test-group-core-gpu-audio-private
    SOURCES test_gpu_a2_running_facts.cpp
    LIBRARIES pulp::gpu-audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)
add_test(NAME pulp-source-stamp
    COMMAND ${CMAKE_COMMAND}
        "-DSTAMP=${CMAKE_SOURCE_DIR}/tools/cmake/PulpSourceStamp.cmake"
        "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/source_stamp_test"
        -P "${CMAKE_CURRENT_LIST_DIR}/test_source_stamp.cmake")

pulp_add_test_suite(pulp-test-gpu-a2-calibration-record GROUP pulp-test-group-core-gpu-audio-private
    SOURCES test_gpu_a2_calibration_record.cpp
    LIBRARIES pulp::gpu-audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)
pulp_test_data(pulp-test-gpu-a2-calibration-record
    PATHS test/fixtures/gpu_audio/a2_calibration
    SOURCES test_gpu_a2_calibration_record.cpp)

pulp_add_test_suite(pulp-test-gpu-a2-calibration-run GROUP pulp-test-group-core-gpu-audio-private
    SOURCES test_gpu_a2_calibration_run.cpp support/a2_calibration_run.cpp
            support/a2_calibration_fixture.cpp
    LIBRARIES pulp::gpu-audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)

# Keep this adapter on its own test binary so the callback contract is enforced
# by the same allocation/lock trap as the model-neutral streaming contract.
pulp_add_test_suite(pulp-test-nam-tcn-adapter
    SOURCES test_nam_tcn_adapter.cpp
            $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
            $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::gpu-audio pulp::audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src ${CMAKE_SOURCE_DIR}/core/gpu_audio/include
                 ${CMAKE_SOURCE_DIR}/core/audio/include
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)
pulp_test_data(pulp-test-nam-tcn-adapter
    PATHS test/fixtures/neural/example.nam
    SOURCES test_nam_tcn_adapter.cpp)

# Private SIMD neural CPU kernels: scalar-vs-NEON nulls per family, nulls
# against the per-sample references, and the allocation/lock trap on the
# adapter callback. "[neural-simd-perf]" prints the per-block cost receipt.
pulp_add_test_suite(pulp-test-neural-cpu-simd
    SOURCES test_neural_cpu_simd.cpp
            $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
            $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::gpu-audio pulp::audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src ${CMAKE_SOURCE_DIR}/core/gpu_audio/include
                 ${CMAKE_SOURCE_DIR}/core/audio/include
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)
pulp_test_data(pulp-test-neural-cpu-simd
    PATHS test/fixtures/neural/example.nam
    SOURCES test_neural_cpu_simd.cpp)
if(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    target_compile_definitions(pulp-test-neural-cpu-simd PRIVATE PULP_GPU_AUDIO_WAVENET_RUNTIME=1)
endif()

# Private synthetic LSTM/GRU CPU-family contract. This is deliberately separate
# from provider capability and product-model registration.
pulp_add_test_suite(pulp-test-recurrent-cpu-adapter
    SOURCES test_recurrent_cpu_adapter.cpp
            $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
            $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::gpu-audio pulp::audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src ${CMAKE_SOURCE_DIR}/core/gpu_audio/include
                 ${CMAKE_SOURCE_DIR}/core/audio/include
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)

# Private G7 compact state-space CPU contract. Synthetic only: no provider,
# model catalog, or product support is implied by this target.
pulp_add_test_suite(pulp-test-compact-ssm-cpu-adapter
    SOURCES test_compact_ssm_cpu_adapter.cpp
            $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
            $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::gpu-audio pulp::audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src ${CMAKE_SOURCE_DIR}/core/gpu_audio/include
                 ${CMAKE_SOURCE_DIR}/core/audio/include
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)

# Private scalar causal-TCN CPU contract. Synthetic only: no provider, model
# catalog, or product support is implied by this target.
pulp_add_test_suite(pulp-test-tcn-cpu-adapter
    SOURCES test_tcn_cpu_adapter.cpp
            $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
            $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::gpu-audio pulp::audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src ${CMAKE_SOURCE_DIR}/core/gpu_audio/include
                 ${CMAKE_SOURCE_DIR}/core/audio/include
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)

# CPU-only receipt for the model-neutral callback lane. The executable owns
# all model/audio storage before entering the allocation probe and reports a
# reproducible channel/kernel matrix without requiring Dawn or a GPU device.
pulp_add_test_suite(pulp-test-streaming-model-benchmark
    SOURCES test_streaming_model_benchmark.cpp
            $<$<BOOL:${UNIX}>:${CMAKE_CURRENT_SOURCE_DIR}/native_components/rt_intercept_test_support.cpp>
            $<$<NOT:$<BOOL:${UNIX}>>:${CMAKE_CURRENT_SOURCE_DIR}/harness/rt_allocation_probe.cpp>
    LIBRARIES pulp::gpu-audio pulp::audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src
    COMPILE_DEFINITIONS $<$<BOOL:${UNIX}>:PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1>)

# Public, backend-neutral WaveNet adapter boundary. This is deliberately a
# shape/fallback contract; provider handles remain private until an execution
# owner can be safely attached to GpuAudioNode.
pulp_add_test_suite(pulp-test-gpu-wavenet-descriptor
    SOURCES test_gpu_wavenet_descriptor.cpp
    LIBRARIES pulp::gpu-audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/include)

pulp_add_test_suite(pulp-test-gpu-model-eligibility
    SOURCES test_gpu_model_eligibility.cpp
    LIBRARIES pulp::gpu-audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/include)

pulp_add_test_suite(pulp-test-gpu-wavenet-realtime-node
    SOURCES test_gpu_wavenet_realtime_node.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::gpu-audio pulp::audio pulp::runtime Threads::Threads
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)

# Architecture-neutral neural node: every family nulls against its private
# adapter through the transport, with a fake WaveNet provider seam.
pulp_add_test_suite(pulp-test-gpu-neural-realtime-node
    SOURCES test_gpu_neural_realtime_node.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::gpu-audio pulp::audio pulp::runtime Threads::Threads
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)

# The public neural model factory. The A2 cases also need private headers.
pulp_add_test_suite(pulp-test-gpu-neural-model-factory
    SOURCES test_gpu_neural_model_factory.cpp
            test_gpu_a2_calibration_session.cpp support/a2_calibration_session.cpp
            support/a2_calibration_run.cpp support/a2_calibration_fixture.cpp
    LIBRARIES pulp::gpu-audio pulp::audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)

if(CMAKE_NM)
    add_test(NAME gpu-audio-a2-archive-names
        COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DARCHIVE=$<TARGET_FILE:pulp-gpu-audio>
            -DSESSIONS=${PULP_GPU_AUDIO_SESSIONS} -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_gpu_audio_a2_archive.cmake)
endif()

# Two independent GPU consumers (WaveNet neural node and staged convolver) as
# SignalGraph processor nodes under one test-local resource admission
# manifest, with measured geometry, injected device loss and planted
# negatives. Needs a real Dawn device, so it is hardware evidence: registered
# only under PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF and labelled gpu-proof, which
# keeps it out of every required CI selection. Owner-run on a physical GPU.
# One add_test for the whole binary, not Catch discovery: discovered cases are
# registered after the build, where pulp_gpu_proof_end() cannot label them.
# Catch exits 4 when every selected case skips, which ctest reports as skipped.
if(TARGET pulp::gpu-device AND PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF)
    pulp_gpu_proof_begin()
    add_executable(pulp-test-graph-gpu-resource-admission
        test_graph_gpu_resource_admission.cpp harness/rt_allocation_probe.cpp)
    target_link_libraries(pulp-test-graph-gpu-resource-admission PRIVATE
        pulp::gpu-audio pulp::audio pulp::host pulp::format pulp::runtime
        Threads::Threads Catch2::Catch2WithMain pulp-test-gpu-expectation)
    target_include_directories(pulp-test-graph-gpu-resource-admission PRIVATE
        ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)
    add_test(NAME pulp-test-graph-gpu-resource-admission
        COMMAND pulp-test-graph-gpu-resource-admission "~[device-free]")
    set_tests_properties(pulp-test-graph-gpu-resource-admission PROPERTIES
        RESOURCE_LOCK pulp_gpu
        SKIP_RETURN_CODE 4
        TIMEOUT 300)
    pulp_gpu_proof_end()
endif()

# The same source's device-free admission-policy cases ([device-free]) need no
# GPU, so they also run in every ordinary macOS build, outside the gpu-proof
# label.
# The cases need only the Processor contract; in the in-tree Vellum UI mode
# pulp::format carries Vellum's own GPU device through the editor adapter, so
# they link the UI-free format core there: one device per binary.
if(PULP_UI_FROM_VELLUM_IN_TREE)
    set(_pulp_gpu_boundary_format_core pulp::format-core)
else()
    set(_pulp_gpu_boundary_format_core pulp::format)
endif()
if(TARGET pulp::gpu-device AND PULP_MACOS)
    pulp_add_test_suite(pulp-test-graph-gpu-resource-admission-policy
        SOURCES test_graph_gpu_resource_admission.cpp harness/rt_allocation_probe.cpp
        LIBRARIES pulp::gpu-audio pulp::audio pulp::host ${_pulp_gpu_boundary_format_core} pulp::runtime
                  Threads::Threads pulp-test-gpu-expectation
        INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src
        TEST_SPEC "[device-free]"
        TEST_PREFIX "device-free: ")
endif()

# Shadow placement (Inline, Worker, None, Auto) for the neural node.
pulp_add_test_suite(pulp-test-gpu-neural-shadow-policy
    SOURCES test_gpu_neural_shadow_policy.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::gpu-audio pulp::audio pulp::runtime Threads::Threads
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)

# The neural node with WP-S's SIMD CPU kernels as its shadow.
pulp_add_test_suite(pulp-test-gpu-neural-shadow-simd
    SOURCES test_gpu_neural_shadow_simd.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::gpu-audio pulp::audio pulp::runtime pulp::signal Threads::Threads
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)

# Plug-in-boundary continuity: a GPU-audio effect driven through the real CLAP
# adapter and HeadlessHost must null against a CPU reference across injected
# provider failure/loss, worker starvation, reactivation, bypass, and state
# restore. Uses the private provider seam, so it needs no Dawn or GPU device.
# In the in-tree Vellum UI mode pulp::format carries Vellum's device through the
# Vellum editor adapter, so these suites link the editor-less CLAP adapter
# there instead: the boundary under test is the audio path, and a binary may
# hold only one GPU device.
if(PULP_UI_FROM_VELLUM_IN_TREE)
    set(_pulp_gpu_boundary_format pulp::format-clap-core)
else()
    set(_pulp_gpu_boundary_format pulp::format)
endif()
if(PULP_HAS_CLAP)
    # In a Vellum-UI tree the suite also renders offline through HeadlessHost
    # on Vellum's provider library, with nothing having bootstrapped Dawn.
    set(_pulp_gpu_boundary_defs ${PULP_TEST_CLAP_GUI_DEFINITIONS})
    include("${CMAKE_CURRENT_LIST_DIR}/gpu_boundary_provider_cases.cmake")
    pulp_gpu_boundary_provider_cases(pulp-test-gpu-audio-plugin-boundary-continuity
        _pulp_gpu_boundary_defs)
    pulp_add_test_suite(pulp-test-gpu-audio-plugin-boundary-continuity
        SOURCES test_gpu_audio_plugin_boundary_continuity.cpp harness/rt_allocation_probe.cpp
        LIBRARIES pulp::gpu-audio ${_pulp_gpu_boundary_format} pulp::audio-analysis clap
                  pulp-test-gpu-expectation
        COMPILE_DEFINITIONS ${_pulp_gpu_boundary_defs}
        INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src ${CMAKE_SOURCE_DIR}/core/runtime/src
        PROPERTIES RESOURCE_LOCK pulp_gpu)
    # The same boundary for the architecture-neutral neural node, over a
    # GPU-backed (fake provider) family and CPU-only families.
    pulp_add_test_suite(pulp-test-gpu-neural-plugin-boundary-continuity
        SOURCES test_gpu_neural_plugin_boundary_continuity.cpp harness/rt_allocation_probe.cpp
        LIBRARIES pulp::gpu-audio ${_pulp_gpu_boundary_format} pulp::audio-analysis clap
        COMPILE_DEFINITIONS ${PULP_TEST_CLAP_GUI_DEFINITIONS}
        INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)
endif()

# Public one-stream WaveNet session boundary. The test exercises descriptor
# and weight ownership on every platform; when Dawn is available it also
# drives one authenticated shared block through the opaque SDK session.
pulp_add_test_suite(pulp-test-gpu-wavenet-session
    SOURCES test_gpu_wavenet_session.cpp
    LIBRARIES pulp::gpu-audio
    INCLUDE_DIRS
        ${CMAKE_SOURCE_DIR}/core/gpu_audio/include
        ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)
if(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    target_compile_definitions(pulp-test-gpu-wavenet-session
        PRIVATE PULP_GPU_AUDIO_WAVENET_RUNTIME=1)
endif()
if(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO AND PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF)
    target_compile_definitions(pulp-test-gpu-wavenet-session
        PRIVATE PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF=1)
    target_compile_definitions(pulp-test-gpu-wavenet-session
        PRIVATE PULP_GPU_AUDIO_NAM_FIXTURE="${PROJECT_SOURCE_DIR}/test/fixtures/neural/example.nam")
endif()
pulp_test_data(pulp-test-gpu-wavenet-session PATHS test/fixtures/neural/example.nam)

# Dawn-free shape contract for the future provider-owned WaveNet program. This
# validates model metadata before any provider resource or handle is created.
pulp_add_test_suite(pulp-test-gpu-shared-io-wavenet-spec
    SOURCES test_gpu_shared_io_wavenet_spec.cpp
    INCLUDE_DIRS
        ${CMAKE_SOURCE_DIR}/core/gpu_audio/include
        ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)
target_link_libraries(pulp-test-gpu-shared-io-wavenet-spec PRIVATE pulp::gpu-audio pulp::audio)
if(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    target_compile_definitions(pulp-test-gpu-shared-io-wavenet-spec
        PRIVATE PULP_GPU_AUDIO_WAVENET_RUNTIME=1)
endif()

# In a Vellum-UI tree GPU audio runs on Vellum's provider library, which leaves
# Dawn's proc table to the host: with no editor and no format adapter, GPU audio
# bootstraps Dawn itself, a later bundle registration is still accepted, and the
# shared-I/O provider refuses the test proc-table interposer that library does
# not accept. (The offline HeadlessHost render is in the plug-in boundary suite.)
if(PULP_UI_FROM_VELLUM_IN_TREE AND PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    pulp_add_test_suite(pulp-test-gpu-dawn-shared-io-on-vellum-provider
        SOURCES test_gpu_dawn_shared_io_on_vellum_provider.cpp
        LIBRARIES pulp::gpu-audio pulp-test-gpu-expectation
        INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src
        PROPERTIES RESOURCE_LOCK pulp_gpu TIMEOUT 60)
endif()

# Private fixed-slot lifecycle used by the shared-memory GPU-audio dispatcher.
# Dawn-free and deterministic: compile the exact production source directly so
# fault/TSan iterations do not pull the 900-object public gpu-audio closure.
pulp_add_test_suite(pulp-test-gpu-shared-io-slot-ledger
    SOURCES test_gpu_shared_io_slot_ledger.cpp harness/rt_allocation_probe.cpp
            ${CMAKE_SOURCE_DIR}/core/gpu_audio/src/detail/shared_io_arena.cpp
    LIBRARIES Threads::Threads
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)

# Provider conformance kit (test/harness/shared_io_provider_conformance.hpp)
# instantiated for the deterministic fake provider, with a planted violation
# per scenario. Dawn-free so it runs on every CI lane; the Dawn instantiation
# is the host-only pulp-test-gpu-dawn-shared-io-provider-conformance.
pulp_add_test_suite(pulp-test-gpu-shared-io-provider-conformance
    SOURCES test_gpu_shared_io_provider_conformance.cpp harness/rt_allocation_probe.cpp
            ${CMAKE_SOURCE_DIR}/core/gpu_audio/src/detail/shared_io_arena.cpp
    LIBRARIES Threads::Threads
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)
if(Python3_Interpreter_FOUND)
    # The receipt the fake instantiation writes must pass the standalone
    # verifier; the verifier's own planted negatives run in its self-test.
    set(_provider_conformance_receipt
        "${CMAKE_CURRENT_BINARY_DIR}/gpu-audio-provider-conformance-fake.json")
    add_test(NAME gpu-audio-provider-conformance-fake-receipt
        COMMAND ${CMAKE_COMMAND} -E env
            "PULP_PROVIDER_CONFORMANCE_RECEIPT=${_provider_conformance_receipt}"
            $<TARGET_FILE:pulp-test-gpu-shared-io-provider-conformance>
            "fake shared IO provider passes the provider conformance kit")
    set_tests_properties(gpu-audio-provider-conformance-fake-receipt PROPERTIES
        FIXTURES_SETUP pulp_gpu_audio_provider_conformance_fake_receipt
        TIMEOUT 60)
    add_test(NAME gpu-audio-provider-conformance-fake-receipt-verify
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/validation/verify_gpu_audio_provider_conformance.py"
            "${_provider_conformance_receipt}" --forbid-skips --require-pair --require-kind fake)
    set_tests_properties(gpu-audio-provider-conformance-fake-receipt-verify PROPERTIES
        FIXTURES_REQUIRED pulp_gpu_audio_provider_conformance_fake_receipt
        TIMEOUT 30)
endif()

pulp_add_test_suite(pulp-test-gpu-dawn-submission-tracker GROUP pulp-test-group-core-gpu-shared-io-private
    SOURCES test_gpu_dawn_submission_tracker.cpp
            ${CMAKE_SOURCE_DIR}/core/gpu_audio/src/detail/dawn_submission_tracker.cpp
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)

# Private consumer cursor for a future render-owner loss event. Header-only and
# Dawn-free; the fixtures are Pulp-side inputs, and no producer exists yet.
pulp_add_test_suite(pulp-test-gpu-render-loss-consumer
    SOURCES test_gpu_render_loss_consumer.cpp harness/rt_allocation_probe.cpp
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src
                 ${CMAKE_SOURCE_DIR}/core/gpu_audio/include
                 ${CMAKE_SOURCE_DIR}/core/audio/include
                 ${choc_SOURCE_DIR}
    COMPILE_DEFINITIONS PULP_REPO_ROOT="${CMAKE_SOURCE_DIR}")
pulp_test_data(pulp-test-gpu-render-loss-consumer NO_DEFINE
    PATHS test/fixtures/gpu_audio/render_loss_consumer
          core/gpu_audio/src/detail/render_loss_consumer.hpp)

# Separate full-library link check keeps the private production TU wired into
# pulp::gpu-audio without burdening every focused lifecycle rebuild.
pulp_add_test_suite(pulp-test-gpu-shared-io-arena-link GROUP pulp-test-group-core-gpu-audio-private
    SOURCES test_gpu_shared_io_arena_link.cpp
    LIBRARIES pulp::gpu-audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)

pulp_add_test_suite(pulp-test-gpu-shared-io-compute-plan GROUP pulp-test-group-core-gpu-audio-private
    SOURCES test_gpu_shared_io_compute_plan.cpp
    LIBRARIES pulp::gpu-audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)

# Not in a group: it replaces operator new to make one allocation fail.
pulp_add_test_suite(pulp-test-gpu-shared-io-receipt-allocation-failure
    SOURCES test_gpu_shared_io_receipt_allocation_failure.cpp
    LIBRARIES pulp::gpu-audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)

# Deterministic Dawn-free chronology/OLA reducer. It compiles the private source
# directly so this test remains independent of real-provider availability.
pulp_add_test_suite(pulp-test-gpu-shared-io-convolution-executor GROUP pulp-test-group-core-gpu-shared-io-private
    SOURCES test_gpu_shared_io_convolution_executor.cpp
            ${CMAKE_SOURCE_DIR}/core/gpu_audio/src/detail/shared_io_convolution_executor.cpp
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)

# The same executor as an x86_64 program, which Apple Silicon runs under Rosetta.
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    # Set when the compiler is given as a launcher and a compiler, as in CXX="ccache c++".
    separate_arguments(_pulp_claim_cxx_arg1 UNIX_COMMAND "${CMAKE_CXX_COMPILER_ARG1}")
    add_test(NAME gpu-shared-io-claim-x86-64
        COMMAND /bin/bash "${CMAKE_CURRENT_SOURCE_DIR}/test_shared_io_claim_x86_64.sh"
            "${CMAKE_SOURCE_DIR}/core/gpu_audio/src/detail/shared_io_convolution_executor.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/shared_io_claim_x86_64.cpp"
            "${CMAKE_CXX_COMPILER}" ${_pulp_claim_cxx_arg1})
    set_tests_properties(gpu-shared-io-claim-x86-64 PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 120)
endif()

# Trace the real private session and bridge with a deterministic provider. The
# focused source closure remains independent of GPU availability.
set(_pulp_shared_io_session_sources
    ${CMAKE_SOURCE_DIR}/core/gpu_audio/src/detail/shared_io_arena.cpp
    ${CMAKE_SOURCE_DIR}/core/gpu_audio/src/detail/shared_io_compute_plan.cpp
    ${CMAKE_SOURCE_DIR}/core/gpu_audio/src/detail/shared_io_stamped_bridge.cpp
    ${CMAKE_SOURCE_DIR}/core/gpu_audio/src/detail/shared_io_convolution_executor.cpp
    ${CMAKE_SOURCE_DIR}/core/gpu_audio/src/detail/shared_io_convolution_pipeline.cpp
    ${CMAKE_SOURCE_DIR}/core/gpu_audio/src/detail/shared_io_convolution_session.cpp
    ${CMAKE_SOURCE_DIR}/core/gpu_audio/src/detail/shared_io_trace.cpp)
foreach(_pulp_shared_io_suite gpu-audio-trace gpu-shared-io-convolution-pipeline
                           gpu-shared-io-convolution-session)
    string(REPLACE "-" "_" _pulp_shared_io_test ${_pulp_shared_io_suite})
    pulp_add_test_suite(pulp-test-${_pulp_shared_io_suite}
        SOURCES test_${_pulp_shared_io_test}.cpp harness/rt_allocation_probe.cpp
                ${_pulp_shared_io_session_sources}
        LIBRARIES pulp::audio pulp::runtime Threads::Threads
        INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/include
                     ${CMAKE_SOURCE_DIR}/core/gpu_audio/src
                     ${CMAKE_SOURCE_DIR}/core/render/include)
endforeach()
if(Python3_EXECUTABLE)
    add_test(NAME gpu-audio-trace-validator-selftest
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_validate_gpu_audio_trace_captures.py")
endif()

# Flow pans: pure per-room constant-power pan math + GpuMultiConvolver::set_flow
# (an atomic store). GPU-agnostic, so it runs — and keeps the flow math covered —
# in the no-GPU coverage build too.
pulp_add_test_suite(pulp-test-flow-pans GROUP pulp-test-group-core-gpu-audio-signal
    SOURCES test_flow_pans.cpp
    LIBRARIES pulp::gpu-audio pulp::audio)

pulp_add_test_suite(pulp-test-gpu-shared-io-a2-spec
    GROUP pulp-test-group-core-gpu-audio-private
    SOURCES test_gpu_shared_io_a2_spec.cpp
    INCLUDE_DIRS
        ${CMAKE_SOURCE_DIR}/core/gpu_audio/include
        ${CMAKE_SOURCE_DIR}/core/gpu_audio/src
    LIBRARIES pulp::gpu-audio)

# GPU convolver node: golden test vs direct convolution when GPU/render is
# available, plus CPU-fallback coverage in GPU-off builds.
# These suites create real Dawn/Metal devices + blocking GPU readbacks, so they
# carry RESOURCE_LOCK pulp_gpu (matching the render/GPU manifests) to serialize
# against every other GPU test under parallel ctest — the cross-process
# contention that intermittently trips their numeric checks after a 2s readback
# timeout leaves a stale frame. (The GPU-agnostic transport/flow-pans suites
# above do NOT create devices and are intentionally left parallel.)
# With the GPU device layer present, the staged-path cases drive the real
# process_block against test/support/fake_gpu_compute.hpp.
set(_pulp_gpu_convolver_def_list "")
if(PULP_GPU_AUDIO_ENABLE_EXPERIMENTAL_SHARED_IO_CONVOLVER)
    list(APPEND _pulp_gpu_convolver_def_list PULP_GPU_AUDIO_ENABLE_EXPERIMENTAL_SHARED_IO_CONVOLVER=1)
endif()
if(TARGET pulp::gpu-device)
    list(APPEND _pulp_gpu_convolver_def_list PULP_TEST_HAS_GPU_COMPUTE=1)
endif()
set(_pulp_gpu_convolver_defs "")
if(_pulp_gpu_convolver_def_list)
    set(_pulp_gpu_convolver_defs COMPILE_DEFINITIONS ${_pulp_gpu_convolver_def_list})
endif()
pulp_add_test_suite(pulp-test-gpu-convolver GROUP pulp-test-group-core-gpu-audio-private
    SOURCES test_gpu_convolver.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::gpu-audio pulp::audio pulp-test-gpu-expectation
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src
    ${_pulp_gpu_convolver_defs}
    PROPERTIES RESOURCE_LOCK pulp_gpu)

# The GPU-audio force seam is process-global, so its suite is its own binary
# rather than a group member: no other suite's cases share a force scope.
set(_pulp_gpu_audio_availability_def_list "")
if(TARGET pulp::gpu-device)
    list(APPEND _pulp_gpu_audio_availability_def_list PULP_TEST_HAS_GPU_COMPUTE=1)
endif()
if(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    list(APPEND _pulp_gpu_audio_availability_def_list PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO=1)
endif()
set(_pulp_gpu_audio_availability_defs "")
if(_pulp_gpu_audio_availability_def_list)
    set(_pulp_gpu_audio_availability_defs
        COMPILE_DEFINITIONS ${_pulp_gpu_audio_availability_def_list})
endif()
pulp_add_test_suite(pulp-test-gpu-audio-availability
    SOURCES test_gpu_audio_availability.cpp
    LIBRARIES pulp::gpu-audio pulp::audio pulp-test-gpu-expectation
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src
    ${_pulp_gpu_audio_availability_defs}
    PROPERTIES RESOURCE_LOCK pulp_gpu)
# The environment form of the force, read once per process.
add_test(NAME gpu-audio-force-env
    COMMAND pulp-test-gpu-audio-availability "[.gpu-audio-force-env]")
set_tests_properties(gpu-audio-force-env PROPERTIES
    ENVIRONMENT "PULP_GPU_AUDIO_FORCE=unavailable"
    RESOURCE_LOCK pulp_gpu)
# Every GPU-audio device comes through the acquisition helper that applies the
# force; a direct GpuCompute::create() elsewhere in the sources fails this.
add_test(NAME gpu-audio-acquisition-seam
    COMMAND "${CMAKE_COMMAND}"
        "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}/core/gpu_audio/src"
        "-DINCLUDE_DIR=${CMAKE_SOURCE_DIR}/core/gpu_audio/include"
        -P "${CMAKE_CURRENT_LIST_DIR}/check_gpu_audio_acquisition_seam.cmake")

if(PULP_HAS_SKIA)
    # GPU STFT primitive: window+FFT analyze, inverse-FFT synthesize,
    # and COLA overlap-add reconstruction.
    pulp_add_test_suite(pulp-test-gpu-stft GROUP pulp-test-group-core-gpu-audio-signal
        SOURCES test_gpu_stft.cpp
        LIBRARIES pulp::gpu-audio pulp::audio pulp::signal pulp-test-gpu-expectation
        PROPERTIES RESOURCE_LOCK pulp_gpu)
    # Spectral freeze: capture and sustain a spectral frame.
    pulp_add_test_suite(pulp-test-gpu-spectral-freeze GROUP pulp-test-group-core-gpu-audio-signal
        SOURCES test_gpu_spectral_freeze.cpp
        LIBRARIES pulp::gpu-audio pulp::audio pulp::signal pulp-test-gpu-expectation
        PROPERTIES RESOURCE_LOCK pulp_gpu)
    # Spectral morph: blend between two captured spectra.
    pulp_add_test_suite(pulp-test-gpu-spectral-morph GROUP pulp-test-group-core-gpu-audio-signal
        SOURCES test_gpu_spectral_morph.cpp
        LIBRARIES pulp::gpu-audio pulp::audio pulp::signal pulp-test-gpu-expectation
        PROPERTIES RESOURCE_LOCK pulp_gpu)
    # Spectral stack: multi-layer frozen stack, weighted morph, and spectral
    # smear — the batched engine that superseded the retired GpuHyperFreeze.
    pulp_add_test_suite(pulp-test-gpu-spectral-stack GROUP pulp-test-group-core-gpu-audio-signal
        SOURCES test_gpu_spectral_stack.cpp
        LIBRARIES pulp::gpu-audio pulp::audio pulp::signal pulp-test-gpu-expectation
        PROPERTIES RESOURCE_LOCK pulp_gpu)
endif()

# Standalone app hosting an editor-host contract editor in its own window,
# headless: a screenshot-only launch, so no audio device is created.
if(APPLE AND NOT PULP_IOS)
    add_executable(pulp-test-standalone-contract-editor test_standalone_contract_editor.mm)
    target_link_libraries(pulp-test-standalone-contract-editor PRIVATE
        ${PULP_TEST_STANDALONE} Catch2::Catch2WithMain "-framework AppKit")
    catch_discover_tests(pulp-test-standalone-contract-editor)
endif()

# The view-free standalone's generated panel registrar (the one a UI package
# plug-in's Standalone gets): launching headless builds the Vellum typing panel.
if(APPLE AND NOT PULP_IOS AND TARGET pulp::vellum-audio AND TARGET pulp::standalone-contract)
    if(NOT COMMAND _pulp_add_standalone_panel_registrar)
        include("${CMAKE_SOURCE_DIR}/tools/cmake/PulpAppTargets.cmake")
    endif()
    add_executable(pulp-test-vellum-standalone-panel-registrar
        test_vellum_standalone_panel_registrar.mm)
    _pulp_add_standalone_panel_registrar(pulp-test-vellum-standalone-panel-registrar)
    target_link_libraries(pulp-test-vellum-standalone-panel-registrar PRIVATE
        pulp::standalone-contract Catch2::Catch2WithMain "-framework AppKit")
    catch_discover_tests(pulp-test-vellum-standalone-panel-registrar
        PROPERTIES LABELS pulp-vellum)
endif()

# Audio/MIDI settings model shared by the view SettingsPanel and the native
# settings window (no device is opened).
pulp_add_test_suite(pulp-test-standalone-settings-model GROUP pulp-test-group-core-standalone
    LIBRARIES ${PULP_TEST_STANDALONE})

# The menu items and the opening size every contract-editor window shares, whatever
# toolkit draws the window. Opens no window, so it runs on every platform.
pulp_add_test_suite(pulp-test-standalone-contract-editor-rules
    GROUP pulp-test-group-core-standalone
    LIBRARIES ${PULP_TEST_STANDALONE}
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/format/src)

# Test signal source (sine tone, file playback)
pulp_add_test_suite(pulp-test-test-signal GROUP pulp-test-group-core-standalone
    LIBRARIES ${PULP_TEST_STANDALONE})
# The SDL half of the contract-editor standalone, on SDL's dummy video driver.
# Windows and Linux link it from the standalone library; macOS, whose standalone
# uses AppKit, compiles it here so a Mac build checks the same code.
if(TARGET SDL3::SDL3-static AND NOT ANDROID AND NOT PULP_IOS)
    set(_pulp_sdl_standalone_sources "")
    if(APPLE)
        foreach(_part events platform window)
            list(APPEND _pulp_sdl_standalone_sources
                ${CMAKE_SOURCE_DIR}/core/format/src/standalone_contract_editor_sdl_${_part}.cpp)
        endforeach()
    endif()
    pulp_add_test_suite(pulp-test-standalone-contract-editor-sdl
        SOURCES test_standalone_contract_editor_sdl_events.cpp
            test_standalone_contract_editor_sdl_window.cpp ${_pulp_sdl_standalone_sources}
        LIBRARIES ${PULP_TEST_STANDALONE} SDL3::SDL3-static
        INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/format/src
        TEST_SPEC "[standalone-sdl-events]")
    catch_discover_tests(pulp-test-standalone-contract-editor-sdl
        TEST_SPEC "[standalone-sdl-window]"
        PROPERTIES LABELS gui)
endif()

# Standalone editor chrome helpers. These never call StandaloneApp::start() or
# open a real audio device, so PROCESSORS remains a scheduling weight, not
# isolation.
pulp_add_test_suite(pulp-test-standalone-editor-chrome GROUP pulp-test-group-core-standalone
    LIBRARIES pulp::standalone
    PROPERTIES PROCESSORS 8)

# The contract editor's SDL window with a real child window in it, on a real
# display: Xvfb on Linux, where xvfb-run -a races when several start at once,
# hence the lock.
if(TARGET SDL3::SDL3-static AND (WIN32 OR (UNIX AND NOT APPLE AND NOT ANDROID)))
    set(_pulp_sdl_native_libs ${PULP_TEST_STANDALONE} SDL3::SDL3-static Catch2::Catch2WithMain)
    set(_pulp_sdl_native_ready TRUE)
    find_program(PULP_XVFB_RUN xvfb-run)
    if(NOT WIN32)
        find_package(X11 QUIET)
        if(TARGET X11::X11 AND TARGET X11::Xtst)
            if(NOT PULP_XVFB_RUN)
                set(_pulp_sdl_native_ready FALSE)
                add_test(NAME pulp-test-standalone-contract-editor-sdl-native-needs-xvfb
                    COMMAND ${CMAKE_COMMAND} -E false)
            endif()
            list(APPEND _pulp_sdl_native_libs X11::X11 X11::Xtst)
        else()
            set(_pulp_sdl_native_ready FALSE)
            message(STATUS "pulp-test-standalone-contract-editor-sdl-native: not built, needs libX11 and libXtst")
            # A machine with xvfb-run is set up to run this test, so there a
            # missing library is a failure and never a quiet skip.
            if(PULP_XVFB_RUN)
                add_test(NAME pulp-test-standalone-contract-editor-sdl-native-needs-libxtst
                    COMMAND ${CMAKE_COMMAND} -E false)
            endif()
        endif()
    endif()
    if(_pulp_sdl_native_ready)
        set(_pulp_sdl_native_window ${CMAKE_SOURCE_DIR}/core/format/src/standalone_contract_editor_sdl)
        add_executable(pulp-test-standalone-contract-editor-sdl-native
            test_standalone_contract_editor_sdl_native.cpp ${_pulp_sdl_native_window}_events.cpp
            ${_pulp_sdl_native_window}_platform.cpp ${_pulp_sdl_native_window}_window.cpp)
        target_include_directories(pulp-test-standalone-contract-editor-sdl-native PRIVATE
            ${CMAKE_SOURCE_DIR}/core/format/src)
        target_link_libraries(pulp-test-standalone-contract-editor-sdl-native PRIVATE ${_pulp_sdl_native_libs})
        if(NOT WIN32)
            set_property(TARGET pulp-test-standalone-contract-editor-sdl-native PROPERTY
                CROSSCOMPILING_EMULATOR "${PULP_XVFB_RUN};-a;${CMAKE_COMMAND};-E;env;PULP_X11_TEST_ALLOW_INPUT=1")
        endif()
        pulp_scaled_test_timeout(_pulp_sdl_native_timeout 120)
        catch_discover_tests(pulp-test-standalone-contract-editor-sdl-native
            PROPERTIES TIMEOUT "${_pulp_sdl_native_timeout}" RESOURCE_LOCK pulp_xvfb)
    endif()
endif()

# This suite calls StandaloneApp::start(), which opens and starts the real audio
# device. Keep real-hardware acceptance in the validation tier: virtual/default
# devices can block inside AudioComponentInstanceNew before Pulp receives a
# recoverable open failure. RUN_SERIAL preserves device/RT teardown isolation
# when that tier is requested; PROCESSORS remains its weighted cost.
pulp_add_test_suite(pulp-test-standalone-apply-config GROUP pulp-test-group-core-standalone
    LIBRARIES ${PULP_TEST_STANDALONE}
    PROPERTIES PROCESSORS 8 RUN_SERIAL TRUE LABELS "audio;hardware;validation")
# Screenshot-only launches skip the audio backend; the device lifecycle is
# asserted through an injected fake system, so this one opens no real device
# and needs no PROCESSORS reservation.
pulp_add_test_suite(pulp-test-standalone-capture-audio GROUP pulp-test-group-core-standalone
    LIBRARIES ${PULP_TEST_STANDALONE} pulp::audio)
pulp_add_test_suite(pulp-test-standalone-audio-capture-wav GROUP pulp-test-group-core-standalone
    LIBRARIES ${PULP_TEST_STANDALONE} pulp::audio PROPERTIES PROCESSORS 8)
pulp_add_test_suite(pulp-test-standalone-audio-capture-rolling-wav GROUP pulp-test-group-core-standalone
    LIBRARIES ${PULP_TEST_STANDALONE} pulp::audio PROPERTIES PROCESSORS 8)
pulp_add_test_suite(pulp-test-standalone-transport-midi GROUP pulp-test-group-core-standalone
    LIBRARIES ${PULP_TEST_STANDALONE}
    PROPERTIES PROCESSORS 8)
# The plug-in's state kept across launches next to the device selection:
# restore at startup, save on quit and after a quiet period, and a clean start
# when the saved blob is missing or unusable. Runs against a fake audio system.
pulp_add_test_suite(pulp-test-standalone-state GROUP pulp-test-group-core-standalone
    LIBRARIES ${PULP_TEST_STANDALONE} pulp::audio)
pulp_add_test_suite(pulp-test-standalone-musical-typing GROUP pulp-test-group-core-standalone
    LIBRARIES pulp::standalone)
# Sparkle updater policy and menu wiring; pure values plus a process probe that
# opens no window and reaches no network.
pulp_add_test_suite(pulp-test-standalone-updater GROUP pulp-test-group-core-standalone
    LIBRARIES ${PULP_TEST_STANDALONE})
# In-app updates service: status, generated Settings note, JS bridge messages,
# the native Settings group and the standalone Settings panel's Updates tab.
pulp_add_test_suite(pulp-test-app-updates GROUP pulp-test-group-core-standalone
    LIBRARIES pulp::standalone)
# Synthetic key-sequence driver: spec parsing, the press/capture frame
# schedule, and the platform driver's refusal contract.
pulp_add_test_suite(pulp-test-standalone-key-sequence GROUP pulp-test-group-core-standalone
    LIBRARIES pulp::standalone)
# One case opens the real output device before exercising its probe wiring;
# keep only that tagged case in the validation tier.  The in-memory capture
# ring case remains in ordinary PR coverage.
# Every case in this TU sits behind PULP_ENABLE_AUDIO_PROBES, and a grouped
# member whose file lists no case fails discovery, so register it only when
# the option is on (a standalone build registered nothing then either).
if(PULP_ENABLE_AUDIO_PROBES)
    pulp_add_test_suite(pulp-test-standalone-audio-inspector GROUP pulp-test-group-core-standalone
        LIBRARIES pulp::standalone pulp::view
        TEST_SPEC "~[hardware]" PROPERTIES PROCESSORS 8)
    pulp_add_test_suite(pulp-test-standalone-audio-inspector GROUP pulp-test-group-core-standalone
        LIBRARIES pulp::standalone pulp::view
        TEST_SPEC "[hardware]"
        PROPERTIES PROCESSORS 8 RUN_SERIAL TRUE LABELS "audio;hardware;validation")
endif()
# Headless screenshot capture state machine
pulp_add_test_suite(pulp-test-screenshot-capture GROUP pulp-test-group-core-standalone
    LIBRARIES ${PULP_TEST_STANDALONE}
    PROPERTIES PROCESSORS 8)
# STFT and audio visualization signal tests
pulp_add_test_suite(pulp-test-stft GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
# Log-frequency column mapping and the display spectrum analyzer
pulp_add_test_suite(pulp-test-spectrum-bin-mapping GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
pulp_add_test_suite(pulp-test-spectrum-analyzer GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
# Visualization bridge and widget tests
pulp_add_test_suite(pulp-test-visualization
    SOURCES test_visualization.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::view)
# The benchmark-only VisualizationBridge API, compiled (never linked) with
# PULP_BENCHMARK in every build so the opt-in benchmark consumers cannot rot.
# Where the device layer is gpu-runtime's, the benchmark API also needs
# gpu-runtime's benchmark declarations; these objects are never linked against
# a device library, so naming GPU_RUNTIME_BENCHMARK here selects declarations
# without mixing vtables. gpu-runtime-mode-consistency refuses a target-local
# PULP_BENCHMARK on anything but an OBJECT library that does this.
if(PULP_HAS_GPU_RUNTIME AND NOT PULP_BENCHMARK)
    set(_pulp_bench_check_defs PULP_BENCHMARK GPU_RUNTIME_BENCHMARK=1)
else()
    set(_pulp_bench_check_defs PULP_BENCHMARK)
endif()
if(TARGET pulp-render)
    add_library(pulp-visualization-bench-consumer-check OBJECT
        fixtures/benchmark_consumer/visualization_bench_consumer.cpp)
    target_link_libraries(pulp-visualization-bench-consumer-check
        PRIVATE pulp::view-audio pulp::render)
    target_compile_definitions(pulp-visualization-bench-consumer-check
        PRIVATE ${_pulp_bench_check_defs})
endif()
# The bridge's own PULP_BENCHMARK body, compiled (never linked) the same way.
add_library(pulp-visualization-bench-source-check OBJECT
    ${CMAKE_SOURCE_DIR}/core/dataplane/src/visualization_bridge.cpp)
target_link_libraries(pulp-visualization-bench-source-check PRIVATE pulp::dataplane-audio)
target_compile_definitions(pulp-visualization-bench-source-check PRIVATE ${_pulp_bench_check_defs})
unset(_pulp_bench_check_defs)

# Clipboard tests
pulp_add_test_suite(pulp-test-clipboard GROUP pulp-test-group-core-platform
    LIBRARIES pulp::platform
    PROPERTIES RESOURCE_LOCK system-clipboard)

# FileDialog backend-registration tests
pulp_add_test_suite(pulp-test-file-dialog GROUP pulp-test-group-core-platform
    LIBRARIES pulp::platform)

# Windows text conversion and COM apartment policy (portable header, runs everywhere)
pulp_add_test_suite(pulp-test-win-text-convert GROUP pulp-test-group-core-platform
    LIBRARIES pulp::platform)

# binary_unique_name: names unique to the binary that holds the code.
pulp_add_test_suite(pulp-test-binary-unique-name GROUP pulp-test-group-core-platform
    LIBRARIES pulp::platform)

# How asynchronous dialogs deliver their completion: posted with a main-thread
# backend, inline without one, dropped once the scope is gone. Portable, so it
# covers the platforms with no main-thread backend. Reads the platform's
# internal delivery helper.
pulp_add_test_suite(pulp-test-platform-dialog-delivery
    LIBRARIES pulp::platform)
target_include_directories(pulp-test-platform-dialog-delivery PRIVATE
    ${CMAKE_SOURCE_DIR}/core/platform/src)

# Links and asynchronous file dialogs through the real platform code.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    pulp_add_test_suite(pulp-test-linux-native-dialogs
        LIBRARIES pulp::platform)
elseif(WIN32)
    pulp_add_test_suite(pulp-test-windows-native-dialogs
        LIBRARIES pulp::platform user32 ole32)
    target_include_directories(pulp-test-windows-native-dialogs PRIVATE
        ${CMAKE_SOURCE_DIR}/core/platform/src)
endif()

# D-Bus client + Linux xdg-desktop-portal file-dialog backend
pulp_add_test_suite(pulp-test-dbus GROUP pulp-test-group-core-platform
    LIBRARIES pulp::platform)

# Platform tests
pulp_add_test_suite(pulp-test-platform GROUP pulp-test-group-core-platform
    LIBRARIES pulp::platform)

# Device capability tier and thermal ladder. The quota table they index is
# policy and lives above the engine, so it is registered with the format tests
# instead. Header-only over pulp::platform — linked for the include path only.
pulp_add_test_suite(pulp-test-device-capability GROUP pulp-test-group-core-platform
    LIBRARIES pulp::platform)

# Permissions tests
pulp_add_test_suite(pulp-test-permissions GROUP pulp-test-group-core-platform
    LIBRARIES pulp::platform)

# Environment API tests
pulp_add_test_suite(pulp-test-environment GROUP pulp-test-group-core-platform
    LIBRARIES pulp::platform)

# FixedFunction and the allocation-free BackgroundTaskLane handler. The probe
# replaces global operator new, so this stays its own executable.
pulp_add_test_suite(pulp-test-fixed-function
    SOURCES test_fixed_function.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::runtime pulp::format)

# Special directory resolution (pure per-OS layouts plus the host)
pulp_add_test_suite(pulp-test-special-dir GROUP pulp-test-group-core-platform
    LIBRARIES pulp::platform)

# Runtime tests
pulp_add_test_suite(pulp-test-runtime
    SOURCES test_runtime.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::runtime)

pulp_add_test_suite(pulp-test-external-input
    SOURCES test_external_input.cpp harness/rt_allocation_probe.cpp support/external_input_replay.cpp
    LIBRARIES pulp::runtime
    PROPERTIES WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
pulp_test_data(pulp-test-external-input NO_DEFINE PATHS test/fixtures/external-input)

pulp_add_test_suite(pulp-test-durable-file-replacement GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime)

# Lock-free realtime/control-thread occurrence signals (pad flashes, UI triggers).
pulp_add_test_suite(pulp-test-activity-channel GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime
    PROPERTIES LABELS lifecycle)

# WakeSignal (realtime producer -> sleeping consumer wake, elided post)
pulp_add_test_suite(pulp-test-wake-signal GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime)

# SpscRingIndex (index-pair SPSC ring-buffer cursor management)
pulp_add_test_suite(pulp-test-spsc-ring-index GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime)

# FileSearchPath (ordered directory search list)
pulp_add_test_suite(pulp-test-file-search-path GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime)

# Sync-primitive hammer for the TSan-focused race regression.
# Runs under the tag-scoped TSan subset via the [concurrent][race]
# tags embedded in each TEST_CASE (matches the 'Race|Concurrent'
# alternation in sanitizers.yml's --tests-regex). Not `slow`: the
# three hammers take about 1.5 s together and assert only that both
# sides made progress, so the pull-request affected-test step can run
# them when a diff edits a sync primitive (its runtime-sync-hammers
# path family) and the merge queue runs them with the full suite.
pulp_add_test_suite(pulp-test-sync-race-hammer GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime)

# Events tests
pulp_add_test_suite(pulp-test-events GROUP pulp-test-group-core-events
    LIBRARIES pulp::events)

pulp_add_test_suite(pulp-test-events-async-helpers GROUP pulp-test-group-core-events
    LIBRARIES pulp::events)

# PushNotifications cross-platform smoke + headless-mock coverage.
pulp_add_test_suite(pulp-test-push-notifications GROUP pulp-test-group-core-events
    LIBRARIES pulp::events)

# IapClient cross-platform smoke + headless-mock coverage.
pulp_add_test_suite(pulp-test-in-app-purchase GROUP pulp-test-group-core-events
    LIBRARIES pulp::events)

# Message-loop integration cross-platform introspection surface.
pulp_add_test_suite(pulp-test-message-loop-integration GROUP pulp-test-group-core-events
    LIBRARIES pulp::events)

# `slow`: Timer hammer + UAF-free destroy-while-dispatched
# tests deliberately exercise message-loop pacing (~0.3-1.5 sec each
# depending on platform). Excluded from fast-CI; sanitizers.yml
# still covers Timer under TSan.
pulp_add_test_suite(pulp-test-events-timer-helpers GROUP pulp-test-group-core-events
    LIBRARIES pulp::events
    PROPERTIES LABELS slow)

# Audio file I/O tests
pulp_add_test_suite(pulp-test-audio-file GROUP pulp-test-group-core-audio
    LIBRARIES pulp::audio pulp::signal)
pulp_add_test_suite(pulp-test-wav-memory-decoder
    SOURCES test_wav_memory_decoder.cpp wav_decoder_consumer_drwav.cpp
    LIBRARIES pulp::audio
    INCLUDE_DIRS "${PROJECT_SOURCE_DIR}/external/dr_libs")
if(CMAKE_NM)
    add_custom_command(TARGET pulp-test-wav-memory-decoder POST_BUILD
        COMMAND "${CMAKE_COMMAND}"
            "-DNM=${CMAKE_NM}"
            "-DARCHIVE=$<TARGET_FILE:pulp-audio>"
            -P "${CMAKE_CURRENT_LIST_DIR}/check_no_exported_drwav.cmake"
        COMMENT "Checking pulp-audio does not export private dr_wav symbols")
endif()

# Byte-level audio file layout report: decoder parity, profiles, warnings,
# bounded reads, raw PCM, redaction, and the checked-in container fixtures.
pulp_add_test_suite(pulp-test-audio-file-layout
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-audio-file-layout-containers
    LIBRARIES pulp::audio)
pulp_test_data(pulp-test-audio-file-layout-containers
    PATHS test/fixtures/audio/inspect test/fixtures/fuzz/audio-decoder)

# Phase-vocoder offline time-stretch / pitch-shift.
pulp_add_test_suite(pulp-test-phase-vocoder GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)

# Click-free soft-bypass wrapper.
pulp_add_test_suite(pulp-test-soft-bypass GROUP pulp-test-group-core-signal
    LIBRARIES pulp::signal)
if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    pulp_add_test_suite(pulp-test-sample-resource
        SOURCES test_sample_resource.cpp native_components/rt_intercept_test_support.cpp
        LIBRARIES pulp::audio pulp::runtime)
    target_compile_definitions(pulp-test-sample-resource PRIVATE PULP_SAMPLE_RESOURCE_LOCK_PROBE=1)
else()
    pulp_add_test_suite(pulp-test-sample-resource
        SOURCES test_sample_resource.cpp harness/rt_allocation_probe.cpp
        LIBRARIES pulp::audio pulp::runtime)
endif()

# WaveformOverview + WaveformOverviewCache (item 6.12).
# Links pulp::view so the WaveformView integration smoke compiles.
pulp_add_test_suite(pulp-test-waveform-overview GROUP pulp-test-group-core-view
    LIBRARIES pulp::audio pulp::view)

# WaveformOverviewView: Canvas (non-GPU) min/max-column rendering over a
# caller-set viewport, asserted headlessly through RecordingCanvas.
pulp_add_test_suite(pulp-test-waveform-overview-view GROUP pulp-test-group-core-view
    LIBRARIES pulp::audio pulp::view)

# Memory-mapped reader: true ranged (seek-based) decode, no whole-file decode.
pulp_add_test_suite(pulp-test-mmap-reader-ranged GROUP pulp-test-group-core-audio
    LIBRARIES pulp::audio)

# SearchIndex — pure ranking/matching core of the off-UI-thread query service (R7).
pulp_add_test_suite(pulp-test-search-index GROUP pulp-test-group-core-runtime
    LIBRARIES pulp::runtime)

# Explicit physical-provider gate; ordinary VM/GPU-off runs must not claim a
# skipped hardware run as shared spectral correctness evidence.
if(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO AND PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF)
    pulp_gpu_proof_begin()
    add_executable(pulp-gpu-shared-spectral-probe test_gpu_shared_spectral_probe.cpp)
    target_link_libraries(pulp-gpu-shared-spectral-probe PRIVATE pulp::gpu-audio)
    target_compile_definitions(pulp-gpu-shared-spectral-probe PRIVATE
        PULP_SPECTRAL_REQUIRE_CONFIGURED_PROVIDER=1)
    add_test(NAME pulp-gpu-shared-spectral-probe COMMAND pulp-gpu-shared-spectral-probe)
    set_tests_properties(pulp-gpu-shared-spectral-probe PROPERTIES
        FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity
        RESOURCE_LOCK pulp_gpu
        TIMEOUT 60)
    pulp_gpu_proof_end()
endif()

# Opt-in same-device storage experiment. It is never an ordinary GPU-off pass.
if(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO AND PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF)
    pulp_gpu_proof_begin()
    add_executable(pulp-gpu-same-device-storage-probe test_gpu_same_device_storage_probe.cpp)
    target_include_directories(pulp-gpu-same-device-storage-probe PRIVATE
        ${PROJECT_SOURCE_DIR}/core/gpu_audio/src)
    target_link_libraries(pulp-gpu-same-device-storage-probe PRIVATE pulp::gpu-audio)
    get_target_property(_same_device_revision pulp-gpu-audio PULP_PROVIDER_expected_dawn_sha)
    target_compile_definitions(pulp-gpu-same-device-storage-probe PRIVATE
        PULP_GPU_AUDIO_EXPECTED_DAWN_SHA="${_same_device_revision}")
    add_test(NAME pulp-gpu-same-device-storage-probe COMMAND pulp-gpu-same-device-storage-probe)
    set_tests_properties(pulp-gpu-same-device-storage-probe PROPERTIES
        FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity RESOURCE_LOCK pulp_gpu TIMEOUT 60)
    pulp_gpu_proof_end()
endif()

if(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO AND PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF)
    pulp_gpu_proof_begin()
    # Manual paired campaign: requires a fresh output directory and a reserved GPU.
    add_executable(pulp-gpu-same-device-paired-probe test_gpu_same_device_paired_probe.cpp)
    target_include_directories(pulp-gpu-same-device-paired-probe PRIVATE
        ${PROJECT_SOURCE_DIR}/core/gpu_audio/src)
    target_link_libraries(pulp-gpu-same-device-paired-probe PRIVATE pulp::gpu-audio)
    get_target_property(_same_device_revision pulp-gpu-audio PULP_PROVIDER_expected_dawn_sha)
    target_compile_definitions(pulp-gpu-same-device-paired-probe PRIVATE
        PULP_GPU_AUDIO_EXPECTED_DAWN_SHA="${_same_device_revision}")
    pulp_gpu_proof_end()
endif()

if(Python3_Interpreter_FOUND)
    add_test(NAME gpu-same-device-storage-receipt-controls
        COMMAND ${Python3_EXECUTABLE} -m unittest discover
            -s ${PROJECT_SOURCE_DIR}/test -p test_verify_gpu_same_device_storage.py)
endif()

# Reviewed process API calls: each of these starts only system tools or a
# fork of itself, never a target this tree builds (tools/cmake/PulpTestData.cmake).
pulp_test_spawns(pulp-test-group-core-audio NONE REASON "forks itself without exec and loads nothing the tree builds")
pulp_test_spawns(pulp-test-group-core-events NONE REASON "constructs ChildProcessManager and starts nothing")
pulp_test_spawns(pulp-test-group-core-platform NONE REASON "dlopens the system libdbus, nothing the tree builds")
pulp_test_spawns(pulp-test-group-core-runtime-http NONE REASON "runs /bin/echo, /bin/sh, /bin/pwd and powershell, nothing the tree builds")
pulp_test_spawns(pulp-test-streaming-model-contract NONE REASON "forks itself without exec and loads nothing the tree builds")
pulp_test_spawns(pulp-test-group-core-gpu-audio-private NONE REASON "forks itself without exec and loads nothing the tree builds")

# One translation unit per GPU-audio contract header, each including that
# header first, so an include-order dependence between them fails to compile.
pulp_add_test_suite(pulp-test-gpu-audio-header-standalone
    SOURCES test_gpu_audio_header_standalone_status.cpp
            test_gpu_audio_header_standalone_capability.cpp
            test_gpu_audio_header_standalone_node.cpp
            test_gpu_audio_header_standalone_program.cpp
            test_gpu_audio_header_standalone_provider_pool.cpp
            test_gpu_audio_header_standalone_availability.cpp
            test_gpu_audio_header_standalone_types.cpp
            test_gpu_audio_header_standalone_unavailable_reason.cpp
    GROUP pulp-test-group-core-gpu-audio-private)

# Host-memory shared-I/O provider: lifecycle, terminal contract, and the
# convolution/WaveNet programs nulled against independent references. It needs
# no GPU, so it runs in GPU-off configurations too.
pulp_add_test_suite(pulp-test-gpu-cpu-shared-io-provider GROUP pulp-test-group-core-gpu-audio-private
    SOURCES test_gpu_cpu_shared_io_provider.cpp
    LIBRARIES pulp::gpu-audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/gpu_audio/src)
