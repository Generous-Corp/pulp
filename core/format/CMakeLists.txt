# core/format is split along one rule: pulp-format-core is exactly what
# compiles and links WITHOUT the view layer.
#
#   pulp-format-core   the plugin-authoring surface. Processor, descriptor,
#                      parameters, bus configuration, MIDI routing, state,
#                      transport, host quirks, offline render, graph runtime,
#                      plus the VST3 / AU v2 / LV2 adapters, none of which
#                      reaches pulp/view. No view includes, no view links.
#   pulp-format-view   the view-coupled surface: ViewBridge, the editor UI and
#                      chrome headers, and the CLAP adapter, whose plugin
#                      struct embeds a ViewBridge and a view::PluginViewHost by
#                      value and so cannot be compiled without them.
#   pulp-format        umbrella. Links both halves PUBLIC so every existing
#                      consumer -- in-tree and out-of-tree -- is unchanged.
#
# Consumers that only need the authoring vocabulary (pulp::dsl, pulp::sequence)
# link pulp::format-core and no longer inherit the Skia/Dawn closure that
# arrives with core/view. Everything else keeps linking pulp::format.
#
# Both halves export the same include directory, so no #include path changes.
# Header classification is therefore enforced by a gate rather than by the
# filesystem: see the format-header-view-boundary test.

add_library(pulp-format-core)
add_library(pulp::format-core ALIAS pulp-format-core)

add_library(pulp-format-view)
add_library(pulp::format-view ALIAS pulp-format-view)

# The umbrella is a real STATIC library, not INTERFACE. Two things depend on it
# having an archive artifact: the SDK export set in PulpInstallRules.cmake, and
# $<TARGET_FILE:pulp-format> in the test suite. placeholder.cpp exists to give
# it one. pulp-view (core/view/CMakeLists.txt) is the same shape.
add_library(pulp-format src/placeholder.cpp)
add_library(pulp::format ALIAS pulp-format)

foreach(_pulp_format_target pulp-format-core pulp-format-view pulp-format)
    target_include_directories(${_pulp_format_target}
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )
endforeach()
unset(_pulp_format_target)

target_sources(pulp-format-core PRIVATE
    # Emits the Processor vtable (Processor::~Processor() is the key function),
    # so this TU anchors the core half. The vtable slots still reference
    # vtable's slots reference processor_f64.cpp and ara.cpp, which is why
    # those two must stay in this target as well.
    src/format.cpp
    src/processor_f64.cpp
    src/registry.cpp
    src/headless.cpp
    src/offline_render_host.cpp
    src/offline_sample_bounce.cpp
    src/offline_sample_slot_bounce.cpp
    src/graph_runtime_executor.cpp
    src/graph_runtime_worker_pool.cpp
    src/plugin_state_io.cpp
    src/factory_program_table.cpp
    src/processor_block_adapter.cpp
    src/processor_node_adapter.cpp
    src/validation_harness.cpp
    src/aax_model.cpp
    src/host_type.cpp
    # host_type.cpp / host_version.cpp #ifdef out their definitions on
    # __APPLE__, so the Foundation-backed impls below must compile for ALL
    # Apple targets — not just macOS. `$<PLATFORM_ID:Darwin>` is `iOS` (not
    # `Darwin`) under an iphoneos/iphonesimulator cross-build, so the old
    # Darwin-only gate dropped these TUs and left detect_host_version /
    # current_auv3_wrapper_identifier undefined when the iOS AUv3 linked
    # pulp-format. Both .mm files use only Foundation and are
    # iOS-safe.
    $<$<PLATFORM_ID:Darwin,iOS,tvOS,watchOS>:src/host_type_mac.mm>
    src/host_version.cpp
    $<$<PLATFORM_ID:Darwin,iOS,tvOS,watchOS>:src/host_version_mac.mm>
    $<$<PLATFORM_ID:Windows>:src/host_version_win.cpp>
    src/host_quirks.cpp
    src/host_parameter_edit.cpp
    src/editor_host.cpp
    src/value_channel_visual_port.cpp
    src/editor_package.cpp
    src/contract_editor_session.cpp
    src/main_thread_timer.cpp
    src/host_run_loop_lease.cpp
    src/ara.cpp
    src/ara_factory.cpp
    src/ios_audio_session.cpp
    src/descriptor_validation.cpp
    src/native_core_processor.cpp
    src/transport_quantizer.cpp
    src/audio_midi_settings.cpp
    src/editor_prewarm.cpp
    src/standalone_panel.cpp
    src/standalone_panel_installer.cpp
    src/app_updates.cpp
    src/third_party_notices.cpp
)

# The reload shell header defaults its development watcher to enabled so that
# standalone consumers get the useful developer behavior without extra flags.
# A release profile must override that default on the core target itself.  The
# profile, rather than PULP_DEV_BUILD, is the switch here: a checkout SDK is a
# developer SDK even when it turns tests off, while a release profile must
# remove the on-disk watcher.  The definition is public because the
# watcher-controlled declarations live in a public header and every consumer
# must compile the same shell contract.
if(PULP_PROFILE STREQUAL "release")
    set(_pulp_reload_dev_watcher 0)
else()
    set(_pulp_reload_dev_watcher 1)
endif()
target_compile_definitions(pulp-format-core PRIVATE
    PULP_RELOAD_DEV_WATCHER=${_pulp_reload_dev_watcher})
# A test-only consumer can deliberately compile the gate-off fixture in a
# developer configure. Its marker suppresses this transitive definition so
# the fixture has one, unambiguous value instead of contradictory -D flags.
target_compile_definitions(pulp-format-core INTERFACE
    "$<$<NOT:$<BOOL:$<TARGET_PROPERTY:PULP_RELOAD_DEV_WATCHER_OVERRIDE>>>:PULP_RELOAD_DEV_WATCHER=${_pulp_reload_dev_watcher}>")
foreach(_pulp_reload_definition_property COMPILE_DEFINITIONS INTERFACE_COMPILE_DEFINITIONS)
    get_target_property(_pulp_reload_definitions
        pulp-format-core ${_pulp_reload_definition_property})
    set(_pulp_reload_values "")
    foreach(_pulp_reload_definition IN LISTS _pulp_reload_definitions)
        if(_pulp_reload_definition MATCHES "PULP_RELOAD_DEV_WATCHER=([01])")
            list(APPEND _pulp_reload_values "${CMAKE_MATCH_1}")
        endif()
    endforeach()
    list(REMOVE_DUPLICATES _pulp_reload_values)
    list(LENGTH _pulp_reload_values _pulp_reload_value_count)
    string(JOIN ";" _pulp_reload_definition_text ${_pulp_reload_definitions})
    if(NOT _pulp_reload_value_count EQUAL 1 OR
       NOT "${_pulp_reload_values}" STREQUAL "${_pulp_reload_dev_watcher}")
        message(FATAL_ERROR
            "pulp-format-core ${_pulp_reload_definition_property} must carry exactly "
            "the profile watcher binding ${_pulp_reload_dev_watcher}; "
            "got [${_pulp_reload_definition_text}]")
    endif()
endforeach()
unset(_pulp_reload_definition_property)
unset(_pulp_reload_definitions)
unset(_pulp_reload_definition)
unset(_pulp_reload_values)
unset(_pulp_reload_value_count)
unset(_pulp_reload_definition_text)
unset(_pulp_reload_dev_watcher)

# The view-free hot-reload editor shell. Its header is a small interface; the
# reload stack it is built on (slot, controller, watcher, dlopen) stays in this
# TU. Built on the desktop hosts where the reload shells run and are tested.
if(NOT WIN32 AND NOT EMSCRIPTEN AND NOT IOS AND NOT ANDROID)
    target_sources(pulp-format-core PRIVATE src/reloadable_editor_shell.cpp)
endif()

# With PULP_UI_FROM_VELLUM_IN_TREE the UI is Vellum's. pulp-format-core then
# builds with PULP_FORMAT_LEGACY_VIEW=0, PUBLIC so every consumer agrees: its
# view hooks keep their vtable slots under reserved names, and no format-core
# source or header names Pulp's view layer. pulp-format-view keeps its name and
# archive, so pulp-format and the SDK export list are unchanged, but holds none
# of the ViewBridge sources below. Its role is served by the CLAP adapter
# without its ViewBridge GUI extension, pulp::format-clap-core, and by the
# Vellum editor adapter (ViewProcessor<>, ViewEditorFactory and the Updates
# settings group). Core never links an integration package, so the in-tree
# Vellum module adds that second link once the integrations are configured.
if(PULP_UI_FROM_VELLUM_IN_TREE OR PULP_ANDROID_UI_OFF)
    target_compile_definitions(pulp-format-core PUBLIC PULP_FORMAT_LEGACY_VIEW=0)
    target_sources(pulp-format-view PRIVATE src/placeholder.cpp)
else()
    target_sources(pulp-format-view PRIVATE
        src/view_bridge.cpp
        # Constructs the UI_SCRIPT editor's ScriptedUiSession. Its own archive
        # member, loaded only by a binary that calls
        # install_scripted_editor_builder(), so AutoUi plug-ins do not link the
        # script runtime.
        src/scripted_editor_builder.cpp
        # The two Processor::SettingsSection members that need view::View complete
        # (adopting a view, take_view); create_view() does not, and stays in
        # format.cpp.
        src/settings_section.cpp
        # In-app update surfaces over the core AppUpdateService: the EditorBridge
        # messages a JS editor calls and the native Settings group.
        src/app_updates_bridge.cpp
        src/app_updates_settings_view.cpp
    )

    # format.cpp needs view::View COMPLETE, and only for its compile: libstdc++
    # instantiates ~unique_ptr<View> in create_view()'s return path, so GCC rejects
    # a forward declaration there even though Apple Clang accepts it. See the
    # comment at the top of format.cpp.
    #
    # Headers only, and PRIVATE. This adds view's include directories to this
    # target's own sources and nothing else: no view archive joins the link
    # closure, and nothing propagates to consumers.
    target_include_directories(pulp-format-core PRIVATE
        $<TARGET_PROPERTY:pulp-view-core,INTERFACE_INCLUDE_DIRECTORIES>)
endif()

target_link_libraries(pulp-format-core
    PUBLIC
        pulp::audio
        pulp::events
        pulp::graph
        pulp::midi
        # device_quotas.hpp is a public header that includes
        # pulp/platform/device_capability.hpp, so the platform include path is a
        # declared dependency of this target rather than one inherited through
        # pulp::view.
        pulp::platform
        pulp::state
        pulp::runtime
        pulp::timebase
        pulp::native-components
        # Processor::value_channels() and the default editor ports.
        pulp::dataplane
    PRIVATE
        ${CMAKE_DL_LIBS}
)

# PUBLIC, and required rather than merely tidy. Three things depend on it:
#   * it is true -- view_bridge.cpp and clap_adapter.cpp both use Processor,
#     whose vtable lives in the core half;
#   * it gives PULP_ENABLE_AUDIO_PROBES and PULP_HAS_ARA exactly ONE definition
#     site (on core), so every path to a consumer sees an identical value.
#     PULP_ENABLE_AUDIO_PROBES gates member declarations in standalone.hpp, so
#     a skew changes sizeof(StandaloneApp) silently;
#   * clap_adapter.cpp conditions on PULP_HAS_ARA and would otherwise never
#     see it, compiling ARA support out of the CLAP adapter with nothing red.
# The dependency is one-way: no core translation unit references pulp::view.
if(PULP_UI_FROM_VELLUM_IN_TREE OR PULP_ANDROID_UI_OFF)
    target_link_libraries(pulp-format-view PUBLIC pulp::format-core)
else()
    target_link_libraries(pulp-format-view
        PUBLIC
            pulp::format-core
            # Public ViewBridge headers expose native View types, not WebView.
            pulp::view-core
            pulp::view-tooling
            pulp::view-audio
    )
endif()

target_link_libraries(pulp-format
    PUBLIC
        pulp::format-core
        pulp::format-view
)

if(NOT DEFINED PULP_ENABLE_JS)
    message(FATAL_ERROR
        "PULP_ENABLE_JS must be declared before core/format is configured; "
        "otherwise ViewBridge's scripted-UI static closure is order-dependent")
endif()
if(PULP_ENABLE_JS AND NOT PULP_UI_FROM_VELLUM_IN_TREE AND NOT PULP_ANDROID_UI_OFF)
    # ViewBridge's implementation reaches ScriptedUiSession. Keep that static
    # closure link-only so the final artifact chooses view-native or the legacy
    # WebView-capable view umbrella without inheriting both compositions.
    target_link_libraries(pulp-format-view PRIVATE pulp::view-script)
    get_target_property(_pulp_format_private_links pulp-format-view LINK_LIBRARIES)
    if(NOT "${_pulp_format_private_links}" MATCHES "pulp::view-script")
        message(FATAL_ERROR
            "PULP_ENABLE_JS=ON but pulp-format-view does not close over "
            "pulp::view-script: ${_pulp_format_private_links}")
    endif()
    unset(_pulp_format_private_links)
endif()

# Shipping invariant: the ordinary format SDK must never expose any inspector
# component through its link interface. Static-link dead stripping can hide
# such a regression from binary symbol scans, so enforce the target graph
# itself as well as the executable proof in the test suite.
#
# Checked on all three targets, not just the umbrella. The umbrella's own
# interface is now just the two half-names, so an inspector edge added to
# either half would no longer match a check that only inspected pulp-format --
# the assertion would keep passing while proving nothing.
foreach(_pulp_format_target pulp-format-core pulp-format-view pulp-format)
    get_target_property(_pulp_format_link_interface
        ${_pulp_format_target} INTERFACE_LINK_LIBRARIES)
    if("${_pulp_format_link_interface}" MATCHES "pulp(::|-)inspect")
        message(FATAL_ERROR
            "${_pulp_format_target} must not expose inspector link dependencies: "
            "${_pulp_format_link_interface}")
    endif()
endforeach()
unset(_pulp_format_target)
unset(_pulp_format_link_interface)

# PULP_ENABLE_AUDIO_PROBES wires the RT output-boundary probe into the
# standalone host (the dev Audio Inspector's data source). Unlike the
# inspector flag, this one gates MEMBER declarations in the PUBLIC
# standalone.hpp (output_probe_ / output_probe_ptrs_ / output_probe()), so it
# is defined PUBLIC — every target that includes standalone.hpp must see the
# same value or sizeof(StandaloneApp) diverges (ODR). Defined unconditionally
# as 0/1 so source can `#if PULP_ENABLE_AUDIO_PROBES`. Default ON for
# dev/examples; release/standalone-ship builds configure OFF.
#
# Defined on core only. pulp-format-view PUBLIC-links core, and the umbrella
# links both, so there is exactly one definition site and no path can disagree.
if(PULP_ENABLE_AUDIO_PROBES)
    target_compile_definitions(pulp-format-core PUBLIC PULP_ENABLE_AUDIO_PROBES=1)
else()
    target_compile_definitions(pulp-format-core PUBLIC PULP_ENABLE_AUDIO_PROBES=0)
endif()

# Host-quirks default policy (host-quirks enforcement plan).
#
# Selects the baseline tier filter detect_quirks() / resolved_quirks() apply
# when no runtime override (PULP_HOST_QUIRKS env / set_host_quirk_policy API /
# per-quirk override) is set. Shipped default is `validated_only`: only
# bench-validated accommodations fire by default; Speculative / LessonOnly
# rows stay dormant until explicitly opted in. The currently-enforced quirks
# (clamp_latency_to_nonneg, silence_unsupported_bus_arrangements,
# synthesize_bypass_parameter — all Validated) survive this filter, so the
# default flip is behavior-neutral today and evidence-gates future
# host-specific quirks. Override at configure time:
#   -DPULP_HOST_QUIRKS_DEFAULT_POLICY=all | validated_only | off
# The define is PUBLIC so default_policy_filter() in host_quirks.cpp AND the
# policy-aware unit tests both compile against the same baseline.
set(PULP_HOST_QUIRKS_DEFAULT_POLICY "validated_only" CACHE STRING
    "Baseline host-quirks tier filter: all | validated_only | off")
set_property(CACHE PULP_HOST_QUIRKS_DEFAULT_POLICY PROPERTY STRINGS
    all validated_only off)
if(PULP_HOST_QUIRKS_DEFAULT_POLICY STREQUAL "validated_only")
    target_compile_definitions(pulp-format-core PUBLIC PULP_HOST_QUIRKS_DEFAULT_POLICY_VALIDATED_ONLY=1)
elseif(PULP_HOST_QUIRKS_DEFAULT_POLICY STREQUAL "off")
    target_compile_definitions(pulp-format-core PUBLIC PULP_HOST_QUIRKS_DEFAULT_POLICY_OFF=1)
elseif(NOT PULP_HOST_QUIRKS_DEFAULT_POLICY STREQUAL "all")
    message(FATAL_ERROR
        "PULP_HOST_QUIRKS_DEFAULT_POLICY must be all|validated_only|off, got "
        "'${PULP_HOST_QUIRKS_DEFAULT_POLICY}'")
endif()

# VST3 adapter (when SDK is available)
#
# Core, not view: vst3_adapter.hpp has no view includes, and the adapter's one
# GUI reference goes through make_plug_view() (declared view-free in
# vst3_adapter.hpp, defined in vst3_plug_view.cpp, which is compiled
# per-plugin rather than into this library).
if(PULP_HAS_VST3)
    target_sources(pulp-format-core PRIVATE
        src/vst3_adapter.cpp
        # The editor-host contract's IPlugView; view-free like the adapter.
        src/vst3_contract_view.cpp
    )
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_sources(pulp-format-core PRIVATE src/vst3_host_run_loop.cpp)
    endif()
    target_link_libraries(pulp-format-core PUBLIC vst3-sdk)
    # PULP_VST3_GUI must stay defined here. It guards createView()'s body in
    # vst3_adapter.cpp; without it createView() returns nullptr, which is legal
    # VST3 and shows up only as a plugin that silently has no editor.
    # pulp-test-vst3-plugin-state covers exactly this.
    target_compile_definitions(pulp-format-core PRIVATE PULP_VST3=1 PULP_VST3_GUI=1)
endif()

# CLAP adapter
#
# pulp-format builds the adapter with PULP_CLAP_GUI, which compiles in the GUI
# extension of the create_view() path (the end of clap_adapter.cpp) against
# the view layer. PulpClapPlugin holds that GUI's state type-erased, so the
# instance layout does not depend on PULP_CLAP_GUI and clap_adapter.hpp names
# no view type. When the UI comes from Vellum in tree there is no view layer
# to build the GUI extension against, so pulp-format-view serves the view-free
# adapter (pulp-format-clap-core, below) instead.
if(PULP_HAS_CLAP AND NOT PULP_UI_FROM_VELLUM_IN_TREE AND NOT PULP_ANDROID_UI_OFF)
    target_sources(pulp-format-view PRIVATE
        src/clap_adapter.cpp
        src/clap_contract_gui.cpp
        src/clap_host_run_loop.cpp
        src/clap_remote_controls.cpp
        src/clap_note_name.cpp
    )
    target_link_libraries(pulp-format-view PUBLIC clap)
    # PULP_CLAP_GUI compiles in the create_view() GUI extension.
    target_compile_definitions(pulp-format-view PRIVATE PULP_CLAP=1 PULP_CLAP_GUI=1)
endif()
if(PULP_HAS_CLAP)

    # The same adapter without the GUI extension, for editor-less plug-ins
    # (pulp_add_plugin NO_EDITOR). PULP_CLAP_GUI is undefined here and in the
    # entry TU of such a plug-in, so PulpClapPlugin has the view-free layout on
    # both sides. Links pulp::format-core only: an editor-less CLAP image then
    # carries no view, canvas, render, Skia or Dawn code.
    add_library(pulp-format-clap-core
        src/clap_adapter.cpp
        src/clap_contract_gui.cpp
        src/clap_host_run_loop.cpp
        src/clap_remote_controls.cpp
        src/clap_note_name.cpp
    )
    add_library(pulp::format-clap-core ALIAS pulp-format-clap-core)
    target_include_directories(pulp-format-clap-core
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )
    target_link_libraries(pulp-format-clap-core PUBLIC pulp::format-core clap)
    target_compile_definitions(pulp-format-clap-core PRIVATE PULP_CLAP=1)
    if(PULP_HAS_AUSDK)
        set_target_properties(pulp-format-clap-core PROPERTIES CXX_STANDARD 23)
    endif()
    if(PULP_UI_FROM_VELLUM_IN_TREE OR PULP_ANDROID_UI_OFF)
        target_link_libraries(pulp-format-view PUBLIC pulp::format-clap-core)
    endif()
endif()

# LV2 adapter
if(PULP_HAS_LV2)
    target_sources(pulp-format-core PRIVATE
        src/lv2_adapter.cpp
    )
    target_link_libraries(pulp-format-core PUBLIC lv2-headers)
    target_compile_definitions(pulp-format-core PRIVATE PULP_LV2=1)
endif()

if(PULP_HAS_AUSDK)
    if(APPLE)
        target_sources(pulp-format-core PRIVATE
            src/au_v2_common.cpp
            src/au_v2_adapter.cpp
            src/au_v2_instrument.cpp
            src/au_v2_midi_processor.cpp
        )
        # AudioUnitSDK 1.4 headers use std::expected (C++23). PUBLIC feature
        # propagation from the ausdk target isn't reliable across all Apple
        # clang toolchains when the consumer has CMAKE_CXX_STANDARD=20, so
        # pin it here explicitly for pulp-format-core.
        target_compile_features(pulp-format-core PRIVATE cxx_std_23)
    endif()
    # PRIVATE, not PUBLIC: pulp-format-core uses AudioUnitSDK only in its own AU
    # v2 .cpp sources, so it needs the headers at build time but must NOT export
    # external/AudioUnitSDK/include onto every consumer of pulp::format. A
    # PUBLIC link leaked ausdk's $<INSTALL_INTERFACE:external/AudioUnitSDK/include>
    # to anything linking pulp::format (e.g. an existing plugin that embeds a
    # Pulp view via pulp-view-embed), colliding with that consumer's OWN
    # vendored, differently-versioned AudioUnitSDK. Pulp's own AU plugins
    # don't rely on this
    # propagation — _pulp_add_au links ausdk PRIVATE directly to the AU target,
    # and the only public headers that pull AudioUnitSDK (au_v2_entry.hpp et al)
    # are opt-in, compiled solely into an AU plugin entry point. Static-lib link
    # propagation still pulls ausdk's objects into consumers that need them; only
    # the stray include-dir is withheld. C++23 propagation is a separate PUBLIC
    # compile-feature below, unaffected.
    target_link_libraries(pulp-format-core PRIVATE ausdk)
    # AudioUnitSDK 1.4 headers `#include <expected>` (C++23). Apple clang
    # only exposes std::expected when the consuming TU is compiled with
    # -std=c++23. Set the standard explicitly (target_compile_features
    # alone is ignored when CMAKE_CXX_STANDARD pins a lower version —
    # CMake 3.24 treats CXX_STANDARD as authoritative, so we need to set
    # it per-target). Public so every TU that links pulp::format on
    # Apple also builds at C++23. Set on both halves: CXX_STANDARD is a
    # per-target property and does not propagate along the link interface
    # the way the compile feature does.
    set_target_properties(pulp-format-core pulp-format-view pulp-format
        PROPERTIES CXX_STANDARD 23)
    target_compile_features(pulp-format-core PUBLIC cxx_std_23)
endif()

# AU v2 adapter uses Apple AudioUnitSDK — compiled per-plugin in the entry point,
# not in the shared library. The au_adapter.mm (AUv3) works on both macOS and iOS.
if(APPLE)
    target_compile_definitions(pulp-format-core PRIVATE PULP_AU=1)
    # Factory-preset discovery is shared by both AU generations and depends on
    # CoreFoundation/AudioToolbox only, so it is built for every Apple target
    # rather than gated on PULP_HAS_AUSDK (which covers the AU v2 sources).
    target_sources(pulp-format-core PRIVATE
        src/au_factory_presets.cpp
    )
    # CoreMIDI supplies the MIDIPacketList builders the AU v2 MIDI-output path
    # uses to deliver kAudioUnitProperty_MIDIOutputCallback packets to the host.
    # PUBLIC so every consumer of pulp::format (the AU v2 adapter header inlines
    # the builder) resolves the symbols too.
    target_link_libraries(pulp-format-core PUBLIC "-framework CoreMIDI")
    if(PULP_IOS)
        # iOS uses AUv3 only (no AU v2 component manager)
        target_link_libraries(pulp-format-core PRIVATE
            "-framework AudioToolbox"
            "-framework AVFoundation"
            "-framework UIKit"
        )
        target_compile_definitions(pulp-format-core PRIVATE PULP_IOS=1)
    endif()
endif()

# ── ARA 2.x ──────────────────────────────────────────────────────────────────
# Celemony's ARA SDK is developer-supplied; not bundled. Point
# PULP_ARA_SDK_DIR at a local checkout of https://github.com/Celemony/ARA_SDK
# and set PULP_ENABLE_ARA=ON to enable the integration.
#
# Declared on core and PUBLIC. ara.cpp and ara_factory.cpp consume it here, and
# clap_adapter.cpp consumes it in pulp-format-view, which reaches it through
# the PUBLIC view -> core link above.
if(PULP_ENABLE_ARA)
    if(NOT PULP_ARA_SDK_DIR)
        message(FATAL_ERROR
            "PULP_ENABLE_ARA=ON requires PULP_ARA_SDK_DIR to point at a "
            "Celemony ARA SDK checkout")
    endif()
    if(NOT EXISTS "${PULP_ARA_SDK_DIR}/ARA_API/ARAInterface.h")
        message(FATAL_ERROR
            "PULP_ARA_SDK_DIR='${PULP_ARA_SDK_DIR}' does not look like an "
            "ARA SDK — ARA_API/ARAInterface.h not found")
    endif()
    target_compile_definitions(pulp-format-core PUBLIC PULP_HAS_ARA=1)
    target_include_directories(pulp-format-core PUBLIC
        $<BUILD_INTERFACE:${PULP_ARA_SDK_DIR}>
    )
    message(STATUS "Pulp: ARA SDK enabled (${PULP_ARA_SDK_DIR})")
endif()
