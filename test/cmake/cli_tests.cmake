# CLI unit and shellout test target registrations.
# Included by test/CMakeLists.txt; keep related test registrations here.

add_executable(pulp-test-inspector-shipping-report
    test_inspector_shipping_report.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/inspector_shipping_report.cpp)
target_include_directories(pulp-test-inspector-shipping-report PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/inspect/include
    ${choc_SOURCE_DIR})
target_link_libraries(pulp-test-inspector-shipping-report PRIVATE
    pulp::inspect-protocol Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-inspector-shipping-report
    PROPERTIES LABELS "inspect;ship;cli")

# CLI design binding tests
add_executable(pulp-test-cli-design-binding test_cli_design_binding.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/design_binding.cpp
)
target_include_directories(pulp-test-cli-design-binding PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-test-cli-design-binding PRIVATE Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-design-binding
    PROPERTIES LABELS "parser-import")

# `pulp ui` keeps the user-facing help contract in the native dispatcher while
# delegating to the Python emitter in a checkout that carries it, or to
# `vellum ui` elsewhere. Test the help path and both forwarding boundaries
# without launching a subprocess.
add_executable(pulp-test-cli-ui-command
    test_cli_ui.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/cmd_ui.cpp
)
target_include_directories(pulp-test-cli-ui-command PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/core/runtime/include)
target_link_libraries(pulp-test-cli-ui-command PRIVATE Catch2::Catch2WithMain)
target_link_libraries(pulp-test-cli-ui-command PRIVATE pulp::runtime)
get_target_property(_pulp_cli_ui_links pulp-test-cli-ui-command LINK_LIBRARIES)
if(NOT "${_pulp_cli_ui_links}" MATCHES "pulp::runtime")
    message(FATAL_ERROR
        "pulp-test-cli-ui-command must link pulp::runtime for runtime headers")
endif()
catch_discover_tests(pulp-test-cli-ui-command
    PROPERTIES LABELS "cli;ui")

# `pulp import-design` without the importer maps each lane to its
# `vellum import` spelling.
add_executable(pulp-test-cli-import-design-moved
    test_cli_import_design_moved.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/import_design_moved.cpp)
target_include_directories(pulp-test-cli-import-design-moved PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-test-cli-import-design-moved PRIVATE Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-import-design-moved
    PROPERTIES LABELS "cli;import")

# CLI create target selection tests
add_executable(pulp-test-cli-create-targets test_cli_create_targets.cpp ${CMAKE_SOURCE_DIR}/tools/cli/create_build_commands.cpp ${CMAKE_SOURCE_DIR}/tools/cli/shell_quote.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/create_targets.cpp
)
target_include_directories(pulp-test-cli-create-targets PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-test-cli-create-targets PRIVATE Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-create-targets)

add_executable(pulp-test-cli-overflow-selector
    test_cli_overflow_selector.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/overflow_selector.cpp)
target_include_directories(pulp-test-cli-overflow-selector PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${choc_SOURCE_DIR})
target_link_libraries(pulp-test-cli-overflow-selector PRIVATE Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-overflow-selector)

add_executable(pulp-test-cli-configure-defaults test_cli_configure_defaults.cpp)
target_include_directories(pulp-test-cli-configure-defaults PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-test-cli-configure-defaults PRIVATE
    pulp::platform
    Catch2::Catch2WithMain)
target_compile_definitions(pulp-test-cli-configure-defaults PRIVATE
    PULP_BUILD_DIR="${CMAKE_BINARY_DIR}")
catch_discover_tests(pulp-test-cli-configure-defaults)

# CLI create shell-out edge tests. These launch the built CLI but stay on
# fail-fast paths that do not run doctor, build, or network setup. One case
# configures a --ci project against a stub SDK, with Catch2 served from this
# build's own source copy so the configure stays offline.
add_executable(pulp-test-cli-create-shellout test_cli_create_shellout.cpp)
target_link_libraries(pulp-test-cli-create-shellout PRIVATE
    pulp::platform
    Catch2::Catch2WithMain)
target_compile_definitions(pulp-test-cli-create-shellout PRIVATE
    PULP_BUILD_DIR="${CMAKE_BINARY_DIR}"
    PULP_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    PULP_CMAKE_COMMAND="${CMAKE_COMMAND}"
    PULP_EXPECTED_SDK_VERSION="${PROJECT_VERSION}"
    PULP_CHOC_SOURCE_DIR="${choc_SOURCE_DIR}")
if(catch2_SOURCE_DIR)
    target_compile_definitions(pulp-test-cli-create-shellout PRIVATE
        PULP_CATCH2_SOURCE_DIR="${catch2_SOURCE_DIR}")
endif()
catch_discover_tests(pulp-test-cli-create-shellout PROPERTIES LABELS "cli;create")
# `pulp create` reads the package kits and the built-in gain template (and
# checks for a standalone variant of it), and the dependency-kit case copies
# the package registry.
pulp_test_data(pulp-test-cli-create-shellout NO_DEFINE PATHS
    fixtures/packages/simple-plugin-template
    fixtures/packages/gain-dsp-kit
    tools/templates/gain
    tools/templates/agent-toolkit
    tools/templates/effect
    tools/templates/instrument
    tools/templates/standalone
    tools/packages/registry.json
    # Copied into the stand-in checkout for the in-tree case's doctor gate.
    tools/scripts/generate_widget_bridge_api.py
    core/view/src/widget_bridge_api_manifest.tsv
    packages/pulp-react/src/bridge-globals.generated.d.ts
    packages/pulp-react/src/bridge-mock-functions.generated.ts
    packages/pulp-react/src/bridge-mock-safe-functions.generated.ts
    docs/reference/js-bridge.md
    # The --ui vellum case compiles the generated project against these headers,
    # and its configure writes the notices and probes two platform sources.
    core/audio/include
    core/dataplane/include
    core/format/include
    core/midi/include
    core/runtime/include
    core/state/include
    NOTICE.md
    tools/deps/manifest.json
    tools/deps/notices.py
    core/render/src/metal_surface_mac.mm
    integrations/legacy-platform-hosts/ios/src/au_view_controller_ios.mm
    # The package dependency root is found by a packages.lock.json probe.
    ABSENT packages.lock.json)

# Every `pulp create` plugin template, expanded and built with its own test.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/create_template_tests.cmake")

# CLI import substrate tests — detection engine, JSON-over-stdio SPI runner,
# install-hint path, and the vendor-agnostic source guard. Links the import
# logic directly (pure functions) and shells out to the built CLI for the
# install-hint / detect / end-to-end paths.
add_executable(pulp-test-cli-import
    test_cli_import.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/import_detect.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/import_spi.cpp
)
target_include_directories(pulp-test-cli-import PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-test-cli-import PRIVATE
    pulp::platform
    Catch2::Catch2WithMain)
pulp_test_data(pulp-test-cli-import PATHS tools/import/known-frameworks.json)
# The spawned pulp-cpp reads the shipped tool registry to find an importer.
pulp_test_data(pulp-test-cli-import NO_DEFINE PATHS tools/packages/tool-registry.json)
catch_discover_tests(pulp-test-cli-import
    PROPERTIES LABELS "parser-import")

# CLI import EMIT materialisation: manifest parse, write-plan, output denylist
# scan (all pure), plus an end-to-end shell-out through a mock emit responder.
# Links the pure import-emit logic directly.
add_executable(pulp-test-cli-import-emit
    test_cli_import_emit.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/import_emit.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/import_emit_scan.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/import_detect.cpp
)
target_include_directories(pulp-test-cli-import-emit PRIVATE ${CMAKE_SOURCE_DIR}
    # Header-only pulp/runtime/safe_relative_path.hpp; no pulp::runtime link.
    ${CMAKE_SOURCE_DIR}/core/runtime/include)
target_link_libraries(pulp-test-cli-import-emit PRIVATE
    pulp::platform
    Catch2::Catch2WithMain)
target_compile_definitions(pulp-test-cli-import-emit PRIVATE
    PULP_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# The spawned pulp-cpp reads the shipped tool registry to find an importer.
pulp_test_data(pulp-test-cli-import-emit NO_DEFINE PATHS tools/packages/tool-registry.json)
catch_discover_tests(pulp-test-cli-import-emit
    PROPERTIES LABELS "parser-import")

# CLI import IMPORTER_TERMS accept-gate + provenance check. Links the pure
# acceptance-store logic directly, shells out to the built CLI for the
# accept-to-run gate behavior, and shells out to the Python provenance audit.
add_executable(pulp-test-cli-import-terms
    test_cli_import_terms.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/import_terms.cpp
)
target_include_directories(pulp-test-cli-import-terms PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-test-cli-import-terms PRIVATE
    pulp::platform
    Catch2::Catch2WithMain)
pulp_test_data(pulp-test-cli-import-terms
    PATHS tools/scripts/check_import_provenance.py tools/import/known-frameworks.json)
catch_discover_tests(pulp-test-cli-import-terms
    PROPERTIES LABELS "parser-import")

# `pulp run` flag parser unit tests. Pure parser, no I/O,
# no project resolution. The shell-out CLI behavior for the same
# flags lives in test_cli_shellout.cpp.
add_executable(pulp-test-cli-run-options
    test_cli_run_options.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/cmd_run_parse.cpp
)
target_include_directories(pulp-test-cli-run-options PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-test-cli-run-options PRIVATE Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-run-options)

# Fixture binary for the `pulp run --headless --screenshot`
# shell-out test. Stands in for a plugin standalone: writes a tiny valid
# PNG when given --screenshot <path> (or PULP_SCREENSHOT=<path>) so the
# end-to-end CI-validation contract has a deterministic, dependency-free
# target.
add_executable(pulp-test-cli-run-fixture fixtures/cli_run_fixture.cpp)
set_target_properties(pulp-test-cli-run-fixture PROPERTIES
    OUTPUT_NAME "pulp-cli-run-fixture")

# CLI shell-out behavior tests — launches the built `pulp` binary.
#
# The build dependency on `pulp-cli` (and the PULP_CLI_BINARY definition that
# names its real output) is attached from tools/cli/CMakeLists.txt: test/ is
# configured before tools/cli, so `if(TARGET pulp-cli)` is false here and a
# guard written in this file silently never fires. Add a new shell-out suite
# to the list there, not to a guard here.
function(pulp_bind_cli_shellout_target target)
    # The condition below mirrors the one the root CMakeLists uses to decide
    # whether tools/cli is added at all. It is NOT interchangeable with
    # `if(TARGET pulp-cli)`: the root adds test/ before tools/cli, so that
    # target does not exist yet while this runs and such a guard silently
    # binds nothing. The path is composed rather than taken from
    # $<TARGET_FILE:pulp-cli> for the same reason, and add_dependencies
    # resolves the name at generate time, so naming it here is fine.
    if(NOT ANDROID AND NOT IOS AND PULP_ENABLE_GPU AND PROJECT_IS_TOP_LEVEL)
        # These tests launch the CLI, so it has to be built before they run.
        # Without this a shellout test can execute against a stale binary, or
        # in a clean tree against one that was never built.
        add_dependencies(${target} pulp-cli)
        set(_pulp_cli_path "${CMAKE_BINARY_DIR}/tools/cli/pulp-cpp${CMAKE_EXECUTABLE_SUFFIX}")
        if(CMAKE_CONFIGURATION_TYPES)
            set(_pulp_cli_path "${CMAKE_BINARY_DIR}/tools/cli/$<CONFIG>/pulp-cpp${CMAKE_EXECUTABLE_SUFFIX}")
        endif()
        target_compile_definitions(${target} PRIVATE
            PULP_CLI_BINARY="${_pulp_cli_path}")
    endif()
endfunction()

add_executable(pulp-test-cli-shellout test_cli_shellout.cpp test_cli_fmt_shellout.cpp
    test_cli_licenses.cpp)
target_link_libraries(pulp-test-cli-shellout PRIVATE pulp::platform pulp::audio Catch2::Catch2WithMain)
target_compile_definitions(pulp-test-cli-shellout PRIVATE
    PULP_TEST_INSPECTOR_ENABLED=$<BOOL:${PULP_ENABLE_INSPECTOR}>)
pulp_bind_cli_shellout_target(pulp-test-cli-shellout)
# `pulp doctor` and `pulp status` walk the checkout, and `pulp docs` reads an
# open-ended set of documents, all through the spawned pulp-cpp.
pulp_test_data(pulp-test-cli-shellout WHOLE_CHECKOUT)

# Give the six landed music drum cases a CLI-only target in Vellum mode.
if(NOT ANDROID AND NOT IOS AND PULP_ENABLE_GPU AND PROJECT_IS_TOP_LEVEL)
    add_executable(pulp-test-cli-music test_cli_music_drum_hit.cpp)
    target_link_libraries(pulp-test-cli-music PRIVATE
        pulp::platform pulp::audio Catch2::Catch2WithMain)
    pulp_bind_cli_shellout_target(pulp-test-cli-music)
    pulp_test_spawns(pulp-test-cli-music pulp-cli)
    catch_discover_tests(pulp-test-cli-music PROPERTIES LABELS "cli;music")
endif()

# The graph CLI's `--json` codes are compared with the C++ GraphPatch code
# names for the same files, so this suite links the host library and drives
# the built CLI.
if(TARGET pulp-host)
    add_executable(pulp-test-cli-graph-code-parity test_cli_graph_code_parity.cpp)
    target_link_libraries(pulp-test-cli-graph-code-parity PRIVATE
        pulp::host pulp::audio pulp::platform Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-cli-graph-code-parity PRIVATE
        PULP_CLI_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
    pulp_test_data(pulp-test-cli-graph-code-parity
        PATHS test/test_cli_graph_code_parity.cpp)
    pulp_bind_cli_shellout_target(pulp-test-cli-graph-code-parity)
    pulp_test_spawns(pulp-test-cli-graph-code-parity pulp-cli)
    catch_discover_tests(pulp-test-cli-graph-code-parity)
endif()

# `pulp graph save --saved-identity` on spectral graphs through the built CLI.
if(TARGET pulp-host)
    add_executable(pulp-test-cli-graph-spectral-saved-identity
        test_cli_graph_spectral_saved_identity.cpp)
    target_link_libraries(pulp-test-cli-graph-spectral-saved-identity PRIVATE
        pulp::host pulp::platform Catch2::Catch2WithMain)
    pulp_bind_cli_shellout_target(pulp-test-cli-graph-spectral-saved-identity)
    # The MCP diff operation is checked against the same CLI binary. The MCP
    # core is defined after test/, so this mirrors the root guard rather than
    # testing for its target.
    if(NOT ANDROID AND NOT IOS AND PULP_ENABLE_GPU AND PROJECT_IS_TOP_LEVEL)
        target_link_libraries(pulp-test-cli-graph-spectral-saved-identity PRIVATE pulp-mcp-core)
        target_compile_definitions(pulp-test-cli-graph-spectral-saved-identity PRIVATE
            PULP_TEST_GRAPH_DIFF_MCP=1)
    endif()
    pulp_test_spawns(pulp-test-cli-graph-spectral-saved-identity pulp-cli pulp-mcp)
    catch_discover_tests(pulp-test-cli-graph-spectral-saved-identity)
endif()

add_executable(pulp-test-cli-overflow-shellout test_cli_overflow_shellout.cpp)
target_link_libraries(pulp-test-cli-overflow-shellout PRIVATE
    pulp::platform
    Catch2::Catch2WithMain)
pulp_bind_cli_shellout_target(pulp-test-cli-overflow-shellout)
catch_discover_tests(pulp-test-cli-overflow-shellout)

# The sampler-mip shell-out test verifies that the published sidecar is also
# consumable by the example runtime. Keep its probe in the test graph even when
# the release-path configuration deliberately disables example targets.
include(${CMAKE_SOURCE_DIR}/examples/PulpSampler/pulp_sampler_sources.cmake)
add_executable(pulp-sampler-cli-sidecar-probe
    ${PULP_SAMPLER_IMPLEMENTATION}
    ${CMAKE_SOURCE_DIR}/examples/PulpSampler/test_sampler_cli_sidecar_probe.cpp)
target_link_libraries(pulp-sampler-cli-sidecar-probe PRIVATE
    pulp::format pulp::audio pulp::signal)
target_include_directories(pulp-sampler-cli-sidecar-probe PRIVATE
    ${CMAKE_SOURCE_DIR}/examples/PulpSampler)
add_dependencies(pulp-test-cli-shellout pulp-sampler-cli-sidecar-probe)
target_compile_definitions(pulp-test-cli-shellout PRIVATE
    PULP_SAMPLER_SIDECAR_PROBE_BINARY="$<TARGET_FILE:pulp-sampler-cli-sidecar-probe>")
# Depend on the fixture binary so the headless/screenshot
# end-to-end test has its target ready in the build tree.
if(TARGET pulp-test-cli-run-fixture)
    add_dependencies(pulp-test-cli-shellout pulp-test-cli-run-fixture)
endif()
pulp_test_spawns(pulp-test-cli-shellout pulp-import-design)
if(APPLE)
    catch_discover_tests(pulp-test-cli-shellout TEST_SPEC "~[hdiutil]")
    catch_discover_tests(pulp-test-cli-shellout
        TEST_SPEC "[hdiutil]"
        PROPERTIES RESOURCE_LOCK pulp_hdiutil)
else()
    catch_discover_tests(pulp-test-cli-shellout)
endif()

# These cases run in Vellum-mode merge checks without the import-design helper.
# Their only spawned repository executable is the configured pulp CLI.
if(NOT ANDROID AND NOT IOS AND PULP_ENABLE_GPU AND PROJECT_IS_TOP_LEVEL)
add_executable(pulp-test-cli-upgrade-shellout test_cli_upgrade_shellout.cpp)
target_link_libraries(pulp-test-cli-upgrade-shellout PRIVATE
    pulp::platform Catch2::Catch2WithMain)
pulp_bind_cli_shellout_target(pulp-test-cli-upgrade-shellout)
pulp_test_spawns(pulp-test-cli-upgrade-shellout pulp-cli)
catch_discover_tests(pulp-test-cli-upgrade-shellout)

add_executable(pulp-test-cli-audio-heritage test_cli_audio_heritage.cpp)
target_link_libraries(pulp-test-cli-audio-heritage PRIVATE
    pulp::platform pulp::audio Catch2::Catch2WithMain)
pulp_bind_cli_shellout_target(pulp-test-cli-audio-heritage)
pulp_test_spawns(pulp-test-cli-audio-heritage pulp-cli)
catch_discover_tests(pulp-test-cli-audio-heritage)

add_executable(pulp-test-cli-timeline-render test_cli_timeline_render_shellout.cpp)
target_link_libraries(pulp-test-cli-timeline-render PRIVATE
    pulp::platform Catch2::Catch2WithMain)
pulp_bind_cli_shellout_target(pulp-test-cli-timeline-render)
pulp_test_spawns(pulp-test-cli-timeline-render pulp-cli)
catch_discover_tests(pulp-test-cli-timeline-render)
endif()
if(TARGET pulp::inspect-client)
    add_executable(pulp-test-cli-inspect-shellout test_cli_inspect_shellout.cpp)
    target_link_libraries(pulp-test-cli-inspect-shellout PRIVATE
        pulp::platform
        pulp::inspect-client
        Catch2::Catch2WithMain)
    pulp_bind_cli_shellout_target(pulp-test-cli-inspect-shellout)
    catch_discover_tests(pulp-test-cli-inspect-shellout)
endif()
# `pulp loop` shell-out tests. Shares test_cli_shellout_helpers.hpp
# with the parent CLI shell-out target and the scan/projects sibling.
add_executable(pulp-test-cli-shellout-loop test_cli_shellout_loop.cpp)
target_link_libraries(pulp-test-cli-shellout-loop PRIVATE pulp::platform Catch2::Catch2WithMain)
pulp_bind_cli_shellout_target(pulp-test-cli-shellout-loop)
catch_discover_tests(pulp-test-cli-shellout-loop)
# `pulp scan` + `pulp projects list` shell-out tests. Shares the CLI
# shell-out helpers with the sibling shell-out targets.
add_executable(pulp-test-cli-shellout-scan-projects test_cli_shellout_scan_projects.cpp)
target_link_libraries(pulp-test-cli-shellout-scan-projects PRIVATE pulp::platform Catch2::Catch2WithMain)
pulp_bind_cli_shellout_target(pulp-test-cli-shellout-scan-projects)
catch_discover_tests(pulp-test-cli-shellout-scan-projects)
# `pulp pr` shell-out tests: pr.workflow validation, Shipyard binary pin
# handling, and native fallback. Shares the helper header with the
# sibling shell-out targets.
add_executable(pulp-test-cli-shellout-pr test_cli_shellout_pr.cpp)
target_link_libraries(pulp-test-cli-shellout-pr PRIVATE pulp::platform Catch2::Catch2WithMain)
pulp_bind_cli_shellout_target(pulp-test-cli-shellout-pr)
# `pulp status` walks the checkout through the spawned pulp-cpp.
pulp_test_data(pulp-test-cli-shellout-pr WHOLE_CHECKOUT)
catch_discover_tests(pulp-test-cli-shellout-pr)

# CLI lifecycle-command shell-out tests: pulp doctor / pulp dev /
# pulp design / pulp sdk / pulp upgrade. These cover the lifecycle and
# diagnostics surface of the CLI.
add_executable(pulp-test-cli-shellout-lifecycle test_cli_shellout_lifecycle.cpp)
target_link_libraries(pulp-test-cli-shellout-lifecycle PRIVATE pulp::platform Catch2::Catch2WithMain)
if(TARGET pulp::inspect-client)
    target_link_libraries(pulp-test-cli-shellout-lifecycle PRIVATE pulp::events)
    target_compile_definitions(pulp-test-cli-shellout-lifecycle PRIVATE
        PULP_TEST_CONTROL_HEALTH_ENABLED=1)
else()
    target_compile_definitions(pulp-test-cli-shellout-lifecycle PRIVATE
        PULP_TEST_CONTROL_HEALTH_ENABLED=0)
endif()
# The in-tree Vellum UI mode builds pulp with its design commands served from
# Vellum (PULP_CLI_DESIGN_FROM_VELLUM in tools/cli/CMakeLists.txt): the offline
# verbs forward to `vellum design` and the live tool is retired; the design case
# checks that refusal there.
if(PULP_UI_FROM_VELLUM_IN_TREE)
    target_compile_definitions(pulp-test-cli-shellout-lifecycle PRIVATE
        PULP_TEST_CLI_DESIGN_FROM_VELLUM=1)
endif()
pulp_bind_cli_shellout_target(pulp-test-cli-shellout-lifecycle)
# `pulp doctor --versions` reads the plugin manifest through the spawned pulp-cpp.
pulp_test_data(pulp-test-cli-shellout-lifecycle NO_DEFINE PATHS .claude-plugin/plugin.json)
catch_discover_tests(pulp-test-cli-shellout-lifecycle)

# `pulp tweaks diff` shell-out tests. Drives the built binary against
# pulp-tweaks.json + design-snapshot fixtures and pins the clean /
# drifted / orphaned exit-code contract.
add_executable(pulp-test-cli-tweaks-shellout test_cli_tweaks_shellout.cpp)
target_link_libraries(pulp-test-cli-tweaks-shellout PRIVATE pulp::platform Catch2::Catch2WithMain)
pulp_bind_cli_shellout_target(pulp-test-cli-tweaks-shellout)
catch_discover_tests(pulp-test-cli-tweaks-shellout)

# CLI support sources shared by the lease / checkout / git-lock / docs tests,
# compiled once. Those tests compiled these sources with the same include
# directories, pulp::runtime's usage requirements and no definition the sources
# read (the docs test's PULP_SOURCE_DIR is read only by its test source), so one
# object per source serves all of them. A test that needs these sources built
# with different definitions must list them itself instead.
add_library(pulp-test-cli-support-objects OBJECT EXCLUDE_FROM_ALL
    ${CMAKE_SOURCE_DIR}/tools/cli/tartci_lease.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/cli_common.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/cli_watch_shell.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/focused_build.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/shell_quote.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/shell_redirect.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/cli_sdk.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/cli_doctor_helpers.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/fetchcontent_cache.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/projects_registry.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/update_check.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/version_diag.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/package_registry.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/package_registry_trust.cpp
)
target_include_directories(pulp-test-cli-support-objects PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tools/cli
    ${CMAKE_BINARY_DIR}/tools/cli)
target_link_libraries(pulp-test-cli-support-objects PRIVATE pulp::runtime)

# Pin shell_quote's per-platform contract so it can't
# silently regress to the pre-fix shape that broke `git fetch origin`
# on Windows by writing doubled backslashes into clone URLs.
add_executable(pulp-test-cli-shell-quote
    test_cli_shell_quote.cpp
    $<TARGET_OBJECTS:pulp-test-cli-support-objects>)
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/tools/cli")
configure_file(
    "${CMAKE_SOURCE_DIR}/tools/cli/pulp_version_gen.h.in"
    "${CMAKE_BINARY_DIR}/tools/cli/pulp_version_gen.h"
    @ONLY)
include("${CMAKE_SOURCE_DIR}/tools/cmake/PulpReleaseMatrix.cmake")
pulp_release_matrix_floor(PULP_RELEASE_CHECKSUM_MANIFEST_FLOOR checksum_manifest_floor)
configure_file(
    "${CMAKE_SOURCE_DIR}/tools/cli/release_floors_gen.h.in"
    "${CMAKE_BINARY_DIR}/tools/cli/release_floors_gen.h"
    @ONLY)
target_include_directories(pulp-test-cli-shell-quote PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tools/cli
    ${CMAKE_BINARY_DIR}/tools/cli)
target_link_libraries(pulp-test-cli-shell-quote PRIVATE
    pulp::runtime
    Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-shell-quote)

add_executable(pulp-test-cli-shipyard-pin
    test_cli_shipyard_pin.cpp
    $<TARGET_OBJECTS:pulp-test-cli-support-objects>)
target_include_directories(pulp-test-cli-shipyard-pin PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tools/cli
    ${CMAKE_BINARY_DIR}/tools/cli)
target_link_libraries(pulp-test-cli-shipyard-pin PRIVATE
    pulp::runtime
    Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-shipyard-pin)

add_executable(pulp-test-cli-checkout-dependencies
    test_cli_checkout_dependencies.cpp
    $<TARGET_OBJECTS:pulp-test-cli-support-objects>)
target_include_directories(pulp-test-cli-checkout-dependencies PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tools/cli
    ${CMAKE_BINARY_DIR}/tools/cli)
target_link_libraries(pulp-test-cli-checkout-dependencies PRIVATE
    pulp::runtime
    Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-checkout-dependencies)

add_executable(pulp-test-cli-tartci-lease
    test_cli_tartci_lease.cpp
    $<TARGET_OBJECTS:pulp-test-cli-support-objects>)
target_include_directories(pulp-test-cli-tartci-lease PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tools/cli
    ${CMAKE_BINARY_DIR}/tools/cli)
target_link_libraries(pulp-test-cli-tartci-lease PRIVATE
    pulp::runtime
    Catch2::Catch2WithMain)
# The build-dir lock cases drive the checkout's own tools/ci/build_dir_lock.py,
# which imports tools/scripts/process_liveness.py (and lists tools/scripts to find it).
pulp_test_data(pulp-test-cli-tartci-lease PATHS
    tools/ci/build_dir_lock.py
    tools/scripts/process_liveness.py)
catch_discover_tests(pulp-test-cli-tartci-lease)

# Stale git lock detection behind the `pulp doctor` "git locks" check.
# Links only the lock module so the held-lock control runs without the
# rest of the doctor helper surface.
add_executable(pulp-test-cli-git-lock-health
    test_cli_git_lock_health.cpp
    $<TARGET_OBJECTS:pulp-test-cli-support-objects>)
target_include_directories(pulp-test-cli-git-lock-health PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tools/cli
    ${CMAKE_BINARY_DIR}/tools/cli)
target_link_libraries(pulp-test-cli-git-lock-health PRIVATE
    pulp::runtime
    pulp::platform
    Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-git-lock-health)

add_executable(pulp-test-cli-docs-command
    test_cli_docs_command.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/cmd_docs.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/authority_navigation.cpp
    $<TARGET_OBJECTS:pulp-test-cli-support-objects>)
target_include_directories(pulp-test-cli-docs-command PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tools/cli
    ${CMAKE_BINARY_DIR}/tools/cli)
pulp_test_data(pulp-test-cli-docs-command PATHS docs/status/authority-navigation.schema.json)
target_link_libraries(pulp-test-cli-docs-command PRIVATE
    pulp::runtime
    Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-docs-command)

# Plugin ↔ CLI skew banner helper: shells out to bash with a
# staged `pulp` shim and asserts the banner copy + once-per-session
# semantics of `.agents/skills/_common/cli_version_check.sh`.
# The test file is POSIX-only (invokes /bin/bash) — on Windows we skip
# to avoid forcing a bash-for-Windows dependency into CI. The helper
# itself is plain POSIX shell, so wgpu/macOS don't factor in.
if(NOT WIN32)
    add_executable(pulp-test-cli-skew-banner test_cli_skew_banner.cpp)
    pulp_test_data(pulp-test-cli-skew-banner NO_DEFINE
        PATHS tools/scripts/cli_version_check.sh .claude-plugin/plugin.json)
    target_link_libraries(pulp-test-cli-skew-banner PRIVATE
        pulp::platform Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-cli-skew-banner PRIVATE
        PULP_REPO_ROOT="${CMAKE_SOURCE_DIR}")
    catch_discover_tests(pulp-test-cli-skew-banner
        PROPERTIES ENVIRONMENT "PULP_REPO_ROOT=${CMAKE_SOURCE_DIR}")
endif()

# CLI ship shell-out behavior tests — launches the built `pulp` binary
# for the non-destructive ship subcommand branches.
add_executable(pulp-test-cli-ship-shellout test_cli_ship_shellout.cpp)
target_link_libraries(pulp-test-cli-ship-shellout PRIVATE pulp::platform Catch2::Catch2WithMain)
# The release-artifact scan cases copy the real scanner and its list into a
# fake project so `pulp ship check` runs them over a fixture bundle.
pulp_test_data(pulp-test-cli-ship-shellout
    PATHS tools/cmake/PulpReleaseArtifactScan.cmake tools/cmake/release_artifact_forbidden.json)
if(APPLE)
    # A real Mach-O module carrying a local symbol, for the ship-time strip case.
    add_library(pulp-test-ship-strip-fixture MODULE fixtures/ship_strip/ship_strip_fixture.cpp)
    add_dependencies(pulp-test-cli-ship-shellout pulp-test-ship-strip-fixture)
    target_compile_definitions(pulp-test-cli-ship-shellout PRIVATE
        PULP_SHIP_STRIP_FIXTURE="$<TARGET_FILE:pulp-test-ship-strip-fixture>")
endif()
# hdiutil attaches temporary disk images through a machine-wide service. Keep
# the one real-image case parallel with ordinary CLI tests, but not with another
# real-image creator: under ctest -j8 that collision has stretched a 17-second
# case past its 90-second child-process deadline.
if(APPLE)
    catch_discover_tests(pulp-test-cli-ship-shellout TEST_SPEC "~[hdiutil]")
    catch_discover_tests(pulp-test-cli-ship-shellout
        TEST_SPEC "[hdiutil]"
        PROPERTIES RESOURCE_LOCK pulp_hdiutil)
else()
    catch_discover_tests(pulp-test-cli-ship-shellout)
endif()

# Ship-time PULP_TRACING guard. Pure header-only scanner (ship_tracing_guard.hpp);
# unit-tested against fixtures since the default/coverage config cannot build a
# real PULP_TRACING=ON binary. PULP_SOURCE_DIR lets the sync-guard case read the
# runtime source to prove the sentinel bytes still match.
# Ship-time PULP_DEV_BUILD guard: a header-only CMakeCache.txt reader
# (ship_dev_build_guard.hpp) proven against fixture caches. It reads the
# release profile's enforced list from the generated build_profile_gen.h.
add_executable(pulp-test-ship-dev-build-guard test_ship_dev_build_guard.cpp)
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/tools/cli")
configure_file(
    "${CMAKE_SOURCE_DIR}/tools/cli/build_profile_gen.h.in"
    "${CMAKE_BINARY_DIR}/tools/cli/build_profile_gen.h"
    @ONLY)
target_include_directories(pulp-test-ship-dev-build-guard PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_BINARY_DIR}/tools/cli)
target_link_libraries(pulp-test-ship-dev-build-guard PRIVATE Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-ship-dev-build-guard)

# The ship scan's child-process helper: no terminal, empty signal mask and
# default dispositions for the child, whatever the caller holds.
if(NOT WIN32)
    add_executable(pulp-test-ship-child-process test_ship_child_process.cpp)
    target_include_directories(pulp-test-ship-child-process PRIVATE ${CMAKE_SOURCE_DIR})
    target_link_libraries(pulp-test-ship-child-process PRIVATE Catch2::Catch2WithMain)
    catch_discover_tests(pulp-test-ship-child-process)
endif()

add_executable(pulp-test-ship-tracing-guard test_ship_tracing_guard.cpp)
target_include_directories(pulp-test-ship-tracing-guard PRIVATE ${CMAKE_SOURCE_DIR})
pulp_test_data(pulp-test-ship-tracing-guard PATHS core/runtime/src/trace.cpp)
target_link_libraries(pulp-test-ship-tracing-guard PRIVATE Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-ship-tracing-guard)

# Ship-time release-artifact scan: the pure parts (gates from a CMakeCache.txt
# and SDK provenance, scanner lookup, native-image detection, the cmake -P argv)
# of ship_artifact_scan_guard.hpp, proven against fixtures. The scan itself is
# exercised through `pulp ship check` in test_cli_ship_shellout.cpp.
add_executable(pulp-test-ship-artifact-scan-guard test_ship_artifact_scan_guard.cpp)
# ship_artifact_scan_guard.hpp pulls in ship_dev_build_guard.hpp, which includes
# the generated build_profile_gen.h; configure it here (idempotent) as the
# dev-build-guard test does, so the header exists at configure time.
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/tools/cli")
configure_file(
    "${CMAKE_SOURCE_DIR}/tools/cli/build_profile_gen.h.in"
    "${CMAKE_BINARY_DIR}/tools/cli/build_profile_gen.h"
    @ONLY)
target_include_directories(pulp-test-ship-artifact-scan-guard PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_BINARY_DIR}/tools/cli)
pulp_test_data(pulp-test-ship-artifact-scan-guard NONE)
target_link_libraries(pulp-test-ship-artifact-scan-guard PRIVATE Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-ship-artifact-scan-guard)

# App Store Connect notary env-file parser. Compiles the parser source
# directly so the test target stays free of pulp::ship + pulp::runtime
# link surfaces (notary_env.cpp is intentionally pure stdlib).
add_executable(pulp-test-notary-env
    test_notary_env.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/notary_env.cpp)
target_include_directories(pulp-test-notary-env
    PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-test-notary-env PRIVATE Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-notary-env)

# `pulp build --install` validation gate. The test compiles
# install_paths_mac.cpp directly
# so it stays free of cli_common's link surface; the InstallEnv
# interface lets the scenarios assert mkdir/rm/cp order without
# touching the real ~/Library/Audio/Plug-Ins/ tree.
add_executable(pulp-test-cli-install-paths-mac
    test_cli_install_paths_mac.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/install_paths_mac.cpp)
target_include_directories(pulp-test-cli-install-paths-mac
    PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-test-cli-install-paths-mac
    PRIVATE Catch2::Catch2WithMain)
if(WIN32)
    catch_discover_tests(pulp-test-cli-install-paths-mac
        PROPERTIES LABELS "windows-pr-quarantine")
else()
    catch_discover_tests(pulp-test-cli-install-paths-mac)
endif()

# CLI upgrade URL regression test: asset filename stays
# "pulp-<platform>-<arch>.<ext>" — the version sits in the release tag.
# Test includes tools/cli/upgrade_url.hpp directly, no link deps needed.
add_executable(pulp-test-cli-upgrade-url test_cli_upgrade_url.cpp)
target_include_directories(pulp-test-cli-upgrade-url PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-test-cli-upgrade-url PRIVATE Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-upgrade-url)

# CLI upgrade install regression: a pre-cutover C++ CLI
# upgrading into a Rust archive must install sibling payloads such as
# pulp-cpp before replacing the user-facing pulp binary.
add_executable(pulp-test-cli-upgrade-install test_cli_upgrade_install.cpp)
pulp_test_data(pulp-test-cli-upgrade-install NO_DEFINE
    PATHS tools/import-design/browser_capture tools/cli/cmd_upgrade.cpp
          tools/cli/cli_sdk.cpp
          tools/import-design/jsx-runtime/materialized_binding_contract.mjs)
target_include_directories(pulp-test-cli-upgrade-install PRIVATE ${CMAKE_SOURCE_DIR})
target_compile_definitions(pulp-test-cli-upgrade-install PRIVATE
    PULP_REPO_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(pulp-test-cli-upgrade-install PRIVATE Catch2::Catch2WithMain)
pulp_test_spawns(pulp-test-cli-upgrade-install NONE
    REASON "names process APIs only as text to search for in the CLI sources")
catch_discover_tests(pulp-test-cli-upgrade-install)

# Release-archive checksum verifier shared by `pulp upgrade` and
# `pulp sdk install`: SHA256SUMS lookup, floor comparison, and the
# verify/refuse/legacy verdicts, all without a network.
add_executable(pulp-test-cli-release-checksum test_cli_release_checksum.cpp)
target_include_directories(pulp-test-cli-release-checksum PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-test-cli-release-checksum PRIVATE pulp::runtime Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-release-checksum)

add_executable(pulp-test-cli-json-parser test_cli_json_parser.cpp)
target_include_directories(pulp-test-cli-json-parser PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-test-cli-json-parser PRIVATE Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-json-parser)

# CLI version diagnostics + checked version-write primitive:
# pure-logic, cli_common-free tests for the semver/skew analyzer and the
# `pulp version` bump file writer (header-only). Compiled straight in.
add_executable(pulp-test-cli-version-diag
    test_cli_version_diag.cpp
    test_cli_version_write.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/version_diag.cpp
)
target_include_directories(pulp-test-cli-version-diag PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tools/cli)
target_link_libraries(pulp-test-cli-version-diag PRIVATE
    Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-version-diag)

# CLI validator discovery: pure-logic tests for the
# `pulp doctor --validators` discovery + healing core, with a
# hand-rolled DiscoveryEnv so the 4 acceptance scenarios are hermetic
# (no spctl shellout, no PATH dependence). validator_discovery.cpp is
# deliberately free of cli_common link deps — same pattern as
# version_diag / projects_registry.
add_executable(pulp-test-cli-validator-discovery
    test_cli_validator_discovery.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/validator_discovery.cpp
)
target_include_directories(pulp-test-cli-validator-discovery PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tools/cli)
target_link_libraries(pulp-test-cli-validator-discovery PRIVATE
    Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-validator-discovery)

# Mac runtime validator tests for
# `pulp validate --target {standalone|auv3|macho}`. They stub the
# shell-out and filesystem probes via MacValidatorEnv, so the tests run
# on any host (including Linux CI legs) without needing real .app /
# .appex / auval.
add_executable(pulp-test-cli-mac-runtime-validators
    test_cli_mac_runtime_validators.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/mac_runtime_validators.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/shell_quote.cpp
)
target_include_directories(pulp-test-cli-mac-runtime-validators PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tools/cli)
target_link_libraries(pulp-test-cli-mac-runtime-validators PRIVATE
    Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-mac-runtime-validators)

# CLI projects registry: pure-logic tests for the
# ~/.pulp/projects.json read/write surface and the opt-in parent-
# directory scan. projects_registry is deliberately free of cli_common
# link deps for the same reason as version_diag.
add_executable(pulp-test-cli-projects-registry
    test_cli_projects_registry.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/projects_registry.cpp
)
target_include_directories(pulp-test-cli-projects-registry PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tools/cli)
target_link_libraries(pulp-test-cli-projects-registry PRIVATE
    Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-projects-registry)

# CLI FetchContent cache discovery + heal: pure-logic tests for
# the four `pulp doctor --caches` acceptance scenarios — healthy /
# dangling-symlink / stale-commit / root-owned. fetchcontent_cache.cpp
# is deliberately free of cli_common link deps so the tests link it
# standalone (same pattern as projects_registry / version_diag).
add_executable(pulp-test-cli-fetchcontent-cache
    test_cli_fetchcontent_cache.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/fetchcontent_cache.cpp
)
target_include_directories(pulp-test-cli-fetchcontent-cache PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tools/cli)
target_link_libraries(pulp-test-cli-fetchcontent-cache PRIVATE
    Catch2::Catch2WithMain pulp::runtime)
catch_discover_tests(pulp-test-cli-fetchcontent-cache)

# Version-pinned SDK tarball filename helper.
# sdk_cache_paths.cpp is deliberately free of cli_common link deps so
# the tests link it standalone (same pattern as fetchcontent_cache /
# version_diag).
add_executable(pulp-test-cli-sdk-tarball-filename
    test_cli_sdk_tarball_filename.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/sdk_cache_paths.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/shell_quote.cpp
)
target_include_directories(pulp-test-cli-sdk-tarball-filename PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tools/cli)
target_link_libraries(pulp-test-cli-sdk-tarball-filename PRIVATE
    pulp::platform Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-sdk-tarball-filename)

# `pulp sdk available` page walk, release filter and page cap against a fake
# releases API; no network.
add_executable(pulp-test-cli-sdk-release-list
    test_cli_sdk_release_list.cpp)
target_include_directories(pulp-test-cli-sdk-release-list PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tools/cli)
target_link_libraries(pulp-test-cli-sdk-release-list PRIVATE
    pulp::runtime
    Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-sdk-release-list)

# Immutable checkout-backed SDK profile policy and provenance validation.
# PULP_SOURCE_DIR lets the checkout-SDK case read ensure_checkout_sdk's
# configure out of cli_sdk.cpp and pin its dev profile.
add_executable(pulp-test-cli-local-sdk-profile
    test_cli_local_sdk_profile.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/local_sdk_profile.cpp
)
pulp_test_data(pulp-test-cli-local-sdk-profile PATHS tools/cli/cli_sdk.cpp)
target_include_directories(pulp-test-cli-local-sdk-profile PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tools/cli)
target_link_libraries(pulp-test-cli-local-sdk-profile PRIVATE
    Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-cli-local-sdk-profile)

add_executable(pulp-test-sdk-distribution-guard
    test_sdk_distribution_guard.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/sdk_distribution_guard.cpp)
target_include_directories(pulp-test-sdk-distribution-guard PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-test-sdk-distribution-guard PRIVATE pulp::runtime Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-sdk-distribution-guard)

# CLI package commands: local-only tests for target/search/list/
# update/suggest/audit/add/remove behavior against staged project files
# and registry fixtures. Stays off remote fetch / archive extraction; links
# package_commands_* + package_registry.cpp directly without shelling out.
add_executable(pulp-test-cli-package-commands
    test_cli_package_commands.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/package_commands.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/package_commands_util.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/package_commands_search.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/package_commands_add.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/package_registry.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/package_registry_trust.cpp
    # cmd_add routes `pulp add <importer>` through the importer install path.
    ${CMAKE_SOURCE_DIR}/tools/cli/tool_registry.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/importer_install.cpp
    ${CMAKE_SOURCE_DIR}/tools/cli/import_spi.cpp
)
target_include_directories(pulp-test-cli-package-commands PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tools/cli)
target_link_libraries(pulp-test-cli-package-commands PRIVATE
    pulp::platform
    pulp::runtime
    Catch2::Catch2WithMain)
# The lock-integrity case reads the shipped verify script from the checkout;
# this also defines PULP_SOURCE_DIR (tools/cmake/PulpTestData.cmake).
pulp_test_data(pulp-test-cli-package-commands PATHS tools/packages/pulp-packages-verify.cmake)
catch_discover_tests(pulp-test-cli-package-commands)

# `pulp create` template tree: every placeholder is in the substitution map,
# each type ships its required files, and no template carries a per-frame UI
# cost (a load_script call, or a UI script failing the realtime contract).
if(Python3_Interpreter_FOUND)
    add_test(NAME create-templates-verify
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_verify_create_templates.py)
    set_tests_properties(create-templates-verify PROPERTIES
        LABELS "cli;templates"
        TIMEOUT 60)
endif()

# Reviewed process API calls: each of these starts only system tools or a
# fork of itself, never a target this tree builds (tools/cmake/PulpTestData.cmake).
pulp_test_spawns(pulp-test-cli-validator-discovery NONE REASON "runs <validator> --version and command -v on system paths, nothing the tree builds")
pulp_test_spawns(pulp-test-cli-mac-runtime-validators NONE REASON "plutil and auval, behind an injected runner")
pulp_test_spawns(pulp-test-cli-package-commands NONE REASON "links the registry's runner but never runs a tool, it runs nothing the tree builds")

# Reviewed process API calls: each of these starts only system tools or a
# fork of itself, never a target this tree builds (tools/cmake/PulpTestData.cmake).
pulp_test_spawns(pulp-test-cli-skew-banner NONE REASON "runs bash on a temp driver with a temp pulp shim, nothing the tree builds")
# It sources the version-check helper from the checkout, found by walking up
# from its working directory.
if(TARGET pulp-test-cli-skew-banner)
    pulp_test_data(pulp-test-cli-skew-banner NO_DEFINE PATHS tools/scripts/cli_version_check.sh)
endif()
# The lifecycle case stages a fake broker script at the real broker's name.
pulp_test_spawns(pulp-test-cli-shellout-lifecycle NOT_RUN pulp-control-broker)

function(_pulp_register_controls_offline_reachability)
    if(NOT TARGET pulp-cli OR NOT TARGET pulp-mcp)
        return()
    endif()

    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_custom_target(pulp-test-controls-reachability)
    pulp_test_spawns(pulp-test-controls-reachability pulp-cli pulp-mcp)
    add_test(NAME controls-offline-reachability
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/test/controls_runtime_reachability.py"
            --cli "$<TARGET_FILE:pulp-cli>" --mcp "$<TARGET_FILE:pulp-mcp>"
            --root "${CMAKE_SOURCE_DIR}")
    set_tests_properties(controls-offline-reachability PROPERTIES
        LABELS "cli;mcp;controls" TIMEOUT 90
        PULP_SELECT_WITH_TARGETS "pulp-cli;pulp-mcp")
endfunction()
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _pulp_register_controls_offline_reachability)
