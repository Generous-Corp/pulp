# Build checks, Python ratchets, and test-manifest refactor guards.
# Included by test/CMakeLists.txt; keep related test registrations here.

# Link graph the closure checks read.
include("${CMAKE_CURRENT_LIST_DIR}/link_closure_graph.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/inspect_control_closure_tests.cmake")

# Build check (no Catch2 dependency)
add_executable(pulp-test-build-check test_build_check.cpp)
target_link_libraries(pulp-test-build-check PRIVATE pulp::platform pulp::runtime)
add_test(NAME build-check COMMAND pulp-test-build-check)

add_library(pulp-faust-legacy-forwarding-header-compile OBJECT
    header_compile/faust_legacy_forwarding.cpp)
target_include_directories(
    pulp-faust-legacy-forwarding-header-compile PRIVATE "${CMAKE_SOURCE_DIR}")
target_link_libraries(
    pulp-faust-legacy-forwarding-header-compile PRIVATE pulp::dsl)

# Installed agent capability manifest: curated snapshot, negative validation,
# and compile proof for every advertised include/symbol pair.
add_executable(pulp-test-agent-capability-compile test_agent_capability_compile.cpp)
target_link_libraries(pulp-test-agent-capability-compile PRIVATE
    pulp::audio
    pulp::midi
    pulp::music
    pulp::playback
    pulp::sequence
    pulp::signal
    pulp::timebase
    pulp::timeline)
add_test(NAME agent-capability-symbols-compile COMMAND pulp-test-agent-capability-compile)

if(Python3_Interpreter_FOUND)
    add_test(NAME g9-hostile-fixture-regression
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/validation/test_g9_hostile_fixture.py")

    # The typed editor bridge is generated from one TOML contract. Keep the
    # safety audit and its production-path gate in the configured test graph so
    # a contract that is valid TOML but unsafe after C++/TypeScript name
    # transformation cannot reach checked-in outputs or a plugin build.
    add_test(NAME pulp-editor-bridge-generator-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/bridge/bridge_gen_checks.py")
    add_test(NAME pulp-editor-bridge-contract-safety-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/bridge/bridge_contract_safety_checks.py")
    add_test(NAME pulp-editor-bridge-contract-gate-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/bridge/bridge_contract_gate_checks.py")
    add_test(NAME pulp-editor-bridge-contract-check
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/bridge/bridge_contract_check.py"
            --docs "${CMAKE_SOURCE_DIR}/docs/reference/generated-editor-bridge-contract.md")
    set_tests_properties(
        pulp-editor-bridge-generator-selftest
        pulp-editor-bridge-contract-safety-selftest
        pulp-editor-bridge-contract-gate-selftest
        pulp-editor-bridge-contract-check
        PROPERTIES LABELS "pr;design-import" TIMEOUT 60)

    # Private MLX validation stays tools-only/default-off. Register the test so
    # the repository-wide test-registration guard and generated script-input
    # manifest observe the harness on every configured platform. The test
    # skips its optional MLX parity case when MLX is unavailable.
    add_test(NAME mlx-named-model-harness-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/validation/test_mlx_named_model_harness.py")

    # The installed-SDK projection validator is a source-only downstream
    # consumer check. Keep it on the build-free required lane so a public
    # header or validator regression cannot hide behind native build results.
    add_test(NAME dspx07-projection-installed-sdk-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/validation/test_dspx07_projection_installed_sdk.py")

    add_test(NAME gpu-audio-p5-unified-receipt-verifier-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/validation/test_verify_gpu_audio_p5_receipt.py")

    add_test(NAME gpu-audio-daw-continuity-receipt-verifier-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/validation/test_verify_gpu_audio_daw_continuity_receipt.py")

    add_test(NAME gpu-audio-daw-continuity-v2-receipt-verifier-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/validation/test_verify_gpu_audio_daw_continuity_receipt_v2.py")
    # 53 cases: about 45 s on an M1 and 86 s to past 120 s on a GitHub-hosted
    # Linux runner, so it needs more than ctest's default 120 s.
    set_tests_properties(gpu-audio-daw-continuity-v2-receipt-verifier-selftest PROPERTIES
        TIMEOUT 300)

    # The GPU fault-injection test hooks never reach a build that did not ask
    # for them: the self-test plants each way in; the gate scans this tree.
    add_test(NAME gpu-fault-real-host-driver-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/testing/daw-smoke/test_real_host_smoke.py")

    add_test(NAME gpu-fault-hooks-release-gate-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_fault_hooks_release_gate.py")
    if(APPLE)
        add_test(NAME gpu-fault-hooks-release-gate-macos-selftest
            COMMAND ${Python3_EXECUTABLE}
                "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_fault_hooks_release_gate_macos.py")
    endif()
    if(NOT PULP_GPU_AUDIO_FAULT_HOOKS)
        add_test(NAME gpu-fault-hooks-release-gate
            COMMAND ${Python3_EXECUTABLE}
                "${CMAKE_SOURCE_DIR}/tools/scripts/gpu_fault_hooks_release_gate.py"
                --build-dir "${CMAKE_BINARY_DIR}")
    endif()

    add_test(NAME gpu-audio-provider-conformance-verifier-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/validation/test_verify_gpu_audio_provider_conformance.py")

    # The importer, UI compiler and SDK are extractable packages.  Keep their
    # dependency seam executable in every configured tree, including trees
    # without a JavaScript toolchain; the self-test plants a private include
    # and proves the same instrument fails closed.
    add_test(NAME vellum-boundary-lint
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/vellum_boundary_lint.py")
    add_test(NAME vellum-boundary-lint-negative-contract
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_vellum_boundary_lint.py")
    set_tests_properties(vellum-boundary-lint vellum-boundary-lint-negative-contract
        PROPERTIES LABELS "pr;design-import" TIMEOUT 60)

    # Nothing under core/ may link, include or name an optional integration
    # package (integrations/*). Lexical and build-free; the self-test plants
    # each crossing kind and a blind scan, and must turn red on every one.
    add_test(NAME integrations-boundary-check
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/integrations_boundary_check.py"
            --root "${CMAKE_SOURCE_DIR}")
    add_test(NAME integrations-boundary-check-negative-contract
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_integrations_boundary_check.py")
    set_tests_properties(integrations-boundary-check integrations-boundary-check-negative-contract
        PROPERTIES LABELS "pr" TIMEOUT 60)

    # The foundation layer (core/platform, core/runtime, core/simd) must not
    # include audio, view, format or any other upper-layer header. Lexical and
    # build-free; the self-test plants each crossing kind and must turn red.
    add_test(NAME foundation-include-lint
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/foundation_include_lint.py"
            --root "${CMAKE_SOURCE_DIR}")
    add_test(NAME foundation-include-lint-negative-contract
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_foundation_include_lint.py")
    set_tests_properties(foundation-include-lint foundation-include-lint-negative-contract
        PROPERTIES LABELS "pr" TIMEOUT 60)

    # Pulp core knows nothing about Vellum: no source under core/ includes a
    # vellum/ header, and no CMake file under core/ finds, fetches, adds or
    # links Vellum. Lexical and build-free; known edges carry a reason and an
    # exact count. The self-test plants each spelling and must turn red.
    add_test(NAME core-vellum-direction
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/core_vellum_direction.py"
            --root "${CMAKE_SOURCE_DIR}")
    add_test(NAME core-vellum-direction-negative-contract
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_core_vellum_direction.py")
    set_tests_properties(core-vellum-direction core-vellum-direction-negative-contract
        PROPERTIES LABELS "pr" TIMEOUT 60)

    # Nothing outside integrations/legacy-platform-hosts/ includes, names or
    # links the quarantined Windows, Linux, iOS, Android or web UI hosts.
    # Lexical and build-free; known edges carry an exact count. The self-test
    # plants an include, a path and a link, and an empty scan must exit 2.
    add_test(NAME legacy-platform-hosts-guard
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/legacy_platform_hosts_guard.py"
            --root "${CMAKE_SOURCE_DIR}")
    add_test(NAME legacy-platform-hosts-guard-negative-contract
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_legacy_platform_hosts_guard.py")
    set_tests_properties(legacy-platform-hosts-guard legacy-platform-hosts-guard-negative-contract
        PROPERTIES LABELS "pr" TIMEOUT 120)

    # pulp_add_web_ui() on a Vellum SDK, configured against a stand-in package.
    add_test(NAME pulp-web-ui-vellum
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_pulp_web_ui_vellum.py")
    set_tests_properties(pulp-web-ui-vellum PROPERTIES TIMEOUT 120)

    add_test(NAME pulp-ui-deletion-inventory-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_pulp_ui_deletion_inventory.py")
    set_tests_properties(pulp-ui-deletion-inventory-selftest PROPERTIES TIMEOUT 120)

    # Every file under core/view, core/canvas and core/render has one owner for
    # the Vellum cutover. The self-test checks this checkout and plants each
    # violation (no owner, listed twice, stale row).
    add_test(NAME core-ui-ownership-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_core_ui_ownership.py")
    set_tests_properties(core-ui-ownership-selftest PROPERTIES TIMEOUT 120)

    # Test-only compile macros (PULP_AU_V2_TEST_HOOKS guards an AU v2 accessor
    # that hands out a PluginViewHost*) may be defined only under test/;
    # elsewhere a line naming one may only guard on it or comment on it.
    # Lexical and build-free; the self-test plants each shipping-path definition.
    add_test(NAME shipping-macro-guard
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/shipping_macro_guard.py"
            --root "${CMAKE_SOURCE_DIR}")
    add_test(NAME shipping-macro-guard-negative-contract
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_shipping_macro_guard.py")
    set_tests_properties(shipping-macro-guard shipping-macro-guard-negative-contract
        PROPERTIES LABELS "pr" TIMEOUT 60)

    # Inheritance entries are one file per change event so concurrent pull
    # requests do not conflict; the checker keeps the older single-file ledger
    # frozen, requires an entry for every change or expansion-watch event that
    # claims Vellum inherits it, and with --base rejects editing or deleting an
    # existing entry. --base auto compares against the GitHub event's base
    # commit in CI (merge-group checkouts carry no origin/main) and against
    # origin/main locally. The self-test plants each violation and must turn red.
    add_test(NAME vellum-inheritance-ledger
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/vellum_inheritance_ledger_check.py"
            --base auto)
    add_test(NAME vellum-inheritance-ledger-negative-contract
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_vellum_inheritance_ledger_check.py")
    set_tests_properties(vellum-inheritance-ledger vellum-inheritance-ledger-negative-contract
        PROPERTIES LABELS "pr;design-import" TIMEOUT 60)

    # Keep one checked-in, license-free source fixture on the same instrument
    # as the importer output gate. The companion unittest plants every lint
    # class and must turn red, so a vacuous clean fixture cannot make this gate
    # appear healthy.
    add_test(NAME pulp-ui-clean-output-lint
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ui-build/lint/clean_output_lint.py"
            "${CMAKE_SOURCE_DIR}/tools/ui-build/lint/fixtures/clean")
    add_test(NAME pulp-ui-clean-output-lint-negative-contract
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ui-build/lint/test_clean_output_lint.py")
    set_tests_properties(pulp-ui-clean-output-lint
        pulp-ui-clean-output-lint-negative-contract
        PROPERTIES LABELS "pr;design-import" TIMEOUT 60)
    # The source emitter is the smallest executable WP-2a seam.  It owns
    # deterministic snapshot output and a fail-closed drift check while the
    # future TSX/runtime compiler is developed behind the same command.
    add_test(NAME pulp-ui-build-contracts
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ui-build/test_ui_build.py")
    set_tests_properties(pulp-ui-build-contracts PROPERTIES
        LABELS "pr;design-import" TIMEOUT 60)

    # The view-core Pulp-kept closure assertion (pulp.vellum-view-core-pulp-kept)
    # reads a configured closure manifest; this self-test plants each violation
    # it must catch against the checked-in D3 rules.
    add_test(NAME vellum-view-core-pulp-kept-negative-contract
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_vellum_view_core_pulp_kept_check.py")
    set_tests_properties(vellum-view-core-pulp-kept-negative-contract PROPERTIES
        LABELS "pr" TIMEOUT 60)

    add_test(NAME gpu-audio-p4-evidence-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_audio_p4_evidence.py")
    set_tests_properties(gpu-audio-p4-evidence-selftest PROPERTIES
        LABELS "audio;gpu;evidence"
        TIMEOUT 120)

    add_test(NAME dsp-provenance-audit
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/dsp_provenance_audit.py")
    add_test(NAME dsp-provenance-audit-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_dsp_provenance_audit.py")
    add_test(NAME gpu-recipe-catalog-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_recipe_catalog.py")
    add_test(NAME gpu-connected-git-history-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_connected_git_history.py")
    # The catalog selftest builds throwaway clones per equivalence class to
    # prove its guard fires on a real shallow repository rather than on a
    # simulated flag, so its runtime is dominated by clone I/O and scales with
    # the host. It measures ~62s on an idle M3; the required gate's default
    # per-test budget leaves no room for a slower runner on top of that.
    set_tests_properties(gpu-recipe-catalog-selftest PROPERTIES TIMEOUT 300)
    add_test(NAME gpu-clean-agent-journey-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_clean_agent_journey.py")
    # A CI job that runs a broad ctest on a shallow checkout cannot see the
    # per-path git history the GPU provenance selftests read, so
    # test_gpu_provenance_ci_wiring.py asserts every such job hydrates it.
    # That scanner parses the workflow YAML, and workflow-lint installs PyYAML
    # and owns the YAML-dependent workflow contracts. Do not register it here:
    # required macOS CTest hosts lack PyYAML, and neither a hard ImportError
    # nor a skipped unittest suite is an honest result on this gate.
    add_test(NAME doxygen-installed-header-check
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/doxygen_installed_header_check.py")
    add_test(NAME doxygen-installed-header-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_doxygen_installed_header_check.py")
    # docs/status/modules.yaml entries resolve to a source directory: core/<name>
    # or the entry's path under integrations/ (tools/check-docs.sh runs the check).
    add_test(NAME modules-yaml-dirs-check
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/modules_yaml_dirs_check.py")
    add_test(NAME modules-yaml-dirs-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_modules_yaml_dirs_check.py")
    # The texture-upload recorder's run comparison (multiset, no pixels in the report).
    add_test(NAME texture-upload-compare-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/testing/texture_upload_recorder/test_texture_upload_compare.py")
    add_test(NAME transient-interaction-trace-budget-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_check_transient_interaction_trace.py")
    add_test(NAME trace-frame-cost-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_trace_frame_cost.py")
    # Windows routes for POSIX-only calls (killpg, a directory fd, the
    # executable bit), driven on every host by patching the platform check.
    add_test(NAME windows-posix-shims-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_windows_posix_shims.py")
    # Windows cannot execute a shebang script; tests stand in for native
    # tools with scripts, so every launch of a configurable tool goes through
    # script_argv.argv_for. The selftest covers both platforms and pins two
    # consumers to the helper.
    add_test(NAME script-argv-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_script_argv.py")
    # The web-compat harness classifies a CSS property as out-of-scope when it
    # is absent from a hand-transcribed table of one Yoga release. A stale table
    # therefore hides real gaps as "out of scope" and the compat numbers improve
    # while the measurement goes blind, so the table's stamped version has to
    # track the Yoga pin.
    add_test(NAME yoga-oracle-pin-lockstep
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/check_yoga_oracle_pin.py")
    add_test(NAME yoga-oracle-pin-lockstep-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_check_yoga_oracle_pin.py")
    add_test(NAME agent-capability-manifest-check
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/agent_capability_manifest.py" --check)
    add_test(NAME host-adapter-tracing-contract
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/check_host_adapter_tracing_contract.py"
            --root "${CMAKE_SOURCE_DIR}")
    add_test(NAME host-adapter-tracing-contract-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_check_host_adapter_tracing_contract.py")
    set_tests_properties(host-adapter-tracing-contract
        host-adapter-tracing-contract-selftest PROPERTIES LABELS "pr;format")
    add_test(NAME agent-capability-manifest-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_agent_capability_manifest.py")
    # Median 76.5 s, p95 78.6 s across 86 Linux exclusive-shard runs, so the
    # suite-wide 120 s default left 1.5x headroom. A slow runner that stretched
    # every test in its shard about 1.7x pushed it past 120 s. Hold it to the
    # same 300 s budget as its rederive sibling and the other whole-machine
    # self-tests, which covers that slowdown with room to spare.
    set_tests_properties(agent-capability-manifest-selftest PROPERTIES
        PROCESSORS 8
        TIMEOUT 300)
    # The capability records' one-file-per-entry layout: lossless against the
    # single files it replaced, canonical, and conflict-free for two branches
    # that add different capability headers (git merge-tree, with the
    # single-file layout as the negative control).
    add_test(NAME agent-capability-store-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_agent_capability_store.py")
    set_tests_properties(agent-capability-store-selftest PROPERTIES
        LABELS "pr" TIMEOUT 120)
    add_test(NAME agent-capability-rederive-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_agent_capability_rederive.py")
    # Measured at 76.65 s on an unloaded Linux runner, against a suite-wide
    # default of 120 s. That 1.6x headroom is consumed by co-scheduling on a
    # loaded host, which is how a test that passes in isolation times out in a
    # cohort. The slot declaration alone does not restore the budget.
    set_tests_properties(agent-capability-rederive-selftest PROPERTIES
        PROCESSORS 8
        TIMEOUT 300)
    # The rederive self-test deliberately rewrites the manifest script's two
    # generated counters and a surface record before restoring them. Keep
    # readers from observing that temporary state while retaining parallelism
    # for unrelated tests.
    set_tests_properties(
        agent-capability-manifest-check
        agent-capability-manifest-selftest
        agent-capability-rederive-selftest
        agent-capability-store-selftest
        PROPERTIES RESOURCE_LOCK agent-capability-manifest-source)
    add_test(NAME agent-capability-sdk-handoff-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_sdk_capability_handoff.py")
    add_test(NAME agent-capability-installed-sdk-helper-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_agent_capability_installed_sdk_helpers.py")
    set(_pulp_agent_capability_installed_args
        --build-dir "${CMAKE_BINARY_DIR}"
        --cmake "${CMAKE_COMMAND}"
        --generator "${CMAKE_GENERATOR}"
        "--config=$<CONFIG>")
    set(_pulp_agent_capability_instrumentation_compile_flags
        ${PULP_SANITIZER_COMPILE_FLAGS}
        ${PULP_COVERAGE_COMPILE_FLAGS})
    set(_pulp_agent_capability_instrumentation_link_flags
        ${PULP_SANITIZER_LINK_FLAGS}
        ${PULP_COVERAGE_LINK_FLAGS})
    string(JOIN " " _pulp_agent_capability_instrumentation_compile_flags
        ${_pulp_agent_capability_instrumentation_compile_flags})
    string(JOIN " " _pulp_agent_capability_instrumentation_link_flags
        ${_pulp_agent_capability_instrumentation_link_flags})
    if(_pulp_agent_capability_instrumentation_compile_flags)
        list(APPEND _pulp_agent_capability_installed_args
            "--instrumentation-cxx-flags=${_pulp_agent_capability_instrumentation_compile_flags}")
    endif()
    if(_pulp_agent_capability_instrumentation_link_flags)
        list(APPEND _pulp_agent_capability_installed_args
            "--instrumentation-linker-flags=${_pulp_agent_capability_instrumentation_link_flags}")
    endif()
    if(CMAKE_GENERATOR_PLATFORM)
        list(APPEND _pulp_agent_capability_installed_args
            --generator-platform "${CMAKE_GENERATOR_PLATFORM}")
    endif()
    if(CMAKE_GENERATOR_TOOLSET)
        list(APPEND _pulp_agent_capability_installed_args
            --generator-toolset "${CMAKE_GENERATOR_TOOLSET}")
    endif()
    if(CMAKE_TOOLCHAIN_FILE)
        list(APPEND _pulp_agent_capability_installed_args
            --toolchain-file "${CMAKE_TOOLCHAIN_FILE}")
    endif()
    if(CMAKE_OSX_ARCHITECTURES)
        string(REPLACE ";" "\\;" _pulp_agent_capability_architectures
            "${CMAKE_OSX_ARCHITECTURES}")
        list(APPEND _pulp_agent_capability_installed_args
            --osx-architectures "${_pulp_agent_capability_architectures}")
        unset(_pulp_agent_capability_architectures)
    endif()
    if(CMAKE_OSX_SYSROOT)
        list(APPEND _pulp_agent_capability_installed_args
            --osx-sysroot "${CMAKE_OSX_SYSROOT}")
    endif()
    if(CMAKE_OSX_DEPLOYMENT_TARGET)
        list(APPEND _pulp_agent_capability_installed_args
            --osx-deployment-target "${CMAKE_OSX_DEPLOYMENT_TARGET}")
    endif()
    add_test(NAME agent-capability-installed-sdk
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_agent_capability_installed_sdk.py"
            ${_pulp_agent_capability_installed_args})
    # `slow-affected`: every lane's `slow` exclusion also matches it, and the
    # gate admits it into the main suite when the change classifier requires
    # it (tools/ci/ctest_gate_args.py). A COST starts it first beside the
    # parallel phase rather than alone after it; it builds its consumer at -j2,
    # which PROCESSORS declares (tools/scripts/ctest_scheduling_policy.py).
    set_tests_properties(agent-capability-installed-sdk PROPERTIES
        LABELS "slow-affected;agent-capability-installed-sdk"
        PULP_SELECT_WITH_TARGETS "pulp-sdk-install-dependencies"
        RESOURCE_LOCK agent-capability-manifest-source
        COST 200
        PROCESSORS 2)
    unset(_pulp_agent_capability_installed_args)
    unset(_pulp_agent_capability_instrumentation_compile_flags)
    unset(_pulp_agent_capability_instrumentation_link_flags)
    # This installs the SDK, then configures/builds one project containing an
    # independent source, executable, isolation check, and process run for every
    # capability row and typed binding. The timeout retains headroom for cold
    # SDK installation and platform-specific linker variance. Keep it out of
    # the ordinary PR corpus via the `slow-affected` label; build.yml restores
    # it on the required macOS leg when an installed-capability surface actually
    # changes, and nightly-full-build still runs the complete unfiltered inventory.
    set_tests_properties(agent-capability-installed-sdk PROPERTIES TIMEOUT 1200)

    add_test(NAME control-authoring-examples
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/test/test_control_authoring_examples.py")
    set_tests_properties(control-authoring-examples PROPERTIES
        LABELS "inspect;control;docs;examples")

    add_test(NAME ci-python-selector-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_find_python311.py")
    # The dependency request recorder and its checker: what a configure is
    # seen to request, and that an empty log never reads as "nothing needed".
    add_test(NAME dependency-request-recorder-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_dependency_request_check.py")
    if(UNIX)
        add_test(NAME apt-install-retry-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_apt_install_retry.py")
        add_test(NAME ci-cause-notices-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_ci_cause_notices.py")
    endif()
    if(UNIX)
        add_test(NAME linux-runner-lane-contract COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_linux_runner_lane_contract.py")
    endif()
    add_test(NAME inspector-protocol-registry-complete
        COMMAND ${Python3_EXECUTABLE}
            ${PROJECT_SOURCE_DIR}/tools/scripts/check_inspector_protocol_registry.py
            --root ${PROJECT_SOURCE_DIR})
    add_test(NAME inspector-protocol-registry-check-selftest
        COMMAND ${Python3_EXECUTABLE}
            ${PROJECT_SOURCE_DIR}/tools/scripts/check_inspector_protocol_registry.py
            --self-test)
    add_test(NAME auval-helper-worker-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_run_auval_component.py")
    if(UNIX)
        add_test(NAME process-deadline-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_run_with_deadline.py")
        # Wall-clock deadlines: its outcome follows host load, not its inputs.
        set_property(TEST process-deadline-selftest APPEND PROPERTY LABELS environment-bound)
    endif()

    # Reskinnability ratchet: fail on a NEW hardcoded theme color.
    add_test(NAME token-coverage-ratchet COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/token_coverage_check.py")

    # Token-key correctness: fail on resolve_color("typo.key", …) that isn't a
    # real theme token (silently renders the hardcoded fallback, breaks reskin).
    add_test(NAME token-key-correctness COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/token_key_check.py")

    # Framework neutrality: fail on a foreign framework named in Pulp's own
    # source, or on a foreign class name adopted into Pulp's API. The selftest
    # seeds a violation of each half and asserts the checker flags it — a gate
    # that cannot fail is not a gate.
    add_test(NAME framework-neutrality COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/framework_neutrality_check.py")
    add_test(NAME framework-neutrality-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/framework_neutrality_check.py"
        --selftest)

    # Lifetime guard: a newly introduced worker thread may not capture a raw
    # owner without a stable, reasoned review entry. The selftest proves the
    # lexical gate can detect all supported hazardous shapes.
    add_test(NAME raw-this-async-check COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/raw_this_async_check.py")
    add_test(NAME raw-this-async-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/raw_this_async_check.py" --selftest)

    # Thread-safe assertions: fail on a Catch2 assertion macro invoked inside a
    # worker-thread lambda. Catch2's macros aren't thread-safe without
    # CATCH_CONFIG_THREAD_SAFE_ASSERTIONS, which Pulp leaves off; off-main
    # assertions are UB that bare metal tolerates but VM scheduler timing trips.
    add_test(NAME thread-safe-assertions COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/thread_assert_check.py")

    # The selftest is the load-bearing half. The guard's lexical scan once
    # exited 0 on a vector<std::thread> + emplace_back body holding a REQUIRE
    # while correctly flagging the direct std::thread form, so a clean tree and
    # an unchecked shape produced identical output. These fixtures pair every
    # unsafe spelling with its safe twin, so the guard is proven to distinguish
    # them rather than proven to be quiet.
    add_test(NAME thread-safe-assertions-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_thread_assert_check.py")

    # Apple libc++ withholds std::jthread / std::stop_token without
    # -fexperimental-library, so a use compiles on Linux and Windows and breaks
    # every macOS build. The selftest pairs each banned spelling with its safe
    # twin so the gate is proven to distinguish them rather than proven quiet.
    add_test(NAME cxx-library-portability COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/stdlib_portability_check.py")
    add_test(NAME cxx-library-portability-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/stdlib_portability_check.py" --selftest)

    # Unbounded-wait lint: a test wait that cannot time out turns a real
    # regression into a CI job timeout with no output. The selftest is the
    # load-bearing part — it scans the SAME wait unbounded and bounded, so the
    # gate is proven to distinguish them rather than proven to be quiet.
    add_test(NAME unbounded-wait-lint-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_unbounded_wait_lint.py")

    # Patched-os.name lint: a concrete pathlib.Path built while a test patches
    # os.name to "nt" is a WindowsPath, which Python 3.11 refuses to build off
    # Windows, so the test passes on newer Pythons and errors on 3.11 hosts.
    # The selftest plants the bad shape next to its safe twins and also scans
    # the tracked tree.
    add_test(NAME patched-os-name-path-lint-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_patched_os_name_path_lint.py")

    # Forced-restore lint: a forced worktree restore used as a repair has to say
    # which state it repairs. `checkout --force -- .` restores nothing when git
    # already believes the worktree matches the index, and exits 0 while doing
    # it, so a cache re-normalised by a line-ending config change survives its
    # own repair. The selftest is the load-bearing part: it scans the SAME
    # restore bare and declared, and the SAME primitive intact and with its
    # index drop removed, so the gate is proven to distinguish them.
    add_test(NAME forced-restore-lint COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/forced_restore_lint.py"
        --root "${CMAKE_SOURCE_DIR}")
    add_test(NAME forced-restore-lint-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_forced_restore_lint.py")

    # Canvas path-flush lint: moveTo/lineTo defer their bridge call into a
    # pending run that `_fp()` ships as one batched call, so every other method
    # that emits a bridge command must flush first. A missed flush reorders a
    # path fragment into the wrong paint state -- a silently corrupted frame,
    # which review and whole-image pixel scores both read straight past.
    add_test(NAME canvas-path-flush-lint COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/check_canvas_path_flush.py"
        --file "${CMAKE_SOURCE_DIR}/core/view/js/web-compat-canvas.js")
    add_test(NAME canvas-path-flush-lint-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_check_canvas_path_flush.py")

    # Host probes under tools/ call the shared launch guard (tools/probe-guard)
    # first in main(), so a probe started outside a cmux shell cannot raise a
    # macOS privacy prompt.
    add_test(NAME probe-guard-lint COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/probe_guard_lint.py")
    add_test(NAME probe-guard-lint-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_probe_guard_lint.py")

    # Skip-not-pass lint: a case that cannot meet its precondition must report
    # Catch2's SKIP(), which ctest surfaces as ***Skipped. SUCCEED(), WARN(),
    # and a bare `return;` all leave the case PASSING, so the suite's pass count
    # is identical whether the lane ran or the precondition vanished -- the day
    # the hardware, the SDK or the built binary goes away, nothing changes
    # colour. Scoped to the whole test tree: the defect is not GPU-specific and
    # recurred in file families no GPU-shaped glob reaches.
    #
    # The selftest is the load-bearing half. It proves two discriminations the
    # gate would otherwise get wrong in opposite directions: `if (!gpu) return;`
    # (skip because the device is missing) versus `if (node.gpu_available())
    # return;` (skip because it is present), so the gate cannot force a
    # conversion that deletes a real assertion; and a message stating an
    # observed outcome versus one stating that nothing was observed, without
    # which a whole-tree scan reports every informational assertion in the tree.
    add_test(NAME skip-not-pass-lint COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/check_skip_not_pass.py"
        --root "${CMAKE_SOURCE_DIR}")
    add_test(NAME skip-not-pass-lint-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_check_skip_not_pass.py")

    # Test fixture paths: reject __FILE__ used as a path under test/. With
    # ccache's base_dir set, __FILE__ is relative to the build tree under
    # Ninja, so such a path resolves only from there. The selftest proves every
    # rejected form is reported, label uses pass, and an empty scan refuses a
    # clean result.
    add_test(NAME test-file-paths-lint COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/check_test_file_paths.py"
        --root "${CMAKE_SOURCE_DIR}")
    add_test(NAME test-file-paths-lint-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_check_test_file_paths.py")

    # Build-parallelism guard: fail on a bare `--parallel` / `-j` (no job count)
    # in any tracked build command. Bare `--parallel` maps to unbounded `make
    # -j`, which can exhaust memory / oversubscribe cores on a shared machine.
    add_test(NAME build-parallelism-guard COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/build_parallelism_guard.py")
    add_test(NAME build-parallelism-guard-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_build_parallelism_guard.py")

    add_test(NAME toolchain-guard COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/toolchain_guard.py")
    add_test(NAME toolchain-guard-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_toolchain_guard.py")

    # The Swift C bridge's parameter/state shims must not include view headers;
    # the motion shims live in the pulp-vellum integration.
    add_test(NAME swift-bridge-split-guard COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/swift_bridge_split_guard.py")
    add_test(NAME swift-bridge-split-guard-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_swift_bridge_split_guard.py")

    # Temp-leak guard: wraps a test command in a private temp directory and
    # fails when the command leaves anything there (see its use on the Node
    # unit aggregate in design_import_tool_cli_tests.cmake).
    add_test(NAME tmp-leak-guard-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_tmp_leak_guard.py")

    # Shared Catch2 test PCH: the configure-time ledger says which suites reuse
    # a carrier; this reads the generator's compile lines back and proves it
    # (carrier named by -include-pch, matching -std, no carrier-only -D). The
    # named expectations pin a C++20 suite, a C++23 suite (pulp::format raises
    # the standard when it is built at 23), an excluded -fno-exceptions probe,
    # a Catch2 suite excluded for its per-target -ffp-contract option, a
    # grouped executable per family (pulp_add_test_group: its members'
    # definitions and include dirs are per-source properties, which must not
    # cost it the PCH; pulp::view never reaches pulp-format-core's cxx_std_23,
    # so the view-only groups are C++20, while a group that links pulp::host
    # follows pulp::format's standard), and SDL3-static, whose own PCH is off
    # so ccache can store its objects.
    if(PULP_TEST_PCH)
        set(_pulp_pch_option ON)
    else()
        set(_pulp_pch_option OFF)
    endif()
    set(_pulp_pch_format_std 20)
    if(TARGET pulp-format-core)
        get_target_property(_pulp_pch_format_std_prop pulp-format-core CXX_STANDARD)
        if(_pulp_pch_format_std_prop)
            set(_pulp_pch_format_std "${_pulp_pch_format_std_prop}")
        endif()
    endif()
    set(_pulp_pch_expect
        --expect pulp-test-tilt-eq=pulp-test-pch-cxx20
        --expect pulp-test-signal-no-exceptions=none
        --expect pulp-test-cross-platform-audio-golden=none
        --expect pulp-test-group-view-widgets=pulp-test-pch-cxx20
        --expect pulp-test-group-design-import-widgets=pulp-test-pch-cxx20
        --expect pulp-test-group-design-system=pulp-test-pch-cxx20
        --expect pulp-test-group-graph-editor=pulp-test-pch-cxx${_pulp_pch_format_std}
        --expect pulp-test-group-script-view=pulp-test-pch-cxx20
        --expect pulp-test-group-script-format=pulp-test-pch-cxx${_pulp_pch_format_std}
        --expect pulp-test-group-canvas=pulp-test-pch-cxx20
        --expect pulp-test-group-render-helpers=pulp-test-pch-cxx20
        --expect pulp-test-group-canvas-text=pulp-test-pch-cxx20
        --expect pulp-test-group-fmt-format=pulp-test-pch-cxx${_pulp_pch_format_std}
        --expect pulp-test-group-fmt-midi=pulp-test-pch-cxx20
        --expect pulp-test-group-fmt-runtime=pulp-test-pch-cxx20
        --expect pulp-test-group-fmt-audio=pulp-test-pch-cxx20
        --expect pulp-test-group-fmt-ship=pulp-test-pch-cxx20
        --expect pulp-test-group-fmt-httplib=pulp-test-pch-cxx20
        --expect pulp-test-group-fmt-reload-view=pulp-test-pch-cxx20
        --expect pulp-test-group-fmt-format-view=pulp-test-pch-cxx${_pulp_pch_format_std}
        --expect pulp-test-group-late-midi=pulp-test-pch-cxx20
        --expect pulp-test-group-late-signal=pulp-test-pch-cxx20
        --expect pulp-test-group-motion=pulp-test-pch-cxx20
        --expect pulp-test-group-native-runtime=pulp-test-pch-cxx20
        --expect pulp-test-group-view-host=pulp-test-pch-cxx20
        --expect pulp-test-group-view-host-format=pulp-test-pch-cxx${_pulp_pch_format_std}
        --expect pulp-test-group-view-host-hosting=pulp-test-pch-cxx${_pulp_pch_format_std}
        --expect pulp-test-group-view-host-midi=pulp-test-pch-cxx20
        --expect pulp-test-group-core-signal=pulp-test-pch-cxx20
        --expect pulp-test-group-core-runtime=pulp-test-pch-cxx20
        --expect pulp-test-group-core-view=pulp-test-pch-cxx20
        --expect pulp-test-group-core-analysis=pulp-test-pch-cxx20
        --expect pulp-test-group-core-standalone=pulp-test-pch-cxx${_pulp_pch_format_std}
        --expect pulp-test-group-core-events=pulp-test-pch-cxx20
        --expect pulp-test-group-core-platform=pulp-test-pch-cxx20
        --expect pulp-test-group-core-canvas=pulp-test-pch-cxx20
        --expect pulp-test-group-sampler-audio=pulp-test-pch-cxx20
        --expect pulp-test-group-sampler-host-graph=pulp-test-pch-cxx${_pulp_pch_format_std}
        --expect pulp-test-group-sampler-format=pulp-test-pch-cxx${_pulp_pch_format_std}
        --expect pulp-test-group-sampler-timebase=pulp-test-pch-cxx20
        --expect pulp-test-group-sampler-graph-runtime=pulp-test-pch-cxx20
        --expect pulp-test-group-sampler-view=pulp-test-pch-cxx20
        --expect pulp-test-group-timeline=pulp-test-pch-cxx20
        --expect pulp-test-group-timeline-playback=pulp-test-pch-cxx20
        --expect pulp-test-group-timeline-editor=pulp-test-pch-cxx20
        --expect pulp-test-group-timeline-view=pulp-test-pch-cxx20
        --expect pulp-test-group-timeline-session=pulp-test-pch-cxx20
        --expect pulp-test-group-app-view=pulp-test-pch-cxx20
        --expect pulp-test-group-app-audio=pulp-test-pch-cxx20
        --expect pulp-test-group-app-signal=pulp-test-pch-cxx20
        --expect pulp-test-group-app-midi=pulp-test-pch-cxx20
        --expect pulp-test-group-app-state=pulp-test-pch-cxx20
        --expect pulp-test-group-app-host=pulp-test-pch-cxx${_pulp_pch_format_std}
        --expect pulp-test-group-cap-audio=pulp-test-pch-cxx20
        --expect pulp-test-group-cap-midi=pulp-test-pch-cxx20
        --expect pulp-test-group-cap-state=pulp-test-pch-cxx20
        --expect pulp-test-group-cap-format=pulp-test-pch-cxx${_pulp_pch_format_std}
        --expect pulp-test-group-app-audio-support=pulp-test-pch-cxx${_pulp_pch_format_std})
    if(APPLE AND NOT PULP_IOS)
        # The ObjC++ view-host group is NO_PCH by construction (CMake refuses
        # a CXX carrier for an OBJCXX TU); pin that it never picks one up.
        list(APPEND _pulp_pch_expect --expect pulp-test-group-view-host-mac=none)
    endif()
    if(TARGET SDL3-static)
        list(APPEND _pulp_pch_expect --expect SDL3-static=none)
    endif()
    if(PULP_HAS_CLAP)
        list(APPEND _pulp_pch_expect
            --expect pulp-test-group-cap-clap=pulp-test-pch-cxx${_pulp_pch_format_std})
    endif()
    # Registered in format_reload_tests.cmake, which is included after this file.
    if(APPLE AND NOT PULP_IOS AND PULP_HAS_AUSDK)
        list(APPEND _pulp_pch_expect
            --expect pulp-test-group-fmt-au-v2=pulp-test-pch-cxx23)
    endif()
    list(APPEND _pulp_pch_expect
        --expect pulp-test-group-dsp-rt-midi=pulp-test-pch-cxx20
        --expect pulp-test-group-dsp-rt-format=pulp-test-pch-cxx${_pulp_pch_format_std}
        --expect pulp-test-group-dsp-rt-signal=pulp-test-pch-cxx20
        --expect pulp-test-group-dsp-rt-signal-fft=pulp-test-pch-cxx20)
    if(TARGET pulp-test-group-mac-view)
        list(APPEND _pulp_pch_expect --expect pulp-test-group-mac-view=none)
    endif()
    list(APPEND _pulp_pch_expect
        --expect pulp-test-group-design-import-bridge=pulp-test-pch-cxx20
        --expect pulp-test-group-design-import-tool=pulp-test-pch-cxx20)
    # In the in-tree Vellum UI mode a group the mode retires has no compile
    # line, and pulp::view reaches pulp-format-core through the Vellum editor
    # adapter, so the groups that still link it compile at format-core's
    # standard.
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        set(_pulp_pch_mode_expect "")
        foreach(_pulp_pch_item IN LISTS _pulp_pch_expect)
            if(_pulp_pch_item STREQUAL "--expect")
                continue()
            endif()
            string(REGEX REPLACE "=.*$" "" _pulp_pch_group "${_pulp_pch_item}")
            pulp_vellum_in_tree_test_retired(${_pulp_pch_group} _pulp_pch_retired)
            if(_pulp_pch_retired)
                continue()
            endif()
            if(_pulp_pch_group MATCHES "^pulp-test-group-(view-host|design-import-tool)$")
                set(_pulp_pch_item "${_pulp_pch_group}=pulp-test-pch-cxx${_pulp_pch_format_std}")
            endif()
            list(APPEND _pulp_pch_mode_expect --expect "${_pulp_pch_item}")
        endforeach()
        set(_pulp_pch_expect ${_pulp_pch_mode_expect})
    endif()
    add_test(NAME test-pch-wiring COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/pch_wiring_check.py"
        --build-dir "${CMAKE_BINARY_DIR}" --option ${_pulp_pch_option}
        ${_pulp_pch_expect})
    add_test(NAME test-pch-wiring-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_pch_wiring_check.py")
    # A .pch embeds its build tree's absolute paths, so ccache must never serve
    # one tree's PCH to another. Builds a two-tree CMake + Ninja fixture against
    # an isolated ccache (base_dir over both trees), deletes the first tree and
    # builds the second; a negative control without the carrier's path-keyed
    # launcher must fail with the stale-PCH error. Skips without ccache, Ninja
    # or clang.
    add_test(NAME ccache-pch-isolation COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_ccache_pch_isolation.py")
    set_tests_properties(ccache-pch-isolation PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)

    # Test-support sources compiled once into OBJECT libraries
    # (tools/cmake/PulpTestSharedObjects.cmake) must stay compiled once.
    set(_pulp_shared_test_objects
        --shared test/harness/rt_allocation_probe.cpp=pulp-test-rt-allocation-probe)
    if(TARGET pulp-test-rt-intercept)
        list(APPEND _pulp_shared_test_objects --shared
            test/native_components/rt_intercept_test_support.cpp=pulp-test-rt-intercept)
    endif()
    add_test(NAME test-shared-objects COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/shared_test_objects_check.py"
        --build-dir "${CMAKE_BINARY_DIR}" ${_pulp_shared_test_objects})
    set_tests_properties(test-shared-objects PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME test-shared-objects-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_shared_test_objects_check.py")

    # Dependency configure-check replay (PulpConfigureCheckCache.cmake): drives
    # real CMake configures of a toy dependency, so it is Apple-only like the
    # module and skips (77) elsewhere.
    add_test(NAME configure-check-cache COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_configure_check_cache.py")
    set_tests_properties(configure-check-cache PROPERTIES
        LABELS "build;tools" SKIP_RETURN_CODE 77 TIMEOUT 120)

    # MSVC string-literal cap: a single literal over 16380 bytes is C2026. Only
    # the MSVC ARM64 cross-compiler enforces it, so an over-long literal builds
    # clean on every machine a developer or reviewer uses and breaks one release
    # leg -- the one the release job requires before it will publish.
    add_test(NAME msvc-string-literal-guard COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/msvc_string_literal_guard.py"
        --repo-root "${CMAKE_SOURCE_DIR}")

    # catch_discover_tests TIMEOUT guard: a budget written as a bare integer
    # bypasses `pulp_scaled_test_timeout`, so it stays the same number on the
    # instrumented lanes where the same work takes several times longer. The
    # test is then killed at a budget only ever sized for an uninstrumented
    # run, and CTest reports `***Timeout` rather than an assertion -- which
    # reads as a slow machine, not as a budget that was never scaled. A
    # literal also tends to sit beside a scaled sibling registration of the
    # same binary in the same file, so the file looks converted.
    add_test(NAME catch-discover-timeout-guard COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/catch_discover_timeout_guard.py")
    add_test(NAME catch-discover-timeout-guard-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_catch_discover_timeout_guard.py")
    # ctest label-exclusion guard: a Catch2 suite whose every registration
    # carries a label the coverage policy excludes reaches neither lane that
    # gates a PR. The required macos gate drops those labels with `-LE` and the
    # diff-coverage lane drops them with `--label-exclude`, so the suite's cases
    # are enforced by nothing while the lines they cover report as uncovered --
    # the coverage gate calls the change untested and the required gate never
    # runs the tests that test it. Nothing else detects this, because the gate
    # that would complain is the gate the label removed. The selftest is the
    # load-bearing half: it proves the shipped ledger is checked against a live
    # scan rather than trusted, so a green run cannot come from an empty one.
    add_test(NAME ctest-label-exclusion-guard COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/ctest_label_exclusion_guard.py")
    add_test(NAME ctest-label-exclusion-guard-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_ctest_label_exclusion_guard.py")

    # Real-clock reads in Python tests. A test that builds an expectation from
    # the real clock while the code under test runs on a pinned date passes
    # until the calendar crosses a window it assumed, then fails every run at
    # once -- the day it did, the required versioning check went red for every
    # merge group. The lint rejects a newly added read (diff-scoped, in gates.sh
    # and pre-push); the matrix runs the listed date-sensitive selftests under
    # zones a day apart from UTC so a dependency shows up before the rollover.
    add_test(NAME clock-in-tests-lint-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_clock_in_tests_lint.py")
    add_test(NAME date-sensitive-selftests-tz-matrix-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_date_sensitive_selftests_tz_matrix.py")
    add_test(NAME date-sensitive-selftests-tz-matrix COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/date_sensitive_selftests_tz_matrix.py")

    # Capability-contract gate wiring: `agent_capability_manifest.py --check`
    # answers a different question depending on which base it resolves -- left
    # alone it takes the merge base, CI forces the base tip, and the two have
    # disagreed by enough to send a pull request into the merge queue holding a
    # counter that was already taken. This is also the one push gate whose
    # failure cannot be repaired afterwards: it is visible only once the merge
    # group builds, and a queued pull request refuses a push with GH006, so the
    # fix is locked out by the queue that is about to reject the branch. The
    # test asserts both push surfaces run the check against a resolved commit
    # and share one relevance predicate, because a surface silently narrowing
    # its predicate stops covering installed headers while still printing a
    # gate line.
    add_test(NAME capability-contract-gate-wiring COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_capability_contract_gate.py")

    # A discarded CONTROL_PROFILE must not be discarded silently. Only
    # Standalone composes the control endpoint, so every plug-in format is
    # force-downgraded to production-stripped -- correct for a module loaded
    # into a host process its author does not own, but it used to happen
    # without a word. The branch is only reachable when an author explicitly
    # passed CONTROL_PROFILE, since the default is already stripped, so
    # reaching it means an explicit request is being thrown away. The test also
    # pins that default, because flipping it would turn this warning into noise
    # on every plug-in build.
    add_test(NAME control-profile-downgrade-announced COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_control_profile_downgrade_is_announced.py")

    # GPU span categories: a span named `gpu_*` must be emitted under the `gpu`
    # category. The trace-SQL GPU queries select `category GLOB 'gpu*'`, so a
    # `gpu_*` span filed elsewhere is invisible to them rather than merely
    # mislabelled -- nothing fails, the frame renders, and the flushed trace
    # looks complete. macOS sat in that state while the Skia surfaces emitted
    # the same three span names correctly, so only a source-level check covers
    # both paths: driving the mac window host needs a window server, and a
    # runtime assertion self-skips on every headless runner.
    add_test(NAME trace-span-category-lint COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/trace_span_category_lint.py")
    add_test(NAME trace-span-category-lint-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_trace_span_category_lint.py")
    # Status tone must not rest on hue. success and danger carry OPPOSITE
    # meanings and are indistinguishable under protanopia in the light theme,
    # where no token value fixes it -- the shipped pair retains ~8.3 dE00 and
    # darkening success is worse, because protanopia darkens red until a dark
    # green lands on top of it. Contrast checking cannot see any of this: it
    # measures luminance, so both tones clear their bar against the surface and
    # still read as one colour. check_palette_health judges token VALUES and
    # never sees a widget, so without this nothing catches the next component
    # that differentiates by hue alone.
    add_test(NAME status-tone-signal-lint COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/status_tone_signal_lint.py")
    add_test(NAME status-tone-signal-lint-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_status_tone_signal_lint.py")
    # macOS ObjC source lists: three hand-maintained lists (the in-tree target,
    # what the SDK installs, what a consumer recompiles per binary) must name the
    # same translation units, or the per-binary ObjC class suffix is dropped and
    # two Pulp plug-ins in one host register colliding class names. Omitting a
    # file from the install list drops the suffix for EVERY class, not just the
    # new one, and the binary still builds and runs — it collides only in
    # somebody else's host. The selftest is the load-bearing half: it regresses a
    # copy of the tree seven ways and requires the guard to reject each one for
    # the reason under test.
    add_test(NAME mac-objc-source-list-guard COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/mac_objc_source_list_guard.py")
    add_test(NAME mac-objc-source-list-guard-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_mac_objc_source_list_guard.py")
    set_tests_properties(mac-objc-source-list-guard-selftest PROPERTIES TIMEOUT 120)
    # setup.sh bootstraps a checkout; the build it performs along the way must
    # default to Release with examples off, matching the required gate's own
    # configure. Nothing else in the tree reads those defaults, so they can
    # regress silently. The selftest is the load-bearing half: it regresses a
    # copy of the real script and requires the guard to reject each mutation.
    add_test(NAME setup-bootstrap-plan-guard COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/setup_bootstrap_plan_guard.py")
    add_test(NAME setup-bootstrap-plan-guard-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_setup_bootstrap_plan_guard.py")
    set_tests_properties(setup-bootstrap-plan-guard setup-bootstrap-plan-guard-selftest
        PROPERTIES TIMEOUT 120)
    # A fork's code must never be routed onto the self-hosted Macs, which hold
    # the signing keychain. Runs the resolver build.yml actually embeds.
    add_test(NAME fork-pr-runner-routing COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_fork_pr_runner_routing.py")
    set_tests_properties(fork-pr-runner-routing PROPERTIES TIMEOUT 120)
    # Workflow-lint installs PyYAML and owns the YAML-dependent throughput
    # contracts. Do not register that script here: required macOS CTest hosts
    # lack PyYAML, and a skipped unittest suite would report a false green.
    add_test(NAME example-validation-paths COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_example_validation_paths.py")
    set_tests_properties(example-validation-paths PROPERTIES TIMEOUT 120)
    # Both Vellum gates post or gate a required check and grew a manual
    # dispatch path. Runs the resolve step the workflow actually embeds.
    add_test(NAME vellum-workflow-dispatch COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_vellum_workflow_dispatch.py")
    set_tests_properties(vellum-workflow-dispatch PROPERTIES TIMEOUT 120)
    # A sanitizer configure's inventory differs from the gate profile's, so the
    # sanitizer lanes must exclude every gate-inventory check, and every such
    # check must carry the label. Text-only: no PyYAML, no build tree.
    add_test(NAME sanitizer-gate-inventory-contract COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_sanitizer_gate_inventory.py")
    set_tests_properties(sanitizer-gate-inventory-contract PROPERTIES TIMEOUT 120)
    # The privileged Vellum gate constructs its exact base+head candidate
    # locally. Exercise both a clean merge and a real content conflict so the
    # conflict path cannot degrade into an untested fail-open branch.
    add_test(NAME vellum-trusted-merge-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_vellum_trusted_merge.py")
    set_tests_properties(vellum-trusted-merge-selftest PROPERTIES TIMEOUT 120)

    # The review-verdict workflow accepts only complete 40- or 64-hex IDs.
    add_test(NAME review-verdict-workflow-sha-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_review_verdict_workflow_sha.py")
    set_tests_properties(review-verdict-workflow-sha-selftest PROPERTIES TIMEOUT 120)

    # Advisory drift report over transferred UI paths: planted-change control,
    # non-UI and frozen exclusions, and the exit-2 contract for missing records.
    add_test(NAME vellum-ui-drift-report-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_vellum_ui_drift_report.py")
    set_tests_properties(vellum-ui-drift-report-selftest PROPERTIES TIMEOUT 120)

    # Development-inspector truth gate: mutation tests prove capability/profile
    # and user-facing runtime claims fail when either side drifts.
    add_test(NAME inspector-truth-check-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_inspector_truth_check.py")

    # Product B collaboration remains an explicit NO-GO. Scan the complete
    # shipped source/docs surface and the CLI/broker binaries after the build.
    set(_control_product_b_absence_args --root "${CMAKE_SOURCE_DIR}")
    if(TARGET pulp-cli)
        list(APPEND _control_product_b_absence_args
            --binary "$<TARGET_FILE:pulp-cli>")
    endif()
    if(TARGET pulp-control-broker)
        list(APPEND _control_product_b_absence_args
            --binary "$<TARGET_FILE:pulp-control-broker>")
    endif()
    add_test(NAME control-product-b-absence COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/control_product_b_absence_check.py"
        ${_control_product_b_absence_args})
    set_tests_properties(control-product-b-absence PROPERTIES LABELS "inspect;control;docs")
    add_test(NAME control-product-b-absence-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_control_product_b_absence_check.py")

    # Governed-build wrapper: the bound on Shipyard's `local` mac backend, which
    # runs the build string directly on the host and so never sees the pulp
    # CLI's lease integration. Pins the lease-denial contract (back off to the
    # store's reported capacity, floor when none) with a stub tartci — no
    # compile, no lease store, no host-size dependency. UNIX-only: it drives a
    # bash script, and the wrapper only runs on the macOS/Linux CI hosts.
    # One decision for the whole block: the same variable gates the block and
    # tells ctest-scheduling-contract which heavy selftests this configuration
    # does not register (reuse-record-selftest below lives in it), so the
    # contract cannot drift from the condition.
    set(_pulp_unix_selftests_registered OFF)
    if(UNIX)
        set(_pulp_unix_selftests_registered ON)
    endif()
    if(_pulp_unix_selftests_registered)
        add_test(NAME governed-build-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_governed_build.py")
        # The pull-request head step that runs the ctests a diff reaches: its
        # selection rules, the time budget, and that build.yml keeps it gating.
        add_test(NAME pr-head-affected-tests-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_pr_head_affected_tests.py")
        set_tests_properties(pr-head-affected-tests-selftest PROPERTIES TIMEOUT 120)
        # An approved head's deferred affected tests run on the head before
        # the merge queue: the re-run decision and both workflows' wiring.
        add_test(NAME deferred-admission-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_deferred_admission.py")
        set_tests_properties(deferred-admission-selftest PROPERTIES TIMEOUT 60)
        # The diff-scoped drift checks must carry PULP_DIFF_SCOPED in this
        # configure's inventory, or their base re-run is believed again.
        # The in-tree Vellum UI mode retires some diff-scoped checks by name; it
        # writes the list it applied (PulpVellumUiInTreeTests.cmake).
        set(_pulp_diff_scoped_retired_args "")
        if(PULP_UI_FROM_VELLUM_IN_TREE)
            set(_pulp_diff_scoped_retired_args
                --retired-file "${CMAKE_BINARY_DIR}/pulp-vellum-in-tree-retired-tests.txt")
        endif()
        add_test(NAME pr-head-diff-scoped-registrations COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/pr_head_affected_tests.py"
            --build-dir "${CMAKE_BINARY_DIR}" --check-diff-scoped
            ${_pulp_diff_scoped_retired_args})
        set_tests_properties(pr-head-diff-scoped-registrations PROPERTIES TIMEOUT 60)
        set_tests_properties(governed-build-selftest PROPERTIES TIMEOUT 120)
        add_test(NAME coverage-sdk-consumer-config-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_coverage_sdk_consumer_config.py")
        set_tests_properties(coverage-sdk-consumer-config-selftest PROPERTIES TIMEOUT 30)
        # Shadow flake-exoneration verdict the merge-group macos job annotates
        # after a failed ctest (OCCURS_ON_OTHER_CLS from other heads' ctest-logs
        # artifacts; never exonerating a test that also fails on main).
        add_test(NAME flake-exoneration-shadow-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_flake_exoneration_shadow.py")
        set_tests_properties(flake-exoneration-shadow-selftest PROPERTIES TIMEOUT 120)
        # The merge-group flake-exoneration verdict (excuses a failed run only
        # when every failing test is a corroborated, untouched, non-build flake)
        # and the quarantine of tests it keeps excusing.
        add_test(NAME flake-exoneration-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_flake_exoneration.py")
        set_tests_properties(flake-exoneration-selftest PROPERTIES TIMEOUT 120)
        add_test(NAME flake-quarantine-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_flake_quarantine.py")
        set_tests_properties(flake-quarantine-selftest PROPERTIES TIMEOUT 120)
        # Same-SHA rerun evidence: the base's build identity read from its own
        # reuse record, ours hashed from disk, and bounded, isolated reruns.
        add_test(NAME flake-same-sha-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_flake_same_sha.py")
        set_tests_properties(flake-same-sha-selftest PROPERTIES TIMEOUT 120)
        # Advance notice on the gate before the A2T history-window guard fails.
        add_test(NAME a2t-headroom-annotation-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_a2t_headroom_annotation.py")
        set_tests_properties(a2t-headroom-annotation-selftest PROPERTIES TIMEOUT 120)
        # The early re-pin PR: nothing below 60%, one PR from 60%, no duplicate
        # while it is open, and an alert on it from 70%.
        add_test(NAME a2t-repin-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_a2t_repin.py")
        set_tests_properties(a2t-repin-selftest PROPERTIES TIMEOUT 120)
        # Reuse-policy replay over merge-queue history: false skips, flake-skips,
        # benefit, coverage, and the named incident scenarios.
        add_test(NAME reuse-policy-replay-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_reuse_policy_replay.py")
        set_tests_properties(reuse-policy-replay-selftest PROPERTIES TIMEOUT 120)
        # Shadow census of which targets kept the same compile inputs (recorded
        # object deps and git blob ids) between two existing reuse records.
        add_test(NAME compile-input-census-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_compile_input_census.py")
        set_tests_properties(compile-input-census-selftest PROPERTIES TIMEOUT 120)
        # Shadow-plan ranking over every PR head, and the advisory workflow
        # that records those plans without gating or executing anything.
        add_test(NAME changed-surface-shadow-plans-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_changed_surface_shadow_plans.py")
        set_tests_properties(changed-surface-shadow-plans-selftest PROPERTIES TIMEOUT 120)
        # Cross-VM test-binary identity measurement (per-binary receipt reuse
        # precondition), annotated by merge-group macos jobs after the build.
        add_test(NAME binary-identity-shadow-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_binary_identity_shadow.py")
        set_tests_properties(binary-identity-shadow-selftest PROPERTIES TIMEOUT 120)
        # The merge-group preamble's HOLD backstop (group decoding, trust rule,
        # fail-open on unreadable input, build.yml wiring).
        add_test(NAME merge-group-hold-check-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_merge_group_hold_check.py")
        set_tests_properties(merge-group-hold-check-selftest PROPERTIES TIMEOUT 60)
        # The merge-group docs entry-delta step (protected-base classifier,
        # ALLGREEN strategy guard, enforce/shadow mode), run against a scratch
        # repository and a local rulesets stand-in.
        add_test(NAME build-yml-docs-entry-delta-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_build_yml_docs_entry_delta.py")
        set_tests_properties(build-yml-docs-entry-delta-selftest PROPERTIES TIMEOUT 120)
        # The one merge-group step that runs all four shadow instruments.
        add_test(NAME merge-group-shadows-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_merge_group_shadows.py")
        set_tests_properties(merge-group-shadows-selftest PROPERTIES TIMEOUT 180)
        # Paired affected-test shadow runner: selected execution is concurrent
        # with, and never authoritative over, the full merge-group command.
        # script-inputs: not-gated advisory fixture test uses only temporary inputs
        add_test(NAME paired-affected-tests-shadow-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_paired_affected_tests_shadow.py")
        set_tests_properties(paired-affected-tests-shadow-selftest PROPERTIES TIMEOUT 120)
        # Per-test content-hash receipts (key derivation, always-run rules,
        # trusted reads), reported in shadow by merge-group macos jobs.
        add_test(NAME test-receipts-shadow-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_test_receipts_shadow.py")
        set_tests_properties(test-receipts-shadow-selftest PROPERTIES TIMEOUT 120)
        # The per-job replay record every macos job uploads (per-test outcome,
        # attempts and duration from ctest's own reports; executable digests
        # and runtime closures), and build.yml's wiring of it.
        add_test(NAME reuse-record-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_reuse_record.py")
        set_tests_properties(reuse-record-selftest PROPERTIES TIMEOUT 120
            RESOURCE_LOCK pulp_python_heavy_selftests)
        # The local mac lane's own record: the test-stage wrapper and the
        # changed-surface runner's recording, and the generator guard that
        # keeps the lane on Ninja, whose dependency log the record reads.
        add_test(NAME lane-reuse-record-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_lane_reuse_record.py")
        set_tests_properties(lane-reuse-record-selftest PROPERTIES TIMEOUT 120)
        add_test(NAME require-build-generator-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_require_build_generator.py")
        set_tests_properties(require-build-generator-selftest PROPERTIES TIMEOUT 60)
        # Link-map recording: the map parser, whole-archive detection, and the
        # linker launcher's pass-through of the link's status.
        add_test(NAME link-members-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_link_members.py")
        set_tests_properties(link-members-selftest PROPERTIES TIMEOUT 120)
        # The read audit's per-day ledger: clean days, resets, missing days.
        add_test(NAME read-audit-cadence-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_read_audit_cadence.py")
        set_tests_properties(read-audit-cadence-selftest PROPERTIES TIMEOUT 120)
        # Pure parts of the test-link determinism check (command extraction,
        # the configure's decision file, the loud skip).
        add_test(NAME link-determinism-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_link_determinism.py")
        set_tests_properties(link-determinism-selftest PROPERTIES TIMEOUT 120)
        # Per-object header dependencies from the Ninja log, for the reuse record.
        add_test(NAME object-deps-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_object_deps.py")
        set_tests_properties(object-deps-selftest PROPERTIES TIMEOUT 120)
        # Test read audit: strace log parsing, path resolution and the diff of
        # measured checkout reads against pulp_test_data declarations.
        add_test(NAME read-audit-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_read_audit.py")
        set_tests_properties(read-audit-selftest PROPERTIES TIMEOUT 120)
        # Per-target codemodel digests in the reuse record: relocation
        # stability and which part moves with which change.
        add_test(NAME codemodel-digest-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_codemodel_digest.py")
        set_tests_properties(codemodel-digest-selftest PROPERTIES TIMEOUT 120)
        # Registrations of executables that embed a per-configure build
        # identity carry the `commit-bound` label a reuse policy keys on.
        add_test(NAME commit-bound-labels-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_commit_bound_labels.py")
        # pluginval lookup survives CMake's doubled app-bundle path.
        add_test(NAME find-pluginval-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_find_pluginval.py")
        set_tests_properties(find-pluginval-selftest PROPERTIES TIMEOUT 120)
        # The commit-bound helpers label catch-discovered tests and write the
        # declarations the reuse record reads (configures a small project).
        add_test(NAME commit-bound-cmake-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_commit_bound_cmake.py")
        set_tests_properties(commit-bound-cmake-selftest PROPERTIES TIMEOUT 300)
        # The two refusals governed-build applies before a lease: a checkout in
        # a temporary directory (it misses the shared ccache on every compile),
        # and a second build into a tree another live build holds.
        add_test(NAME checkout-location-guard-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_checkout_location_guard.py")
        add_test(NAME build-dir-lock-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_build_dir_lock.py")
        set_tests_properties(checkout-location-guard-selftest build-dir-lock-selftest
            PROPERTIES TIMEOUT 120)
        # Pass-marker detection in the Android fixture lane must survive large
        # runner output under pipefail.
        add_test(NAME android-fixture-marker-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_android_fixture_marker.py")
        set_tests_properties(android-fixture-marker-selftest PROPERTIES TIMEOUT 120)
        add_test(NAME pulp-worktree-creation-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_pulp_worktree_creation.py")
        set_tests_properties(pulp-worktree-creation-selftest PROPERTIES TIMEOUT 120)
    endif()

    # Shadow-mode affected-test set the merge-group macos job annotates after
    # its full ctest run (build graph + recorded header deps + ctest inventory).
    add_test(NAME affected-tests-shadow-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_affected_tests_shadow.py")
    set_tests_properties(affected-tests-shadow-selftest PROPERTIES TIMEOUT 120)

    # Runtime spawn edges from the CMake codemodel, shared by the shadow, the
    # reuse replay and the reuse key.
    add_test(NAME spawn-closure-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_spawn_closure.py")
    set_tests_properties(spawn-closure-selftest PROPERTIES TIMEOUT 60)

    # Per-executable source keys over the base's recorded input set (the
    # reuse lane's key manifest), with every always_run reason.
    add_test(NAME executable-keys-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_executable_keys.py")
    set_tests_properties(executable-keys-selftest PROPERTIES TIMEOUT 120)

    # Which dependencies a pin-file change moved on one platform, for the
    # key's dependency_pin reason.
    add_test(NAME dependency-pins-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_dependency_pins.py")
    set_tests_properties(dependency-pins-selftest PROPERTIES TIMEOUT 60)

    # external/lilv is the unmodified upstream release: tree digests against
    # external/lilv/vendored.json, and the checker's own failure cases.
    add_test(NAME vendored-lilv-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/deps/test_verify_vendored_lilv.py")
    set_tests_properties(vendored-lilv-selftest PROPERTIES TIMEOUT 60)

    # The selection over a key manifest: would-skip set, seeded sample, and
    # the tests and build targets left to run, as canonical bytes.
    add_test(NAME executable-selection-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_executable_selection.py")
    set_tests_properties(executable-selection-selftest PROPERTIES TIMEOUT 60)

    # Per-job ccache delta printed by build.yml's "Ccache stats" step. The
    # cumulative `ccache --show-stats` counters belong to the host-shared cache
    # directory, so only the before/after difference describes one job.
    add_test(NAME ccache-job-delta-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_ccache_job_delta.py")
    set_tests_properties(ccache-job-delta-selftest PROPERTIES TIMEOUT 60)

    # Which Windows jobs may store objects in a host's shared ccache: only code
    # already on main writes, everything else reads, and an unset
    # PULP_CCACHE_REMOTE_STORAGE writes nothing.
    add_test(NAME ccache-remote-storage-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_ccache_remote_storage.py")
    set_tests_properties(ccache-remote-storage-selftest PROPERTIES TIMEOUT 60)

    # Queue-cascade guards. A break that reaches main is amplified by the merge
    # queue: every batch inherits it, fails, ejects its innocent entries, and
    # the next batch pays again. These four cover the rules that stop that.
    #
    # ctest-gate-args-selftest pins the event-dependent ctest decisions AND
    # asserts build.yml still calls them, because a decision module that is
    # correct but unreferenced reads exactly like one that works.
    add_test(NAME ctest-gate-args-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_ctest_gate_args.py")
    set_tests_properties(ctest-gate-args-selftest PROPERTIES TIMEOUT 120)

    # ctest-cost-data-selftest pins the trusted cost-data restore: which
    # events may download it and what a partial or hostile archive may do.
    add_test(NAME ctest-cost-data-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_ctest_cost_data.py")
    set_tests_properties(ctest-cost-data-selftest PROPERTIES TIMEOUT 60)

    # build-matrix-contract keeps the macOS leg unconditional (a push to main is
    # the only lane that runs the full macOS suite against main) and compiles
    # every Python heredoc embedded in the workflow's YAML block scalars, where
    # a mis-indented edit still loads as YAML and fails only at job runtime.
    add_test(NAME build-matrix-contract COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_build_matrix_contract.py")
    set_tests_properties(build-matrix-contract PROPERTIES TIMEOUT 120)

    # gate-suite-executed-selftest keeps a receipt-reuse green distinguishable
    # from a real one. Both report through the same `macos` check name.
    add_test(NAME gate-suite-executed-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gate_suite_executed.py")
    set_tests_properties(gate-suite-executed-selftest PROPERTIES TIMEOUT 120)

    # queue-batch-attribute-selftest guards the REFUSAL as hard as the finding:
    # naming the wrong PR sends someone to fix an innocent branch while the real
    # break stays on main.
    add_test(NAME queue-batch-attribute-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_queue_batch_attribute.py")
    set_tests_properties(queue-batch-attribute-selftest PROPERTIES TIMEOUT 120)

    # resolve-classify-base-selftest pins the event-aware classify base and the
    # build.yml wiring around it: push runs never cancel, the reporting aliases
    # and Windows gates skip cache-warming pushes, and classify runs one resolved
    # Python 3.11.
    add_test(NAME resolve-classify-base-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_resolve_classify_base.py")
    set_tests_properties(resolve-classify-base-selftest PROPERTIES TIMEOUT 120)

    # base-poison-detector-selftest pins what may and may not be called proof
    # that `main` itself is carrying a failure. A wrong `poisoned` pauses the
    # whole merge queue, and the two tempting rules are both unsafe: a failure
    # shared across batches cannot distinguish a red base from one entry that
    # breaks every batch it joins, and a failure naming no test is as easily a
    # link error as an infrastructure fault. It also asserts a workflow actually
    # invokes the detector, because a correct rule nothing runs reads exactly
    # like one that works -- which is how the designated push lane went 58 runs
    # without producing a single observation.
    add_test(NAME base-poison-detector-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_base_poison_detector.py")
    set_tests_properties(base-poison-detector-selftest PROPERTIES TIMEOUT 120)
    # Merge-queue circuit breaker: the PULP_QUEUE_BREAKER state, which groups
    # it fails pre-VM, the trusted queue-unblock override, fail-open on
    # unreadable input, and the classify/notify wiring in build.yml.
    add_test(NAME queue-breaker-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_queue_breaker.py")
    set_tests_properties(queue-breaker-selftest PROPERTIES TIMEOUT 60)

    # ODR macro-gated-header guard. A macro-gated inline/template function in a
    # header, plus a TU that redefines that macro, is an ODR violation a Release
    # lane provably CANNOT see: at -O3 each TU inlines its own copy so the A/B
    # test appears to work, and Release is green by construction.
    #
    # `.shipyard/config.toml` states this class is "Guarded by
    # tools/scripts/test_odr_macro_gated_headers.py". Until this registration
    # that script ran NOWHERE — not a ctest, not a workflow, not check-docs.sh —
    # so the claim was true of the file's existence and false of its execution.
    # The only live enforcement was the Shipyard mac lane's Debug build, which is
    # `backend = local` and so yields the signal only on hosts big enough to
    # finish it; on a small one the class simply goes unchecked. A static check on
    # the required gate makes the enforcement host-independent, which is what the
    # config always implied. Stdlib-only and runs on Python 3.9, so it carries no
    # false-green risk on the required macOS hosts.
    add_test(NAME odr-macro-gated-headers COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_odr_macro_gated_headers.py")
    set_tests_properties(odr-macro-gated-headers PROPERTIES TIMEOUT 120)

    # Shared source-tree traversal used by the Python guard scripts. A walk from
    # the repository root reads build directories, fetched dependency sources,
    # and agent tool directories that hold complete checkouts of other branches,
    # so a guard walking it can report a violation belonging to a different
    # tree. The scan prunes those; this test plants a decoy in each shape and
    # asserts none of them is read.
    add_test(NAME repo-source-scan COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_repo_source_scan.py")
    set_tests_properties(repo-source-scan PROPERTIES TIMEOUT 120)

    # ParamInfo designated-initializer order. Clang accepts out-of-order
    # designators and GCC rejects them, so an out-of-order initializer passes
    # every macOS gate and then fails both Linux legs of the release CLI build,
    # which stops the release from publishing. Every gate in this repo that
    # could see it is Clang, so the static check is the only host-independent
    # enforcement. Stdlib-only.
    add_test(NAME param-designator-order COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_param_designator_order.py")
    set_tests_properties(param-designator-order PROPERTIES TIMEOUT 120)

    # CTest manifests parse. Most of test/cmake/ sits behind an option(), and a
    # manifest guarded by one that no lane enables alongside PULP_BUILD_TESTS=ON
    # is never read — so a syntax error in it is invisible. Four Scene3D
    # manifests carried an unbalanced paren on main for eight weeks that way.
    # Parses each file under `if(FALSE)` via `cmake -P`, so no project context is
    # needed; about a second for the whole tree.
    add_test(NAME cmake-manifest-parse COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_cmake_manifest_parse.py")
    set_tests_properties(cmake-manifest-parse PROPERTIES TIMEOUT 120)

    # One command, two TIMEOUT budgets. Registering a command twice is fine and
    # deliberate here -- a second catch_discover_tests() re-registers a tagged
    # subset under a prefix so a lane can select it by label, and 32 pairs do
    # that -- but both registrations then run, and the TIGHTER budget is the one
    # that decides whether the required gate is green. A `foreach` with
    # string(REPLACE ...) assembles the name from parts, so the duplicate that
    # cost this is invisible to a grep for the name being added. Reads an
    # already-configured build, so it sees names no literal search can find.
    add_test(NAME ctest-duplicate-registration COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_ctest_duplicate_registration.py"
        --build-dir "${CMAKE_BINARY_DIR}")
    set_tests_properties(ctest-duplicate-registration PROPERTIES TIMEOUT 120)

    # The other half of the check above. That one rejects one command held to two
    # budgets and says nothing about whether the budget in force is big enough;
    # this carries the measured cost of the tests that run in minutes and fails
    # when a declared budget falls under 3x it -- including when it is absent
    # altogether, which is how a test ends up on the 120s lane default nobody
    # chose for it. Also reads an already-configured build.
    add_test(NAME ctest-measured-budgets COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_ctest_measured_budgets.py"
        --build-dir "${CMAKE_BINARY_DIR}")
    set_tests_properties(ctest-measured-budgets PROPERTIES TIMEOUT 120)

    # Scheduling half of the same picture: the tests measured as long carry a
    # COST so ctest starts them first, and every Chrome-launching test shares
    # the `browser` lock instead of RUN_SERIAL, so neither shape can reappear
    # as a serial tail at the end of the gate's test step.
    set(_pulp_scheduling_contract_absent_args "")
    if(NOT _pulp_unix_selftests_registered)
        list(APPEND _pulp_scheduling_contract_absent_args
            "--not-registered=reuse-record-selftest")
    endif()
    add_test(NAME ctest-scheduling-contract COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_ctest_scheduling_contract.py"
        --build-dir "${CMAKE_BINARY_DIR}"
        ${_pulp_scheduling_contract_absent_args})
    set_tests_properties(ctest-scheduling-contract PROPERTIES TIMEOUT 120)

    # CoreMIDI endpoints are server-global, so every suite that creates them
    # must hold the shared pulp_coremidi lock or two of them race in parallel
    # ctest. Reads an already-configured build.
    add_test(NAME ctest-coremidi-lock-contract COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_ctest_coremidi_lock.py"
        --build-dir "${CMAKE_BINARY_DIR}")
    set_tests_properties(ctest-coremidi-lock-contract PROPERTIES TIMEOUT 120)

    # Live-build check: reports a governed build running in THIS checkout, which
    # Shipyard's local mac backend does by design. Its one job is to tell a live
    # marker from the one a killed build necessarily leaves behind, so the test
    # asserts both directions — a presence-keyed check would pass a one-way test
    # while warning on every dead build until nobody reads it. Pure Python, no
    # lease store, no build.
    add_test(NAME live-build-check-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_live_build_check.py")
    set_tests_properties(live-build-check-selftest PROPERTIES TIMEOUT 120)

    # The advisory Vellum watch-event hint. Two things can rot independently:
    # it can stop firing when an event IS owed (and the discovery goes back to
    # costing a CI round trip), and it can start firing when one is not — which
    # on a base-sensitive provenance checker means a false red on a required
    # gate's surface. Both directions are asserted, in throwaway git repos
    # seeded from this checkout's real acceptance artefact. No network.
    add_test(NAME vellum-watch-preflight-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_vellum_watch_preflight.py" --parallel)
    set_tests_properties(vellum-watch-preflight-selftest PROPERTIES TIMEOUT 300)

    # Combined installer graph: fake the macOS signing/package tools and inspect
    # the generated Distribution XML. This pins unique plugin+format package IDs
    # and the multi-plugin nested outline without using credentials or bundles.
    if(APPLE)
        add_test(NAME combined-installer-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_build_combined_installer.py")
        # Three idle runs measured 22.56-22.94s after the heartbeat helper
        # stopped waiting on its cancelled sleep. Keep more than 2x headroom
        # for ordinary host load.
        set_tests_properties(combined-installer-selftest PROPERTIES TIMEOUT 90 COST 45)
        # Product projection over the shared recipe: a current exact Forge
        # build contributes only Modular AU/VST3/CLAP/Standalone, and the
        # expanded-package check rejects sibling Forge product bundles.
        add_test(NAME forge-modular-release-package-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/examples/forge-modular/test_release_package.py")
    endif()

    # An Info.plist template reachable by a format helper but absent from the
    # SDK install list does not error — PulpPluginFormats selects with
    # `elseif(EXISTS ...)`, so the helper falls through and consumer builds get
    # bundles with an empty CFBundleIdentifier. Pure text comparison, so it runs
    # everywhere rather than only on Apple.
    add_test(NAME sdk-plist-templates-installed COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_sdk_plist_templates_installed.py")

    # TART_HOME resolution: the Tart VM store is a per-host value, so the VM
    # tooling must read it from the host (env, else the tartci profile) and hard
    # error otherwise. A repo-side default is wrong on some host and wrong
    # silently — `tart list` against the wrong store is an empty list, not an
    # error, so the stray-VM reaper would report success while reaping nothing.
    add_test(NAME tart-home-resolution COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_tart_home_resolution.py")

    # Fleet runner policy: pin the Actions runner without auto-update, keep
    # system tools ahead of Homebrew, isolate Rust state under each runner, and
    # refuse recovery while a Worker is active.
    add_test(NAME fleet-runner-policy-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/fleet/test_fleet_lib.py")

    # Fleet remote probe: a non-login ssh shell gets a minimal PATH that omits
    # ~/.local/bin, so `ssh host 'command -v <tool>'` reports an installed tool
    # as MISSING, and `command -v` answers with the shell's opinion of a name
    # (a whence/hook.sh function resolves regardless of PATH). The probe scans
    # PATH for an executable FILE and refuses to report absence when any of its
    # self-checks fail. These tests pin that refusal.
    add_test(NAME fleet-remote-probe-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/fleet/test_probe_remote.py")

    # Planning-gitlink guard: reject an accidental `planning` submodule pointer
    # bump (a `git reset --hard` + `git add -A` re-staging the drifted gitlink);
    # a deliberate re-pin passes with a `Planning-Bump:` trailer.
    add_test(NAME planning-gitlink-guard-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_planning_gitlink_guard.py")

    # Gate substrate: the trailer collection and glob matching every gate
    # shares. test_gates.py re-exports this module's TestCase classes by name,
    # so a class added here is invisible to CI until that import list is also
    # updated; registering the file directly covers it either way.
    add_test(NAME gate-common-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gate_common.py")

    # The configure-only allowance gate hosts keep for the generated test
    # manifests: a governed configure in a temporary tree under the checkout,
    # removed afterwards, that refuses any compile.
    add_test(NAME configure-only-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_configure_only.py")

    # Every enforcing lint block in gates.sh must set the failure flag: a block
    # that reports and falls through lets a red lint pass the whole gate.
    add_test(NAME gates-sh-fail-flag-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gates_lint_blocks.py")

    add_test(NAME python-test-entrypoint-lint-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_python_test_entrypoint_lint.py")

    # The bypass trailers that withhold a release tag, classified through the
    # same parse the pre-merge gates use. A tag that is withheld by a trailer
    # nobody declared reports nothing at all, so this failure mode has no other
    # observer; the shell half runs auto-release.yml's own step body.
    add_test(NAME release-trailer-guard-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_release_trailer_guard.py")

    # Runner-selector resolution for build.yml, including the workflow lines
    # the script reads back.
    add_test(NAME resolve-runs-on-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_resolve_runs_on.py")
    add_test(NAME resolve-runs-on-extra-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_resolve_runs_on_extra.py")

    # Runner-topology guard: pure reconciliation logic (label matching, the
    # black-hole / offline / ephemeral-idle distinction, contract drift) plus a
    # well-formedness check of the shipped routing contract. No network — the
    # live-fleet half runs on a schedule in runner-topology-check.yml, since
    # that invariant breaks with no commit involved.
    add_test(NAME runner-topology-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_runner_topology_check.py")
    # Offline reachability of every lane against the checked-in
    # advertised-labels snapshot (declared supply), plus routing-override
    # validation. The clock is pinned inside the test; live expiry is enforced
    # by the hourly sweep, never by a ctest that would redden unrelated PRs.
    add_test(NAME runner-topology-static-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_runner_topology_static.py")
    add_test(NAME bookkeeping-issue-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_bookkeeping_issue.py")
    set_tests_properties(bookkeeping-issue-selftest PROPERTIES TIMEOUT 60)
    # Snapshot regeneration/freshness against a fake tartci checkout: profiles
    # are discovered by glob, so adding or removing a machine needs no edit here.
    add_test(NAME fleet-snapshot-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_fleet_snapshot.py")
    # Every host the protected macOS gate downloads from must be in tartci's
    # egress-relay contract (checked-in copy); a missing one fails every gate
    # job at once. Offline: the hourly sweep compares the copy with tartci.
    if(Python3_VERSION VERSION_GREATER_EQUAL 3.11)
        add_test(NAME relay-contract-hosts COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/relay_contract_check.py")
        add_test(NAME relay-contract-hosts-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_relay_contract_check.py")
    endif()
    add_test(NAME native-intel-runner-group-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_verify_native_intel_runner_group.py")
    add_test(NAME linux-runner-group-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_verify_linux_runner_group.py")
    if(UNIX)
        add_test(NAME native-intel-runner-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_native_intel_runner.py")
        add_test(NAME portable-ci-timeout-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_run_with_timeout.py")
    endif()
    # Pure Python against a recorded host observation; runs on every host.
    add_test(NAME proxmox-host-watch-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_proxmox_host_watch.py")
    # Drives the supervisor against fake qm/gh/ssh, so it runs on any Unix host.
    if(UNIX)
        add_test(NAME proxmox-ephemeral-windows-runner-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_proxmox_ephemeral_runner_windows.py")
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_test(NAME proxmox-ephemeral-linux-runner-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_proxmox_ephemeral_runner_linux.py")
        add_test(NAME proxmox-ephemeral-linux-reaper-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_proxmox_ephemeral_reap_linux.py")
        add_test(NAME proxmox-ci-host-network-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_configure_proxmox_ci_network.py")
        add_test(NAME proxmox-ci-host-health-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/ci/test_proxmox_host_health.py")
    endif()

    # Silent-revert guard: reject a push whose diff byte-exactly restores the
    # pre-landing bytes of every file a recent commit changed. Includes a replay
    # of the real shape from this repo's own history; that half self-skips on a
    # shallow clone where the commits are absent.
    add_test(NAME silent-revert-guard-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_silent_revert_guard.py")

    # GPU resource-lock policy: a suite that stands up a real Dawn/Metal device
    # must serialize on RESOURCE_LOCK pulp_gpu. Reads the test manifests only —
    # no GPU, no configure — so it runs on every host, including the GPU-off
    # builds where the guarded suites are not even registered. That matters:
    # a missing lock shows up as an intermittent short readback on somebody
    # else's unrelated PR, which is exactly the signal nobody attributes here.
    add_test(NAME gpu-test-resource-locks COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_test_resource_locks.py")
    # Realtime worker-pool lock policy: a suite that starts a graph worker pool
    # serializes on RESOURCE_LOCK pulp_realtime_worker_pool, because its
    # workers spin at realtime priority and starve every normal-priority test
    # running beside them. Manifest-only, like the GPU policy above.
    add_test(NAME realtime-pool-resource-locks COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_realtime_pool_resource_locks.py")
    add_test(NAME gpu-audio-provider-identity-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_audio_provider_identity.py")
    add_test(NAME gpu-audio-p2-campaign-contract-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_audio_p2_campaign.py")
    add_test(NAME gpu-audio-p2-host-preflight-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_audio_p2_host_preflight.py")
    add_test(NAME gpu-audio-comparator-v2-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_audio_comparator_v2.py")
    add_test(NAME gpu-provenance-hydration-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_hydrate_gpu_provenance_commits.py")

    # The sibling suite mocks subprocess wholesale, so it proves the candidate
    # order and the fall-through without ever asking git whether those refs
    # resolve. This drives real git against genuinely shallow clones in the two
    # shapes production produces -- an absent refs/pull/<n>/merge, and a
    # merge-queue branch deleted while its own run is still going -- and also
    # asserts an unreachable commit still fails closed.
    add_test(NAME gpu-provenance-hydration-real-git-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_hydrate_real_git.py")

    # The GPU acceptance verifiers' blob lookups feed `git hash-object
    # --stdin-paths` from a file; a pipe-fed request can deadlock against git
    # under macOS pipe-memory pressure. Driven against a git that answers
    # before it reads, with the degraded pipe's polling behaviour.
    add_test(NAME git-stdin-pipe-deadlock-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_git_stdin_pipe_deadlock.py")

    # The handoff ledger pins a revision, blob, and tree per referenced path, so
    # any commit touching a pinned path stales rows far from the edit. This
    # covers the generator that owns those identities and the drift check that
    # names the repair, including regeneration being a byte-identical no-op.
    add_test(NAME gpu-handoff-provenance-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_handoff_provenance.py")
    # Derivation shells out to Git once per pinned path, so the suite runs for
    # tens of seconds on an idle host and longer under a parallel ctest. The
    # default per-test budget is close enough to that to flake the required
    # gate on timing alone.
    set_tests_properties(gpu-handoff-provenance-selftest PROPERTIES TIMEOUT 300)

    # The pin-freshness guard decides which changes to the ledger are the
    # generator's and which are a human's, and both of its answers can fail
    # silently: too permissive and the re-pin collisions come back, too strict
    # and an editorial edit or an ownership-projection correction becomes
    # unlandable. Its own cover is the only thing that distinguishes them, and
    # it runs from gates.sh and the pre-push hook rather than a required CI
    # job. It shipped unregistered once, which meant it existed without ever
    # executing.
    add_test(NAME gpu-handoff-pin-freshness-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_handoff_pin_freshness.py")

    # Closed-schema and semantic negative controls for the shared GPU health
    # envelope. This is intentionally GPU-free so every platform proves the
    # contract even when no real adapter is available.
    add_test(NAME gpu-health-contract-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_health_contract.py")
    add_test(NAME gpu-health-read-contract-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_health_read_contract.py")
    add_test(NAME gpu-probe-acceptance-verifier-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_verify_gpu_probe_acceptance.py")
    add_test(NAME gpu-probe-terminal-recorder-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_probe_acceptance.py")
    add_test(NAME gpu-probe-historical-v1-acceptance COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/verify_gpu_probe_acceptance.py"
        "${CMAKE_SOURCE_DIR}/docs/validation/gpu-probes/m3-a2-real-probes-20260828")
    add_test(NAME gpu-first-visible-acceptance-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_first_visible_a3_acceptance.py")
    add_test(NAME gpu-first-visible-acceptance-v2-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_first_visible_a3_acceptance_v2.py")
    add_test(NAME gpu-first-visible-campaign-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_first_visible_a3_campaign.py")
    add_test(NAME gpu-first-visible-external-adapter-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_first_visible_a3_external_adapter.py")
    set_tests_properties(gpu-first-visible-external-adapter-selftest PROPERTIES
        PROCESSORS 8)
    add_test(NAME gpu-first-visible-role-producers-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_first_visible_a3_role_producers.py")
    # Fifty-one producer runs, each a sealed build driving its own subprocess
    # tree, three at a time. One run mostly waits on its children, so the three
    # together use about 1.6 cores. Two slots declare that, without holding every
    # slot: a full-width reservation cannot start until the rest of the suite
    # drains, which made this test run alone at the end of the gate. COST
    # starts it early. A clean run took 256s at background priority on a busy
    # build host (m5, 2026-12-04), so 300s left no margin and a cut-off run
    # orphaned its fake hosts; 600s is a little over twice that run.
    set_tests_properties(gpu-first-visible-role-producers-selftest PROPERTIES
        PROCESSORS 2
        COST 55
        TIMEOUT 600)
    add_test(NAME gpu-first-visible-trace-producer-overhead-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_first_visible_a3_trace_producer_overhead.py")
    # Both drive the acceptance tooling over whole planted corpora -- the
    # verifier once per structural mutation -- in sequential subprocess work, so
    # wall time tracks user+sys and the default single scheduler slot is already
    # the right one. The budget is what is wrong: with no explicit TIMEOUT they
    # inherit the lane default of 120s, and the verifier ran 67.75s on the
    # required gate and 90.94s locally under load against it. Budgets here are
    # 3x the worst run observed on 2026-09-13, rounded up to the next step.
    add_test(NAME gpu-trace-overhead-acceptance-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_trace_overhead_acceptance.py")
    set_tests_properties(gpu-trace-overhead-acceptance-selftest PROPERTIES
        COST 55
        TIMEOUT 180)
    add_test(NAME gpu-trace-overhead-verifier-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_verify_gpu_trace_overhead_acceptance.py")
    set_tests_properties(gpu-trace-overhead-verifier-selftest PROPERTIES
        TIMEOUT 300)
    # The shared memo the GPU acceptance selftests use for repeated Git reads
    # by full SHA: never HEAD, never a working-tree read, never a failure.
    add_test(NAME git-read-memo-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_git_read_memo.py")
    # Typed, GPU-free negative controls for the DPR experiment evidence
    # envelope. Real trials remain separately gated on A2T trace coverage and
    # A3 budget receipts; this test proves only the portable contract.
    add_test(NAME gpu-dpr-experiment-contract-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_dpr_experiment.py")
    add_test(NAME gpu-dpr-runner-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_dpr_runner.py")
    set_tests_properties(gpu-dpr-runner-selftest PROPERTIES
        PROCESSORS 8
        TIMEOUT 300)
    add_test(NAME gpu-dpr-v2-evidence-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_dpr_v2_evidence.py")
    set_tests_properties(gpu-dpr-v2-evidence-selftest PROPERTIES
        PROCESSORS 8
        TIMEOUT 300)
    add_test(NAME gpu-dpr-pulp-native-adapter-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_dpr_pulp_native_adapter.py")
    if(UNIX)
        add_test(NAME gpu-dpr-web-adapter-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_dpr_web_adapter.py")
    endif()
    add_test(NAME gpu-dpr-inconclusive-receipt-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_verify_gpu_dpr_inconclusive_receipt.py")
    if(APPLE AND PROJECT_IS_TOP_LEVEL)
        add_test(NAME configure-tests-and-examples-both-on
            COMMAND bash
                "${CMAKE_SOURCE_DIR}/test/cmake/test_tests_and_examples_configure.sh"
                "${CMAKE_SOURCE_DIR}")
        set_tests_properties(configure-tests-and-examples-both-on PROPERTIES
            LABELS "cmake;configure"
            TIMEOUT 900)
    endif()
    if(UNIX AND PROJECT_IS_TOP_LEVEL)
        add_test(NAME gpu-health-cpu-only-configure
            COMMAND bash
                "${CMAKE_SOURCE_DIR}/test/cmake/test_gpu_health_cpu_only_configure.sh"
                "${CMAKE_SOURCE_DIR}")
        # This case configures AND builds pulp-tool-gpu-health-model plus
        # pulp-mcp-core from scratch in a temporary tree, so it needs a
        # build-sized budget rather than ctest's per-run default. Every other
        # configure-and-build case here declares one for the same reason
        # (project-package-compile-out and agent-capability-installed-sdk both
        # use 1200).
        # PROCESSORS is a scheduling weight, not a job count: it tells ctest
        # how much of its -j budget this case consumes. The two other
        # configure-and-build cases here declare none, and that is right for
        # them -- they are the only test in their label lane. This one is not:
        # build.yml's default leg runs the unfiltered inventory at -j8, so
        # without a weight ctest is free to schedule seven more tests beside a
        # build that has already taken a governed share of the same host. The
        # weight is the governed share the build itself asks for.
        set_tests_properties(gpu-health-cpu-only-configure PROPERTIES
            LABELS "slow;gpu-health"
            PROCESSORS 8
            TIMEOUT 1200)
    endif()

    # PR-check triage: comparison logic that labels a red PR check as
    # pre-existing-on-main vs regressed-by-this-PR (the "also-red-on-main"
    # diagnostic), plus the CLI's paginated check-run decoding.
    add_test(NAME pr-check-triage-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_pr_check_triage.py")

    # PR flow audit: the bucket classifier that decides whether an open PR is
    # moving, mechanically recoverable, or waiting on a human — including the
    # workflow-condition evaluation that tells a failure at a step which no
    # longer runs for `pull_request` apart from one that still does, and the
    # fail-closed rule that keeps --fix away from anything undetermined.
    add_test(NAME pr-flow-audit-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_pr_flow_audit.py")

    # Decisions contract: assert the shipped .agents/contract.toml is always
    # schema-valid (a broken contract must fail the build, not CI).
    add_test(NAME decisions-contract-validate COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/decisions_contract.py" --mode validate)
    # Self-test: the read surface (surface/list/validate), the external-contributor
    # no-op (non-fleet paths surface nothing), the agent-neutral hint hook, the
    # AGENTS.md + CLAUDE.md pointers, and `--mode probe` against a checked-in
    # `shipyard landing --json` capture (never the live API).
    add_test(NAME decisions-contract-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_decisions_contract.py")

    # Changed-surface selection remains shadow-only. Python 3.11 is required
    # for stdlib tomllib. Ordinary developer configurations run the static
    # policy contract only; the exact inventory check is explicitly enabled by
    # Shipyard's declared target so a different optional feature set cannot be
    # mistaken for inventory drift.
    if(Python3_VERSION VERSION_GREATER_EQUAL 3.11)
        # The policy tables alone, from source: this is also a source-lane
        # test, so it never takes a build-tree argument.
        add_test(NAME changed-surface-policy-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_changed_surface_policy.py")
        # The live-tree inventory check, which reads the build tree, only where
        # Shipyard's target enables it. It is registered in every
        # configuration (bare elsewhere) so the generated script-input and
        # changed-surface family lists, keyed by test name, are the same for
        # the required gate and the Shipyard lane.
        set(_changed_surface_inventory_args)
        if(PULP_CHANGED_SURFACE_INVENTORY_TARGET)
            list(APPEND _changed_surface_inventory_args --build-dir "${CMAKE_BINARY_DIR}")
        endif()
        add_test(NAME changed-surface-policy-inventory COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_changed_surface_policy.py"
            ${_changed_surface_inventory_args})
        add_test(NAME changed-surface-script-families-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_changed_surface_script_families.py")
        # Two cases walk the whole tracked tree for configured reachability,
        # once, shared. The matcher is cached, but hosted runners can still be
        # several times slower than the owner's machine as the script corpus
        # grows; keep the contract bounded without making normal runs brittle.
        set_tests_properties(changed-surface-script-families-selftest PROPERTIES TIMEOUT 300)
        add_test(NAME changed-surface-registration-projection-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_changed_surface_registration_projection.py")
        # The lane runner's own contract: base provisioning and configure-shape
        # comparison, the selected-leg pipeline through every build state, and
        # the per-test failure-set verdict. The runner drives a POSIX lane.
        if(UNIX)
            add_test(NAME changed-surface-runner-selftest COMMAND ${Python3_EXECUTABLE}
                "${CMAKE_SOURCE_DIR}/tools/scripts/test_run_changed_surface_tests.py")
        endif()
        # Every tools/**/test_*.py runs somewhere, or is on the shrinking baseline.
        add_test(NAME unregistered-tests-check COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/unregistered_tests_check.py")
        add_test(NAME unregistered-tests-check-selftest COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_unregistered_tests_check.py")
        # The generated script families in .shipyard/config.toml must match
        # test/ctest_script_inputs/ and the tree. The selector is declared
        # for the macOS target only, and the script-inputs list is written
        # from the macOS configuration.
        if(APPLE)
            pulp_test_retired_in_vellum_mode(changed-surface-script-families-drift _pulp_retired)
            if(NOT _pulp_retired)
                add_test(NAME changed-surface-script-families-drift COMMAND ${Python3_EXECUTABLE}
                    "${CMAKE_SOURCE_DIR}/tools/scripts/changed_surface_script_families.py"
                    --repo-root "${CMAKE_SOURCE_DIR}" --build-dir "${CMAKE_BINARY_DIR}" --check)
                # Diff-scoped like script-test-inputs-drift; see PULP_DIFF_SCOPED there.
                # Strict in a merge group too (the script-inputs check keeps its
                # advisory group run): a change can be fresh on its own branch and
                # stale combined with one already on main, and a stale families
                # file bounds later pull requests' tests wrongly and fails every
                # branch's gates. Diff-scoped drift only: unrelated groups still pass.
                set_tests_properties(changed-surface-script-families-drift PROPERTIES
                    TIMEOUT 120 SKIP_RETURN_CODE 77 PULP_DIFF_SCOPED TRUE
                    ENVIRONMENT PULP_SCRIPT_INPUTS_STRICT=1)
                # gate-inventory: see script-test-inputs-drift.
                set_property(TEST changed-surface-script-families-drift APPEND PROPERTY
                    LABELS gate-inventory)
                # Emit the expected families for the CI failure artifact from
                # this real check only (never from the selftests, which run the
                # same main() on fixtures). See .github/workflows/build.yml.
                if(DEFINED ENV{RUNNER_TEMP} AND NOT "$ENV{RUNNER_TEMP}" STREQUAL "")
                    set_property(TEST changed-surface-script-families-drift APPEND PROPERTY
                        ENVIRONMENT "PULP_FAMILIES_EMIT_DIR=$ENV{RUNNER_TEMP}/changed-surface-families-expected")
                endif()
            endif()
            # A bounded run's base configure is FetchContent-disconnected, so a
            # marked dependency must download only through FetchContent. This
            # configured tree must hold its source, so an absent tree fails.
            add_test(NAME deps-offline-fetch-contract COMMAND ${Python3_EXECUTABLE}
                "${CMAKE_SOURCE_DIR}/tools/deps/audit.py" --offline-fetch-only
                --require-offline-trees --build-dir "${CMAKE_BINARY_DIR}")
            set_tests_properties(deps-offline-fetch-contract PROPERTIES TIMEOUT 60)
        endif()
    endif()

    # Affected-target selector behind the focused `pulp build/dev/loop/test`
    # default: source->target, header->targets through the dependency
    # database, companion tests, add_dependencies and fixture edges, and the
    # fallback-to-all rules, over a synthetic file-API reply. No CMake runs.
    add_test(NAME affected-targets-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_affected_targets.py")

    # Format-baseline diff: exit-code routing (skip vs fail vs diff) and the
    # --diag-dir contract that copies captured validator output out of the temp
    # dir before it is deleted. Runs the validators nowhere — the capture
    # subprocess is mocked — so it needs no plugin bundles or macOS validators.
    add_test(NAME format-baseline-diff-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_format_baseline_diff.py")

    # Advisory macOS jobs must never consume the required merge-gate labels.
    # This validates both the fail-closed resolver and every workflow that uses
    # the advisory selector.
    add_test(NAME advisory-macos-runner-policy COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_advisory_macos_runner_policy.py")

    # DSP vocabulary: derives what pulp::signal exposes by parsing its headers,
    # for anything that has to tell a model or a generator which DSP exists.
    # The parse is regex-based, so a break would shrink the vocabulary silently
    # and its consumers would quietly stop reaching for the SDK -- which has
    # happened. The self-test pins a floor on the totals and on the classes
    # that are actually depended on.
    add_test(NAME dsp-vocabulary-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/test_dsp_vocabulary.py")

    # Version-at-land: single-writer version assignment on main. Drives
    # plan_assignments over throwaway git ranges, asserting it reproduces the
    # same path + conventional-commit heuristic the hand-bump model uses (the
    # live assess_surfaces heuristic, not positive intent trailers), and covers
    # the drain-base / apply_and_push transaction (two concurrent post-merge
    # drains apply a version exactly once, guarded by the Version-Bump-Applied
    # idempotency marker). Needs a working `git`.
    add_test(NAME version-at-land-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_version_at_land.py")
    # Each source-driven case builds a real one-PR git range, and the
    # transaction cases drive concurrent drains through one: sequential git
    # subprocess work, 39.06s on the required gate against the 120s it would
    # otherwise inherit. 3x the worst run observed on 2026-09-13, rounded up.
    # On m1 (quiet host, load 6-23) the same test measured 121.6-123.0s alone,
    # so 250s keeps a 2x margin there.
    # Those are times for one process; the file now splits itself in four
    # (parallel_unittest.py) and takes about a third of them.
    set_tests_properties(version-at-land-selftest PROPERTIES
        TIMEOUT 250)
    add_test(NAME parallel-unittest-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_parallel_unittest.py")

    # The release bot's bump: build.yml's classify step reports whether the
    # exact-generated-bump fast path was taken (run in Bash with a fake
    # verifier), bump_fastpath_report.py counts those reports, and the four
    # advisory workflows skip every job on release/version-bump while every
    # other pull request still runs them and none of their contexts is required.
    add_test(NAME bump-fastpath-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_bump_fastpath.py")

    # Unreleased migration notes: their validation in the index generator and
    # the fold the version-at-land bump runs to key them to the version it
    # assigns. Pure file fixtures in a temporary directory.
    add_test(NAME fold-migration-notes-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_fold_migration_notes.py")

    # A pull request may not add docs/migrations/vX.Y.Z.md by hand; only the
    # version-at-land bump commit adds one. Throwaway git ranges.
    add_test(NAME migration-note-guard-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_migration_note_guard.py")

    # The build-free pre-push stand-in for script-test-inputs-drift: a new
    # script-driven add_test needs a test/ctest_script_inputs/ entry.
    add_test(NAME script-inputs-precheck-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_script_inputs_precheck.py")

    # Its other half: a fragment the push makes stale, recomputed offline.
    add_test(NAME script-inputs-offline-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_script_inputs_offline.py")

    # GitHub's itemTypes-filtered timelineItems connection reports totalCount
    # over EVERY timeline item, so a filtered totalCount reads a never-queued
    # PR as ejected. Fails if any tracked query selects it, and proves the scan
    # reached the known filtered queries.
    add_test(NAME graphql-filtered-count-guard COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_graphql_filtered_count_guard.py")

    # min-OS measurement: --measure/--elf floor derivation over a built binary
    # (magic-byte format detection + Mach-O/ELF/PE/ar readers). The primitive the
    # SDK-consumer sweep calls per artifact.
    add_test(NAME measure-min-os-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_measure_min_os.py")

    # Bundle-architecture gate (G3): the pure arch/signature decision core plus
    # a real thin/fat Mach-O fixture pass (the fixture layer skips when the
    # Apple toolchain is absent). Guards macOS universal builds against a thin
    # embedded dylib or an unsigned raw-lipo fat dylib.
    add_test(NAME check-bundle-architectures-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_check_bundle_architectures.py")

    # FindSkia macOS arch assertion (G3): a real cmake-configure negative test
    # proving the lipo -archs guard FATALs on a wrong-arch Skia archive and
    # passes on a matching one (skips off-macOS / without clang+ar+lipo).
    add_test(NAME findskia-arch-assert-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_findskia_arch_assert.py")

    # Windows ARM64 Skia archives keep their static libraries below an arm64
    # slice directory. This fixture configures CMake's Windows platform without
    # a compiler and proves the slice is selected, while a flat-only fixture
    # stays fail-closed instead of claiming ARM64 support.
    add_test(NAME findskia-windows-arm64-slice-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_findskia_windows_arm64_slice.py")

    # SDK-consumer sweep: the WHAT-builds / WHICH-binaries-measured / HOW-reported
    # decision logic of the turnkey runner that rebuilds every downstream consumer
    # against one installed SDK and checks the min-OS floor propagated.
    add_test(NAME sdk-consumer-sweep-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_sdk_consumer_sweep.py")

    # SDK-consumer update: SDK-pin detection/rewrite across pin forms, per-repo
    # update planning, the buildable-consumer filter, and the publish runbook —
    # the pure logic behind `pulp minos update` / `publish-runbook`.
    add_test(NAME sdk-consumer-update-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_sdk_consumer_update.py")

    # The consumer registry lives in the private `planning` submodule. Both the
    # scripts and the two CTest cases that read it must agree on how its absence
    # is announced, or those cases fail on every checkout that lacks planning.
    add_test(NAME minos-registry-absent-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_minos_registry_absent.py")

    # Skills catalog: docs/reference/skills.md is generated from every skill's
    # SKILL.md frontmatter. This runs in the required gate so adding or renaming a
    # skill without regenerating the catalog (or leaving one with no real
    # description) fails CI with the exact `--write` fix — the catalog can't drift.
    add_test(NAME skills-doc-sync COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/skills_doc_check.py" --check)
    add_test(NAME skills-doc-check-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_skills_doc_check.py")

    # local_diff_cover.sh contracts: config-key consumption, the per-worktree
    # report path, and build-cov mutual exclusion. Fixture-only — it never runs
    # a coverage build. The lock cases spawn real concurrent shells and wait on
    # each other, so this is seconds rather than milliseconds.
    if(UNIX)
        add_test(NAME local-diff-cover-selftest
            COMMAND ${Python3_EXECUTABLE} -m unittest test_local_diff_cover
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tools/scripts")
        set_tests_properties(local-diff-cover-selftest PROPERTIES TIMEOUT 300)

        # The diff-coverage target selector: changed file -> owning CMake
        # targets -> consumers, the no-measurable-line skip, the fall-back to
        # every target, and the one-shot widening from the likely tier. Drives
        # the real helper and script against throwaway repos and hand-written
        # File API replies; no compiler involved.
        add_test(NAME diff-cover-targets-selftest
            COMMAND ${Python3_EXECUTABLE} -m unittest test_diff_cover_targets
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tools/scripts")
        set_tests_properties(diff-cover-targets-selftest PROPERTIES TIMEOUT 180)

        # The two build-directory reapers. Both DELETE directories, so their
        # gates are the thing under test: each builds a throwaway git
        # repository with real worktrees in every state its gate
        # distinguishes, and asserts what survives as hard as what goes.
        # Fixture-only; nothing outside the temporary directory is reachable.
        # clean_build_cov.sh's suite existed but was registered nowhere, so it
        # had never run in CI — a reaper whose guard nothing exercises is the
        # dangerous kind.
        add_test(NAME clean-build-cov-selftest
            COMMAND ${Python3_EXECUTABLE} -m unittest test_clean_build_cov
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tools/scripts")
        set_tests_properties(clean-build-cov-selftest PROPERTIES TIMEOUT 300)

        # Offline discovery of the /design, /import-design and /inspect plug-in
        # commands: reads the plug-in manifest, the command files and the CLI
        # manifest only, so it links no view sources.
        add_test(NAME claude-plugin-command-discovery-selftest
            COMMAND ${Python3_EXECUTABLE} -m unittest test_claude_plugin_command_discovery
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tools/scripts")
        set_tests_properties(claude-plugin-command-discovery-selftest PROPERTIES TIMEOUT 60)

        # The post-merge capability regeneration helper: a planted merge in a
        # throwaway repository must resolve generated conflicts by main's side,
        # refuse source conflicts, and fail on an empty or shrunken diff.
        add_test(NAME regen-agent-capability-after-merge-selftest
            COMMAND ${Python3_EXECUTABLE} -m unittest test_regen_agent_capability_after_merge
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tools/scripts")
        set_tests_properties(regen-agent-capability-after-merge-selftest PROPERTIES TIMEOUT 120)

        # The cutover trial report parser: a planted missing header must land in
        # its capability row, and a log without it must hit no row.
        add_test(NAME cutover-trial-selftest
            COMMAND ${Python3_EXECUTABLE} -m unittest test_cutover_trial
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tools/scripts")
        set_tests_properties(cutover-trial-selftest PROPERTIES TIMEOUT 120)

        # Build-speed measurement. Each suite carries a negative control: a blind
        # dry run must refuse (exit 3) rather than report zero edges, and a value
        # nobody measured must stay unknown instead of reading as 0.
        add_test(NAME build-time-report-selftest
            COMMAND ${Python3_EXECUTABLE} -m unittest test_build_time_report
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tools/scripts")
        set_tests_properties(build-time-report-selftest PROPERTIES TIMEOUT 120)
        add_test(NAME build-speed-scorecard-selftest
            COMMAND ${Python3_EXECUTABLE} -m unittest test_build_speed_scorecard
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tools/scripts")
        set_tests_properties(build-speed-scorecard-selftest PROPERTIES TIMEOUT 120)
        add_test(NAME build-speed-proxies-selftest
            COMMAND ${Python3_EXECUTABLE} -m unittest test_build_speed_proxies
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tools/scripts")
        set_tests_properties(build-speed-proxies-selftest PROPERTIES TIMEOUT 120)
        if(APPLE)
            # host_vitals.sh reads macOS sysctls and BSD stat/date.
            add_test(NAME host-vitals-selftest
                COMMAND bash "${CMAKE_SOURCE_DIR}/tools/scripts/test_host_vitals.sh")
            set_tests_properties(host-vitals-selftest PROPERTIES TIMEOUT 120)
        endif()

        # The one-shot suite measured 107.988 s idle. Three independent class
        # groups preserve all 185 tests while allowing CTest to run setup in parallel.
        # The split runs measured 26.313 s, 29.961 s, and 25.833 s idle.
        # 120 s, the gate's own limit, is four times the slowest measured entry.
        add_test(NAME clean-lane-builds-core-selftest
            COMMAND ${Python3_EXECUTABLE} -m unittest
                test_clean_lane_builds.BuildGuards
                test_clean_lane_builds.ArtifactGuards
                test_clean_lane_builds.LaneGuards
                test_clean_lane_builds.LaneRetentionGuards
                test_clean_lane_builds.RootGuard
                test_clean_lane_builds.Instruments
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tools/scripts")
        set_tests_properties(clean-lane-builds-core-selftest PROPERTIES TIMEOUT 120)
        add_test(NAME clean-lane-builds-removal-selftest
            COMMAND ${Python3_EXECUTABLE} -m unittest
                test_clean_lane_builds.Removal
                test_clean_lane_builds.QuarantineGuards
                test_clean_lane_builds.OptOutGuards
                test_clean_lane_builds.NestedRepositoryGuards
                test_clean_lane_builds.DurabilityGuards
                test_clean_lane_builds.FreshPrState
                test_clean_lane_builds.ObjectIdShape
                test_clean_lane_builds.ArgumentGuards
                test_clean_lane_builds.BuildProvenance
                test_clean_lane_builds.ActingGuards
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tools/scripts")
        set_tests_properties(clean-lane-builds-removal-selftest PROPERTIES TIMEOUT 120)
        add_test(NAME clean-lane-builds-integrity-selftest
            COMMAND ${Python3_EXECUTABLE} -m unittest
                test_clean_lane_builds.LockAndCacheFiles
                test_clean_lane_builds.DurabilityDetails
                test_clean_lane_builds.PlanOutput
                test_clean_lane_builds.TrustedGit
                test_clean_lane_builds.LiveDefaultBranch
                test_clean_lane_builds.LeftoverVetoes
                test_clean_lane_builds.EnrolmentMarker
                test_clean_lane_builds.BoundIdentity
                test_clean_lane_builds.UnfinishedOperations
                test_clean_lane_builds.Interpreter
                test_clean_lane_builds.ReportHygiene
                test_clean_lane_builds.ExecutionBoundary
                test_clean_lane_builds.AncestryOverrides
                test_clean_lane_builds.IndexFlags
                test_clean_lane_builds.NestedLeftovers
                test_clean_lane_builds.DescriptorLiveness
                test_clean_lane_builds.ContentBinding
                test_clean_lane_builds.RootMarkerAndEscaping
                test_clean_lane_builds.Installer
                test_clean_lane_builds.InstrumentFailures
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tools/scripts")
        set_tests_properties(clean-lane-builds-integrity-selftest PROPERTIES TIMEOUT 120)

        add_test(NAME clean-worktree-builds-selftest
            COMMAND ${Python3_EXECUTABLE}
                "${CMAKE_SOURCE_DIR}/tools/scripts/test_clean_worktree_builds.py")
        set_tests_properties(clean-worktree-builds-selftest PROPERTIES TIMEOUT 600)
        # Stages live processes and worktrees on the host it runs on.
        set_property(TEST clean-worktree-builds-selftest APPEND PROPERTY LABELS environment-bound)
        # The driver-link parsers over captured ninja and CMake output; the
        # cases that need a real generator are in confirm-failure-harness.
        add_test(NAME confirm-failure-driver-link-selftest
            COMMAND ${Python3_EXECUTABLE} -m unittest test_confirm_failure_driver_link
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tools/scripts")
        set_tests_properties(confirm-failure-driver-link-selftest PROPERTIES TIMEOUT 60)
        add_test(NAME clean-worktree-planning-selftest
            COMMAND ${Python3_EXECUTABLE} -m unittest test_clean_worktree_planning
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tools/scripts")
        set_tests_properties(clean-worktree-planning-selftest PROPERTIES TIMEOUT 300)
        set_property(TEST clean-worktree-planning-selftest APPEND PROPERTY LABELS environment-bound)

        # The suite feeds process listings to the removal guard and checks that
        # busy worktrees survive while clean idle worktrees are removed.
        add_test(NAME clean-worktrees-selftest
            COMMAND ${Python3_EXECUTABLE} -m unittest test_clean_worktrees
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tools/scripts")
        set_tests_properties(clean-worktrees-selftest PROPERTIES TIMEOUT 600)

        # seed_build_dir.py clones and retargets a warm build dir. Its suite
        # builds a real CMake + Ninja fixture whose executable bakes the source
        # dir in through a -D define (the case a naive retarget gets wrong),
        # seeds worktrees at the same and at a changed commit, and audits the
        # donor (inode + mtime) so a retarget that writes back into it fails.
        # Skips itself off macOS or off APFS; refusals (cross-volume, Makefiles
        # donor, unbuilt donor, busy donor) must leave nothing behind.
        add_test(NAME seed-build-dir-selftest
            COMMAND ${Python3_EXECUTABLE} -m unittest test_seed_build_dir
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tools/scripts")
        set_tests_properties(seed-build-dir-selftest PROPERTIES TIMEOUT 300)
    endif()
    # Tool registry: docs/status/tools.yaml must stay valid (every path and
    # invocation resolves) AND complete (every committed entry point under the
    # swept dirs is registered or excluded), and the CLAUDE.md digest generated
    # from it must be in sync. This is what keeps agents from hand-rolling a
    # script for a job a shipped tool already does.
    # The style write-dedup alias table is DERIVED from the `_apply*Prop`
    # handlers, not maintained by hand: a property may only trust its cached
    # value while nothing sharing its bridge slot has been applied since. If a
    # handler starts writing a different slot and the table is not regenerated,
    # a stale cache entry suppresses a write the widget needs and the page
    # renders wrong with every behavioural test still green. This re-derives the
    # table and fails when it has drifted.
    add_test(NAME style-dedup-table-sync COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/style_dedup_table.py")

    add_test(NAME tools-registry-check COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/tools_registry_check.py" --check)
    add_test(NAME tools-registry-check-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_tools_registry_check.py")
    # CLAUDE.md's ci-routing-digest block is generated from runner_topology.json
    # and the advertised-labels snapshot only (never the workflows, so a
    # workflow-only change cannot redden it); a stale or hand-edited block fails
    # here.
    add_test(NAME ci-routing-digest-check COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/ci_routing_digest.py" --check)
    add_test(NAME ci-routing-digest-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_ci_routing_digest.py")
    add_test(NAME verify-rendered-panel-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_verify_rendered_panel.py")
    # Presence checks over a rendered panel: every one of the five is proved in
    # both directions on a synthetic capture — green on the reference as its
    # own render, red on the same render with one defect painted in. A check
    # nobody has watched fail is not known to be able to fail, which is how
    # several instruments in this area read as clean while measuring nothing.
    # 77 is SKIPPED, not passed: without numpy and Pillow not one of the seeded
    # defects can be painted, and a green tick over a suite that ran nothing is
    # the exact failure this suite exists to rule out.
    add_test(NAME check-panel-presence-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/import-validation/test_check_panel_presence.py")
    set_tests_properties(check-panel-presence-selftest PROPERTIES
        TIMEOUT 300 SKIP_RETURN_CODE 77)

    # The agent-panel gate's own failure classifier. The negative fixture
    # passes by being REFUSED, so which of three verdicts this returns is the
    # only thing between "the clipping gate still fires" and "nobody noticed it
    # stopped". Pure Python, no fixtures, no browser -- so unlike the gate it
    # guards, this one always runs.
    add_test(NAME agent-panel-gate-classifier-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/import-validation/test_check_agent_panel_invariants.py")
    set_tests_properties(agent-panel-gate-classifier-selftest PROPERTIES
        TIMEOUT 120)

    # Fidelity harness: pure-Python diff-core self-test (always runs) +
    # the end-to-end gallery visual regression (skips=77 without binary/Pillow).
    add_test(NAME gallery-diff-selftest
        COMMAND ${Python3_EXECUTABLE} -m unittest test_gallery_visual_diff
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tools/scripts")
    add_test(NAME gallery-visual-regression COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/gallery_regression.py"
        --binary "${CMAKE_BINARY_DIR}/examples/widget-gallery/pulp-widget-gallery"
        --golden-dir "${CMAKE_SOURCE_DIR}/assets/design-system/ink-signal/reference/gallery")
    set_tests_properties(gallery-visual-regression PROPERTIES SKIP_RETURN_CODE 77)

    # Per-primitive visual regression — catches widget-fidelity drift vs the
    # Figma-converged native renders (skips=77 without binary/Pillow/backend).
    add_test(NAME component-visual-regression COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/component_regression.py"
        --binary "${CMAKE_BINARY_DIR}/examples/component-shots/pulp-component-shots"
        --golden-dir "${CMAKE_SOURCE_DIR}/assets/design-system/ink-signal/reference/components")
    set_tests_properties(component-visual-regression PROPERTIES SKIP_RETURN_CODE 77)

    if(PULP_ENABLE_SCENE3D)
        set(PULP_SCENE3D_CMAKE_EXPECT on)
    else()
        set(PULP_SCENE3D_CMAKE_EXPECT off)
    endif()
    add_test(NAME scene3d-cmake-boundary
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scene3d/verify_scene3d_cmake_boundary.py"
            --build-dir "${CMAKE_BINARY_DIR}"
            --expect "${PULP_SCENE3D_CMAKE_EXPECT}")
    set_tests_properties(scene3d-cmake-boundary PROPERTIES
        PASS_REGULAR_EXPRESSION
            "scene3d_cmake_boundary_verified=${PULP_SCENE3D_CMAKE_EXPECT}")
    add_test(NAME scene3d-cmake-boundary-negative-contract
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scene3d/verify_scene3d_cmake_boundary_contract.py"
            --boundary-verifier
            "${CMAKE_SOURCE_DIR}/tools/scene3d/verify_scene3d_cmake_boundary.py"
            --build-dir "${CMAKE_BINARY_DIR}")
    set_tests_properties(scene3d-cmake-boundary-negative-contract PROPERTIES
        PASS_REGULAR_EXPRESSION "scene3d_cmake_boundary_contract_case=valid-current-${PULP_SCENE3D_CMAKE_EXPECT}.*scene3d_cmake_boundary_contract_case=expect-mismatch.*scene3d_cmake_boundary_contract_case=enabled-missing-build-path.*scene3d_cmake_boundary_contract_case=enabled-missing-link-file.*scene3d_cmake_boundary_contract_case=valid-enabled-gpu-off.*scene3d_cmake_boundary_contract_case=enabled-gpu-off-render-target-present.*scene3d_cmake_boundary_contract_case=valid-disabled.*scene3d_cmake_boundary_contract_case=disabled-build-path-present.*scene3d_cmake_boundary_contract_case=disabled-link-file-present.*scene3d_cmake_boundary_contract_case=disabled-target-present.*scene3d_cmake_boundary_contract_verified=true")

endif()

# setup.sh's shared source cache: seeding a re-pinned dependency from a cache
# of a DIFFERENT version that is already on the machine. Drives throwaway
# file:// repos, so it needs no network and touches no real cache.
if(UNIX)
    add_test(NAME setup-source-cache
        COMMAND bash "${CMAKE_SOURCE_DIR}/tools/scripts/test_setup_source_cache.sh")
endif()

# .githooks/post-checkout links the VST3/AudioUnit SDKs into a fresh worktree
# from the shared cache (offline) and warns, without failing the checkout, when
# the cache lacks them.
if(UNIX)
    add_test(NAME post-checkout-sdk-links
        COMMAND bash "${CMAKE_SOURCE_DIR}/tools/scripts/test_post_checkout_sdk_links.sh")
endif()

# setup.sh's shared source cache after a killed priming run: a lock whose owner
# is gone is reclaimed (a live one never is), and a half-populated cache is
# re-fetched rather than trusted. Windows runs it under Git for Windows' bash,
# located from git rather than on PATH, where bash.exe may be WSL's. FindGit
# can resolve any of Git's cmd/, bin/ or mingw64/bin/ copies (configuring from
# Git Bash puts mingw64/bin first), so search bin/ under each ancestor of
# git.exe rather than assuming one layout.
if(UNIX)
    add_test(NAME setup-cache-lock
        COMMAND bash "${CMAKE_SOURCE_DIR}/tools/scripts/test_setup_cache_lock.sh")
    set_tests_properties(setup-cache-lock PROPERTIES TIMEOUT 240)
elseif(WIN32)
    find_package(Git QUIET)
    if(GIT_FOUND)
        get_filename_component(_pulp_git_dir "${GIT_EXECUTABLE}" DIRECTORY)
        set(_pulp_git_bash_hints)
        foreach(_pulp_git_level RANGE 2)
            get_filename_component(_pulp_git_dir "${_pulp_git_dir}" DIRECTORY)
            list(APPEND _pulp_git_bash_hints "${_pulp_git_dir}/bin")
        endforeach()
        find_program(PULP_GIT_BASH bash HINTS ${_pulp_git_bash_hints} NO_DEFAULT_PATH)
        if(PULP_GIT_BASH)
            add_test(NAME setup-cache-lock
                COMMAND "${PULP_GIT_BASH}" "${CMAKE_SOURCE_DIR}/tools/scripts/test_setup_cache_lock.sh")
            set_tests_properties(setup-cache-lock PROPERTIES TIMEOUT 240)
        else()
            message(WARNING "setup-cache-lock not registered: no Git for Windows "
                "bash.exe under ${_pulp_git_bash_hints} (git: ${GIT_EXECUTABLE})")
        endif()
    endif()
endif()
# Catch2 discovery must preserve multi-label lists as one CTest property value.
if(Python3_Interpreter_FOUND)
    add_test(
        NAME cmake-catch-multilabel-properties
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/tools/scripts/test_catch_multilabel_properties.py)
    set_tests_properties(cmake-catch-multilabel-properties PROPERTIES
        LABELS "cmake;ci"
        TIMEOUT 120)

    # Grouped suites (pulp_add_test_suite ... GROUP): one executable, every
    # member discovered under its own labels and properties, and a member
    # whose file tag matches nothing fails the build instead of vanishing.
    add_test(
        NAME cmake-test-group-discovery
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/tools/scripts/test_pulp_test_group.py)
    set_tests_properties(cmake-test-group-discovery PROPERTIES
        LABELS "cmake;ci"
        TIMEOUT 180)

    # The comparator that proves a registration refactor kept every CTest name
    # and property. Its self-check plants a rename, a dropped label, a lost
    # test and an extra one and requires each to be reported.
    add_test(
        NAME ctest-inventory-parity-self-check
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/tools/scripts/ctest_inventory_parity.py self-check)
    set_tests_properties(ctest-inventory-parity-self-check PROPERTIES
        LABELS "cmake;ci"
        TIMEOUT 60)
endif()

include("${CMAKE_CURRENT_LIST_DIR}/tool_script_selftests.cmake")
