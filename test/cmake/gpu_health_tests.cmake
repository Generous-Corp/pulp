if(TARGET pulp-test-gpu-health-result
        AND TARGET pulp-test-gpu-health-read-result)
    add_test(NAME gpu-health-result COMMAND pulp-test-gpu-health-result)
    set_tests_properties(gpu-health-result PROPERTIES
        LABELS "gpu;gpu-health;contract")

    add_test(NAME gpu-health-read-result COMMAND pulp-test-gpu-health-read-result)
    set_tests_properties(gpu-health-read-result PROPERTIES
        LABELS "gpu;gpu-health;read;contract")
endif()

pulp_test_retired_in_vellum_mode(gpu-health-provider _pulp_retired)
if(TARGET pulp-test-gpu-health-provider AND NOT _pulp_retired)
    add_test(NAME gpu-health-provider COMMAND pulp-test-gpu-health-provider)
    set_tests_properties(gpu-health-provider PROPERTIES
        LABELS "gpu;gpu-health")
    if(PULP_ENABLE_SCENE3D)
        set_tests_properties(gpu-health-provider PROPERTIES
            LABELS "gpu;gpu-health;scene3d-required")
    endif()
endif()

if(Python3_EXECUTABLE)
    add_test(NAME gpu-health-run-attestation
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_health_run_attestation.py")
    # Fail-closed integration coverage: it shells out to the producer and the
    # verifier per case, so the cost is sequential subprocess work rather than
    # anything a second scheduler slot would shorten. 55.59s on the required
    # gate against the 120s lane default it would otherwise inherit; the budget
    # is 3x the worst run observed on 2026-09-13, rounded up.
    set_tests_properties(gpu-health-run-attestation PROPERTIES
        LABELS "gpu;gpu-health;attestation;contract"
        TIMEOUT 180)
endif()

# The product measurement producer is a tooling-only target on the same Apple
# GPU guard that declares it, so resolve it through a generator expression
# rather than if(TARGET): tools/cli/gpu_probe is configured after test/. The
# in-tree Vellum UI mode does not define the native probes, so it retires this.
pulp_test_retired_in_vellum_mode(gpu-dpr-calibration-failure-proof _pulp_retired)
if(APPLE AND NOT IOS AND NOT PULP_IOS AND PULP_ENABLE_GPU AND NOT _pulp_retired
        AND PROJECT_IS_TOP_LEVEL AND Python3_EXECUTABLE)
    add_test(NAME gpu-dpr-calibration-failure-proof
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_dpr_calibration_failure_proof.py"
                "$<TARGET_FILE_DIR:pulp-gpu-dpr-native-measurement>/$<TARGET_FILE_NAME:pulp-gpu-dpr-native-measurement>")
    # It drives the real producer: twenty fresh GPU processes precede the
    # calibration control, so this runs in minutes on dedicated hardware. The
    # `slow` label keeps it off the required gate, which neither builds the
    # producer nor configures PULP_BENCHMARK/PULP_TRACING; the test reports a
    # skip rather than a pass when either premise is absent.
    # The path is spelled in two parts on purpose: CMake 4.5 records a build
    # dependency for TARGET_FILE and reports the test Not Run when the
    # EXCLUDE_FROM_ALL producer is absent, before the script can skip.
    set_tests_properties(gpu-dpr-calibration-failure-proof PROPERTIES
        LABELS "gpu;gpu-dpr;calibration;slow"
        RESOURCE_LOCK pulp_gpu
        SKIP_RETURN_CODE 77
        TIMEOUT 1800)
endif()

if(PULP_ENABLE_INSPECTOR)
function(_pulp_attach_a3_control_build_identity target source_path)
    # The definitions below compile in the commit and the configure time.
    _pulp_declare_commit_bound(${target})
    set(_revision "0000000000000000000000000000000000000000")
    set(_source_blob "0000000000000000000000000000000000000000")
    set(_dirty true)
    find_package(Git QUIET)
    if(GIT_FOUND AND EXISTS "${CMAKE_SOURCE_DIR}/.git")
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" -C "${CMAKE_SOURCE_DIR}" rev-parse HEAD
            OUTPUT_VARIABLE _candidate_revision
            OUTPUT_STRIP_TRAILING_WHITESPACE
            RESULT_VARIABLE _revision_result
            ERROR_QUIET)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" -C "${CMAKE_SOURCE_DIR}"
                    rev-parse "HEAD:${source_path}"
            OUTPUT_VARIABLE _candidate_blob
            OUTPUT_STRIP_TRAILING_WHITESPACE
            RESULT_VARIABLE _blob_result
            ERROR_QUIET)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" -C "${CMAKE_SOURCE_DIR}"
                    status --porcelain=v1 --untracked-files=all
            OUTPUT_VARIABLE _status
            OUTPUT_STRIP_TRAILING_WHITESPACE
            RESULT_VARIABLE _status_result
            ERROR_QUIET)
        if(_revision_result EQUAL 0 AND _blob_result EQUAL 0)
            set(_revision "${_candidate_revision}")
            set(_source_blob "${_candidate_blob}")
        endif()
        if(_status_result EQUAL 0 AND _status STREQUAL "")
            set(_dirty false)
        endif()
    endif()
    string(TIMESTAMP _configured_at_utc "%Y-%m-%dT%H:%M:%SZ" UTC)
    string(SHA256 _build_id
        "${target}|${_revision}|${_source_blob}|${_configured_at_utc}|${CMAKE_GENERATOR}")
    target_include_directories(${target} PRIVATE "${CMAKE_SOURCE_DIR}/test")
    target_compile_definitions(${target} PRIVATE
        PULP_A3_CONTROL_TARGET="${target}"
        PULP_A3_CONTROL_SOURCE_PATH="${source_path}"
        PULP_A3_CONTROL_SOURCE_REVISION="${_revision}"
        PULP_A3_CONTROL_SOURCE_BLOB="${_source_blob}"
        PULP_A3_CONTROL_BUILD_ID="${_build_id}-$<CONFIG>"
        PULP_A3_CONTROL_BUILD_CONFIG="$<CONFIG>"
        PULP_A3_CONTROL_CONFIGURED_AT_UTC="${_configured_at_utc}"
        PULP_A3_CONTROL_GIT_DIRTY="${_dirty}")
endfunction()

add_executable(pulp-test-control-gpu-health-read-executor
    test_control_gpu_health_read_executor.cpp)
target_link_libraries(pulp-test-control-gpu-health-read-executor PRIVATE
    pulp::inspect-runtime pulp::tool-gpu-health-model Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-control-gpu-health-read-executor
    PROPERTIES LABELS "inspect;control;gpu;read")

add_executable(pulp-test-control-gpu-health-provider
    test_control_gpu_health_provider.cpp)
_pulp_attach_a3_control_build_identity(
    pulp-test-control-gpu-health-provider test/test_control_gpu_health_provider.cpp)
target_link_libraries(pulp-test-control-gpu-health-provider PRIVATE
    pulp::inspect-ui-runtime pulp::tool-gpu-health-model Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-control-gpu-health-provider
    PROPERTIES LABELS "inspect;control;gpu;provider;commit-bound")

# The product fixture reads GPU health through the full Standalone control
# composition, which the in-tree Vellum UI mode does not build.
set(_pulp_gpu_health_control_composition "")
if(TARGET pulp-inspect-standalone-runtime)
    get_target_property(_pulp_gpu_health_control_composition
        pulp-inspect-standalone-runtime PULP_CONTROL_STANDALONE_COMPOSITION)
endif()
# The in-tree Vellum UI mode builds the minimal control composition, so it
# reports this suite as pending on the inspector.
pulp_test_retired_in_vellum_mode(pulp-test-control-gpu-health-standalone-product _pulp_retired)
if(APPLE AND NOT IOS AND NOT PULP_IOS AND PULP_ENABLE_GPU AND
        _pulp_gpu_health_control_composition STREQUAL "full" AND NOT _pulp_retired)
    # This manifest is included before the top-level control-shipping helper
    # discovers its private codesign variable. Resolve the test tool here so
    # the exact copied client is always present for the broker's identity gate.
    find_program(_pulp_gpu_health_test_codesign codesign REQUIRED)

    add_executable(pulp-control-gpu-health-standalone-product-fixture
        fixtures/control_gpu_health_standalone_product_fixture.cpp)
    target_link_libraries(pulp-control-gpu-health-standalone-product-fixture PRIVATE
        pulp::inspect-standalone-runtime pulp::standalone)
    target_link_options(pulp-control-gpu-health-standalone-product-fixture PRIVATE
        "LINKER:-dead_strip_dylibs")
    _pulp_cache_control_declarations(
        pulp-control-gpu-health-standalone-product-fixture
        developer-local
        "dev.pulp.gpu/health.read@1;dev.pulp.session/control@1;dev.pulp.trace/session-control@1" FALSE)
    _pulp_configure_control_shipping(
        pulp-control-gpu-health-standalone-product-fixture
        "dev.pulp.test.gpu-health-standalone-product"
        "Pulp GPU Health Standalone Product Fixture")
    _pulp_attach_control_shipping(
        pulp-control-gpu-health-standalone-product-fixture
        pulp-control-gpu-health-standalone-product-fixture Standalone)
    add_custom_command(
        TARGET pulp-control-gpu-health-standalone-product-fixture POST_BUILD
        COMMAND "${_pulp_gpu_health_test_codesign}" --force --sign - --options library
                "$<TARGET_FILE:pulp-control-gpu-health-standalone-product-fixture>"
        COMMAND /bin/chmod 0700
                "$<TARGET_FILE:pulp-control-gpu-health-standalone-product-fixture>"
        COMMAND /bin/chmod 0600
                "$<TARGET_FILE:pulp-control-gpu-health-standalone-product-fixture>.inspector-capabilities.json"
        COMMENT "Ad-hoc signing GPU health Standalone product fixture"
        VERBATIM)

    add_executable(pulp-test-control-gpu-health-standalone-product
        test_control_gpu_health_standalone_product.cpp
        ${CMAKE_SOURCE_DIR}/inspect/src/control_broker_daemon.cpp)
    _pulp_attach_a3_control_build_identity(
        pulp-test-control-gpu-health-standalone-product
        test/test_control_gpu_health_standalone_product.cpp)
    set_target_properties(pulp-test-control-gpu-health-standalone-product PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/a3-product")
    target_include_directories(pulp-test-control-gpu-health-standalone-product PRIVATE
        ${CMAKE_SOURCE_DIR}/inspect/src
        ${CMAKE_SOURCE_DIR}/test)
    target_link_libraries(pulp-test-control-gpu-health-standalone-product PRIVATE
        pulp::inspect-client Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-control-gpu-health-standalone-product PRIVATE
        PULP_CONTROL_GPU_HEALTH_STANDALONE_PRODUCT_FIXTURE="$<TARGET_FILE:pulp-control-gpu-health-standalone-product-fixture>"
        $<$<BOOL:${PULP_SANITIZER}>:PULP_TEST_WITH_SANITIZER=1>)
    add_dependencies(pulp-test-control-gpu-health-standalone-product
        pulp-control-gpu-health-standalone-product-fixture)
    add_custom_command(
        TARGET pulp-test-control-gpu-health-standalone-product POST_BUILD
        COMMAND "${_pulp_gpu_health_test_codesign}" --force --sign -
                "$<TARGET_FILE:pulp-test-control-gpu-health-standalone-product>"
        COMMAND "${CMAKE_COMMAND}" -E copy
                "$<TARGET_FILE:pulp-test-control-gpu-health-standalone-product>"
                "$<TARGET_FILE_DIR:pulp-test-control-gpu-health-standalone-product>/pulp"
        COMMENT "Ad-hoc signing and staging GPU health Standalone product test"
        VERBATIM)
    catch_discover_tests(pulp-test-control-gpu-health-standalone-product
        PROPERTIES
            RESOURCE_LOCK pulp_gpu
            LABELS "inspect\;control\;gpu\;standalone\;product\;commit-bound")
endif()
endif()

# The broker checks the code identity of the CLI and MCP clients it trusts
# (inspect/src/control_broker_daemon.cpp).
pulp_test_spawns(pulp-test-control-gpu-health-standalone-product pulp-cli pulp-mcp)
