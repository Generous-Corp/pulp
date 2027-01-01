cmake_minimum_required(VERSION 3.24)
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpMacOsArch.cmake)  # macOS arch knob (PULP_MACOS_ARCH) — before PulpMinOs/project

# Pin the macOS deployment target from tools/deps/min_os.json BEFORE project(),
# so Pulp's binaries target the max minimum of the prebuilt libs they link
# (Skia/Dawn always; V8 only under PULP_JS_ENGINE=v8) instead of drifting with
# the build machine's SDK. No-op when a toolchain/user already set it.
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpMinOs.cmake)

project(Pulp
    VERSION 1.338.0
    DESCRIPTION "Cross-platform audio plugin and application framework"
    HOMEPAGE_URL "https://github.com/Generous-Corp/pulp"
    LANGUAGES CXX C
)
if(WIN32)
    _pulp_min_os_pin_windows()
endif()
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpCheckoutLocation.cmake)  # refuse /tmp checkouts before any build work

# Pulp's own source-tree root. Use this — NOT CMAKE_SOURCE_DIR — when referencing
# Pulp's own files (tools/cmake helpers, external SDKs, bundled fonts, git dir).
# CMAKE_SOURCE_DIR is the *top-level* project's dir, which is Pulp only when Pulp
# is the top-level build; when Pulp is consumed via add_subdirectory() (e.g. a
# plugin repo vendoring Pulp as a submodule) CMAKE_SOURCE_DIR is the CONSUMER's
# root and those paths don't exist. PULP_ROOT_DIR always resolves to this file's
# directory in both cases. (The find_package(Pulp) path instead keys off
# CMAKE_CURRENT_LIST_DIR in the installed helpers.)
set(PULP_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}" CACHE INTERNAL "Pulp source tree root")
# Report host tools that differ from tools/toolchain/manifest.toml, and in the
# pinned environment make find_package(Python3) take the pinned interpreter.
# Runs before anything looks for Python.
include("${PULP_ROOT_DIR}/tools/cmake/PulpToolchainCheck.cmake")

# ── Default build type, link pool, link maps ─────────────────────────────
# All three must run before any target is declared.
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpDefaultBuildType.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpLinkPool.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpLinkMaps.cmake)

# ── C++20 Standard ──────────────────────────────────────────────────────────
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(APPLE)
    include(CheckLanguage)
    check_language(OBJCXX)
    if(CMAKE_OBJCXX_COMPILER)
        enable_language(OBJCXX)
        set(CMAKE_OBJCXX_STANDARD 20)
        set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
    endif()
endif()

include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpFloatingPointContraction.cmake)

# Required on Linux: static libraries linked into shared objects (.clap, .so) need PIC
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# ── Platform Detection ──────────────────────────────────────────────────────
# Note: ANDROID must be checked before UNIX because Android is also UNIX.
if(APPLE)
    if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
        set(PULP_IOS TRUE)
        set(PULP_PLATFORM "ios")
    else()
        set(PULP_MACOS TRUE)
        set(PULP_PLATFORM "mac")
    endif()
    set(PULP_APPLE TRUE)
elseif(WIN32)
    set(PULP_WINDOWS TRUE)
    set(PULP_PLATFORM "win")
elseif(ANDROID)
    set(PULP_ANDROID TRUE)
    set(PULP_PLATFORM "android")
elseif(UNIX)
    set(PULP_LINUX TRUE)
    set(PULP_PLATFORM "linux")
endif()

include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpAndroidOptions.cmake)

# ARM64EC is a mixed-ABI target: every translation unit, including C-only
# FetchContent dependencies such as Brotli and miniz, must be compiled with
# the EC code-generation switch. Relying on the C++ flags alone leaves those
# archives as native ARM64 and produces unresolved EC thunk symbols when a
# plugin links them. ARM64X is deliberately excluded: it is a mixed image
# format whose native ARM64 translation units must retain their own ABI.
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpWindowsArm64Ec.cmake)
pulp_windows_apply_arm64ec_flags()

message(STATUS "Pulp ${PROJECT_VERSION} — platform: ${PULP_PLATFORM}")

# ── Build profile ───────────────────────────────────────────────────────────
# PULP_PROFILE=release seeds the enforced security options OFF before they are
# declared; pulp_profile_validate() below refuses a disagreeing configure once
# every governed option() has run. Release and SDK sites pass only the profile.
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpProfiles.cmake)

# ── Options ─────────────────────────────────────────────────────────────────
# Tests default OFF on iOS and Android: both mobile targets ship plugins or
# apps, not a CTest harness, and many tests depend on desktop-only libraries
# (pulp::host, the CLI binary, plugin scanners) that we deliberately skip on
# mobile. Forcing tests OFF on iOS also prevents downstream example
# CMakeLists from invoking `catch_discover_tests` when the Catch2 include
# was never loaded for that target.
if(CMAKE_SYSTEM_NAME STREQUAL "iOS" OR ANDROID)
    option(PULP_BUILD_TESTS "Build unit tests" OFF)
else()
    option(PULP_BUILD_TESTS "Build unit tests" ON)
endif()
# Environment-backed test seams are opt-in and disabled for Release builds.
# Product code should use PULP_TEST_ENV() so a shipping binary cannot be
# influenced by an inherited test environment.
if(CMAKE_BUILD_TYPE MATCHES "^[Rr]elease$")
    set(_pulp_test_seams_default OFF)
else()
    set(_pulp_test_seams_default ${PULP_BUILD_TESTS})
endif()
option(PULP_ENABLE_TEST_SEAMS
       "Compile product test-environment seams (disabled by default for Release)"
       ${_pulp_test_seams_default})
if(PULP_ENABLE_TEST_SEAMS)
    add_compile_definitions(PULP_ENABLE_TEST_SEAMS=1)
else()
    add_compile_definitions(PULP_ENABLE_TEST_SEAMS=0)
endif()
# Opt-in CLAP extensions "pulp.editor-automation/1" and "/2": let a test host
# capture a built plug-in's open editor as PNG (/1) and observe and drive it
# (/2). Off by default; with it off the CLAP forwarders are not compiled into
# the plug-in and get_extension() answers null for both ids. A Vellum editor's
# own observation and input code links either way and is unreachable from a
# host without the forwarders. The option is sticky in CMakeCache.txt, so
# `pulp ship` refuses to sign for distribution, package, notarize or share a
# binary that carries either id. A consumer of an installed SDK sets the same
# variable in its own configure.
option(PULP_EDITOR_AUTOMATION_EXTENSION
       "Expose the test-automation CLAP extensions pulp.editor-automation/1 and /2 from CLAP plug-ins (never ship)"
       OFF)
# Deterministic RT operation counters (pulp/signal/rt_work_counter.hpp) back
# the per-callback transition-cost gate. The definition is directory-wide so
# every translation unit of one build agrees on the inline counter hooks; it
# follows PULP_BUILD_TESTS so release/SDK builds (tests OFF) carry none.
option(PULP_RT_WORK_COUNTERS
       "Count FFT and transcendental calls for RT transition-cost gates"
       ${PULP_BUILD_TESTS})
if(PULP_RT_WORK_COUNTERS)
    add_compile_definitions(PULP_RT_WORK_COUNTERS=1)
endif()
option(PULP_BUILD_EXAMPLES "Build example projects" ON)
option(PULP_ENABLE_DEVICE_PACKAGE "Build the offline hardware device-package SDK leaf" ON)
option(PULP_CHANGED_SURFACE_INVENTORY_TARGET
       "Validate the exact filtered CTest inventory for Shipyard's declared shadow-selection target"
       OFF)
option(PULP_ENABLE_GPU "Enable GPU rendering (Dawn/Skia)" ON)
if(PULP_ANDROID_UI_OFF)
    set(PULP_ENABLE_GPU OFF CACHE BOOL "Enable GPU rendering (Dawn/Skia)" FORCE)
    message(STATUS "Pulp: Android UI-off build disables Pulp GPU rendering")
endif()
# PULP_UI / PULP_VELLUM: find or fetch the Vellum SDK when a Vellum option asks
# for it, before any of those options is read.
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpVellumResolve.cmake)
pulp_resolve_vellum()
# Serve pulp::view, canvas, render, design-import, view-audio and view-tooling
# from an installed Vellum SDK instead of building Pulp's own UI directories
# (integrations/pulp-vellum/cmake/PulpVellumUiInTree.cmake). Off by default;
# while off it changes nothing. It needs the Vellum integration packages.
option(PULP_UI_FROM_VELLUM_IN_TREE
    "Serve Pulp's UI target names from an installed Vellum SDK and leave Pulp's own UI directories out"
    OFF)
if(PULP_UI_FROM_VELLUM_IN_TREE)
    if(NOT PULP_ENABLE_PULP_VELLUM OR NOT PULP_ENABLE_PULP_VELLUM_AUDIO)
        message(FATAL_ERROR
            "PULP_UI_FROM_VELLUM_IN_TREE needs PULP_ENABLE_PULP_VELLUM=ON and "
            "PULP_ENABLE_PULP_VELLUM_AUDIO=ON, the packages behind pulp::view-tooling "
            "and pulp::view-audio")
    endif()
    # core/view/audio (pulp::view-graph-editor) is left out with core/view, so
    # the SignalGraph node editor in this mode is pulp::vellum-graph.
    if(NOT PULP_ENABLE_PULP_VELLUM_GRAPH)
        message(FATAL_ERROR
            "PULP_UI_FROM_VELLUM_IN_TREE needs PULP_ENABLE_PULP_VELLUM_GRAPH=ON: "
            "the node editor comes from the Vellum graph package, Pulp's own "
            "pulp::view-graph-editor is left out with core/view")
    endif()
    # The inspector overlay (pulp-inspect, GPU builds) links the package that holds its
    # component tree walker. The option defaults ON in this mode, but a cache
    # left by an earlier configure, or an explicit OFF, would otherwise surface
    # as a missing-target error at generate time.
    if(PULP_ENABLE_GPU AND NOT ANDROID AND NOT IOS
            AND DEFINED PULP_ENABLE_PULP_VELLUM_COMPONENTS
            AND NOT PULP_ENABLE_PULP_VELLUM_COMPONENTS)
        message(FATAL_ERROR
            "PULP_UI_FROM_VELLUM_IN_TREE with the GPU on needs "
            "PULP_ENABLE_PULP_VELLUM_COMPONENTS=ON: pulp-inspect links "
            "the retained-components package for its view tree walker. Remove the OFF "
            "from the configure or from the build directory's cache.")
    endif()
    include("${CMAKE_CURRENT_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumUiInTree.cmake")
endif()
# Pulp's own UI directories are added through this, so the option above can leave
# them out. A macro, so each directory's parent scope stays the top level.
macro(_pulp_add_ui_subdirectory _pulp_ui_dir)
    set(_pulp_skip_ui_dir FALSE)
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        pulp_vellum_in_tree_skips(${_pulp_ui_dir} _pulp_skip_ui_dir)
    endif()
    if(NOT _pulp_skip_ui_dir)
        add_subdirectory(${_pulp_ui_dir})
    endif()
endmacro()
option(PULP_GPU_AUDIO_WGPU_NATIVE_DIAGNOSTIC
       "Build the private staged wgpu-native architecture diagnostic" OFF)
if(PULP_GPU_AUDIO_WGPU_NATIVE_DIAGNOSTIC AND
   (NOT PULP_BUILD_TESTS OR NOT PULP_ENABLE_GPU))
    message(FATAL_ERROR
        "The staged wgpu-native diagnostic requires PULP_BUILD_TESTS=ON and PULP_ENABLE_GPU=ON")
endif()
option(PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF
       "Require GPU-audio library and probes to use the manifest-pinned Skia/Dawn generation"
       OFF)
if(PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF AND NOT PULP_ENABLE_GPU)
    message(FATAL_ERROR
        "PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF requires PULP_ENABLE_GPU=ON")
endif()
if(PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF AND NOT PULP_MACOS)
    message(FATAL_ERROR
        "PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF requires a thin Apple-Silicon macOS target")
endif()
option(PULP_ENABLE_THREEJS_RUNTIME
       "Stage the pinned Three.js WebGPU runtime for installed-SDK consumers"
       ${PULP_ENABLE_GPU})
option(PULP_ENABLE_PROJECT_PACKAGE
       "Build and export the durable project-package subsystem and dependent C++ timeline authoring tools"
       ON)
option(PULP_ENABLE_AUTHORING_CAPSULE
       "Build and export the portable authoring-capsule substrate"
       ON)
option(PULP_ENABLE_SCENE3D "Enable opt-in native no-JS 3D scene/glTF renderer spikes" OFF)
# Opt-in lane for the native-component Rust contract proof: builds a Cargo
# `staticlib` reference core (with an RT-checking global allocator) and links
# the test/test_rust_dsp_ffi.cpp round-trip + RT-safety self-test. OFF by
# default so default builds NEVER require a Rust toolchain (cargo/rustc). The
# C ABI surface itself (core/native-components) always builds without Rust.
option(PULP_BUILD_NATIVE_COMPONENT_RUST_TESTS
       "Build the opt-in Rust staticlib reference core + FFI/RT-safety tests \
        (requires a Rust toolchain). OFF by default; no Rust for default builds."
       OFF)
# SDK-release safety net. When ON, configure FAILS if PULP_ENABLE_GPU
# is set but Skia binaries weren't located. The release
# workflow flips this ON so an SDK tarball can never ship with the GPU
# code path silently #ifdef'd out. Local developer builds leave it OFF
# (the default) so a no-Skia incremental rebuild still configures and
# transparently falls back to the CG path.
option(PULP_REQUIRE_GPU_FOR_SDK
       "Fail configure if PULP_ENABLE_GPU=ON but Skia was not found. \
        Set ON in .github/workflows/release-cli.yml to prevent silently \
        shipping CG-only SDKs."
       OFF)
# Source-checkout safety net. `pulp build` enables this after provisioning the
# checkout's pinned shared dependencies. It prevents a cold first configure
# from silently disabling plug-in formats when the shared-cache symlinks have
# not been created yet. Direct CMake consumers remain opt-in; as with any CMake
# option, direct CMake consumers can explicitly select a reduced checkout with
# `-DPULP_REQUIRE_CHECKOUT_DEPENDENCIES=OFF`; `pulp build` always enables the
# safety gate for source checkouts.
option(PULP_REQUIRE_CHECKOUT_DEPENDENCIES
       "Fail configure when source-checkout VST3 or platform AudioUnit SDK dependencies are missing."
       OFF)
# Tier-0 Intel canary. When ON, a sub-second static lint runs at configure
# time and FAILS the configure on any of five cross-arch (x86_64) portability
# regressions (raw NEON outside a guard, ARM-gated SIMD with no x86 fallback,
# hardcoded darwin-arm64/aarch64 asset strings, CMAKE_SYSTEM_PROCESSOR driving
# an Apple target-arch decision, hardcoded CMAKE_OSX_ARCHITECTURES=arm64).
# Default OFF so external cloners who never ship Intel pay nothing; pulp opts
# in via the `PULP_INTEL_CANARY` repo variable in CI (mirrors the
# PULP_REQUIRE_GPU_FOR_SDK "set ON in CI" convention above). This is a canary,
# not a substitute for the Tier-2 nightly Intel build — see
# docs/guides/intel-support.md for the honest catch/miss list.
option(PULP_INTEL_CANARY
       "Cross-arch (Intel) portability lint at configure time. Default OFF; \
        pulp sets it ON via a repo variable. See docs/guides/intel-support.md."
       OFF)
if(PULP_INTEL_CANARY)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(NOT Python3_Interpreter_FOUND)
        find_program(Python3_EXECUTABLE NAMES python3 python)
    endif()
    if(NOT Python3_EXECUTABLE)
        message(FATAL_ERROR
            "PULP_INTEL_CANARY=ON but no python3 interpreter was found to run "
            "tools/scripts/intel_canary_lint.py.")
    endif()
    execute_process(
        COMMAND "${Python3_EXECUTABLE}"
                "${PULP_ROOT_DIR}/tools/scripts/intel_canary_lint.py"
                --mode=tree --root "${PULP_ROOT_DIR}"
        RESULT_VARIABLE _pulp_intel_canary_rc
        OUTPUT_VARIABLE _pulp_intel_canary_out
        ERROR_VARIABLE _pulp_intel_canary_err)
    if(NOT _pulp_intel_canary_rc EQUAL 0)
        message(FATAL_ERROR
            "PULP_INTEL_CANARY: cross-arch portability lint failed:\n"
            "${_pulp_intel_canary_out}${_pulp_intel_canary_err}")
    endif()
    message(STATUS "Pulp: Intel canary lint clean.")
endif()
option(PULP_TEXT_SHAPING "Enable SkParagraph text shaping (HarfBuzz/ICU via Skia). Default: ON when GPU enabled." ON)
option(PULP_SYSTEM_ICU "Use the host ICU C++ API for canvas line/word breaking (OFF keeps SDK archives distro-portable)." OFF)
# Lottie / Bodymovin JSON animation playback via the bundled skottie module.
# Opt-in (default OFF): builds that don't use it link nothing extra and the
# LottieView/LottieAnimation symbols compile to no-ops. Auto-disabled at
# configure time if the active Skia build ships no skottie module headers.
option(PULP_LOTTIE "Enable Lottie animation playback via the bundled skottie module. Default: OFF." OFF)
# Design-import authoring subsystem (importers, codegen, lock-to-source,
# JSX-lock, runtime design-import). Default ON for dev/examples; release/ship
# builds set OFF to strip the authoring cluster from shipped plugins (smaller
# binary + attack surface). The runtime W3C token pair (importDesignTokens /
# exportDesignTokens) stays compiled regardless (see core/view/src/w3c_tokens.cpp).
# When OFF, WidgetBridge::install_runtime_import_handlers() becomes a no-op.
option(PULP_ENABLE_DESIGN_IMPORT "Compile the design-import authoring subsystem. Default ON; the checkout SDK (pulp sdk install) turns it OFF; PULP_PROFILE records but does not enforce it." ON)
# Plugin packaging model — the centralized single-vs-bundle default.
# `single` (the default) = one plugin per binary via pulp_add_plugin. `bundle`
# = one binary hosting N plugins via pulp_add_plugin_bundle (Expert Sleepers
# Silent Way style). This is an opinionated default: a project opts into
# bundling in ONE place rather than per-macro. It records intent and is surfaced
# in `pulp status`; the actual choice is which CMake helper a target calls, so
# both models stay fully supported regardless. See
# docs/reference/opinionated-defaults.md and docs/guides/plugin-bundles.md.
set(PULP_PLUGIN_PACKAGING "single" CACHE STRING
    "Default plugin packaging model: 'single' (one plugin per binary) or 'bundle' (N plugins per binary).")
set_property(CACHE PULP_PLUGIN_PACKAGING PROPERTY STRINGS single bundle)
if(NOT PULP_PLUGIN_PACKAGING STREQUAL "single" AND NOT PULP_PLUGIN_PACKAGING STREQUAL "bundle")
    message(FATAL_ERROR "PULP_PLUGIN_PACKAGING must be 'single' or 'bundle', got '${PULP_PLUGIN_PACKAGING}'.")
endif()

option(PULP_ENABLE_SWIFT
       "Reserved compatibility toggle; currently no effect. SwiftPM and target helpers enable Swift where needed."
       OFF)
if(PULP_ENABLE_SWIFT)
    message(WARNING
        "PULP_ENABLE_SWIFT is reserved and currently has no effect. "
        "Swift support is built through apple/Package.swift and target "
        "helpers such as pulp_add_ios_host_app(), which enable Swift when "
        "Swift sources are present.")
endif()
# Optional development-inspector SDK components. This controls build presence
# only: protocol/client/runtime libraries and the desktop visual overlay are
# available when ON, while every network endpoint still defaults to runtime
# profile `off`. Ordinary plugin targets never link these components.
option(PULP_ENABLE_INSPECTOR
       "Build optional development-inspector SDK components"
       ON)
# RT output-boundary audio probe in the standalone host — the data source for
# the dev Audio Inspector window. Default ON for dev/examples; release /
# standalone-ship builds configure -DPULP_ENABLE_AUDIO_PROBES=OFF. The probe's
# analyze_output() is RT-safe (no alloc/lock/FFT); plugin formats never link
# the standalone tap. NOTE: it gates MEMBER declarations in the public
# standalone.hpp, so core/format defines it PUBLIC (consistent for every
# includer) — a PRIVATE def would give the library and its consumers a
# different sizeof(StandaloneApp) (ODR).
option(PULP_ENABLE_AUDIO_PROBES "Wire the RT output-boundary probe into the standalone host (dev/examples ON, release-ship OFF)" ON)
option(PULP_ENABLE_AAX "Enable optional AAX support with a developer-supplied SDK" OFF)
option(PULP_ENABLE_RACK "Enable optional VCV Rack module support with a developer-supplied SDK" OFF)
set(PULP_RACK_SDK_DIR "" CACHE PATH "Path to a developer-supplied VCV Rack SDK (kept outside the source tree)")
option(PULP_ENABLE_ABLETON_LINK "Enable optional desktop Ableton Link support with a developer-supplied SDK" OFF)
option(PULP_ENABLE_ARA "Enable optional ARA 2.x support with a developer-supplied Celemony SDK" OFF)
option(PULP_ENABLE_MTS_ESP "Enable optional ODDSound MTS-ESP microtuning client integration" OFF)
option(PULP_ENABLE_SCALA_TUNING "Enable optional Scala .scl/.kbm microtuning support via Surge Synth Team tuning-library" OFF)
option(PULP_FETCHCONTENT_UPDATES_DISCONNECTED "Avoid implicit FetchContent updates during configure" ON)
option(PULP_USE_SHARED_FETCHCONTENT_SOURCES "Prefer machine-local shared source caches for FetchContent dependencies" ON)
option(PULP_BENCHMARK "Enable zero-copy benchmark perf counters. Tooling-only; OFF by default so production builds see zero overhead." OFF)
if(PULP_BENCHMARK)
    add_compile_definitions(PULP_BENCHMARK GPU_BENCHMARK)
endif()
# Opt-in suite that drives real third-party plugin binaries
# (Surge XT / Vital / OB-Xd / Dexed) through the host stack. OFF by default
# so the public CI matrix never depends on third-party download mirrors;
# developers and dedicated lanes flip it on with
#   cmake -DPULP_REAL_PLUGIN_TESTS=ON ...
# and populate the fixture cache with tools/scripts/fetch_real_plugins.py.
option(PULP_REAL_PLUGIN_TESTS "Build the opt-in real-plugin integration suite (item 4.2)" OFF)
set(PULP_SHARED_FETCHCONTENT_SOURCE_DIR "" CACHE PATH "Machine-local shared source cache root for FetchContent dependencies")
set(PULP_AAX_SDK_DIR "" CACHE PATH "Path to a developer-supplied AAX SDK kept outside the Pulp source tree")
set(PULP_ABLETON_LINK_SDK_DIR "" CACHE PATH "Path to a developer-supplied desktop Ableton/link SDK kept outside the Pulp source tree")
set(PULP_ARA_SDK_DIR "" CACHE PATH "Path to a developer-supplied Celemony ARA SDK. Enables ARA 2.x when PULP_ENABLE_ARA=ON.")

# ── Compiler Warnings ──────────────────────────────────────────────────────
# Gate to C/C++/Obj-C(++) compile languages only. Swift's driver rejects
# clang-style `-Wall` / `-Wextra` / `-Wpedantic` (iOS HostApp + any future
# Swift target would otherwise fail with "Driver threw unknown argument:
# '-Wall' without emitting errors"). The `$<COMPILE_LANGUAGE:...>` genex
# scopes warnings to languages that actually understand them.
if(MSVC)
    # clang-cl follows the MSVC command-line contract but, unlike cl.exe,
    # rejects native try/catch unless exception semantics are enabled
    # explicitly. Pulp's native libraries deliberately contain exception
    # boundaries, so make that default consistent for both compilers. Targets
    # that intentionally ship without an exception runtime add `/EHs-c-`
    # target-locally after this directory option and remain exception-free.
    add_compile_options(
        "$<$<COMPILE_LANGUAGE:CXX,OBJCXX>:/EHsc>"
        # Read sources, and store string literals, as UTF-8. Otherwise MSVC uses
        # the machine's code page, and "\u2014" is not the text Pulp expects.
        "$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:/utf-8>"
        "$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:/W4>"
        "$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:/wd4100>")
else()
    add_compile_options(
        "$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:-Wall>"
        "$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:-Wextra>"
        "$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:-Wpedantic>"
        "$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:-Wno-unused-parameter>")

    # Two designated-initializer diagnostics promoted to ERRORS, because the
    # class of defect they catch is one GCC rejects outright while clang only
    # warns — and Pulp's REQUIRED gate is macOS/clang.
    #
    # This is not hypothetical. A duplicate `.custom_latency_for` designator in
    # `signal_graph.cpp` reached main: clang emitted BOTH of these warnings on
    # the required gate and nobody reads a green job's log, while the Linux job
    # (the only GCC lane, and advisory) failed and was merged past. The defect
    # was detected twice, displayed twice, and shipped anyway.
    #
    # Promoting them costs nothing — clang already emits them by default, so
    # this cannot fail on anything that was not already a real defect — and it
    # moves the catch onto the gate that actually blocks, at compile time,
    # instead of relying on someone reading a warning or on an advisory lane's
    # verdict being honoured.
    #
    # clang-only: GCC spells the override diagnostic `-Woverride-init` and
    # rejects duplicate designators as a hard error regardless, so it needs no
    # help here.
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        add_compile_options(
            "$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:-Werror=reorder-init-list>"
            "$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:-Werror=initializer-overrides>")
    endif()
endif()

# ── Windows runtime library ────────────────────────────────────────────────
# Statically link the MSVC runtime so redistributed Pulp binaries don't
# require the user to have the matching Visual C++ Redistributable
# installed. Without this, the default is the dynamic /MD runtime and
# end users see "vcruntime140.dll not found" when launching the plugin.
#
# `MultiThreaded` selects /MT (release) or /MTd (debug) via the
# generator expression — these are the static-link variants. CMake
# 3.15+ honors this via CMP0091 (set automatically by our minimum
# version 3.24).
if(MSVC AND NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY
        "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        CACHE STRING "MSVC runtime library variant (static)")
endif()

if(WIN32)
    add_compile_definitions(NOMINMAX= WIN32_LEAN_AND_MEAN)
endif()

# ── Build acceleration (optional) ──────────────────────────────────────────
# Use ccache when available. Must be included BEFORE the first target
# is declared so the CMAKE_<LANG>_COMPILER_LAUNCHER setting applies.
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/Ccache.cmake)

# ── Instrumentation (optional) ─────────────────────────────────────────────
# Sanitizers via PULP_SANITIZER=address|thread|undefined|memory|realtime
# Coverage via PULP_ENABLE_COVERAGE=ON (Clang only, mutually exclusive
# with PULP_SANITIZER).
# Coverage-guided fuzz targets via PULP_ENABLE_FUZZING=ON. Off by default
# because -fsanitize=fuzzer needs a compiler runtime Apple's clang does not
# ship; the properties those targets check are also driven by deterministic
# replays in the normal test suite, which need no special toolchain.
option(PULP_ENABLE_FUZZING "Build libFuzzer targets (requires a libFuzzer runtime)" OFF)
# The -fsanitize list every libFuzzer target compiles and links with. The CI
# lane keeps ASan on; a host whose ASan runtime cannot start (Homebrew LLVM on
# a macOS release its compiler-rt predates deadlocks in AsanInitFromRtl before
# main) can still build and run the targets with "fuzzer" alone.
set(PULP_FUZZ_SANITIZERS "fuzzer,address" CACHE STRING
    "Comma-separated -fsanitize= list for libFuzzer targets")
# A compiler that ships no libFuzzer driver runtime (Apple clang) can still
# build the lane: it accepts -fsanitize=fuzzer-no-link, which emits the
# coverage counters, and the libFuzzer main comes from a static archive
# built by another LLVM of the same major version, such as Homebrew's
# llvm@<N>/lib/clang/<N>/lib/darwin/libclang_rt.fuzzer_osx.a. Name it here and
# every fuzz target links it instead of asking the driver for one.
set(PULP_FUZZ_RUNTIME_ARCHIVE "" CACHE FILEPATH
    "libFuzzer static archive to link when the compiler provides no -fsanitize=fuzzer runtime")
if(PULP_ENABLE_FUZZING)
    # The libraries a fuzz target reaches carry the same instrumentation as the
    # target itself. libFuzzer only learns about branches that were compiled
    # with its coverage counters and ASan only checks accesses in code it
    # instrumented, so an entry file instrumented alone leaves every decoder,
    # parser and dependency behind it invisible: a run then reports coverage of
    # the entry point and nothing else. "fuzzer" becomes "fuzzer-no-link"
    # tree-wide (counters without a second main); the target adds the driver.
    set(PULP_FUZZ_LIBRARY_SANITIZERS "")
    string(REPLACE "," ";" _pulp_fuzz_sanitizer_list "${PULP_FUZZ_SANITIZERS}")
    foreach(_sanitizer IN LISTS _pulp_fuzz_sanitizer_list)
        if(_sanitizer STREQUAL "fuzzer")
            set(_sanitizer "fuzzer-no-link")
        endif()
        list(APPEND PULP_FUZZ_LIBRARY_SANITIZERS "${_sanitizer}")
    endforeach()
    list(JOIN PULP_FUZZ_LIBRARY_SANITIZERS "," _pulp_fuzz_library_sanitizers)
    add_compile_options(-fsanitize=${_pulp_fuzz_library_sanitizers} -fno-omit-frame-pointer)
    add_link_options(-fsanitize=${_pulp_fuzz_library_sanitizers})
    unset(_pulp_fuzz_library_sanitizers)
    unset(_pulp_fuzz_sanitizer_list)
endif()
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/Sanitizers.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpInstrumentation.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpAAX.cmake)
pulp_configure_aax_sdk()
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpRack.cmake)
pulp_configure_rack_sdk()
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpAbletonLink.cmake)
pulp_configure_ableton_link_sdk()

# ── Third-Party Dependencies ────────────────────────────────────────────────
# Shared dependency setup lives in tools/cmake/PulpDependencies.cmake.
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpDependencies.cmake)
# After PulpDependencies: the runtime-staging entry point DELEGATES the wgpu
# copy to the upstream FetchContent package's target_copy_webgpu_binaries(),
# so that function has to exist first.
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpRuntimeStaging.cmake)

# ── Android NDK Support ───────────────────────────────────────────────────
if(ANDROID)
    include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpAndroid.cmake)
endif()

# ── Tracing (Perfetto, dev-only, OFF by default) ────────────────────────────
# Defines the pulp::tracing INTERFACE target consumed by core/runtime. When
# PULP_TRACING=OFF (default/shipping) it adds nothing; ON fetches + builds the
# pinned Perfetto amalgamation. Must precede the core subsystems that link it.
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpTracing.cmake)

# ── Core Subsystems ─────────────────────────────────────────────────────────
# Order matters: dependencies first
# This option must exist before core/format is configured: pulp-format's
# ViewBridge conditionally closes over pulp-view-script. Declaring it only in
# core/view (which is added later) made a clean configure silently omit that
# static-library dependency even though the eventual cached value was ON.
option(PULP_ENABLE_JS
    "Build the JS scripting + web-compat layer (pulp::view-script)" ON)
# The shell exec/execAsync JS bridge hands a scripted UI a /bin/sh. It is a
# developer-only affordance, so it follows PULP_BUILD_TESTS: release and SDK
# builds (tests OFF) compile the registrar out of pulp-view-script entirely, and
# those lanes also pass OFF explicitly. core/view/cmake/PulpViewJsEngines.cmake
# turns the option into the PULP_BRIDGE_EXEC_ENABLED compile definition;
# widget_bridge.cpp refuses to build without it, so a missing define fails loudly.
option(PULP_DEV_BRIDGE_EXEC
    "Compile the developer-only shell exec/execAsync JS bridge into pulp-view-script"
    ${PULP_BUILD_TESTS})
# Development-only paths: a dev checkout (tests on) compiles in the on-disk
# UI_SCRIPT path so a hot-reloading editor reads the file being edited; a
# tests-off or SDK build carries only the embedded script bytes. An installed-SDK
# consumer gets the same option from PulpUiAssets.cmake (default OFF; the CLI's
# configure turns it on, and `pulp ship` configures a shippable sibling with it
# off). The release profile module (tools/cmake/PulpProfiles.cmake) owns this
# option: PULP_PROFILE=release seeds it OFF and refuses a cache or -D that
# says ON, so it must stay declared above pulp_profile_validate().
option(PULP_DEV_BUILD
    "Compile development-only paths (on-disk ui.js override) in" ${PULP_BUILD_TESTS})

# Every option PULP_PROFILE governs is declared above this line.
pulp_profile_validate()
add_subdirectory(core/platform)
add_subdirectory(core/simd)
add_subdirectory(core/runtime)
add_subdirectory(core/music)
add_subdirectory(core/timebase)
add_subdirectory(core/timeline)
if(PULP_ENABLE_PROJECT_PACKAGE)
    add_subdirectory(core/project_package)
else()
    message(STATUS
        "Pulp: project-package disabled; atomic Timeline authoring targets and "
        "the corresponding pulp-cpp/pulp-mcp commands will not be built")
endif()
add_subdirectory(core/timeline_agent_view)
add_subdirectory(core/timeline_editor)
add_subdirectory(core/playback)
add_subdirectory(core/events)
add_subdirectory(core/sample_bank_manifest)
add_subdirectory(core/content)
if(PULP_ENABLE_DEVICE_PACKAGE)
    add_subdirectory(core/device)
endif()
add_subdirectory(core/state)
add_subdirectory(core/audio)
if(PULP_ENABLE_AUTHORING_CAPSULE)
    add_subdirectory(core/authoring_capsule)
endif()
add_subdirectory(core/interchange)
add_subdirectory(core/dawproject)
add_subdirectory(core/smf)
add_subdirectory(core/midi)
add_subdirectory(core/signal)
add_subdirectory(core/dataplane)
add_subdirectory(core/graph)
add_subdirectory(core/format)
add_subdirectory(core/sequence)
if(NOT PULP_ANDROID_UI_OFF)
    _pulp_add_ui_subdirectory(core/canvas)
endif()
if(PULP_ENABLE_SCENE3D)
    add_subdirectory(core/scene)
endif()
# Render must come before view so pulp-view can link pulp-render via if(TARGET)
if(PULP_ENABLE_GPU AND NOT PULP_ANDROID_UI_OFF)
    # The shared GPU device layer the render and GPU-audio device targets
    # forward to on macOS (sets PULP_HAS_GPU_RUNTIME).
    include(tools/cmake/PulpGpuRuntime.cmake)
    add_subdirectory(core/render)
endif()
# After core/render so the GPU convolver node can link pulp::gpu-device when GPU is
# enabled. The transport itself is GPU-agnostic and builds regardless.
add_subdirectory(core/gpu_audio)
# The view-free editor bridge comes before core/view, whose tooling layer links it.
add_subdirectory(core/editor_bridge)
if(NOT PULP_ANDROID_UI_OFF)
    _pulp_add_ui_subdirectory(core/view)
endif()
# The Windows, Linux and iOS UI hosts, kept as porting reference until each
# platform's Vellum host lands. The package adds their sources to the
# core/view targets, so core/view names none of them. It returns at once when
# pulp-view-core is not defined, which is the case when core/view is skipped.
add_subdirectory(integrations/legacy-platform-hosts)
# The lite editor stack's replacement objects (see PulpLiteEditorObjects.cmake).
# Apple only: the lite TextShaper measures through CoreText.
# Off in PULP_UI_FROM_VELLUM_IN_TREE by design: the objects replace members of
# Pulp's own canvas and view archives, which that mode does not build.
if(APPLE AND NOT IOS AND PULP_HAS_SKIA AND NOT PULP_UI_FROM_VELLUM_IN_TREE
        AND TARGET pulp-canvas AND TARGET pulp-view-core)
    include("${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpLiteEditorObjects.cmake")
    _pulp_add_lite_editor_objects(pulp-canvas-lite-objects HOME pulp-canvas
        SOURCES core/canvas/src/text_shaper.cpp core/canvas/src/font_resolver.cpp)
    _pulp_add_lite_editor_objects(pulp-view-lite-objects HOME pulp-view-core
        SOURCES core/view/src/canvas_widget.cpp core/view/src/asset_manager.cpp)
endif()
# The arranger rung sits above both the editor kernel and the view stack, so it
# is added after core/view rather than beside core/timeline_editor.
if(NOT PULP_ANDROID_UI_OFF)
    _pulp_add_ui_subdirectory(core/timeline_view)
endif()
add_subdirectory(core/osc)
add_subdirectory(core/native-components)
# pulp-host is a plugin HOST library — iOS App Store policy disallows dlopen
# of arbitrary third-party plugins, so iOS builds don't ship hosting at all.
# Skipping the subdirectory also dodges a libc++ availability error on the
# iPhoneSimulator SDK: `scanner_clap.cpp` calls `runtime::log_warn(...)`,
# which `std::format`-instantiates over arithmetic types — including
# `long double to_chars`, marked unavailable on iOS. Keep host support out of
# iOS until the AUv3 validation path has an iOS-safe scanner/link strategy.
if(NOT IOS)
    add_subdirectory(core/host)
endif()
add_subdirectory(core/dsl)

# Optional integration packages (integrations/CMakeLists.txt). Core never links
# them.
add_subdirectory(integrations)
if(PULP_UI_FROM_VELLUM_IN_TREE)
    pulp_vellum_in_tree_define_ui_targets()
endif()

# Wire Android-specific sources into subsystem targets (must come after add_subdirectory)
if(ANDROID)
    pulp_wire_android_sources()
endif()

# StandaloneApp's sources split in two. The core (audio and MIDI devices,
# transport, the editor-host contract window) needs no Pulp view layer; the view
# layer (the create_view() editor window and its Settings chrome, the musical
# typing keyboard, the Audio Inspector, in-app updates) does.
set(_pulp_standalone_core_sources
    core/format/src/standalone.cpp
    core/format/src/standalone_control_host.cpp
    core/format/src/null_audio_device.cpp
    core/format/src/standalone_audio_midi_settings.cpp
    core/format/src/standalone_settings_model.cpp
    core/format/src/standalone_updater.cpp
    core/format/src/test_signal.cpp)
set(_pulp_standalone_view_sources
    core/format/src/standalone_view_layer.cpp
    core/format/src/standalone_musical_typing.cpp
    core/format/src/standalone_updater_menu.cpp
    core/format/src/settings_panel.cpp)
# Synthetic key delivery for the test harness needs AppKit, so the macOS
# backend is Obj-C++; every other platform links the unsupported stub.
if(APPLE AND NOT IOS)
    list(APPEND _pulp_standalone_core_sources
        core/format/src/standalone_key_driver_mac.mm
        core/format/src/standalone_settings_window_mac.mm
        core/format/src/standalone_contract_editor_mac.mm
        core/format/src/standalone_persistence_mac.mm
        core/format/src/standalone_updater_mac.mm)
else()
    list(APPEND _pulp_standalone_core_sources
        core/format/src/standalone_key_driver_stub.cpp
        core/format/src/standalone_settings_window_stub.cpp
        core/format/src/standalone_contract_editor_stub.cpp
        core/format/src/standalone_persistence_stub.cpp
        core/format/src/standalone_updater_stub.cpp)
endif()
set(_pulp_standalone_sources ${_pulp_standalone_core_sources} ${_pulp_standalone_view_sources})
add_library(pulp-standalone STATIC ${_pulp_standalone_sources})
add_library(pulp::standalone ALIAS pulp-standalone)
if(PULP_ANDROID_UI_OFF)
    set_property(TARGET pulp-standalone PROPERTY EXCLUDE_FROM_ALL TRUE)
endif()
# The native standalone links pulp::view-native, which a Vellum-backed tree does
# not define (PulpVellumUiInTree.cmake).
if(NOT PULP_UI_FROM_VELLUM_IN_TREE)
    add_library(pulp-standalone-native STATIC ${_pulp_standalone_sources})
    add_library(pulp::standalone-native ALIAS pulp-standalone-native)
endif()
# The standalone of a UI package plug-in (pulp_add_plugin(... UI <package>)):
# the core alone, with no Pulp view, canvas or render code, so Dawn reaches the
# app only through its UI package. Its sources read no view, canvas or render
# header either, so it compiles with none of their include roots.
add_library(pulp-standalone-contract STATIC
    ${_pulp_standalone_core_sources} core/format/src/standalone_view_layer_none.cpp)
add_library(pulp::standalone-contract ALIAS pulp-standalone-contract)
target_include_directories(pulp-standalone-contract PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/core/format/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(pulp-standalone-contract PUBLIC pulp::format-core)
target_compile_definitions(pulp-standalone-contract PRIVATE PULP_ENABLE_INSPECTOR=0)
if(APPLE AND NOT IOS)
    # The updater reads the app's own code signature (standalone_updater_mac.mm).
    target_link_libraries(pulp-standalone-contract PUBLIC "-framework AppKit" "-framework Security")
endif()
function(_pulp_configure_standalone_target target view_target)
    target_include_directories(${target} PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/core/format/include>
        $<INSTALL_INTERFACE:include>)
    target_link_libraries(${target} PUBLIC
        pulp::format ${view_target}
        $<BUILD_INTERFACE:yogacore> $<INSTALL_INTERFACE:Pulp::yogacore>
        $<BUILD_INTERFACE:SDL3::SDL3-static> $<INSTALL_INTERFACE:Pulp::sdl3-static>)
    target_compile_definitions(${target} PRIVATE PULP_ENABLE_INSPECTOR=0)
    if(APPLE AND NOT IOS)
        # standalone_updater_mac.mm reads the app's own code signature (Team ID)
        # to decide whether Sparkle's scheduled checks start at launch.
        target_link_libraries(${target} PUBLIC "-framework Security")
    endif()
endfunction()
if(NOT PULP_ANDROID_UI_OFF)
    _pulp_configure_standalone_target(pulp-standalone pulp::view)
endif()
if(NOT PULP_UI_FROM_VELLUM_IN_TREE AND NOT PULP_ANDROID_UI_OFF)
    _pulp_configure_standalone_target(pulp-standalone-native pulp::view-native)
endif()

# Native standalone consumers select the deliberately narrow view-native
# umbrella. On Skia desktop targets that umbrella contains the renderer and
# platform layer, but the native HWND/X11 PluginViewHost factory lives in
# view-tooling. A native standalone calls PluginViewHost::create() directly;
# without this edge the factory translation unit is absent from the final
# static link and WindowHost::create() fails at runtime with no window.
# Keep this closure on the native standalone target so native plugin targets
# retain their existing link floor while every future native standalone gets
# the platform host it needs.
if((WIN32 OR (UNIX AND NOT APPLE AND NOT ANDROID)) AND PULP_HAS_SKIA
        AND NOT PULP_UI_FROM_VELLUM_IN_TREE)
    target_link_libraries(pulp-standalone-native PUBLIC pulp::view-tooling)
    get_target_property(_native_standalone_links
        pulp-standalone-native INTERFACE_LINK_LIBRARIES)
    if(NOT "${_native_standalone_links}" MATCHES "pulp::view-tooling")
        message(FATAL_ERROR
            "pulp-standalone-native must expose pulp::view-tooling on Skia desktop targets: ${_native_standalone_links}")
    endif()
endif()

# The GPU-health contracts are CPU-only and back Inspector's typed read
# executor, so define the model before the optional Inspector runtime on every
# supported SDK configuration. Native probes remain desktop-tooling-only.
add_subdirectory(tools/cli/gpu_health)

# The control manifest and protocol registry are CPU-only audit data and remain
# available even when live Inspector support is disabled. inspect/CMakeLists.txt
# returns after that foundation in production-stripped configurations.
if(NOT PULP_ANDROID_UI_OFF)
    add_subdirectory(inspect)
endif()

unset(_pulp_standalone_sources)
add_subdirectory(ship)
# tools/audio (offline Audio Doctor CLI) is a dev tool — only when top-level.
# tools/timeline publishes through core/project_package, so the target does not
# exist in a package-stripped build. It also links pulp::host to render a bounce
# through the graph binding, and hosting is not built on iOS (see core/host
# above), so the tool follows its own consumers — tools/cli, tools/mcp, and the
# test suite are all NOT IOS — rather than becoming a consumerless target that
# fails the iPhoneSimulator configure on a missing pulp::host.
# Header-only launch guard every host probe links (tools/probe-guard).
add_subdirectory(tools/probe-guard)
if(PROJECT_IS_TOP_LEVEL AND NOT IOS)
    add_subdirectory(tools/audio)
    add_subdirectory(tools/bench)
    # The RT allocation probe for SDK consumers' tests (Pulp::rt-allocation-probe).
    add_subdirectory(tools/testing/rt_allocation_probe)
    # Test-only texture-upload recorder (HARN-5); never linked into a shipped target.
    add_subdirectory(tools/testing/texture_upload_recorder)
    if(NOT PULP_ANDROID_UI_OFF AND NOT IOS)
        add_subdirectory(tools/design-ab)
    endif()
    # Offline driver that asks a built LV2 module to describe itself into its
    # bundle. Host-side, so it is useless when the modules it would run are
    # built for another machine.
    if(NOT CMAKE_CROSSCOMPILING AND NOT IOS AND NOT ANDROID)
        add_subdirectory(tools/lv2-ttlgen)
    endif()
    if(PULP_ENABLE_PROJECT_PACKAGE AND NOT IOS)
        add_subdirectory(tools/timeline)
    endif()
endif()

# Top-level exports also use configurations where the test suite is disabled.
# Preserve the desktop test receipt for consumers that enable Pulp's tests.
if(PROJECT_IS_TOP_LEVEL OR (PULP_BUILD_TESTS AND NOT ANDROID AND NOT IOS))
    # Keep the file-api query in the build tree for subsequent configures.
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/.cmake/api/v1/query")
    file(WRITE "${CMAKE_BINARY_DIR}/.cmake/api/v1/query/codemodel-v2" "")
    # The file API omits custom target properties. Export the public header
    # manifest as one target, source directory and header list per line.
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_d3_units.json" _pulp_vellum_units)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_d3_units.json")
    string(JSON _pulp_vellum_unit_count LENGTH "${_pulp_vellum_units}" units)
    math(EXPR _pulp_vellum_unit_last "${_pulp_vellum_unit_count} - 1")
    set(_pulp_vellum_header_lines "")
    set(_pulp_vellum_header_targets "")
    foreach(_unit_index RANGE ${_pulp_vellum_unit_last})
        # Alias and carried-by units describe the graph but do not own CMake
        # targets. Only walk a declared target array when one is present.
        string(JSON _targets_type ERROR_VARIABLE _targets_error TYPE
            "${_pulp_vellum_units}" units ${_unit_index} targets)
        if(_targets_error STREQUAL "NOTFOUND" AND _targets_type STREQUAL "ARRAY")
            string(JSON _target_count LENGTH "${_pulp_vellum_units}" units ${_unit_index} targets)
            math(EXPR _target_last "${_target_count} - 1")
            foreach(_target_index RANGE ${_target_last})
                string(JSON _target GET "${_pulp_vellum_units}" units ${_unit_index} targets ${_target_index})
                if(TARGET ${_target} AND NOT _target IN_LIST _pulp_vellum_header_targets)
                    list(APPEND _pulp_vellum_header_targets ${_target})
                    string(APPEND _pulp_vellum_header_lines
                        "${_target}\t$<TARGET_PROPERTY:${_target},SOURCE_DIR>\t$<TARGET_PROPERTY:${_target},PULP_UNIT_HEADERS>\n")
                endif()
            endforeach()
        endif()
    endforeach()
    file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/vellum-unit-headers.txt"
        CONTENT "${_pulp_vellum_header_lines}")
endif()

# ── Testing ─────────────────────────────────────────────────────────────────
# The test suite requires a desktop POSIX shell,
# linkable hosting libraries (pulp::host scans VST3/CLAP plugins on disk),
# and a CTest harness that doesn't run inside a sandboxed iOS .app. Mobile
# CI runs the test suite on macOS / Linux runners and the iPhoneSimulator
# configure smoke separately.
if(PULP_BUILD_TESTS AND NOT ANDROID AND NOT IOS)
    # The design-import test cluster (~40 targets) links the authoring symbols
    # gated by PULP_ENABLE_DESIGN_IMPORT, and they are interleaved with other
    # view tests. Rather than risk silently un-gating via a stray link, require
    # the option ON to build the test suite. A stripped/shipped build uses
    # PULP_BUILD_TESTS=OFF (and PULP_BUILD_EXAMPLES=OFF); run the full suite with
    # the default PULP_ENABLE_DESIGN_IMPORT=ON.
    if(NOT PULP_ENABLE_DESIGN_IMPORT)
        message(FATAL_ERROR
            "PULP_BUILD_TESTS=ON requires PULP_ENABLE_DESIGN_IMPORT=ON. "
            "For a stripped build set -DPULP_PROFILE=release (tools/cmake/PulpProfiles.cmake).")
    endif()
    enable_testing()
    # Tests keep their windows off the user's screen.
    set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpTestOffscreen.cmake")
    # No test's temporary repository starts background git maintenance.
    set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpTestGitMaintenance.cmake")
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    # The D3 manifest describes the GPU-backed Vellum extraction graph. Keep
    # its positive graph receipt/gate on GPU-enabled configurations: the
    # sanitizer and other CPU-only lanes intentionally omit those targets, so
    # reporting them as missing would turn an out-of-scope graph into a false
    # failure. The policy and negative controls below remain enabled for every
    # desktop test configuration.
    # The gate and the Pulp-kept check grade the extraction of Pulp's own UI
    # targets into Vellum. The in-tree Vellum UI mode builds none of them, so it
    # retires both (PulpVellumUiInTreeTests.cmake).
    set(_pulp_closure_retired FALSE)
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        pulp_vellum_in_tree_test_retired(pulp.vellum-closure-gate _pulp_closure_retired)
        pulp_vellum_in_tree_test_retired(pulp.vellum-view-core-pulp-kept _pulp_closure_retired)
    endif()
    # Retired on its own: each name's verdict is its own, so one entry being
    # listed (or not) never decides another's registration.
    set(_pulp_closure_export_units_retired FALSE)
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        pulp_vellum_in_tree_test_retired(pulp.vellum-closure-export-units
            _pulp_closure_export_units_retired)
    endif()
    if(PULP_ENABLE_GPU)
        add_test(NAME pulp.vellum-closure-boundary
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_closure.py"
                manifest
                --source-root "${CMAKE_CURRENT_SOURCE_DIR}"
                --build-dir "${CMAKE_BINARY_DIR}"
                --unit-manifest "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_d3_units.json"
                --output "${CMAKE_BINARY_DIR}/vellum-closure.json")
        # The boundary test writes vellum-closure.json. The gate and the
        # Pulp-kept check grade that file, so they require it as a fixture:
        # DEPENDS only orders tests, and a filtered run would grade whatever
        # manifest an earlier configure left behind.
        set_tests_properties(pulp.vellum-closure-boundary PROPERTIES
            FIXTURES_SETUP pulp-vellum-closure-manifest
            LABELS "pr"
            RESOURCE_LOCK pulp_python_heavy_selftests)
        if(NOT _pulp_closure_retired)
            add_test(NAME pulp.vellum-closure-gate
                COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_closure.py"
                    gate
                    --manifest "${CMAKE_BINARY_DIR}/vellum-closure.json"
                    --allowlist "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_closure_allowlist.json"
                    --generate
                    --source-root "${CMAKE_CURRENT_SOURCE_DIR}"
                    --build-dir "${CMAKE_BINARY_DIR}"
                    --unit-manifest "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_d3_units.json")
            set_tests_properties(pulp.vellum-closure-gate PROPERTIES
                FIXTURES_REQUIRED pulp-vellum-closure-manifest
                LABELS "pr")
            add_test(NAME pulp.vellum-view-core-pulp-kept
                COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_view_core_pulp_kept_check.py"
                    --manifest "${CMAKE_BINARY_DIR}/vellum-closure.json"
                    --unit-manifest "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_d3_units.json"
                    --source-root "${CMAKE_CURRENT_SOURCE_DIR}")
            set_tests_properties(pulp.vellum-view-core-pulp-kept PROPERTIES
                FIXTURES_REQUIRED pulp-vellum-closure-manifest
                LABELS "pr")
        endif()
        # The units exported so far, and render, hold no forbidden mirror
        # edge in any file, comments included; export refuses one.
        add_test(NAME pulp.vellum-closure-export-mentions
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_closure.py"
                mentions
                --source-root "${CMAKE_CURRENT_SOURCE_DIR}"
                --build-dir "${CMAKE_BINARY_DIR}"
                --unit-manifest "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_d3_units.json"
                --unit foundation --unit gpu-device-api --unit canvas --unit render-2d --unit render-3d --unit state-core --unit design-import)
        set_tests_properties(pulp.vellum-closure-export-mentions PROPERTIES
            DEPENDS pulp.vellum-closure-boundary
            LABELS "pr")
        if(NOT _pulp_closure_export_units_retired)
            # The units the first export carries, checked exactly as export checks
            # them: provenance, configure, generated-input digests, Skia link
            # inputs, owned files, mirrored links and Pulp-owned mentions.
            add_test(NAME pulp.vellum-closure-export-units
                COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_closure.py"
                    export-check
                    --source-root "${CMAKE_CURRENT_SOURCE_DIR}"
                    --build-dir "${CMAKE_BINARY_DIR}"
                    --unit-manifest "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_d3_units.json"
                    --unit foundation --unit gpu-device-api --unit canvas --unit render-2d --unit state-core)
            set_tests_properties(pulp.vellum-closure-export-units PROPERTIES
                DEPENDS pulp.vellum-closure-boundary
                LABELS "pr")
        endif()
    else()
        # Register the gate as an explicit skip so a CPU-only configuration
        # reports it as not run rather than dropping it silently.
        message(STATUS "pulp.vellum-closure-boundary/gate: skipped, PULP_ENABLE_GPU is OFF")
        add_test(NAME pulp.vellum-closure-boundary
            COMMAND "${Python3_EXECUTABLE}" -c
                "import sys; print('SKIP: Vellum closure boundary needs PULP_ENABLE_GPU=ON'); sys.exit(77)")
        set_tests_properties(pulp.vellum-closure-boundary PROPERTIES
            SKIP_RETURN_CODE 77
            LABELS "pr")
        if(NOT _pulp_closure_retired)
            add_test(NAME pulp.vellum-closure-gate
                COMMAND "${Python3_EXECUTABLE}" -c
                    "import sys; print('SKIP: Vellum closure gate needs PULP_ENABLE_GPU=ON'); sys.exit(77)")
            set_tests_properties(pulp.vellum-closure-gate PROPERTIES
                SKIP_RETURN_CODE 77
                LABELS "pr")
            add_test(NAME pulp.vellum-view-core-pulp-kept
                COMMAND "${Python3_EXECUTABLE}" -c
                    "import sys; print('SKIP: Vellum view-core Pulp-kept check needs PULP_ENABLE_GPU=ON'); sys.exit(77)")
            set_tests_properties(pulp.vellum-view-core-pulp-kept PROPERTIES
                SKIP_RETURN_CODE 77
                LABELS "pr")
        endif()
        add_test(NAME pulp.vellum-closure-export-mentions
            COMMAND "${Python3_EXECUTABLE}" -c
                "import sys; print('SKIP: Vellum export mention check needs PULP_ENABLE_GPU=ON'); sys.exit(77)")
        set_tests_properties(pulp.vellum-closure-export-mentions PROPERTIES
            SKIP_RETURN_CODE 77
            LABELS "pr")
        if(NOT _pulp_closure_export_units_retired)
            add_test(NAME pulp.vellum-closure-export-units
                COMMAND "${Python3_EXECUTABLE}" -c
                    "import sys; print('SKIP: Vellum export-unit check needs PULP_ENABLE_GPU=ON'); sys.exit(77)")
            set_tests_properties(pulp.vellum-closure-export-units PROPERTIES
                SKIP_RETURN_CODE 77
                LABELS "pr")
        endif()
    endif()
    add_test(NAME pulp.vellum-closure-gate-negative
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/confirm_failure.sh"
            --file "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_closure_gate_fixture.json"
            --break "perl -0pi -e 's/pulp::runtime/pulp::audio/'"
            --no-build
            --test "${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_closure.py gate --manifest ${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_closure_gate_fixture.json")
    set_tests_properties(pulp.vellum-closure-gate-negative PROPERTIES
        RESOURCE_LOCK pulp-source-git-index
        LABELS "pr")
    add_test(NAME pulp.vellum-closure-external-input-negative
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/confirm_failure.sh"
            --file "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_closure_external_input_fixture.json"
            --break "perl -0pi -e 's/https:\\/\\/github.com\\/danielraffel\\/choc.git/build-tree/; s/b586f33d1c9e8bee98c2b420a5b20bf525c3c7be/unresolved/'"
            --no-build
            --test "${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_closure.py gate --manifest ${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_closure_external_input_fixture.json")
    set_tests_properties(pulp.vellum-closure-external-input-negative PROPERTIES
        RESOURCE_LOCK pulp-source-git-index
        LABELS "pr")
    add_test(NAME pulp.vellum-closure-edge-negative
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/confirm_failure.sh"
            --file "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_closure_edge_fixture.json"
            --break "perl -0pi -e 's/pulp::view-audio/pulp::audio/'"
            --no-build
            --test "${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_closure.py gate --manifest ${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_closure_edge_fixture.json --allowlist ${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/vellum_closure_edge_allowlist_fixture.json")
    set_tests_properties(pulp.vellum-closure-edge-negative PROPERTIES
        RESOURCE_LOCK pulp-source-git-index
        LABELS "pr")
    add_test(NAME pulp.vellum-closure-policy-selftest
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/test_vellum_closure.py")
    set_tests_properties(pulp.vellum-closure-policy-selftest PROPERTIES
        LABELS "pr")
    include(FetchContent)
    pulp_register_fetchcontent_source(Catch2 DIR catch2 REF v3.16.1)
    FetchContent_Declare(
        Catch2
        GIT_REPOSITORY https://github.com/catchorg/Catch2.git
        GIT_TAG v3.16.1
    )
    FetchContent_MakeAvailable(Catch2)
    list(APPEND CMAKE_MODULE_PATH ${catch2_SOURCE_DIR}/extras)
    include("${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpCatch.cmake")
    set(_CATCH_DISCOVER_TESTS_SCRIPT
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpCatchAddTests.cmake"
        CACHE INTERNAL "Pulp path to CatchAddTests.cmake helper file" FORCE)
    add_subdirectory(test)
endif()

# ── CMake Module Path (for pulp_add_plugin, pulp_add_app) ──────────────────
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake")
# Runtime pins (Skia/Dawn/wgpu-native/JS engine/min-OS) recorded into the SDK
# and every bundle's pulp-build-info.json. After the dependency and JS-engine
# setup that resolves them, before the plugin helpers that embed them.
include(PulpRuntimePins)
pulp_configure_runtime_pins()
include(PulpUtils)

# One fixed, installed control host gives the production broker a usable
# broker-owned selection without accepting executable paths, arguments, or a
# working directory from clients. Ordinary plugin artifacts remain stripped;
# author opt-in links the same dedicated adapter only into their Standalone.
if(APPLE AND NOT IOS AND NOT PULP_IOS AND
   TARGET pulp-inspect-standalone-runtime)
    set(PULP_CONTROL_HOST_CODESIGN_TOOL "" CACHE FILEPATH
        "Host-side, codesign-compatible tool for signing the installed control host")
    if(CMAKE_HOST_APPLE AND NOT PULP_CONTROL_HOST_CODESIGN_TOOL)
        find_program(_pulp_control_host_codesign codesign REQUIRED)
    elseif(PULP_CONTROL_HOST_CODESIGN_TOOL)
        set(_pulp_control_host_codesign "${PULP_CONTROL_HOST_CODESIGN_TOOL}")
    endif()

    add_executable(pulp-control-standalone-host
        inspect/src/control_standalone_host_main.cpp)
    set_target_properties(pulp-control-standalone-host PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/inspect")
    # The host is headless and needs only the Standalone core. Where the UI
    # comes from Vellum in tree, pulp::standalone (whose chrome is built on
    # Pulp's own view layer) does not build, so the host links the view-free
    # core, pulp::standalone-contract.
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        set(_pulp_control_host_standalone pulp::standalone-contract)
    else()
        set(_pulp_control_host_standalone pulp::standalone)
    endif()
    target_link_libraries(pulp-control-standalone-host PRIVATE
        pulp::inspect-standalone-runtime ${_pulp_control_host_standalone})
    target_link_options(pulp-control-standalone-host PRIVATE
        "LINKER:-dead_strip_dylibs")
    set(_pulp_control_standalone_capabilities
        "dev.pulp.instance/read@1;dev.pulp.state/read@1")
    # GPU health is served by the full Standalone composition only
    # (inspect/CMakeLists.txt). The shipping scan refuses a declared capability
    # whose implementation is not linked.
    get_target_property(_pulp_control_standalone_composition
        pulp-inspect-standalone-runtime PULP_CONTROL_STANDALONE_COMPOSITION)
    if(_pulp_control_standalone_composition STREQUAL "full")
        list(APPEND _pulp_control_standalone_capabilities
            "dev.pulp.gpu/health.read@1")
    elseif(_pulp_control_standalone_composition STREQUAL "contract")
        # Session control and a parameter gesture prove the installed host's
        # controller lease and a write round trip where the UI comes from Vellum.
        list(APPEND _pulp_control_standalone_capabilities
            "dev.pulp.session/control@1" "dev.pulp.state/parameter-gesture@1")
    endif()
    _pulp_cache_control_declarations(pulp-control-standalone-host
        developer-local
        "${_pulp_control_standalone_capabilities}"
        FALSE)
    _pulp_configure_control_shipping(pulp-control-standalone-host
        "dev.pulp.control-standalone-host" "Pulp Control Standalone Host")
    _pulp_attach_control_shipping(pulp-control-standalone-host
        pulp-control-standalone-host Standalone)
    if(PULP_BUILD_TESTS AND _pulp_control_host_codesign)
        add_custom_command(TARGET pulp-control-standalone-host POST_BUILD
            COMMAND "${_pulp_control_host_codesign}" --force --sign - --options library
                    "$<TARGET_FILE:pulp-control-standalone-host>"
            COMMAND /bin/chmod 0700 "$<TARGET_FILE:pulp-control-standalone-host>"
            COMMAND /bin/chmod 0600
                    "$<TARGET_FILE:pulp-control-standalone-host>.inspector-capabilities.json"
            COMMENT "Ad-hoc signing installed Standalone control host"
            VERBATIM)
    endif()
    if(TARGET pulp-control-broker)
        add_dependencies(pulp-control-broker pulp-control-standalone-host)
    endif()
    include(${PULP_ROOT_DIR}/tools/cmake/PulpVellumRuntime.cmake)
    pulp_set_vellum_runtime_rpath(pulp-control-standalone-host "${CMAKE_INSTALL_LIBEXECDIR}/pulp")
    install(TARGETS pulp-control-standalone-host
        RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/pulp
        PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
    install(FILES
        "${PULP_pulp-control-standalone-host_INSPECTOR_MANIFEST}"
        DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/pulp
        RENAME "pulp-control-standalone-host.inspector-capabilities.json"
        PERMISSIONS OWNER_READ OWNER_WRITE)
    # CMake may rewrite install RPATHs after the build-time signature is
    # applied. Re-sign the final installed bytes so the broker can pin the
    # exact artifact it will execute; release signing may replace this ad-hoc
    # signature later as part of the normal package transaction.
    if(_pulp_control_host_codesign)
        install(CODE
            "execute_process(COMMAND \"${_pulp_control_host_codesign}\" --force --sign - --options library \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_LIBEXECDIR}/pulp/pulp-control-standalone-host\" RESULT_VARIABLE _pulp_control_host_sign_result)\nif(NOT _pulp_control_host_sign_result EQUAL 0)\n  message(FATAL_ERROR \"could not sign installed Standalone control host\")\nendif()")
    elseif(PULP_MACOS_CROSS)
        message(STATUS
            "Cross-built control host will be installed unsigned; set "
            "PULP_CONTROL_HOST_CODESIGN_TOOL to a codesign-compatible host tool "
            "when the install tree must be immediately runnable")
    endif()
    install(FILES
        "${CMAKE_BINARY_DIR}/pulp-control-shipping-manifests/pulp-control-standalone-host.Standalone.control-shipping.json"
        DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/pulp)
endif()

# Where the Standalone control runtime holds the contract composition, a
# test-only host on it installs a sequencer state channel and a prepared master
# transport, so the in-tree scenario can drive a leased sequencer edit and
# transport loop write through the broker. Built on request only, never
# installed.
if(APPLE AND NOT IOS AND NOT PULP_IOS AND
   TARGET pulp-inspect-standalone-runtime AND _pulp_control_host_codesign)
    get_target_property(_pulp_control_fixture_composition
        pulp-inspect-standalone-runtime PULP_CONTROL_STANDALONE_COMPOSITION)
    if(_pulp_control_fixture_composition STREQUAL "contract")
        add_executable(pulp-control-contract-sequencer-host EXCLUDE_FROM_ALL
            test/fixtures/control_contract_sequencer_host.cpp)
        set_target_properties(pulp-control-contract-sequencer-host PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/inspect")
        target_link_libraries(pulp-control-contract-sequencer-host PRIVATE
            pulp::inspect-standalone-runtime pulp::standalone-contract
            pulp::playback pulp::timebase)
        target_link_options(pulp-control-contract-sequencer-host PRIVATE
            "LINKER:-dead_strip_dylibs")
        _pulp_cache_control_declarations(pulp-control-contract-sequencer-host
            developer-local
            "dev.pulp.instance/read@1;dev.pulp.state/read@1;dev.pulp.session/control@1;dev.pulp.diagnostics/read@1;dev.pulp.sequencer/state.read@1;dev.pulp.sequencer/state.edit@1;dev.pulp.sequencer/transport.loop.read@1;dev.pulp.sequencer/transport.loop.write@1"
            FALSE)
        _pulp_configure_control_shipping(pulp-control-contract-sequencer-host
            "dev.pulp.control-contract-sequencer-host"
            "Pulp Control Contract Sequencer Host")
        _pulp_attach_control_shipping(pulp-control-contract-sequencer-host
            pulp-control-contract-sequencer-host Standalone)
        add_custom_command(TARGET pulp-control-contract-sequencer-host POST_BUILD
            COMMAND "${_pulp_control_host_codesign}" --force --sign - --options library
                    "$<TARGET_FILE:pulp-control-contract-sequencer-host>"
            COMMAND /bin/chmod 0700 "$<TARGET_FILE:pulp-control-contract-sequencer-host>"
            COMMAND /bin/chmod 0600
                    "$<TARGET_FILE:pulp-control-contract-sequencer-host>.inspector-capabilities.json"
            COMMENT "Ad-hoc signing contract sequencer control host"
            VERBATIM)
    endif()
    unset(_pulp_control_fixture_composition)
endif()

# Inbound link-floor check. Reads the resolved link graph, so it has to be
# included after the module targets exist and before the consumers that assert
# a bound over them (examples/, tools/).
include(PulpLinkFloor)

# Pulp's own third-party notices manifest, unioned into each plug-in bundle's
# ThirdPartyNotices files by pulp_add_plugin().
pulp_generate_sdk_notices()

# pulp::signal must reach the pulp-simd kernels without pulp-runtime, whose
# archive carries the HTTP/TLS stack. pulp-test-simd-signal-link links only
# pulp::signal, so its closure is the DSP layer's closure.
if(TARGET pulp-test-simd-signal-link)
    pulp_link_closure(pulp-test-simd-signal-link TARGETS_OUT _pulp_simd_link_targets)
    if(NOT pulp-simd IN_LIST _pulp_simd_link_targets)
        message(FATAL_ERROR "pulp::signal no longer reaches pulp-simd; DSP headers "
            "that call pulp::simd would fail to link.")
    endif()
    foreach(_pulp_simd_forbidden IN ITEMS pulp-runtime mbedcrypto mbedtls mbedx509)
        if(_pulp_simd_forbidden IN_LIST _pulp_simd_link_targets)
            message(FATAL_ERROR "pulp::signal's link closure reaches "
                "${_pulp_simd_forbidden}; the DSP layer must not acquire the runtime "
                "archive or its TLS stack.")
        endif()
    endforeach()
    unset(_pulp_simd_link_targets)
    unset(_pulp_simd_forbidden)
endif()

# This fixture exercises the public pulp_add_plugin target-selection surface,
# so configure it only after PulpUtils and PulpLinkFloor are available. The
# ordinary unit-test owners above intentionally load before those public helper
# modules.
# A fixture directory the in-tree Vellum UI mode retires (it builds a plug-in
# with Pulp's own view editor) is left out there and reported by name
# (integrations/pulp-vellum/cmake/PulpVellumUiInTreeTests.cmake).
macro(_pulp_add_test_fixture _pulp_fixture_dir)
    # test/ (which defines the helper) is not configured on every platform that
    # builds the tests, so a missing helper means nothing is retired.
    set(_pulp_fixture_retired FALSE)
    if(COMMAND pulp_test_retired_in_vellum_mode)
        pulp_test_retired_in_vellum_mode(${_pulp_fixture_dir} _pulp_fixture_retired)
    endif()
    if(NOT _pulp_fixture_retired)
        add_subdirectory(${_pulp_fixture_dir})
    endif()
endmacro()
if(PULP_BUILD_TESTS)
    _pulp_add_test_fixture(test/fixtures/bundle_name_quoting)
    _pulp_add_test_fixture(test/fixtures/render_provider_floor)
    _pulp_add_test_fixture(test/fixtures/native_ui_link_floor)
    _pulp_add_test_fixture(test/fixtures/no_editor_link_floor)
    _pulp_add_test_fixture(test/fixtures/linux_vst3_bundle)
    _pulp_add_test_fixture(test/fixtures/linux_webview_optional)
    _pulp_add_test_fixture(test/fixtures/host_probe)
    _pulp_add_test_fixture(test/fixtures/scale_probe)
    _pulp_add_test_fixture(test/fixtures/host_midi_probe)
    _pulp_add_test_fixture(test/fixtures/data_display_editor)
    _pulp_add_test_fixture(test/fixtures/editor_ui_package)
    _pulp_add_test_fixture(test/fixtures/linux_plugin_isolation)
    _pulp_add_test_fixture(test/fixtures/linux_reload_host)
    _pulp_add_test_fixture(test/fixtures/ui_script_plugin)
endif()

# The pulp-native example plug-in, built with the tests so its host proof and
# symbol census run, or on request with the examples.
if(APPLE AND TARGET pulp-native AND (PULP_BUILD_TESTS OR PULP_BUILD_EXAMPLES))
    add_subdirectory(integrations/pulp-native/examples/metal-probe)
endif()
if(TARGET pulp-rmlui-native AND PULP_BUILD_TESTS)
    add_subdirectory(integrations/rmlui-native/tests)
endif()
# Test directories the optional integration packages registered
# (integrations/CMakeLists.txt), added now that Catch2 exists.
get_property(_pulp_integration_test_dirs GLOBAL PROPERTY PULP_INTEGRATION_TEST_DIRS)
if(PULP_BUILD_TESTS)
    foreach(_dir IN LISTS _pulp_integration_test_dirs)
        get_filename_component(_package "${_dir}" DIRECTORY)
        get_filename_component(_package "${_package}" NAME)
        add_subdirectory("${_dir}" "${CMAKE_BINARY_DIR}/integrations/${_package}-tests")
    endforeach()
endif()

# ── CPU-only GPU-probe contract model (desktop tooling) ───────────────────
# MCP remains available in GPU-disabled/package-stripped configurations, so
# the probe's closed result parser must not be hidden behind the native
# CLI/GPU guard. GPU-health is defined above because Inspector also consumes it.
if(NOT ANDROID AND NOT IOS AND PROJECT_IS_TOP_LEVEL)
    add_subdirectory(tools/cli/gpu_probe)
endif()

# ── CLI Tool (desktop only) ────────────────────────────────────────────────
# The CLI already requires the desktop GPU stack for render/audio authoring
# commands. Inspector commands use the CPU-only client/authoring targets when
# the optional component exists and compile explicit unavailable stubs when it
# does not; the CLI never links the visual pulp::inspect overlay. Its optional
# Timeline authoring commands follow PULP_ENABLE_PROJECT_PACKAGE inside tools/cli.
if(NOT ANDROID AND NOT IOS AND PULP_ENABLE_GPU AND PROJECT_IS_TOP_LEVEL)
    add_subdirectory(tools/cli)
endif()

# ── Rust CLI (experimental desktop bridge) ────────────────────────────────
# Bridges `cargo build` for the experimental Rust CLI port into the
# CMake build graph. Coexists with pulp-cli (the C++ binary) — both
# install side-by-side under `${CMAKE_INSTALL_BINDIR}`.
#
# Mirror the desktop/GPU guard used for tools/cli above. The Rust binary itself
# has no link dependency on pulp::tool-timeline or project-package: delegated
# commands already degrade explicitly when the optional pulp-cpp sibling is
# absent, so a package-stripped build still keeps the unrelated native Rust CLI.
# PROJECT_IS_TOP_LEVEL: Pulp's own experimental CLI builds only when Pulp is the
# top-level project. A consumer that vendors Pulp via add_subdirectory() wants the
# libraries + pulp_add_plugin(), not Pulp's dev CLIs.
if(NOT ANDROID AND NOT IOS AND PULP_ENABLE_GPU AND PROJECT_IS_TOP_LEVEL
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/experimental/pulp-rs/CMakeLists.txt")
    add_subdirectory(experimental/pulp-rs)
endif()

# ── MCP Server (desktop only) ─────────────────────────────────────────────
# pulp-mcp keeps its package-independent tools in package-stripped builds; its
# optional Timeline registrations follow PULP_ENABLE_PROJECT_PACKAGE internally.
# Dev tools build only when Pulp is top-level (see PROJECT_IS_TOP_LEVEL).
if(NOT ANDROID AND NOT IOS AND PROJECT_IS_TOP_LEVEL)
    add_subdirectory(tools/mcp)
endif()

# Runtime reachability for the agent-facing offline abilities. The target's
# only spawned products are this configure's CLI and MCP binaries.
if(PULP_BUILD_TESTS AND TARGET pulp-cli AND TARGET pulp-mcp)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_custom_target(pulp-test-controls-reachability)
    pulp_test_spawns(pulp-test-controls-reachability pulp-cli pulp-mcp)
    add_test(NAME controls-offline-reachability
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/test/controls_runtime_reachability.py"
            --cli "$<TARGET_FILE:pulp-cli>" --mcp "$<TARGET_FILE:pulp-mcp>"
            --root "${CMAKE_SOURCE_DIR}" --build-dir "${CMAKE_BINARY_DIR}")
    set_tests_properties(controls-offline-reachability PROPERTIES
        LABELS "cli;mcp;controls" TIMEOUT 90)
endif()

# The Phase 15 aggregate exercises the real CLI and MCP binaries, so define it
# only after both tool subdirectories have had a chance to create their targets.
# CPU-only and embedded configurations intentionally omit this process-level
# test while retaining the transport-free control suites under test/. The
# in-tree Vellum UI mode builds both binaries and runs it too.
if(PULP_BUILD_TESTS AND APPLE AND NOT IOS AND NOT PULP_IOS
   AND TARGET pulp-cli AND TARGET pulp-mcp)
    add_executable(pulp-test-control-phase15-aggregate-e2e
        test/test_control_phase15_aggregate_e2e.cpp
        ${CMAKE_SOURCE_DIR}/inspect/src/control_broker_daemon.cpp)
    target_include_directories(pulp-test-control-phase15-aggregate-e2e PRIVATE
        ${CMAKE_SOURCE_DIR}/inspect/src
        ${CMAKE_SOURCE_DIR}/test)
    target_link_libraries(pulp-test-control-phase15-aggregate-e2e PRIVATE
        pulp::inspect-client Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-control-phase15-aggregate-e2e PRIVATE
        PULP_CONTROL_TRUSTED_HOST_E2E_FIXTURE="$<TARGET_FILE:pulp-control-trusted-host-e2e-fixture>"
        PULP_CONTROL_PHASE15_CLI="$<TARGET_FILE:pulp-cli>"
        PULP_CONTROL_PHASE15_MCP="$<TARGET_FILE:pulp-mcp>")
    set_target_properties(pulp-test-control-phase15-aggregate-e2e PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/phase15-control-aggregate/bin")
    add_dependencies(pulp-test-control-phase15-aggregate-e2e
        pulp-control-trusted-host-e2e-fixture pulp-cli pulp-mcp)
    find_program(_pulp_phase15_codesign codesign REQUIRED)
    add_custom_command(TARGET pulp-test-control-phase15-aggregate-e2e POST_BUILD
        COMMAND "${_pulp_phase15_codesign}" --force --sign -
                "$<TARGET_FILE:pulp-test-control-phase15-aggregate-e2e>"
        COMMENT "Signing the Phase 15 aggregate process fixture"
        VERBATIM)
    catch_discover_tests(pulp-test-control-phase15-aggregate-e2e
        PROPERTIES LABELS "inspect;control;e2e;phase15;aggregate;cli;mcp")
    # Its broker is a copy of itself, and the fixture names are manifest data.
    pulp_test_spawns(pulp-test-control-phase15-aggregate-e2e NOT_RUN
        pulp-control-broker pulp-control-trusted-host-fixture pulp-control-installed-host-e2e-fixture)
endif()

# ── Screenshot Tool ────────────────────────────────────────────────────────
if(PROJECT_IS_TOP_LEVEL AND NOT IOS)
    add_subdirectory(tools/screenshot)
endif()

# ── MIDI port listing probe ──────────────────────────────────────────────
if(NOT IOS AND NOT ANDROID AND PROJECT_IS_TOP_LEVEL)
    add_subdirectory(tools/midi-ports)
endif()

# ── Editor-open probe (out-of-process AU editor stages) ───────────────────
if(PROJECT_IS_TOP_LEVEL AND NOT IOS)
    add_subdirectory(tools/editor-open)
endif()

# ── Appearance Audit Tool ─────────────────────────────────────────────────
if(PROJECT_IS_TOP_LEVEL AND NOT PULP_ANDROID_UI_OFF AND NOT IOS)
    add_subdirectory(tools/appearance)
endif()

# ── Out-of-process plugin scan worker ─────────────────────────────────────
if(NOT IOS AND NOT ANDROID AND PROJECT_IS_TOP_LEVEL)
    add_subdirectory(tools/scan-worker)
    add_subdirectory(tools/clap-worker)
endif()

# ── Design Tool ───────────────────────────────────────────────────────────
if(PROJECT_IS_TOP_LEVEL AND NOT IOS
        AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tools/design/CMakeLists.txt)
    add_subdirectory(tools/design)
endif()

# ── Import Design Tool ────────────────────────────────────────────────────
# Dev tool — only when Pulp is the top-level project (see PROJECT_IS_TOP_LEVEL
# note above); an embedding consumer doesn't build Pulp's authoring CLIs.
#
# Also gated on PULP_ENABLE_DESIGN_IMPORT: this tool links the `pulp::view`
# design-IR sources, and those are themselves behind that option (see
# core/view/CMakeLists.txt). Adding the executable while its implementation is
# compiled out leaves the `all` target unlinkable — which broke the option's
# own documented "release/ship OFF" configuration. The tool wraps the
# subsystem, so building it without the subsystem has no meaning.
if(PROJECT_IS_TOP_LEVEL AND PULP_ENABLE_DESIGN_IMPORT
        AND NOT PULP_ANDROID_UI_OFF AND NOT IOS)
    add_subdirectory(tools/import-design)
endif()

# ── Python Bindings ────────────────────────────────────────────────────────
option(PULP_BUILD_PYTHON "Build Python bindings via pybind11" OFF)
if(PULP_BUILD_PYTHON)
    add_subdirectory(bindings/python)
endif()

# ── Node.js Bindings ──────────────────────────────────────────────────────
option(PULP_BUILD_NODEJS "Build Node.js bindings via Node-API" OFF)
if(PULP_BUILD_NODEJS)
    add_subdirectory(bindings/nodejs)
endif()

# ── Examples ────────────────────────────────────────────────────────────────
if(PULP_BUILD_EXAMPLES AND NOT ANDROID)
    add_subdirectory(examples)

    # The example-validation workflow runs the configured validation label after
    # building the example aggregate. A few validation registrations exercise
    # small top-level tools rather than example-owned targets; keep those exact
    # prerequisites without falling back to the root default build.
    if(TARGET pulp-examples-all)
        add_custom_target(pulp-example-validation-all)
        add_dependencies(pulp-example-validation-all pulp-examples-all)
        foreach(_pulp_example_validation_target IN ITEMS
                pulp-cli
                PulpGain_CLAP
                PulpTone_CLAP
                pulp-sync-soak-capture)
            if(TARGET ${_pulp_example_validation_target})
                add_dependencies(pulp-example-validation-all
                    ${_pulp_example_validation_target})
            endif()
        endforeach()
    endif()
endif()

if(PULP_BUILD_TESTS AND NOT ANDROID AND TARGET PulpGain_CLAP)
    foreach(_pulp_clap_host_test IN ITEMS
            pulp-test-host
            pulp-test-host-regression
            pulp-test-timeline-graph-binding
            pulp-test-signal-graph-x9-modular-instrument)
        if(TARGET ${_pulp_clap_host_test})
            target_compile_definitions(${_pulp_clap_host_test} PRIVATE
                PULP_TEST_CLAP_PATH="${CMAKE_BINARY_DIR}/CLAP/PulpGain.clap")
            add_dependencies(${_pulp_clap_host_test} PulpGain_CLAP)
        endif()
    endforeach()
    if(TARGET pulp-test-signal-graph-x9-modular-instrument)
        target_compile_definitions(pulp-test-signal-graph-x9-modular-instrument PRIVATE
            PULP_X9_CLAP_PATH="${CMAKE_BINARY_DIR}/CLAP/PulpGain.clap")
    endif()
    if(TARGET pulp-test-host-regression AND TARGET PulpTone_CLAP)
        target_compile_definitions(pulp-test-host-regression PRIVATE
            PULP_TEST_TONE_CLAP_PATH="${CMAKE_BINARY_DIR}/CLAP/PulpTone.clap")
        add_dependencies(pulp-test-host-regression PulpTone_CLAP)
    endif()
    if(TARGET pulp-test-host-regression AND TARGET PulpGain_VST3)
        target_compile_definitions(pulp-test-host-regression PRIVATE
            PULP_TEST_VST3_PATH="${CMAKE_BINARY_DIR}/VST3/PulpGain.vst3")
        add_dependencies(pulp-test-host-regression PulpGain_VST3)
    endif()
    if(TARGET pulp-test-host-regression AND TARGET PulpTone_VST3)
        target_compile_definitions(pulp-test-host-regression PRIVATE
            PULP_TEST_TONE_VST3_PATH="${CMAKE_BINARY_DIR}/VST3/PulpTone.vst3")
        add_dependencies(pulp-test-host-regression PulpTone_VST3)
    endif()
    # pulp-test-host also loads examples/pulpsynth's CLAP from the build tree.
    if(TARGET pulp-test-host AND TARGET PulpSynth_CLAP)
        target_compile_definitions(pulp-test-host PRIVATE
            PULP_TEST_PULPSYNTH_CLAP_PATH="${CMAKE_BINARY_DIR}/CLAP/PulpSynth.clap")
        add_dependencies(pulp-test-host PulpSynth_CLAP)
    endif()

    if(TARGET pulp-cli AND TARGET PulpTone_CLAP)
        add_dependencies(pulp-cli PulpGain_CLAP PulpTone_CLAP)
        add_test(
            NAME plugin-lab-clap-roundtrip
            COMMAND ${CMAKE_COMMAND}
                -DCLI=$<TARGET_FILE:pulp-cli>
                -DEFFECT=${CMAKE_BINARY_DIR}/CLAP/PulpGain.clap
                -DINSTRUMENT=${CMAKE_BINARY_DIR}/CLAP/PulpTone.clap
                -DOUTPUT_DIR=${CMAKE_BINARY_DIR}/plugin-lab-test
                -P ${CMAKE_SOURCE_DIR}/test/cmake/plugin_lab_clap_roundtrip.cmake)
        set_tests_properties(plugin-lab-clap-roundtrip PROPERTIES
            LABELS "validation;clap;cli;plugin-lab"
            PULP_SELECT_WITH_TARGETS "pulp-cli"
            REQUIRED_FILES "$<TARGET_FILE:pulp-cli>"
            TIMEOUT 60)
    endif()
endif()

# Keep X9 format lanes independent: a platform/configuration may provide
# VST3 or Audio Unit without building the CLAP example target.
if(PULP_BUILD_TESTS AND NOT ANDROID AND TARGET pulp-test-signal-graph-x9-modular-instrument)
    set(_pulp_x9_expect_clap OFF)
    set(_pulp_x9_expect_vst3 OFF)
    set(_pulp_x9_expect_au OFF)
    if(TARGET PulpGain_CLAP)
        set(_pulp_x9_expect_clap ON)
    endif()
    if(TARGET PulpGain_VST3)
        set(_pulp_x9_expect_vst3 ON)
    endif()
    if(TARGET PulpGain_AU)
        set(_pulp_x9_expect_au ON)
    endif()
    add_test(
        NAME pulp-test-signal-graph-x9-hosted-format-receipt
        COMMAND ${CMAKE_COMMAND}
            "-DCLAP_PATH=${CMAKE_BINARY_DIR}/CLAP/PulpGain.clap"
            "-DVST3_PATH=${CMAKE_BINARY_DIR}/VST3/PulpGain.vst3"
            "-DAU_PATH=${CMAKE_BINARY_DIR}/AU/PulpGain.component"
            "-DEXPECT_CLAP=${_pulp_x9_expect_clap}"
            "-DEXPECT_VST3=${_pulp_x9_expect_vst3}"
            "-DEXPECT_AU=${_pulp_x9_expect_au}"
            "-DOUTPUT=${CMAKE_BINARY_DIR}/x9-hosted-format-receipt.json"
            -P "${CMAKE_SOURCE_DIR}/test/cmake/x9_hosted_format_receipt.cmake")
    set_tests_properties(pulp-test-signal-graph-x9-hosted-format-receipt PROPERTIES
        LABELS "signal-graph;x9;hosting;receipt"
        TIMEOUT 30)

    if(TARGET PulpGain_VST3)
        target_compile_definitions(pulp-test-signal-graph-x9-modular-instrument PRIVATE
            PULP_X9_VST3_PATH="${CMAKE_BINARY_DIR}/VST3/PulpGain.vst3")
        add_dependencies(pulp-test-signal-graph-x9-modular-instrument PulpGain_VST3)
    endif()
    if(TARGET PulpGain_AU)
        target_compile_definitions(pulp-test-signal-graph-x9-modular-instrument PRIVATE
            PULP_X9_AU_PATH="${CMAKE_BINARY_DIR}/AU/PulpGain.component")
        add_dependencies(pulp-test-signal-graph-x9-modular-instrument PulpGain_AU)
    endif()
endif()

# ── Android Shared Library ─────────────────────────────────────────────────
# Android apps load native code via System.loadLibrary("pulp") which expects
# a single libpulp.so shared library. This thin .so links all Pulp static
# libraries and exports the JNI_OnLoad entry point.
if(ANDROID)
    add_library(pulp-jni SHARED
        core/platform/src/android/jni_bridge.cpp
        core/audio/platform/android/audio_jni.cpp
    )
    if(NOT PULP_ANDROID_UI_OFF)
        target_sources(pulp-jni PRIVATE
            integrations/legacy-platform-hosts/android/src/jni_motion.cpp)
    else()
        target_sources(pulp-jni PRIVATE core/platform/src/android/ui_off_jni.cpp)
    endif()
    set_target_properties(pulp-jni PROPERTIES OUTPUT_NAME "pulp")
    target_include_directories(pulp-jni PRIVATE
        ${PULP_ROOT_DIR}/core/platform/include
    )
    target_link_libraries(pulp-jni PRIVATE
        pulp::platform
        pulp::runtime
        pulp::events
        pulp::state
        pulp::audio
        pulp::midi
        pulp::signal
        pulp::format
        pulp::osc
        pulp::host
        pulp::dsl
        oboe
        android
        log
    )
    # The Android app shell: it owns the GPU surface, drives the view hierarchy
    # and the widget bridge, and plays the demo synth, so it sits at the top of
    # the closure with the JNI bridge rather than inside pulp-render.
    if(TARGET pulp-render AND PULP_ENABLE_GPU AND NOT PULP_ANDROID_UI_OFF)
        target_sources(pulp-jni PRIVATE
            integrations/legacy-platform-hosts/android/src/gpu_surface_android.cpp
            integrations/legacy-platform-hosts/android/src/gpu_surface_android_jni.cpp
            integrations/legacy-platform-hosts/android/src/surface_runtime_android.cpp
        )
        target_link_libraries(pulp-jni PRIVATE pulp::render)
    endif()
    if(PULP_ANDROID_VELLUM_UI)
        target_link_libraries(pulp-jni PRIVATE pulp-vellum-android)
    endif()
    # Ensure all static library symbols are included (needed for JNI registration)
    # Ensure JNI exports from static libs are included in the shared lib.
    # Without --whole-archive, the linker strips "unused" JNI_OnLoad and
    # Java_* functions since nothing in the .so itself references them.
    target_link_options(pulp-jni PRIVATE
        -Wl,--whole-archive
        $<TARGET_FILE:pulp-platform>
        $<TARGET_FILE:pulp-audio>
        $<$<TARGET_EXISTS:pulp-render>:$<TARGET_FILE:pulp-render>>
        $<$<TARGET_EXISTS:pulp-gpu-device>:$<TARGET_FILE:pulp-gpu-device>>
        -Wl,--no-whole-archive)

    # TalkBack accessibility JNI entry points live in pulp-view
    # (integrations/legacy-platform-hosts/android/src/accessibility_android.cpp). pulp-view is
    # not whole-archived — doing so pulls in SDL3's JNI_OnLoad and
    # duplicates ours. Instead, force-reference
    # each Java_com_pulp_accessibility_* symbol so the linker keeps the
    # containing object file. This preserves just the JNI exports without
    # dragging SDL3 into the JNI closure. Without this the app hits
    # UnsatisfiedLinkError the first time TalkBack walks the node tree.
    if(NOT PULP_ANDROID_UI_OFF)
      foreach(_a11y_sym IN ITEMS
        Java_com_pulp_accessibility_PulpAccessibilityDelegate_nativeGetAccessibilityNodeCount
        Java_com_pulp_accessibility_PulpAccessibilityDelegate_nativeGetNodeColumnCount
        Java_com_pulp_accessibility_PulpAccessibilityDelegate_nativeGetNodeLabel
        Java_com_pulp_accessibility_PulpAccessibilityDelegate_nativeGetNodeRangeMax
        Java_com_pulp_accessibility_PulpAccessibilityDelegate_nativeGetNodeRangeMin
        Java_com_pulp_accessibility_PulpAccessibilityDelegate_nativeGetNodeRole
        Java_com_pulp_accessibility_PulpAccessibilityDelegate_nativeGetNodeRowCount
        Java_com_pulp_accessibility_PulpAccessibilityDelegate_nativeGetNodeValue
        Java_com_pulp_accessibility_PulpAccessibilityDelegate_nativePerformAction
    )
        target_link_options(pulp-jni PRIVATE "-Wl,--undefined=${_a11y_sym}")
      endforeach()
    endif()
endif()

# ── SDK Install Rules ──────────────────────────────────────────────────────
# Shared SDK install/export rules live in tools/cmake/PulpInstallRules.cmake.
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpSkiaCache.cmake)  # pulp_install_skia_tree
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpInstallRules.cmake)

# Match the target names exported by find_package(Pulp) for source consumers.
# Aliases are global targets, so the parent of add_subdirectory(Pulp) sees them.
foreach(_pulp_export_target IN LISTS PULP_SDK_TARGETS)
    if(TARGET "${_pulp_export_target}")
        get_target_property(_pulp_export_name "${_pulp_export_target}" EXPORT_NAME)
        if(NOT _pulp_export_name)
            string(REGEX REPLACE "^pulp-" "" _pulp_export_name "${_pulp_export_target}")
        endif()
        if(NOT TARGET "Pulp::${_pulp_export_name}")
            add_library("Pulp::${_pulp_export_name}" ALIAS "${_pulp_export_target}")
        endif()
    endif()
endforeach()

# Build-specific Forge metadata is separate from the statically audited public
# header install surface. The catalog module installs only share/pulp JSON.
include(${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpForgeCatalogInstall.cmake)
pulp_install_forge_catalog()

# ── Linux fontconfig post-pass ──────────────────────────────────────────
# GNU ld processes static archives left-to-right and won't re-scan.
# `libskia.a(SkFontMgr_fontconfig.o)` references Fc* symbols and
# requires -lfontconfig AFTER it on the link line. Multiple
# incremental fixes (#1986 pulp-cli, #2018 pulp-import-design,
# #2056 _pulp_add_standalone, #2058 canvas INTERFACE) have addressed
# specific targets one by one, but each release-cli cycle reveals a
# new failing target (most recently examples/view-bridge-demo).
#
# This final pass walks every executable and shared/module library defined in
# the project tree and applies `pulp_link_fontconfig_after_skia` so fontconfig
# appears at the END of every consumer's link line. MODULE targets matter here:
# plug-in fixtures are loaded by a host after the link, so an unresolved Skia
# fontconfig symbol can otherwise escape the linker's usual executable checks.
# No-op on macOS/Windows/Android.
if(UNIX AND NOT APPLE AND NOT ANDROID)
    include("${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpLinkFontconfig.cmake")
    include("${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpCollectTargets.cmake")
    pulp_collect_targets_recursive(
        _all_link_consumers
        "${PULP_ROOT_DIR}"
        TYPES EXECUTABLE MODULE_LIBRARY SHARED_LIBRARY
    )
    foreach(_consumer ${_all_link_consumers})
        pulp_link_fontconfig_after_skia(${_consumer})
    endforeach()
endif()

# Optional design pack for the agent-panel invariant test. The fixture links a
# stylesheet that lives with the design system rather than in Pulp, so the test
# skips without it instead of importing an unstyled page and reporting green.
set(PULP_DESIGN_PANEL_PACK_CSS "" CACHE FILEPATH
    "Design-pack stylesheet for test/fixtures/agent-panels")
set(PULP_DESIGN_PANEL_PACK_FONTS "" CACHE PATH
    "Directory of the design pack's @font-face files")

# Inspect final native link closures after the formats and examples add links.
include("${PULP_ROOT_DIR}/tools/cmake/PulpWebGpuLinkGuard.cmake")
_pulp_vellum_skia_dawn_target(_pulp_vellum_dawn_target)
if(PULP_ENABLE_GPU OR TARGET webgpu OR TARGET "${_pulp_vellum_dawn_target}")
    _pulp_check_webgpu_link_providers("${PULP_ROOT_DIR}")
endif()
