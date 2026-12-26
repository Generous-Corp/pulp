# PulpInstallRules.cmake — SDK install + export rules.
#
# Owns `install()` calls, `export(TARGETS ...)`, the
# `sdk_build_type.txt` marker generation, PulpConfig + PulpConfigVersion
# write, and CMake helper-script installation.
#
# Called once from the root CMakeLists.txt after every subsystem
# subdir has been added (the install rules reference targets like
# pulp::view / pulp::format / pulp::ship that the subsystem
# CMakeLists.txt files define).
#
# Configure output and the installed SDK manifest should remain byte-stable
# when install rules move between CMake modules.

# ── SDK Install Rules ──────────────────────────────────────────────────────
# cmake --install build --prefix <staging> produces a complete Pulp SDK
# Android builds use Gradle for packaging — skip CMake install rules.
if(ANDROID)
    return()
endif()
include(GNUInstallDirs)

# Core libraries for SDK packaging. Standalone projects need the same runtime
# surface as repo examples, so the SDK exports the view/standalone layers plus
# the bundled third-party pieces they depend on. Some targets, like
# `pulp-render`, are optional in smoke or non-GPU builds, so only export targets
# that were actually configured in this build tree.
set(PULP_SDK_TARGETS
    pulp-platform pulp-simd pulp-foundation pulp-runtime pulp-music pulp-timebase
    pulp-timeline
)
if(TARGET pulp-project-package)
    list(APPEND PULP_SDK_TARGETS pulp-project-package)
endif()
if(TARGET pulp-authoring-capsule)
    list(APPEND PULP_SDK_TARGETS pulp-authoring-capsule)
endif()
# pulp-format is an umbrella over pulp-format-core and pulp-format-view.
# All three are exported: the umbrella's interface names the two halves, so a
# consumer resolving Pulp::format from an installed SDK would otherwise find a
# target referencing targets the export set never defined. Keep the list below
# free of inline comments -- test_release_artifact_contents.py parses it and
# requires literal target names only.
list(APPEND PULP_SDK_TARGETS
    pulp-timeline-agent-view pulp-timeline-editor
    pulp-playback pulp-events
    pulp-sample-bank-manifest pulp-content pulp-state
    pulp-interchange pulp-dawproject-import pulp-dawproject-export pulp-smf-interop pulp-smf-interchange
    pulp-audio pulp-midi pulp-signal pulp-dataplane pulp-dataplane-audio pulp-graph
    pulp-format pulp-format-core pulp-format-view pulp-sequence
    pulp-osc pulp-canvas pulp-design-ir pulp-view-core pulp-editor-bridge pulp-view-tooling pulp-view-platform pulp-view-native pulp-view
    pulp-standalone pulp-standalone-native pulp-standalone-contract pulp-dsl pulp-native-components
)
if(TARGET pulp-device)
    list(APPEND PULP_SDK_TARGETS pulp-device)
endif()
if(TARGET pulp-audio-analysis)
    list(APPEND PULP_SDK_TARGETS pulp-audio-analysis)
endif()
# The RT allocation probe for consumers' tests; it replaces the global
# allocation operators, so it is linked into test executables only.
if(TARGET pulp-rt-allocation-probe)
    list(APPEND PULP_SDK_TARGETS pulp-rt-allocation-probe)
endif()
# The view-free CLAP adapter behind pulp_add_plugin(NO_EDITOR); present only
# when the CLAP SDK is.
if(TARGET pulp-format-clap-core)
    list(APPEND PULP_SDK_TARGETS pulp-format-clap-core)
endif()

# pulp-view-script (the JS scripting + web-compat layer) is EXCLUDE_FROM_ALL
# when PULP_ENABLE_JS=OFF (native-only build), so it is never built. Exporting
# it unconditionally makes `cmake --install` abort on a missing archive
# (libpulp-view-script.a) — the exact native-only packaging path PULP_ENABLE_JS
# exists to enable. pulp-view PUBLIC-links view-script only in the JS-on path,
# so it is only required in the export set then.
if(PULP_ENABLE_JS)
    list(APPEND PULP_SDK_TARGETS pulp-view-script)
endif()

# The importer and its built-in recognition pack exist only when the
# design-import subsystem is compiled; view-script and the view umbrellas link
# them PUBLIC in that configuration, so the export set needs them then.
if(PULP_ENABLE_DESIGN_IMPORT)
    list(APPEND PULP_SDK_TARGETS pulp-design-import pulp-design-import-audio-pack)
endif()
if(PULP_BUILD_WEBVIEW)
    list(APPEND PULP_SDK_TARGETS pulp-view-webview pulp-view-webview-backend)
endif()

# pulp-signal-fft-backend is the optional multi-backend FFT facade. It's
# defined in core/signal/CMakeLists.txt and ships a public header
# (`pulp/signal/fft_backend.hpp`). Without this export, find_package(Pulp)
# consumers can include the header but cannot link the symbols.
if(TARGET pulp-signal-fft-backend)
    list(APPEND PULP_SDK_TARGETS pulp-signal-fft-backend)
endif()

# The float FFT backend behind FftT off Apple. pulp::signal links it, so an
# installed SDK must export it or every FFT user fails to link.
if(TARGET pulp-signal-mufft AND NOT APPLE)
    list(APPEND PULP_SDK_TARGETS pulp-signal-mufft)
endif()

# Modal-spec JSON parsing has a source-bearing library separate from the
# header-only signal umbrella. Export it or installed consumers can include
# modal_spec.hpp but cannot link parse_modal_spec()/to_json().
if(TARGET pulp-signal-modal-spec)
    list(APPEND PULP_SDK_TARGETS pulp-signal-modal-spec)
endif()

# pulp-host is platform-conditional: iOS skips the subdirectory entirely
# (no plugin hosting on iOS), so only include it in the SDK export set on
# platforms that actually built it.
if(TARGET pulp-host)
    list(APPEND PULP_SDK_TARGETS pulp-host)
endif()
if(TARGET pulp-view-graph-editor)
    list(APPEND PULP_SDK_TARGETS pulp-view-graph-editor)
endif()
if(TARGET pulp-view-audio)
    list(APPEND PULP_SDK_TARGETS pulp-view-audio)
endif()

# The GPU device layer is exported with the renderer that links it, and on its
# own for pulp-gpu-audio, which links the device without the 2D renderer.
if(TARGET pulp-gpu-device-api)
    list(APPEND PULP_SDK_TARGETS pulp-gpu-device-api)
endif()
if(TARGET pulp-gpu-device)
    list(APPEND PULP_SDK_TARGETS pulp-gpu-device)
endif()
# pulp-render links the WGSL compile helper, so the export carries it.
if(TARGET pulp-wgsl)
    list(APPEND PULP_SDK_TARGETS pulp-wgsl)
endif()
if(TARGET pulp-gpu-compute)
    list(APPEND PULP_SDK_TARGETS pulp-gpu-compute)
endif()
if(TARGET pulp-render)
    list(APPEND PULP_SDK_TARGETS pulp-render)
endif()

# pulp-gpu-audio is the GPU-agnostic real-time audio transport plus the optional
# GPU convolver/spectral nodes. The transport target is always built, but its
# GPU nodes (and the PUBLIC link to pulp::gpu-device / pulp::signal) only compile
# when GPU is enabled. Export it when configured so find_package(Pulp) consumers
# — GPU plugins that drive a GpuAudioTransport — get pulp::gpu-audio. Its PUBLIC
# deps (pulp::audio, pulp::runtime, and in the GPU path pulp::gpu-device + pulp::signal)
# are all already in the export set, so the export set stays self-consistent.
if(TARGET pulp-gpu-audio)
    list(APPEND PULP_SDK_TARGETS pulp-gpu-audio)
endif()
if(TARGET pulp-tool-gpu-health-model)
    list(APPEND PULP_SDK_TARGETS pulp-tool-gpu-health-model)
endif()

if(TARGET pulp-inspect)
    list(APPEND PULP_SDK_TARGETS pulp-inspect)
endif()
if(TARGET pulp-inspect-protocol)
    list(APPEND PULP_SDK_TARGETS pulp-inspect-protocol)
endif()
if(TARGET pulp-inspect-control)
    list(APPEND PULP_SDK_TARGETS pulp-inspect-control)
endif()
if(TARGET pulp-inspect-client)
    list(APPEND PULP_SDK_TARGETS pulp-inspect-client)
endif()
if(TARGET pulp-inspect-runtime)
    list(APPEND PULP_SDK_TARGETS pulp-inspect-runtime)
endif()
if(TARGET pulp-inspect-sample-region-runtime)
    list(APPEND PULP_SDK_TARGETS pulp-inspect-sample-region-runtime)
endif()
if(TARGET pulp-inspect-graph-runtime)
    list(APPEND PULP_SDK_TARGETS pulp-inspect-graph-runtime)
endif()
if(TARGET pulp-inspect-standalone-runtime)
    list(APPEND PULP_SDK_TARGETS pulp-inspect-standalone-runtime)
endif()
if(TARGET pulp-inspect-agent-toolkit)
    list(APPEND PULP_SDK_TARGETS pulp-inspect-agent-toolkit)
endif()
if(TARGET pulp-inspect-ui-runtime)
    list(APPEND PULP_SDK_TARGETS pulp-inspect-ui-runtime)
endif()
if(TARGET pulp-inspect-offline-runtime)
    list(APPEND PULP_SDK_TARGETS pulp-inspect-offline-runtime)
endif()
if(TARGET pulp-inspect-runtime-eval)
    list(APPEND PULP_SDK_TARGETS pulp-inspect-runtime-eval)
endif()
if(TARGET pulp-inspect-telemetry)
    list(APPEND PULP_SDK_TARGETS pulp-inspect-telemetry)
endif()
if(TARGET pulp-inspect-authoring)
    list(APPEND PULP_SDK_TARGETS pulp-inspect-authoring)
endif()
if(TARGET pulp-inspect-installed-host-runtime)
    list(APPEND PULP_SDK_TARGETS pulp-inspect-installed-host-runtime)
endif()

# The native surface (integrations/pulp-native) for an editor that brings its
# own renderer: MetalSurface, FramePump and input translation on macOS, GlSurface
# on Windows, and the shared input and surface types on every platform.
if(TARGET pulp-native)
    list(APPEND PULP_SDK_TARGETS pulp-native)
endif()

# The optional Vellum editor bridge is part of the installed SDK when it was
# enabled for this build. Generated `pulp create --ui vellum` projects link
# against this exported target and its public headers.
set(PULP_SDK_HAS_VELLUM_BRIDGE OFF)
if(TARGET pulp-vellum)
    list(APPEND PULP_SDK_TARGETS pulp-vellum)
    set(PULP_SDK_HAS_VELLUM_BRIDGE ON)
endif()
# The Vellum version the bridge was compiled against. PulpConfig requires it
# exactly, so a consumer never pairs these archives with another Vellum ABI.
get_property(PULP_SDK_VELLUM_VERSION GLOBAL PROPERTY PULP_VELLUM_SDK_VERSION)
# Whether the installed Pulp::view, Pulp::canvas, Pulp::render,
# Pulp::view-native and Pulp::design-import come from Vellum
# (PulpVellumUiCompat.cmake). On in a tree configured with
# PULP_UI_FROM_VELLUM_IN_TREE, which builds none of Pulp's own UI libraries, so
# `cmake --install` of such a tree is a Vellum-mode SDK. It needs the bridge
# and must not coexist with Pulp's own view core.
set(PULP_SDK_UI_FROM_VELLUM OFF)
if(PULP_UI_FROM_VELLUM_IN_TREE)
    set(PULP_SDK_UI_FROM_VELLUM ON)
endif()
if(PULP_SDK_UI_FROM_VELLUM AND (NOT TARGET pulp-vellum OR TARGET pulp-view-core))
    message(FATAL_ERROR
        "PULP_SDK_UI_FROM_VELLUM needs the Vellum bridge (pulp-vellum) and no "
        "Pulp view core (pulp-view-core) in the same SDK")
endif()
# Such an SDK carries the Vellum it was compiled against, at the path PulpConfig
# hints (share/pulp/vellum-sdk/<version>/sdk), so a consumer given only the Pulp
# prefix resolves the exact Vellum its archives need. A Vellum staged by
# bundle_vellum_sdk.py comes with the rest of its release archive (the Vellum
# CLI and its tooling) beside sdk/, the layout a release has, so the CLI's
# Vellum forwards find it. The Vellum SDK's own notices travel inside it
# (share/doc/Vellum).
# Checked when installing, not when configuring, so a tree built against a
# Vellum build directory still configures and builds; only its install refuses.
# The install copies only a root that holds a Vellum SDK and nothing else, then
# records the copy's provenance (PulpVellumSdkProvenance.cmake): the pinned or
# another release only when every copied file matches the manifest
# bundle_vellum_sdk.py staged with it, and otherwise a local, unverified Vellum.
if(PULP_SDK_UI_FROM_VELLUM)
    get_property(_pulp_vellum_sdk_dir GLOBAL PROPERTY PULP_VELLUM_SDK_DIR)
    get_filename_component(_pulp_vellum_sdk_root "${_pulp_vellum_sdk_dir}/../../.." ABSOLUTE)
    set(_pulp_vellum_installed
        "${CMAKE_INSTALL_DATADIR}/pulp/vellum-sdk/${PULP_SDK_VELLUM_VERSION}")
    set(_pulp_vellum_scripts "${CMAKE_CURRENT_SOURCE_DIR}/integrations/pulp-vellum/cmake")
    install(CODE "
        set(PULP_VELLUM_SDK_DIR \"${_pulp_vellum_sdk_dir}\")
        set(PULP_VELLUM_SDK_ROOT \"${_pulp_vellum_sdk_root}\")
        set(PULP_VELLUM_SDK_VERSION \"${PULP_SDK_VELLUM_VERSION}\")
        set(PULP_VELLUM_SDK_DEST \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${_pulp_vellum_installed}\")
        set(PULP_VELLUM_LOCK_PLATFORM \"${PULP_VELLUM_LOCK_PLATFORM}\")
        set(PULP_VELLUM_LOCK_FILE \"${CMAKE_CURRENT_SOURCE_DIR}/pulp.lock\")")
    install(SCRIPT "${_pulp_vellum_scripts}/PulpVellumSdkInstallCheck.cmake")
    # Directories are created 0755 whatever the installing user's umask, so a
    # group-writable umask does not make provenance refuse an honest copy.
    install(DIRECTORY "${_pulp_vellum_sdk_root}/"
        DESTINATION "${_pulp_vellum_installed}/sdk"
        USE_SOURCE_PERMISSIONS
        DIRECTORY_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
    install(SCRIPT "${_pulp_vellum_scripts}/PulpVellumSdkInstallArchive.cmake")
    install(SCRIPT "${_pulp_vellum_scripts}/PulpVellumSdkInstallRecord.cmake")
    # The headers of the parts that are not ported, which could only fail to
    # compile in this SDK (PULP_VELLUM_IN_TREE_SDK_DROPPED_HEADERS).
    pulp_vellum_in_tree_drop_installed_headers()
    # pulp-inspect-runtime-eval compiles core/view's script inspector bridge in
    # this mode from inspect's rewritten copy, which includes Vellum's headers;
    # its consumers need that header, at its usual include path.
    if(TARGET pulp-inspect-runtime-eval)
        get_property(_pulp_inspect_kept_bridge GLOBAL PROPERTY PULP_INSPECT_KEPT_BRIDGE_HEADER)
        if(NOT _pulp_inspect_kept_bridge)
            message(FATAL_ERROR "PULP_UI_FROM_VELLUM_IN_TREE: pulp-inspect-runtime-eval is "
                "exported, but inspect/CMakeLists.txt published no PULP_INSPECT_KEPT_BRIDGE_HEADER")
        endif()
        install(FILES "${_pulp_inspect_kept_bridge}"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp/view")
        unset(_pulp_inspect_kept_bridge)
    endif()
    unset(_pulp_vellum_installed)
    unset(_pulp_vellum_scripts)
    unset(_pulp_vellum_sdk_dir)
    unset(_pulp_vellum_sdk_root)
endif()
if(TARGET pulp-vellum-scripted)
    list(APPEND PULP_SDK_TARGETS pulp-vellum-scripted)
endif()
# The optional Vellum audio meters/scopes package links Vellum::Value and
# Vellum::MirrorView_core PUBLIC, so PulpConfig must re-find Vellum for it too.
if(TARGET pulp-vellum-audio)
    list(APPEND PULP_SDK_TARGETS pulp-vellum-audio)
    set(PULP_SDK_HAS_VELLUM_BRIDGE ON)
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/integrations/pulp-vellum-audio/include/pulp/"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp"
        FILES_MATCHING PATTERN "*.hpp" PATTERN "*.h")
endif()
# The optional retained view components link Vellum::MirrorView_core PUBLIC for
# the same reason.
if(TARGET pulp-vellum-components)
    list(APPEND PULP_SDK_TARGETS pulp-vellum-components)
    set(PULP_SDK_HAS_VELLUM_BRIDGE ON)
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/integrations/pulp-vellum-components/include/pulp/"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp"
        FILES_MATCHING PATTERN "*.hpp" PATTERN "*.h")
endif()

# pulp-canvas links pulp-bundled-fonts privately when Skia is on.
# CMake exports the canvas target through PulpTargets, and refuses unless
# every PRIVATE-linked dependency is also in the export set.
if(TARGET pulp-bundled-fonts)
    list(APPEND PULP_SDK_TARGETS pulp-bundled-fonts)
endif()
# Optional color-emoji typeface bundle — only present when
# PULP_BUNDLE_NOTO_COLOR_EMOJI=ON (defaults ON for Linux/Android/headless,
# OFF for macOS/Windows release builds that prefer the platform emoji font).
if(TARGET pulp-bundled-noto-color-emoji)
    list(APPEND PULP_SDK_TARGETS pulp-bundled-noto-color-emoji)
endif()
if(TARGET pulp-arm64ec-stl-thunks)
    list(APPEND PULP_SDK_TARGETS pulp-arm64ec-stl-thunks)
    install(FILES "${PULP_ARM64EC_STL_THUNKS}"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RENAME pulp-arm64ec-stl-thunks.lib)
endif()

# The in-tree Vellum mode leaves Pulp's UI directories out, so their targets
# are not in this tree to export (PulpVellumUiInTree.cmake).
if(PULP_UI_FROM_VELLUM_IN_TREE)
    pulp_vellum_in_tree_drop_ui_targets(PULP_SDK_TARGETS)
    pulp_vellum_in_tree_drop_unbuilt_targets(PULP_SDK_TARGETS)
endif()

# Installed-consumer tests need the archives before running cmake --install.
add_custom_target(pulp-sdk-install-dependencies)
foreach(_sdk_target IN LISTS PULP_SDK_TARGETS)
    string(REPLACE "pulp-" "" _sdk_export_name "${_sdk_target}")
    set_target_properties(${_sdk_target} PROPERTIES EXPORT_NAME "${_sdk_export_name}")
    add_dependencies(pulp-sdk-install-dependencies ${_sdk_target})
endforeach()

install(TARGETS ${PULP_SDK_TARGETS}
    EXPORT PulpTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

# Also install third-party targets that our exported targets depend on
if(PULP_HAS_VST3)
    install(TARGETS vst3-sdk
        EXPORT PulpTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        INCLUDES DESTINATION external/vst3sdk
    )
endif()
if(PULP_HAS_CLAP)
    install(TARGETS clap EXPORT PulpTargets)
endif()
if(PULP_HAS_OBOE AND TARGET oboe)
    install(TARGETS oboe
        EXPORT PulpTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    )
endif()
if(PULP_HAS_LV2)
    install(TARGETS lv2-headers EXPORT PulpTargets)
endif()
if(PULP_HAS_AUSDK)
    install(TARGETS ausdk
        EXPORT PulpTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        INCLUDES DESTINATION external/AudioUnitSDK/include
    )
endif()
if(TARGET yogacore)
    set_target_properties(yogacore PROPERTIES
        EXPORT_NAME yogacore
        INTERFACE_INCLUDE_DIRECTORIES "$<BUILD_INTERFACE:${yoga_SOURCE_DIR}>;$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
    )
    install(TARGETS yogacore
        EXPORT PulpTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    )
    if(DEFINED yoga_SOURCE_DIR AND EXISTS "${yoga_SOURCE_DIR}/yoga")
        install(DIRECTORY "${yoga_SOURCE_DIR}/yoga"
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
        )
    endif()
endif()
if(PULP_ENABLE_DESIGN_IMPORT AND TARGET yaml-cpp)
    # yaml-cpp remains an implementation detail of the public DESIGN.md parser,
    # but pulp-design-import is static, so installed consumers need its archive in
    # their final link closure. Export it under Pulp's namespace rather than
    # installing a second, independently discoverable yaml-cpp package.
    set_target_properties(yaml-cpp PROPERTIES EXPORT_NAME yaml-cpp)
    install(TARGETS yaml-cpp
        EXPORT PulpTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    )
    if(DEFINED yaml-cpp_SOURCE_DIR
       AND EXISTS "${yaml-cpp_SOURCE_DIR}/include/yaml-cpp")
        install(DIRECTORY "${yaml-cpp_SOURCE_DIR}/include/yaml-cpp"
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
        )
    endif()
endif()
# Perfetto tracing (PULP_TRACING=ON only; the OFF default defines an empty
# INTERFACE target and installs nothing).
#
# Without this, an SDK built with tracing ON is UNUSABLE by consumers: every
# Pulp library is compiled with PULP_TRACING_ENABLED=1 and therefore contains
# Perfetto symbols, but the export said nothing about Perfetto, so linking a
# plug-in against the installed SDK failed with unresolved perfetto:: symbols.
# That is why tracing could be used inside the Pulp build tree but never from a
# plug-in project — including the Windows plug-in editors we most wanted to
# profile. Ship the static lib, the amalgamated header, and the interface target
# so `pulp::tracing` resolves in the install tree exactly as it does in-build.
get_target_property(_pulp_tracing_provider pulp-tracing PULP_TRACING_RUNTIME_PROVIDER)
if(TARGET pulp-perfetto AND _pulp_tracing_provider)
    # Another library owns the tracing runtime (pulp_tracing_set_runtime_provider):
    # there is no Perfetto archive to ship; the provider's archive ships with the
    # interface target that links it. Tracing builds never release, so neither is
    # a release product.
    set_target_properties(pulp-tracing PROPERTIES EXPORT_NAME tracing)
    install(TARGETS pulp-tracing ${_pulp_tracing_provider}
        EXPORT PulpTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    if(PULP_PERFETTO_SOURCE_DIR AND EXISTS "${PULP_PERFETTO_SOURCE_DIR}/perfetto.h")
        install(FILES "${PULP_PERFETTO_SOURCE_DIR}/perfetto.h"
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    endif()
elseif(TARGET pulp-perfetto)
    set_target_properties(pulp-perfetto PROPERTIES EXPORT_NAME perfetto)
    set_target_properties(pulp-tracing PROPERTIES EXPORT_NAME tracing)
    install(TARGETS pulp-perfetto pulp-tracing
        EXPORT PulpTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    )
    if(PULP_PERFETTO_SOURCE_DIR AND EXISTS "${PULP_PERFETTO_SOURCE_DIR}/perfetto.h")
        install(FILES "${PULP_PERFETTO_SOURCE_DIR}/perfetto.h"
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
        )
    endif()
endif()
if(TARGET hwy)
    install(TARGETS hwy
        EXPORT PulpTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    )
endif()
foreach(_mbed_target mbedcrypto p256m everest mbedx509 mbedtls)
    if(TARGET ${_mbed_target})
        install(TARGETS ${_mbed_target}
            EXPORT PulpTargets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        )
    endif()
endforeach()
if(TARGET SDL3-static)
    set_target_properties(SDL3-static PROPERTIES EXPORT_NAME sdl3-static)
    install(TARGETS SDL3-static
        EXPORT PulpTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
endif()
if(TARGET SDL3_Headers)
    set_target_properties(SDL3_Headers PROPERTIES EXPORT_NAME sdl3-headers)
    install(TARGETS SDL3_Headers EXPORT PulpTargets)
endif()

# Staging the full prefix also installs third-party libraries and tools.
foreach(_pulp_sdk_dependency IN ITEMS
        vst3-sdk clap oboe lv2-headers ausdk yogacore yaml-cpp SheenBidi
        gpu-runtime-bootstrap gpu-runtime-device gpu-runtime-skia-log-bridge
        pulp-perfetto pulp-tracing hwy mbedcrypto p256m everest mbedx509 mbedtls
        SDL3-static SDL3_Headers
        pulp-control-broker pulp-control-standalone-host pulp-cli pulp-mcp
        pulp-au-instrument-probe pulp-au-effect-ab pulp-clap-conformance
        pulp-clap-worker pulp-scan-worker pulp-import-design pulp_python
        # Not a library: writes share/pulp/runtime-pins.json, which is installed.
        pulp-runtime-pins)
    # The query exists only when the UI comes from Vellum in-tree.
    set(_pulp_sdk_dependency_unbuilt FALSE)
    if(COMMAND pulp_vellum_in_tree_unbuilt)
        pulp_vellum_in_tree_unbuilt(${_pulp_sdk_dependency} _pulp_sdk_dependency_unbuilt)
    endif()
    if(TARGET ${_pulp_sdk_dependency} AND NOT _pulp_sdk_dependency_unbuilt)
        get_target_property(_pulp_sdk_dependency_imported
            ${_pulp_sdk_dependency} IMPORTED)
        if(NOT _pulp_sdk_dependency_imported)
            add_dependencies(pulp-sdk-install-dependencies ${_pulp_sdk_dependency})
        endif()
    endif()
endforeach()

# Public headers for each SDK subsystem. Keep platform-conditional surfaces
# aligned with the targets exported above: iOS deliberately has no pulp-host,
# so it must not receive orphaned desktop-host headers either.
set(_pulp_sdk_header_subsystems
    platform runtime music timebase timeline
)
if(TARGET pulp-project-package)
    list(APPEND _pulp_sdk_header_subsystems project_package)
endif()
if(TARGET pulp-authoring-capsule)
    list(APPEND _pulp_sdk_header_subsystems authoring_capsule)
endif()
list(APPEND _pulp_sdk_header_subsystems
    simd timeline_agent_view timeline_editor playback interchange dawproject smf events content state device audio midi signal dataplane graph format sequence osc canvas
    render view editor_bridge gpu_audio native-components dsl
)
if(TARGET pulp-host)
    list(APPEND _pulp_sdk_header_subsystems host)
endif()
# Nor are the headers of the UI directories that mode leaves out.
if(PULP_UI_FROM_VELLUM_IN_TREE)
    pulp_vellum_in_tree_drop_ui_headers(_pulp_sdk_header_subsystems)
endif()
foreach(subsystem IN LISTS _pulp_sdk_header_subsystems)
    set(_inc_dir "${CMAKE_CURRENT_SOURCE_DIR}/core/${subsystem}/include")
    if(EXISTS "${_inc_dir}")
        install(DIRECTORY "${_inc_dir}/pulp/"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp"
            FILES_MATCHING PATTERN "*.hpp" PATTERN "*.h"
        )
    endif()
endforeach()
unset(_pulp_sdk_header_subsystems)

if(TARGET pulp-device)
    install(FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/core/device/schema/pulp-device-package.schema.json"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/pulp/device")
endif()

if(TARGET pulp-vellum)
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/integrations/pulp-vellum/include/pulp/"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp"
        FILES_MATCHING PATTERN "*.hpp" PATTERN "*.h")
endif()

if(TARGET pulp-native)
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/integrations/pulp-native/include/pulp/"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp"
        FILES_MATCHING PATTERN "*.hpp" PATTERN "*.h")
endif()

# GraphEditorView is an audio-UI header kept outside view-core, while retaining
# its public pulp/view/widgets include path for installed consumers. Not in
# PULP_UI_FROM_VELLUM_IN_TREE, which leaves core/view out.
if(NOT PULP_UI_FROM_VELLUM_IN_TREE)
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/core/view/audio/include/pulp/"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp"
        FILES_MATCHING PATTERN "*.hpp" PATTERN "*.h")
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tools/audio/analysis/include/pulp")
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/tools/audio/analysis/include/pulp/"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp"
        FILES_MATCHING PATTERN "*.hpp" PATTERN "*.h")
endif()

if(TARGET pulp-rt-allocation-probe)
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/tools/testing/rt_allocation_probe/include/pulp/"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp"
        FILES_MATCHING PATTERN "*.hpp" PATTERN "*.h")
endif()

# The exported CPU-only health model is the typed provider boundary for the
# installed exact-instance GPU health-read executor.
install(DIRECTORY
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cli/gpu_health/include/pulp_tooling/"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp_tooling"
    FILES_MATCHING PATTERN "*.hpp")

# The inspector protocol/session foundation is deliberately separate from the
# desktop GPU overlay and remains available to installed CPU-only clients.
if(TARGET pulp-inspect)
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp"
        FILES_MATCHING PATTERN "*.hpp" PATTERN "*.h" PATTERN "*.inc")
elseif(TARGET pulp-inspect-protocol)
    # The protocol archive is available even when PULP_ENABLE_INSPECTOR=OFF.
    # Install only headers backed by that archive unconditionally; source-bearing
    # discovery/control/client/runtime headers follow their exported targets.
    install(FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/audit.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/authentication.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/capabilities.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/capability_definitions.inc"
        "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_manifest.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_protocol.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_registry_digest.inc"
        "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_vendor_operations.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/inspector_delivery.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/protocol.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/protocol_methods.inc"
        "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/session.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/test_input.hpp"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp/inspect")
    if(TARGET pulp-inspect-control)
        install(FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_admission.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_artifacts.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_broker.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_carrier.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_connection_admission.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_endpoint.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_execution.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_executor_slot.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_grants.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_host_bootstrap.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_host_connection.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_host_enrollment.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_host_preflight.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_host_router.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_identity.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_operations.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_peer.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_read_operations.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_service.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_trusted_host_inventory.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_trusted_host_launcher.hpp"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp/inspect")
    endif()
    if(TARGET pulp-inspect-client)
        install(FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/client.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_client.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_client_connection.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_health.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_inspector_client.hpp"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp/inspect")
    endif()
    if(TARGET pulp-inspect-offline-runtime)
        install(FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_offline_render_executor.hpp"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp/inspect")
    endif()
    if(TARGET pulp-inspect-runtime)
        install(FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/capture_source.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_host_development_executor.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_host_ui_executor.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_standalone_ui_adapter.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_main_thread_executor.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_gpu_health_provider.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_gpu_health_read_executor.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_gpu_health_view_adapter.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_state_read_executor.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_state_write_executor.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_timeline_document_session_executor.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_trace_session_executor.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_vendor_operation_executor.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/main_thread_rpc.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/trace_inspector.hpp"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp/inspect")
    endif()
    if(TARGET pulp-inspect-sample-region-runtime)
        install(FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_sample_region_target.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_sample_region_read_executor.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_sample_region_edit_executor.hpp"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp/inspect")
    endif()
    if(TARGET pulp-inspect-standalone-runtime)
        install(FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_standalone_host.hpp"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp/inspect")
    endif()
    if(TARGET pulp-inspect-agent-toolkit)
        install(FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_agent_toolkit.hpp"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp/inspect")
    endif()
    if(TARGET pulp-inspect-authoring)
        install(FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/tweak_store.hpp"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp/inspect")
    endif()
    if(TARGET pulp-inspect-telemetry)
        install(FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/value_channel_telemetry_broker.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_telemetry_tap.hpp"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp/inspect")
    endif()
    # The Motion executor header declares only the factory's config types; a
    # host composed without Motion includes it and links no Motion code.
    if(TARGET pulp-inspect-installed-host-runtime)
        install(FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_host_observability_bundle.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_installed_host.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/control_motion_executor.hpp"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp/inspect")
    endif()
endif()

# SDK license + third-party attribution.
#
# The rules above install third-party headers and archives into the SDK tree —
# VST3, CLAP, AudioUnitSDK, LV2, Yoga, yaml-cpp, Highway, mbedTLS, SDL3,
# SheenBidi. That is redistribution. MIT conditions it on shipping the
# copyright and permission notice with "all copies or substantial portions of
# the Software"
# (Apache-2.0 §4 likewise requires the license text and any NOTICE). Without
# these two files the installed SDK carried none: a `cmake --install` tree held
# 218 files of third-party code and zero attribution, and every plugin that
# vendors the SDK inherited that.
#
# Installed at the SDK root, next to version.txt, so they are visible the
# moment the tree is unpacked rather than buried in share/doc.
install(FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE.md"
    "${CMAKE_CURRENT_SOURCE_DIR}/NOTICE.md"
    DESTINATION "."
)

# Capability-control walkthroughs are generated from one corpus and use only
# installed `pulp` / MCP surfaces. Shipping them with the selected SDK makes the
# clean-machine path independent of a Pulp source checkout.
install(FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/capability-control/control-examples.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/capability-control/README.md"
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/capability-control/generated/mcp-tools.jsonl"
    DESTINATION "share/pulp/capability-control")
install(PROGRAMS
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/capability-control/generated/cli-walkthrough.sh"
    DESTINATION "share/pulp/capability-control")

# `pulp ship` in an SDK consumer project has no source checkout to take these
# from: the unattended-signing preflight that `ship sign` and `ship doctor` run,
# and the default codesign entitlements. The CLI resolves them from the
# project's selected SDK under share/pulp/ship.
install(PROGRAMS
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/ensure_signing_ready.sh"
    DESTINATION "share/pulp/ship")
install(FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/ship/templates/entitlements.plist"
    DESTINATION "share/pulp/ship")

# Stable machine-readable GPU health contracts. Installed CLI and MCP
# consumers need the exact versioned shapes selected by their SDK, not a
# floating documentation URL or an inferred response.
set(_pulp_gpu_health_contracts
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/contracts/gpu-health-result-v1.schema.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/contracts/gpu-health-result-v2.schema.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/contracts/gpu-health-read-result-v1.schema.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/contracts/gpu-health-run-attestation-v1.schema.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/contracts/gpu-health-run-attestation-verification-v1.schema.json")
foreach(_pulp_gpu_health_contract IN LISTS _pulp_gpu_health_contracts)
    if(NOT EXISTS "${_pulp_gpu_health_contract}")
        message(FATAL_ERROR
            "Required GPU health contract is missing: ${_pulp_gpu_health_contract}")
    endif()
endforeach()
install(FILES ${_pulp_gpu_health_contracts}
    DESTINATION "share/pulp/contracts")
unset(_pulp_gpu_health_contract)
unset(_pulp_gpu_health_contracts)

# The verifier imports only these adjacent, source-owned modules. Install the
# closed bundle together so consumers can bind every executable artifact.
install(PROGRAMS
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/verify_gpu_health_run_attestation.py"
    DESTINATION "share/pulp/gpu-health-run-attestation-verifier")
install(FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/gpu_health_contract.py"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/json_schema_lite.py"
    DESTINATION "share/pulp/gpu-health-run-attestation-verifier")

# Closed schema for independently authored same-trace Perfetto UI review.
# This is a structural evidence contract, not terminal acceptance authority.
set(_pulp_gpu_trace_human_review_schema
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/contracts/gpu-trace-human-review-v1.schema.json")
if(NOT EXISTS "${_pulp_gpu_trace_human_review_schema}")
    message(FATAL_ERROR
        "Required GPU trace human-review schema is missing: ${_pulp_gpu_trace_human_review_schema}")
endif()
install(FILES "${_pulp_gpu_trace_human_review_schema}"
    DESTINATION "share/pulp/contracts")
unset(_pulp_gpu_trace_human_review_schema)

# Stable machine-readable numeric GPU probe result contract. Keep this next to
# the health contract so installed CLI/MCP consumers can validate evidence
# without a Pulp source checkout.
set(_pulp_gpu_probe_result_schema
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/contracts/gpu-probe-result-v1.schema.json")
if(NOT EXISTS "${_pulp_gpu_probe_result_schema}")
    message(FATAL_ERROR
        "Required GPU probe result schema is missing: ${_pulp_gpu_probe_result_schema}")
endif()
install(FILES "${_pulp_gpu_probe_result_schema}"
    DESTINATION "share/pulp/contracts")
unset(_pulp_gpu_probe_result_schema)

# The canonical GPU recipe catalog and its closed schema remain inspectable in
# an installed SDK. pulp-cpp embeds these exact catalog bytes for standalone
# CLI releases; this installed copy is the data interchange surface.
set(_pulp_gpu_recipe_catalog_files
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/status/gpu-recipes.yaml"
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/status/gpu-recipes.schema.json")
foreach(_pulp_gpu_recipe_catalog_file IN LISTS _pulp_gpu_recipe_catalog_files)
    if(NOT EXISTS "${_pulp_gpu_recipe_catalog_file}")
        message(FATAL_ERROR
            "Required GPU recipe catalog file is missing: ${_pulp_gpu_recipe_catalog_file}")
    endif()
endforeach()
install(FILES ${_pulp_gpu_recipe_catalog_files}
    DESTINATION "share/pulp"
    COMPONENT gpu-recipe-catalog)
unset(_pulp_gpu_recipe_catalog_file)
unset(_pulp_gpu_recipe_catalog_files)

# Pinned native Three.js ESM runtime. Keep the upstream directory layout intact:
# Pulp's V8 module resolver maps these exact specifiers and installed consumers
# must not fall back to a test-only FetchContent checkout.
if(PULP_HAS_THREEJS)
    set(_pulp_threejs_install_root "share/pulp/threejs")
    foreach(_pulp_threejs_runtime_file IN LISTS PULP_THREEJS_RUNTIME_FILES)
        get_filename_component(_pulp_threejs_runtime_subdir
            "${_pulp_threejs_runtime_file}" DIRECTORY)
        if(_pulp_threejs_runtime_subdir STREQUAL "")
            set(_pulp_threejs_runtime_destination
                "${_pulp_threejs_install_root}")
        else()
            set(_pulp_threejs_runtime_destination
                "${_pulp_threejs_install_root}/${_pulp_threejs_runtime_subdir}")
        endif()
        install(FILES
            "${PULP_THREEJS_RUNTIME_DIR}/${_pulp_threejs_runtime_file}"
            DESTINATION "${_pulp_threejs_runtime_destination}"
            COMPONENT threejs-runtime)
    endforeach()
    install(FILES "${PULP_THREEJS_RUNTIME_MANIFEST}"
        DESTINATION "${_pulp_threejs_install_root}"
        COMPONENT threejs-runtime)
    unset(_pulp_threejs_runtime_destination)
    unset(_pulp_threejs_runtime_file)
    unset(_pulp_threejs_runtime_subdir)
    unset(_pulp_threejs_install_root)
endif()

# Versioned DPR experiment evidence contract. This is an evidence envelope,
# not a rendering policy: installed automation needs the exact contract to
# validate trial records without a source checkout.
set(_pulp_gpu_dpr_experiment_schemas
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/contracts/gpu-dpr-corpus-v2-template.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/contracts/gpu-dpr-experiment-v1.schema.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/contracts/gpu-dpr-experiment-v2.schema.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/contracts/gpu-dpr-live-verification-v1.schema.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/contracts/gpu-vellum-package-terminal-v1.schema.json")
foreach(_pulp_gpu_dpr_experiment_schema IN LISTS _pulp_gpu_dpr_experiment_schemas)
    if(NOT EXISTS "${_pulp_gpu_dpr_experiment_schema}")
        message(FATAL_ERROR
            "Required GPU DPR experiment schema is missing: ${_pulp_gpu_dpr_experiment_schema}")
    endif()
endforeach()
install(FILES ${_pulp_gpu_dpr_experiment_schemas}
    DESTINATION "share/pulp/contracts")
unset(_pulp_gpu_dpr_experiment_schema)
unset(_pulp_gpu_dpr_experiment_schemas)

# DSP capability registry.
#
# Ships the committed snapshot so a downstream consumer can discover the SDK's
# DSP capability surface WITHOUT a Pulp source checkout. Forge is the motivating
# case: it hand-maintains its own effect-node registry against these catalogs,
# and when Pulp's modulation nodes grew 21 runtime controls, nothing reconciled
# the two — the drift was found by a Forge-side contract test, one repository
# downstream and one merge late. Reading `share/pulp/dsp-capabilities.json` from
# $PULP_SDK_DIR lets a consumer diff its own coverage against the SDK it is
# actually built against.
#
# The snapshot is generated, and `pulp dsp capabilities --check` keeps it honest
# in Pulp's own CI, so what installs here is the same artifact that gate proves
# fresh — not a second copy that can rot.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/docs/status/dsp-capabilities.json")
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/docs/status/dsp-capabilities.json"
            DESTINATION "share/pulp")
endif()

# Public multi-domain capabilities for agents and downstream generators. This
# is intentionally separate from forge-catalog.json: it owns public symbols,
# lifecycle, and RT facts while the Forge catalog remains the numeric node
# realization authority.
set(_pulp_agent_capability_snapshot
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/status/agent-capabilities.json")
set(_pulp_agent_capability_schema
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/status/agent-capabilities.schema.json")
set(_pulp_agent_capability_handoff_schema
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/status/agent-capability-handoff.schema.json")
if(NOT EXISTS "${_pulp_agent_capability_snapshot}"
        OR NOT EXISTS "${_pulp_agent_capability_schema}"
        OR NOT EXISTS "${_pulp_agent_capability_handoff_schema}")
    message(FATAL_ERROR
        "Required agent capability contract artifact is missing.\n"
        "Regenerate it with `python3 tools/scripts/agent_capability_manifest.py --write`.")
endif()
install(FILES
    "${_pulp_agent_capability_snapshot}"
    "${_pulp_agent_capability_schema}"
    "${_pulp_agent_capability_handoff_schema}"
    DESTINATION "share/pulp")
unset(_pulp_agent_capability_snapshot)
unset(_pulp_agent_capability_schema)
unset(_pulp_agent_capability_handoff_schema)

# Routing-only authority navigator. The registry points at the native owners
# above and at source-only maintenance authorities without copying their rows.
set(_pulp_authority_navigation
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/status/authority-navigation.json")
set(_pulp_authority_navigation_schema
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/status/authority-navigation.schema.json")
if(NOT EXISTS "${_pulp_authority_navigation}"
        OR NOT EXISTS "${_pulp_authority_navigation_schema}")
    message(FATAL_ERROR "Required authority navigation registry or schema is missing.")
endif()
install(FILES
    "${_pulp_authority_navigation}"
    "${_pulp_authority_navigation_schema}"
    DESTINATION "share/pulp")
unset(_pulp_authority_navigation)
unset(_pulp_authority_navigation_schema)

# SDK version file
file(WRITE "${CMAKE_BINARY_DIR}/version.txt" "${PROJECT_VERSION}\n")
install(FILES "${CMAKE_BINARY_DIR}/version.txt" DESTINATION ".")

# SDK build-type marker.
#
# Records the CMAKE_BUILD_TYPE the SDK was built with so PulpConfig.cmake
# can refuse — or at least loudly warn — when a downstream plugin tries
# to consume a Debug-built Pulp SDK. Debug-built Skia + audio framework
# blow real-time deadlines on every reasonable host, so consumers who
# stumble into this on a local checkout deserve a clear "this SDK
# install is unusable for plugin work" message instead of a silently
# unusable plugin that drops audio.
#
# Multi-config generators (Visual Studio, Xcode) don't have a single
# CMAKE_BUILD_TYPE at configure time; the install step picks one via
# `cmake --install --config <Type>`. In that case CMAKE_BUILD_TYPE is
# empty here and the guard in PulpConfig.cmake.in falls back to
# "unknown" — which it interprets as "trust the user, do not warn".
file(WRITE "${CMAKE_BINARY_DIR}/sdk_build_type.txt"
     "${CMAKE_BUILD_TYPE}\n")
install(FILES "${CMAKE_BINARY_DIR}/sdk_build_type.txt" DESTINATION ".")

# Capture fallback provenance for installs where Git is unavailable.
# The generated install script refreshes it from the checkout when Git is present.
find_package(Git REQUIRED)
execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${PULP_ROOT_DIR}" rev-parse HEAD
    OUTPUT_VARIABLE PULP_SOURCE_INSTALL_SHA OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE _pulp_source_install_sha_result ERROR_QUIET)
execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${PULP_ROOT_DIR}" status --porcelain --untracked-files=no
    OUTPUT_VARIABLE _pulp_source_install_status OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE _pulp_source_install_status_result ERROR_QUIET)
string(LENGTH "${PULP_SOURCE_INSTALL_SHA}" _pulp_source_install_sha_length)
if(NOT _pulp_source_install_sha_result EQUAL 0 OR
   NOT _pulp_source_install_sha_length EQUAL 40 OR
   NOT PULP_SOURCE_INSTALL_SHA MATCHES "^[0-9a-f]+$" OR
   NOT _pulp_source_install_status_result EQUAL 0)
    message(FATAL_ERROR "Pulp source install provenance: unable to resolve checkout identity")
endif()
if(_pulp_source_install_status STREQUAL "")
    set(PULP_SOURCE_INSTALL_DIRTY false)
else()
    set(PULP_SOURCE_INSTALL_DIRTY true)
endif()
if(PULP_DEV_BRIDGE_EXEC)
    set(PULP_SOURCE_INSTALL_BRIDGE_EXEC true)
else()
    set(PULP_SOURCE_INSTALL_BRIDGE_EXEC false)
endif()
# A source-install SDK is intentionally non-distributable, but its target
# architecture still matters: a native ARM64 archive must never be consumed
# by an ARM64EC/ARM64X plugin just because both builds run on Windows ARM.
# Record the actual target identity so PulpConfig.cmake can reject that mix
# before any consumer target is created.
if(WIN32)
    # Keep this source-install marker self-contained: the installed-header
    # parity checker intentionally permits only the two package-helper
    # includes in this file.  Mirror the canonical target selection here so
    # source installs record the actual generator/compiler ABI without adding
    # another install-time include.
    string(TOUPPER "${CMAKE_GENERATOR_PLATFORM}" _pulp_source_install_platform)
    string(TOUPPER "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}" _pulp_source_install_compiler_arch)
    if(_pulp_source_install_platform MATCHES "(^|,)ARM64EC(,|$)"
       OR _pulp_source_install_compiler_arch STREQUAL "ARM64EC")
        set(_pulp_source_install_arch "arm64ec-win")
    elseif(_pulp_source_install_platform MATCHES "(^|,)ARM64X(,|$)"
           OR _pulp_source_install_compiler_arch STREQUAL "ARM64X")
        set(_pulp_source_install_arch "arm64x-win")
    elseif(_pulp_source_install_platform MATCHES "(^|,)ARM64(,|$)"
           OR _pulp_source_install_compiler_arch STREQUAL "ARM64")
        set(_pulp_source_install_arch "arm64-win")
    elseif(_pulp_source_install_platform MATCHES "(^|,)(X64|AMD64)(,|$)"
           OR _pulp_source_install_compiler_arch MATCHES "^(X64|AMD64)$"
           OR CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64|x64)$")
        set(_pulp_source_install_arch "x86_64-win")
    else()
        set(_pulp_source_install_arch "x86-win")
    endif()
    # PulpStampSourceInstall normalizes the architecture, so these stay the
    # canonical Windows names (windows-arm64, windows-x64, ...).
    set(PULP_SOURCE_INSTALL_OS "windows")
    string(REGEX REPLACE "-win$" "" PULP_SOURCE_INSTALL_ARCH "${_pulp_source_install_arch}")
    if(PULP_SOURCE_INSTALL_ARCH STREQUAL "x86")
        # The unclassified fallback keeps its historical windows-x86-win name.
        set(PULP_SOURCE_INSTALL_ARCH "x86-win")
    endif()
    unset(_pulp_source_install_arch)
    unset(_pulp_source_install_platform)
    unset(_pulp_source_install_compiler_arch)
elseif(ANDROID)
    # The ABI name (arm64-v8a, armeabi-v7a, x86, x86_64), never the processor.
    set(PULP_SOURCE_INSTALL_OS "android")
    set(PULP_SOURCE_INSTALL_ARCH "${CMAKE_ANDROID_ARCH_ABI}")
    if(PULP_SOURCE_INSTALL_ARCH STREQUAL "")
        set(PULP_SOURCE_INSTALL_ARCH "unknown")
    endif()
elseif(IOS OR PULP_IOS)
    set(PULP_SOURCE_INSTALL_OS "ios")
    if(CMAKE_OSX_ARCHITECTURES MATCHES "(^|;)x86_64(;|$)")
        set(PULP_SOURCE_INSTALL_ARCH "x86_64")
    else()
        set(PULP_SOURCE_INSTALL_ARCH "arm64")
    endif()
elseif(APPLE)
    # Every listed architecture; two distinct ones stamp darwin-universal.
    set(PULP_SOURCE_INSTALL_OS "darwin")
    set(PULP_SOURCE_INSTALL_ARCH "${CMAKE_OSX_ARCHITECTURES}")
elseif(UNIX)
    set(PULP_SOURCE_INSTALL_OS "linux")
    set(PULP_SOURCE_INSTALL_ARCH "")
else()
    set(PULP_SOURCE_INSTALL_OS "unknown")
    set(PULP_SOURCE_INSTALL_ARCH "")
endif()
# With no explicit target architecture, the target processor (then the
# host's) is the architecture: a native Intel Mac or arm64 Linux box.
if(PULP_SOURCE_INSTALL_ARCH STREQUAL "")
    set(PULP_SOURCE_INSTALL_ARCH "${CMAKE_SYSTEM_PROCESSOR}")
endif()
if(PULP_SOURCE_INSTALL_ARCH STREQUAL "")
    set(PULP_SOURCE_INSTALL_ARCH "${CMAKE_HOST_SYSTEM_PROCESSOR}")
endif()
configure_file("${PULP_ROOT_DIR}/tools/cmake/PulpStampSourceInstall.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/PulpStampSourceInstall.cmake" @ONLY)
install(SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/PulpStampSourceInstall.cmake")

# CMake config files for find_package(Pulp)
install(EXPORT PulpTargets
    FILE PulpTargets.cmake
    NAMESPACE Pulp::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Pulp
)

include(CMakePackageConfigHelpers)
write_basic_package_version_file(
    "${CMAKE_BINARY_DIR}/PulpConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)

# Whether PulpConfig verifies the installed Three.js runtime and its AUv3 build
# assets. A Vellum-mode SDK ships no web-compat shim (a core/view script), and
# nothing it builds consumes the runtime, so it does not advertise one.
set(PULP_SDK_HAS_THREEJS_RUNTIME "${PULP_HAS_THREEJS}")
if(PULP_SDK_UI_FROM_VELLUM)
    set(PULP_SDK_HAS_THREEJS_RUNTIME FALSE)
endif()

configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpConfig.cmake.in"
    "${CMAKE_BINARY_DIR}/PulpConfig.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Pulp
)

install(FILES
    "${CMAKE_BINARY_DIR}/PulpConfig.cmake"
    "${CMAKE_BINARY_DIR}/PulpConfigVersion.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpAAX.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpAppIcon.cmake"
    # Included by PulpUtils.cmake: pulp_add_sparkle() for standalone apps.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpSparkle.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpEmbedData.cmake"
    # Included by PulpAppTargets.cmake: pulp_add_wgsl_shaders().
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpWgslShaders.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpFonts.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpGenerateMacIcns.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpGenerateWindowsIcon.ps1"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpLinkFontconfig.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpUtils.cmake"
    # Included by PulpUtils.cmake (_pulp_find_pluginval).
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpFindPluginval.cmake"

    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpUiAssets.cmake"
    # Included by PulpUtils.cmake: pulp_add_plugin(... UI <package>).
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpEditorPackage.cmake"
    # Included by generated --ui vellum projects.
    "${CMAKE_CURRENT_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumEditorPackage.cmake"
    # Included by PulpUtils.cmake: pulp_add_js_bytecode().
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpJsBytecode.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpInstall.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpReload.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpMidiTuning.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpPluginMetadata.cmake"
    # PulpUtils.cmake includes PulpBuildInfo.cmake, which resolves the
    # build-time finalize script relative to its own directory.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpBuildInfo.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpFinalizeBuildInfo.cmake"
    # Included by PulpUtils.cmake: ThirdPartyNotices files in plug-in bundles.
    # It measures an installed consumer's closure with PulpConsumerClosure.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpThirdPartyNotices.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpConsumerClosure.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpDevSharedUi.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpPluginFormats.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpWindowsTargetArch.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpWindowsArm64Ec.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpWindowsArm64EcProvider.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpGpuProvider.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpPortable.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpBundleRelocatable.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpAuv3.cmake"
    # Included by PulpAuv3.cmake for the per-engine entitlement fragments.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpAuv3Entitlements.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpIosHostApp.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpAppTargets.cmake"
    # Included by PulpAppTargets.cmake, so an installed SDK without it fails
    # the include() outright rather than silently losing the function.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpDocumentTypes.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpInspectorShipping.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpControlShipping.cmake"
    # Read by pulp_control_agent_toolkit_declaration() beside its module.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/control_agent_toolkit_operations.json.in"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/check_inspector_shipping_artifact.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/check_control_shipping_artifact.cmake"
    # Read by check_control_shipping_artifact.cmake relative to its own
    # directory: the one forbidden-marker list and the scanner over it.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpReleaseArtifactScan.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/release_artifact_forbidden.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/install_control_host.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/remove_control_host.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpPlugin.cmake"
    # Included by PulpUtils.cmake; resolves the fingerprint installed below
    # relative to its own directory.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpReactRuntime.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpPlatformConfig.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpMinOs.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpMacosArchiveFloor.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpPkgConfigImports.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpSdkGuards.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpSdkProvenance.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpWebGpuImportedTarget.cmake"
    # Resolved by PulpWebGpuImportedTarget.cmake relative to its own directory,
    # so it must land beside it in the installed SDK too — a consumer that can
    # stage sidecars but cannot verify them is exactly the gap WAH-3 closes.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpRuntimeStaging.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpStageMachOLinkedRuntime.cmake"
    # Resolved by PulpRuntimeStaging.cmake relative to its own directory, so it
    # must land beside it — a consumer that can stage sidecars but not verify
    # them is exactly the gap WAH-3 closes.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpVerifyRuntimeStaging.cmake"
    # Included by PulpConfig.cmake to find the gpu-runtime package beside the SDK.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpGpuRuntimeRecord.cmake"
    # Included by PulpConfig.cmake for the Vellum-backed UI target names.
    "${CMAKE_CURRENT_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumUiCompat.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/FindSkia.cmake"
    # Included by FindSkia.cmake relative to its own directory.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpSkiaDawnProvider.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpSkiaIcuData.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpLinkObjects.cmake"
    # Compiled by FindSkia.cmake in every Windows consumer.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/windows_std_exceptions.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpInfoPlist.aax.in"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpInfoPlist.au.in"
    # Every plist template a format helper can reach must ship. PulpPluginFormats
    # selects them with `elseif(EXISTS ...)`, so one left out of this list does
    # not error — the helper silently falls through and the bundle is built with
    # an empty CFBundleIdentifier and type APPL. That is invisible until a host
    # rejects the plugin or codesign names it `<name>-<hash>`.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpInfoPlist.clap.in"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpInfoPlist.vst3.in"
    # App-bundle plist template resolved by PulpDocumentTypes.cmake relative to
    # its own directory, so it must land beside it in the installed SDK too.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpInfoPlist.standalone.in"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Pulp
)

# The @pulp/react runtime fingerprint pulp_check_vendored_react_runtime()
# compares an app's vendored runtime.js against. Without it the check reports
# that it could not run rather than passing.
install(FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/packages/pulp-react/runtime-fingerprint.json"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Pulp
    RENAME pulp-react-runtime-fingerprint.json
)

# Ship the min-OS floor data next to PulpMinOs.cmake so a find_package(Pulp)
# consumer resolves the SAME floor Pulp's own build did. Without this file the
# consumer-side PulpMinOs.cmake finds no min_os.json and cannot pin, so the
# plugin would silently inherit the build host's OS floor.
install(FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/deps/min_os.json"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Pulp
)

# pulp_add_binary_data resolves its Python encoder via
# ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/scripts/encode_binary_data.py — i.e.
# adjacent to whichever PulpUtils.cmake is sourced. That works in the
# source tree (tools/cmake/PulpUtils.cmake → tools/cmake/scripts/…) and
# must keep working in the installed tree (lib/cmake/Pulp/PulpUtils.cmake
# → lib/cmake/Pulp/scripts/…). Install the encoder alongside PulpUtils.cmake
# so find_package(Pulp) consumers can use the function.
install(FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/scripts/encode_binary_data.py"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/scripts/embed_wgsl.py"
    # pulp_add_js_bytecode() builds its generator from this source against
    # the installed Pulp libraries, so the bytecode matches the product's engine.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/scripts/pulp_js_bytecode_main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/scripts/check_portable_binary.py"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/scripts/check_bundle_relocatable.py"
    # PulpDevSharedUi.cmake runs this as the linker launcher next to itself.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/scripts/pulp_dev_shared_link.sh"
    # PulpSkiaIcuData.cmake resolves the ICU data trimmer next to itself.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/scripts/icu_data_subset.py"
    # FindSkia's Windows ARM64EC provider guard resolves this beside the
    # installed CMake helpers.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/windows/validate_arm64ec_provider.py"
    # G3 universal-build arch/signature gate. pulp_validate_bundle_architectures
    # (PulpBundleRelocatable.cmake) resolves this next to itself, so ship it in
    # lib/cmake/Pulp/scripts too — the authoritative copy lives at
    # tools/scripts/check_bundle_architectures.py.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/check_bundle_architectures.py"
    # pulp_add_ios_auv3() consumes these at downstream build time when the
    # installed SDK advertises its verified Three.js runtime.
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/scripts/bundle_threejs_for_jsc.mjs"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Pulp/scripts
)
# The Three.js shim is a core/view script, which PULP_UI_FROM_VELLUM_IN_TREE
# leaves out.
if(NOT PULP_UI_FROM_VELLUM_IN_TREE)
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/core/view/js/web-compat-three-shim.js"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Pulp/scripts)
endif()

# Templates for standalone project scaffolding
install(DIRECTORY tools/templates/
    DESTINATION templates
    PATTERN "*.template"
)
install(DIRECTORY templates/ios-auv3
    DESTINATION templates
)

# Header-only third-party deps referenced by installed public headers
install(DIRECTORY "${choc_SOURCE_DIR}/choc"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
)

if(DEFINED SDL3_SOURCE_DIR AND EXISTS "${SDL3_SOURCE_DIR}/include/SDL3")
    install(DIRECTORY "${SDL3_SOURCE_DIR}/include/SDL3"
        DESTINATION external/SDL3/include
    )
    if(EXISTS "${SDL3_SOURCE_DIR}/include/build_config")
        install(DIRECTORY "${SDL3_SOURCE_DIR}/include/build_config"
            DESTINATION external/SDL3/include
        )
    endif()
endif()
if(DEFINED SDL3_BINARY_DIR AND EXISTS "${SDL3_BINARY_DIR}/include-revision/SDL3")
    install(DIRECTORY "${SDL3_BINARY_DIR}/include-revision/SDL3"
        DESTINATION external/SDL3/include
    )
endif()

# Format SDK headers (CLAP, LV2 — MIT/ISC compatible)
if(PULP_HAS_CLAP)
    install(DIRECTORY "${clap_SOURCE_DIR}/include/clap"
        DESTINATION external/clap/include
    )
endif()
if(PULP_HAS_LV2)
    install(DIRECTORY "${lv2_SOURCE_DIR}/include/lv2"
        DESTINATION external/lv2/include
    )
endif()
if(PULP_HAS_VST3)
    install(DIRECTORY
        "${VST3_SDK_DIR}/base"
        "${VST3_SDK_DIR}/pluginterfaces"
        "${VST3_SDK_DIR}/public.sdk"
        DESTINATION external/vst3sdk
        FILES_MATCHING PATTERN "*.h"
    )
    install(FILES
        "${VST3_SDK_DIR}/public.sdk/source/main/dllmain.cpp"
        "${VST3_SDK_DIR}/public.sdk/source/main/linuxmain.cpp"
        "${VST3_SDK_DIR}/public.sdk/source/main/macmain.cpp"
        "${VST3_SDK_DIR}/public.sdk/source/main/moduleinit.cpp"
        "${VST3_SDK_DIR}/public.sdk/source/main/pluginfactory.cpp"
        DESTINATION external/vst3sdk/public.sdk/source/main
    )
endif()
if(PULP_HAS_AUSDK)
    install(DIRECTORY "${AUSDK_DIR}/include/AudioUnitSDK"
        DESTINATION external/AudioUnitSDK/include
    )
endif()

# Helper sources needed by installed-SDK plugin targets. These are shared by
# the unified PulpUtils.cmake implementation when it is used from find_package.
#
# au_view_controller_mac.mm is the macOS AUv3 principal-class view controller
# (PulpAUMacViewController), referenced by PulpAuv3.cmake's macOS framework
# target. Without it, an installed-SDK consumer that calls
# pulp_add_plugin(FORMATS AUv3 ...) on macOS fails at configure time because
# _PULP_FORMAT_SOURCE_DIR/au_view_controller_mac.mm doesn't exist in the SDK
# tree (only au_view_controller_ios.mm was being shipped). This is the SDK
# packaging fix tracked in the Linux/macOS Chainer gap-closure plan.
install(FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/core/format/src/aax_runtime.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/format/src/aax_midi_node.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/format/src/aax_effect_gui.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/format/src/aax_native_view_mac.mm"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/format/src/au_adapter.mm"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/format/src/au_audio_unit.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/format/src/au_entry.mm"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/format/src/au_v2_cocoa_view.mm"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/format/src/au_v2_contract_view.mm"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/format/src/au_v3_contract_view.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/format/src/au_v3_contract_view.mm"
    "${CMAKE_CURRENT_SOURCE_DIR}/integrations/legacy-platform-hosts/ios/src/au_view_controller_ios.mm"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/format/src/au_view_controller_mac.mm"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/format/src/vst3_plug_view.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/format/src/vst3_no_editor.cpp"
    DESTINATION src/pulp/format
)

# Optional MIDI tuning provider wrappers used by installed-SDK consumers via
# pulp_enable_midi_tuning_provider(). The third-party packages remain opt-in
# through `pulp add`; these tiny wrapper sources are Pulp-owned glue.
install(FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/core/midi/src/mts_esp_tuning.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/midi/src/scala_tuning.cpp"
    DESTINATION src/pulp/midi
)

# Linux Skia compatibility source used by FindSkia.cmake when a prebuilt Skia
# archive references Chromium raw_ptr / PartitionAlloc support symbols without
# shipping a PartitionAlloc archive. Installed SDK consumers need the same
# source because they link the installed Skia archives through find_package(Pulp).
if(NOT PULP_UI_FROM_VELLUM_IN_TREE)
    install(FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/core/canvas/src/skia_chromium_raw_ptr_compat.cpp"
        DESTINATION src/pulp/canvas
    )
endif()

# macOS view/window/accessibility Objective-C cluster. _pulp_apply_view_mac_objc_suffix()
# (PulpUtils.cmake) compiles a per-binary copy of these into each shipped plug-in /
# app so two Pulp binaries in one host don't register colliding ObjC class names.
# It probes `src/pulp/view/platform/mac` in an installed SDK, so ship the cluster
# there — otherwise an installed-SDK consumer silently falls back to pulp-view-core's
# shared fixed-name copies and the cross-plug-in class collision returns. The
# private headers (pulp_mac_objc_names.h, mac_gpu_host_config.h + the window_host_mac split headers) ship
# alongside because the .mm include them by relative path. Not in
# PULP_UI_FROM_VELLUM_IN_TREE: the cluster is Pulp's own window host, which that
# mode leaves out, and a plug-in must not compile it beside Vellum's.
if(APPLE AND NOT PULP_UI_FROM_VELLUM_IN_TREE)
    install(FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/app_menu_mac.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/app_menu_mac.mm"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/pulp_mac_objc_names.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/mac_gpu_host_config.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/window_host_mac.mm"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/window_host_mac_lifecycle.mm"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/window_host_mac_metal_view.mm"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/window_host_mac_capture.mm"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/window_host_mac_geometry.mm"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/window_host_mac_open_documents.mm"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/window_host_mac_text_input.mm"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/window_host_mac_capture.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/window_host_mac_internal.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/window_host_mac_lifecycle.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/window_host_mac_metal_view.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/window_host_mac_open_documents.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/window_host_mac_view.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/mac_text_input_ranges.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/plugin_view_host_mac_view.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/plugin_view_host_mac.mm"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/plugin_view_host_mac_script_keys.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/plugin_view_host_mac_text_input.mm"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/drag_drop_mac.mm"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/drag_drop_mac_internal.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/plugin_view_host_mac_drag.mm"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/accessibility_mac_host_lifetime.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/accessibility_mac_host_lifetime.mm"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/accessibility_mac.mm"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/platform/mac/text_accessibility_macos.mm"
        DESTINATION src/pulp/view/platform/mac
    )
    # plugin_view_host_mac.mm includes the private core/view/src/pending_resize.hpp
    # as "../../src/pending_resize.hpp"; from src/pulp/view/platform/mac that
    # resolves to src/pulp/view/src.
    install(FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/core/view/src/pending_resize.hpp"
        DESTINATION src/pulp/view/src
    )
    # Shared macOS render ObjC source (metal_surface_mac.mm), compiled per-binary
    # by _pulp_apply_view_mac_objc_suffix() so its PulpMetalSurfaceView (the
    # GPU-surface NSView) doesn't collide across plug-ins. The
    # helper probes src/pulp/render in an installed SDK; ship the source + the
    # render names header it includes there.
    install(FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/core/render/src/pulp_render_objc_names.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/render/src/metal_surface_mac.mm"
        DESTINATION src/pulp/render
    )
endif()

if(PULP_HAS_WEBGPU AND DEFINED WEBGPU_RUNTIME_LIB AND TARGET webgpu)
    install(IMPORTED_RUNTIME_ARTIFACTS webgpu
        DESTINATION ${CMAKE_INSTALL_LIBDIR}
    )

    get_filename_component(_pulp_webgpu_lib_dir "${WEBGPU_RUNTIME_LIB}" DIRECTORY)
    get_filename_component(_pulp_webgpu_root "${_pulp_webgpu_lib_dir}" DIRECTORY)

    if(DEFINED FETCHCONTENT_SOURCE_DIR_WEBGPU
       AND EXISTS "${FETCHCONTENT_SOURCE_DIR_WEBGPU}/wgpu-native/include")
        install(DIRECTORY "${FETCHCONTENT_SOURCE_DIR_WEBGPU}/wgpu-native/include/"
            DESTINATION external/webgpu/include
        )
    endif()

    if(EXISTS "${_pulp_webgpu_root}/include")
        install(DIRECTORY "${_pulp_webgpu_root}/include/"
            DESTINATION external/webgpu/include
        )
    endif()

    # Install the wgpu_native import library alongside the runtime DLL.
    #
    # The WebGPU-distribution CMake sets WGPU_IMPLIB as a local variable
    # inside FetchWgpuNativePrecompiled.cmake, so by the time execution
    # returns to this file the variable is out of scope — the original
    # guard `if(DEFINED WGPU_IMPLIB ...)` always evaluated to FALSE and
    # the .lib was silently skipped from the SDK. That's why scaffolded
    # Windows plugins fail with "IMPORTED_IMPLIB not set for imported
    # target 'webgpu'".
    #
    # Read the path from the imported target directly. Prefer the
    # config-specific property (some WebGPU-distribution versions only
    # populate IMPORTED_IMPLIB_RELEASE) and fall back to the plain
    # IMPORTED_IMPLIB.
    if(WIN32)
        set(_pulp_wgpu_implib_src "")
        get_target_property(_pulp_wgpu_implib_release webgpu IMPORTED_IMPLIB_RELEASE)
        get_target_property(_pulp_wgpu_implib_plain webgpu IMPORTED_IMPLIB)
        if(_pulp_wgpu_implib_release AND EXISTS "${_pulp_wgpu_implib_release}")
            set(_pulp_wgpu_implib_src "${_pulp_wgpu_implib_release}")
        elseif(_pulp_wgpu_implib_plain AND EXISTS "${_pulp_wgpu_implib_plain}")
            set(_pulp_wgpu_implib_src "${_pulp_wgpu_implib_plain}")
        elseif(DEFINED WGPU_IMPLIB AND EXISTS "${WGPU_IMPLIB}")
            # Legacy fallback for older WebGPU-distribution versions.
            set(_pulp_wgpu_implib_src "${WGPU_IMPLIB}")
        endif()
        if(_pulp_wgpu_implib_src)
            install(FILES "${_pulp_wgpu_implib_src}"
                DESTINATION ${CMAKE_INSTALL_LIBDIR}
            )
        else()
            message(WARNING
                "Pulp: could not locate wgpu_native.lib for the Windows SDK "
                "install. Downstream plugins will fail to link against webgpu. "
                "Check that the webgpu imported target has IMPORTED_IMPLIB set.")
        endif()
        unset(_pulp_wgpu_implib_src)
        unset(_pulp_wgpu_implib_release)
        unset(_pulp_wgpu_implib_plain)
    endif()
endif()

if(PULP_HAS_SKIA)
    # Ship the Skia tree the build actually linked against — including the
    # prebuilt static libs (build/<plat>-gpu/lib/Release/*.a) consumers need to
    # link Pulp::view/render. FindSkia sets SKIA_DIR to the in-tree default on a
    # normal checkout, or to an out-of-tree cache when -DSKIA_DIR/$SKIA_DIR is
    # used (e.g. a worktree whose external/skia-build holds only headers). Using
    # the resolved SKIA_DIR makes the installed SDK self-contained either way.
    if(SKIA_DIR AND EXISTS "${SKIA_DIR}")
        pulp_install_skia_tree("${SKIA_DIR}")
    else()
        install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/external/skia-build"
            DESTINATION external
            PATTERN ".skia-source-archive.zip" EXCLUDE
        )
    endif()
endif()

# Enforce the same reusable-SDK boundary against the actual staged prefix that
# `cmake --install` produced. The source-selftest cannot catch an install rule
# that copies a product tree or drops an inventoried header after checkout.
#
# This is a function rather than an immediate install(SCRIPT) call so the top
# level can register it after late metadata installs such as forge-catalog.json.
function(_pulp_write_sdk_public_surface_context output)
    set(_mode "source")
    set(_dropped "")
    set(_generated "")
    set(_adapters "")
    set(_installed_headers "")
    set(_include_dir "${CMAKE_INSTALL_INCLUDEDIR}")
    # Record the exact source-to-installed header set selected by this
    # configured profile. The checker must not infer a checkout-wide set for
    # iOS, inspector-off, or Vellum-in-tree installs.
    set(_profile_subsystems
        platform runtime music timebase timeline simd timeline_agent_view
        timeline_editor playback interchange dawproject smf events content state
        device audio midi signal dataplane graph format sequence osc render view
        editor_bridge gpu_audio native-components dsl)
    if(TARGET pulp-host)
        list(APPEND _profile_subsystems host)
    endif()
    if(TARGET pulp-project-package)
        list(APPEND _profile_subsystems project_package)
    endif()
    if(TARGET pulp-authoring-capsule)
        list(APPEND _profile_subsystems authoring_capsule)
    endif()
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        list(REMOVE_ITEM _profile_subsystems canvas view timeline_view)
    else()
        list(APPEND _profile_subsystems canvas)
    endif()
    foreach(_subsystem IN LISTS _profile_subsystems)
        set(_root "${PULP_ROOT_DIR}/core/${_subsystem}/include")
        if(EXISTS "${_root}")
            file(GLOB_RECURSE _headers RELATIVE "${_root}" "${_root}/pulp/*.h" "${_root}/pulp/*.hpp" "${_root}/pulp/*.inc")
            foreach(_header IN LISTS _headers)
                list(APPEND _installed_headers "pulp/${_header}")
            endforeach()
        endif()
    endforeach()
    set(_integration_roots "")
    if(TARGET pulp-native)
        list(APPEND _integration_roots "${PULP_ROOT_DIR}/integrations/pulp-native/include")
    endif()
    foreach(_root IN LISTS _integration_roots)
        if(EXISTS "${_root}/pulp")
            file(GLOB_RECURSE _headers RELATIVE "${_root}" "${_root}/pulp/*.h" "${_root}/pulp/*.hpp" "${_root}/pulp/*.inc")
            foreach(_header IN LISTS _headers)
                list(APPEND _installed_headers "pulp/${_header}")
            endforeach()
        endif()
    endforeach()
    if(EXISTS "${PULP_ROOT_DIR}/tools/audio/analysis/include/pulp")
        file(GLOB_RECURSE _headers RELATIVE "${PULP_ROOT_DIR}/tools/audio/analysis/include" "${PULP_ROOT_DIR}/tools/audio/analysis/include/pulp/*.h" "${PULP_ROOT_DIR}/tools/audio/analysis/include/pulp/*.hpp" "${PULP_ROOT_DIR}/tools/audio/analysis/include/pulp/*.inc")
        foreach(_header IN LISTS _headers)
            list(APPEND _installed_headers "pulp/${_header}")
        endforeach()
    endif()
    if(TARGET pulp-rt-allocation-probe)
        file(GLOB_RECURSE _headers RELATIVE "${PULP_ROOT_DIR}/tools/testing/rt_allocation_probe/include" "${PULP_ROOT_DIR}/tools/testing/rt_allocation_probe/include/pulp/*.h" "${PULP_ROOT_DIR}/tools/testing/rt_allocation_probe/include/pulp/*.hpp" "${PULP_ROOT_DIR}/tools/testing/rt_allocation_probe/include/pulp/*.inc")
        foreach(_header IN LISTS _headers)
            list(APPEND _installed_headers "pulp/${_header}")
        endforeach()
    endif()
    if(TARGET pulp-inspect)
        file(GLOB_RECURSE _headers RELATIVE "${PULP_ROOT_DIR}/inspect/include" "${PULP_ROOT_DIR}/inspect/include/pulp/*.h" "${PULP_ROOT_DIR}/inspect/include/pulp/*.hpp" "${PULP_ROOT_DIR}/inspect/include/pulp/*.inc")
        foreach(_header IN LISTS _headers)
            list(APPEND _installed_headers "pulp/${_header}")
        endforeach()
    endif()
    list(REMOVE_DUPLICATES _installed_headers)
    if(PULP_SDK_UI_FROM_VELLUM)
        set(_mode "framework-in-tree")
        # These are the install roots removed by the authoritative Vellum UI
        # mode. Keep the derivation here beside the install rules rather than
        # teaching the policy checker a second, hand-maintained inventory.
        foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_SKIPPED_UI_DIRS)
            string(REPLACE "|" ";" _fields "${_entry}")
            list(GET _fields 0 _dir)
            set(_root "${PULP_ROOT_DIR}/${_dir}/include")
            if(EXISTS "${_root}")
                file(GLOB_RECURSE _headers RELATIVE "${_root}" "${_root}/pulp/*.h" "${_root}/pulp/*.hpp" "${_root}/pulp/*.inc")
                foreach(_header IN LISTS _headers)
                    list(APPEND _dropped "${_header}")
                endforeach()
            endif()
        endforeach()
        # GraphEditorView is installed from this separate root only when Pulp's
        # own view stack is active. The conditional install is authoritative,
        # while the skipped-directory list above remains the source for the
        # main UI roots.
        set(_root "${PULP_ROOT_DIR}/core/view/audio/include")
        if(EXISTS "${_root}")
            file(GLOB_RECURSE _headers RELATIVE "${_root}" "${_root}/pulp/*.h" "${_root}/pulp/*.hpp" "${_root}/pulp/*.inc")
            list(APPEND _dropped ${_headers})
        endif()
        foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_SDK_DROPPED_HEADERS)
            string(REGEX REPLACE "\\|.*" "" _header "${_entry}")
            list(APPEND _dropped "${_header}")
        endforeach()
        list(REMOVE_DUPLICATES _dropped)

        get_property(_bridge GLOBAL PROPERTY PULP_INSPECT_KEPT_BRIDGE_HEADER)
        if(_bridge AND EXISTS "${_bridge}")
            file(SHA256 "${_bridge}" _bridge_sha)
            set(_generated "pulp/view/script_inspector_bridge.hpp|${_bridge_sha}")
            list(REMOVE_ITEM _dropped "pulp/view/script_inspector_bridge.hpp")
        endif()
        foreach(_adapter_target_root
                "pulp-vellum|${PULP_ROOT_DIR}/integrations/pulp-vellum/include"
                "pulp-vellum-audio|${PULP_ROOT_DIR}/integrations/pulp-vellum-audio/include"
                "pulp-vellum-components|${PULP_ROOT_DIR}/integrations/pulp-vellum-components/include")
            string(REPLACE "|" ";" _fields "${_adapter_target_root}")
            list(GET _fields 0 _target)
            list(GET _fields 1 _root)
            if(TARGET "${_target}" AND EXISTS "${_root}/pulp")
                file(GLOB_RECURSE _headers RELATIVE "${_root}" "${_root}/pulp/*.h" "${_root}/pulp/*.hpp" "${_root}/pulp/*.inc")
                foreach(_header IN LISTS _headers)
                    file(SHA256 "${_root}/${_header}" _header_sha)
                    list(APPEND _adapters "${_header}|${_header_sha}")
                endforeach()
            endif()
        endforeach()
    endif()
    # Adapter headers are installed whenever their targets are enabled, not
    # only in Vellum-in-tree mode. Keep the configure-time membership complete.
    foreach(_adapter_target_root
            "pulp-vellum|${PULP_ROOT_DIR}/integrations/pulp-vellum/include"
            "pulp-vellum-audio|${PULP_ROOT_DIR}/integrations/pulp-vellum-audio/include"
            "pulp-vellum-components|${PULP_ROOT_DIR}/integrations/pulp-vellum-components/include")
        string(REPLACE "|" ";" _fields "${_adapter_target_root}")
        list(GET _fields 0 _target)
        list(GET _fields 1 _root)
        if(TARGET "${_target}" AND EXISTS "${_root}/pulp")
            file(GLOB_RECURSE _headers RELATIVE "${_root}" "${_root}/pulp/*.h" "${_root}/pulp/*.hpp" "${_root}/pulp/*.inc")
            foreach(_header IN LISTS _headers)
                list(APPEND _installed_headers "pulp/${_header}")
            endforeach()
        endif()
    endforeach()
    list(REMOVE_DUPLICATES _installed_headers)
    list(REMOVE_DUPLICATES _generated)
    list(REMOVE_DUPLICATES _adapters)
    execute_process(COMMAND git -C "${PULP_ROOT_DIR}" rev-parse HEAD
        OUTPUT_VARIABLE _revision OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    file(WRITE "${output}" "{\n  \"revision\": \"${_revision}\",\n  \"include_dir\": \"${_include_dir}\",\n  \"installed_headers\": [")
    set(_first TRUE)
    foreach(_header IN LISTS _installed_headers)
        if(_first)
            set(_first FALSE)
        else()
            file(APPEND "${output}" ",")
        endif()
        file(APPEND "${output}" "\n    \"${_header}\"")
    endforeach()
    file(APPEND "${output}" "\n  ],\n  \"mode\": \"${_mode}\",\n  \"dropped_headers\": [")
    set(_first TRUE)
    foreach(_header IN LISTS _dropped)
        if(_first)
            set(_first FALSE)
        else()
            file(APPEND "${output}" ",")
        endif()
        file(APPEND "${output}" "\n    \"${_header}\"")
    endforeach()
    file(APPEND "${output}" "\n  ],\n  \"generated_headers\": {")
    set(_first TRUE)
    foreach(_entry IN LISTS _generated)
        string(REPLACE "|" ";" _fields "${_entry}")
        list(GET _fields 0 _name)
        list(GET _fields 1 _sha)
        if(_first)
            set(_first FALSE)
        else()
            file(APPEND "${output}" ",")
        endif()
        file(APPEND "${output}" "\n    \"${_name}\": \"${_sha}\"")
    endforeach()
    file(APPEND "${output}" "\n  },\n  \"adapter_headers\": {")
    set(_first TRUE)
    foreach(_entry IN LISTS _adapters)
        string(REPLACE "|" ";" _fields "${_entry}")
        list(GET _fields 0 _name)
        list(GET _fields 1 _sha)
        if(_first)
            set(_first FALSE)
        else()
            file(APPEND "${output}" ",")
        endif()
        file(APPEND "${output}" "\n    \"${_name}\": \"${_sha}\"")
    endforeach()
    file(APPEND "${output}" "\n  }\n}\n")
    set(PULP_SDK_PUBLIC_SURFACE_CONTEXT_FILE "${output}" PARENT_SCOPE)
endfunction()

function(_pulp_install_sdk_public_surface_check_now)
    if(NOT EXISTS "${PULP_ROOT_DIR}/tools/scripts/sdk_public_surface_check.py")
        message(FATAL_ERROR "Pulp SDK public-surface checker is required but missing")
    endif()
    if(NOT Python3_EXECUTABLE)
        find_package(Python3 COMPONENTS Interpreter REQUIRED)
    endif()
    _pulp_write_sdk_public_surface_context(
        "${CMAKE_CURRENT_BINARY_DIR}/PulpSdkPublicSurfaceContext.json")
    configure_file(
        "${PULP_ROOT_DIR}/tools/cmake/PulpSdkPublicSurfaceInstallCheck.cmake.in"
        "${CMAKE_CURRENT_BINARY_DIR}/PulpSdkPublicSurfaceInstallCheck.cmake" @ONLY)
    install(SCRIPT
        "${CMAKE_CURRENT_BINARY_DIR}/PulpSdkPublicSurfaceInstallCheck.cmake"
    )
endfunction()

# Vellum mode removes its intentionally unsupported headers through a deferred
# install-script call. Register this check at the same top-level deferred phase,
# after that removal was registered, so it validates the final staged prefix.
function(pulp_install_sdk_public_surface_check)
    cmake_language(DEFER DIRECTORY "${PULP_ROOT_DIR}"
        CALL _pulp_install_sdk_public_surface_check_now)
endfunction()
