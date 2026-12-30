include(${PULP_ROOT_DIR}/tools/cmake/PulpVellumRuntime.cmake)
# The production companion is installed; the hostile fixture is test-only.
if(IOS OR ANDROID)
    return()
endif()

get_target_property(_clap_worker_fingerprint pulp-host PULP_CLAP_WORKER_FINGERPRINT)

add_executable(pulp-clap-worker clap_worker_main.cpp)
target_include_directories(pulp-clap-worker PRIVATE "${PULP_ROOT_DIR}/core/host/src")
target_link_libraries(pulp-clap-worker PRIVATE pulp::host pulp::runtime)
target_compile_definitions(pulp-clap-worker PRIVATE
    PULP_CLAP_WORKER_BUILD="${_clap_worker_fingerprint}")
set(_pulp_isolated_clap_windows OFF)
if(WIN32 AND PULP_HAS_CLAP AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64")
    set(_pulp_isolated_clap_windows ON)
endif()
if((APPLE AND NOT IOS AND PULP_HAS_CLAP AND CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64") OR
   _pulp_isolated_clap_windows)
    target_compile_definitions(pulp-clap-worker PRIVATE PULP_ISOLATED_CLAP_SUPPORTED=1)
endif()
if(PULP_HAS_CLAP)
    target_link_libraries(pulp-clap-worker PRIVATE clap)
endif()
pulp_set_vellum_runtime_rpath(pulp-clap-worker "bin")

install(TARGETS pulp-clap-worker RUNTIME DESTINATION bin)

if(PULP_BUILD_TESTS)
    add_executable(pulp-test-isolated-clap-protocol "${PULP_ROOT_DIR}/test/test_isolated_clap_protocol.cpp")
    target_include_directories(pulp-test-isolated-clap-protocol PRIVATE
        "${PULP_ROOT_DIR}/core/host/include" "${PULP_ROOT_DIR}/core/host/src")
    target_link_libraries(pulp-test-isolated-clap-protocol PRIVATE
        pulp::audio pulp::format pulp::midi pulp::state Catch2::Catch2WithMain)
    if(WIN32)
        # Worker half of the Windows handshake, driven over a retained channel.
        add_executable(pulp-test-isolated-clap-windows-peer
            "${PULP_ROOT_DIR}/test/fixtures/isolated_clap/windows_handshake_peer.cpp")
        target_include_directories(pulp-test-isolated-clap-windows-peer PRIVATE
            "${PULP_ROOT_DIR}/core/host/src")
        target_link_libraries(pulp-test-isolated-clap-protocol PRIVATE pulp::platform)
        target_compile_definitions(pulp-test-isolated-clap-protocol PRIVATE
            PULP_ISOLATED_CLAP_WINDOWS_PEER="$<TARGET_FILE:pulp-test-isolated-clap-windows-peer>")
        add_dependencies(pulp-test-isolated-clap-protocol pulp-test-isolated-clap-windows-peer)
    endif()
    catch_discover_tests(pulp-test-isolated-clap-protocol)
endif()

# Asked on every platform: the retired-test list expects an answer about each
# entry, and this test's own condition is no single option.
set(_pulp_g9_retired FALSE)
if(PULP_BUILD_TESTS)
    pulp_test_retired_in_vellum_mode(cmake-g9-isolated-clap-sdk-consumer _pulp_g9_retired)
endif()
if(PULP_BUILD_TESTS AND APPLE AND PULP_HAS_CLAP AND CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
    add_executable(pulp-test-clap-worker-mismatched clap_worker_main.cpp)
    target_include_directories(pulp-test-clap-worker-mismatched PRIVATE "${PULP_ROOT_DIR}/core/host/src")
    target_link_libraries(pulp-test-clap-worker-mismatched PRIVATE pulp::host pulp::runtime clap)
    target_compile_definitions(pulp-test-clap-worker-mismatched PRIVATE
        PULP_ISOLATED_CLAP_SUPPORTED=1
        PULP_CLAP_WORKER_BUILD="0000000000000000000000000000000000000000000000000000000000000000")
    # The production worker source and fingerprint, plus a hello delay read
    # from the environment, so launch budgets are measured on a real worker.
    add_executable(pulp-test-clap-worker-delayed clap_worker_main.cpp)
    target_include_directories(pulp-test-clap-worker-delayed PRIVATE "${PULP_ROOT_DIR}/core/host/src")
    target_link_libraries(pulp-test-clap-worker-delayed PRIVATE pulp::host pulp::runtime clap)
    target_compile_definitions(pulp-test-clap-worker-delayed PRIVATE
        PULP_ISOLATED_CLAP_SUPPORTED=1
        PULP_CLAP_WORKER_TEST_HELLO_DELAY=1
        PULP_CLAP_WORKER_BUILD="${_clap_worker_fingerprint}")
    add_executable(pulp-test-isolated-clap-construction
        "${PULP_ROOT_DIR}/test/fixtures/isolated_clap/construction_probe.cpp")
    target_link_libraries(pulp-test-isolated-clap-construction PRIVATE pulp::host)
    add_dependencies(pulp-test-isolated-clap-construction pulp-clap-worker pulp-test-clap-worker-mismatched)
    add_library(pulp-isolated-clap-fixture MODULE "${PULP_ROOT_DIR}/test/fixtures/isolated_clap/plugin.cpp")
    target_link_libraries(pulp-isolated-clap-fixture PRIVATE clap)
    set_target_properties(pulp-isolated-clap-fixture PROPERTIES PREFIX "" SUFFIX ".clap")
    add_executable(pulp-test-isolated-clap-worker "${PULP_ROOT_DIR}/test/test_isolated_clap_worker.cpp"
        "${PULP_ROOT_DIR}/test/test_isolated_clap_launch_budget.cpp")
    target_link_libraries(pulp-test-isolated-clap-worker PRIVATE pulp::host Catch2::Catch2WithMain)
    target_include_directories(pulp-test-isolated-clap-worker PRIVATE "${PULP_ROOT_DIR}/core/host/src")
    target_compile_definitions(pulp-test-isolated-clap-worker PRIVATE
        PULP_ISOLATED_CLAP_FIXTURE="$<TARGET_FILE:pulp-isolated-clap-fixture>"
        PULP_CLAP_WORKER_PATH="$<TARGET_FILE:pulp-clap-worker>"
        PULP_MISMATCHED_CLAP_WORKER_PATH="$<TARGET_FILE:pulp-test-clap-worker-mismatched>"
        PULP_DELAYED_CLAP_WORKER_PATH="$<TARGET_FILE:pulp-test-clap-worker-delayed>")
    add_dependencies(pulp-test-isolated-clap-worker pulp-isolated-clap-fixture pulp-clap-worker
        pulp-test-clap-worker-mismatched pulp-test-clap-worker-delayed)
    target_sources(pulp-test-isolated-clap-worker PRIVATE
        "${PULP_ROOT_DIR}/test/native_components/rt_intercept_test_support.cpp"
        "${PULP_ROOT_DIR}/test/fixtures/isolated_clap/callback_syscall_traps.cpp")
    target_sources(pulp-test-isolated-clap-worker PRIVATE
        "${PULP_ROOT_DIR}/test/native_components/rt_lock_interpose.cpp")
    target_compile_definitions(pulp-test-isolated-clap-worker PRIVATE
        PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1)
    catch_discover_tests(pulp-test-isolated-clap-worker PROPERTIES
        TIMEOUT 60
        RESOURCE_LOCK pulp_realtime_worker_pool)
    add_test(NAME isolated-clap-construction-recovery
        COMMAND pulp-test-isolated-clap-construction
            "$<TARGET_FILE:pulp-test-clap-worker-mismatched>"
            "$<TARGET_FILE:pulp-clap-worker>"
            "$<TARGET_FILE:pulp-isolated-clap-fixture>" complete)
    set_tests_properties(isolated-clap-construction-recovery PROPERTIES TIMEOUT 20 LABELS "host")
    # An instrumented producer (a sanitizer or coverage lane) installs static
    # libraries that reference its runtime, so the consumer is built with the
    # producer's configuration and instrumentation.
    string(JOIN " " _pulp_g9_instrumentation_compile_flags
        ${PULP_SANITIZER_COMPILE_FLAGS} ${PULP_COVERAGE_COMPILE_FLAGS})
    string(JOIN " " _pulp_g9_instrumentation_link_flags
        ${PULP_SANITIZER_LINK_FLAGS} ${PULP_COVERAGE_LINK_FLAGS})
    if(NOT _pulp_g9_retired)
        add_test(NAME cmake-g9-isolated-clap-sdk-consumer
            COMMAND "${CMAKE_COMMAND}"
                "-DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}"
                "-DPULP_SOURCE_DIR=${PULP_ROOT_DIR}"
                "-DPULP_FIXTURE=$<TARGET_FILE:pulp-isolated-clap-fixture>"
                "-DPULP_PARENT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
                "-DPULP_PARENT_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
                "-DPULP_PARENT_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}"
                "-DPULP_PARENT_SANITIZER=${PULP_SANITIZER}"
                "-DPULP_PARENT_CXX_FLAGS=${CMAKE_CXX_FLAGS} ${_pulp_g9_instrumentation_compile_flags}"
                "-DPULP_PARENT_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS} ${_pulp_g9_instrumentation_link_flags}"
                -P "${PULP_ROOT_DIR}/test/cmake/test_g9_isolated_clap_sdk_consumer.cmake")
        set_tests_properties(cmake-g9-isolated-clap-sdk-consumer PROPERTIES TIMEOUT 600 LABELS "installed-sdk;host")
    endif()
endif()

# The Windows worker suite: the production worker, a mismatched-build worker
# and the lifecycle fixture as a plain .clap module, driven through the public
# loader. It is owner-run on the Windows Server VM (docs/guides/isolated-clap-worker.md).
if(PULP_BUILD_TESTS AND _pulp_isolated_clap_windows)
    add_executable(pulp-test-clap-worker-mismatched clap_worker_main.cpp)
    target_include_directories(pulp-test-clap-worker-mismatched PRIVATE "${PULP_ROOT_DIR}/core/host/src")
    target_link_libraries(pulp-test-clap-worker-mismatched PRIVATE pulp::host pulp::runtime clap)
    target_compile_definitions(pulp-test-clap-worker-mismatched PRIVATE
        PULP_ISOLATED_CLAP_SUPPORTED=1
        PULP_CLAP_WORKER_BUILD="0000000000000000000000000000000000000000000000000000000000000000")
    add_library(pulp-isolated-clap-fixture MODULE "${PULP_ROOT_DIR}/test/fixtures/isolated_clap/plugin.cpp")
    target_link_libraries(pulp-isolated-clap-fixture PRIVATE clap)
    set_target_properties(pulp-isolated-clap-fixture PROPERTIES PREFIX "" SUFFIX ".clap")
    add_executable(pulp-test-isolated-clap-worker-windows
        "${PULP_ROOT_DIR}/test/test_isolated_clap_worker_windows.cpp"
        "${PULP_ROOT_DIR}/test/fixtures/isolated_clap/windows_callback_traps.cpp"
        "${PULP_ROOT_DIR}/test/harness/rt_allocation_probe.cpp")
    target_link_libraries(pulp-test-isolated-clap-worker-windows PRIVATE pulp::host Catch2::Catch2WithMain)
    target_include_directories(pulp-test-isolated-clap-worker-windows PRIVATE
        "${PULP_ROOT_DIR}/core/host/src" "${PULP_ROOT_DIR}/test")
    target_compile_definitions(pulp-test-isolated-clap-worker-windows PRIVATE
        PULP_ISOLATED_CLAP_FIXTURE="$<TARGET_FILE:pulp-isolated-clap-fixture>"
        PULP_CLAP_WORKER_PATH="$<TARGET_FILE:pulp-clap-worker>"
        PULP_MISMATCHED_CLAP_WORKER_PATH="$<TARGET_FILE:pulp-test-clap-worker-mismatched>")
    add_dependencies(pulp-test-isolated-clap-worker-windows
        pulp-isolated-clap-fixture pulp-clap-worker pulp-test-clap-worker-mismatched)
    catch_discover_tests(pulp-test-isolated-clap-worker-windows PROPERTIES
        TIMEOUT 120
        RESOURCE_LOCK pulp_realtime_worker_pool)
endif()
