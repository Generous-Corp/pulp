# Source-only Python selftests routed to the build-free required lane.
#
# tools/ci/source_selftests.json lists registrations that read nothing but the
# checkout. This file labels each of them `source-selftest`. The required macOS
# gate excludes that label on gate events (tools/ci/ctest_gate_args.py), and the
# required `Enforce version & skill sync` context runs every manifest entry
# (tools/ci/source_selftests.py run), so each one still blocks a merge. Every
# other lane, including push to main and a local `ctest`, still runs them here.
#
# Included last so every listed registration already exists. A listed name that
# this configuration did not register is reported, not fatal: some registrations
# are platform- or option-dependent. source-selftest-lane-contract is what keeps
# the two lanes honest on the gate host.
if(NOT Python3_Interpreter_FOUND)
    return()
endif()

# This rule test reads only the checkout. Keep it registered for the
# source-selftest contract even when the GPU target suite is disabled.
if(NOT PULP_ENABLE_GPU)
    add_test(NAME gpu-device-link-closure-rules
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_device_link_closure_check.py")
    set_tests_properties(gpu-device-link-closure-rules PROPERTIES
        LABELS "source-selftest" TIMEOUT 60)
endif()

# The advisory hosted drift-fast lane (.github/workflows/drift-fast.yml) runs
# tools/ci/drift_fast.json's selection against a configured, unbuilt tree. Its
# selftest covers the driver and holds that manifest and the workflow to each
# other. Registered here, before the labelling below, because it is itself a
# source-selftest lane member.
add_test(NAME drift-fast-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_drift_fast.py")

# The future-clock canary runs the tools suites twice and belongs to the
# build-free required lane so fixed-date fixtures cannot reach main.
add_test(NAME future-clock-canary-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_future_clock_tests.py")
set_tests_properties(future-clock-canary-selftest PROPERTIES TIMEOUT 60)

# shipyard-target-defaults-selftest keeps the local Shipyard `mac` lane opt-in:
# a plain `shipyard pr` must resolve no default target, so the required GitHub
# checks own the verdict, while `--target mac` still runs the Debug,
# examples-ON, full-ctest recipe. It reads only .shipyard/config.toml.
add_test(NAME shipyard-target-defaults-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_shipyard_target_defaults.py")
set_tests_properties(shipyard-target-defaults-selftest PROPERTIES TIMEOUT 60)

add_test(NAME evidence-archive-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_evidence_archive.py")
set_tests_properties(evidence-archive-selftest PROPERTIES TIMEOUT 60)

# The Android fixture lane decides pass or fail from device output; this drives
# the real script through a fake adb, including a runner that prints its pass
# marker before a large output (the SIGPIPE-under-pipefail case).
add_test(NAME android-fixture-lane-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_android_fixture_lane.py")
set_tests_properties(android-fixture-lane-selftest PROPERTIES TIMEOUT 120)

# W17 toolchain tests are source-only and belong to the same required lane.
add_test(NAME toolchain-test_generate-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/toolchain/test_generate.py")
add_test(NAME toolchain-mise_golden_layer-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_mise_golden_layer.py")
add_test(NAME toolchain-mise_profile-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/toolchain/test_mise_profile.py")
add_test(NAME toolchain-check_env-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/toolchain/test_check_env.py")
add_test(NAME toolchain-host_sync-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/toolchain/test_host_sync.py")
add_test(NAME toolchain-update-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/toolchain/test_update.py")
add_test(NAME dsp-capability-registry-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_dsp_capability_registry.py")

# The SDK public-surface policy keeps product-specific code out of shared
# headers and requires reusable control contracts to name their unified seams.
# script-inputs: not-gated source-only Python selftest has no generated inputs
add_test(NAME sdk-public-surface-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_sdk_public_surface_check.py")
set_tests_properties(sdk-public-surface-selftest PROPERTIES TIMEOUT 120)

# The fixture regression above protects the checker implementation. This
# second registration evaluates the actual candidate checkout and its exact
# public-header policy on the required source-selftest lane.
add_test(NAME sdk-public-surface-policy-source-check
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/sdk_public_surface_check.py"
        --root "${CMAKE_SOURCE_DIR}" --base origin/main)
set_tests_properties(sdk-public-surface-policy-source-check PROPERTIES TIMEOUT 180)

# The catalog generator regression is source-only and must be visible to the
# source-selftest lane as well as the manifest runner.
add_test(NAME make-catalog-component-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/import-design/test_make_catalog_component.py")

# Build-governance path coverage is source-only and must run on the required
# build-free self-test lane, where it protects every local build helper.
add_test(NAME build-governance-paths-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_build_governance_paths.py")
set_tests_properties(build-governance-paths-selftest PROPERTIES TIMEOUT 120)

# The combined-installer AAX fixture suite exercises the optional Fusion
# verification branch without requiring a configured signing environment.
add_test(NAME build-combined-installer-aax-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_build_combined_installer_aax.py")
set_tests_properties(build-combined-installer-aax-selftest PROPERTIES TIMEOUT 120)

# The VST3 bundle checker has a source-only fixture suite covering complete
# x64 bundles and typed-negative manifest/sidecar cases. Keep it on the
# build-free required lane so the checker itself cannot drift untested.
add_test(NAME vst3-bundle-layout-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/cmake/scripts/test_check_vst3_bundle_layout.py")
set_tests_properties(vst3-bundle-layout-selftest PROPERTIES TIMEOUT 120)

# Plug-in footprint tooling: the ICU data trimmer FindSkia runs at configure
# time and the budget checker the footprint ctests run. Both suites use
# synthetic inputs only.
add_test(NAME icu-data-subset-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/cmake/scripts/test_icu_data_subset.py")
set_tests_properties(icu-data-subset-selftest PROPERTIES TIMEOUT 60)
# pulp_add_wgsl_shaders' header generator.
add_test(NAME embed-wgsl-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/cmake/scripts/test_embed_wgsl.py")
set_tests_properties(embed-wgsl-selftest PROPERTIES TIMEOUT 60)
# pulp_add_binary_data's encoder writes the same bytes on every host.
add_test(NAME encode-newlines-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/cmake/scripts/test_encode_newlines.py")
set_tests_properties(encode-newlines-selftest PROPERTIES TIMEOUT 60)
add_test(NAME plugin-footprint-check-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_plugin_footprint_check.py")
set_tests_properties(plugin-footprint-check-selftest PROPERTIES TIMEOUT 60)

# Merge-gate evidence validation is source-only and must be registered in the
# CTest inventory that carries the source-selftest label.
add_test(NAME shipyard-merge-gate-evidence-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_shipyard_merge_gate_evidence.py")

# Clock/date guard data schema contract (data only; the guards land separately).
add_test(NAME clock-guard-data-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/fixtures/test_clock_guard_data.py")

add_test(NAME windows-vm-manifest-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_windows_vm_manifest.py")

# Vendored-source and test-registration guards. Both read only the checkout.
# deps-patches-verify proves each vendored dependency differs from its recorded
# upstream only by the patches listed in tools/deps/patches.json; dead-test-guard
# fails when a test source under test/ is not named by any CMake file.
add_test(NAME deps-patches-verify
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/deps/check_patches.py")
set_tests_properties(deps-patches-verify PROPERTIES TIMEOUT 120)
add_test(NAME deps-patches-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/deps/test_check_patches.py")
set_tests_properties(deps-patches-selftest PROPERTIES TIMEOUT 120)
add_test(NAME deps-notices-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/deps/test_notices.py")
set_tests_properties(deps-notices-selftest PROPERTIES TIMEOUT 120)
add_test(NAME deps-license-texts-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/deps/test_license_texts.py")
set_tests_properties(deps-license-texts-selftest PROPERTIES TIMEOUT 120)
add_test(NAME dead-test-guard
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/dead_test_guard.py")
set_tests_properties(dead-test-guard PROPERTIES TIMEOUT 120)
add_test(NAME dead-test-guard-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_dead_test_guard.py")
set_tests_properties(dead-test-guard-selftest PROPERTIES TIMEOUT 120)

# examples/README.md indexes every example directory once; the guard fails when
# a directory is added, removed or renamed without updating the index.
add_test(NAME examples-index-guard
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/examples_index_guard.py")
set_tests_properties(examples-index-guard PROPERTIES TIMEOUT 120)
add_test(NAME examples-index-guard-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_examples_index_guard.py")
set_tests_properties(examples-index-guard-selftest PROPERTIES TIMEOUT 120)

# docs/status/examples-manifest.json classifies every example directory for the
# phased Vellum cut; the guard fails on an unclassified or phantom entry and on
# UI code classified audio-only.
add_test(NAME examples-manifest-guard
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/examples_manifest_guard.py")
set_tests_properties(examples-manifest-guard PROPERTIES TIMEOUT 120)
add_test(NAME examples-manifest-guard-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_examples_manifest_guard.py")
set_tests_properties(examples-manifest-guard-selftest PROPERTIES TIMEOUT 120)

# Target selection and receipts of the per-example build driver.
add_test(NAME examples-build-matrix-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_examples_build_matrix.py")
set_tests_properties(examples-build-matrix-selftest PROPERTIES TIMEOUT 120)

set(_pulp_source_selftest_manifest "${CMAKE_SOURCE_DIR}/tools/ci/source_selftests.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${_pulp_source_selftest_manifest}")
file(READ "${_pulp_source_selftest_manifest}" _pulp_source_selftest_json)
string(JSON _pulp_source_selftest_count LENGTH "${_pulp_source_selftest_json}" tests)
math(EXPR _pulp_source_selftest_last "${_pulp_source_selftest_count} - 1")
set(_pulp_source_selftest_missing "")
foreach(_pulp_i RANGE ${_pulp_source_selftest_last})
    string(JSON _pulp_source_selftest_name GET
        "${_pulp_source_selftest_json}" tests ${_pulp_i} name)
    if(TEST "${_pulp_source_selftest_name}")
        set_property(TEST "${_pulp_source_selftest_name}"
            APPEND PROPERTY LABELS source-selftest)
    else()
        list(APPEND _pulp_source_selftest_missing "${_pulp_source_selftest_name}")
    endif()
endforeach()
if(_pulp_source_selftest_missing)
    message(STATUS
        "source-selftest lane: not registered in this configuration: "
        "${_pulp_source_selftest_missing}")
endif()

# The contract needs the configured tree, so it stays on the gate. On Apple,
# where the gate runs, every listed registration must exist.
set(_pulp_source_selftest_require_all "")
if(APPLE)
    set(_pulp_source_selftest_require_all --require-all)
endif()
add_test(NAME source-selftest-lane-contract
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/source_selftests.py" check
        --build-dir "${CMAKE_BINARY_DIR}"
        --ctest "${CMAKE_CTEST_COMMAND}"
        ${_pulp_source_selftest_require_all})
# gate-inventory: the manifest mirrors the gate configure's registrations.
set_property(TEST source-selftest-lane-contract APPEND PROPERTY LABELS gate-inventory)
add_test(NAME source-selftest-lane-selftest
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_source_selftests.py")
