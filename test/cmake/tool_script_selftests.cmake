# Self-tests of the Python tools under tools/ (dependency audit, the web-compat
# harness, design-import validation, package tooling, the REAPER smoke
# helpers). Each is self-contained: it reads only the source tree and
# fixtures, so it runs on any configured build.
if(Python3_Interpreter_FOUND)
    # The YAML registry and the runtime's compiled table are two public
    # representations of the same problem contract; check parity in the gate
    # and exercise malformed inputs in the companion self-test.
    add_test(NAME problem-code-registry-check COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/check_problem_codes.py")
    add_test(NAME problem-code-registry-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_check_problem_codes.py")
    set_tests_properties(problem-code-registry-check problem-code-registry-selftest
        PROPERTIES LABELS "tools;selftest" TIMEOUT 120)

    add_test(NAME skia-release-notes-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_skia_release_notes.py")
    set_tests_properties(skia-release-notes-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    # glitch_trace.py: planted click/dropout found at their samples, a clean
    # tone found clean (negative control), and a sample joined to the trace
    # block that rendered it (end to end when trace_processor is installed).
    add_test(NAME audio-glitch-trace-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/audio/test_glitch_trace.py")
    set_tests_properties(audio-glitch-trace-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    # check_android_jni_exports.py: every Kotlin/Java native the Android app
    # declares must be a dynamic export of libpulp.so. Over assembled ELF
    # images: a dropped or hidden native fails and is named, each APK ABI is
    # checked on its own, and finding no natives is an error, never a pass.
    add_test(NAME android-jni-exports-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_check_android_jni_exports.py")
    set_tests_properties(android-jni-exports-selftest PROPERTIES LABELS "tools;selftest;android" TIMEOUT 120)
    # catch_test_name_guard.py: CTest runs each Catch2 case as
    # `<binary> "<name>"`, and Catch2 reads that argument as a test spec. A
    # name starting with `~` is an exclusion, so its entry runs every OTHER
    # case in the binary and never its own; a leading or trailing `*` is a
    # wildcard that pulls in siblings. The selftest proves the scan reads real
    # names (an empty scan is an error, not a pass).
    add_test(NAME catch-test-name-guard COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/catch_test_name_guard.py")
    set_tests_properties(catch-test-name-guard PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME catch-test-name-guard-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_catch_test_name_guard.py")
    set_tests_properties(catch-test-name-guard-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    # gpu_audio_header_vocabulary_guard.py: the installed GPU-audio headers
    # name no backend type (wgpu/WGPU/dawn::). The selftest plants each kind
    # of hit and proves the scan reads the real headers.
    add_test(NAME gpu-audio-header-vocabulary-guard COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/gpu_audio_header_vocabulary_guard.py")
    set_tests_properties(gpu-audio-header-vocabulary-guard PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME gpu-audio-header-vocabulary-guard-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_audio_header_vocabulary_guard.py")
    set_tests_properties(gpu-audio-header-vocabulary-guard-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    # trace_categories_check.py: Pulp's trace categories against a Vellum
    # trace header, by name and order. A reordered, renamed, partial or missing
    # list fails; the shipped Pulp header must parse.
    add_test(NAME trace-categories-check-selftest COMMAND ${Python3_EXECUTABLE} -I
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_trace_categories_check.py")
    set_tests_properties(trace-categories-check-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    # check_perfetto_consumer.py: an image that traces through the Vellum
    # foundation's Perfetto defines no runtime state of its own. A planted
    # muxer, registry or enable-flag definition fails; the image's own
    # template instantiations do not; an unreadable image is an error.
    add_test(NAME perfetto-consumer-check-selftest COMMAND ${Python3_EXECUTABLE} -I
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_check_perfetto_consumer.py")
    set_tests_properties(perfetto-consumer-check-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME graph-stall-guard-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/graph/test_graph_stall_guard.py")
    set_tests_properties(graph-stall-guard-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    # graph_paced_timing_matrix.py: receipt schema, quiet-host refusal before
    # any cell runs, and a planted 90 ms sleep that must register deadline
    # misses against an 85 ms block while the unplanted control stays clean.
    # Uses the in-process reference fixture; needs no C++ build.
    add_test(NAME graph-paced-timing-matrix-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/test_graph_paced_timing_matrix.py")
    # The wall-clock deadline case is registered separately under the
    # `performance` label: its zero-miss negative control fails on a runner
    # busy with concurrent tests (sanitizer lanes), and the rest stay gated.
    set_tests_properties(graph-paced-timing-matrix-selftest PROPERTIES LABELS "tools;selftest;graph" TIMEOUT 120
        ENVIRONMENT "PULP_SELFTEST_SKIP_WALL_CLOCK=1")
    add_test(NAME graph-paced-timing-matrix-wall-clock COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/test_graph_paced_timing_matrix.py"
        MissCounterTest.test_planted_sleep_must_register_misses_and_control_must_not)
    # Alone in a parallel run: its unplanted control counts missed deadlines, and
    # the tests beside it add real ones.
    set_tests_properties(graph-paced-timing-matrix-wall-clock PROPERTIES
        LABELS "tools;selftest;graph;performance" TIMEOUT 120 RUN_SERIAL TRUE)
    # macos_merge_group_bootstrap.sh: the merge-group `macos` verdict. A failed
    # or missing dependency fails closed; a cancelled classify (never given a
    # runner) is classified in-job, and the verdict proceeds on that answer.
    add_test(NAME macos-merge-group-bootstrap-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_macos_merge_group_bootstrap.py")
    set_tests_properties(macos-merge-group-bootstrap-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    # cheap_first_gate.py: build.yml's native matrix starts only after the
    # cheap required checks pass at the head. Only a red check blocks; a
    # pending one waits, and a deadline or unreadable API fails open.
    add_test(NAME cheap-first-gate-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_cheap_first_gate.py")
    set_tests_properties(cheap-first-gate-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    # clock_only_temp_key_guard.py: a test temp path named from a clock reading
    # alone is shared by two concurrent cases that read the same tick. The
    # selftest proves the scan reads real sources (an empty scan is an error).
    add_test(NAME clock-only-temp-key-guard COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/clock_only_temp_key_guard.py")
    set_tests_properties(clock-only-temp-key-guard PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME clock-only-temp-key-guard-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_clock_only_temp_key_guard.py")
    set_tests_properties(clock-only-temp-key-guard-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME gates-named-failures-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gates_named_failures.py")
    set_tests_properties(gates-named-failures-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME gates-rerun-failed-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gates_rerun_failed.py")
    set_tests_properties(gates-rerun-failed-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME gates-preflight-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gates_preflight.py")
    set_tests_properties(gates-preflight-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME gates-gate-host-python-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_gates_gate_host_python.py")
    set_tests_properties(gates-gate-host-python-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME pick-yaml-python-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_pick_yaml_python.py")
    set_tests_properties(pick-yaml-python-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME deps-audit-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/deps/test_audit.py")
    set_tests_properties(deps-audit-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME deps-audit-extra-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/deps/test_audit_extra.py")
    set_tests_properties(deps-audit-extra-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME deps-drift-report-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/deps/test_drift_report.py")
    set_tests_properties(deps-drift-report-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME deps-audit-vellum-drift-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/deps/test_audit_vellum_drift.py" "${CMAKE_SOURCE_DIR}/pulp.lock")
    set_tests_properties(deps-audit-vellum-drift-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120
        RESOURCE_LOCK pulp_python_heavy_selftests)
    add_test(NAME deps-cmake-commands-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/deps/test_cmake_commands.py")
    set_tests_properties(deps-cmake-commands-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME pulp-lock-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/deps/test_pulp_lock.py" "${CMAKE_SOURCE_DIR}/pulp.lock")
    set_tests_properties(pulp-lock-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    # pulp_lock_update.py: release resolution, digest verification, and the
    # all-or-nothing rewrite of pulp.lock and the files that mirror it.
    add_test(NAME pulp-lock-update-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/deps/test_pulp_lock_update.py" "${CMAKE_SOURCE_DIR}/pulp.lock")
    set_tests_properties(pulp-lock-update-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    # vellum-pin-bump.yml structure (secrets only after the download) and the
    # one-open-bump-PR decision in vellum_pin_bump_pr.py.
    add_test(NAME vellum-pin-bump-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_vellum_pin_bump.py")
    set_tests_properties(vellum-pin-bump-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    # vellum-pin-check.yml: main's scripts judge the pulp.lock a pull request
    # proposes, and the evidence reader accepts only that run.
    add_test(NAME vellum-pin-check-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/ci/test_vellum_pin_check.py" "${CMAKE_SOURCE_DIR}/pulp.lock")
    set_tests_properties(vellum-pin-check-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    # bundle_vellum_sdk.py: lock-pinned darwin-arm64 archive verification,
    # safe extraction, staging refusal, and NOTICE merge idempotence.
    add_test(NAME vellum-sdk-bundle-selftest COMMAND ${Python3_EXECUTABLE}
        "tools/scripts/test_bundle_vellum_sdk.py")
    set_tests_properties(vellum-sdk-bundle-selftest PROPERTIES
        LABELS "tools;selftest" TIMEOUT 120 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    # PulpVellumResolve.cmake + bundle_vellum_sdk.py --vellum: configure-time
    # precedence, pinned/latest/explicit selection, checksum refusal, offline
    # errors and PULP_UI=none, against a fake release server.
    add_test(NAME vellum-resolve-selftest COMMAND ${Python3_EXECUTABLE}
        "tools/scripts/test_vellum_resolve.py")
    set_tests_properties(vellum-resolve-selftest PROPERTIES
        LABELS "tools;selftest" TIMEOUT 120 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        ENVIRONMENT "PULP_TEST_CMAKE=${CMAKE_COMMAND}")
    # PulpVellumUiDefault.cmake and release_build_matrix.py: which platforms get
    # their UI from Vellum, from the same two files, and the source default.
    add_test(NAME vellum-ui-default-selftest COMMAND ${Python3_EXECUTABLE}
        "tools/scripts/test_vellum_ui_default.py")
    set_tests_properties(vellum-ui-default-selftest PROPERTIES
        LABELS "tools;selftest" TIMEOUT 120 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        ENVIRONMENT "PULP_TEST_CMAKE=${CMAKE_COMMAND}")
    # vellum_version_gate.py: the pinned Vellum version appears only in pulp.lock.
    add_test(NAME vellum-version-gate COMMAND ${Python3_EXECUTABLE}
        "tools/scripts/test_vellum_version_gate.py")
    set_tests_properties(vellum-version-gate PROPERTIES
        LABELS "tools;selftest" TIMEOUT 120 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    # check_vellum_sdk_staging.py: the release refuses an SDK staging tree
    # without the pulp-vellum headers, library or Pulp::vellum export.
    add_test(NAME vellum-sdk-staging-selftest COMMAND ${Python3_EXECUTABLE}
        "tools/scripts/test_check_vellum_sdk_staging.py")
    set_tests_properties(vellum-sdk-staging-selftest PROPERTIES
        LABELS "tools;selftest" TIMEOUT 120 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    # vellum_suite_lane.py: every suite the in-tree Vellum mode retires as
    # Pulp-UI code has one disposition in test/vellum-suite-lane/manifest.json,
    # and the lane generator respells and refuses as documented.
    add_test(NAME vellum-suite-lane-selftest COMMAND ${Python3_EXECUTABLE}
        "tools/scripts/test_vellum_suite_lane.py")
    set_tests_properties(vellum-suite-lane-selftest PROPERTIES
        LABELS "tools;selftest" TIMEOUT 120 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    add_test(NAME harness-adapters-base-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/harness/tests/test_adapters_base.py")
    set_tests_properties(harness-adapters-base-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME harness-auto-discover-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/harness/tests/test_auto_discover.py")
    set_tests_properties(harness-auto-discover-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME harness-canvas2d-adapter-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/harness/tests/test_canvas2d_adapter.py")
    set_tests_properties(harness-canvas2d-adapter-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME harness-canvas2d-adapter-shim-files-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/harness/tests/test_canvas2d_adapter_shim_files.py")
    set_tests_properties(harness-canvas2d-adapter-shim-files-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME harness-css-adapter-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/harness/tests/test_css_adapter.py")
    set_tests_properties(harness-css-adapter-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME harness-differential-contract-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/harness/tests/test_differential_contract.py")
    set_tests_properties(harness-differential-contract-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120 ENVIRONMENT "PYTHONPATH=${CMAKE_SOURCE_DIR}")
    add_test(NAME harness-evidence-check-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/harness/tests/test_evidence_check.py")
    set_tests_properties(harness-evidence-check-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME harness-html-adapter-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/harness/tests/test_html_adapter.py")
    set_tests_properties(harness-html-adapter-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME harness-html-adapter-element-events-union-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/harness/tests/test_html_adapter_element_events_union.py")
    set_tests_properties(harness-html-adapter-element-events-union-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME harness-rn-adapter-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/harness/tests/test_rn_adapter.py")
    set_tests_properties(harness-rn-adapter-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME harness-status-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/harness/tests/test_status.py")
    set_tests_properties(harness-status-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME harness-validate-test-ref-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/harness/tests/test_validate_test_ref.py")
    set_tests_properties(harness-validate-test-ref-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME harness-verifier-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/harness/tests/test_verifier.py")
    set_tests_properties(harness-verifier-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME harness-verify-report-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/harness/tests/test_verify_report.py")
    set_tests_properties(harness-verify-report-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME harness-yoga-adapter-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/harness/tests/test_yoga_adapter.py")
    set_tests_properties(harness-yoga-adapter-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME import-validation-diff-against-reference-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/import-validation/test_diff_against_reference.py")
    set_tests_properties(import-validation-diff-against-reference-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME import-validation-chrome-gradient-oracle-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/import-validation/test_chrome_gradient_oracle.py")
    set_tests_properties(import-validation-chrome-gradient-oracle-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120 SKIP_RETURN_CODE 77)
    add_test(NAME import-validation-diff-against-reference-regions-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/import-validation/test_diff_against_reference_regions.py")
    set_tests_properties(import-validation-diff-against-reference-regions-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME import-validation-visual-residual-diagnostic-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/import-validation/test_visual_residual_diagnostic.py")
    set_tests_properties(import-validation-visual-residual-diagnostic-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120 SKIP_RETURN_CODE 77 ENVIRONMENT "PYTHONPATH=${CMAKE_SOURCE_DIR}/tools/import-validation")
    add_test(NAME import-validation-importer-differential-registration-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/import-validation/test_importer_differential_registration.py")
    set_tests_properties(import-validation-importer-differential-registration-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME import-validation-score-native-panel-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/import-validation/test_score_native_panel.py")
    set_tests_properties(import-validation-score-native-panel-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME import-validation-text-raster-decomposition-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/import-validation/test_text_raster_decomposition.py")
    set_tests_properties(import-validation-text-raster-decomposition-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120 SKIP_RETURN_CODE 77)
    add_test(NAME import-validation-source-contract-schema-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/import-validation/test_source_contract_schema.py")
    set_tests_properties(import-validation-source-contract-schema-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME import-validation-browser-fidelity-receipt-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/import-validation/test_verify_browser_fidelity_receipt.py")
    set_tests_properties(import-validation-browser-fidelity-receipt-selftest PROPERTIES
        LABELS "tools;selftest" TIMEOUT 120 ENVIRONMENT "PYTHONPATH=${CMAKE_SOURCE_DIR}/tools/import-validation")
    add_test(NAME import-project-import-ir-schema-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/import/test_project_import_ir_schema.py")
    set_tests_properties(import-project-import-ir-schema-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME packages-freshness-check-extra-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/packages/test_freshness_check_extra.py")
    set_tests_properties(packages-freshness-check-extra-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME packages-package-validation-tools-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/packages/test_package_validation_tools.py")
    set_tests_properties(packages-package-validation-tools-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME windows-arm64ec-thunk-tool-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/windows/test_build_arm64ec_stl_thunks.py")
    set_tests_properties(windows-arm64ec-thunk-tool-selftest PROPERTIES
        LABELS "tools;selftest;windows;arm64ec" TIMEOUT 30)
    add_test(NAME windows-arm64ec-provider-validator-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/windows/test_validate_arm64ec_provider.py")
    set_tests_properties(windows-arm64ec-provider-validator-selftest PROPERTIES
        LABELS "tools;selftest;windows;arm64ec" TIMEOUT 30)
    add_test(NAME daw-smoke-reaper-smoke-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/testing/daw-smoke/test_reaper_smoke.py")
    set_tests_properties(daw-smoke-reaper-smoke-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME daw-smoke-reaper-perf-capture-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/testing/daw-smoke/test_reaper_perf_capture.py")
    set_tests_properties(daw-smoke-reaper-perf-capture-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME daw-smoke-sample-region-native-reaper-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/testing/daw-smoke/test_sample_region_native_reaper.py")
    set_tests_properties(daw-smoke-sample-region-native-reaper-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
    add_test(NAME daw-smoke-sample-region-native-smoke-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/testing/daw-smoke/test_sample_region_native_smoke.py")
    set_tests_properties(daw-smoke-sample-region-native-smoke-selftest PROPERTIES LABELS "tools;selftest" TIMEOUT 120)
endif()
