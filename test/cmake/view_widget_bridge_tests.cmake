# View widgets, inspector, WidgetBridge, text editor, layout, and visual harness tests.
# Included by test/CMakeLists.txt; keep related test registrations here.

# One executable for this manifest's pulp::view suites. Each member keeps its
# own registration, labels and properties (pulp_add_test_group in
# tools/cmake/PulpTestSuite.cmake); only the binary behind them is shared. A
# suite stays out when it needs a different compile line (param-host-sync and
# the two source-scan suites link no view code) or a custom main
# (pulp-test-visual).
set(_pulp_view_group_libs pulp::view pulp::state pulp::midi)
if(TARGET pulp-render)
    list(APPEND _pulp_view_group_libs pulp::render)
endif()
pulp_add_test_group(pulp-test-group-view-widgets LIBRARIES ${_pulp_view_group_libs})

# The WOFF2 decoder is part of the Skia-backed font registry only; a build
# without Skia (the GPU-off sanitizer lanes) links the stub registry, which
# reports it unavailable. Where Skia is present the decoder must be there, so the
# sealed-WOFF2 case requires it instead of skipping.
if(PULP_HAS_SKIA AND TARGET pulp-test-group-view-widgets)
    target_compile_definitions(pulp-test-group-view-widgets PRIVATE
        PULP_TEST_EXPECTS_WOFF2_DECODER=1)
endif()

# The WidgetBridge cases that recurse until QuickJS's own stack limit trips need
# more native stack than MSVC's 1 MB default, or the process overflows first.
# The web-compat executables get the same headroom on Apple and Linux.
if(MSVC)
    target_link_options(pulp-test-group-view-widgets PRIVATE /STACK:16777216)
endif()

# Platform maturity tests (cursor, focus, IME, context menu, accessibility)
pulp_add_test_suite(pulp-test-platform-maturity GROUP pulp-test-group-view-widgets
    LIBRARIES pulp::view)

# Widget tests
pulp_add_test_suite(pulp-test-widgets GROUP pulp-test-group-view-widgets
    LIBRARIES pulp::view)
pulp_add_test_suite(pulp-test-parameter-edit GROUP pulp-test-group-view-widgets
    LIBRARIES pulp::view pulp::state)
pulp_add_test_suite(pulp-test-param-host-sync LIBRARIES pulp::state INCLUDE_DIRS ${PROJECT_SOURCE_DIR}/core/format/include)
pulp_add_test_suite(pulp-test-midi-binding GROUP pulp-test-group-view-widgets
    LIBRARIES pulp::view pulp::state pulp::midi)
# Widget tests — Label cluster extracted from test_widgets.cpp. Label
# intrinsic_width / intrinsic_height /
# line-height multiplier / line_clamp / measured_height under
# bounded width / baseline_y from text metrics / vertical text
# direction / letter_spacing glyph counting.
pulp_add_test_suite(pulp-test-widgets-label GROUP pulp-test-group-view-widgets
    LIBRARIES pulp::view)
# widget_bridge.hpp must not pull the widget classes into its ~200 consumers.
pulp_add_test_suite(pulp-test-widget-bridge-include-fanout GROUP pulp-test-group-view-widgets
    LIBRARIES pulp::view)
# Hot-reload tests
# Registered twice. The `[slow]` scenarios each wait on file-watcher debounce
# plus filesystem mtime resolution (~1-1.5 sec apiece), so they carry the
# `slow` label that both the required macOS gate and the diff-coverage lane
# exclude. The rest run in milliseconds and stay unlabelled so they reach
# both. Tagging the slow cases rather than the fast ones is deliberate: an
# untagged future case lands on the enforced lane instead of vanishing from it.
pulp_add_test_suite(pulp-test-hot-reload GROUP pulp-test-group-view-widgets
    LIBRARIES pulp::view
    TEST_SPEC "~[slow]"
    PROPERTIES RESOURCE_LOCK hot-reload-file-watcher)
pulp_add_test_suite(pulp-test-hot-reload GROUP pulp-test-group-view-widgets
    LIBRARIES pulp::view
    TEST_SPEC "[slow]"
    TEST_PREFIX "slow::"
    LABELS slow
    PROPERTIES RESOURCE_LOCK hot-reload-file-watcher)

# The model/provider registrations in this owner file are intentionally visible
# when the optional Inspector component is disabled. Inspector-only fixtures in
# the file retain their own PULP_ENABLE_INSPECTOR guard.
include(${CMAKE_CURRENT_LIST_DIR}/gpu_health_tests.cmake)

# Inspector component tests exist only when the optional SDK component is
# present. A gate-off build must not compile inspector implementation sources
# back into its test artifacts.
if(PULP_ENABLE_INSPECTOR)

# Non-GPU inspector helpers. The full inspector-domain suite is GPU-gated
# because it exercises View/Render integration, but these domain helpers are
# plain data/StateStore contracts and should stay covered in CPU-only builds.
pulp_test_retired_in_vellum_mode(pulp-test-inspector-domain-helpers _pulp_retired)
if(NOT _pulp_retired)
    add_executable(pulp-test-inspector-domain-helpers
        test_inspector_domain_helpers.cpp
        ${CMAKE_SOURCE_DIR}/inspect/src/audio_inspector.cpp
        ${CMAKE_SOURCE_DIR}/inspect/src/capabilities.cpp
        ${CMAKE_SOURCE_DIR}/inspect/src/console_capture.cpp
        ${CMAKE_SOURCE_DIR}/inspect/src/editor_url.cpp
        ${CMAKE_SOURCE_DIR}/inspect/src/protocol.cpp
        ${CMAKE_SOURCE_DIR}/inspect/src/state_inspector.cpp)
    target_include_directories(pulp-test-inspector-domain-helpers PRIVATE
        ${CMAKE_SOURCE_DIR}/inspect/include)
    # In the in-tree Vellum UI mode the inspector builds on Vellum's view mirror,
    # spelled through PULP_INSPECT_VELLUM_SPELLING (inspect/CMakeLists.txt).
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        target_link_libraries(pulp-test-inspector-domain-helpers PRIVATE
            pulp::audio pulp::state pulp::runtime pulp::view Catch2::Catch2WithMain)
        target_compile_definitions(pulp-test-inspector-domain-helpers PRIVATE
            PULP_INSPECT_VELLUM_SPELLING=1)
    else()
        target_link_libraries(pulp-test-inspector-domain-helpers PRIVATE
            pulp::audio pulp::canvas pulp::state pulp::runtime pulp::view-core
            Catch2::Catch2WithMain)
    endif()
    catch_discover_tests(pulp-test-inspector-domain-helpers)
endif()

# CPU-only inspector session policy, capability enforcement, and lease tests.
add_executable(pulp-test-inspector-session
    test_inspector_session.cpp
    ${CMAKE_SOURCE_DIR}/inspect/src/authentication.cpp
    ${CMAKE_SOURCE_DIR}/inspect/src/capabilities.cpp
    ${CMAKE_SOURCE_DIR}/inspect/src/main_thread_rpc.cpp
    ${CMAKE_SOURCE_DIR}/inspect/src/protocol.cpp
    ${CMAKE_SOURCE_DIR}/inspect/src/session.cpp)
target_include_directories(pulp-test-inspector-session PRIVATE
    ${CMAKE_SOURCE_DIR}/inspect/include
    ${CMAKE_SOURCE_DIR}/inspect/src)
target_link_libraries(pulp-test-inspector-session PRIVATE
    pulp::canvas pulp::events pulp::runtime Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-inspector-session)

add_executable(pulp-test-inspector-test-input
    test_inspector_test_input.cpp)
target_link_libraries(pulp-test-inspector-test-input PRIVATE
    pulp::inspect-protocol Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-inspector-test-input)

add_executable(pulp-test-control-manifest test_control_manifest.cpp)
target_link_libraries(pulp-test-control-manifest PRIVATE
    pulp::inspect-protocol Catch2::Catch2WithMain)
target_include_directories(pulp-test-control-manifest PRIVATE
    ${CMAKE_SOURCE_DIR}/test)
catch_discover_tests(pulp-test-control-manifest
    PROPERTIES LABELS "inspect;control;manifest")

add_executable(pulp-test-control-protocol test_control_protocol.cpp)
target_link_libraries(pulp-test-control-protocol PRIVATE
    pulp::inspect-protocol Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-control-protocol
    PROPERTIES LABELS "inspect;control;protocol")

add_executable(pulp-test-control-protocol-fuzz
    test_control_protocol_fuzz.cpp)
target_include_directories(pulp-test-control-protocol-fuzz PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(pulp-test-control-protocol-fuzz PRIVATE
    pulp::inspect-protocol Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-control-protocol-fuzz
    PROPERTIES LABELS "inspect;control;protocol;fuzz")

add_executable(pulp-generate-control-protocol-fuzz-corpus
    fuzz/control_protocol_seed_corpus_main.cpp)
target_include_directories(pulp-generate-control-protocol-fuzz-corpus PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/fuzz)
target_link_libraries(pulp-generate-control-protocol-fuzz-corpus PRIVATE
    pulp::inspect-protocol)

if(PULP_ENABLE_FUZZING)
    add_executable(pulp-fuzz-control-protocol
        fuzz/control_protocol_fuzz_target.cpp)
    target_include_directories(pulp-fuzz-control-protocol PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(pulp-fuzz-control-protocol PRIVATE
        pulp::inspect-protocol)
    pulp_fuzz_instrument_target(pulp-fuzz-control-protocol)

    # A scripted UI document (ui.js) evaluated through the widget bridge in a
    # QuickJS realm with no effectful capabilities granted. The smoke keeps a
    # low iteration count: each input builds a fresh realm, so one run costs
    # milliseconds rather than microseconds.
    pulp_add_libfuzzer_target(pulp-fuzz-ui-script
        SOURCES fuzz/ui_script_fuzz_target.cpp
        LIBRARIES pulp::view pulp::format
        CORPUS "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/fuzz/ui-script"
        RUNS 200
        MAX_LEN 16384)
endif()

# One executable for the pulp::inspect-control suites that spawn no fixture and
# carry no codesign step. The signed ones (peer, endpoint, bootstrap, preflight,
# client-connection, health) test the identity of their own binary and stay
# separate.
pulp_add_test_group(pulp-test-group-control-core
    LIBRARIES pulp::inspect-control pulp::inspect-client)

pulp_add_test_suite(pulp-test-control-identity GROUP pulp-test-group-control-core
    LIBRARIES pulp::inspect-control
    LABELS "inspect;control;identity")

add_executable(pulp-test-control-peer test_control_peer.cpp)
target_link_libraries(pulp-test-control-peer PRIVATE
    pulp::inspect-control Catch2::Catch2WithMain)
if(APPLE AND NOT IOS AND NOT PULP_IOS)
    find_program(_pulp_test_codesign codesign REQUIRED)
    # Apple Silicon's linker emits an ad-hoc signature for native executables,
    # but a cross-built x86_64 test binary may be unsigned. This security test
    # intentionally rejects unsigned peers, so sign the fixture explicitly on
    # every macOS architecture instead of weakening the production verifier.
    add_custom_command(TARGET pulp-test-control-peer POST_BUILD
        COMMAND "${_pulp_test_codesign}" --force --sign -
                "$<TARGET_FILE:pulp-test-control-peer>"
        COMMENT "Ad-hoc signing control peer test fixture"
        VERBATIM)
endif()
catch_discover_tests(pulp-test-control-peer
    PROPERTIES LABELS "inspect;control;identity;peer")

add_executable(pulp-test-control-endpoint test_control_endpoint.cpp)
target_link_libraries(pulp-test-control-endpoint PRIVATE
    pulp::inspect-control Catch2::Catch2WithMain)
if(APPLE)
    find_program(_pulp_endpoint_test_codesign codesign REQUIRED)
    add_custom_command(TARGET pulp-test-control-endpoint POST_BUILD
        COMMAND "${_pulp_endpoint_test_codesign}" --force --sign -
                "$<TARGET_FILE:pulp-test-control-endpoint>"
        COMMENT "Ad-hoc signing control endpoint test fixture"
        VERBATIM)
endif()
catch_discover_tests(pulp-test-control-endpoint
    PROPERTIES LABELS "inspect;control;carrier")

pulp_add_test_suite(pulp-test-control-connection-admission GROUP pulp-test-group-control-core
    LIBRARIES pulp::inspect-control
    LABELS "inspect;control;carrier;admission;security")

add_executable(pulp-control-trusted-host-fixture
    control_trusted_host_fixture.cpp)
target_include_directories(pulp-control-trusted-host-fixture PRIVATE
    ${CMAKE_SOURCE_DIR}/test
    ${CMAKE_SOURCE_DIR}/inspect/include)
# Guard direction check: the sanitizer guard decides whether the trusted-host
# launch tests run, so an inverted one is silent both ways. This target carries
# the same PULP_TEST_WITH_SANITIZER wiring, so each lane asserts its own
# direction.
add_executable(pulp-test-control-runtime-closure-sanitizer-guard
    test_control_runtime_closure_sanitizer_guard.cpp)
target_link_libraries(pulp-test-control-runtime-closure-sanitizer-guard PRIVATE
    Catch2::Catch2WithMain)
target_include_directories(pulp-test-control-runtime-closure-sanitizer-guard PRIVATE
    ${CMAKE_SOURCE_DIR}/test)
target_compile_definitions(pulp-test-control-runtime-closure-sanitizer-guard PRIVATE
    $<$<BOOL:${PULP_SANITIZER}>:PULP_TEST_WITH_SANITIZER=1>)
catch_discover_tests(pulp-test-control-runtime-closure-sanitizer-guard)

# Direction check for the AddressSanitizer detector that relaxes the widget
# bridge depth-cap and AU compact-state timing assertions.
add_executable(pulp-test-address-sanitizer-build-guard
    test_address_sanitizer_build_guard.cpp)
target_link_libraries(pulp-test-address-sanitizer-build-guard PRIVATE
    Catch2::Catch2WithMain)
target_include_directories(pulp-test-address-sanitizer-build-guard PRIVATE
    ${CMAKE_SOURCE_DIR}/test)
if(PULP_SANITIZER STREQUAL "address")
    target_compile_definitions(pulp-test-address-sanitizer-build-guard PRIVATE
        PULP_TEST_EXPECT_ASAN=1)
endif()
catch_discover_tests(pulp-test-address-sanitizer-build-guard)

add_executable(pulp-test-control-trusted-host-inventory
    test_control_trusted_host_inventory.cpp)
target_link_libraries(pulp-test-control-trusted-host-inventory PRIVATE
    pulp::inspect-control Catch2::Catch2WithMain)
target_include_directories(pulp-test-control-trusted-host-inventory PRIVATE
    ${CMAKE_SOURCE_DIR}/inspect/src
    ${CMAKE_SOURCE_DIR}/test)
target_compile_definitions(pulp-test-control-trusted-host-inventory PRIVATE
    PULP_CONTROL_TRUSTED_HOST_FIXTURE="$<TARGET_FILE:pulp-control-trusted-host-fixture>"
    PULP_CONTROL_HOST_PREFLIGHT_FIXTURE="$<TARGET_FILE:pulp-control-host-preflight-fixture>"
    $<$<BOOL:${PULP_SANITIZER}>:PULP_TEST_WITH_SANITIZER=1>)
add_dependencies(pulp-test-control-trusted-host-inventory
    pulp-control-trusted-host-fixture
    pulp-control-host-preflight-fixture)

add_executable(pulp-test-control-host-enrollment
    test_control_host_enrollment.cpp)
target_link_libraries(pulp-test-control-host-enrollment PRIVATE
    pulp::inspect-control Catch2::Catch2WithMain)
target_include_directories(pulp-test-control-host-enrollment PRIVATE
    ${CMAKE_SOURCE_DIR}/test)
target_compile_definitions(pulp-test-control-host-enrollment PRIVATE
    PULP_CONTROL_TRUSTED_HOST_FIXTURE="$<TARGET_FILE:pulp-control-trusted-host-fixture>")
add_dependencies(pulp-test-control-host-enrollment
    pulp-control-trusted-host-fixture)
catch_discover_tests(pulp-test-control-host-enrollment
    PROPERTIES LABELS "inspect;control;enrollment;security")

add_executable(pulp-test-control-endpoint-enrollment
    test_control_endpoint_enrollment.cpp)
add_executable(pulp-control-enrollment-host-fixture
    control_enrollment_host_fixture.cpp)
target_link_libraries(pulp-control-enrollment-host-fixture PRIVATE
    pulp::inspect-control)
target_include_directories(pulp-control-enrollment-host-fixture PRIVATE
    ${CMAKE_SOURCE_DIR}/test)
if(APPLE)
    target_link_options(pulp-control-enrollment-host-fixture PRIVATE LINKER:-dead_strip)
endif()
target_link_libraries(pulp-test-control-endpoint-enrollment PRIVATE
    pulp::inspect-control Catch2::Catch2WithMain)
target_include_directories(pulp-test-control-endpoint-enrollment PRIVATE
    ${CMAKE_SOURCE_DIR}/test)
target_compile_definitions(pulp-test-control-endpoint-enrollment PRIVATE
    PULP_CONTROL_ENROLLMENT_HOST_FIXTURE="$<TARGET_FILE:pulp-control-enrollment-host-fixture>")
add_dependencies(pulp-test-control-endpoint-enrollment
    pulp-control-enrollment-host-fixture)
if(APPLE)
    find_program(_pulp_endpoint_enrollment_codesign codesign REQUIRED)
    add_custom_command(TARGET pulp-control-enrollment-host-fixture POST_BUILD
        COMMAND "${_pulp_endpoint_enrollment_codesign}" --force --sign -
                "$<TARGET_FILE:pulp-control-enrollment-host-fixture>"
        COMMENT "Ad-hoc signing control enrollment host fixture"
        VERBATIM)
    add_custom_command(TARGET pulp-test-control-endpoint-enrollment POST_BUILD
        COMMAND "${_pulp_endpoint_enrollment_codesign}" --force --sign -
                "$<TARGET_FILE:pulp-test-control-endpoint-enrollment>"
        COMMENT "Ad-hoc signing control endpoint enrollment test fixture"
        VERBATIM)
endif()
catch_discover_tests(pulp-test-control-endpoint-enrollment
    PROPERTIES LABELS "inspect;control;carrier;enrollment;security")
if(APPLE)
    find_program(_pulp_inventory_test_codesign codesign REQUIRED)
    add_custom_command(TARGET pulp-control-trusted-host-fixture POST_BUILD
        COMMAND "${_pulp_inventory_test_codesign}" --force --sign - --options runtime
                "$<TARGET_FILE:pulp-control-trusted-host-fixture>"
        COMMENT "Ad-hoc hardened-runtime signing trusted host inventory fixture"
        VERBATIM)
endif()
catch_discover_tests(pulp-test-control-trusted-host-inventory
    PROPERTIES LABELS "inspect;control;inventory;security")

add_executable(pulp-control-trusted-host-e2e-fixture
    fixtures/control_trusted_host_e2e_fixture.cpp)
target_link_libraries(pulp-control-trusted-host-e2e-fixture PRIVATE
    pulp::inspect-runtime)
target_include_directories(pulp-control-trusted-host-e2e-fixture PRIVATE
    ${CMAKE_SOURCE_DIR}/test)
add_executable(pulp-test-control-trusted-host-e2e
    test_control_trusted_host_e2e.cpp)
target_link_libraries(pulp-test-control-trusted-host-e2e PRIVATE
    pulp::inspect-client Catch2::Catch2WithMain)
target_include_directories(pulp-test-control-trusted-host-e2e PRIVATE
    ${CMAKE_SOURCE_DIR}/test)
target_compile_definitions(pulp-test-control-trusted-host-e2e PRIVATE
    PULP_CONTROL_TRUSTED_HOST_E2E_FIXTURE="$<TARGET_FILE:pulp-control-trusted-host-e2e-fixture>"
    $<$<BOOL:${PULP_SANITIZER}>:PULP_TEST_WITH_SANITIZER=1>)
add_dependencies(pulp-test-control-trusted-host-e2e
    pulp-control-trusted-host-e2e-fixture)
if(APPLE)
    # -dead_strip_dylibs is load-bearing, not an optimisation. This target is
    # ad-hoc signed with --options library below, and library validation admits
    # only platform-signed or same-Team-ID libraries. An ad-hoc signature has no
    # Team ID, so ANY third-party dylib reaching the link makes the binary
    # unexecutable: dyld refuses it at exec ("different Team IDs") and the
    # process dies before main(). -dead_strip removes unused CODE but never an
    # LC_LOAD_DYLIB entry, so it does not prevent this on its own.
    #
    # That is not hypothetical. pulp::inspect-runtime links pulp::host PUBLIC,
    # which reaches pulp::render and libwgpu_native.dylib. Whether wgpu is
    # present is decided at configure time from the machine-wide FetchContent
    # cache, so the fixture built fine for months and then began dying at exec
    # with no source change - taking every control E2E test that spawns it with
    # it, because a fixture that cannot start never answers its preflight.
    target_link_options(pulp-control-trusted-host-e2e-fixture PRIVATE
        LINKER:-dead_strip LINKER:-dead_strip_dylibs)
    find_program(_pulp_trusted_host_e2e_codesign codesign REQUIRED)
    add_custom_command(TARGET pulp-control-trusted-host-e2e-fixture POST_BUILD
        COMMAND "${_pulp_trusted_host_e2e_codesign}" --force --sign - --options library
                "$<TARGET_FILE:pulp-control-trusted-host-e2e-fixture>"
        COMMENT "Ad-hoc signing raw trusted host E2E fixture"
        VERBATIM)
    add_custom_command(TARGET pulp-test-control-trusted-host-e2e POST_BUILD
        COMMAND "${_pulp_trusted_host_e2e_codesign}" --force --sign -
                "$<TARGET_FILE:pulp-test-control-trusted-host-e2e>"
        COMMENT "Ad-hoc signing raw trusted host E2E test"
        VERBATIM)
endif()
catch_discover_tests(pulp-test-control-trusted-host-e2e
    PROPERTIES LABELS "inspect;control;e2e;t1;security")

# The fixture opens a Pulp view under the motion inspector, which needs the full
# control composition; the in-tree Vellum UI mode reports the block's tests as
# pending.
pulp_tests_retired_in_vellum_mode(_pulp_retired
    pulp-test-control-installed-host-lifecycle control-installed-host-motionless-links-no-motion)
if(TARGET pulp::inspect AND NOT _pulp_retired)
    add_executable(pulp-control-installed-host-e2e-fixture
        fixtures/control_installed_host_e2e_fixture.cpp)
    target_link_libraries(pulp-control-installed-host-e2e-fixture PRIVATE pulp::inspect)
    target_include_directories(pulp-control-installed-host-e2e-fixture PRIVATE
        ${CMAKE_SOURCE_DIR}/test)
    pulp_stage_runtime_dependencies(pulp-control-installed-host-e2e-fixture)
    # The closure carriage under test needs one real runtime library beside the
    # host. A dedicated stand-in keeps the test independent of which GPU
    # runtime (if any) the renderer links.
    add_library(pulp-control-e2e-runtime-dependency SHARED
        fixtures/control_e2e_runtime_dependency.cpp)
    set_target_properties(pulp-control-e2e-runtime-dependency PROPERTIES
        LIBRARY_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:pulp-control-installed-host-e2e-fixture>")
    add_dependencies(pulp-control-installed-host-e2e-fixture pulp-control-e2e-runtime-dependency)
    foreach(_e2e_target pulp-control-installed-host-e2e-fixture pulp-test-control-trusted-host-e2e)
        target_compile_definitions(${_e2e_target} PRIVATE
            PULP_CONTROL_E2E_RUNTIME_DEPENDENCY="$<TARGET_FILE_NAME:pulp-control-e2e-runtime-dependency>")
    endforeach()
    target_compile_definitions(pulp-test-control-trusted-host-e2e PRIVATE
        PULP_CONTROL_INSTALLED_HOST_E2E_FIXTURE="$<TARGET_FILE:pulp-control-installed-host-e2e-fixture>")
    add_dependencies(pulp-test-control-trusted-host-e2e pulp-control-installed-host-e2e-fixture)
    if(APPLE)
        target_link_options(pulp-control-installed-host-e2e-fixture PRIVATE LINKER:-dead_strip)
        add_custom_command(TARGET pulp-control-installed-host-e2e-fixture POST_BUILD
            COMMAND "${_pulp_trusted_host_e2e_codesign}" --force --sign -
                    "$<TARGET_FILE:pulp-control-installed-host-e2e-fixture>"
            COMMENT "Ad-hoc signing installed host closure E2E fixture"
            VERBATIM)
    endif()

    # The same installed host composed without Motion links the view-free
    # archive alone and is signed with library validation, as a broker-launched
    # host is: a Motion, view or Vellum reference fails its link or its launch.
    add_executable(pulp-control-installed-host-motionless-fixture
        fixtures/control_installed_host_motionless_fixture.cpp)
    target_link_libraries(pulp-control-installed-host-motionless-fixture PRIVATE
        pulp::inspect-installed-host-runtime)
    target_include_directories(pulp-control-installed-host-motionless-fixture PRIVATE
        ${CMAKE_SOURCE_DIR}/test)
    target_compile_definitions(pulp-test-control-trusted-host-e2e PRIVATE
        PULP_CONTROL_INSTALLED_HOST_MOTIONLESS_FIXTURE="$<TARGET_FILE:pulp-control-installed-host-motionless-fixture>")
    add_dependencies(pulp-test-control-trusted-host-e2e
        pulp-control-installed-host-motionless-fixture)
    if(APPLE)
        target_link_options(pulp-control-installed-host-motionless-fixture PRIVATE
            LINKER:-dead_strip LINKER:-dead_strip_dylibs)
        add_custom_command(TARGET pulp-control-installed-host-motionless-fixture POST_BUILD
            COMMAND "${_pulp_trusted_host_e2e_codesign}" --force --sign - --options library
                    "$<TARGET_FILE:pulp-control-installed-host-motionless-fixture>"
            COMMENT "Ad-hoc signing Motion-less installed host E2E fixture"
            VERBATIM)
    endif()
    # No Motion or view symbol reaches the Motion-less host; the
    # Motion-composing fixture is the positive control. A sanitizer build loads its compiler runtime from outside the system
    # prefixes, so the load-command check would fail on instrumentation rather
    # than on the host's own closure; the e2e launch skips there for the same
    # reason.
    if(APPLE AND NOT PULP_SANITIZER)
        add_test(NAME control-installed-host-motionless-links-no-motion
            COMMAND ${CMAKE_COMMAND}
                "-DMOTIONLESS=$<TARGET_FILE:pulp-control-installed-host-motionless-fixture>"
                "-DCONTROL=$<TARGET_FILE:pulp-control-installed-host-e2e-fixture>"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_installed_host_motionless.cmake")
        set_tests_properties(control-installed-host-motionless-links-no-motion PROPERTIES
            LABELS "inspect;control;host" TIMEOUT 60)
    endif()

    add_executable(pulp-test-control-installed-host-lifecycle
        test_control_installed_host_lifecycle.cpp)
    target_link_libraries(pulp-test-control-installed-host-lifecycle PRIVATE
        pulp::inspect Catch2::Catch2WithMain)
    catch_discover_tests(pulp-test-control-installed-host-lifecycle
        PROPERTIES LABELS "inspect;control;host;lifecycle")
endif()

pulp_add_test_suite(pulp-test-control-host-router GROUP pulp-test-group-control-core
    LIBRARIES pulp::inspect-control
    LABELS "inspect;control;host;router")

pulp_add_test_suite(pulp-test-control-executor-slot GROUP pulp-test-group-control-core
    LIBRARIES pulp::inspect-control
    LABELS "inspect;control;host;executor;slot")

add_executable(pulp-control-host-bootstrap-fixture
    fixtures/control_host_bootstrap_fixture.cpp)
target_link_libraries(pulp-control-host-bootstrap-fixture PRIVATE
    pulp::inspect-control)

add_executable(pulp-test-control-host-bootstrap
    test_control_host_bootstrap.cpp)
target_compile_definitions(pulp-test-control-host-bootstrap PRIVATE
    PULP_CONTROL_HOST_BOOTSTRAP_FIXTURE="$<TARGET_FILE:pulp-control-host-bootstrap-fixture>")
target_link_libraries(pulp-test-control-host-bootstrap PRIVATE
    pulp::inspect-control Catch2::Catch2WithMain)
add_dependencies(pulp-test-control-host-bootstrap pulp-control-host-bootstrap-fixture)
if(APPLE)
    find_program(_pulp_bootstrap_test_codesign codesign REQUIRED)
    add_custom_command(TARGET pulp-test-control-host-bootstrap POST_BUILD
        COMMAND "${_pulp_bootstrap_test_codesign}" --force --sign -
                "$<TARGET_FILE:pulp-test-control-host-bootstrap>"
        COMMENT "Ad-hoc signing control host bootstrap test fixture"
        VERBATIM)
    add_custom_command(TARGET pulp-control-host-bootstrap-fixture POST_BUILD
        COMMAND "${_pulp_bootstrap_test_codesign}" --force --sign -
                "$<TARGET_FILE:pulp-control-host-bootstrap-fixture>"
        COMMENT "Ad-hoc signing control host bootstrap child fixture"
        VERBATIM)
endif()
catch_discover_tests(pulp-test-control-host-bootstrap
    PROPERTIES LABELS "inspect;control;host;bootstrap;security")

add_executable(pulp-control-host-preflight-fixture
    fixtures/control_host_preflight_fixture.cpp)
target_link_libraries(pulp-control-host-preflight-fixture PRIVATE
    pulp::inspect-control)
target_include_directories(pulp-control-host-preflight-fixture PRIVATE
    ${CMAKE_SOURCE_DIR}/test)
if(APPLE)
    target_link_options(pulp-control-host-preflight-fixture PRIVATE LINKER:-dead_strip)
endif()

add_executable(pulp-test-control-host-preflight
    test_control_host_preflight.cpp)
target_compile_definitions(pulp-test-control-host-preflight PRIVATE
    PULP_CONTROL_HOST_PREFLIGHT_FIXTURE="$<TARGET_FILE:pulp-control-host-preflight-fixture>")
target_link_libraries(pulp-test-control-host-preflight PRIVATE
    pulp::inspect-control Catch2::Catch2WithMain)
add_dependencies(pulp-test-control-host-preflight pulp-control-host-preflight-fixture)
if(APPLE)
    # Same library-validation contract as the trusted-host fixture above: both
    # of these are ad-hoc signed with --options library, so neither may carry a
    # third-party dylib. They link the narrower pulp::inspect-control today and
    # are not currently affected, but the signing choice is what creates the
    # hazard, so the guard belongs with it rather than with the symptom.
    target_link_options(pulp-test-control-host-preflight PRIVATE
        LINKER:-dead_strip_dylibs)
    target_link_options(pulp-control-host-preflight-fixture PRIVATE
        LINKER:-dead_strip_dylibs)
    find_program(_pulp_preflight_test_codesign codesign REQUIRED)
    add_custom_command(TARGET pulp-test-control-host-preflight POST_BUILD
        COMMAND "${_pulp_preflight_test_codesign}" --force --sign - --options library
                "$<TARGET_FILE:pulp-test-control-host-preflight>"
        COMMENT "Ad-hoc signing control host preflight test fixture"
        VERBATIM)
    add_custom_command(TARGET pulp-control-host-preflight-fixture POST_BUILD
        COMMAND "${_pulp_preflight_test_codesign}" --force --sign - --options library
                "$<TARGET_FILE:pulp-control-host-preflight-fixture>"
        COMMENT "Ad-hoc signing control host preflight child fixture"
        VERBATIM)
endif()
catch_discover_tests(pulp-test-control-host-preflight
    PROPERTIES LABELS "inspect;control;host;preflight;security")

pulp_add_test_suite(pulp-test-control-carrier GROUP pulp-test-group-control-core
    LIBRARIES pulp::inspect-control
    LABELS "inspect;control;carrier;security")

if(APPLE AND NOT IOS AND NOT PULP_IOS)
    add_executable(pulp-control-broker-crash-fixture
        fixtures/control_broker_crash_fixture.cpp
        ${CMAKE_SOURCE_DIR}/inspect/src/control_broker_daemon.cpp)
    target_include_directories(pulp-control-broker-crash-fixture PRIVATE
        ${CMAKE_SOURCE_DIR}/inspect/src)
    target_link_libraries(pulp-control-broker-crash-fixture PRIVATE
        pulp::inspect-control)
    # The installed Standalone control host serves GPU health only when its
    # control runtime holds the full composition (inspect/CMakeLists.txt).
    get_target_property(_pulp_installed_control_composition
        pulp-inspect-standalone-runtime PULP_CONTROL_STANDALONE_COMPOSITION)
    if(_pulp_installed_control_composition STREQUAL "full")
        set(_pulp_installed_control_gpu_health 1)
    else()
        set(_pulp_installed_control_gpu_health 0)
    endif()
    # Where the UI comes from Vellum the runtime holds the contract composition,
    # and the installed host also declares session control and a parameter
    # gesture (root CMakeLists.txt).
    if(_pulp_installed_control_composition STREQUAL "contract")
        set(_pulp_installed_control_contract 1)
    else()
        set(_pulp_installed_control_contract 0)
    endif()
    add_executable(pulp-test-control-broker-daemon
        test_control_broker_daemon.cpp
        ${CMAKE_SOURCE_DIR}/inspect/src/control_broker_daemon.cpp)
    target_include_directories(pulp-test-control-broker-daemon PRIVATE
        ${CMAKE_SOURCE_DIR}/inspect/src
        ${CMAKE_SOURCE_DIR}/test)
    target_link_libraries(pulp-test-control-broker-daemon PRIVATE
        pulp::inspect-client Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-control-broker-daemon PRIVATE
        PULP_CONTROL_TRUSTED_HOST_E2E_FIXTURE="$<TARGET_FILE:pulp-control-trusted-host-e2e-fixture>"
        PULP_CONTROL_BROKER_DAEMON="$<TARGET_FILE:pulp-control-broker>"
        PULP_TEST_INSTALLED_CONTROL_GPU_HEALTH=${_pulp_installed_control_gpu_health}
        PULP_TEST_INSTALLED_CONTROL_CONTRACT=${_pulp_installed_control_contract}
        $<$<BOOL:${PULP_SANITIZER}>:PULP_TEST_WITH_SANITIZER=1>
        PULP_CONTROL_BROKER_CRASH_FIXTURE="$<TARGET_FILE:pulp-control-broker-crash-fixture>")
    add_dependencies(pulp-test-control-broker-daemon
        pulp-control-trusted-host-e2e-fixture pulp-control-broker
        pulp-control-broker-crash-fixture)
    find_program(_pulp_daemon_test_codesign codesign REQUIRED)
    add_custom_command(TARGET pulp-test-control-broker-daemon POST_BUILD
        COMMAND "${_pulp_daemon_test_codesign}" --force --sign -
                "$<TARGET_FILE:pulp-test-control-broker-daemon>"
        COMMAND "${CMAKE_COMMAND}" -E copy
                "$<TARGET_FILE:pulp-test-control-broker-daemon>"
                "$<TARGET_FILE_DIR:pulp-test-control-broker-daemon>/pulp"
        COMMAND "${CMAKE_COMMAND}" -E copy
                "$<TARGET_FILE:pulp-test-control-broker-daemon>"
                "$<TARGET_FILE_DIR:pulp-control-broker>/pulp"
        COMMENT "Ad-hoc signing control broker daemon test"
        VERBATIM)
    add_custom_command(TARGET pulp-control-broker-crash-fixture POST_BUILD
        COMMAND "${_pulp_daemon_test_codesign}" --force --sign -
                "$<TARGET_FILE:pulp-control-broker-crash-fixture>"
        COMMENT "Ad-hoc signing control broker crash fixture"
        VERBATIM)
    catch_discover_tests(pulp-test-control-broker-daemon
        PROPERTIES LABELS "inspect;control;carrier;daemon")
    add_custom_target(pulp-test-control-installed-author-full-parity-e2e
        DEPENDS pulp-test-control-broker-daemon)

endif()

pulp_add_test_suite(pulp-test-control-grants GROUP pulp-test-group-control-core
    SOURCES test_control_grants.cpp test_control_consent_authority.cpp
    LIBRARIES pulp::inspect-control
    LABELS "inspect;control;grants")

pulp_add_test_suite(pulp-test-control-broker GROUP pulp-test-group-control-core
    LIBRARIES pulp::inspect-control
    LABELS "inspect;control;broker")

pulp_add_test_suite(pulp-test-control-admission GROUP pulp-test-group-control-core
    LIBRARIES pulp::inspect-control
    LABELS "inspect;control;admission")

pulp_add_test_suite(pulp-test-control-operations GROUP pulp-test-group-control-core
    LIBRARIES pulp::inspect-control
    LABELS "inspect;control;receipt")

pulp_add_test_suite(pulp-test-control-artifacts GROUP pulp-test-group-control-core
    LIBRARIES pulp::inspect-control
    LABELS "inspect;control;artifact")

add_executable(pulp-test-control-service test_control_service.cpp)
target_link_libraries(pulp-test-control-service PRIVATE
    pulp::inspect-control pulp::inspect-client pulp::inspect-observability-runtime
    Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-control-service
    PROPERTIES LABELS "inspect;control;service;client")

add_executable(pulp-test-control-offline-render-executor
    test_control_offline_render_executor.cpp)
target_link_libraries(pulp-test-control-offline-render-executor PRIVATE
    pulp::inspect-offline-runtime Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-control-offline-render-executor
    PROPERTIES LABELS "inspect;control;offline;t0;artifact")

# One executable for the control executor suites: all link pulp::inspect-runtime
# and pulp::inspect-control and compile on the same line.
pulp_add_test_group(pulp-test-group-control-executors
    LIBRARIES pulp::inspect-runtime pulp::inspect-control pulp::state pulp::events
              pulp::playback pulp::timeline-editor)

pulp_add_test_suite(pulp-test-control-read-operations GROUP pulp-test-group-control-executors
    LIBRARIES pulp::inspect-runtime
    LABELS "inspect;control;read;t0;t1;state")

add_executable(pulp-test-control-client-connection
    test_control_client_connection.cpp)
target_link_libraries(pulp-test-control-client-connection PRIVATE
    pulp::inspect-client Catch2::Catch2WithMain)
if(APPLE)
    find_program(_pulp_client_connection_codesign codesign REQUIRED)
    add_custom_command(TARGET pulp-test-control-client-connection POST_BUILD
        COMMAND "${_pulp_client_connection_codesign}" --force --sign -
                "$<TARGET_FILE:pulp-test-control-client-connection>"
        COMMENT "Ad-hoc signing control client connection test fixture"
        VERBATIM)
endif()
catch_discover_tests(pulp-test-control-client-connection
    PROPERTIES LABELS "inspect;control;carrier;client")

add_executable(pulp-test-control-health test_control_health.cpp)
target_link_libraries(pulp-test-control-health PRIVATE
    pulp::inspect-client Catch2::Catch2WithMain)
if(APPLE)
    find_program(_pulp_control_health_codesign codesign REQUIRED)
    add_custom_command(TARGET pulp-test-control-health POST_BUILD
        COMMAND "${_pulp_control_health_codesign}" --force --sign -
                "$<TARGET_FILE:pulp-test-control-health>"
        COMMENT "Ad-hoc signing control health test fixture"
        VERBATIM)
endif()
catch_discover_tests(pulp-test-control-health
    PROPERTIES LABELS "inspect;control;carrier;health")

pulp_add_test_suite(pulp-test-control-inspector-client GROUP pulp-test-group-control-core
    LIBRARIES pulp::inspect-client
    LABELS "inspect;control;client;trace")

pulp_add_test_suite(pulp-test-control-agent-toolkit
    LIBRARIES pulp::inspect-agent-toolkit pulp::inspect-control pulp::host
    LABELS "inspect;control;vendor;toolkit")
pulp_test_data(pulp-test-control-agent-toolkit
    PATHS tools/cmake/control_agent_toolkit_operations.json.in)

pulp_add_test_suite(pulp-test-control-vendor-operations GROUP pulp-test-group-control-executors
    LIBRARIES pulp::inspect-runtime pulp::inspect-control
    LABELS "inspect;control;vendor;broker;executor")

pulp_add_test_suite(pulp-test-control-main-thread-executor GROUP pulp-test-group-control-executors
    LIBRARIES pulp::inspect-runtime pulp::inspect-control
    LABELS "inspect;control;main-thread;executor")

pulp_add_test_suite(pulp-test-control-sequencer-state-executor GROUP pulp-test-group-control-executors
    LIBRARIES pulp::inspect-runtime pulp::inspect-control pulp::state pulp::events
    LABELS "inspect;control;sequencer;main-thread;mutation")

pulp_add_test_suite(pulp-test-control-state-write-executor GROUP pulp-test-group-control-executors
    LIBRARIES pulp::inspect-runtime pulp::inspect-control
    LABELS "inspect;control;main-thread;mutation;t1;t2a")

pulp_add_test_suite(pulp-test-control-sequencer-transport-executor GROUP pulp-test-group-control-executors
    LIBRARIES pulp::inspect-runtime pulp::inspect-control pulp::playback pulp::timeline-editor
    LABELS "inspect;control;sequencer;transport;main-thread")

pulp_add_test_suite(pulp-test-control-trace-session-executor GROUP pulp-test-group-control-executors
    LIBRARIES pulp::inspect-runtime pulp::inspect-control
    LABELS "inspect;control;main-thread;trace")

add_executable(pulp-test-inspector-audit
    test_inspector_audit.cpp
    test_main_thread_rpc_timeout.cpp
    ${CMAKE_SOURCE_DIR}/inspect/src/main_thread_rpc.cpp)
target_link_libraries(pulp-test-inspector-audit PRIVATE
    pulp::inspect-protocol pulp::events Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-inspector-audit
    PROPERTIES LABELS "inspect;control;main-thread;timeout")

add_executable(pulp-test-inspector-value-channel-telemetry
    test_value_channel_telemetry_broker.cpp)
target_link_libraries(pulp-test-inspector-value-channel-telemetry PRIVATE
    pulp::inspect-telemetry
    Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-inspector-value-channel-telemetry)

add_executable(pulp-test-control-telemetry-tap
    test_control_telemetry_tap.cpp)
target_link_libraries(pulp-test-control-telemetry-tap PRIVATE
    pulp::inspect-telemetry Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-control-telemetry-tap
    PROPERTIES LABELS "inspect;control;telemetry;t1;t2a")

add_executable(pulp-test-control-host-observability-bundle
    test_control_host_observability_bundle.cpp)
target_link_libraries(pulp-test-control-host-observability-bundle PRIVATE
    pulp::inspect-observability-runtime Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-control-host-observability-bundle
    PROPERTIES LABELS "inspect;control;observability;trace;telemetry")

add_executable(pulp-test-control-host-ui-executor
    test_control_host_ui_executor.cpp)
target_link_libraries(pulp-test-control-host-ui-executor PRIVATE
    pulp::inspect-ui-runtime Catch2::Catch2WithMain)
catch_discover_tests(pulp-test-control-host-ui-executor
    PROPERTIES LABELS "inspect;control;ui;capture;runtime-eval")

pulp_add_test_suite(pulp-test-control-host-development-executor GROUP pulp-test-group-control-executors
    LIBRARIES pulp::inspect-runtime
    LABELS "inspect;control;development;main-thread")

# Inspector tests — only when GPU is enabled (pulp-inspect requires GPU stack).
if(PULP_ENABLE_GPU AND NOT ANDROID AND NOT IOS)
    # One executable for the inspector suites: they share pulp::view + pulp::inspect
    # + pulp::state and the same compile line. Members keep their own
    # PULP_INSPECTOR_NO_LAUNCH guard and labels.
    pulp_add_test_group(pulp-test-group-inspector
        LIBRARIES pulp::view pulp::inspect pulp::state pulp::inspect-runtime-eval)

    # PULP_INSPECTOR_NO_LAUNCH: the source-jump tests exercise the J
    # hotkey, whose handler resolves with dry_run=false. Without this
    # guard the test would spawn a real `open vscode://file/...`, popping
    # a macOS open-confirmation dialog. The env var makes launch_editor_url()
    # a no-op. The test file also sets it in-process so it stays safe when
    # the binary is run directly, outside CTest.
    pulp_add_test_suite(pulp-test-inspector GROUP pulp-test-group-inspector
        LIBRARIES pulp::view pulp::inspect pulp::state
        PROPERTIES ENVIRONMENT "PULP_INSPECTOR_NO_LAUNCH=1")

    # Inspector sibling TUs: GPU pass attribution, source-jump,
    # drift/reconcile, and atlas viewer. Same libraries and NO_LAUNCH env
    # guard as pulp-test-inspector.
    pulp_add_test_suite(pulp-test-inspector-gpu-passes GROUP pulp-test-group-inspector
        LIBRARIES pulp::view pulp::inspect pulp::state
        PROPERTIES ENVIRONMENT "PULP_INSPECTOR_NO_LAUNCH=1")

    # Wiring tab — lists design-sourced (Figma) overlays + wired/unwired badge.
    pulp_add_test_suite(pulp-test-inspector-wiring GROUP pulp-test-group-inspector
        LIBRARIES pulp::view pulp::inspect pulp::state
        PROPERTIES ENVIRONMENT "PULP_INSPECTOR_NO_LAUNCH=1")

    pulp_add_test_suite(pulp-test-inspector-source-jump GROUP pulp-test-group-inspector
        LIBRARIES pulp::view pulp::inspect pulp::state
        PROPERTIES ENVIRONMENT "PULP_INSPECTOR_NO_LAUNCH=1")

    pulp_add_test_suite(pulp-test-inspector-drift-reconcile GROUP pulp-test-group-inspector
        LIBRARIES pulp::view pulp::inspect pulp::state
        PROPERTIES ENVIRONMENT "PULP_INSPECTOR_NO_LAUNCH=1")

    pulp_add_test_suite(pulp-test-inspector-atlas-viewer GROUP pulp-test-group-inspector
        LIBRARIES pulp::view pulp::inspect pulp::state
        PROPERTIES ENVIRONMENT "PULP_INSPECTOR_NO_LAUNCH=1")

    # Additional inspector sibling TUs, registered like pulp-test-inspector.
    pulp_add_test_suite(pulp-test-inspector-domains GROUP pulp-test-group-inspector
        LIBRARIES pulp::view pulp::inspect pulp::state
        PROPERTIES ENVIRONMENT "PULP_INSPECTOR_NO_LAUNCH=1")

    pulp_add_test_suite(pulp-test-inspector-runtime-domain GROUP pulp-test-group-inspector
        LIBRARIES pulp::view pulp::inspect pulp::state
        PROPERTIES ENVIRONMENT "PULP_INSPECTOR_NO_LAUNCH=1")

    pulp_add_test_suite(pulp-test-inspect-runtime-eval-component GROUP pulp-test-group-inspector
        SOURCES test_runtime_eval_component.cpp
        LIBRARIES pulp::inspect-runtime-eval pulp::view)

    # In the in-tree Vellum UI mode pulp-format-view holds no code of its own
    # (its view half is the Vellum editor adapter) and the CLAP adapter it links
    # lives in pulp-format-clap-core, so that archive is the view half scanned.
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        set(_pulp_eval_boundary_format_view pulp-format-clap-core)
    else()
        set(_pulp_eval_boundary_format_view pulp-format-view)
    endif()
    pulp_test_retired_in_vellum_mode(pulp-inspect-runtime-eval-archive-boundary _pulp_retired)
    if(NOT _pulp_retired)
        add_test(NAME pulp-inspect-runtime-eval-archive-boundary
            COMMAND ${CMAKE_COMMAND}
                -DEVAL_ARCHIVE=$<TARGET_FILE:pulp-inspect-runtime-eval>
                -DBASE_INSPECT=$<TARGET_FILE:pulp-inspect>
                -DBASE_RUNTIME=$<TARGET_FILE:pulp-inspect-runtime>
                -DBASE_PROTOCOL=$<TARGET_FILE:pulp-inspect-protocol>
                -DBASE_CLIENT=$<TARGET_FILE:pulp-inspect-client>
                # The two halves, not the pulp-format umbrella: the umbrella's
                # archive is a placeholder object with no code in it, so scanning
                # it would pass while inspecting nothing.
                -DBASE_FORMAT_CORE=$<TARGET_FILE:pulp-format-core>
                -DBASE_FORMAT_VIEW=$<TARGET_FILE:${_pulp_eval_boundary_format_view}>
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/inspect_runtime_eval_archive_check.cmake)
    endif()

    pulp_add_test_suite(pulp-test-inspector-hook-lifecycle GROUP pulp-test-group-inspector
        LIBRARIES pulp::view pulp::inspect pulp::state
        PROPERTIES ENVIRONMENT "PULP_INSPECTOR_NO_LAUNCH=1")

    pulp_add_test_suite(pulp-test-inspector-context-capture GROUP pulp-test-group-inspector
        LIBRARIES pulp::view pulp::inspect pulp::state
        PROPERTIES ENVIRONMENT "PULP_INSPECTOR_NO_LAUNCH=1")

    # Trace.* bridge to the process-global pulp::runtime::Tracing controller.
    # Config-agnostic: verifies the OFF (shipping) build reports tracing is not
    # compiled in, and the ON build round-trips a real .pftrace.
    pulp_add_test_suite(pulp-test-trace-inspector GROUP pulp-test-group-inspector
        LIBRARIES pulp::view pulp::inspect pulp::state
        PROPERTIES ENVIRONMENT "PULP_INSPECTOR_NO_LAUNCH=1")

    pulp_add_test_suite(pulp-test-inspector-field-edit GROUP pulp-test-group-inspector
        LIBRARIES pulp::view pulp::inspect pulp::state
        PROPERTIES ENVIRONMENT "PULP_INSPECTOR_NO_LAUNCH=1")

    pulp_add_test_suite(pulp-test-inspector-eyedropper GROUP pulp-test-group-inspector
        LIBRARIES pulp::view pulp::inspect pulp::state
        PROPERTIES ENVIRONMENT "PULP_INSPECTOR_NO_LAUNCH=1")

    pulp_add_test_suite(pulp-test-inspector-overlay-knobs GROUP pulp-test-group-inspector
        LIBRARIES pulp::view pulp::inspect pulp::state
        PROPERTIES ENVIRONMENT "PULP_INSPECTOR_NO_LAUNCH=1")

    pulp_add_test_suite(pulp-test-inspector-knobs-host-integration GROUP pulp-test-group-inspector
        LIBRARIES pulp::view pulp::inspect pulp::state
        PROPERTIES ENVIRONMENT "PULP_INSPECTOR_NO_LAUNCH=1")

    pulp_add_test_suite(pulp-test-inspector-knob-panel-screenshot GROUP pulp-test-group-inspector
        LIBRARIES pulp::view pulp::inspect pulp::state
        PROPERTIES ENVIRONMENT "PULP_INSPECTOR_NO_LAUNCH=1")

    # TweakStore + Inspector.applyTweak protocol surface.
    pulp_add_test_suite(pulp-test-tweak-store GROUP pulp-test-group-inspector
        LIBRARIES pulp::view pulp::inspect pulp::state)

    # Editor URI plumbing for the source-jump action.
    # Pure config / format-helper / protocol — no overlay / GPU surface,
    # but lives under the same PULP_ENABLE_GPU guard as the rest of
    # pulp-inspect's tests so it links against the same library.
    pulp_add_test_suite(pulp-test-editor-url GROUP pulp-test-group-inspector
        LIBRARIES pulp::inspect
        PROPERTIES ENVIRONMENT "PULP_INSPECTOR_NO_LAUNCH=1")

    # Agent-request queue: pure serialize/parse/append/ack + atomic file I/O.
    # No overlay / GPU surface, but links pulp::inspect so it shares the guard.
    pulp_add_test_suite(pulp-test-agent-request-queue GROUP pulp-test-group-inspector
        LIBRARIES pulp::inspect
        PROPERTIES ENVIRONMENT "PULP_INSPECTOR_NO_LAUNCH=1")
endif()
endif()

# An ordinary pulp::standalone consumer is the inspector-stripped artifact fixture.
# The post-build scan is non-vacuous when inspector components are present:
# it first proves their archive contains pulp::inspect symbols, then rejects
# every defined pulp::inspect symbol in this consumer.
add_executable(pulp-test-inspector-stripped-artifact
    fixtures/inspector_stripped_artifact.cpp)
target_link_libraries(pulp-test-inspector-stripped-artifact PRIVATE
    ${PULP_TEST_STANDALONE})
set(PULP_pulp-test-inspector-stripped-artifact_INSPECTOR_MANIFEST_DIRECTORY
    "${CMAKE_BINARY_DIR}/pulp-inspector-test-manifests")
_pulp_configure_inspector_shipping(
    pulp-test-inspector-stripped-artifact
    "com.pulp.test.inspector-stripped"
    "Inspector Stripped Artifact")
_pulp_attach_inspector_shipping(
    pulp-test-inspector-stripped-artifact pulp-test-inspector-stripped-artifact)
add_test(NAME inspector-stripped-artifact-runs
    COMMAND pulp-test-inspector-stripped-artifact)
# Its marker source embeds a per-configure build identity (commit-bound).
set_tests_properties(inspector-stripped-artifact-runs PROPERTIES LABELS "commit-bound")
unset(_pulp_inspector_symbol_tool)
set(_pulp_inspector_symbol_mode "NM")
if(MSVC)
    get_filename_component(_pulp_compiler_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
    find_program(_pulp_inspector_symbol_tool
        NAMES dumpbin.exe dumpbin llvm-nm.exe llvm-nm
        HINTS "${_pulp_compiler_dir}")
    if(_pulp_inspector_symbol_tool MATCHES "llvm-nm")
        set(_pulp_inspector_symbol_mode "COFF_NM")
    else()
        set(_pulp_inspector_symbol_mode "DUMPBIN")
    endif()
elseif(CMAKE_NM)
    set(_pulp_inspector_symbol_tool "${CMAKE_NM}")
endif()
if(NOT _pulp_inspector_symbol_tool)
    message(FATAL_ERROR
        "The inspector stripped-artifact proof requires nm, llvm-nm, or dumpbin")
else()
    set(_pulp_inspector_archive "")
    if(TARGET pulp-inspect-runtime)
        set(_pulp_inspector_archive "$<TARGET_FILE:pulp-inspect-runtime>")
    endif()
    add_custom_command(TARGET pulp-test-inspector-stripped-artifact POST_BUILD
        COMMAND "${CMAKE_COMMAND}"
            "-DSYMBOL_TOOL=${_pulp_inspector_symbol_tool}"
            "-DSYMBOL_MODE=${_pulp_inspector_symbol_mode}"
            "-DSTRIPPED_ARTIFACT=$<TARGET_FILE:pulp-test-inspector-stripped-artifact>"
            "-DINSPECTOR_ARCHIVE=${_pulp_inspector_archive}"
            -P "${CMAKE_CURRENT_LIST_DIR}/check_inspector_stripped_artifact.cmake"
        COMMENT "Checking ordinary standalone consumers contain no inspector symbols")
    unset(_pulp_inspector_archive)
endif()
unset(_pulp_compiler_dir)
unset(_pulp_inspector_symbol_mode)
unset(_pulp_inspector_symbol_tool)

# Widget bridge tests
set(_pulp_widget_bridge_test_libs pulp::view)
if(TARGET pulp-render)
    list(APPEND _pulp_widget_bridge_test_libs pulp::render)
endif()
pulp_add_test_suite(pulp-test-widget-bridge GROUP pulp-test-group-view-widgets LIBRARIES ${_pulp_widget_bridge_test_libs})
# Named chart-shader presets: pure source generation plus raster renders.
pulp_add_test_suite(pulp-test-chart-shader-presets GROUP pulp-test-group-view-widgets
    LIBRARIES ${_pulp_widget_bridge_test_libs})
# The JS preludes ship zlib-compressed: each must inflate to its source file
# byte for byte, and a damaged stream must throw rather than evaluate.
pulp_test_retired_in_vellum_mode(pulp-test-js-preludes _pulp_retired)
if(NOT _pulp_retired)
    if(PULP_ENABLE_JS)
        pulp_add_test_suite(pulp-test-js-preludes
            LIBRARIES pulp::view-script pulp::runtime
            INCLUDE_DIRS $<TARGET_PROPERTY:pulp-view-script,BINARY_DIR>)
        pulp_test_data(pulp-test-js-preludes PATHS core/view/js/*.js)
        target_compile_definitions(pulp-test-js-preludes PRIVATE
            "PULP_VIEW_JS_DIR=\"${PULP_VIEW_JS_DIR}\"")
    endif()
endif()
# The late GPU/lifetime and stderr-diagnostic cases use the same private support
# but compile as a second translation unit, keeping the original bridge suite
# behavior and Catch2 names while limiting per-file rebuild cost.
# The script-trace seam case reads the bridge's own depth bookkeeping, which
# lives in a source-private header, hence the extra include directory.
pulp_add_test_suite(pulp-test-widget-bridge-gpu-tail
    GROUP pulp-test-group-view-widgets
    SOURCES test_widget_bridge_gpu_tail.cpp
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/core/view/src/widget_bridge
    LIBRARIES ${_pulp_widget_bridge_test_libs})
# The capability suite also proves the compile-time exec gate, so it needs the
# same PULP_BRIDGE_EXEC_ENABLED value pulp-view-script was built with. The
# definition is private to that archive on purpose; mirror the option here.
if(PULP_DEV_BRIDGE_EXEC)
    set(_pulp_bridge_exec_enabled 1)
else()
    set(_pulp_bridge_exec_enabled 0)
endif()
pulp_add_test_suite(pulp-test-widget-bridge-capabilities GROUP pulp-test-group-view-widgets
    LIBRARIES ${_pulp_widget_bridge_test_libs}
    COMPILE_DEFINITIONS PULP_BRIDGE_EXEC_ENABLED=${_pulp_bridge_exec_enabled})
pulp_test_data(pulp-test-widget-bridge-capabilities
    PATHS external/fonts/Jost-Regular.ttf packages/pulp-web-player/src/theme/inter.woff2)

# Ship-safety for the shell exec bridge. The registrar body lives in
# platform_services_api.cpp beside always-present registrars, so gating only the
# API-group table would still link the /bin/sh body into every consumer. Compile
# that one translation unit twice — once per gate value — and inspect the
# objects' symbol tables: the dev object must carry the registrar symbol
# (positive control), the ship object must not.
pulp_test_retired_in_vellum_mode(pulp-bridge-exec-ship-symbol-absence _pulp_retired)
if(NOT _pulp_retired)
    if(UNIX AND PULP_ENABLE_JS)
        set(_pulp_bridge_exec_fixture_src
            "${CMAKE_SOURCE_DIR}/core/view/src/widget_bridge/platform_services_api.cpp")
        add_library(pulp-bridge-exec-fixture-dev OBJECT ${_pulp_bridge_exec_fixture_src})
        target_compile_definitions(pulp-bridge-exec-fixture-dev PRIVATE PULP_BRIDGE_EXEC_ENABLED=1)
        target_link_libraries(pulp-bridge-exec-fixture-dev PRIVATE pulp::view-script pulp::platform)

        add_library(pulp-bridge-exec-fixture-ship OBJECT ${_pulp_bridge_exec_fixture_src})
        target_compile_definitions(pulp-bridge-exec-fixture-ship PRIVATE PULP_BRIDGE_EXEC_ENABLED=0)
        target_link_libraries(pulp-bridge-exec-fixture-ship PRIVATE pulp::view-script pulp::platform)

        add_test(NAME pulp-bridge-exec-ship-symbol-absence
            COMMAND ${CMAKE_COMMAND}
                -DDEV_OBJ=$<TARGET_OBJECTS:pulp-bridge-exec-fixture-dev>
                -DSHIP_OBJ=$<TARGET_OBJECTS:pulp-bridge-exec-fixture-ship>
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/bridge_exec_ship_symbol_check.cmake)
    endif()
endif()
pulp_add_test_suite(pulp-test-widget-bridge-removal-lifetime GROUP pulp-test-group-view-widgets
    LIBRARIES ${_pulp_widget_bridge_test_libs})
# Widget bridge — child ordering. Every createX appends, so a widget that
# reaches the bridge after its siblings needs insertChild to land where its
# author put it; covers the reorder, the fail-closed cases, and the View-level
# move that keeps the child attached instead of rebuilding it.
pulp_add_test_suite(pulp-test-widget-bridge-child-order GROUP pulp-test-group-view-widgets
    LIBRARIES ${_pulp_widget_bridge_test_libs})
# The View lifecycle contract at the bridge boundary: the retained ScrollView
# upgrade and the ordinary reparent must fail closed rather than dereference a
# null removal or strand a destroyed view in the non-owning registries.
pulp_add_test_suite(pulp-test-view-lifecycle-bridge GROUP pulp-test-group-view-widgets
    LIBRARIES ${_pulp_widget_bridge_test_libs} pulp::state)

# Widget bridge — source-level API contract. Keeps JS-native registrations
# unique and matched to the reviewed bridge API manifest so future registrar
# splits cannot add unclassified bridge entries.
pulp_add_test_suite(pulp-test-widget-bridge-api-contracts
    COMPILE_DEFINITIONS PULP_REPO_ROOT="${CMAKE_SOURCE_DIR}")
pulp_test_data(pulp-test-widget-bridge-api-contracts NO_DEFINE
    PATHS core/view/src)

# Widget bridge — no-GPU gate enforcement.
# Pure static scan: walks widget_bridge.cpp line-by-line and asserts every
# `gpu_surface_->` dereference is inside a PULP_WIDGET_BRIDGE_HAS_GPU_SURFACE
# gate (or the #else of an #ifndef PULP_HAS_SKIA block, which implies the
# render module's include path is present). Catches the iOS Simulator
# regression class where GpuSurface is forward-declared but its members are
# called from configures that did not link the render module. Runs in the
# default macOS lane in milliseconds — no Xcode / iOS SDK required, so it
# closes the gap the slow `cmake-ios-auv3-configure` test left behind for
# validation.
pulp_add_test_suite(pulp-test-widget-bridge-no-gpu-gates)
pulp_test_data(pulp-test-widget-bridge-no-gpu-gates PATHS core/view/src/widget_bridge.cpp)

# Widget bridge — runtime-import handlers.
pulp_add_test_suite(pulp-test-widget-bridge-runtime-import GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — declarative native→widget param/meter bindings
# (bindWidgetToParam / bindMeter / unbindWidget + gesture precedence).
pulp_add_test_suite(pulp-test-widget-bridge-param-binding GROUP pulp-test-group-view-widgets LIBRARIES pulp::view pulp::state)

# `pulp create` UI scripts loaded through the real bridge: the gain template's
# meter binds natively to a value channel and its readout has a pinned width.
# Reads the scripts from the source tree, so it declares them as its data.
pulp_add_test_suite(pulp-test-template-ui-scripts
    LIBRARIES pulp::view pulp::state)
pulp_test_data(pulp-test-template-ui-scripts PATHS tools/templates/*/ui/main.js)

# Widget bridge — Canvas2D surface. Covers canvasSetTransform /
# canvasClip / canvasGlobalCompositeOperation, canvasMeasureText /
# canvasSetLineDash / canvasDrawImage, canvasGetImageData /
# canvasPutImageData, and 4-arg canvasFillText prior-state preservation.
pulp_add_test_suite(pulp-test-widget-bridge-canvas2d GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — Yoga layer. Three coherent clusters: (1) dimension
# percent strings (width/height + min/max via Yoga's percent API),
# (2) flexBasis% promotion (basis "NN%" + "flex 1 1 NN%"
# decomposition), and (3) yoga value-aliasing
# (flexDirection / justifyContent / alignItems / alignSelf / order /
# flexWrap value translations).
pulp_add_test_suite(pulp-test-widget-bridge-yoga GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Yoga node-tree lifetime. A layout pass that reuses solver state across
# passes must resolve the geometry a from-scratch pass resolves, and a
# nested pass over a different root (grid containers and views that own
# their child layout re-enter layout mid-walk) must leave the outer pass
# intact.
pulp_add_test_suite(pulp-test-yoga-tree-reuse GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — recovered Canvas2D/CSS compatibility regressions.
# The canonical Canvas2D bridge surface is in
# pulp-test-widget-bridge-wave2-cheap below; this older split keeps
# recovered CSS cases and later Canvas2D bridge regressions.
pulp_add_test_suite(pulp-test-widget-bridge-canvas2d-wave2 GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — yoga logical-edge fan-out + A4 OOS pins. Covers yoga
# logical-edge marginInline/Block + paddingInline/Block + inset
# shorthand plus CSS NOT-IMPL closure catalog hygiene.
pulp_add_test_suite(pulp-test-widget-bridge-yoga-a4-oos GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — compatibility cheap-wiring. Bundles the Canvas2D
# wiring (DIVERGE → PASS) + CSS value-coverage entries from compat.json.
pulp_add_test_suite(pulp-test-widget-bridge-wave2-cheap GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# The paragraph cache fed from script: setTextRuns keeps the inherited value for
# a NaN letterSpacing or a non-positive fontSize and passes -0 through; a repaint
# must find its entry and eviction must survive them. Skia-gated (paints through
# the Skia screenshot backend).
if(PULP_HAS_SKIA)
    pulp_add_test_suite(pulp-test-paragraph-cache-bridge GROUP pulp-test-group-view-widgets
        LIBRARIES pulp::view)
endif()

# Widget bridge — RN style-prop bridge primitives.
# setShadow / setOpacity / setTransform RN-shaped style
# functions flow through bridge into View's slots. Includes RN's
# shadowOpacity-into-color-alpha composition + transform-prop
# aggregation.
pulp_add_test_suite(pulp-test-widget-bridge-rn-style GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — Tier-4 OOS / perf-hints / interaction misc pins.
# Pins the no-op / fallback contract for properties
# Pulp deliberately doesn't paint: 3D transforms, generated content,
# scroll-snap, will-change, contain, touch-action
# secondary keywords. Catalog hygiene tests.
pulp_add_test_suite(pulp-test-widget-bridge-tier4-oos GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — RN outline cluster.
# outlineColor / outlineOffset / outlineStyle / outlineWidth longhands
# + `outline` shorthand decomposition through the RN style shim.
pulp_add_test_suite(pulp-test-widget-bridge-rn-outline GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — clip-path + mask cluster.
# clip-path: inset/circle/polygon/url + shape coordinate parsing;
# mask-image: url + linear-gradient + transforms; mask-size /
# -position / -repeat / -origin / -clip / -composite; mask shorthand.
pulp_add_test_suite(pulp-test-widget-bridge-clip-mask GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — SVG widgets. Three clusters: SvgPathWidget JS bridge
# integration, SvgRectWidget + SvgLineWidget JS bridge integration,
# and compound-path
# parser regression (Spectr PEAK / AVG / BOTH / OFF analyzer icons).
pulp_add_test_suite(pulp-test-widget-bridge-svg GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — CSS compatibility audit. Runtime-path coverage for
# 49 entries flipped from partial/DIVERGE to supported:
# backgroundPosition / backgroundSize / textShadow /
# border / border-side / borderRadius / per-corner radius / boxShadow
# / opacity / outline / textOverflow / transformOrigin / zIndex /
# backdropFilter / display / overflow / overflow per-axis / and
# many more. 45 TEST_CASEs each exercising JS shim → bridge → View
# slot round-trip.
pulp_add_test_suite(pulp-test-widget-bridge-wave5-css GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — HTML ARIA + querySelector. aria-label / role flow
# into View accessibility slots;
# document.querySelector accepts attribute selectors + combinators +
# :hover / :disabled / :checked / :enabled / :not / :first-child /
# :nth-child / :empty pseudo-classes.
pulp_add_test_suite(pulp-test-widget-bridge-html-aria GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — CSS animations + transitions.
# animation-* longhands + shorthand decomposition; transition-*
# longhands + shorthand round-trip through the CSS shim and bridge.
pulp_add_test_suite(pulp-test-widget-bridge-css-animations GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — CSS Grid extended surface.
# grid-template-columns / -rows / -areas, grid-column / -row / -area
# placement shorthand, gap longhands + shorthand, justify-* / align-* /
# place-* alignment, repeat() + minmax() + fr-unit + auto sizing tokens
# round-trip through the bridge.
pulp_add_test_suite(pulp-test-widget-bridge-css-grid GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — animation API cluster. Bridge ↔ MotionEngine
# plumbing for setMotionToken, animate(), the Web
# Animations API surface (Element.animate / KeyframeEffect), motion
# provenance, and pulp-motion-bench harness output. Self-contained
# ~800-line cluster from test_widget_bridge.cpp.
pulp_add_test_suite(pulp-test-widget-bridge-animation GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — per-edge margin / padding. marginTop /
# marginRight / marginBottom / marginLeft (and padding counterparts)
# each route to their own Yoga edge enum without cross-contamination
# through the bridge.
pulp_add_test_suite(pulp-test-widget-bridge-css-per-edge GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — RN-OOS-fixup catalog audit tail. Material elevation
# shim, includeFontPadding round-trip, borderCurve
# squircle paint dispatch, isolation honest CSS-subset, and other
# RN-side OOS catalog hygiene checks.
pulp_add_test_suite(pulp-test-widget-bridge-rn-oos-fixup GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — Canvas2D bridge-fn cluster. canvasSetFontFull,
# fillRule, and canvasSetDirection / canvasSetFilter are closely related
# bridge entry-points that thread JS-side Canvas2D semantics through
# WidgetBridge into the native canvas pipeline.
pulp_add_test_suite(pulp-test-widget-bridge-canvas2d-bridge-fns GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — Yoga borderWidth wiring.
# Pins YGNodeStyleSetBorder integration with Yoga 3.x default box-sizing
# (border-box); the content-box case belongs with setBoxSizing coverage.
pulp_add_test_suite(pulp-test-widget-bridge-yoga-border GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — CSS-misc cluster. Text-decoration longhands,
# line-clamp, and background-repeat are two coherent
# small CSS clusters that keep test_widget_bridge.cpp under the
# 3,000-line target.
pulp_add_test_suite(pulp-test-widget-bridge-css-misc GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Captured browser line layout installed through setCapturedLineBoxes,
# including the measured line metrics a capture records.
pulp_add_test_suite(pulp-test-widget-bridge-captured-lines GROUP pulp-test-group-view-widgets LIBRARIES pulp::view pulp::state)

# Autonomous Spectr regression suite. Composes the six
# [contract] invariants from
# test_widget_bridge.cpp into a Spectr-shaped mini-scenario so a future
# change that keeps each unit-level invariant passing but breaks their
# *interaction* still fails first.
pulp_add_test_suite(pulp-test-spectr-regression GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Widget bridge — removal resets. resetStyleProperty restores a widget's
# starting layout slots, and a style toggled on and off by @pulp/react's
# recorded reset calls renders exactly like one never styled.
pulp_add_test_suite(pulp-test-widget-bridge-style-reset GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)
pulp_test_data(pulp-test-widget-bridge-style-reset
    PATHS packages/pulp-react/test/fixtures/style-reset-toggle.json)

# Typography inheritance for the CSS-style cascade
pulp_add_test_suite(pulp-test-typography-inheritance GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Text-overflow ellipsis helper
pulp_add_test_suite(pulp-test-text-overflow GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Editor bridge tests for the renderer-agnostic envelope/dispatcher
pulp_add_test_suite(pulp-test-editor-bridge GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)
# The generated TypeScript bridge proof imports the checked-in bridge through
# Node, locating the checkout by walking up from its working directory.
pulp_test_data(pulp-test-editor-bridge NO_DEFINE
    PATHS tools/bridge/generated_editor_bridge.ts)
# Only test_editor_bridge.cpp spawns in this group (spawning_sources), so the
# group-level NONE covers exactly that process call.
pulp_test_spawns(pulp-test-group-view-widgets NONE REASON "its only spawn runs the system node interpreter on the checked-in bridge, nothing the tree builds")
# EditorBridge's dispatch core against pulp::editor-bridge alone: a working
# bridge with no Pulp view library linked and no legacy view header reachable.
# NO_PCH because the shared test PCH is built with the view headers on its
# include path.
pulp_add_test_suite(pulp-test-editor-bridge-core NO_PCH
    LIBRARIES pulp::editor-bridge)
# The deprecated attachment members compile with editor_bridge_attach.hpp and
# fail to compile without it, instead of failing to link.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    add_test(NAME editor-bridge-deprecated-forwarders
        COMMAND ${CMAKE_COMMAND}
            -DCXX=${CMAKE_CXX_COMPILER}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DCHOC_DIR=${choc_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_editor_bridge_forwarders.cmake)
    set_tests_properties(editor-bridge-deprecated-forwarders PROPERTIES
        LABELS "editor-bridge" TIMEOUT 60)
endif()

# Input events tests
pulp_add_test_suite(pulp-test-input-events GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Text editor tests
# Caret shape geometry + the solid-while-moving blink policy shared by every
# editable widget.
pulp_add_test_suite(pulp-test-caret GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)
pulp_add_test_suite(pulp-test-text-editor GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)
pulp_add_test_suite(pulp-test-text-editor-mouse GROUP pulp-test-group-view-widgets LIBRARIES pulp::view PROPERTIES RESOURCE_LOCK system-clipboard)
pulp_add_test_suite(pulp-test-text-editor-paint GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)
pulp_add_test_suite(pulp-test-text-editor-policy GROUP pulp-test-group-view-widgets LIBRARIES pulp::view PROPERTIES RESOURCE_LOCK system-clipboard)

# TextEditor multi-line coverage: wrap, click-to-caret in
# wrapped rows, caret_rect pixel positioning, single-vs-multi Enter
# contract). Keeps the original test_text_editor.cpp file unchanged
# so the existing single-line surface stays pinned in isolation.
pulp_add_test_suite(pulp-test-text-editor-multiline GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# The SelectableText capability: painted-line geometry exposed by Label and
# TextEditor, plus the shared hit-test / rect arithmetic over it.
pulp_add_test_suite(pulp-test-selectable-text GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# TextEditor input pipeline tests (headless — validates focus, typing, Enter, backspace)
pulp_add_test_suite(pulp-test-text-input GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# W3C Layout parity tests (flexbox, box model, visual properties)
pulp_add_test_suite(pulp-test-layout-w3c GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# W3C design-token runtime pair (parse/export) via the self-contained
# w3c_tokens.hpp — stays always-compiled when design-import is gated.
pulp_add_test_suite(pulp-test-w3c-tokens GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# LottieView playback logic (opt-in PULP_LOTTIE). Passes whether or not Lottie
# is compiled in: LottieView::supported() gates the playback assertions.
pulp_add_test_suite(pulp-test-lottie-view GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# Visual semantic snapshot harness. This is a custom-main Catch2 binary:
# --self-test runs its focused tests, while --fixture emits a stable JSON
# snapshot for tools/harness/visual/runner.py.
pulp_tests_retired_in_vellum_mode(_pulp_retired pulp-test-visual visual-harness-self-test)
if(NOT _pulp_retired)
    add_executable(pulp-test-visual visual/pulp-test-visual.cpp)
    target_link_libraries(pulp-test-visual PRIVATE pulp::view Catch2::Catch2)
    add_test(NAME visual-harness-self-test COMMAND pulp-test-visual --self-test)
    set_tests_properties(visual-harness-self-test PROPERTIES
        LABELS "visual;harness;yoga"
        TIMEOUT 30)
endif()

# Off-UI-thread query service (R7): worker + marshal-back, and the JS bridge API.
pulp_add_test_suite(pulp-test-query-service GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)
pulp_add_test_suite(pulp-test-widget-bridge-query GROUP pulp-test-group-view-widgets LIBRARIES pulp::view pulp::state)

# Widget bridge — flex containers carrying both their own text and element
# children. CSS gives a container's bare text its own anonymous slot on the
# flex line; this suite pins that the widget layer does the same instead of
# painting the text under its first element child.
pulp_add_test_suite(pulp-test-widget-bridge-flex-text-children GROUP pulp-test-group-view-widgets LIBRARIES pulp::view)

# The crash fixture starts the trusted-host fixture its parent test stages.
pulp_test_spawns(pulp-control-broker-crash-fixture pulp-control-trusted-host-e2e-fixture)

# The broker checks the code identity of the CLI and MCP clients it trusts
# (inspect/src/control_broker_daemon.cpp), and the control manifests these
# tests load name their host fixtures, so they depend on all of them.
pulp_test_spawns(pulp-control-broker-crash-fixture pulp-cli pulp-mcp)
pulp_test_spawns(pulp-test-control-broker-daemon pulp-cli pulp-mcp
    pulp-control-installed-host-e2e-fixture pulp-control-trusted-host-fixture)
pulp_test_spawns(pulp-test-control-endpoint-enrollment pulp-control-installed-host-e2e-fixture
    pulp-control-trusted-host-e2e-fixture pulp-control-trusted-host-fixture)
