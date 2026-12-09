function(_pulp_register_monitor_click_control_e2e)
    pulp_test_retired_in_vellum_mode(pulp-test-control-monitor-click-e2e _pulp_retired)
    if(_pulp_retired OR NOT APPLE OR IOS OR PULP_IOS OR NOT PULP_ENABLE_INSPECTOR OR
       NOT TARGET pulp::inspect-installed-host-runtime OR NOT TARGET pulp::host OR
       NOT TARGET pulp-cli OR NOT TARGET pulp-mcp)
        return()
    endif()

    set(_source "${CMAKE_SOURCE_DIR}/test/test_control_monitor_click_e2e.cpp")
    find_program(_monitor_click_codesign codesign REQUIRED)
    add_executable(pulp-control-monitor-click-proof-host "${_source}")
    target_compile_definitions(pulp-control-monitor-click-proof-host PRIVATE
        PULP_MONITOR_CLICK_PROOF_HOST=1)
    target_link_libraries(pulp-control-monitor-click-proof-host PRIVATE
        pulp::inspect-installed-host-runtime pulp::host)
    target_link_options(pulp-control-monitor-click-proof-host PRIVATE LINKER:-dead_strip_dylibs)
    _pulp_cache_control_declarations(pulp-control-monitor-click-proof-host developer-local
        "dev.pulp.instance/read@1;dev.pulp.session/control@1;dev.pulp.state/read@1;dev.pulp.state/parameter-gesture@1"
        FALSE)
    _pulp_configure_control_shipping(pulp-control-monitor-click-proof-host
        "dev.pulp.test.monitor-click" "Monitor Click Proof")
    _pulp_attach_control_shipping(pulp-control-monitor-click-proof-host
        pulp-control-monitor-click-proof-host Standalone)
    add_custom_command(TARGET pulp-control-monitor-click-proof-host POST_BUILD
        COMMAND "${_monitor_click_codesign}" --force --sign - --options library
            "$<TARGET_FILE:pulp-control-monitor-click-proof-host>"
        COMMAND /bin/chmod 0700 "$<TARGET_FILE:pulp-control-monitor-click-proof-host>"
        COMMAND /bin/chmod 0600
            "$<TARGET_FILE:pulp-control-monitor-click-proof-host>.inspector-capabilities.json"
        VERBATIM)

    add_executable(pulp-test-control-monitor-click-e2e
        "${_source}" "${CMAKE_SOURCE_DIR}/inspect/src/control_broker_daemon.cpp")
    pulp_test_deterministic_link(pulp-test-control-monitor-click-e2e)
    target_include_directories(pulp-test-control-monitor-click-e2e PRIVATE
        "${CMAKE_SOURCE_DIR}/inspect/src")
    target_compile_definitions(pulp-test-control-monitor-click-e2e PRIVATE
        PULP_SAMPLE_REGION_EDITABLE_STANDALONE="" PULP_SAMPLE_REGION_FROZEN_STANDALONE="")
    target_link_libraries(pulp-test-control-monitor-click-e2e PRIVATE
        pulp::inspect-client pulp::audio Catch2::Catch2WithMain)
    pulp_test_data(pulp-test-control-monitor-click-e2e
        PATHS examples/capability-control/state-client.mjs DEFINE PULP_MONITOR_CLICK_SOURCE)
    find_program(_monitor_click_node NAMES node nodejs)
    if(_monitor_click_node)
        target_compile_definitions(pulp-test-control-monitor-click-e2e PRIVATE
            PULP_MONITOR_CLICK_NODE="${_monitor_click_node}")
    endif()
    set_target_properties(pulp-test-control-monitor-click-e2e PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test/monitor-click-control")
    add_dependencies(pulp-test-control-monitor-click-e2e
        pulp-control-monitor-click-proof-host pulp-cli pulp-mcp)
    set_property(TARGET pulp-test-control-monitor-click-e2e APPEND PROPERTY LINK_DEPENDS
        "$<TARGET_FILE:pulp-control-monitor-click-proof-host>" "$<TARGET_FILE:pulp-cli>"
        "$<TARGET_FILE:pulp-mcp>")
    set(_bin "$<TARGET_FILE_DIR:pulp-test-control-monitor-click-e2e>")
    set(_test "$<TARGET_FILE:pulp-test-control-monitor-click-e2e>")
    set(_host "$<TARGET_FILE:pulp-control-monitor-click-proof-host>")
    add_custom_command(TARGET pulp-test-control-monitor-click-e2e POST_BUILD
        COMMAND "${_monitor_click_codesign}" --force --sign - "${_test}"
        COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_FILE:pulp-cli>" "${_bin}/pulp"
        COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_FILE:pulp-mcp>" "${_bin}/pulp-mcp"
        COMMAND "${CMAKE_COMMAND}" -E copy "${_host}" "${_bin}/pulp-control-monitor-click-proof-host"
        COMMAND "${CMAKE_COMMAND}" -E copy "${_host}.inspector-capabilities.json"
            "${_bin}/pulp-control-monitor-click-proof-host.inspector-capabilities.json"
        COMMAND /bin/chmod 0700 "${_bin}/pulp-control-monitor-click-proof-host"
        COMMAND /bin/chmod 0600 "${_bin}/pulp-control-monitor-click-proof-host.inspector-capabilities.json"
        # The broker matches the signed test driver against this management-client alias.
        COMMAND "${CMAKE_COMMAND}" -E copy "${_test}" "${_bin}/pulp-control-broker"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${_bin}/tools/cli"
        COMMAND "${CMAKE_COMMAND}" -E copy "${_test}" "${_bin}/tools/cli/pulp-cpp"
        VERBATIM)
    pulp_scaled_test_timeout(_monitor_click_timeout 180)
    catch_discover_tests(pulp-test-control-monitor-click-e2e
        LABELS "inspect;control;monitor-click;e2e"
        PROPERTIES TIMEOUT "${_monitor_click_timeout}")
    pulp_test_spawns(pulp-test-control-monitor-click-e2e
        pulp-cli pulp-mcp pulp-control-monitor-click-proof-host)
    pulp_test_spawns(pulp-test-control-monitor-click-e2e NOT_RUN pulp-control-broker)
endfunction()

cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _pulp_register_monitor_click_control_e2e)
