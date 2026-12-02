# Pulp example projects
# Each example exercises a framework path or integration surface.

# Every example below is added through pulp_example_subdirectory(), which in a
# tree with the UI from Vellum (PULP_UI_FROM_VELLUM_IN_TREE) adds only the
# examples docs/status/examples-manifest.json classes audio-only and names the
# rest in one warning (vellum_mode.cmake).
include("${CMAKE_CURRENT_SOURCE_DIR}/vellum_mode.cmake")

if(TARGET pulp-rmlui-native-metal)
    add_subdirectory(${PROJECT_SOURCE_DIR}/integrations/rmlui-native/examples/rmlui-metal-demo
                     ${CMAKE_CURRENT_BINARY_DIR}/rmlui-metal-demo)
endif()

# A designated initializer whose fields are out of declaration order is a hard
# ERROR under GCC (ISO C++), but Clang only WARNS and builds on. So a reordered
# `.field` init in an example can compile clean on a macOS/Clang dev box and then
# break a Linux release build. The path-filtered example-validation workflow now
# builds the example target aggregate on Linux and macOS before release.
#
# Promote the diagnostic to an error under Clang so it fails here, early and on
# every compiler, exactly as GCC already does. Scoped to the example targets in
# this directory tree ONLY — deliberately NOT on the public pulp_add_plugin()
# helper, so a downstream plugin author's build contract is unchanged.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")  # matches AppleClang + Clang; GCC errors by default
    add_compile_options($<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-Werror=reorder-init-list>)
endif()

# Local-only dev: chainer-synth lives in this dir gitignored when present,
# used for AU v3 / GPU editor validation. Not shipped on main.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/chainer-synth/CMakeLists.txt")
    pulp_example_subdirectory(chainer-synth)
endif()

# PulpGain: minimal gain effect plugin
pulp_example_subdirectory(pulp-gain)
pulp_example_subdirectory(midi-learn-demo)
pulp_example_subdirectory(design-panel-plugin)
pulp_example_subdirectory(design-panel-instrument)
pulp_example_subdirectory(design-panel-midi-effect)
pulp_example_subdirectory(eq-curve-demo)

# PulpRustGain — a Rust DSP core packaged as a CLAP plugin (native-components
# capstone). Opt-in: needs a Rust toolchain and the Cargo staticlib lane.
if(PULP_BUILD_NATIVE_COMPONENT_RUST_TESTS AND NOT WIN32)
    pulp_example_subdirectory(rust-gain)
endif()

# DAW bench harness — load in real DAWs to graduate host-quirk rows from
# Speculative → Validated. See docs/validation/daw-bench/.
pulp_example_subdirectory(host-bench-plugin)

# PulpTone: oscillator synth with musical typing
pulp_example_subdirectory(pulp-tone)
# Minimal provider-neutral CV vertical slice (optional OSC/native provider).
pulp_example_subdirectory(cv-control)

# PulpEffect: filter with parameters and state
pulp_example_subdirectory(pulp-effect)

# Two shipped plug-ins in one process must register DISTINCT macOS view ObjC
# classes: _pulp_apply_view_mac_objc_suffix() (tools/cmake/PulpUtils.cmake)
# suffixes every class name per binary. Only loading two real bundles proves
# it, which is why the probe lives with the examples: it dlopens PulpGain and
# PulpEffect together and requires each class to exist under both suffixes and
# never under its bare name. PulpGain is a lite editor (no GPU view classes),
# so the GPU classes are checked on a second pair of full-stack plug-ins.
if(APPLE AND PULP_HAS_CLAP AND TARGET PulpGain_CLAP AND TARGET PulpEffect_CLAP)
    add_executable(pulp-mac-objc-coload-probe
        ${CMAKE_SOURCE_DIR}/test/mac_objc_coload_probe.cpp)
    target_link_libraries(pulp-mac-objc-coload-probe PRIVATE
        ${CMAKE_DL_LIBS} "-framework Foundation")
    add_dependencies(pulp-mac-objc-coload-probe PulpGain_CLAP PulpEffect_CLAP)
    set(_pulp_coload_classes
        PulpView PulpWindowDelegate PulpAppDelegate PulpMenuCommandTarget
        PulpPluginView PulpAccessibilityElement PulpWindowAccessibilityElement
        PulpAccessibilityHostLifetime PulpTextAccessibilityElement)
    add_test(NAME mac-objc-coload-PulpGain-PulpEffect
        COMMAND pulp-mac-objc-coload-probe
            $<TARGET_FILE:PulpGain_CLAP> PulpGain_CLAP
            $<TARGET_FILE:PulpEffect_CLAP> PulpEffect_CLAP
            ${_pulp_coload_classes})
    set_tests_properties(mac-objc-coload-PulpGain-PulpEffect PROPERTIES
        LABELS "clap;objc"
        TIMEOUT 60)
endif()
if(TARGET pulp::host AND NOT TARGET sample-region-allpass-core)
    pulp_example_subdirectory(sample-region-allpass)
endif()
# Agent tool kit synth: vendor operations need the full macOS Standalone adapter.
# The test tree adds this directory first, so the guard names a target the
# example really creates (pulp_add_plugin makes AgentToolkitSynth_Core, never a
# bare AgentToolkitSynth); a guard on the bare name was always false and the
# second add_subdirectory re-created every target.
if(APPLE AND PULP_ENABLE_GPU AND NOT IOS AND NOT PULP_IOS AND
   TARGET pulp::inspect-agent-toolkit AND NOT TARGET AgentToolkitSynth_Core)
    pulp_example_subdirectory(agent-toolkit-synth)
endif()
# Pulp Delay: stereo character delay with tempo and in-loop tone controls
pulp_example_subdirectory(pulp-delay)
# Combined-bundle demo: ONE binary per format exposing TWO plugins via
# pulp_add_plugin_bundle() (multi-plugin packaging surface).
pulp_example_subdirectory(combined-bundle-demo)
# Bitches Brew (Silent Way-inspired control-voltage plug-in suite) lives in its
# own repo and consumes Pulp as an SDK:
# https://github.com/danielraffel/pulp-bitches-brew
pulp_example_subdirectory(super-convolver)
# GPU fault-continuity test plug-in for the REAPER gpu-fault smoke (WP-h1).
# Test-only: it can fire GPU faults on request, so it is never built by default.
option(PULP_GPU_AUDIO_FAULT_HOOKS "Build GPU-audio fault-injection test hooks and plug-ins" OFF)
if(PULP_GPU_AUDIO_FAULT_HOOKS)
    pulp_example_subdirectory(gpu-fault-continuity)
endif()
pulp_example_subdirectory(spectral-lab)
# The GPU view classes, on two full-stack plug-ins (see the co-load probe above).
if(APPLE AND PULP_HAS_CLAP AND PULP_HAS_SKIA AND TARGET pulp-mac-objc-coload-probe
   AND TARGET SpectralLab_CLAP)
    add_dependencies(pulp-mac-objc-coload-probe SpectralLab_CLAP)
    add_test(NAME mac-objc-coload-PulpEffect-SpectralLab-gpu
        COMMAND pulp-mac-objc-coload-probe
            $<TARGET_FILE:PulpEffect_CLAP> PulpEffect_CLAP
            $<TARGET_FILE:SpectralLab_CLAP> SpectralLab_CLAP
            PulpMetalView PulpGpuPluginView PulpMetalSurfaceView)
    set_tests_properties(mac-objc-coload-PulpEffect-SpectralLab-gpu PROPERTIES
        LABELS "clap;objc"
        TIMEOUT 60)
endif()
# GPU NAM (Neural Amp Modeler player) lives in its own repo and consumes Pulp as
# an SDK: https://github.com/danielraffel/pulp-gpu-nam
# Bendr (pitch / formant / freeze effect) likewise lives in its own repo:
# https://github.com/danielraffel/pulp-bendr

# PulpCompressor: sidechain compressor validating multi-bus
pulp_example_subdirectory(pulp-compressor)

# Hot-Reload Demo: a reloadable shell plugin whose DSP lives in a separate
# .dylib that hot-swaps live in a DAW (the Phase 1b DAW-integration example).
pulp_example_subdirectory(hot-reload-demo)
# Hot-Reload Synth: the INSTRUMENT (aumu) variant — hot-swap the synth oscillator
# live while holding notes (M2 UI+DSP demo companion).
pulp_example_subdirectory(hot-reload-synth)

# Hot-Reload Morph: one reload swaps BOTH the DSP and the editor (sine/blue
# "WARM" <-> square/red "HARSH") — the create_view-forwarding showcase.
pulp_example_subdirectory(hot-reload-morph)

# UI Preview and Ink & Signal examples exercise the rendering pipeline and
# design-system imports. These depend on the design-import authoring cluster,
# so they are skipped in stripped (PULP_ENABLE_DESIGN_IMPORT=OFF) builds.
if(PULP_ENABLE_DESIGN_IMPORT)
    pulp_example_subdirectory(ui-preview)
    pulp_example_subdirectory(widget-gallery)
    pulp_example_subdirectory(ink-signal-sampler)
    pulp_example_subdirectory(component-shots)
    pulp_example_subdirectory(ink-signal-showcase)
    pulp_example_subdirectory(mtk-demo)
endif()

# PulpDrums: generative drum sequencer MIDI effect
pulp_example_subdirectory(PulpDrums)

# StepSequencer: synth-class step sequencer (UI <-> channel <-> Processor proof)
pulp_example_subdirectory(StepSequencer)

# TimelinePluginProof: DocumentSession <-> editor host <-> plugin-state proof
pulp_example_subdirectory(timeline-plugin-proof)

# Phase-1 Creative Timeline Engine proofs. These are desktop/headless adapters
# over pulp::host, which is intentionally unavailable in the iOS build.
if(NOT IOS)
    pulp_example_subdirectory(timeline-phase1)
endif()

# Phase-3 non-linear proofs: the clip-launching session and the full DAW-style
# project. Unlike timeline-phase1 these are engine-only (no pulp::host), so they
# build everywhere the document model does.
pulp_example_subdirectory(timeline-session)

# Host-slaved embedded timeline sequence. This is a real format plugin over
# pulp::sequence (no pulp::host dependency) and is the REAPER loop/seek proof
# target for the Creative Timeline Engine.
pulp_example_subdirectory(PulpSequence)

# PulpSynth: macro oscillator with DSP library
pulp_example_subdirectory(PulpSynth)

# MPE demo: MPE-aware sine synth validating the per-note expression path
pulp_example_subdirectory(mpe-synth)

# Multi-out demo: 8-voice instrument, one stereo output bus per voice
# (1 main + 7 aux). Exercises the AU v2 aumu multi-output-element path.
pulp_example_subdirectory(pulp-multi-out)

# MIDI-effect demo: transposes notes, no audio path. Exercises the AU v2 aumi
# (MIDI-processor) path and the CLAP note-effect path.
pulp_example_subdirectory(pulp-transpose)

# PulpSampler: sample-buffer sampler with MIDI + ADSR
pulp_example_subdirectory(PulpSampler)
pulp_example_subdirectory(virtual-list-sample-manager)

# OfflineStretch dev harness: stretchcli (file in -> render -> file out, --analyze)
pulp_example_subdirectory(offline-stretch)

# PulpTempoSampler — tempo-matching sampler built on the offline stretch engine
pulp_example_subdirectory(PulpTempoSampler)

# PulpPluck: Karplus-Strong synth reused by the WAM web demo
pulp_example_subdirectory(pulp-pluck)

# FAUST DSL examples: offline codegen to Processor
pulp_example_subdirectory(faust-gain)
pulp_example_subdirectory(faust-filter)
pulp_example_subdirectory(faust-tremolo)

# Dense AudioRate ProcessorNode: a public, headless example of a native
# Processor consuming a per-sample parameter lane produced by the graph.
pulp_example_subdirectory(audio-rate-processor-node)
pulp_example_subdirectory(graph-control-event-probe)

# ViewBridge demo: custom create_view() + secondary-view attach
pulp_example_subdirectory(view-bridge-demo)

# Touch gesture recognizer proof: arbiter-first pan, pinch, and nested scroll.
pulp_example_subdirectory(gesture-touch-demo)

# Live Audio Inspector harness: run_with_editor plus steady output tone.
if(NOT IOS)
    pulp_example_subdirectory(audio-inspector-demo)
endif()

# Experimental native import preview: generated C++ view tree, no scripted UI.
if(PULP_ENABLE_DESIGN_IMPORT AND APPLE AND NOT PULP_IOS AND EXISTS "${CMAKE_SOURCE_DIR}/planning/artifacts/native-ui/nv0/reports/generated/chainer-phase-f-hybrid.cpp")
    pulp_example_subdirectory(native-ui-phase-f-preview)
endif()

# GPU Validation Demo: Modulation Matrix with animated cables
pulp_example_subdirectory(gpu-demo)

# SDF Text Demo: Resolution-independent text with bloom post-effect
pulp_example_subdirectory(sdf-text-demo)

# Plugin hosting validation: loads a real CLAP plugin.
# iOS App Store policy disallows dlopen of arbitrary third-party plugins,
# so `pulp::host` is intentionally omitted from iOS builds (root
# CMakeLists.txt gates `add_subdirectory(core/host)` with NOT IOS).
# Mirror that gate here so iOS Simulator / device configures don't
# fail Generate on a missing `pulp::host` target.
if(NOT IOS)
    pulp_example_subdirectory(plugin-host-demo)
endif()

# AI Style Designer: JS-defined design tool with hot reload (design-import only)
if(PULP_ENABLE_DESIGN_IMPORT AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/design-tool/CMakeLists.txt)
    pulp_example_subdirectory(design-tool)
endif()

# Design-import standalone: imports a figma-plugin .pulp.zip natively
# (sprite-knob hoist) and renders it in a GPU window — launchable demo. The
# default fixture is a private dev-only test design (not shipped).
if(PULP_ENABLE_DESIGN_IMPORT)
    pulp_example_subdirectory(design-import-standalone)
endif()

# TextEditor keyboard input test
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/text-input-test/CMakeLists.txt)
    pulp_example_subdirectory(text-input-test)
endif()

# Simple floating WebView palette proof
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/webview-palette/CMakeLists.txt)
    pulp_example_subdirectory(webview-palette)
endif()

# Plugin-editor WebView proof (macOS hosts only)
if(APPLE AND NOT PULP_IOS AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/webview-plugin/CMakeLists.txt)
    pulp_example_subdirectory(webview-plugin)
endif()

# Optional Monaco WebView proof (requires prebundled Monaco assets)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/webview-monaco/CMakeLists.txt)
    pulp_example_subdirectory(webview-monaco)
endif()

# Three.js native GPU demo (requires GPU + three.js)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/threejs-native-demo/CMakeLists.txt)
    pulp_example_subdirectory(threejs-native-demo)
endif()

# Advanced SDF vs MSDF text: console atlas dumper for side-by-side quality comparison
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/sdf-vs-msdf-demo/CMakeLists.txt)
    pulp_example_subdirectory(sdf-vs-msdf-demo)
endif()

# SDF effects showcase (outline, glow, shadow, bevel)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/sdf-effects-demo/CMakeLists.txt)
    pulp_example_subdirectory(sdf-effects-demo)
endif()

# Streams feature demo (unified Stream / AsyncStream / HttpStream)
pulp_example_subdirectory(stream-demo)

# trace-demo: offline DSP tracing show-off (the "load meter said 40%, the trace
# said WHY" reveal). Perfetto-only, so gated on the dev-only PULP_TRACING option.
if(PULP_TRACING)
    pulp_example_subdirectory(trace-demo)
    pulp_example_subdirectory(trace-plugin-chain)
endif()

# iOS AUv3 examples — gated on CMAKE_SYSTEM_NAME=iOS
if(IOS)
    pulp_example_subdirectory(ios-auv3-synth)
    # Minimal 2D GPU AUv3 proof.
    pulp_example_subdirectory(ios-auv3-gpu-smoke)
    # Chainer-style JS-UI shape (title + Knob + Meter) rendered through
    # the same iPad GPU path, with the AUv3 editor
    # mounted inside the SwiftUI HostApp via UIViewControllerRepresentable.
    pulp_example_subdirectory(ios-auv3-chainer)
    # Three.js rotating-cube AUv3 demo. Uses the iOS GPU editor path
    # (GpuSurface attach, three.iife.js bundler, presentable swapchain
    # flag, queue.submit marker) to paint a real three.webgpu.js scene
    # inside the editor pane.
    pulp_example_subdirectory(ios-auv3-jsc-threejs)
endif()

# ARA pitch tracker example
if(NOT ANDROID AND NOT IOS)
    pulp_example_subdirectory(ara-pitch-tracker)
endif()

# Moonbase licensing: optional copy-protection reference. Builds a loadable
# plugin (CLAP + Standalone always; VST3/AU when their SDKs are present) with an
# interactive activation editor, plus tests and a headless screenshot tool. Off
# by default (fetches the third-party Moonbase SDK and needs OpenSSL at configure
# time). Enable with -DPULP_BUILD_MOONBASE_EXAMPLE=ON. See
# docs/guides/copyright-protection.md.
option(PULP_BUILD_MOONBASE_EXAMPLE
       "Build the optional Moonbase licensing example" OFF)
if(PULP_BUILD_MOONBASE_EXAMPLE)
    pulp_example_subdirectory(moonbase-activation)
endif()

# Forge Modular — Eurorack modules and patches for VCV Rack, plus the app and
# plugins that generate them. Opt-in: needs -DPULP_ENABLE_RACK=ON and a
# developer-supplied Rack SDK, which is GPLv3 and never vendored here.
if(PULP_HAS_RACK)
    pulp_example_subdirectory(forge-modular)
endif()

# A named aggregate lets CI compile every example-owned artifact without also
# building the unrelated core-test tree or custom install/utility targets.
include("${PULP_ROOT_DIR}/tools/cmake/PulpCollectTargets.cmake")
pulp_collect_targets_recursive(
    pulp_example_targets
    "${CMAKE_CURRENT_SOURCE_DIR}"
    TYPES EXECUTABLE STATIC_LIBRARY SHARED_LIBRARY MODULE_LIBRARY OBJECT_LIBRARY
)
if(APPLE)
    # AUv3 container assembly is a custom target rather than a library/executable.
    # Preserve the complete example bundle while excluding unrelated utility
    # targets that the root default build used to pull into this CI lane.
    pulp_collect_targets_recursive(
        pulp_example_utility_targets
        "${CMAKE_CURRENT_SOURCE_DIR}"
        TYPES UTILITY
    )
    list(FILTER pulp_example_utility_targets INCLUDE REGEX "_AUv3Host_Embed$")
    list(APPEND pulp_example_targets ${pulp_example_utility_targets})
endif()
add_custom_target(pulp-examples-all)
if(pulp_example_targets)
    add_dependencies(pulp-examples-all ${pulp_example_targets})
endif()

pulp_examples_report_vellum_mode()
pulp_examples_check_selection()
