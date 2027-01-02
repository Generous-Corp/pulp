# Format, reload, validation, shipping, runtime, audio-focus, and MIDI-adjacent tests.
# Included by test/CMakeLists.txt; keep related test registrations here.

# Grouped executables for this manifest (pulp_add_test_group in
# tools/cmake/PulpTestSuite.cmake): each member keeps its own registration,
# labels and properties; only the binary behind them is shared. Members are
# grouped by the compile line they already had: the pulp::format line (plus
# hot-reload-synth, whose example include root is a per-source property),
# pulp::midi, pulp::runtime, pulp::audio, pulp::ship, the cpp-httplib line,
# the view-only reload suites, the pulp::view + pulp::format line and, on
# Apple, the C++23 AudioUnitSDK line. A suite stays on its own when it needs
# its own process or compile line: the RT allocation probe (aax-rt-safety),
# the reload suites that dlopen a fixture baked in with $<TARGET_FILE:...>
# (reload-library, reload-transaction, reload-controller, reloadable-shell),
# clap-ara-extension (PULP_CLAP_GUI changes the CLAP adapter's layout),
# plugin-state-io (registers a process-wide envelope migration), the
# AAX SDK suites (compile an adapter .cpp), the Cocoa-view and ObjC++ AU
# suites, and suites whose line no sibling shares (osc-channel,
# settings-sections, xcode-developer-path, linux-packaging).
pulp_add_test_group(pulp-test-group-fmt-format
    LIBRARIES pulp::format pulp::signal pulp::midi pulp::audio pulp::runtime)
pulp_add_test_group(pulp-test-group-fmt-midi LIBRARIES pulp::midi)
pulp_add_test_group(pulp-test-group-fmt-runtime LIBRARIES pulp::runtime)
pulp_add_test_group(pulp-test-group-fmt-audio LIBRARIES pulp::audio pulp::midi pulp::state)
pulp_add_test_group(pulp-test-group-fmt-ship LIBRARIES pulp::ship pulp::runtime)
pulp_add_test_group(pulp-test-group-fmt-httplib LIBRARIES pulp::runtime pulp-cpp-httplib)
pulp_add_test_group(pulp-test-group-fmt-reload-view LIBRARIES pulp::view)
pulp_add_test_group(pulp-test-group-fmt-format-view
    LIBRARIES pulp::view pulp::state pulp::format pulp::midi pulp::audio)

# AudioFocusRegistry — cross-platform observer for OS audio-focus
# signals (Android AudioManager.OnAudioFocusChangeListener,
# AVAudioSession interruptions). Pure C++ unit tests — no platform deps.
pulp_add_test_suite(pulp-test-preset-program-router GROUP pulp-test-group-fmt-audio
    SOURCES test_preset_program_router.cpp harness/rt_allocation_probe.cpp
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/format/include)

pulp_add_test_suite(pulp-test-audio-focus GROUP pulp-test-group-fmt-audio
    LIBRARIES pulp::audio)
# `pulp audio render` arg grammar + the device-free block stepper (no PluginSlot).
pulp_add_test_suite(pulp-test-cmd-audio-render GROUP pulp-test-group-fmt-audio
    SOURCES test_cmd_audio_render.cpp ${CMAKE_SOURCE_DIR}/tools/cli/cmd_audio_render_parse.cpp
    LIBRARIES pulp::audio pulp::midi pulp::state)
# Zero-fill helper for the Oboe input-frame-read short-read path.
# Header-only math, so no library link required beyond Catch2.
pulp_add_test_suite(pulp-test-frame-fill GROUP pulp-test-group-fmt-audio
    LIBRARIES pulp::audio)
# MonotonicMidiClock produces seconds-since-open MIDI input timestamps
# without ALSA-specific assumptions.
pulp_add_test_suite(pulp-test-midi-monotonic-clock GROUP pulp-test-group-fmt-midi
    LIBRARIES pulp::midi)

# BLE-MIDI 1.0 packet codec + cross-platform BleMidiCentral factory contract. The
# CoreBluetooth backend's live discovery / pairing path is exercised
# manually (requires a real adapter + a paired peripheral); these
# tests pin the deterministic codec + the stub central behavior.
# Keeping the codec tests host-independent lets every CI lane validate
# timestamp/running-status handling without Bluetooth hardware.
pulp_add_test_suite(pulp-test-ble-midi GROUP pulp-test-group-fmt-midi
    LIBRARIES pulp::midi)
pulp_add_test_suite(pulp-test-android-ble-midi-registry GROUP pulp-test-group-fmt-midi
    SOURCES test_android_ble_midi_registry.cpp
    LIBRARIES pulp::midi)

# UmpSession + UmpEndpoint + VirtualUmpEndpoint headless tests for the
# cross-platform session + virtual-endpoint
# registry. The macOS .mm path is exercised opportunistically; the
# suite runs on every platform via the virtual-endpoint half.
pulp_add_test_suite(pulp-test-ump-session GROUP pulp-test-group-fmt-midi
    LIBRARIES pulp::midi)

# Capability inference from a scripted UI's JS, which lives in runtime.
pulp_add_test_suite(pulp-test-reload-autocaps GROUP pulp-test-group-fmt-runtime
    LIBRARIES pulp::runtime)
# AsyncStream + portable-exceptions macro tests
pulp_add_test_suite(pulp-test-async-stream GROUP pulp-test-group-fmt-runtime
    LIBRARIES pulp::runtime)
pulp_add_test_suite(pulp-test-exceptions GROUP pulp-test-group-fmt-runtime
    LIBRARIES pulp::runtime)

# Network Stream tests
pulp_add_test_suite(pulp-test-network-stream GROUP pulp-test-group-fmt-httplib
    LIBRARIES pulp::runtime pulp-cpp-httplib
    PROPERTIES RESOURCE_LOCK network-stream)

# MessageChannel tests
pulp_add_test_suite(pulp-test-memory-message-channel GROUP pulp-test-group-fmt-runtime
    LIBRARIES pulp::runtime)
pulp_add_test_suite(pulp-test-websocket-channel GROUP pulp-test-group-fmt-runtime
    LIBRARIES pulp::runtime)

pulp_add_test_suite(pulp-test-osc-channel LIBRARIES pulp::osc)

pulp_add_test_suite(pulp-test-json-rpc GROUP pulp-test-group-fmt-runtime
    LIBRARIES pulp::runtime)

# Validation harness tests
pulp_add_test_suite(pulp-test-validation-harness GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)

# Reusable validation assertion helpers (validation_assertions.hpp)
pulp_add_test_suite(pulp-test-validation-assertions GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)

# DSP hot reload build-fingerprint gate.
pulp_add_test_suite(pulp-test-build-fingerprint GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)

# DSP hot reload RT-safe processor hot-swap slot.
pulp_add_test_suite(pulp-test-hotswap-slot GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)

# DSP hot reload parameter-contract equivalence checker.
pulp_add_test_suite(pulp-test-param-contract GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)
pulp_add_test_suite(pulp-test-reload-capabilities GROUP pulp-test-group-fmt-reload-view
    LIBRARIES pulp::view)
pulp_add_test_suite(pulp-test-reload-pack-build GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)
pulp_add_test_suite(pulp-test-reload-key-store GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)
pulp_add_test_suite(pulp-test-reload-remote-update GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)
pulp_add_test_suite(pulp-test-reload-remote-fetch GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)
pulp_add_test_suite(pulp-test-reload-trust-policy GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)

# Signed revocation list and namespaced monotonic epoch floor.
pulp_add_test_suite(pulp-test-reload-revocation GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format
    DISCOVERY_ARGS TEST_PREFIX "revocation.")
pulp_add_test_suite(pulp-test-pack-install GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)
pulp_add_test_suite(pulp-test-pack-signing-ui GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)

# DSP hot reload dynamic-library handle + leak policy. Builds a tiny
# MODULE fixture and dlopens it by absolute path (RELOAD_PROBE_PATH).
add_library(pulp-reload-probe MODULE fixtures/reload_probe.cpp)
set_target_properties(pulp-reload-probe PROPERTIES
    PREFIX "" POSITION_INDEPENDENT_CODE ON)
pulp_add_test_suite(pulp-test-reload-library LIBRARIES pulp::format)
pulp_test_data(pulp-test-reload-library NONE)
add_dependencies(pulp-test-reload-library pulp-reload-probe)
target_compile_definitions(pulp-test-reload-library PRIVATE
    RELOAD_PROBE_PATH="$<TARGET_FILE:pulp-reload-probe>")
if(NOT WIN32)
    target_link_libraries(pulp-test-reload-library PRIVATE ${CMAKE_DL_LIBS})
endif()

# DSP hot reload verify-before-commit transaction, end to end. Two
# logic-library fixtures (compatible / incompatible parameter contract) are
# built as MODULEs and dlopen'd by the transaction; the test asserts the
# fingerprint + contract gates, the live swap, and parameter-state continuity.
add_library(pulp-reload-logic-compat MODULE fixtures/reload_logic_compatible.cpp)
add_library(pulp-reload-logic-incompat MODULE fixtures/reload_logic_incompatible.cpp)
add_library(pulp-reload-logic-throwing MODULE fixtures/reload_logic_throwing.cpp)
add_library(pulp-reload-logic-nan MODULE fixtures/reload_logic_nan.cpp)
# Static-constructor marker fixture for rejected-pack verify-before-load tests.
add_library(pulp-reload-logic-ctor-marker MODULE fixtures/reload_logic_ctor_marker.cpp)
foreach(_pulp_reload_logic pulp-reload-logic-compat pulp-reload-logic-incompat
                           pulp-reload-logic-throwing pulp-reload-logic-nan
                           pulp-reload-logic-ctor-marker)
    set_target_properties(${_pulp_reload_logic} PROPERTIES
        PREFIX "" POSITION_INDEPENDENT_CODE ON)
    target_link_libraries(${_pulp_reload_logic} PRIVATE pulp::format)
endforeach()
pulp_add_test_suite(pulp-test-reload-transaction LIBRARIES pulp::format)
add_dependencies(pulp-test-reload-transaction
    pulp-reload-logic-compat pulp-reload-logic-incompat pulp-reload-logic-throwing
    pulp-reload-logic-nan pulp-reload-logic-ctor-marker)
target_compile_definitions(pulp-test-reload-transaction PRIVATE
    RELOAD_LOGIC_COMPATIBLE="$<TARGET_FILE:pulp-reload-logic-compat>"
    RELOAD_LOGIC_INCOMPATIBLE="$<TARGET_FILE:pulp-reload-logic-incompat>"
    RELOAD_LOGIC_THROWING="$<TARGET_FILE:pulp-reload-logic-throwing>"
    RELOAD_LOGIC_NAN="$<TARGET_FILE:pulp-reload-logic-nan>"
    RELOAD_LOGIC_CTOR_MARKER="$<TARGET_FILE:pulp-reload-logic-ctor-marker>")
if(NOT WIN32)
    target_link_libraries(pulp-test-reload-transaction PRIVATE ${CMAKE_DL_LIBS})
endif()

# DSP hot reload watch->reload dev loop. Reuses the compatible /
# incompatible logic fixtures (above); the test copies them to a watched temp
# path and drives ReloadController::poll().
pulp_add_test_suite(pulp-test-reload-controller LIBRARIES pulp::format)
add_dependencies(pulp-test-reload-controller
    pulp-reload-logic-compat pulp-reload-logic-incompat)
target_compile_definitions(pulp-test-reload-controller PRIVATE
    RELOAD_LOGIC_COMPATIBLE="$<TARGET_FILE:pulp-reload-logic-compat>"
    RELOAD_LOGIC_INCOMPATIBLE="$<TARGET_FILE:pulp-reload-logic-incompat>"
    # Watch a path inside the build tree, NOT /tmp: macOS dyld kills a process
    # that dlopens an unsigned .dylib from a world-writable temp dir.
    RELOAD_WATCH_DIR="${CMAKE_CURRENT_BINARY_DIR}")
if(NOT WIN32)
    target_link_libraries(pulp-test-reload-controller PRIVATE ${CMAKE_DL_LIBS})
endif()

# DSP hot reload DAW-integration shell, end to end. The shell is a
# Processor (format adapters wrap it) that loads its DSP from a logic library and
# hot-swaps it via a background watcher. A "unity" (1x) fixture is the initial
# logic so a swap to the 2x "compatible" fixture is observable in the output.
add_library(pulp-reload-logic-unity MODULE fixtures/reload_logic_unity.cpp)
set_target_properties(pulp-reload-logic-unity PROPERTIES
    PREFIX "" POSITION_INDEPENDENT_CODE ON)
target_link_libraries(pulp-reload-logic-unity PRIVATE pulp::format)
pulp_add_test_suite(pulp-test-live-swap-transaction GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)
pulp_add_test_suite(pulp-test-swap-pack GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format pulp::runtime)
pulp_add_test_suite(pulp-test-hot-reload-synth GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/examples/hot-reload-synth)
pulp_add_test_suite(pulp-test-hot-reload-morph GROUP pulp-test-group-fmt-format-view
    LIBRARIES pulp::format pulp::view
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/examples/hot-reload-morph)
find_package(Threads REQUIRED)
pulp_test_retired_in_vellum_mode(pulp-test-reloadable-shell _pulp_retired)
if(NOT _pulp_retired)
    pulp_add_test_suite(pulp-test-reloadable-shell LIBRARIES pulp::format)
    add_dependencies(pulp-test-reloadable-shell
        pulp-reload-logic-unity pulp-reload-logic-compat pulp-reload-logic-incompat)
    target_compile_definitions(pulp-test-reloadable-shell PRIVATE
        RELOAD_LOGIC_UNITY="$<TARGET_FILE:pulp-reload-logic-unity>"
        RELOAD_LOGIC_COMPATIBLE="$<TARGET_FILE:pulp-reload-logic-compat>"
        RELOAD_LOGIC_INCOMPATIBLE="$<TARGET_FILE:pulp-reload-logic-incompat>"
        PULP_RELOAD_DEV_WATCHER=1
        RELOAD_WATCH_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    set_property(TARGET pulp-test-reloadable-shell
        PROPERTY PULP_RELOAD_DEV_WATCHER_OVERRIDE ON)
    if(NOT WIN32)
        target_link_libraries(pulp-test-reloadable-shell PRIVATE ${CMAKE_DL_LIBS})
    endif()
    target_link_libraries(pulp-test-reloadable-shell PRIVATE Threads::Threads)
endif()

# Shipping builds must exclude the development reload watcher symbol.
if(UNIX)
    if(PULP_PROFILE STREQUAL "release")
        set(_reload_profile_expected 0)
    else()
        set(_reload_profile_expected 1)
    endif()

    # Ordinary consumer proof. This target deliberately inherits the profile's
    # interface definition without an override, so the producer/consumer ABI
    # contract is exercised separately from the forced dev and ship controls.
    add_executable(pulp-reload-profile-consumer fixtures/reload_ship_fixture.cpp)
    target_link_libraries(pulp-reload-profile-consumer PRIVATE
        pulp::format Threads::Threads ${CMAKE_DL_LIBS})
    target_compile_definitions(pulp-reload-profile-consumer PRIVATE
        PULP_RELOAD_PROFILE_EXPECTED=${_reload_profile_expected}
        PULP_RELOAD_ENV_EXPECTED=$<AND:${_reload_profile_expected},$<BOOL:${PULP_DEV_BUILD}>>)
    add_test(NAME pulp-reload-profile-consumer
        COMMAND $<TARGET_FILE:pulp-reload-profile-consumer>)

    add_executable(pulp-reload-ship-fixture-dev fixtures/reload_ship_fixture.cpp)
    target_link_libraries(pulp-reload-ship-fixture-dev PRIVATE
        pulp::format Threads::Threads ${CMAKE_DL_LIBS})
    target_compile_definitions(pulp-reload-ship-fixture-dev PRIVATE
        PULP_RELOAD_DEV_WATCHER=1 PULP_RELOAD_DEV_ENV=1
        PULP_RELOAD_SHIP_FIXTURE_MARK=1
        PULP_RELOAD_PROFILE_EXPECTED=1 PULP_RELOAD_ENV_EXPECTED=1)
    set_property(TARGET pulp-reload-ship-fixture-dev
        PROPERTY PULP_RELOAD_DEV_WATCHER_OVERRIDE ON)

    add_executable(pulp-reload-ship-fixture-ship fixtures/reload_ship_fixture.cpp)
    target_link_libraries(pulp-reload-ship-fixture-ship PRIVATE
        pulp::format Threads::Threads ${CMAKE_DL_LIBS})
    target_compile_definitions(pulp-reload-ship-fixture-ship PRIVATE
        PULP_RELOAD_DEV_WATCHER=0 PULP_RELOAD_DEV_ENV=0
        PULP_RELOAD_PROFILE_EXPECTED=0 PULP_RELOAD_ENV_EXPECTED=0)
    set_property(TARGET pulp-reload-ship-fixture-ship
        PROPERTY PULP_RELOAD_DEV_WATCHER_OVERRIDE ON)

    add_test(NAME pulp-reload-profile-dev
        COMMAND $<TARGET_FILE:pulp-reload-ship-fixture-dev>)
    add_test(NAME pulp-reload-profile-ship
        COMMAND $<TARGET_FILE:pulp-reload-ship-fixture-ship>)
    # Keep the forbidden variable name out of the fixture binaries. Neither
    # test path can name a loadable image below the null device.
    set_tests_properties(pulp-reload-profile-consumer pulp-reload-profile-dev
        pulp-reload-profile-ship PROPERTIES
        ENVIRONMENT "PULP_RELOAD_LOGIC_PATH=/dev/null/env-logic.dylib"
        LABELS "format;reload;profile")

    add_test(NAME pulp-reload-ship-symbol-absence
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DDEV_BIN=$<TARGET_FILE:pulp-reload-ship-fixture-dev>
            -DSHIP_BIN=$<TARGET_FILE:pulp-reload-ship-fixture-ship>
            -DCONSUMER_BIN=$<TARGET_FILE:pulp-reload-profile-consumer>
            -DCORE_BIN=$<TARGET_FILE:pulp-format-core>
            -DPROFILE=${PULP_PROFILE}
            -DDEV_BUILD=$<BOOL:${PULP_DEV_BUILD}>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/reload_ship_symbol_check.cmake)
endif()

# Plugin-contributed settings sections; SettingsPanel lives in pulp::standalone.
pulp_add_test_suite(pulp-test-settings-sections LIBRARIES pulp::standalone)

# Own process: registers a process-wide envelope migration (0 -> current)
# that cannot be unregistered, which would make restore-diagnostics' "no
# migration available" case pass or fail depending on case order.
pulp_add_test_suite(pulp-test-plugin-state-io LIBRARIES pulp::format)
pulp_add_test_suite(pulp-test-plugin-state-restore-diagnostics GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)

# Seed corpus for the plugin-state fuzz lane: blobs serialized by the same
# store and processor the target restores into. Built unconditionally so the
# fixture keeps compiling on the required gate; only a fuzzing build runs it.
add_executable(pulp-generate-plugin-state-fuzz-corpus
    fuzz/plugin_state_seed_corpus_main.cpp)
target_include_directories(pulp-generate-plugin-state-fuzz-corpus PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/fuzz)
target_link_libraries(pulp-generate-plugin-state-fuzz-corpus PRIVATE pulp::format)

# Coverage-guided lane over the host-facing state restore path (envelope,
# legacy store blob, raw StateStore decoder). Off by default; the libFuzzer
# runtime probe lives in timeline_tests.cmake and fails the whole configure
# when the toolchain lacks it.
if(PULP_ENABLE_FUZZING)
    add_test(NAME pulp-fuzz-plugin-state-corpus
        COMMAND pulp-generate-plugin-state-fuzz-corpus
            "${CMAKE_CURRENT_BINARY_DIR}/fuzz-corpus/plugin-state")
    set_tests_properties(pulp-fuzz-plugin-state-corpus PROPERTIES
        LABELS "fuzz;libfuzzer"
        FIXTURES_SETUP pulp-fuzz-plugin-state-corpus)
    pulp_add_libfuzzer_target(pulp-fuzz-plugin-state
        SOURCES fuzz/plugin_state_fuzz_target.cpp
        LIBRARIES pulp::format
        CORPUS "${CMAKE_CURRENT_BINARY_DIR}/fuzz-corpus/plugin-state"
        FIXTURES_REQUIRED pulp-fuzz-plugin-state-corpus)
endif()

# Shared max-block-overrun contract (clamp+zero) used by every format adapter
pulp_add_test_suite(pulp-test-max-block-contract GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)

# AAX render-path RT-safety: MIDI-out buffers reserved off-thread so a
# supports_midi_output plugin never allocates inside the ScopedNoAlloc guard.
pulp_add_test_suite(pulp-test-aax-rt-safety
    SOURCES test_aax_rt_safety.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::midi)

# AAX metadata/model tests
pulp_add_test_suite(pulp-test-aax-model GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)

# AAX editor support — gesture touch/release routing and the editor sizing
# contract (SDK-free pure logic behind the AAX_CEffectGUI shell)
pulp_add_test_suite(pulp-test-aax-editor GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)

# AAX native child placement — the frame invariants behind the editor shell's
# parent reconciliation, driven against real NSViews (no window, no SDK). Only
# the macOS helper exists; the other platforms get header no-ops.
if(APPLE)
    pulp_add_test_suite(pulp-test-aax-native-view
        SOURCES test_aax_native_view_mac.mm
                "${CMAKE_SOURCE_DIR}/core/format/src/aax_native_view_mac.mm"
        LIBRARIES pulp::view
        INCLUDE_DIRS "${CMAKE_SOURCE_DIR}/core/format/include")
    target_link_libraries(pulp-test-aax-native-view PRIVATE "-framework AppKit")
endif()

# AAX MIDI bridge — SDK-gated runtime test. test_aax_midi.cpp covers the
# reassembly/fragmentation SDK-free; this drives the thin SDK glue
# (decode_midi_node / encode_midi_node in aax_midi_node.cpp) through the real
# Avid AAX SDK types (AAX_IMIDINode / AAX_CMidiStream / AAX_CMidiPacket), so it
# only builds when the developer-supplied SDK is configured (PULP_ENABLE_AAX=ON
# + a valid PULP_AAX_SDK_DIR). The adapter source is compiled directly into the
# test because aax_midi_node.cpp is otherwise only built per-plugin.
if(PULP_HAS_AAX)
    # Ensure the AAX SDK interface/library targets exist even when no AAX plugin
    # (i.e. no example) is part of this configure. The helper is idempotent.
    pulp_ensure_aax_sdk_targets()
    pulp_add_test_suite(pulp-test-aax-midi-node
        SOURCES test_aax_midi_node.cpp
                "${CMAKE_SOURCE_DIR}/core/format/src/aax_midi_node.cpp"
        LIBRARIES pulp::format pulp-aax-sdk-interface
        INCLUDE_DIRS "${CMAKE_SOURCE_DIR}/core/format/include")
    target_compile_options(pulp-test-aax-midi-node PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wno-multichar>
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wno-undef-prefix>)

    # AAX custom editor — SDK-gated construction test. test_aax_editor.cpp
    # covers the gesture/sizing logic SDK-free; this drives the AAX_CEffectGUI
    # shell (aax_effect_gui.cpp), which like aax_runtime.cpp is otherwise only
    # built per-plugin, so the adapter source is compiled into the test. Needs
    # pulp-aax-library for AAX_CEffectGUI + the ACF unknown base.
    pulp_add_test_suite(pulp-test-aax-effect-gui
        SOURCES test_aax_effect_gui.cpp
                "${CMAKE_SOURCE_DIR}/core/format/src/aax_effect_gui.cpp"
                "$<$<PLATFORM_ID:Darwin>:${CMAKE_SOURCE_DIR}/core/format/src/aax_native_view_mac.mm>"
        LIBRARIES pulp::format pulp::view pulp-aax-library
        INCLUDE_DIRS "${CMAKE_SOURCE_DIR}/core/format/include")
    target_compile_options(pulp-test-aax-effect-gui PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wno-multichar>
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wno-undef-prefix>)

    # Which editor the entry-point macros register — the parameter strip by
    # default, the custom editor only under PULP_AAX_PLUGIN_WITH_GUI. Drives
    # both macros through a recording collection, so it compiles aax_runtime.cpp
    # (for get_effect_descriptions) and aax_effect_gui.cpp (for the create proc
    # the opt-in macro takes the address of). SDK-gated because the macros are
    # written against the Avid interfaces; the plugin codes below are the
    # placeholders a real target gets from pulp_add_plugin.
    pulp_add_test_suite(pulp-test-aax-entry-registration
        SOURCES test_aax_entry_registration.cpp
                test_aax_state.cpp
                "${CMAKE_SOURCE_DIR}/core/format/src/aax_runtime.cpp"
                "${CMAKE_SOURCE_DIR}/core/format/src/aax_effect_gui.cpp"
                "$<$<PLATFORM_ID:Darwin>:${CMAKE_SOURCE_DIR}/core/format/src/aax_native_view_mac.mm>"
                "${CMAKE_SOURCE_DIR}/core/format/src/aax_midi_node.cpp"
        LIBRARIES pulp::format pulp::view pulp-aax-library
        INCLUDE_DIRS "${CMAKE_SOURCE_DIR}/core/format/include")
    target_compile_definitions(pulp-test-aax-entry-registration PRIVATE
        PULP_MANUFACTURER_CODE="PULP"
        PULP_AAX_PRODUCT_CODE="PGAN"
        PULP_AAX_NATIVE_CODE="PGN1")
    target_compile_options(pulp-test-aax-entry-registration PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wno-multichar>
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wno-undef-prefix>)
endif()

# AAX MIDI/SysEx packet reassembly + fragmentation (SDK-free pure logic)
pulp_add_test_suite(pulp-test-aax-midi GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)

# Appcast/auto-update tests
pulp_add_test_suite(pulp-test-appcast GROUP pulp-test-group-fmt-ship
    LIBRARIES pulp::ship)

# Sparkle Ed25519 sign/verify
pulp_add_test_suite(pulp-test-sparkle-verify GROUP pulp-test-group-fmt-ship
    LIBRARIES pulp::ship pulp::runtime)

# Android package/signing tests (host-side fake SDK/toolchain only)
pulp_add_test_suite(pulp-test-android-package GROUP pulp-test-group-fmt-ship
    LIBRARIES pulp::ship)

# V3 gaps tests (Bias, MidiSequence, SubsectionReader, HostType, Primes, Expression)
pulp_add_test_suite(pulp-test-v3-gaps GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::signal pulp::midi pulp::audio pulp::format pulp::runtime)

# Codesign tests
if(APPLE)
    pulp_add_test_suite(pulp-test-codesign GROUP pulp-test-group-fmt-ship
        LIBRARIES pulp::ship
        TEST_SPEC "~[hdiutil]")
    pulp_add_test_suite(pulp-test-codesign GROUP pulp-test-group-fmt-ship
        LIBRARIES pulp::ship
        TEST_SPEC "[hdiutil]"
        PROPERTIES RESOURCE_LOCK pulp_hdiutil)
elseif(WIN32)
    pulp_add_test_suite(pulp-test-codesign GROUP pulp-test-group-fmt-ship
        LIBRARIES pulp::ship
        LABELS "windows-pr-quarantine")
else()
    pulp_add_test_suite(pulp-test-codesign GROUP pulp-test-group-fmt-ship
        LIBRARIES pulp::ship)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(pulp-test-linux-packaging test_linux_packaging.cpp)
    target_link_libraries(pulp-test-linux-packaging PRIVATE
        pulp::ship
        pulp::platform
        Catch2::Catch2WithMain)
    catch_discover_tests(pulp-test-linux-packaging)
endif()

# Sync primitives tests (SeqLock, TripleBuffer)
# `slow`: hammer tests run a writer + readers for 500 ms each
# to surface ordering bugs. Sanitizers.yml exercises the same code
# under TSan; fast-CI can skip the redundant smoke.
pulp_add_test_suite(pulp-test-sync GROUP pulp-test-group-fmt-runtime
    SOURCES test_sync_primitives.cpp
    LIBRARIES pulp::runtime
    LABELS slow)

# License and BigInteger tests
pulp_add_test_suite(pulp-test-license GROUP pulp-test-group-fmt-httplib
    LIBRARIES pulp::runtime pulp-cpp-httplib)

# License v1 -> v2 migration
pulp_add_test_suite(pulp-test-license-migration GROUP pulp-test-group-fmt-runtime
    LIBRARIES pulp::runtime)

# MIDI CI tests
pulp_add_test_suite(pulp-test-midi-ci GROUP pulp-test-group-fmt-midi
    LIBRARIES pulp::midi)

# MIDI CI Property Exchange (PE) tests
pulp_add_test_suite(pulp-test-midi-ci-pe GROUP pulp-test-group-fmt-midi
    LIBRARIES pulp::midi)

# AU v2 effect adapter MIDI-input tests — guards the 2026-04-22 fix that
# wired HandleMIDIEvent / HandleSysEx into `PulpAUEffect` and flipped the
# component type from aufx to aumf for descriptor.accepts_midi=true.
# Apple-only because the adapter header pulls in AudioUnitSDK (which is
# not linked on non-Apple lanes).
if(APPLE AND NOT PULP_IOS AND PULP_HAS_AUSDK)
    # One executable for the C++23 AudioUnitSDK suites. They link ausdk
    # directly: these tests include AudioUnitSDK headers, which pulp::format
    # no longer exports (ausdk is PRIVATE on pulp-format to stop leaking those
    # headers onto every consumer). AU-header access is opt-in via linking
    # ausdk, same as _pulp_add_au does for real AU plugins. pulp::format on
    # Apple compiles at C++23 (AudioUnitSDK 1.4 requires std::expected), so
    # the group does too, so the adapter header parses.
    pulp_add_test_group(pulp-test-group-fmt-au-v2
        LIBRARIES pulp::format pulp::midi ausdk
                  "-framework AudioToolbox"
                  "-framework CoreFoundation"
                  "-framework CoreMIDI")
    set_target_properties(pulp-test-group-fmt-au-v2 PROPERTIES CXX_STANDARD 23)

    pulp_add_test_suite(pulp-test-au-v2-effect GROUP pulp-test-group-fmt-au-v2
        LIBRARIES pulp::format pulp::midi ausdk)

    # Saved parameter data in a class-info dictionary must fit its declared counts.
    pulp_add_test_suite(pulp-test-au-v2-saved-state-data GROUP pulp-test-group-fmt-au-v2
        LIBRARIES pulp::format pulp::midi ausdk)

    # MIDI Learn feedback through the AU v2 MIDI output packet builder.
    pulp_add_test_suite(pulp-test-au-midi-learn GROUP pulp-test-group-fmt-au-v2
        LIBRARIES pulp::format pulp::midi ausdk)

    # AU v2 MIDI-processor (`aumi`) adapter. Drives the real adapter end to end:
    # host MIDI in through the SDK entry points, a host-installed
    # kAudioUnitProperty_MIDIOutputCallback, and Render() to advance the block.
    pulp_add_test_suite(pulp-test-au-v2-midi-processor GROUP pulp-test-group-fmt-au-v2
        LIBRARIES pulp::format pulp::midi ausdk
                  "-framework AudioToolbox"
                  "-framework CoreFoundation"
                  "-framework CoreMIDI")

    # AU v2 multi-bus contract — guards the multi-output-element lift (instrument
    # advertises one output element per declared bus) and the effect's Sidechain
    # input surface. Pure descriptor->bus helpers, so no live AU host needed.
    pulp_add_test_suite(pulp-test-au-v2-busses GROUP pulp-test-group-fmt-au-v2
        LIBRARIES pulp::format pulp::midi ausdk)

    # AU v2 effect side-chain input element — element count / name / format
    # properties, and side-chain audio pulled through AUBase::DoRender with host
    # render callbacks reaching the Processor's side-chain buffer.
    pulp_add_test_suite(pulp-test-au-v2-sidechain GROUP pulp-test-group-fmt-au-v2
        LIBRARIES pulp::format pulp::midi ausdk)

    # AU v2 continuous-parameter display — GetParameterInfo ValuesHaveStrings
    # flag + kAudioUnitProperty_ParameterStringFromValue / ...ValueFromString
    # round-tripping through ParamInfo::to_string / from_string. Instantiates a
    # live PulpAUEffect, so it links the AU/CoreFoundation frameworks like the
    # other .mm AU tests.
    add_executable(pulp-test-au-v2-param-display test_au_v2_param_display.mm)
    target_link_libraries(pulp-test-au-v2-param-display PRIVATE
        pulp::format pulp::midi ausdk Catch2::Catch2WithMain
        "-framework AudioToolbox"
        "-framework CoreFoundation"
        "-framework Foundation")
    set_target_properties(pulp-test-au-v2-param-display PROPERTIES
        CXX_STANDARD 23 OBJCXX_STANDARD 23)
    catch_discover_tests(pulp-test-au-v2-param-display)

    # Cross-format outbound-MIDI sample-offset parity. Exercises the real AU v2
    # MidiOutputPacketBuilder (hence ausdk + C++23) plus the shared VST3/CLAP
    # offset helpers the adapters route through.
    pulp_add_test_suite(pulp-test-midi-out-offset-parity GROUP pulp-test-group-fmt-au-v2
        LIBRARIES pulp::format pulp::midi ausdk)

    # AU v2 contract view factory (au_v2_contract_view.mm): the Cocoa view a
    # UI-package plug-in serves through the editor-host contract, compiled with
    # test-unique class names and driven through a fake Audio Unit.
    add_executable(pulp-test-au-v2-contract-view
        test_au_v2_contract_view.mm
        ${CMAKE_SOURCE_DIR}/core/format/src/au_v2_contract_view.mm)
    target_link_libraries(pulp-test-au-v2-contract-view PRIVATE
        pulp::format-core ausdk Catch2::Catch2WithMain
        "-framework AppKit" "-framework AudioToolbox" "-framework AudioUnit")
    target_compile_definitions(pulp-test-au-v2-contract-view PRIVATE
        PULP_AU_CONTRACT_VIEW_FACTORY_CLASS=PulpAUContractViewFactory_Test
        PULP_AU_CONTRACT_HOST_VIEW_CLASS=PulpAUContractHostView_Test
        PULP_AU_V2_TEST_HOOKS=1)
    set_target_properties(pulp-test-au-v2-contract-view PROPERTIES CXX_STANDARD 23)
    target_compile_options(pulp-test-au-v2-contract-view PRIVATE
        $<$<COMPILE_LANGUAGE:OBJCXX>:-std=gnu++23>)
    # The shipping check looks the seam up by symbol name, which needs the
    # executable's symbols exported.
    target_link_options(pulp-test-au-v2-contract-view PRIVATE -Wl,-export_dynamic)
    catch_discover_tests(pulp-test-au-v2-contract-view)

    # AU v3 contract view (au_v3_contract_view.mm): the view the macOS and iOS
    # AU v3 view controllers embed for a processor with an editor factory,
    # compiled with a test-unique class name. No audio unit is needed: it takes
    # the processor, store and session registry directly.
    add_executable(pulp-test-au-v3-contract-view
        test_au_v3_contract_view.mm
        ${CMAKE_SOURCE_DIR}/core/format/src/au_v3_contract_view.mm)
    target_link_libraries(pulp-test-au-v3-contract-view PRIVATE
        pulp::format-core Catch2::Catch2WithMain
        "-framework AppKit")
    target_compile_definitions(pulp-test-au-v3-contract-view PRIVATE
        PULP_AUV3_CONTRACT_VIEW_CLASS=PulpAUv3ContractView_Test)
    set_target_properties(pulp-test-au-v3-contract-view PROPERTIES CXX_STANDARD 23)
    target_compile_options(pulp-test-au-v3-contract-view PRIVATE
        $<$<COMPILE_LANGUAGE:OBJCXX>:-std=gnu++23>)
    catch_discover_tests(pulp-test-au-v3-contract-view)

    # The same module compiled the way a shipped UI-package AU v2 builds it, with
    # no PULP_AU_V2_TEST_HOOKS: the test seam must not be in it.
    add_executable(pulp-test-au-v2-contract-shipping
        test_au_v2_contract_shipping.mm
        ${CMAKE_SOURCE_DIR}/core/format/src/au_v2_contract_view.mm)
    target_link_libraries(pulp-test-au-v2-contract-shipping PRIVATE
        pulp::format-core ausdk Catch2::Catch2WithMain
        "-framework AppKit" "-framework AudioToolbox" "-framework AudioUnit")
    target_compile_definitions(pulp-test-au-v2-contract-shipping PRIVATE
        PULP_AU_CONTRACT_VIEW_FACTORY_CLASS=PulpAUContractViewFactory_Shipping
        PULP_AU_CONTRACT_HOST_VIEW_CLASS=PulpAUContractHostView_Shipping)
    set_target_properties(pulp-test-au-v2-contract-shipping PROPERTIES CXX_STANDARD 23)
    target_compile_options(pulp-test-au-v2-contract-shipping PRIVATE
        $<$<COMPILE_LANGUAGE:OBJCXX>:-std=gnu++23>)
    target_link_options(pulp-test-au-v2-contract-shipping PRIVATE -Wl,-export_dynamic)
    catch_discover_tests(pulp-test-au-v2-contract-shipping)

    # Every AU v2 adapter type (effect, instrument, MIDI processor), built from
    # its real entry macro, hands its contract session registry to the view.
    add_executable(pulp-test-au-v2-contract-adapters
        au_contract_adapters/test_au_v2_contract_adapters.mm
        au_contract_adapters/effect_entry.cpp
        au_contract_adapters/instrument_entry.cpp
        au_contract_adapters/midi_processor_entry.cpp
        ${CMAKE_SOURCE_DIR}/core/format/src/au_v2_contract_view.mm)
    target_link_libraries(pulp-test-au-v2-contract-adapters PRIVATE
        pulp::format-core ausdk Catch2::Catch2WithMain
        "-framework AppKit" "-framework AudioToolbox" "-framework AudioUnit"
        "-framework CoreAudio")
    target_compile_definitions(pulp-test-au-v2-contract-adapters PRIVATE
        PULP_AU_CONTRACT_VIEW_FACTORY_CLASS=PulpAUContractViewFactory_Adapters
        PULP_AU_CONTRACT_HOST_VIEW_CLASS=PulpAUContractHostView_Adapters)
    set_target_properties(pulp-test-au-v2-contract-adapters PROPERTIES CXX_STANDARD 23)
    target_compile_options(pulp-test-au-v2-contract-adapters PRIVATE
        $<$<COMPILE_LANGUAGE:OBJCXX>:-std=gnu++23>)
    catch_discover_tests(pulp-test-au-v2-contract-adapters)

    # AU v2 Cocoa editor-view advertisement (kAudioUnitProperty_CocoaUI). Compiles
    # the Cocoa view module with PULP_AU_GUI + a test-unique factory class name and
    # asserts the cross-TU filler registers + advertises the right, resolvable class.
    add_executable(pulp-test-au-v2-cocoa-ui
        test_au_v2_cocoa_ui.mm
        ${CMAKE_SOURCE_DIR}/core/format/src/au_v2_cocoa_view.mm)
    target_link_libraries(pulp-test-au-v2-cocoa-ui PRIVATE
        pulp::format pulp::view ausdk Catch2::Catch2WithMain
        "-framework AppKit" "-framework AudioToolbox" "-framework QuartzCore")
    target_compile_definitions(pulp-test-au-v2-cocoa-ui PRIVATE
        PULP_AU_GUI=1 PULP_AU_COCOA_VIEW_CLASS=PulpAUCocoaViewFactory_Test
        PULP_AU_V2_TEST_HOOKS=1)
    set_target_properties(pulp-test-au-v2-cocoa-ui PROPERTIES CXX_STANDARD 23)
    # AudioUnitSDK 1.4 headers use std::expected (C++23). The root sets
    # CMAKE_CXX_STANDARD=20 which wins for ObjC++ over the target CXX_STANDARD,
    # so force C++23 explicitly on the OBJCXX sources (both .mm here).
    target_compile_options(pulp-test-au-v2-cocoa-ui PRIVATE
        $<$<COMPILE_LANGUAGE:OBJCXX>:-std=gnu++23>)
    catch_discover_tests(pulp-test-au-v2-cocoa-ui)

    # The same module compiled the way pulp_add_plugin() builds a shipped AU v2
    # target: PULP_AU_GUI and a per-plug-in factory class, no PULP_AU_V2_TEST_HOOKS.
    # Checks the test-only host accessor stays out of shipped plug-ins.
    add_executable(pulp-test-au-v2-cocoa-shipping
        test_au_v2_cocoa_shipping.mm
        ${CMAKE_SOURCE_DIR}/core/format/src/au_v2_cocoa_view.mm)
    target_link_libraries(pulp-test-au-v2-cocoa-shipping PRIVATE
        pulp::format pulp::view ausdk Catch2::Catch2WithMain
        "-framework AppKit" "-framework AudioToolbox" "-framework QuartzCore")
    target_compile_definitions(pulp-test-au-v2-cocoa-shipping PRIVATE
        PULP_AU_GUI=1 PULP_AU_COCOA_VIEW_CLASS=PulpAUCocoaViewFactory_Shipping)
    set_target_properties(pulp-test-au-v2-cocoa-shipping PROPERTIES CXX_STANDARD 23)
    target_compile_options(pulp-test-au-v2-cocoa-shipping PRIVATE
        $<$<COMPILE_LANGUAGE:OBJCXX>:-std=gnu++23>)
    catch_discover_tests(pulp-test-au-v2-cocoa-shipping)
endif()

# iOS AVAudioSession bridge
pulp_add_test_suite(pulp-test-ios-audio-session GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)
if(NOT PULP_IOS)
    pulp_add_test_suite(pulp-test-pulp-bridge GROUP pulp-test-group-fmt-format
        LIBRARIES pulp::format)
endif()
# ARA scaffolding
pulp_add_test_suite(pulp-test-ara GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)
# CLAP ARA extension end-to-end. This suite instantiates
# PulpClapPlugin directly, so it must see the same layout as pulp-format's
# desktop CLAP adapter TU.
pulp_add_test_suite(pulp-test-clap-ara-extension
    LIBRARIES pulp::format
    COMPILE_DEFINITIONS PULP_CLAP_GUI=1)
# Processor ARA hook
pulp_add_test_suite(pulp-test-processor-ara-hook GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)
# Processor bus-layout validation + processBlock precision contract +
# latency / tail change notification.
pulp_add_test_suite(pulp-test-processor-layout-latency GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)
# AudioPlayHead transport-extension helpers used by every
# format adapter (VST3, AU v2 / v3, CLAP) to derive `ProcessContext::bar`
# and the three change flags (tempo_changed / time_sig_changed /
# transport_changed) once per block.
pulp_add_test_suite(pulp-test-playhead-diff GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)
# Field-validity mapping is format-neutral and does not require a platform SDK.
pulp_add_test_suite(pulp-test-host-transport-validity GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)
# VST3 SMPTE → FrameRate mapping (pure helper, no Steinberg SDK
# dependency). Covers the 59.94 vs 60 fps mapping edge case.
pulp_add_test_suite(pulp-test-vst3-frame-rate GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)
# AU host timeline position (double) → nearest integer sample (pure helper,
# no AU SDK dependency).
pulp_add_test_suite(pulp-test-host-sample-position GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::format)
# `pulp ship auv3-xcodeproj` developer-path validation helper.
# Header-only; no extra libraries needed.
add_executable(pulp-test-xcode-developer-path
    test_xcode_developer_path.cpp
)
target_include_directories(pulp-test-xcode-developer-path PRIVATE
    ${CMAKE_SOURCE_DIR}/tools/cli
)
target_link_libraries(pulp-test-xcode-developer-path PRIVATE Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-xcode-developer-path)

# StepSequencer end-to-end proof: a StepGridView (UI) submits a cell edit through
# a SequencerStateChannel, the Processor drains it and republishes state, and the
# view reflects it. This is the synth-class control path for state that is NOT a
# host parameter — a step grid is too big and too structured to expose as one
# automatable param per cell, so it travels its own channel instead.
pulp_add_test_suite(pulp-test-step-sequencer-roundtrip GROUP pulp-test-group-fmt-format-view
    LIBRARIES pulp::view pulp::state pulp::format pulp::midi pulp::audio)

# The gate that keeps a host state restore off a Processor while the audio
# thread is inside process(). Header-only primitive plus its buffer helpers, so
# it needs no adapter or SDK — pulp::audio supplies BufferView.
pulp_add_test_suite(pulp-test-state-restore-gate GROUP pulp-test-group-fmt-format
    LIBRARIES pulp::audio pulp::format)

# Reviewed process API calls: each of these starts only system tools or a
# fork of itself, never a target this tree builds (tools/cmake/PulpTestData.cmake).
pulp_test_spawns(pulp-test-au-v2-param-display NONE REASON "re-runs its own executable and nothing else the tree builds")
pulp_test_spawns(pulp-test-group-fmt-ship NONE REASON "runs the system xar, pkgbuild and productbuild, nothing the tree builds")

# Log sinks: set_log_sink, FileLogSink, CaptureLogSink
pulp_add_test_suite(pulp-test-log-sink GROUP pulp-test-group-fmt-runtime
    LIBRARIES pulp::runtime)

# CancelSource / CancelToken / CancelRegistration
pulp_add_test_suite(pulp-test-cancel GROUP pulp-test-group-fmt-runtime
    LIBRARIES pulp::runtime)
