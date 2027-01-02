# pulp CLI tool


# Generate version header from CMake project(VERSION)
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/pulp_version_gen.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/pulp_version_gen.h"
    @ONLY)

# Release floors come from tools/scripts/release_product_matrix.json, the
# same file the release workflow publishes with.
include("${PROJECT_SOURCE_DIR}/tools/cmake/PulpReleaseMatrix.cmake")
pulp_release_matrix_floor(PULP_RELEASE_CHECKSUM_MANIFEST_FLOOR checksum_manifest_floor)
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/release_floors_gen.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/release_floors_gen.h"
    @ONLY)

# The release profile's enforced option list (tools/cmake/PulpProfiles.cmake)
# as C++, so `pulp ship` drops exactly those entries from its shippable
# configure (ship_dev_build_guard.hpp).
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/build_profile_gen.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/build_profile_gen.h"
    @ONLY)

# ── Migration index codegen ─────────────────────────────────────────────────
#
# Scan docs/migrations/*.md at configure time, parse the TOML
# frontmatter, and emit a C++ source file holding the embedded
# migration index. The generated TU is compiled into pulp-cli so
# `pulp upgrade --notes` never needs a network or filesystem round-trip
# to decide which release notes apply to the user's upgrade hop.
#
# The DEPENDS list ensures reconfigure / rebuild when either the
# generator script changes or any migration doc is added/modified.

find_package(Python3 COMPONENTS Interpreter REQUIRED)

if(TARGET pulp::inspect-client)
    set(_pulp_inspect_command_source cmd_inspect.cpp)
else()
    set(_pulp_inspect_command_source cmd_inspect_unavailable.cpp)
endif()
if(TARGET pulp::inspect-authoring)
    set(_pulp_tweaks_command_source cmd_tweaks.cpp)
else()
    set(_pulp_tweaks_command_source cmd_tweaks_unavailable.cpp)
endif()

set(_pulp_migration_index_src "${CMAKE_CURRENT_BINARY_DIR}/generated/migration_index.cpp")
file(GLOB _pulp_migration_docs
     LIST_DIRECTORIES FALSE
     CONFIGURE_DEPENDS
     "${CMAKE_SOURCE_DIR}/docs/migrations/*.md"
     # Validated by the generator but not emitted; listed so an edit re-runs it.
     "${CMAKE_SOURCE_DIR}/docs/migrations/unreleased/*.md")

add_custom_command(
    OUTPUT  "${_pulp_migration_index_src}"
    COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_SOURCE_DIR}/tools/scripts/build_migration_index.py"
            --docs-dir "${CMAKE_SOURCE_DIR}/docs/migrations"
            --out      "${_pulp_migration_index_src}"
    DEPENDS "${CMAKE_SOURCE_DIR}/tools/scripts/build_migration_index.py"
            ${_pulp_migration_docs}
    COMMENT "Generating migration_index.cpp from docs/migrations/*.md"
    VERBATIM)

add_executable(pulp-cli
    pulp_cli.cpp
    atomic_text_file.cpp
    cli_common.cpp
    cli_graph_reload.cpp
    cli_graph_reload_receipt.cpp
    cli_watch_shell.cpp
    focused_build.cpp
    build_plan.cpp
    cli_delegate.cpp
    shell_quote.cpp
    shell_redirect.cpp
    tartci_lease.cpp
    cli_sdk.cpp
    local_sdk_install.cpp
    local_sdk_profile.cpp
    sdk_distribution_guard.cpp
    cli_fs_util.cpp
    cli_doctor_helpers.cpp
    cmd_build.cpp
    cmd_config.cpp
    cmd_coverage.cpp
    cmd_dsp.cpp
    cmd_forge.cpp
    cmd_create.cpp
    cmd_minos.cpp
    cmd_macos.cpp
    cmd_ci_host.cpp
    cmd_overflow.cpp
    overflow_selector.cpp
    cmd_design.cpp
    cmd_doctor.cpp
    cmd_doctor_gpu.cpp
    cmd_gpu.cpp
    gpu_artifact_publication.cpp
    cmd_docs.cpp
    cmd_authority.cpp
    cmd_licenses.cpp
    authority_navigation.cpp
    cmd_misc.cpp
    cmd_run.cpp
    cmd_run_parse.cpp
    cmd_ship.cpp
    ship_bundle_strip.cpp
    inspector_container_report.cpp
    inspector_shipping_report.cpp
    cmd_bake.cpp
    cmd_graph.cpp
    cmd_music.cpp
    cmd_graph_diff.cpp
    cmd_graph_probe.cpp
    cmd_graph_render.cpp
    notary_env.cpp
    cmd_upgrade.cpp
    cmd_validate.cpp
    cmd_sdk.cpp
    cmd_audio.cpp
    cmd_audio_analyze.cpp
    cmd_bench.cpp
    cmd_bench_hash.cpp
    cmd_bench_parse.cpp
    audio_png_encoder.cpp
    audio/audio_command_table.cpp
    cmd_audio_plugin_common.cpp
    cmd_audio_render.cpp
    cmd_audio_render_parse.cpp
    cmd_audio_heritage.cpp
    cmd_audio_sampler_mip.cpp
    cmd_audio_formats.cpp
    cmd_audio_image_common.cpp
    cmd_audio_spectrogram.cpp
    cmd_audio_waveform.cpp
    cmd_audio_inspect.cpp
    cmd_audio_plugin_inspect.cpp
    cmd_audio_validate.cpp
    audio_loudness.cpp
    cmd_audio_compare.cpp
    cmd_version.cpp
    cmd_dev.cpp
    cmd_loop.cpp
    cmd_host.cpp
    au_info_plist.cpp
    cmd_import.cpp
    cmd_ui.cpp
    import_design_moved.cpp
    import_run.cpp
    import_detect.cpp
    import_spi.cpp
    import_emit.cpp
    import_emit_scan.cpp
    import_terms.cpp
    importer_git_install.cpp
    content_commands.cpp
    kit_commands.cpp
    kit_manifest_validation.cpp
    kit_profile_verification.cpp
    kit_policy.cpp
    cmd_pr.cpp
    cmd_control.cpp
    ${_pulp_inspect_command_source}
    ${_pulp_tweaks_command_source}
    create_build_commands.cpp
    create_targets.cpp
    package_registry.cpp
    package_registry_trust.cpp
    package_analyzer_descriptors.cpp
    package_commands.cpp
    package_commands_util.cpp
    package_commands_search.cpp
    package_commands_add.cpp
    tool_registry.cpp
    importer_install.cpp
    version_diag.cpp
    projects_registry.cpp
    fetchcontent_cache.cpp
    sdk_cache_paths.cpp
    cmd_projects.cpp
    project_bump.cpp
    cmd_project.cpp
    cmd_project_common.cpp
    cmd_project_bump.cpp
    cmd_project_undo.cpp
    update_check.cpp
    update_mode.cpp
    migration_runtime.cpp
    validator_discovery.cpp
    mac_runtime_validators.cpp
    install_paths_mac.cpp
    "${_pulp_migration_index_src}")

# The SDK/release profile deliberately omits the design-import authoring
# library. Keep the `pulp design` entry point (it reports that the optional
# feature is unavailable), but do not compile the offline handlers or binding
# implementation that require the omitted library. Compiling those sources
# unconditionally leaves unresolved design_tweaks symbols at link time.
#
# With the UI from Vellum in tree the design authoring library is Vellum's, so
# the CLI builds no design import and `pulp design <verb>` forwards to
# `vellum design` (cmd_design.cpp).
set(_pulp_cli_design_import "${PULP_ENABLE_DESIGN_IMPORT}")
if(PULP_UI_FROM_VELLUM_IN_TREE)
    set(_pulp_cli_design_import OFF)
    target_compile_definitions(pulp-cli PRIVATE PULP_CLI_DESIGN_FROM_VELLUM=1)
    # The commands Vellum serves need its CLI. A CLI in this build tree has no
    # bundled SDK beside it, so name the one this build links. Not installed.
    get_filename_component(_pulp_cli_vellum_sdk_root "${Vellum_DIR}/../../../.." REALPATH)
    if(EXISTS "${_pulp_cli_vellum_sdk_root}/vellum_cli.py")
        file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/vellum-sdk-root" "${_pulp_cli_vellum_sdk_root}\n")
    else()
        file(REMOVE "${CMAKE_CURRENT_BINARY_DIR}/vellum-sdk-root")
    endif()
else()
    file(REMOVE "${CMAKE_CURRENT_BINARY_DIR}/vellum-sdk-root")
endif()
if(_pulp_cli_design_import)
    target_sources(pulp-cli PRIVATE
        cmd_design_subcommands.cpp
        design_binding.cpp)
endif()
if(PULP_ENABLE_PROJECT_PACKAGE)
    target_sources(pulp-cli PRIVATE cmd_seq.cpp)
    target_link_libraries(pulp-cli PRIVATE pulp::project-package)
endif()
target_include_directories(pulp-cli PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}
    ${CMAKE_SOURCE_DIR}/inspect/include)
# The C++ CLI was historically the user-facing `pulp` binary. The Rust
# binary now takes the `pulp` slot and this target emits `pulp-cpp`.
# Rollback for users: `PULP_USE_CPP=1 pulp ...` execs into `pulp-cpp`
# (handled at the top of `experimental/pulp-rs/src/main.rs`). The CMake
# target name (`pulp-cli`) does NOT change, only the file basename, so
# all ctest entries below keep working.
set_target_properties(pulp-cli PROPERTIES OUTPUT_NAME "pulp-cpp")
if(PULP_BUILD_TESTS)
    # ctest runs pulp-cpp directly (cli-doctor, cli-status, ...), and the
    # doctor and status walk the checkout.
    pulp_test_data(pulp-cli WHOLE_CHECKOUT)
endif()
target_compile_features(pulp-cli PRIVATE cxx_std_20)
target_link_libraries(pulp-cli PRIVATE pulp::bench pulp-bench-cpu-worker)
if(TARGET pulp-test-bench-cli)
    add_dependencies(pulp-test-bench-cli pulp-cli)
endif()
# pulp::content: `pulp content` admits archives through the content-install
# budget (pulp/state/content_install_limits.hpp), which pulp-content owns.
if(PULP_UI_FROM_VELLUM_IN_TREE)
    # The UI is Vellum's in this mode, and nothing the CLI compiles here
    # reaches Pulp's view or 2D renderer: `pulp validate --screenshot` and
    # `pulp design` report themselves unavailable. The CLI links the view-free
    # pulp::format-core rather than the pulp::format umbrella, whose
    # pulp::format-view half carries the Vellum editor adapter here; either
    # that or the Vellum-backed UI names would make pulp-cpp load Vellum's
    # shared libraries for no command. `pulp doctor gpu` still runs its
    # view-free compute probe and forwards render health to Vellum.
    target_link_libraries(pulp-cli PRIVATE
        pulp::runtime pulp::tool-audio pulp::audio-analysis
        pulp::ship pulp::format-core pulp::host pulp::content)
    target_compile_definitions(pulp-cli PRIVATE PULP_CLI_VIEW_CAPTURE=0)
else()
    target_link_libraries(pulp-cli PRIVATE
        pulp::runtime pulp::tool-audio pulp::audio-analysis
        pulp::ship pulp::view pulp::render pulp::format pulp::host
        pulp::content $<TARGET_NAME_IF_EXISTS:pulp::tool-gpu-health-probes>)
endif()
# The renderer GPU probes and health oracles render through Pulp's 2D renderer,
# so a tree without them (the in-tree Vellum mode) keeps the result models and
# reports those recipes unavailable (`pulp doctor gpu` records its renderer
# probes unavailable and hands rendering to `vellum diagnose-gpu`). The compute
# and STFT recipes need only the GPU device layer, so the mode still runs them.
if(NOT TARGET pulp::tool-gpu-probe-recipes)
    target_link_libraries(pulp-cli PRIVATE pulp::tool-gpu-probe-model
        $<TARGET_NAME_IF_EXISTS:pulp::tool-gpu-compute-recipes>)
    target_compile_definitions(pulp-cli PRIVATE PULP_CLI_NATIVE_GPU_PROBES=0)
endif()
if(NOT TARGET pulp::tool-gpu-compute-recipes)
    target_compile_definitions(pulp-cli PRIVATE PULP_CLI_COMPUTE_GPU_PROBES=0)
endif()
if(NOT TARGET pulp::tool-gpu-health-probes)
    # The mode keeps the compute probe and forwards rendering health to
    # `vellum diagnose-gpu` (cmd_doctor_gpu.cpp).
    target_link_libraries(pulp-cli PRIVATE pulp::tool-gpu-health-model
        $<TARGET_NAME_IF_EXISTS:pulp::tool-gpu-health-compute>)
    target_compile_definitions(pulp-cli PRIVATE PULP_CLI_GPU_HEALTH_PROBES=0)
endif()
if(NOT TARGET pulp::tool-gpu-health-compute)
    target_compile_definitions(pulp-cli PRIVATE PULP_CLI_GPU_HEALTH_COMPUTE=0)
endif()

include(${CMAKE_CURRENT_LIST_DIR}/cmake/PulpCliForceLoad.cmake)
pulp_cli_force_load_archives(pulp-cli)
include(${CMAKE_CURRENT_LIST_DIR}/cmake/PulpCliGpuProbeLink.cmake)
pulp_link_cli_gpu_probe_recipes(pulp-cli)
target_link_libraries(pulp-cli PRIVATE pulp::inspect-protocol)
if(PULP_ENABLE_PROJECT_PACKAGE)
    target_link_libraries(pulp-cli PRIVATE pulp::tool-timeline)
endif()
include(${CMAKE_CURRENT_LIST_DIR}/cmake/PulpCliVellumPin.cmake)
pulp_cli_vellum_pin(pulp-cli _pulp_cli_vellum_version)
target_compile_definitions(pulp-cli PRIVATE
    PULP_ENABLE_PROJECT_PACKAGE=$<BOOL:${PULP_ENABLE_PROJECT_PACKAGE}>
    PULP_ENABLE_DESIGN_IMPORT=$<BOOL:${_pulp_cli_design_import}>
    PULP_CLI_GRAPH_STEM_TEST_HOOKS=$<BOOL:${PULP_BUILD_TESTS}>
    PULP_CLI_GPU_PROBE_TEST_FAULTS=$<BOOL:${PULP_BUILD_TESTS}>)
if(TARGET pulp::inspect-client)
    target_link_libraries(pulp-cli PRIVATE pulp::inspect-client)
    target_compile_definitions(pulp-cli PRIVATE PULP_CLI_HAS_CONTROL_HEALTH=1)
else()
    target_compile_definitions(pulp-cli PRIVATE PULP_CLI_HAS_CONTROL_HEALTH=0)
endif()
if(TARGET pulp::inspect-authoring)
    target_link_libraries(pulp-cli PRIVATE pulp::inspect-authoring)
endif()
if(WIN32)
    target_link_libraries(pulp-cli PRIVATE Advapi32 User32)
endif()

# Keep `libskia.a` before fontconfig on Linux+GNU ld.
#
# `libskia.a` (pulled in by `pulp::canvas`'s PUBLIC `skia::skia` dep)
# contains `SkFontMgr_New_FontConfig` which references `FcInit*`,
# `FcConfig*`, `FcPattern*`, `FcGetVersion`, `FcFontSet*` etc. GNU ld
# processes static archives left-to-right and only pulls in symbols
# that are unresolved AT THE TIME the archive is processed; symbols
# referenced AFTER the archive go unresolved even if a later library
# would have satisfied them. Adding `fontconfig` again here ensures it
# appears AFTER `libskia.a` in the final link line. `PkgConfig::FONTCONFIG`
# is already wired PUBLIC on `pulp-canvas`, so the include dirs and -L flags
# are already correct — this just nails the link-line position down for ld.
if(UNIX AND NOT APPLE AND NOT ANDROID)
    find_package(PkgConfig)
    if(PkgConfig_FOUND)
        pkg_check_modules(_PULP_CLI_FONTCONFIG IMPORTED_TARGET fontconfig)
        if(_PULP_CLI_FONTCONFIG_FOUND)
            target_link_libraries(pulp-cli PRIVATE PkgConfig::_PULP_CLI_FONTCONFIG)
        endif()
    endif()
endif()

target_include_directories(pulp-cli PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR})

# Tests are declared before the desktop-only CLI subdirectory, so a
# `if(TARGET pulp-cli)` guard written in test/cmake is false for every line of
# it and the suite it guards never depends on the binary it drives. Those
# suites self-skip (SUCCEED) when the CLI is absent, so without this edge a
# stale or never-built pulp-cpp turns the whole suite green. Attach every CLI
# shell-out suite here, now that the real CLI target exists.
foreach(_cli_shellout_suite IN ITEMS
        pulp-test-cli-configure-defaults
        pulp-test-cli-designmd-subcommands
        pulp-test-cli-shellout
        pulp-test-cli-music
        pulp-test-audio-command-table
        pulp-test-cli-overflow-shellout
        pulp-test-cli-graph-code-parity
        pulp-test-cli-create-shellout
        pulp-test-cli-import
        pulp-test-cli-import-emit
        pulp-test-cli-import-terms
        pulp-test-cli-ship-shellout
        # The MCP audio tools shell out to the CLI; these suites stage this one.
        pulp-test-mcp-server
        pulp-test-mcp-timeline-tools)
    if(TARGET ${_cli_shellout_suite})
        add_dependencies(${_cli_shellout_suite} pulp-cli)
        target_compile_definitions(${_cli_shellout_suite} PRIVATE
            PULP_CLI_BINARY="$<TARGET_FILE:pulp-cli>")
    endif()
endforeach()

# The real-process inspector test is declared before this top-level-only CLI.
# Attach the shell-out binary only after pulp-cli exists so vendored Pulp test
# configurations never reference a target they cannot create.
if(TARGET pulp-test-standalone-inspector-process)
    add_dependencies(pulp-test-standalone-inspector-process pulp-cli)
    target_compile_definitions(pulp-test-standalone-inspector-process PRIVATE
        "PULP_INSPECT_CLI_BINARY=\"$<TARGET_FILE:pulp-cli>\"")
endif()

# RPATH so the installed binary can find shared libraries (e.g.,
# libwgpu_native.dylib / libwgpu_native.so) inside its install prefix.
# Without this the installed CLI crashes immediately on launch with
# "Library not loaded: @rpath/libwgpu_native.dylib — no LC_RPATH's
# found" because the wgpu-native prebuilt sets @rpath but nothing
# adds an LC_RPATH entry to pulp-cli.
if(APPLE)
    set_target_properties(pulp-cli PROPERTIES
        INSTALL_RPATH "@executable_path/../lib"
        BUILD_WITH_INSTALL_RPATH FALSE
        MACOSX_RPATH TRUE)
elseif(UNIX)
    set_target_properties(pulp-cli PROPERTIES
        INSTALL_RPATH "$ORIGIN/../lib"
        BUILD_WITH_INSTALL_RPATH FALSE)
endif()

# Install into the active prefix so SDK installs do not try to write back into
# the source checkout.
set(_pulp_cli_install_bindir "${CMAKE_INSTALL_BINDIR}")
if(NOT _pulp_cli_install_bindir)
    set(_pulp_cli_install_bindir "bin")
endif()
install(TARGETS pulp-cli RUNTIME DESTINATION "${_pulp_cli_install_bindir}")
# In a tree whose UI comes from Vellum, the GPU device layer the CLI's GPU
# recipes link is Vellum's provider library (core/render/CMakeLists.txt), so
# pulp-cpp loads it and the Vellum libraries it loads in turn. They live in the
# bundled Vellum SDK (share/pulp/vellum-sdk/<version>/sdk), which the full SDK
# install copies whole (PulpInstallRules.cmake). The installed CLI gets an
# rpath to that directory, and this directory's own install script, which
# stages the CLI on its own (tools/cli/cmake_install.cmake), copies the
# libraries pulp-cpp needs to the same place when they are not already there,
# so a CLI-only prefix launches too.
if(APPLE AND PULP_UI_FROM_VELLUM_IN_TREE AND PULP_HAS_GPU_RUNTIME)
    include(GNUInstallDirs)
    include(${PULP_ROOT_DIR}/tools/cmake/PulpVellumRuntime.cmake)
    pulp_cli_stage_vellum_provider(pulp-cli "${_pulp_cli_install_bindir}")
endif()

# A standalone CLI install must carry the same public discovery material as the
# embedded GPU catalog.  The A5 clean-agent gate derives this tree from the
# installed binary and denies source-checkout reads, so these are product
# inputs rather than test fixtures.  The catalog files duplicate the full SDK
# install rule intentionally: tools/cli/cmake_install.cmake is also a supported
# narrow staging surface for the standalone CLI.
install(FILES
    "${CMAKE_SOURCE_DIR}/docs/status/gpu-recipes.yaml"
    "${CMAKE_SOURCE_DIR}/docs/status/gpu-recipes.schema.json"
    DESTINATION "share/pulp"
    COMPONENT gpu-clean-agent-public)
install(FILES "${CMAKE_SOURCE_DIR}/docs/guides/gpu-validation-checklist.md"
    DESTINATION "share/pulp/docs/guides"
    COMPONENT gpu-clean-agent-public)
install(FILES "${CMAKE_SOURCE_DIR}/docs/reference/cli.md"
    DESTINATION "share/pulp/docs/reference"
    COMPONENT gpu-clean-agent-public)

# Integration tests for CLI commands
if(PULP_BUILD_TESTS)
    add_executable(pulp-test-cli-gpu-artifact-publication
        ${CMAKE_SOURCE_DIR}/test/test_cli_gpu_artifact_publication.cpp
        gpu_artifact_publication.cpp)
    target_include_directories(pulp-test-cli-gpu-artifact-publication PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(pulp-test-cli-gpu-artifact-publication PRIVATE
        PULP_GPU_ARTIFACT_PUBLICATION_SOURCE="${CMAKE_CURRENT_SOURCE_DIR}/gpu_artifact_publication.cpp")
    target_compile_features(pulp-test-cli-gpu-artifact-publication PRIVATE cxx_std_20)
    target_link_libraries(pulp-test-cli-gpu-artifact-publication PRIVATE
        Catch2::Catch2WithMain)
    pulp_test_data(pulp-test-cli-gpu-artifact-publication NO_DEFINE PATHS
        tools/cli/gpu_artifact_publication.cpp)
    add_test(NAME pulp-test-cli-gpu-artifact-publication
        COMMAND pulp-test-cli-gpu-artifact-publication)
    set_tests_properties(pulp-test-cli-gpu-artifact-publication PROPERTIES
        LABELS "gpu;gpu-probe;cli")

    add_executable(pulp-test-cli-au-info-plist
        ${CMAKE_SOURCE_DIR}/test/test_cli_au_info_plist.cpp
        au_info_plist.cpp)
    target_include_directories(pulp-test-cli-au-info-plist PRIVATE
        ${CMAKE_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(pulp-test-cli-au-info-plist PRIVATE Catch2::Catch2WithMain)
    add_test(NAME pulp-test-cli-au-info-plist COMMAND pulp-test-cli-au-info-plist)

    # End-to-end swap-pack signing: shell out to the built CLI, verify the manifest.
    add_executable(pulp-test-cli-swap-pack ${CMAKE_SOURCE_DIR}/test/test_cli_swap_pack.cpp)
    target_include_directories(pulp-test-cli-swap-pack PRIVATE ${CMAKE_SOURCE_DIR})
    target_compile_definitions(pulp-test-cli-swap-pack PRIVATE
        PULP_CLI_BIN="$<TARGET_FILE:pulp-cli>"
        PULP_REPO_ROOT="${CMAKE_SOURCE_DIR}")
    target_link_libraries(pulp-test-cli-swap-pack PRIVATE
        pulp::format pulp::view pulp::runtime Catch2::Catch2WithMain)
    add_dependencies(pulp-test-cli-swap-pack pulp-cli)
    # Runs pulp-cpp with the checkout as its project directory, where it
    # finds the project by the root CMakeLists.txt.
    pulp_test_data(pulp-test-cli-swap-pack NO_DEFINE PATHS CMakeLists.txt)
    add_test(NAME pulp-test-cli-swap-pack COMMAND pulp-test-cli-swap-pack)

    add_executable(pulp-test-cli-bake ${CMAKE_SOURCE_DIR}/test/test_cli_bake.cpp)
    target_include_directories(pulp-test-cli-bake PRIVATE ${CMAKE_SOURCE_DIR})
    target_compile_definitions(pulp-test-cli-bake PRIVATE
        PULP_CLI_BIN="$<TARGET_FILE:pulp-cli>"
        PULP_REPO_ROOT="${CMAKE_SOURCE_DIR}")
    target_link_libraries(pulp-test-cli-bake PRIVATE
        pulp::host pulp::format pulp::runtime Catch2::Catch2WithMain)
    add_dependencies(pulp-test-cli-bake pulp-cli)
    # Runs pulp-cpp with the checkout as its project directory, where it
    # finds the project by the root CMakeLists.txt.
    pulp_test_data(pulp-test-cli-bake NO_DEFINE PATHS CMakeLists.txt)
    add_test(NAME pulp-test-cli-bake COMMAND pulp-test-cli-bake)

    if(PULP_ENABLE_PROJECT_PACKAGE)
        add_executable(pulp-test-cli-timeline ${CMAKE_SOURCE_DIR}/test/test_cli_timeline.cpp)
        target_compile_definitions(pulp-test-cli-timeline PRIVATE
            PULP_CLI_BIN="$<TARGET_FILE:pulp-cli>")
        target_link_libraries(pulp-test-cli-timeline PRIVATE
            pulp::audio pulp::timeline pulp::tool-timeline pulp-mcp-core Catch2::Catch2WithMain)
        add_dependencies(pulp-test-cli-timeline pulp-cli)
        add_test(NAME pulp-test-cli-timeline COMMAND pulp-test-cli-timeline)
    endif()

    set(_pulp_cli_doctor_ctest_env
        "PULP_UPDATE_CHECK_DISABLED=1"
        "PULP_HOME=${CMAKE_BINARY_DIR}/test-tmp/pulp-home-doctor")
    set(_pulp_cli_caches_ctest_env
        "PULP_UPDATE_CHECK_DISABLED=1"
        "PULP_HOME=${CMAKE_BINARY_DIR}/test-tmp/pulp-home-caches"
        "PULP_SHARED_FETCHCONTENT_SOURCE_DIR=${CMAKE_BINARY_DIR}/test-tmp/fcc-empty-744")

    add_test(NAME cli-help
        COMMAND pulp-cli help
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-help PROPERTIES
        PASS_REGULAR_EXPRESSION "pulp .* Pulp audio plugin framework CLI")

    # `pulp ui` forwards to `vellum ui` and `pulp import-design` names the
    # `vellum import` spelling when the tool is absent. The script runs a copy
    # of the CLI against a stub `vellum` that records its arguments.
    # A prefix the CLI's own install script stages, with nothing else in it,
    # launches pulp-cpp: in a Vellum-UI tree that needs the provider library
    # and its Vellum dependencies staged beside it.
    if(APPLE AND PULP_UI_FROM_VELLUM_IN_TREE AND PULP_HAS_GPU_RUNTIME)
        add_test(NAME cli-only-install-launches
            COMMAND ${CMAKE_COMMAND}
                "-DINSTALL_SCRIPT=${CMAKE_CURRENT_BINARY_DIR}/cmake_install.cmake"
                "-DPREFIX=${CMAKE_CURRENT_BINARY_DIR}/cli-only-install"
                -P "${CMAKE_SOURCE_DIR}/test/cmake/test_cli_only_install_launches.cmake")
        set_tests_properties(cli-only-install-launches PROPERTIES
            LABELS "cli;install" TIMEOUT 120
            PULP_SELECT_WITH_TARGETS "pulp-cli"
            REQUIRED_FILES "$<TARGET_FILE:pulp-cli>")
    endif()

    if(NOT WIN32)
        add_test(NAME cli-vellum-forward
            COMMAND sh "${CMAKE_SOURCE_DIR}/test/cli_vellum_forward_test.sh"
                "$<TARGET_FILE:pulp-cli>" "${_pulp_cli_vellum_version}")
        set_tests_properties(cli-vellum-forward PROPERTIES
            LABELS "cli"
            PULP_SELECT_WITH_TARGETS "pulp-cli"
            REQUIRED_FILES "$<TARGET_FILE:pulp-cli>"
            ENVIRONMENT "PULP_UPDATE_CHECK_DISABLED=1"
            PASS_REGULAR_EXPRESSION "PASS: pulp ui forwards to vellum")
        if(PULP_UI_FROM_VELLUM_IN_TREE)
            # Source-only Vellum builds do not stage an SDK archive. With
            # a pinned stage, also run a real import through this build's CLI.
            set(_import_archive "")
            get_filename_component(_archive_version "${_pulp_cli_vellum_sdk_root}" NAME)
            if(_pulp_cli_vellum_sdk_root MATCHES "/share/pulp/vellum-sdk/[^/]+$" AND
               _archive_version STREQUAL _pulp_cli_vellum_version)
                set(_import_archive "${_pulp_cli_vellum_sdk_root}")
            endif()
            add_test(NAME cli-vellum-design-forward
                COMMAND sh "${CMAKE_SOURCE_DIR}/test/cli_vellum_design_forward_test.sh"
                    "$<TARGET_FILE:pulp-cli>" ${_import_archive})
            set_tests_properties(cli-vellum-design-forward PROPERTIES
                LABELS "cli"
                PULP_SELECT_WITH_TARGETS "pulp-cli"
                REQUIRED_FILES "$<TARGET_FILE:pulp-cli>"
                ENVIRONMENT "PULP_UPDATE_CHECK_DISABLED=1"
                PASS_REGULAR_EXPRESSION "PASS: the design tools reach Vellum")
        endif()
    endif()

    add_test(NAME cli-forge-catalog-json
        COMMAND pulp-cli forge catalog export --json
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-forge-catalog-json PROPERTIES
        PASS_REGULAR_EXPRESSION "\"schema\": \"pulp.forge-catalog.v1\"")

    if(PULP_HOST_ENABLE_GPU_CONVOLUTION)
        include("${CMAKE_SOURCE_DIR}/tools/cmake/PulpForgeCatalogInstall.cmake")
        pulp_add_generated_forge_catalog_check()
    else()
        add_test(NAME cli-forge-catalog-check
            COMMAND pulp-cli forge catalog export --check
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
        set_tests_properties(cli-forge-catalog-check PROPERTIES
            PULP_SELECT_WITH_TARGETS "pulp-cli"
            REQUIRED_FILES "$<TARGET_FILE:pulp-cli>")
        set_tests_properties(cli-forge-catalog-check PROPERTIES
            PASS_REGULAR_EXPRESSION "Forge catalog snapshot is current")
    endif()

    add_test(NAME cli-forge-help
        COMMAND pulp-cli forge
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-forge-help PROPERTIES
        PASS_REGULAR_EXPRESSION "pulp forge")

    add_test(NAME cli-forge-help-flag
        COMMAND pulp-cli forge --help
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-forge-help-flag PROPERTIES
        PASS_REGULAR_EXPRESSION "catalog export")

    add_test(NAME cli-forge-unknown-subcommand
        COMMAND pulp-cli forge bogus-subcommand
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-forge-unknown-subcommand PROPERTIES
        WILL_FAIL TRUE)

    add_test(NAME cli-forge-catalog-write
        COMMAND ${CMAKE_COMMAND}
            -DPULP_CLI=$<TARGET_FILE:pulp-cli>
            -DFIXTURE_ROOT=${CMAKE_BINARY_DIR}/test-tmp/forge-catalog-write
            -P ${CMAKE_CURRENT_SOURCE_DIR}/test_forge_catalog_write.cmake)

    add_test(NAME cli-doctor
        COMMAND pulp-cli doctor
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    # doctor may exit 0 or 1 depending on environment, but should not
    # crash and must always print the "Pulp Doctor" banner. We previously
    # gated this with SKIP_RETURN_CODE 1, but that turns the test into
    # "Not Run" on exit-1 and silently
    # bypasses PASS_REGULAR_EXPRESSION; a regression that swallowed
    # the banner while still returning 1 (a common path on hosts with
    # missing optional SDKs) would look like a skip in CI rather than
    # a failure. PASS_REGULAR_EXPRESSION already wins over the exit
    # code check, so dropping SKIP_RETURN_CODE re-enables real
    # regression detection without breaking exit-1 hosts.
    set_tests_properties(cli-doctor PROPERTIES
        ENVIRONMENT "${_pulp_cli_doctor_ctest_env}"
        PASS_REGULAR_EXPRESSION "Pulp Doctor")

    # The in-tree Vellum UI mode does not define the native GPU probes these
    # drive, so it reports them as pending on the probe recipes.
    pulp_tests_retired_in_vellum_mode(_pulp_retired
        cli-gpu-probe-contract cli-gpu-clean-agent-preparer-contract)
    if(PULP_ENABLE_GPU AND NOT _pulp_retired)
        add_test(NAME cli-gpu-probe-contract
            COMMAND ${CMAKE_COMMAND}
                -DPULP_CLI=$<TARGET_FILE:pulp-cli>
                -DARTIFACT_ROOT=${CMAKE_CURRENT_BINARY_DIR}/gpu-probe-contract-artifacts
                -DPULP_ENABLE_PROJECT_PACKAGE=${PULP_ENABLE_PROJECT_PACKAGE}
                -P ${CMAKE_SOURCE_DIR}/test/cmake/gpu_probe_cli_tests.cmake)
        set_tests_properties(cli-gpu-probe-contract PROPERTIES
            LABELS "gpu;gpu-probe;cli"
            PULP_SELECT_WITH_TARGETS "pulp-cli"
            REQUIRED_FILES "$<TARGET_FILE:pulp-cli>"
            RESOURCE_LOCK pulp_gpu)

        if(APPLE AND PULP_ENABLE_PROJECT_PACKAGE)
            get_property(_pulp_gpu_clean_agent_multi_config GLOBAL
                PROPERTY GENERATOR_IS_MULTI_CONFIG)
            if(_pulp_gpu_clean_agent_multi_config)
                set(_pulp_gpu_clean_agent_multi_config TRUE)
                set(_pulp_gpu_clean_agent_build_configuration Release)
            else()
                set(_pulp_gpu_clean_agent_multi_config FALSE)
                set(_pulp_gpu_clean_agent_build_configuration $<CONFIG>)
            endif()
            add_test(NAME cli-gpu-clean-agent-preparer-contract
                COMMAND ${CMAKE_COMMAND}
                    -DPULP_CLI=$<TARGET_FILE:pulp-cli>
                    -DCLI_INSTALL_SCRIPT=${CMAKE_CURRENT_BINARY_DIR}/cmake_install.cmake
                    -DBUILD_CONFIGURATION=${_pulp_gpu_clean_agent_build_configuration}
                    -DSELECTED_BUILD_CONFIGURATION=$<CONFIG>
                    -DGENERATOR_IS_MULTI_CONFIG=${_pulp_gpu_clean_agent_multi_config}
                    -DV8_RUNTIME_LIBRARY=${V8_RUNTIME_LIBRARY}
                    -DWEBGPU_RUNTIME_LIB=${WEBGPU_RUNTIME_LIB}
                    -DPYTHON=${Python3_EXECUTABLE}
                    -DJOURNEY_SCRIPT=${CMAKE_SOURCE_DIR}/tools/scripts/gpu_clean_agent_journey.py
                    -DSOURCE_ROOT=${CMAKE_SOURCE_DIR}
                    -DBUILD_ROOT=${CMAKE_BINARY_DIR}
                    -P ${CMAKE_SOURCE_DIR}/test/cmake/gpu_clean_agent_journey_test.cmake)
            # This contract asserts the whole source tree is pristine, so it has
            # to exclude the self-tests that deliberately rewrite a tracked file
            # and restore it. Without the second lock it samples mid-rewrite and
            # reports the other test's window as a dirty checkout.
            set_tests_properties(cli-gpu-clean-agent-preparer-contract PROPERTIES
                LABELS "gpu;gpu-probe;cli;clean-agent-preparer"
                PULP_SELECT_WITH_TARGETS "pulp-cli"
                REQUIRED_FILES "$<TARGET_FILE:pulp-cli>"
                RESOURCE_LOCK "pulp_gpu;agent-capability-manifest-source")
            if(_pulp_gpu_clean_agent_multi_config)
                set_tests_properties(cli-gpu-clean-agent-preparer-contract PROPERTIES
                    CONFIGURATIONS Release)
            endif()
        endif()
    endif()

    add_test(NAME cli-doctor-widgetbridge-generated-api
        COMMAND pulp-cli doctor --only WidgetBridge
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-doctor-widgetbridge-generated-api PROPERTIES
        ENVIRONMENT "${_pulp_cli_doctor_ctest_env}"
        PASS_REGULAR_EXPRESSION "input fingerprint matches")

    # `pulp doctor --versions` must print the version diagnostics header
    # and exit 0 regardless of skew — skew warnings are advisory, not
    # failures.
    add_test(NAME cli-doctor-versions
        COMMAND pulp-cli doctor --versions
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-doctor-versions PROPERTIES
        ENVIRONMENT "${_pulp_cli_doctor_ctest_env}"
        PASS_REGULAR_EXPRESSION "Pulp Version Diagnostics")

    add_test(NAME cli-doctor-ci
        COMMAND pulp-cli doctor --ci
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    # CI mode may exit 1 if optional SDKs are missing — that's not a
    # crash. Pin the contract to "prints the Pulp Doctor banner" so a
    # regression that swallows output but still returns 1 fails the
    # test rather than getting silently skipped.
    # PASS_REGULAR_EXPRESSION wins over the exit code check, so the
    # test passes on exit 0 OR 1 as long as the banner is rendered.
    set_tests_properties(cli-doctor-ci PROPERTIES
        ENVIRONMENT "${_pulp_cli_doctor_ctest_env}"
        PASS_REGULAR_EXPRESSION "Pulp Doctor")

    # `pulp doctor --validators` always renders the
    # "Validators" header and exits 0/1 (never 2 = unknown flag).
    # Per-tool verdicts depend on host install state, so the regex only
    # asserts the section banner. Exit-code-not-2 protection lives in
    # test_cli_shellout.cpp under the doctor shellout coverage.
    add_test(NAME cli-doctor-validators
        COMMAND pulp-cli doctor --validators
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    # See the cli-doctor / cli-doctor-ci notes above — drop
    # SKIP_RETURN_CODE so the "Validators" banner contract is enforced
    # even when an optional validator is missing on the host (exit 1).
    set_tests_properties(cli-doctor-validators PROPERTIES
        ENVIRONMENT "${_pulp_cli_doctor_ctest_env}"
        PASS_REGULAR_EXPRESSION "Validators")

    # `pulp doctor --host-quirks` renders the runtime host-quirks policy
    # section and exits 0. These tests pin the effective-policy line per
    # PULP_HOST_QUIRKS value — a fresh process each time, so the env-var
    # parse cache starts cold. The source label ("PULP_HOST_QUIRKS env")
    # only appears on the policy line, so the regex can't collide with
    # the override-hint line that always lists off|validated-only|all.
    add_test(NAME cli-doctor-host-quirks
        COMMAND pulp-cli doctor --host-quirks
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-doctor-host-quirks PROPERTIES
        ENVIRONMENT "${_pulp_cli_doctor_ctest_env}"
        PASS_REGULAR_EXPRESSION "Host quirks")

    add_test(NAME cli-doctor-host-quirks-off
        COMMAND pulp-cli doctor --host-quirks
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-doctor-host-quirks-off PROPERTIES
        ENVIRONMENT "${_pulp_cli_doctor_ctest_env};PULP_HOST_QUIRKS=off"
        PASS_REGULAR_EXPRESSION "off  \\(PULP_HOST_QUIRKS env\\)")

    add_test(NAME cli-doctor-host-quirks-validated
        COMMAND pulp-cli doctor --host-quirks
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-doctor-host-quirks-validated PROPERTIES
        ENVIRONMENT "${_pulp_cli_doctor_ctest_env};PULP_HOST_QUIRKS=validated-only"
        PASS_REGULAR_EXPRESSION "validated-only  \\(PULP_HOST_QUIRKS env\\)")

    add_test(NAME cli-status
        COMMAND pulp-cli status
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-status PROPERTIES
        PASS_REGULAR_EXPRESSION "Pulp Project Status")

    add_test(NAME cli-create-help
        COMMAND pulp-cli create --help
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-create-help PROPERTIES
        PASS_REGULAR_EXPRESSION "--in-tree")

    add_test(NAME cli-run-help
        COMMAND pulp-cli run --help
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-run-help PROPERTIES
        PASS_REGULAR_EXPRESSION "active project build")

    add_test(NAME cli-cache-status
        COMMAND pulp-cli cache status
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-cache-status PROPERTIES
        PASS_REGULAR_EXPRESSION "Pulp Cache")

    add_test(NAME cli-cache-status-subdir
        COMMAND "${CMAKE_COMMAND}"
            "-DCLI=$<TARGET_FILE:pulp-cli>"
            "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/cache-status-subdir"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_cache_status_subdir.cmake")
    set_tests_properties(cli-cache-status-subdir PROPERTIES
        PASS_REGULAR_EXPRESSION "cache status lists a directory entry")

    add_test(NAME cli-cache-help
        COMMAND pulp-cli cache
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-cache-help PROPERTIES
        PASS_REGULAR_EXPRESSION "pulp cache")

    add_test(NAME cli-audio-help
        COMMAND pulp-cli audio
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-audio-help PROPERTIES
        PASS_REGULAR_EXPRESSION "pulp audio")

    add_test(NAME cli-music-rules-check COMMAND "${CMAKE_COMMAND}"
        "-DCLI=$<TARGET_FILE:pulp-cli>" "-DFIXTURE_DIR=${CMAKE_SOURCE_DIR}/test/fixtures/music"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/check_music_rules.cmake")
    set_tests_properties(cli-music-rules-check PROPERTIES LABELS "cli;music"
        PULP_SELECT_WITH_TARGETS "pulp-cli" REQUIRED_FILES "$<TARGET_FILE:pulp-cli>")

    add_test(NAME cli-audio-formats-json
        COMMAND pulp-cli audio formats --json)
    set_tests_properties(cli-audio-formats-json PROPERTIES
        PASS_REGULAR_EXPRESSION "\"name\": \"AIFF\"")

    if(TARGET pulp-test-fixture-clap-identity)
        add_test(NAME cli-audio-render-clap-no-input
            COMMAND "${CMAKE_COMMAND}"
                "-DCLI=$<TARGET_FILE:pulp-cli>"
                "-DFIXTURE=$<TARGET_FILE:pulp-test-fixture-clap-identity>"
                "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/audio-render-clap-no-input"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/check_audio_render_clap_no_input.cmake")
        set_tests_properties(cli-audio-render-clap-no-input PROPERTIES
            LABELS "cli;clap;gui"
            PULP_SELECT_WITH_TARGETS "pulp-cli;pulp-test-fixture-clap-identity"
            REQUIRED_FILES "$<TARGET_FILE:pulp-cli>;$<TARGET_FILE:pulp-test-fixture-clap-identity>"
            TIMEOUT 60)
    endif()

    add_test(NAME cli-audio-sampler-mip-help
        COMMAND pulp-cli audio sampler-mip --help)
    set_tests_properties(cli-audio-sampler-mip-help PROPERTIES
        PASS_REGULAR_EXPRESSION "atomically publish a 140 dB streamed-sampler mip sidecar")

    add_test(NAME cli-host-help
        COMMAND "${CMAKE_COMMAND}"
            "-DCLI=$<TARGET_FILE:pulp-cli>"
            "-DWORKING_DIR=${CMAKE_SOURCE_DIR}"
            "-DHELP_FLAG=--help"
            "-DEXPECTED_EXIT=0"
            "-DEXPECTED_REGEX=Usage: pulp host"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_cli_host_error.cmake")
    set_tests_properties(cli-host-help PROPERTIES
        PASS_REGULAR_EXPRESSION "verified CLI host contract")

    add_test(NAME cli-host-missing-args
        COMMAND "${CMAKE_COMMAND}"
            "-DCLI=$<TARGET_FILE:pulp-cli>"
            "-DWORKING_DIR=${CMAKE_SOURCE_DIR}"
            "-DEXPECTED_EXIT=1"
            "-DEXPECTED_REGEX=Usage: pulp host"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_cli_host_error.cmake")
    set_tests_properties(cli-host-missing-args PROPERTIES
        PASS_REGULAR_EXPRESSION "verified CLI host contract")

    foreach(_pulp_host_format IN ITEMS clap vst3 au auv3 lv2)
        add_test(NAME "cli-host-missing-path-${_pulp_host_format}"
            COMMAND "${CMAKE_COMMAND}"
                "-DCLI=$<TARGET_FILE:pulp-cli>"
                "-DWORKING_DIR=${CMAKE_SOURCE_DIR}"
                "-DPLUGIN_PATH=${CMAKE_BINARY_DIR}/test-tmp/missing-host-plugin-${_pulp_host_format}"
                "-DFORMAT=${_pulp_host_format}"
                "-DEXPECTED_EXIT=1"
                "-DEXPECTED_REGEX=pulp host: failed to load"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/check_cli_host_error.cmake")
        set_tests_properties("cli-host-missing-path-${_pulp_host_format}" PROPERTIES
            PULP_SELECT_WITH_TARGETS "pulp-cli"
            REQUIRED_FILES "$<TARGET_FILE:pulp-cli>"
            PASS_REGULAR_EXPRESSION "verified CLI host contract")
    endforeach()

    add_test(NAME cli-host-missing-path-auv3-short-format
        COMMAND "${CMAKE_COMMAND}"
            "-DCLI=$<TARGET_FILE:pulp-cli>"
            "-DWORKING_DIR=${CMAKE_SOURCE_DIR}"
            "-DPLUGIN_PATH=${CMAKE_BINARY_DIR}/test-tmp/missing-host-plugin-auv3-short-format"
            "-DFORMAT_FLAG=-f"
            "-DFORMAT=AUv3"
            "-DEXPECTED_EXIT=1"
            "-DEXPECTED_REGEX=pulp host: failed to load"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_cli_host_error.cmake")
    set_tests_properties(cli-host-missing-path-auv3-short-format PROPERTIES
        PASS_REGULAR_EXPRESSION "verified CLI host contract")

    add_test(NAME cli-host-missing-path-with-id
        COMMAND "${CMAKE_COMMAND}"
            "-DCLI=$<TARGET_FILE:pulp-cli>"
            "-DWORKING_DIR=${CMAKE_SOURCE_DIR}"
            "-DPLUGIN_PATH=${CMAKE_BINARY_DIR}/test-tmp/missing-host-plugin-with-id"
            "-DUNIQUE_ID=com.example.Missing"
            "-DFORMAT=clap"
            "-DEXPECTED_EXIT=1"
            "-DEXPECTED_REGEX=pulp host: failed to load"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_cli_host_error.cmake")
    set_tests_properties(cli-host-missing-path-with-id PROPERTIES
        PASS_REGULAR_EXPRESSION "verified CLI host contract")

    add_test(NAME cli-host-missing-path-rescan-hint
        COMMAND "${CMAKE_COMMAND}"
            "-DCLI=$<TARGET_FILE:pulp-cli>"
            "-DWORKING_DIR=${CMAKE_SOURCE_DIR}"
            "-DPLUGIN_PATH=${CMAKE_BINARY_DIR}/test-tmp/missing-host-plugin-rescan-hint"
            "-DFORMAT=clap"
            "-DEXPECTED_EXIT=1"
            "-DEXPECTED_REGEX=Re-scan with .*pulp scan"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_cli_host_error.cmake")
    set_tests_properties(cli-host-missing-path-rescan-hint PROPERTIES
        PASS_REGULAR_EXPRESSION "verified CLI host contract")

    # Exercise the new `pulp coverage` dispatch (cmd_coverage.cpp).
    # `pulp coverage` with no args prints the usage banner and exits 0;
    # `pulp coverage --help` proves the help alias; `pulp coverage bogus`
    # prints the unknown-subcommand error and exits 1; and
    # `pulp coverage diff` runs with PULP_SKIP_DIFF_COVER=1 so the test
    # covers the CLI->script handoff without paying the coverage build cost.
    add_test(NAME cli-coverage-help
        COMMAND pulp-cli coverage
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-coverage-help PROPERTIES
        PASS_REGULAR_EXPRESSION "pulp coverage")

    add_test(NAME cli-coverage-help-flag
        COMMAND pulp-cli coverage --help
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-coverage-help-flag PROPERTIES
        PASS_REGULAR_EXPRESSION "diff \\[TARGET")

    # `pulp coverage <bogus>` exits non-zero on the unknown-subcommand path.
    # WILL_FAIL inverts the exit-code expectation — pass when the CLI exits
    # with a non-zero code (which it does after printing the diagnostic and
    # the usage banner).
    add_test(NAME cli-coverage-unknown-subcommand
        COMMAND pulp-cli coverage bogus-subcommand
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-coverage-unknown-subcommand PROPERTIES
        WILL_FAIL TRUE)

    # `pulp coverage diff` exercises the run_coverage_diff branch which
    # shells out to tools/scripts/local_diff_cover.sh. Setting
    # PULP_SKIP_DIFF_COVER=1 makes the script exit 0 immediately, so this
    # test covers the dispatch + shell-out wiring without paying the
    # configure+build cost.
    add_test(NAME cli-coverage-diff-skip
        COMMAND pulp-cli coverage diff
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-coverage-diff-skip PROPERTIES
        ENVIRONMENT "PULP_SKIP_DIFF_COVER=1"
        PASS_REGULAR_EXPRESSION "skipped via PULP_SKIP_DIFF_COVER=1")

    # Exercise the `pulp dsp` dispatch (cmd_dsp.cpp) and, through it, the
    # capability registry itself. `--check` is the load-bearing one: it is the
    # gate that fails when a catalog gains a capability without the snapshot
    # being regenerated, so a test that only proved the help banner would not
    # prove the thing worth proving.
    add_test(NAME cli-dsp-help
        COMMAND pulp-cli dsp
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-dsp-help PROPERTIES
        PASS_REGULAR_EXPRESSION "pulp dsp")

    add_test(NAME cli-dsp-help-flag
        COMMAND pulp-cli dsp --help
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-dsp-help-flag PROPERTIES
        PASS_REGULAR_EXPRESSION "capabilities")

    add_test(NAME cli-dsp-unknown-subcommand
        COMMAND pulp-cli dsp bogus-subcommand
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-dsp-unknown-subcommand PROPERTIES
        WILL_FAIL TRUE)

    # The registry must agree with the catalog headers as committed. This is
    # the freshness gate; it fails if a baked param is added without
    # `pulp dsp capabilities --write`.
    add_test(NAME cli-dsp-capabilities-check
        COMMAND pulp-cli dsp capabilities --check
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-dsp-capabilities-check PROPERTIES
        PASS_REGULAR_EXPRESSION "no collisions")

    # The emitted registry is well-formed JSON carrying a non-empty surface.
    add_test(NAME cli-dsp-capabilities-json
        COMMAND pulp-cli dsp capabilities --json
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-dsp-capabilities-json PROPERTIES
        PASS_REGULAR_EXPRESSION "\"baked_params\"")

    # Keep the state-changing projection isolated from the source tree: the
    # fixture owns its catalog, script copy, and generated snapshot.
    add_test(NAME cli-dsp-capabilities-write
        COMMAND "${CMAKE_COMMAND}"
            "-DPULP_CLI=$<TARGET_FILE:pulp-cli>"
            "-DSCRIPT_SOURCE=${CMAKE_SOURCE_DIR}/tools/scripts/dsp_capability_registry.py"
            "-DFIXTURE_ROOT=${CMAKE_BINARY_DIR}/test-tmp/cli-dsp-capabilities-write"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/test_dsp_capabilities_write.cmake")

    # The dynamics catalog moved its factory bodies out of the public header.
    # Keep a focused regression on source mapping, descriptor exclusion, and
    # the exact dynamics factory/parameter surface.
    add_test(NAME cli-dsp-capabilities-dynamics-regression
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_dsp_capability_registry.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")

    # Exercise the `pulp minos` dispatch (cmd_minos.cpp): usage banner,
    # help alias, unknown-subcommand error, the measure->script handoff
    # (measure the CLI binary itself, which always exists), and the
    # sweep dry-run plan (no clone/build cost).
    add_test(NAME cli-minos-help
        COMMAND pulp-cli minos
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-minos-help PROPERTIES
        PASS_REGULAR_EXPRESSION "pulp minos")

    add_test(NAME cli-minos-help-flag
        COMMAND pulp-cli minos --help
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-minos-help-flag PROPERTIES
        PASS_REGULAR_EXPRESSION "measure <binary>")

    add_test(NAME cli-minos-unknown-subcommand
        COMMAND pulp-cli minos bogus-subcommand
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-minos-unknown-subcommand PROPERTIES
        WILL_FAIL TRUE)

    # `pulp minos measure` with no path is a usage error (exit 1).
    add_test(NAME cli-minos-measure-no-path
        COMMAND pulp-cli minos measure
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-minos-measure-no-path PROPERTIES
        WILL_FAIL TRUE)

    # `pulp minos measure <cli-binary>` measures a real Mach-O/ELF/PE and
    # prints "<kind> <floor>" — covers the CLI->measure_min_os.py handoff.
    add_test(NAME cli-minos-measure-self
        COMMAND pulp-cli minos measure "$<TARGET_FILE:pulp-cli>"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-minos-measure-self PROPERTIES
        PASS_REGULAR_EXPRESSION "(macho|elf|pe) ")

    # `pulp minos sweep --sdk-prefix <x> --dry-run` prints the plan without
    # cloning or building — covers the CLI->sdk_consumer_sweep.py handoff.
    # The consumer registry lives in the private `planning` submodule, which a
    # fresh clone and every CI runner may legitimately lack; skip rather than
    # fail there, so this stays a real assertion where the registry exists.
    add_test(NAME cli-minos-sweep-dryrun
        COMMAND pulp-cli minos sweep --sdk-prefix /nonexistent --dry-run
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-minos-sweep-dryrun PROPERTIES
        PASS_REGULAR_EXPRESSION "Planned sweep:"
        SKIP_REGULAR_EXPRESSION "consumers registry not found")

    # `pulp minos update --to <ver>` (dry-run, --only a single repo so it clones
    # at most one; the dispatch + script-handoff is what's under test). A bad
    # --to is rejected fast without cloning.
    add_test(NAME cli-minos-update-bad-version
        COMMAND pulp-cli minos update --to not-a-version
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-minos-update-bad-version PROPERTIES
        WILL_FAIL TRUE)

    # `pulp minos publish-runbook` reads the registry and prints steps — no clone,
    # no build. Covers the CLI->sdk_consumer_update.py handoff deterministically.
    add_test(NAME cli-minos-publish-runbook
        COMMAND pulp-cli minos publish-runbook --to 0.640.0
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-minos-publish-runbook PROPERTIES
        PASS_REGULAR_EXPRESSION "Republish runbook"
        SKIP_REGULAR_EXPRESSION "consumers registry not found")

    add_test(NAME cli-audio-excerpt-find-invalid-top
        COMMAND "${CMAKE_COMMAND}"
            "-DCLI=$<TARGET_FILE:pulp-cli>"
            "-DWORKING_DIR=${CMAKE_SOURCE_DIR}"
            "-DFLAG=--top"
            "-DVALUE=foo"
            "-DEXPECTED_EXIT=1"
            "-DEXPECTED_REGEX=Error: invalid value for --top: foo"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_cli_error.cmake")
    set_tests_properties(cli-audio-excerpt-find-invalid-top PROPERTIES
        PASS_REGULAR_EXPRESSION "verified CLI failure contract")

    add_test(NAME cli-audio-excerpt-find-invalid-min-score
        COMMAND "${CMAKE_COMMAND}"
            "-DCLI=$<TARGET_FILE:pulp-cli>"
            "-DWORKING_DIR=${CMAKE_SOURCE_DIR}"
            "-DFLAG=--min-score"
            "-DVALUE=NaNx"
            "-DEXPECTED_EXIT=1"
            "-DEXPECTED_REGEX=Error: invalid value for --min-score: NaNx"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_cli_error.cmake")
    set_tests_properties(cli-audio-excerpt-find-invalid-min-score PROPERTIES
        PASS_REGULAR_EXPRESSION "verified CLI failure contract")

    # Verify 'new' alias is removed — should print unknown command
    add_test(NAME cli-no-new-alias
        COMMAND pulp-cli new --help
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-no-new-alias PROPERTIES
        PASS_REGULAR_EXPRESSION "Unknown command")

    # `pulp loop --help` always renders the focus-mode help banner and
    # exits 0. Behavior-level tests for --status / --off / --platform
    # live in test/test_cli_shellout.cpp under [issue-940].
    add_test(NAME cli-loop-help
        COMMAND pulp-cli loop --help
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-loop-help PROPERTIES
        PASS_REGULAR_EXPRESSION "leveraged-prototype focus mode")

    # `pulp projects` help path should always print a usage banner
    # listing list/add/remove. The test uses a throwaway PULP_HOME so it
    # doesn't mutate the developer's real registry when invoked from
    # `ctest`.
    add_test(NAME cli-projects-help
        COMMAND pulp-cli projects --help
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-projects-help PROPERTIES
        ENVIRONMENT "PULP_HOME=${CMAKE_BINARY_DIR}/test-tmp/pulp-home-help"
        PASS_REGULAR_EXPRESSION "pulp projects list")

    add_test(NAME cli-projects-list-empty
        COMMAND pulp-cli projects list
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-projects-list-empty PROPERTIES
        ENVIRONMENT "PULP_HOME=${CMAKE_BINARY_DIR}/test-tmp/pulp-home-empty"
        PASS_REGULAR_EXPRESSION "no projects registered")

    # `pulp doctor --versions --json` should emit a JSON object with a
    # projects array (empty is fine — the array is always present).
    add_test(NAME cli-doctor-versions-json
        COMMAND pulp-cli doctor --versions --json
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-doctor-versions-json PROPERTIES
        ENVIRONMENT "PULP_UPDATE_CHECK_DISABLED=1;PULP_HOME=${CMAKE_BINARY_DIR}/test-tmp/pulp-home-json"
        PASS_REGULAR_EXPRESSION "\"projects\":")

    # `pulp doctor --caches`: on a fresh empty cache root the
    # command should exit 0 and report "no entries". Using a brand-new
    # tempdir as the cache root via the documented env-var override
    # means the test never touches the developer's real
    # ~/Library/Caches/Pulp/.
    add_test(NAME cli-doctor-caches-empty
        COMMAND pulp-cli doctor --caches
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-doctor-caches-empty PROPERTIES
        ENVIRONMENT "${_pulp_cli_caches_ctest_env}"
        PASS_REGULAR_EXPRESSION "Pulp FetchContent cache")

    # `pulp doctor --caches --json` should emit the documented JSON
    # shape so scripts can parse it. Also exercises the JSON renderer
    # on the empty path.
    add_test(NAME cli-doctor-caches-json
        COMMAND pulp-cli doctor --caches --json
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cli-doctor-caches-json PROPERTIES
        ENVIRONMENT "${_pulp_cli_caches_ctest_env}"
        PASS_REGULAR_EXPRESSION "\"healthy\":")

    # After every definition above: naming a test before it exists is a
    # configure error.
    set_tests_properties(
        cli-help
        cli-forge-catalog-json
        cli-forge-help
        cli-forge-help-flag
        cli-forge-unknown-subcommand
        cli-doctor
        cli-doctor-widgetbridge-generated-api
        cli-doctor-versions
        cli-doctor-ci
        cli-doctor-validators
        cli-doctor-host-quirks
        cli-doctor-host-quirks-off
        cli-doctor-host-quirks-validated
        cli-status
        cli-create-help
        cli-run-help
        cli-cache-status
        cli-cache-help
        cli-audio-help
        cli-audio-formats-json
        cli-audio-sampler-mip-help
        cli-coverage-help
        cli-coverage-help-flag
        cli-coverage-unknown-subcommand
        cli-coverage-diff-skip
        cli-dsp-help
        cli-dsp-help-flag
        cli-dsp-unknown-subcommand
        cli-dsp-capabilities-check
        cli-dsp-capabilities-json
        cli-minos-help
        cli-minos-help-flag
        cli-minos-unknown-subcommand
        cli-minos-measure-no-path
        cli-minos-measure-self
        cli-minos-sweep-dryrun
        cli-minos-update-bad-version
        cli-minos-publish-runbook
        cli-no-new-alias
        cli-loop-help
        cli-projects-help
        cli-projects-list-empty
        cli-doctor-versions-json
        cli-doctor-caches-empty
        cli-doctor-caches-json
        cli-forge-catalog-write
        cli-cache-status-subdir
        cli-host-help
        cli-host-missing-args
        cli-host-missing-path-auv3-short-format
        cli-host-missing-path-with-id
        cli-host-missing-path-rescan-hint
        cli-dsp-capabilities-write
        cli-audio-excerpt-find-invalid-top
        cli-audio-excerpt-find-invalid-min-score
        PROPERTIES
        PULP_SELECT_WITH_TARGETS "pulp-cli"
        REQUIRED_FILES "$<TARGET_FILE:pulp-cli>")
endif()
