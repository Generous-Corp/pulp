# Fast deterministic tier run on every pull request head.
#
# The required macOS gate runs the full suite only in the merge queue, where a
# failure ejects a whole batch. These tests are static repository contracts:
# lint, drift, registry-completeness and generated-manifest checks. Each reads
# the source tree (or a configured build tree), finishes in seconds, and asserts
# no wall-clock or load-dependent bound, so running them on the pull request
# head surfaces the defect on the pull request that caused it.
#
# The tier is selected with `ctest -L '^pr-fast$'`. Some members are registered
# only on some platforms or configurations, so a name that is not registered
# here is reported, not fatal. `pr-fast-tier-contract` is what keeps the tier
# honest: it fails when the label selects fewer than 50 tests or loses one of
# the members the merge queue has historically been ejected on.
#
# Adding a member: it must be deterministic, finish in a few seconds on a
# loaded gate VM, and depend on nothing but the checkout and the build tree.
# Anything timing-, device-, network- or load-sensitive stays out.
# The rack-* generator tests are out for that reason: their shared module
# index is fetched from the network into a user cache on a cold host and is
# written in place, so two of them started together can read a partial file.
if(NOT Python3_Interpreter_FOUND)
    return()
endif()

# The in-tree Vellum UI mode retires some members by name instead of registering
# them; it writes the list it applied, and the contract excuses exactly those.
set(_pulp_pr_fast_retired_args "")
if(PULP_UI_FROM_VELLUM_IN_TREE)
    set(_pulp_pr_fast_retired_args
        --retired-file "${CMAKE_BINARY_DIR}/pulp-vellum-in-tree-retired-tests.txt")
endif()
add_test(NAME pr-fast-tier-contract
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/pr_fast_tier_check.py"
        --build-dir "${CMAKE_BINARY_DIR}"
        --ctest "${CMAKE_CTEST_COMMAND}"
        ${_pulp_pr_fast_retired_args})
add_test(NAME pr-fast-tier-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_pr_fast_tier_check.py")
# script-inputs: generated fragment declares this registered Python test's imports.
add_test(NAME p0-layered-replay-receipt-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_p0_layered_replay_receipt.py")
set_tests_properties(p0-layered-replay-receipt-selftest PROPERTIES LABELS "pr-fast;graph")

# Every ctest name must be unique: the name is the join key for the JUnit
# report and for the receipt a merge group reuses from its PR head, and the
# receipt issuer refuses an inventory with a duplicated name. Reads the
# configured inventory, so a duplicate shows up on the PR head, not in the
# merge group's receipt log.
add_test(NAME ctest-unique-names
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/ctest_unique_names_check.py"
        --build-dir "${CMAKE_BINARY_DIR}"
        --ctest "${CMAKE_CTEST_COMMAND}")
set_tests_properties(ctest-unique-names PROPERTIES TIMEOUT 120)
add_test(NAME ctest-unique-names-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_ctest_unique_names_check.py")

# Declared inputs of script-driven ctests (test/ctest_script_inputs/, one
# fragment per entry, tools/scripts/script_inputs_store.py) must match what the
# scripts import and name today, or the affected-test shadow would trust a
# stale list. Regenerate with
#   python3 tools/scripts/script_test_inputs.py --build-dir <dir> --write
pulp_test_retired_in_vellum_mode(script-test-inputs-drift _pulp_retired)
if(NOT _pulp_retired)
    add_test(NAME script-test-inputs-drift
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/script_test_inputs.py"
            --repo-root "${CMAKE_SOURCE_DIR}" --build-dir "${CMAKE_BINARY_DIR}" --check)
    # Its compiled entries hold the gate's configure; on any other (examples ON,
    # a sanitizer, Debug) the check compares the script entries and then reports
    # the compiled half as skipped, with the reason, rather than passing.
    # PULP_DIFF_SCOPED: it blocks only drift this change reaches, so its re-run on
    # a checkout of the base (an empty diff) passes by construction and says
    # nothing about the base (tools/ci/pr_head_affected_tests.py).
    set_tests_properties(script-test-inputs-drift PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77
        PULP_DIFF_SCOPED TRUE)
    # gate-inventory: compares a manifest generated from the gate configure against
    # this build's ctest inventory, so it only means something on the gate profile.
    # The sanitizer lanes exclude the label (tools/ci/test_sanitizer_gate_inventory.py).
    set_property(TEST script-test-inputs-drift APPEND PROPERTY LABELS gate-inventory)
    # Emit expected fragments for the CI failure artifact from this real check only
    # (the selftests run the same main() on fixtures and must never write there).
    if(DEFINED ENV{RUNNER_TEMP} AND NOT "$ENV{RUNNER_TEMP}" STREQUAL "")
        set_property(TEST script-test-inputs-drift APPEND PROPERTY
            ENVIRONMENT "PULP_SCRIPT_INPUTS_EMIT_DIR=$ENV{RUNNER_TEMP}/script-inputs-expected")
    endif()
endif()
add_test(NAME script-test-inputs-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_script_test_inputs.py")
# 105 cases that each run git and a script scan: about a minute on a quiet
# host, so the 120 s default leaves no room for a loaded sanitizer runner.
set_tests_properties(script-test-inputs-selftest PROPERTIES TIMEOUT 600)
# The fragment layout itself, including a real git three-way merge of two
# independent additions (and its single-file negative control).
add_test(NAME script-inputs-store-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_script_inputs_store.py")
set_tests_properties(script-inputs-store-selftest PROPERTIES TIMEOUT 120)
# A branch must not edit a registered shared hotspot aggregate directly
# (tools/scripts/hotspot_edit_guard.json); it writes the entry's fragment.
# PULP_DIFF_SCOPED: it judges only this change's diff, so a re-run on a
# checkout of the base passes by construction.
add_test(NAME hotspot-edit-guard
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/hotspot_edit_guard.py"
        --root "${CMAKE_SOURCE_DIR}" --skip-without-base)
set_tests_properties(hotspot-edit-guard PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77
    PULP_DIFF_SCOPED TRUE)
add_test(NAME hotspot-edit-guard-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_hotspot_edit_guard.py")
set_tests_properties(hotspot-edit-guard-selftest PROPERTIES TIMEOUT 120)
# pulp_test_data() (tools/cmake/PulpTestData.cmake) writes the configure-time
# evidence the list folds in for compiled tests; this configures a throwaway
# project and reads what it wrote.
add_test(NAME pulp-test-data-cmake-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_pulp_test_data_cmake.py")
set_tests_properties(pulp-test-data-cmake-selftest PROPERTIES TIMEOUT 300)

# Every Python script a registered ctest runs must import only what the gate
# VM's Python has: the standard library plus the pinned visual-analysis lock the
# gate installs. A test importing anything else passes locally and on this tier,
# then dies with ModuleNotFoundError in the merge group and ejects the batch.
# Follows imports through repo helpers and into function bodies; the
# source-selftest lane's scripts are held to the standard library alone.
add_test(NAME gate-python-imports
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/gate_python_imports_check.py"
        --build-dir "${CMAKE_BINARY_DIR}"
        --ctest "${CMAKE_CTEST_COMMAND}")
set_tests_properties(gate-python-imports PROPERTIES TIMEOUT 180)
add_test(NAME gate-python-imports-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gate_python_imports_check.py")

# The native-build and iOS-compile skip classifier, including the check that
# every test/ or docs/ path non-test CMake names stays denied from the iOS skip
# allowlist. Needs tomllib.
if(Python3_VERSION VERSION_GREATER_EQUAL 3.11)
    add_test(NAME classify-changes-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_classify_changes.py")
    # The opt-in wide non-native classification: fail-closed reference-graph
    # cases, the tier/scanner contract, and a replay over recorded merged PRs.
    add_test(NAME wide-non-native-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_wide_non_native.py")
    set_tests_properties(wide-non-native-selftest PROPERTIES TIMEOUT 300)
endif()

set(PULP_PR_FAST_TESTS
    pr-fast-tier-contract
    pr-fast-tier-selftest
    p0-layered-replay-receipt-selftest
    unregistered-tests-check
    ctest-unique-names
    ctest-unique-names-selftest

    script-test-inputs-drift
    script-test-inputs-selftest
    script-inputs-store-selftest
    hotspot-edit-guard
    hotspot-edit-guard-selftest

    gate-python-imports
    gate-python-imports-selftest
    advisory-macos-runner-policy
    agent-capability-manifest-check
    agent-hook-paths
    build-parallelism-guard
    bundled-font-lists-agree
    canvas-path-flush-lint
    capability-contract-gate-wiring
    catch-discover-timeout-guard
    catch-discover-timeout-guard-selftest
    classify-changes-selftest
    cmake-catch-multilabel-properties
    cmake-manifest-parse
    consumption-census-contract-control-note
    consumption-census-drift
    consumption-census-drift-description
    consumption-census-negative-contract
    consumption-census-schema
    control-authoring-examples
    core-vellum-direction
    core-vellum-direction-negative-contract
    ctest-duplicate-registration
    ctest-label-exclusion-guard
    ctest-measured-budgets
    decisions-contract-validate
    doxygen-installed-header-check
    dsp-provenance-audit
    example-validation-paths
    figma-rest-export
    forced-restore-lint
    fork-pr-runner-routing
    framework-neutrality
    gpu-probe-historical-v1-acceptance
    gpu-test-resource-locks
    host-quirks-catalog-parity
    import-layout-parity
    importer-differential-lab
    inspector-protocol-registry-check-selftest
    inspector-protocol-registry-complete
    interchange-concepts-drift
    interchange-matrix-docs-drift
    interchange-tables-drift
    legacy-platform-hosts-guard
    legacy-platform-hosts-guard-negative-contract
    linux-runner-lane-contract
    mac-objc-source-list-guard
    minblep-table-reproducible
    msvc-string-literal-guard
    odr-macro-gated-headers
    overlay-dismissal-wiring
    param-designator-order
    playback-negative-capability
    prepush-cannot-measure
    prepush-format-gate-wiring
    project-package-mutation-control
    pulp-uninstaller-contract
    raw-this-async-check
    refactor-baseline-manifest
    refactor-baseline-manifest-negative-contract
    refactor-downstream-consumers-manifest
    refactor-downstream-consumers-negative-contract
    repo-source-scan
    sample-region-catalog-contract
    sample-region-i2-rt02-process-contract
    scene3d-cmake-boundary
    scene3d-cmake-boundary-negative-contract
    sdk-plist-templates-installed
    sequencer-control-skill-coverage
    setup-bootstrap-plan-guard
    skills-doc-sync
    skip-not-pass-lint
    skip-not-pass-lint-selftest
    style-dedup-table-sync
    tart-home-resolution
    thread-safe-assertions
    timeline-command-doc-coverage
    timeline-engine-dependency-floor
    timeline-fixture-coverage
    timeline-launcher-bulk-build-contract
    timeline-launcher-resource-contract-mutation-control
    timeline-launcher-retained-size-contract
    timeline-mcp-drift
    timeline-schema-cli-drift
    timeline-schema-js-drift
    timeline-schema-ts-drift
    timeline-transaction-launcher-complexity
    timeline-transaction-launcher-complexity-mutation-control
    token-coverage-ratchet
    token-key-correctness
    tools-registry-check
    trace-span-category-lint
    vellum-workflow-dispatch
    vst3-bundle-layout
    wasm-skia-fetch-mapping
    web-timeline-source-closure
    yoga-oracle-pin-lockstep
)

set(_pulp_pr_fast_missing "")
foreach(_pulp_pr_fast_test IN LISTS PULP_PR_FAST_TESTS)
    if(TEST "${_pulp_pr_fast_test}")
        set_property(TEST "${_pulp_pr_fast_test}" APPEND PROPERTY LABELS pr-fast)
    else()
        list(APPEND _pulp_pr_fast_missing "${_pulp_pr_fast_test}")
    endif()
endforeach()
if(_pulp_pr_fast_missing)
    message(STATUS
        "pr-fast tier: not registered in this configuration: "
        "${_pulp_pr_fast_missing}")
endif()

# An unapproved pull-request head's macOS leg configures but does not build
# (the contract lane, "macOS on a pull request waits for approval" in
# docs/guides/local-ci.md). It runs the pr-fast tier with `-LE needs-build`, so
# a member that runs a compiled target carries this label and waits for the
# approved head's full lane. Every other member reads only the checkout and
# the configured tree.
set(PULP_PR_FAST_NEEDS_BUILD
    project-package-mutation-control
)
foreach(_pulp_pr_fast_test IN LISTS PULP_PR_FAST_NEEDS_BUILD)
    if(TEST "${_pulp_pr_fast_test}")
        set_property(TEST "${_pulp_pr_fast_test}" APPEND PROPERTY LABELS needs-build)
    endif()
endforeach()

# The generated-manifest drift checks that fail most pull-request heads. Each
# reads only the checkout and what the configure wrote (CTestTestfile.cmake,
# the CMake file-API codemodel, the census facts), never a built artifact, so
# the macOS leg runs them between Configure and Build: a stale manifest then
# fails the required check before the build instead of after it, and the
# post-build fast tier leaves them out rather than running them twice.
# `pr-fast-tier-contract` keeps every member inside pr-fast and outside
# needs-build.
set(PULP_PR_FAST_CONFIGURE_TESTS
    script-test-inputs-drift
    consumption-census-drift
    consumption-census-drift-description
    consumption-census-negative-contract
    agent-capability-manifest-check
)
foreach(_pulp_pr_fast_test IN LISTS PULP_PR_FAST_CONFIGURE_TESTS)
    if(TEST "${_pulp_pr_fast_test}")
        set_property(TEST "${_pulp_pr_fast_test}" APPEND PROPERTY LABELS pr-fast-configure)
    endif()
endforeach()

# Guards too slow for pr-fast (a minute, not seconds) that fail every pull
# request at once, so in a merge group they eject whole batches. The macOS leg
# runs them on every pull-request head, approved or not, with `-L '^pr-guard$'`.
# The A2T acceptance selftest holds the scope-history headroom guard: the count
# climbs with unrelated commits, and a merge ref carries one more than main.
# The verifier selftest drives the same acceptance tooling over its planted
# corpora. Both are Python over the checkout and about a minute each.
set(PULP_PR_GUARD_TESTS
    gpu-trace-overhead-acceptance-selftest
    gpu-trace-overhead-verifier-selftest
)
foreach(_pulp_pr_guard_test IN LISTS PULP_PR_GUARD_TESTS)
    if(TEST "${_pulp_pr_guard_test}")
        set_property(TEST "${_pulp_pr_guard_test}" APPEND PROPERTY LABELS pr-guard)
    endif()
endforeach()
