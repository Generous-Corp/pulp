# Design import tool and CLI test registrations.
# Included by test/CMakeLists.txt; keep related test registrations here.

# Grouped executable for this manifest (pulp_add_test_group in
# tools/cmake/PulpTestSuite.cmake): the pulp::view + pulp::runtime suites that
# drive the Claude bundle harness, shortcut extraction and WidgetBridge key and
# document dispatch share one binary; each keeps its own registration, labels
# and properties. A suite stays on its own when it needs its own process or
# compile line: the browser-capture suites (a $<TARGET_FILE> launcher fixture,
# and tools/import-design sources compiled in), the CLI shell-out suites that
# depend on the built pulp / pulp-import-design binaries (cli-import-design,
# cli-designmd-subcommands, import-design-tool, cli-import-figma-url), the
# Apple-only screenshot comparison, and design-import-jsx-runtime, which
# jsx-roundtrip.sh and source-contracts.json build and run by its executable
# name.
pulp_add_test_group(pulp-test-group-design-import-tool
    LIBRARIES pulp::view pulp::runtime)

# Browser-solved HTML capture discovery, subprocess argv, cleanup, and artifact
# freshness. The launcher fixture behaves like the configured Node executable,
# so these tests exercise ChildProcess without depending on a real browser.
add_executable(pulp-browser-capture-launcher-fixture
    fixtures/browser_capture_launcher_fixture.cpp)
add_executable(pulp-test-browser-capture-backend
    test_browser_capture_backend.cpp
    # Node.js discovery: PATH plus the standard install locations, so a
    # GUI-launched app (minimal PATH) resolves the same Node a terminal does.
    test_node_runtime.cpp)
target_link_libraries(pulp-test-browser-capture-backend PRIVATE
    pulp::browser-capture-backend
    Catch2::Catch2WithMain)
target_compile_definitions(pulp-test-browser-capture-backend PRIVATE
    PULP_BROWSER_CAPTURE_FIXTURE_PATH="$<TARGET_FILE:pulp-browser-capture-launcher-fixture>")
add_dependencies(pulp-test-browser-capture-backend
    pulp-browser-capture-launcher-fixture)
catch_discover_tests(pulp-test-browser-capture-backend
    PROPERTIES LABELS "parser-import;browser-capture")

# Dependency-free Node capture helpers: staged-root containment, tokenized
# loopback serving, snapshot redaction, network policy, and profile cleanup.
if(_PULP_NODE_FOR_TESTS)
    file(GLOB _PULP_BROWSER_CAPTURE_NODE_TESTS CONFIGURE_DEPENDS
         ${CMAKE_SOURCE_DIR}/tools/import-design/browser_capture/*.test.mjs)
    file(GLOB _PULP_MATERIALIZED_RUNTIME_NODE_TESTS CONFIGURE_DEPENDS
         ${CMAKE_SOURCE_DIR}/tools/import-design/jsx-runtime/*.test.mjs)

    # The real-browser cases are slow and serial within each file. Keeping them
    # in the unit aggregate made the integration suite consume the aggregate's
    # entire timeout before later unit files ran, so every
    # *.integration.test.mjs file is its own serial group, run below.
    file(GLOB _PULP_BROWSER_CAPTURE_INTEGRATION_TEST CONFIGURE_DEPENDS
         ${CMAKE_SOURCE_DIR}/tools/import-design/browser_capture/*.integration.test.mjs)
    list(REMOVE_ITEM _PULP_BROWSER_CAPTURE_NODE_TESTS
         ${_PULP_BROWSER_CAPTURE_INTEGRATION_TEST})

    # Process-group custody tests launch detached helpers, deliver real signals,
    # and wait for macOS to reap the complete tree. Under the broad `ctest -j8`
    # gate they used to run inside Node's multi-file worker aggregate while the
    # real-browser integration suite was also launching Chrome. The assertions
    # finished, but the overloaded worker missed the aggregate's 180-second
    # boundary and failed an unrelated merge group. Isolate only this seven-case
    # lifecycle file; the remaining dependency-free Node cases stay parallel.
    set(_PULP_BROWSER_CAPTURE_PROCESS_LIFECYCLE_TEST
        ${CMAKE_SOURCE_DIR}/tools/import-design/browser_capture/browser_process.test.mjs)
    list(REMOVE_ITEM _PULP_BROWSER_CAPTURE_NODE_TESTS
         ${_PULP_BROWSER_CAPTURE_PROCESS_LIFECYCLE_TEST})

    # Canonicalization invokes esbuild and the JSX contract audit imports the
    # locked Babel parser. The required Linux lane installs this directory's
    # dependencies; source-only/offline configurations keep the dependency-free
    # suite available without pretending either package exists.
    set(_PULP_MATERIALIZED_RUNTIME_DEPENDENCY_TESTS
        ${CMAKE_SOURCE_DIR}/tools/import-design/jsx-runtime/materialized_runtime_canonicalization.test.mjs
        ${CMAKE_SOURCE_DIR}/tools/import-design/jsx-runtime/jsx-contract-audit.test.mjs)
    list(REMOVE_ITEM _PULP_MATERIALIZED_RUNTIME_NODE_TESTS
         ${_PULP_MATERIALIZED_RUNTIME_DEPENDENCY_TESTS})

    # The aggregate runs in a private temp directory and fails if any suite
    # leaves scratch there, which would otherwise pile up on the boot volume.
    set(_PULP_NODE_UNIT_TMP_GUARD)
    if(Python3_Interpreter_FOUND)
        set(_PULP_NODE_UNIT_TMP_GUARD ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/tmp_leak_guard.py --)
    endif()
    add_test(NAME pulp-browser-capture-node-unit
             COMMAND ${_PULP_NODE_UNIT_TMP_GUARD} ${_PULP_NODE_FOR_TESTS} --test
                     ${_PULP_BROWSER_CAPTURE_NODE_TESTS}
                     ${_PULP_MATERIALIZED_RUNTIME_NODE_TESTS})
    set_tests_properties(pulp-browser-capture-node-unit PROPERTIES
        TIMEOUT 180
        LABELS "parser-import;browser-capture;node")

    add_test(NAME pulp-browser-capture-process-lifecycle
             COMMAND ${_PULP_NODE_FOR_TESTS} --test
                     ${_PULP_BROWSER_CAPTURE_PROCESS_LIFECYCLE_TEST})
    # RUN_SERIAL: sharing the VM with other tests has failed this file both
    # inside the unit aggregate and, co-scheduled beside the suite, on its own.
    # The highest COSTs start it and the real-browser suite first, alone, so
    # their isolation costs no serial tail at the end of the run.
    set_tests_properties(pulp-browser-capture-process-lifecycle PROPERTIES
        RUN_SERIAL TRUE
        RESOURCE_LOCK browser
        COST 900
        TIMEOUT 60
        LABELS "parser-import;browser-capture;node")

    # The launcher picks the file concurrency from the share of the machine
    # the suite is governed to (the tartci lease, PULP_BUILD_JOBS or CTest's
    # parallel level; a small fixed share when none is set): one Chrome per two
    # cores and per 2 GiB of a declared memory lease, capped by the file count.
    # A 3-vCPU gate VM therefore runs one file at a time (three Chrome captures
    # starve it past the capture deadline), a 12-vCPU lease runs six, and an
    # ungoverned shared host never runs more than two. The capture deadline
    # grows with the width chosen. See run_integration.mjs.
    add_test(NAME pulp-browser-capture-node-integration
             COMMAND ${_PULP_NODE_FOR_TESTS}
                     ${CMAKE_SOURCE_DIR}/tools/import-design/browser_capture/run_integration.mjs
                     ${_PULP_BROWSER_CAPTURE_INTEGRATION_TEST})
    # Real Chrome capture is load-sensitive. Alone on the VM it has passed
    # every merge group measured; sharing the VM with other tests (two Chromes
    # on a four-slot reservation) its browser launches timed out or were
    # killed before the guardian took custody, on 6- and 12-vCPU VMs alike.
    # So it runs RUN_SERIAL at the width run_integration.mjs derives from the
    # whole VM, and carries the suite's highest COST: ctest starts it first,
    # while every slot is free, instead of after the parallel phase drains.
    # The `browser` lock keeps every other Chrome-launching test out of its
    # window. The 600s timeout keeps a capture hang bounded.
    set_tests_properties(pulp-browser-capture-node-integration PROPERTIES
        RUN_SERIAL TRUE
        RESOURCE_LOCK browser
        COST 1000
        TIMEOUT 600
        LABELS "parser-import;browser-capture;node")

    # The checked-in canonicalizer this probe drives imports esbuild, so it
    # registers only where the jsx-runtime dependencies are installed
    # (`npm ci --prefix tools/import-design/jsx-runtime`). Without them Node
    # fails at module load with ERR_MODULE_NOT_FOUND before any fixture is
    # checked. Where esbuild is present the probe stays required.
    if(EXISTS "${CMAKE_SOURCE_DIR}/tools/import-design/jsx-runtime/node_modules/esbuild/package.json")
        add_test(NAME pulp-materialized-runtime-conformance
                 COMMAND ${_PULP_NODE_FOR_TESTS}
                         ${CMAKE_SOURCE_DIR}/tools/import-design/jsx-runtime/materialized_runtime_conformance.mjs
                         --json)
        set_tests_properties(pulp-materialized-runtime-conformance PROPERTIES
            TIMEOUT 30
            LABELS "parser-import;browser-capture;node;conformance")
    endif()

    if(EXISTS "${CMAKE_SOURCE_DIR}/tools/import-design/jsx-runtime/node_modules/esbuild/package.json"
       AND EXISTS "${CMAKE_SOURCE_DIR}/tools/import-design/jsx-runtime/node_modules/@babel/parser/package.json")
        add_test(NAME pulp-materialized-runtime-node-dependencies
                 COMMAND ${_PULP_NODE_FOR_TESTS} --test
                         ${_PULP_MATERIALIZED_RUNTIME_DEPENDENCY_TESTS})
        set_tests_properties(pulp-materialized-runtime-node-dependencies PROPERTIES
            TIMEOUT 60
            PULP_OPTIONAL TRUE
            LABELS "parser-import;browser-capture;node")
    endif()
endif()

# Pure capture-envelope lowering and HTML-shape dispatch. These stay separate
# from the subprocess/backend target so protocol validation and intake policy
# can be tested without launching Chromium.
add_executable(pulp-test-browser-capture-import
    test_browser_capture_backdrop_filter.cpp
    test_browser_capture_font_smoothing.cpp
    test_browser_capture_fonts.cpp
    test_browser_capture_group_opacity.cpp
    test_browser_capture_gradient_border.cpp
    test_browser_capture_ir.cpp
    test_browser_capture_paint_scale.cpp
    test_browser_knob_sprites.cpp
    test_browser_capture_text_metrics.cpp
    test_browser_capture_tree.cpp
    test_browser_capture_svg_render.cpp
    test_browser_import_cli.cpp
    test_html_intake.cpp
    test_html_project_stager.cpp
    ${CMAKE_SOURCE_DIR}/tools/import-design/browser_import_cli.cpp
    ${CMAKE_SOURCE_DIR}/tools/import-design/browser_import_session.cpp
    ${CMAKE_SOURCE_DIR}/tools/import-design/browser_capture_ir.cpp
    ${CMAKE_SOURCE_DIR}/tools/import-design/browser_knob_sprites.cpp
    ${CMAKE_SOURCE_DIR}/tools/import-design/browser_capture_styles.cpp
    ${CMAKE_SOURCE_DIR}/tools/import-design/browser_capture_controls.cpp
    ${CMAKE_SOURCE_DIR}/tools/import-design/browser_capture_tree.cpp
    ${CMAKE_SOURCE_DIR}/tools/import-design/browser_capture_validation.cpp
    ${CMAKE_SOURCE_DIR}/tools/import-design/svg_shape_lowering.cpp
    ${CMAKE_SOURCE_DIR}/tools/import-design/browser_html_import.cpp
    ${CMAKE_SOURCE_DIR}/tools/import-design/browser_capture_fonts.cpp
    ${CMAKE_SOURCE_DIR}/tools/import-design/browser_capture_workspace.cpp
    ${CMAKE_SOURCE_DIR}/tools/import-design/claude_html_dependencies.cpp
    ${CMAKE_SOURCE_DIR}/tools/import-design/html_project_stager.cpp
    ${CMAKE_SOURCE_DIR}/tools/import-design/html_intake.cpp
    ${CMAKE_SOURCE_DIR}/tools/import-design/sprite_skins.cpp
    ${CMAKE_SOURCE_DIR}/tools/import-design/import_png_codec.cpp)
pulp_test_data(pulp-test-browser-capture-import NO_DEFINE
    SOURCES test_browser_capture_backdrop_filter.cpp
        test_browser_capture_font_smoothing.cpp
        test_browser_capture_group_opacity.cpp
        test_browser_capture_gradient_border.cpp test_browser_capture_ir.cpp
        test_browser_capture_paint_scale.cpp
        test_browser_capture_text_metrics.cpp test_browser_capture_tree.cpp
        test_browser_capture_svg_render.cpp
    PATHS "test/fixtures/browser-capture-*"
        test/fixtures/import-differential/18-keyed-list-panel.identity.json)
# The sealed-font case registers a real face and evaluates the UI_SCRIPT embed
# rule from PulpUiAssets.cmake in a throwaway configure of the system CMake.
pulp_test_data(pulp-test-browser-capture-import
    SOURCES test_browser_capture_fonts.cpp
    PATHS external/fonts/Jost-Regular.ttf tools/cmake/PulpUiAssets.cmake)
set_property(SOURCE test_browser_capture_fonts.cpp APPEND PROPERTY
    COMPILE_DEFINITIONS "PULP_CMAKE_COMMAND=\"${CMAKE_COMMAND}\"")
# It also launches the capture launcher fixture this tree builds. The importer
# name its CLI and intake cases use is a path under a temp tree, never run.
pulp_test_spawns(pulp-test-browser-capture-import pulp-browser-capture-launcher-fixture)
pulp_test_spawns(pulp-test-browser-capture-import NOT_RUN pulp-import-design)
target_include_directories(pulp-test-browser-capture-import PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/external/miniz)
# A real Chromium capture of a panel built from oklab colours, gradients, and
# layered shadows. Kept byte-verbatim (the envelope carries the screenshot's
# sha256) so the computed-style lowering is proven against what Chrome actually
# serializes rather than against hand-written JSON that agrees with the parser.
# Three more real Chromium captures, one per shape where the emitted tree's
# clip and CSS's clip can disagree: a node escaping an `overflow: hidden`
# ancestor along the containing-block chain, a node hoisted out from under the
# ancestor that clips it, and a transformed subtree where neither happens. Each
# keeps the source HTML next to the capture so the document under test is
# readable without replaying the browser. Two more cover the value forms a
# stylesheet reaches paint through rather than the tree's shape: generated
# `content` on ::before / ::after, a non-blur `backdrop-filter` list, and a
# gradient under a translucent border, where `background-origin` decides which
# end of the gradient the border row shows.
target_compile_definitions(pulp-test-browser-capture-import PRIVATE
    PULP_BROWSER_CAPTURE_STYLE_FIXTURE_DIR="${CMAKE_SOURCE_DIR}/test/fixtures/browser-capture-computed-style"
    PULP_BROWSER_CAPTURE_FIXTURE_ROOT="${CMAKE_SOURCE_DIR}/test/fixtures"
    PULP_BROWSER_CAPTURE_FIXTURE_PATH="$<TARGET_FILE:pulp-browser-capture-launcher-fixture>")
add_dependencies(pulp-test-browser-capture-import
    pulp-browser-capture-launcher-fixture)
target_link_libraries(pulp-test-browser-capture-import PRIVATE
    pulp::browser-capture-backend
    pulp-import-design-cli-policy
    pulp::view
    Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-browser-capture-import
    PROPERTIES LABELS "parser-import;browser-capture")

# Claude Design bundle envelope parser (base64+gzip JSON
# envelope unpacking, template script-order resolution).
pulp_add_test_suite(pulp-test-design-import-claude-bundle GROUP pulp-test-group-design-import-tool
    LIBRARIES pulp::view pulp::runtime
    LABELS "parser-import")

# Keyboard-shortcut extraction from React source (UX best-practice
# default — design-import emits a shortcuts manifest the runtime can
# auto-register).
pulp_add_test_suite(pulp-test-design-import-shortcuts GROUP pulp-test-group-design-import-tool
    LIBRARIES pulp::view
    LABELS "parser-import")

# Design-tool platform key wire-up E2E. Pins the
# `WindowHost → root.on_global_key → bridge.forward_key_event →
# registerShortcut + __dispatch__('__global__','keydown',...)` chain that
# every auto-bound default chord (and Spectr's mode-switch) depends on.
pulp_add_test_suite(pulp-test-platform-key-wireup GROUP pulp-test-group-design-import-tool
    LIBRARIES pulp::view
    LABELS "parser-import")

# Pin WidgetBridge::dispatch_global_key fan-out
# across the static all_bridges_ registry. Every live bridge gets the
# key without any per-app on_global_key wiring; this is the framework
# contract platform hosts depend on.
pulp_add_test_suite(pulp-test-widget-bridge-dispatch-global-key GROUP pulp-test-group-design-import-tool
    LIBRARIES pulp::view pulp::runtime)

# Pin WidgetBridge::dispatch_document_event and the real
# document.addEventListener. Platform hosts fire synthetic
# outside-click events on Esc through this path so React popovers
# (Spectr's PickerDropdown, ContextMenu, etc.) close automatically.
pulp_add_test_suite(pulp-test-widget-bridge-dispatch-document-event GROUP pulp-test-group-design-import-tool
    LIBRARIES pulp::view pulp::runtime)

# File IO and ledger-shape checks behind `pulp design record` and
# `pulp design lint-adherence`; header-only, so no CLI binary is needed.
pulp_add_test_suite(pulp-test-design-file-io GROUP pulp-test-group-design-import-tool
    LIBRARIES pulp::view
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}
    LABELS "parser-import")

# `pulp import-design --from claude` classnames.json
# emission. Combines library-level fixture coverage (no binary
# dependency) with a shell-out against the built CLI when available.
add_executable(pulp-test-cli-import-design test_cli_import_design.cpp)
target_link_libraries(pulp-test-cli-import-design
    PRIVATE pulp::view pulp::platform Catch2::Catch2WithMain)
target_compile_definitions(pulp-test-cli-import-design PRIVATE
    PULP_REPO_ROOT="${CMAKE_SOURCE_DIR}")
# The `import-design` command delegates to the standalone pulp-import-design
# helper; without it the revived shell-out cases fail (exit 1) instead of
# exercising the real path, so build it alongside this suite.
pulp_test_spawns(pulp-test-cli-import-design pulp-cli pulp-import-design)
catch_discover_tests(pulp-test-cli-import-design
    PROPERTIES
        ENVIRONMENT "PULP_REPO_ROOT=${CMAKE_SOURCE_DIR}"
        LABELS "parser-import")
# It reads three import fixture sets; the CLI and import tool it drives read
# nothing else from the checkout on these cases (no --detect-only, so no
# compat.json), and the suite runs them against an isolated PULP_HOME.
pulp_test_data(pulp-test-cli-import-design NO_DEFINE PATHS
    test/fixtures/imports/claude/2024.10
    test/fixtures/imports/figma-plugin
    test/fixtures/imports/designmd/alpha)

# `pulp design {lint,diff,compile,lint-adherence}` must reject partial
# DESIGN.md parse results before analyzing or emitting artifacts.
add_executable(pulp-test-cli-designmd-subcommands
    test_cli_designmd_subcommands.cpp)
target_link_libraries(pulp-test-cli-designmd-subcommands
    PRIVATE pulp::platform Catch2::Catch2WithMain)
# The GPU-enabled desktop configure attaches the real CLI binary and build
# dependency after `pulp-cli` is declared in tools/cli/CMakeLists.txt.
catch_discover_tests(pulp-test-cli-designmd-subcommands
    PROPERTIES LABELS "parser-import")

# Direct shell-out coverage for the standalone import-design tool
# executable. These tests hit tools/import-design/pulp_import_design.cpp
# without going through the top-level pulp CLI delegate.
add_executable(pulp-test-import-design-tool test_import_design_tool.cpp
    # Same miniz subset the CLI links — `.pulp.zip` auto-unpack
    # test needs to assemble a tiny ZIP fixture from C++ rather than
    # shelling out to `zip(1)` (which is not portable).
    ${CMAKE_SOURCE_DIR}/external/miniz/miniz.c
    ${CMAKE_SOURCE_DIR}/external/miniz/miniz_tdef.c
    ${CMAKE_SOURCE_DIR}/external/miniz/miniz_tinfl.c
    ${CMAKE_SOURCE_DIR}/external/miniz/miniz_zip.c
    # Compile the fig lane in-process so its logic is exercised (and covered)
    # directly, not only through the CLI subprocess.
    ${CMAKE_SOURCE_DIR}/tools/import-design/fig_lane.cpp
    # fig_lane's multi-state merge lives here (and is shared with the
    # repeated---file lane), so the in-process fig_lane cases need it linked.
    ${CMAKE_SOURCE_DIR}/tools/import-design/envelope_merge.cpp
    # fig_lane resolves the Node decoder through the shared search.
    ${CMAKE_SOURCE_DIR}/tools/import-design/node_runtime.cpp)
target_include_directories(pulp-test-import-design-tool PRIVATE
    ${CMAKE_SOURCE_DIR}/external/miniz
    ${CMAKE_SOURCE_DIR}/tools/import-design
    # envelope_merge.cpp parses the design envelope with choc::json. This target
    # deliberately does not link pulp::view (which re-exports these headers), so
    # the include path is named directly rather than dragging the pipeline in.
    ${choc_SOURCE_DIR})
target_link_libraries(pulp-test-import-design-tool
    PRIVATE pulp::platform Catch2::Catch2WithMain)
target_compile_definitions(pulp-test-import-design-tool PRIVATE
    PULP_IMPORT_DESIGN_TOOL_PATH="$<TARGET_FILE:pulp-import-design>"
    PULP_FIG_FIXTURE="${CMAKE_SOURCE_DIR}/test/fixtures/imports/fig/synthetic.fig"
    PULP_V0_AUDIO_PANEL_FIXTURE="${CMAKE_SOURCE_DIR}/test/fixtures/v0-dev/audio-control-panel.tsx"
    PULP_TEST_JOST_REGULAR_TTF="${CMAKE_SOURCE_DIR}/external/fonts/Jost-Regular.ttf"
    PULP_FIG_DECODE_SCRIPT="${CMAKE_SOURCE_DIR}/tools/import-design/fig_decode.mjs"
    PULP_FIGMA_REST_EXPORT="${CMAKE_SOURCE_DIR}/tools/import-design/figma_rest_export.py")
if(PULP_HAS_SKIA)
    target_compile_definitions(pulp-test-import-design-tool PRIVATE
        PULP_IMPORT_DESIGN_TEST_HAS_SKIA=1)
endif()
add_dependencies(pulp-test-import-design-tool pulp-import-design)
# The tool's scripts (the .fig decoder, the REST exporter, the staged browser
# capture) and the .fig fixture. The browser-capture registration below also
# depends on Chrome and system fonts, which no declaration can name; it holds
# the browser resource lock, so a selector treats it as environment-bound.
pulp_test_data(pulp-test-import-design-tool NO_DEFINE
    SOURCES test_import_design_tool.cpp
    PATHS tools/import-design test/fixtures/imports/fig/synthetic.fig
        test/fixtures/v0-dev/audio-control-panel.tsx)
if(WIN32)
    catch_discover_tests(pulp-test-import-design-tool
        TEST_SPEC "~[network]~[browser]"
        PROPERTIES LABELS "parser-import;windows-pr-quarantine")
    catch_discover_tests(pulp-test-import-design-tool
        TEST_SPEC "[network]"
        PROPERTIES
            RESOURCE_LOCK "design-import-network"
        LABELS "parser-import;windows-pr-quarantine")
    catch_discover_tests(pulp-test-import-design-tool
        TEST_SPEC "[browser]~[network]"
        PROPERTIES
            RESOURCE_LOCK browser
        LABELS "parser-import;windows-pr-quarantine")
else()
    catch_discover_tests(pulp-test-import-design-tool
        TEST_SPEC "~[network]~[browser]"
        PROPERTIES LABELS "parser-import")
    catch_discover_tests(pulp-test-import-design-tool
        TEST_SPEC "[network]"
        PROPERTIES
            RESOURCE_LOCK "design-import-network"
        LABELS "parser-import")
    # Cases that launch a real Chrome share the lock the browser-capture
    # suites hold, so two captures never contend for one VM's cores.
    catch_discover_tests(pulp-test-import-design-tool
        TEST_SPEC "[browser]~[network]"
        PROPERTIES
            RESOURCE_LOCK browser
        LABELS "parser-import")
endif()

# Offline .fig decoder unit tests (Node). Cover kiwi decode, container
# unpacking, outline, envelope materialization, and vector-geometry lowering
# against a committed synthetic fixture. Skipped when Node is unavailable.
#
# Globbed rather than listed file-by-file: naming one entry point meant a new
# `*.test.mjs` beside it was silently never executed, so a suite could be green
# in CI while testing nothing. CONFIGURE_DEPENDS re-globs when a file is added.
#
# The glob covers the tool directory as well as fig/, for the same reason: the
# import-design tools beside the decoder (material_audit.mjs) are part of this
# suite, and a test file that no glob names is a suite testing nothing.
if(_PULP_NODE_FOR_TESTS)
    file(GLOB _PULP_FIG_TESTS CONFIGURE_DEPENDS
         ${CMAKE_SOURCE_DIR}/tools/import-design/fig/*.test.mjs
         ${CMAKE_SOURCE_DIR}/tools/import-design/*.test.mjs)
    add_test(NAME pulp-fig-decode-unit
             COMMAND ${_PULP_NODE_FOR_TESTS} --test ${_PULP_FIG_TESTS})
    set_tests_properties(pulp-fig-decode-unit PROPERTIES
        TIMEOUT 60
        LABELS "parser-import;node")
endif()

# `--execute-bundle` harness end-to-end. Boots the
# ScriptEngine + WidgetBridge, builds a synthetic React-like bundle on
# the fly, asserts the materialized DOM walker produces an IR deeper
# than the loader-shell baseline. The optional [.fixture] case runs
# against PULP_CLAUDE_BUNDLE_FIXTURE if set (Spectr's editor.html).
pulp_add_test_suite(pulp-test-design-import-claude-runtime GROUP pulp-test-group-design-import-tool
    LIBRARIES pulp::view pulp::runtime
    LABELS "parser-import")

# Inline `<script>` evaluation in the `--execute-bundle`
# harness. Asserts that inline `text/javascript`, inline `text/babel`
# (via a Babel-standalone shim), DOMContentLoaded dispatch, and the
# layered async drain all fire. The optional [.fixture] case runs
# against PULP_CLAUDE_BUNDLE_FIXTURE if set (canonical Spectr
# editor.html — should now produce >20 nodes, not the 11-element
# loader shell previously seen before the full editor materialized).
pulp_add_test_suite(pulp-test-design-import-inline-babel GROUP pulp-test-group-design-import-tool
    LIBRARIES pulp::view pulp::runtime
    LABELS "parser-import")

# JSX instrument import harness. Loads a
# pre-compiled JSX bundle from PULP_JSX_BUNDLE and asserts that the
# Claude-style runtime harness can materialize it.
add_executable(pulp-test-design-import-jsx-runtime test_design_import_jsx_runtime.cpp)
target_link_libraries(pulp-test-design-import-jsx-runtime
    PRIVATE pulp::view pulp::runtime Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-design-import-jsx-runtime
    PROPERTIES LABELS "parser-import")

# Screenshot comparison tests (visual diff for design import validation)
if(APPLE)
    add_executable(pulp-test-screenshot-compare test_screenshot_compare.cpp)
    target_link_libraries(pulp-test-screenshot-compare PRIVATE pulp::view Catch2::Catch2WithMain)
    pulp_scaled_test_timeout(_pulp_screenshot_compare_timeout 240)
    catch_discover_tests(pulp-test-screenshot-compare
        PROPERTIES TIMEOUT "${_pulp_screenshot_compare_timeout}"
        LABELS "parser-import")
endif()

# `pulp import-design --url <figma.com scene URL>` guard. The classifier lives
# in the header-only, dependency-free figma_url.hpp (same rationale as
# import_detect.hpp), so the rule is covered in every lane without linking the
# import pipeline; the shell-out case additionally exercises the real CLI path
# when the binary is built.
add_executable(pulp-test-cli-import-figma-url test_cli_import_figma_url.cpp)
target_include_directories(pulp-test-cli-import-figma-url PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tools/import-design)
target_link_libraries(pulp-test-cli-import-figma-url
    PRIVATE Catch2::Catch2WithMain)
pulp_test_spawns(pulp-test-cli-import-figma-url pulp-cli pulp-import-design)
catch_discover_tests(pulp-test-cli-import-figma-url
    PROPERTIES LABELS "parser-import")

# Pure-Python authoring and vendoring gates agents run before or after an
# import: the realtime-performance contract check_contracts.py applies to
# panel HTML/JSX (a React commit on a per-frame path), and the check that an
# app's vendored @pulp/react runtime is not older than this SDK's. Each suite
# carries its own negative control.
if(Python3_Interpreter_FOUND)
    add_test(NAME import-realtime-contract
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/import-design/test_realtime_contract.py)
    set_tests_properties(import-realtime-contract PROPERTIES
        LABELS "parser-import;import"
        TIMEOUT 60)
    add_test(NAME import-vendored-runtime-staleness
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/import-validation/test_check_vendored_runtime.py)
    set_tests_properties(import-vendored-runtime-staleness PROPERTIES
        LABELS "parser-import;import"
        TIMEOUT 60)
endif()

# pulp-design-ir-observe refuses a manifest asset whose path leaves the
# document directory, and renders it as absent.
if(Python3_Interpreter_FOUND AND PULP_HAS_SKIA AND PROJECT_IS_TOP_LEVEL)
    pulp_test_retired_in_vellum_mode(import-design-ir-observe-asset-escape _pulp_retired)
    if(NOT _pulp_retired)
        add_test(NAME import-design-ir-observe-asset-escape
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/test_design_ir_observe_asset_escape.py
                    --observer $<TARGET_FILE:pulp-design-ir-observe>)
        set_tests_properties(import-design-ir-observe-asset-escape PROPERTIES
            LABELS "parser-import;import"
            TIMEOUT 120)
    endif()
endif()

# A 600-weight captured label on half- and quarter-pixel tops renders where
# Chromium put it: CSS weight matching picks the captured face, so the captured
# line layout holds and the ink and its centroid match the capture.
if(Python3_Interpreter_FOUND AND PULP_HAS_SKIA AND PROJECT_IS_TOP_LEVEL)
    pulp_test_retired_in_vellum_mode(import-design-ir-observe-half-pixel-label _pulp_retired)
    if(NOT _pulp_retired)
        add_test(NAME import-design-ir-observe-half-pixel-label
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/test_design_ir_observe_half_pixel_label.py
                    --observer $<TARGET_FILE:pulp-design-ir-observe>)
        set_tests_properties(import-design-ir-observe-half-pixel-label PROPERTIES
            LABELS "parser-import;import"
            TIMEOUT 120
            SKIP_RETURN_CODE 77)
    endif()
endif()

# Labels authored `-webkit-font-smoothing: antialiased` render as Chromium drew
# them: unhinted, on a surface with the matching text preblend.
if(Python3_Interpreter_FOUND AND PULP_HAS_SKIA AND PROJECT_IS_TOP_LEVEL)
    pulp_test_retired_in_vellum_mode(import-design-ir-observe-font-smoothing-label _pulp_retired)
    if(NOT _pulp_retired)
        add_test(NAME import-design-ir-observe-font-smoothing-label
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/test_design_ir_observe_font_smoothing_label.py
                    --observer $<TARGET_FILE:pulp-design-ir-observe>)
        set_tests_properties(import-design-ir-observe-font-smoothing-label PROPERTIES
            LABELS "parser-import;import"
            TIMEOUT 120
            SKIP_RETURN_CODE 77)
    endif()
endif()

# Labels set in a captured page's own variable font render where Chromium put
# them: the import carries the font and the native tree registers it, so each
# label is shaped with the variable instance at its weight.
if(Python3_Interpreter_FOUND AND PULP_HAS_SKIA AND PROJECT_IS_TOP_LEVEL)
    add_test(NAME import-design-ir-observe-variable-font-label
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test_design_ir_observe_variable_font_label.py
                --observer $<TARGET_FILE:pulp-design-ir-observe>)
    set_tests_properties(import-design-ir-observe-variable-font-label PROPERTIES
        LABELS "parser-import;import"
        TIMEOUT 120
        SKIP_RETURN_CODE 77)
endif()

# pulp-import-design refuses to copy a local asset named outside the source
# design's directory into the saved document, so a crafted design cannot pull
# an arbitrary host file into an exported artifact.
if(Python3_Interpreter_FOUND AND PULP_HAS_SKIA AND PROJECT_IS_TOP_LEVEL)
    pulp_test_retired_in_vellum_mode(import-design-external-asset-localized _pulp_retired)
    if(NOT _pulp_retired)
        add_test(NAME import-design-external-asset-localized
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/test_import_design_external_asset.py
                    --importer $<TARGET_FILE:pulp-import-design>
                    --observer $<TARGET_FILE:pulp-design-ir-observe>)
        set_tests_properties(import-design-external-asset-localized PROPERTIES
            LABELS "parser-import;import"
            TIMEOUT 120)
    endif()
endif()

# The importer lab end to end with a real browser: the capture browser runs at
# the capture's device scale, and the snapshot it lowers from must still be in
# CSS pixels, or the native render comes out at twice the reference's size.
if(Python3_Interpreter_FOUND AND PULP_HAS_SKIA AND PROJECT_IS_TOP_LEVEL)
    pulp_test_retired_in_vellum_mode(importer-lab-capture-scale _pulp_retired)
    if(NOT _pulp_retired)
        add_test(NAME importer-lab-capture-scale
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/test_importer_lab_capture_scale.py
                    --importer $<TARGET_FILE:pulp-import-design>
                    --observer $<TARGET_FILE:pulp-design-ir-observe>)
        set_tests_properties(importer-lab-capture-scale PROPERTIES
            SKIP_RETURN_CODE 77
            LABELS "parser-import;import;browser-capture"
            TIMEOUT 600)
    endif()
endif()

# pulp-design-ir-observe interaction replay: --click/--drag/--key steps run
# against the materialized DesignIR before the render, and the per-step log
# (hit target, focus, control state) is what a parity harness compares across
# implementations. Skia-gated because the observer renders through Skia.
# PROJECT_IS_TOP_LEVEL, not if(TARGET): tools/import-design is added after
# test/, and $<TARGET_FILE:> resolves at generate time.
if(Python3_Interpreter_FOUND AND PULP_HAS_SKIA AND PROJECT_IS_TOP_LEVEL)
    pulp_test_retired_in_vellum_mode(import-design-ir-observe-interactions _pulp_retired)
    if(NOT _pulp_retired)
        add_test(NAME import-design-ir-observe-interactions
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/test_design_ir_observe_interactions.py
                    --observer $<TARGET_FILE:pulp-design-ir-observe>)
        set_tests_properties(import-design-ir-observe-interactions PROPERTIES
            LABELS "parser-import;import"
            TIMEOUT 120)
    endif()
endif()

# pulp-design-ir-observe refuses a truncated or malformed DesignIR with exit 1
# and a named reason instead of terminating by signal.
if(Python3_Interpreter_FOUND AND PULP_HAS_SKIA AND PROJECT_IS_TOP_LEVEL)
    pulp_test_retired_in_vellum_mode(import-design-ir-observe-malformed _pulp_retired)
    if(NOT _pulp_retired)
        add_test(NAME import-design-ir-observe-malformed
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/test_design_ir_observe_malformed.py
                    --observer $<TARGET_FILE:pulp-design-ir-observe>)
        set_tests_properties(import-design-ir-observe-malformed PROPERTIES
            LABELS "parser-import;import"
            TIMEOUT 120)
    endif()
endif()

# The importer observer uses the narrow private render observer seam. Keep the
# seam out of the installed SDK, along with provider headers and opaque handles.
if(Python3_Interpreter_FOUND AND PROJECT_IS_TOP_LEVEL)
    add_test(NAME import-design-ir-observe-provider-boundary
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test_design_ir_observe_provider_boundary.py
                --source ${CMAKE_SOURCE_DIR}/tools/import-design/design_ir_observe.cpp)
    set_tests_properties(import-design-ir-observe-provider-boundary PROPERTIES
        LABELS "parser-import;import;link-closure"
        TIMEOUT 60)
endif()

# pulp-design-ir-observe --backend gpu / --render-receipt: a GPU request renders
# through Skia Graphite on Dawn or fails (never a CPU render under a GPU name),
# and the receipt records the adapter, frame outcome and device loss a GPU
# parity lane checks. Skips (77) only when the observer reports no native GPU
# adapter on the machine.
if(Python3_Interpreter_FOUND AND PULP_HAS_SKIA AND PROJECT_IS_TOP_LEVEL)
    pulp_test_retired_in_vellum_mode(import-design-ir-observe-gpu _pulp_retired)
    if(NOT _pulp_retired)
        add_test(NAME import-design-ir-observe-gpu
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/test_design_ir_observe_gpu.py
                    --observer $<TARGET_FILE:pulp-design-ir-observe>)
        set_tests_properties(import-design-ir-observe-gpu PROPERTIES
            LABELS "parser-import;import"
            SKIP_RETURN_CODE 77
            TIMEOUT 120)
    endif()
endif()

# pulp-ui-frames-observe: a fixed host clock drives a materialized DesignIR or
# a scripted UI through scheduled hover, drag, key, menu, parameter, resize and
# editor attach/detach events, recording every frame. Skia-gated because each
# frame is rasterized. PROJECT_IS_TOP_LEVEL, not if(TARGET): tools/import-design
# is added after test/, and $<TARGET_FILE:> resolves at generate time.
if(Python3_Interpreter_FOUND AND PULP_HAS_SKIA AND PROJECT_IS_TOP_LEVEL)
    pulp_test_retired_in_vellum_mode(import-ui-frames-observe _pulp_retired)
    if(NOT _pulp_retired)
        add_test(NAME import-ui-frames-observe
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/test_ui_frames_observe.py
                    --observer $<TARGET_FILE:pulp-ui-frames-observe>)
        set_tests_properties(import-ui-frames-observe PROPERTIES
            LABELS "parser-import;import"
            SKIP_RETURN_CODE 77
            TIMEOUT 120)
    endif()
endif()

# pulp-svg-probe appears only in the import tool's expected output text.
pulp_test_spawns(pulp-test-import-design-tool NOT_RUN pulp-svg-probe)
