set(_pulp_gpu_health_read_schema
    "${PULP_ROOT_DIR}/docs/contracts/gpu-health-read-result-v1.schema.json")
if(NOT EXISTS "${_pulp_gpu_health_read_schema}")
    message(FATAL_ERROR
        "Required GPU health-read schema is missing: ${_pulp_gpu_health_read_schema}")
endif()
file(READ "${_pulp_gpu_health_read_schema}" PULP_GPU_HEALTH_READ_SCHEMA_JSON)
configure_file(
    src/control_gpu_health_read_result_schema.hpp.in
    ${CMAKE_CURRENT_BINARY_DIR}/control_gpu_health_read_result_schema.hpp
    @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${_pulp_gpu_health_read_schema}")
unset(PULP_GPU_HEALTH_READ_SCHEMA_JSON)
unset(_pulp_gpu_health_read_schema)

add_library(pulp-inspect-protocol
    src/authentication.cpp
    src/capabilities.cpp
    src/control_json_safety.cpp
    src/control_json_schema.cpp
    src/control_manifest.cpp
    src/control_host_protocol_codec.cpp
    src/control_protocol.cpp
    src/control_protocol_codec.cpp
    src/control_protocol_fields.cpp
    src/control_vendor_operations.cpp
    src/main_thread_rpc.cpp
    src/protocol.cpp
    src/session.cpp
    src/test_input.cpp)
add_library(pulp::inspect-protocol ALIAS pulp-inspect-protocol)

target_include_directories(pulp-inspect-protocol
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_BINARY_DIR}
)
target_link_libraries(pulp-inspect-protocol PUBLIC pulp::runtime PRIVATE pulp::events)

if(NOT PULP_ENABLE_INSPECTOR)
    return()
endif()

add_library(pulp-inspect-control
    src/control_admission.cpp
    src/control_artifacts.cpp
    src/control_broker.cpp
    src/control_carrier.cpp
    src/control_connection_admission.cpp
    src/control_consent_authority.cpp
    src/control_endpoint.cpp
    src/control_executor_slot.cpp
    src/control_grants.cpp
    src/control_host_enrollment.cpp
    src/control_host_bootstrap.cpp
    src/control_host_preflight.cpp
    src/control_host_connection.cpp
    src/control_host_router.cpp
    src/control_identity.cpp
    src/control_operation_store.cpp
    src/control_operations.cpp
    src/control_peer.cpp
    src/control_private_store.cpp
    src/control_read_operations.cpp
    src/control_service.cpp)
target_sources(pulp-inspect-control PRIVATE
    src/control_trusted_host_inventory.cpp
    src/control_trusted_host_launcher.cpp)
if(APPLE AND NOT IOS AND NOT PULP_IOS)
    target_sources(pulp-inspect-control PRIVATE
        src/control_peer_mac.cpp
        src/control_static_code_identity_mac.cpp)
else()
    target_sources(pulp-inspect-control PRIVATE
        src/control_peer_stub.cpp
        src/control_static_code_identity_stub.cpp)
endif()
add_library(pulp::inspect-control ALIAS pulp-inspect-control)
target_include_directories(pulp-inspect-control
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
target_link_libraries(pulp-inspect-control
    PUBLIC pulp::inspect-protocol pulp::events pulp::platform)
if(APPLE AND NOT IOS AND NOT PULP_IOS)
    target_link_libraries(pulp-inspect-control PRIVATE
        "-framework Security" "-framework CoreFoundation")
elseif(WIN32)
    target_link_libraries(pulp-inspect-control PRIVATE Advapi32)
endif()

if(APPLE AND NOT IOS AND NOT PULP_IOS)
    add_executable(pulp-control-broker
        src/control_broker_daemon.cpp
        src/control_broker_daemon_main.cpp)
    target_include_directories(pulp-control-broker PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(pulp-control-broker PRIVATE
        PULP_CONTROL_SDK_VERSION="${PROJECT_VERSION}")
    target_link_libraries(pulp-control-broker PRIVATE pulp::inspect-control)
    if(PULP_BUILD_TESTS)
        find_program(_pulp_control_broker_codesign codesign REQUIRED)
        add_custom_command(TARGET pulp-control-broker POST_BUILD
            COMMAND "${_pulp_control_broker_codesign}" --force --sign -
                    "$<TARGET_FILE:pulp-control-broker>"
            COMMENT "Ad-hoc signing control broker"
            VERBATIM)
    endif()
    include(${CMAKE_SOURCE_DIR}/tools/cmake/PulpVellumRuntime.cmake)
    pulp_set_vellum_runtime_rpath(pulp-control-broker "${CMAKE_INSTALL_LIBEXECDIR}/pulp")
    install(TARGETS pulp-control-broker
        RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/pulp)
endif()

add_library(pulp-inspect-client
    src/control_client.cpp
    src/control_client_connection.cpp
    src/control_inspector_client.cpp
    src/control_health.cpp)
add_library(pulp::inspect-client ALIAS pulp-inspect-client)
target_include_directories(pulp-inspect-client
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
target_link_libraries(pulp-inspect-client
    PUBLIC pulp::inspect-control)

add_library(pulp-inspect-runtime
    src/control_gpu_health_provider.cpp
    src/control_gpu_health_read_executor.cpp
    src/control_host_development_executor.cpp
    src/control_sequencer_state_executor.cpp
    src/control_state_read_executor.cpp
    src/control_state_write_executor.cpp
    src/control_timeline_document_session_executor.cpp
    src/control_host_ui_executor.cpp
    src/control_main_thread_executor.cpp
    src/control_sequencer_transport_executor.cpp
    src/control_trace_session_executor.cpp
    src/control_vendor_operation_executor.cpp
    src/trace_inspector.cpp)
add_library(pulp::inspect-runtime ALIAS pulp-inspect-runtime)
target_include_directories(pulp-inspect-runtime
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
target_link_libraries(pulp-inspect-runtime
    PUBLIC
        pulp::inspect-control
        pulp::inspect-protocol
        pulp::events
        pulp::state
        pulp::playback
        pulp::timeline-editor
        pulp::timeline
    PRIVATE
        pulp::tool-gpu-health-model)

# Sample-region control drives a hosted SignalGraph, so it is a separate adapter
# archive: the shared control runtime must not acquire the plugin-host
# dependency merely by existing. The installed control SDK contract forbids
# pulp::host anywhere in pulp::inspect-runtime's link interface, and a PRIVATE
# link would still surface there as $<LINK_ONLY:pulp::host>. Only the
# control-enabled Standalone bridge links this archive.
if(TARGET pulp::host)
    add_library(pulp-inspect-sample-region-runtime
        src/control_sample_region_target.cpp
        src/control_sample_region_read_executor.cpp
        src/control_sample_region_edit_executor.cpp)
    add_library(pulp::inspect-sample-region-runtime ALIAS
        pulp-inspect-sample-region-runtime)
    target_include_directories(pulp-inspect-sample-region-runtime
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>)
    target_link_libraries(pulp-inspect-sample-region-runtime
        PUBLIC pulp::inspect-runtime pulp::host)
endif()

# Executes against pulp::host, which iOS does not build.
if(TARGET pulp::host)
    add_library(pulp-inspect-graph-runtime
        src/control_signal_graph_executor.cpp)
    add_library(pulp::inspect-graph-runtime ALIAS pulp-inspect-graph-runtime)
    target_include_directories(pulp-inspect-graph-runtime
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>)
    target_link_libraries(pulp-inspect-graph-runtime
        PUBLIC pulp::inspect-runtime pulp::host)
endif()

# The canonical ordinary-Standalone host bridge is isolated from both the base
# Standalone archive and every production-stripped plugin artifact. Only an
# explicitly control-enabled executable links this archive and installs its
# lifecycle factory.
#
# The full composition drives Pulp's own view layer: ViewBridge, the inspector
# overlay, UI capture and input, and GPU health read from the editor's frames.
# Where the UI comes from Vellum in tree that layer is not built; the archive
# holds the contract composition instead: the same installed host, session
# control and processor- and state-facing operations, with no editor view. With
# the GPU off it holds the minimal composition (session describe and state
# read). PULP_CONTROL_STANDALONE_COMPOSITION records which one it holds; the
# installed control host declares its capabilities from it.
if(APPLE AND PULP_ENABLE_GPU AND NOT IOS AND NOT PULP_IOS
        AND NOT PULP_UI_FROM_VELLUM_IN_TREE)
    set(_pulp_inspect_standalone_composition full)
    set(_pulp_inspect_standalone_runtime_source src/control_standalone_host.cpp)
elseif(APPLE AND PULP_ENABLE_GPU AND NOT IOS AND NOT PULP_IOS)
    set(_pulp_inspect_standalone_composition contract)
    set(_pulp_inspect_standalone_runtime_source src/control_standalone_host_contract.cpp)
else()
    set(_pulp_inspect_standalone_composition minimal)
    set(_pulp_inspect_standalone_runtime_source src/control_standalone_host_minimal.cpp)
endif()
add_library(pulp-inspect-standalone-runtime
    ${_pulp_inspect_standalone_runtime_source})
add_library(pulp::inspect-standalone-runtime ALIAS
    pulp-inspect-standalone-runtime)
# Exported, so pulp_add_plugin reads the same answer from an installed SDK.
set_target_properties(pulp-inspect-standalone-runtime PROPERTIES
    PULP_CONTROL_STANDALONE_COMPOSITION "${_pulp_inspect_standalone_composition}"
    EXPORT_PROPERTIES PULP_CONTROL_STANDALONE_COMPOSITION)
target_include_directories(pulp-inspect-standalone-runtime
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
target_link_libraries(pulp-inspect-standalone-runtime
    PUBLIC pulp::inspect-runtime pulp::format)

if(TARGET pulp::host)
    target_compile_definitions(pulp-inspect-standalone-runtime PRIVATE
        PULP_HAS_SAMPLE_REGION_CONTROL=1)
    target_link_libraries(pulp-inspect-standalone-runtime
        PUBLIC pulp::inspect-sample-region-runtime pulp-inspect-graph-runtime)
endif()

# Opt-in semantic vendor operations (presets, patch, offline render). Only a
# target that declares vendor operations links it, through
# CONTROL_VENDOR_SOURCES.
add_library(pulp-inspect-agent-toolkit src/control_agent_toolkit.cpp)
add_library(pulp::inspect-agent-toolkit ALIAS pulp-inspect-agent-toolkit)
target_include_directories(pulp-inspect-agent-toolkit
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
target_link_libraries(pulp-inspect-agent-toolkit
    PUBLIC pulp::inspect-runtime pulp::format pulp::state)

# Exact-target UI capture/input remains an optional adapter so the common
# control runtime does not acquire a renderer dependency.
add_library(pulp-inspect-ui-runtime
    src/control_gpu_health_view_adapter.cpp
    src/control_standalone_ui_adapter.cpp)
add_library(pulp::inspect-ui-runtime ALIAS pulp-inspect-ui-runtime)
target_include_directories(pulp-inspect-ui-runtime
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
target_link_libraries(pulp-inspect-ui-runtime
    PUBLIC pulp::inspect-runtime pulp::view)
if(PULP_UI_FROM_VELLUM_IN_TREE)
    target_compile_definitions(pulp-inspect-ui-runtime PUBLIC PULP_INSPECT_VELLUM_SPELLING=1)
endif()

if(_pulp_inspect_standalone_composition STREQUAL "full")
    target_link_libraries(pulp-inspect-standalone-runtime
        PUBLIC pulp-inspect pulp-inspect-ui-runtime)
elseif(_pulp_inspect_standalone_composition STREQUAL "contract")
    # The installed host without Motion, so the Standalone links no view.
    target_link_libraries(pulp-inspect-standalone-runtime
        PUBLIC pulp-inspect-installed-host-runtime)
endif()

# T0 offline integration is a separate headless adapter archive so the shared
# control runtime does not acquire format/view dependencies merely by existing.
add_library(pulp-inspect-offline-runtime
    src/control_offline_render_executor.cpp)
add_library(pulp::inspect-offline-runtime ALIAS pulp-inspect-offline-runtime)
target_include_directories(pulp-inspect-offline-runtime
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
target_link_libraries(pulp-inspect-offline-runtime
    PUBLIC pulp::inspect-control pulp::format)

add_library(pulp-inspect-telemetry
    src/control_telemetry_tap.cpp
    src/value_channel_telemetry_broker.cpp)
add_library(pulp::inspect-telemetry ALIAS pulp-inspect-telemetry)
target_include_directories(pulp-inspect-telemetry
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
target_link_libraries(pulp-inspect-telemetry
    PUBLIC
        pulp::inspect-protocol
        pulp::dataplane)

add_library(pulp-inspect-observability-objects OBJECT
    src/control_host_observability_bundle.cpp)
target_include_directories(pulp-inspect-observability-objects PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(pulp-inspect-observability-objects PRIVATE
    pulp::inspect-runtime pulp::inspect-telemetry)
add_library(pulp-inspect-observability-runtime STATIC
    $<TARGET_OBJECTS:pulp-inspect-observability-objects>)
add_library(pulp::inspect-observability-runtime ALIAS pulp-inspect-observability-runtime)
target_include_directories(pulp-inspect-observability-runtime
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
target_link_libraries(pulp-inspect-observability-runtime
    PUBLIC
        pulp::inspect-runtime
        pulp::inspect-telemetry)

# The installed T1 host builds without a view layer: a host composed without
# Motion links this archive and nothing that names a view, so a
# library-validated host loads no UI runtime library. pulp-inspect carries the
# same objects for hosts that compose Motion. The observability objects are
# therefore in three archives (this one, pulp-inspect-observability-runtime and
# pulp-inspect); a host links exactly one of them, or the linker keeps whichever
# copy it meets first.
add_library(pulp-inspect-installed-host-objects OBJECT
    src/control_installed_host.cpp)
target_include_directories(pulp-inspect-installed-host-objects PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(pulp-inspect-installed-host-objects PRIVATE
    pulp::inspect-runtime pulp::inspect-telemetry)
add_library(pulp-inspect-installed-host-runtime STATIC
    $<TARGET_OBJECTS:pulp-inspect-observability-objects>
    $<TARGET_OBJECTS:pulp-inspect-installed-host-objects>)
add_library(pulp::inspect-installed-host-runtime ALIAS pulp-inspect-installed-host-runtime)
target_include_directories(pulp-inspect-installed-host-runtime
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
target_link_libraries(pulp-inspect-installed-host-runtime
    PUBLIC
        pulp::inspect-runtime
        pulp::inspect-telemetry)

add_library(pulp-inspect-authoring src/tweak_store.cpp)
add_library(pulp::inspect-authoring ALIAS pulp-inspect-authoring)
target_include_directories(pulp-inspect-authoring
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
target_link_libraries(pulp-inspect-authoring PUBLIC pulp::runtime)

if(PULP_ENABLE_GPU AND NOT ANDROID AND NOT IOS)
# Arbitrary live-realm execution is a separate authoring archive. Safe
# protocol, transport, client, runtime, and visual inspector targets never
# link it; an explicitly opted-in host injects RuntimeEvaluator.
add_library(pulp-inspect-runtime-eval src/runtime_eval_component.cpp)
add_library(pulp::inspect-runtime-eval ALIAS pulp-inspect-runtime-eval)
target_include_directories(pulp-inspect-runtime-eval
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
target_link_libraries(pulp-inspect-runtime-eval PRIVATE pulp::view)
if(PULP_UI_FROM_VELLUM_IN_TREE)
    # ScriptInspectorBridge is Pulp's, kept in core/view, and core/view is not
    # built here. This archive is its only consumer, so it compiles the kept
    # source against Vellum's script engine and inspector port. core/ may not
    # name a Vellum header, so the two kept files are read from their own path
    # and rewritten into the build tree: only their includes and the forward
    # declarations of the types Vellum now owns change. They stay in
    # namespace pulp::view.
    set(_pulp_kept_view_dir "${PULP_ROOT_DIR}/core/view")
    set(_pulp_kept_hpp "${_pulp_kept_view_dir}/include/pulp/view/script_inspector_bridge.hpp")
    set(_pulp_kept_cpp "${_pulp_kept_view_dir}/src/script_inspector_bridge.cpp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${_pulp_kept_hpp}" "${_pulp_kept_cpp}")
    file(READ "${_pulp_kept_hpp}" _pulp_kept_text)
    string(REPLACE "#include <pulp/view/script_inspector_port.hpp>"
        "#include <vellum/view/script_inspector_port.hpp>\n#include <vellum/view/scripted_ui.hpp>" _pulp_kept_text "${_pulp_kept_text}")
    string(REPLACE "\nclass ScriptEngine;\n"
        "\nusing ::vellum::view::CapabilitySet;\nusing ::vellum::view::ScriptEngine;\nusing ::vellum::view::ScriptInspectorPort;\n"
        _pulp_kept_text "${_pulp_kept_text}")
    string(REPLACE "\nclass ScriptedUiSession;\n" "\nusing ::vellum::view::ScriptedUiSession;\n"
        _pulp_kept_text "${_pulp_kept_text}")
    foreach(_pulp_kept_marker IN ITEMS "vellum/view/script_inspector_port.hpp"
            "using ::vellum::view::ScriptEngine;" "using ::vellum::view::ScriptedUiSession;")
        if(NOT _pulp_kept_text MATCHES "${_pulp_kept_marker}")
            message(FATAL_ERROR "inspect: the kept script_inspector_bridge.hpp changed shape; "
                "update the in-tree Vellum rewrite (missing '${_pulp_kept_marker}')")
        endif()
    endforeach()
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/kept/pulp/view/script_inspector_bridge.hpp" "${_pulp_kept_text}")
    # The installed SDK ships this rewritten copy; the install rules read the
    # path from here rather than repeating it.
    set_property(GLOBAL PROPERTY PULP_INSPECT_KEPT_BRIDGE_HEADER
        "${CMAKE_CURRENT_BINARY_DIR}/kept/pulp/view/script_inspector_bridge.hpp")
    file(READ "${_pulp_kept_cpp}" _pulp_kept_text)
    foreach(_pulp_kept_header IN ITEMS js_engine script_engine scripted_ui)
        string(REPLACE "#include <pulp/view/${_pulp_kept_header}.hpp>"
            "#include <vellum/view/${_pulp_kept_header}.hpp>" _pulp_kept_text "${_pulp_kept_text}")
        if(NOT _pulp_kept_text MATCHES "vellum/view/${_pulp_kept_header}.hpp")
            message(FATAL_ERROR "inspect: the kept script_inspector_bridge.cpp no longer includes "
                "pulp/view/${_pulp_kept_header}.hpp; update the in-tree Vellum rewrite")
        endif()
    endforeach()
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/kept/script_inspector_bridge.cpp" "${_pulp_kept_text}")
    target_sources(pulp-inspect-runtime-eval PRIVATE
        "${CMAKE_CURRENT_BINARY_DIR}/kept/script_inspector_bridge.cpp")
    target_include_directories(pulp-inspect-runtime-eval PRIVATE
        "${CMAKE_CURRENT_BINARY_DIR}/kept")
    target_compile_definitions(pulp-inspect-runtime-eval PUBLIC PULP_INSPECT_VELLUM_SPELLING=1)
    unset(_pulp_kept_view_dir)
    unset(_pulp_kept_hpp)
    unset(_pulp_kept_cpp)
    unset(_pulp_kept_text)
endif()

add_library(pulp-inspect)
add_library(pulp::inspect ALIAS pulp-inspect)

target_include_directories(pulp-inspect
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_sources(pulp-inspect PRIVATE
    $<TARGET_OBJECTS:pulp-inspect-observability-objects>
    $<TARGET_OBJECTS:pulp-inspect-installed-host-objects>
    src/inspector_overlay.cpp
    src/inspector_overlay_field_edit.cpp
    src/inspector_overlay_knobs.cpp
    src/inspector_overlay_zoom.cpp
    src/inspector_overlay_pass_viewer.cpp
    src/inspector_overlay_paint.cpp
    src/inspector_window.cpp
    src/state_inspector.cpp
    src/console_capture.cpp
    src/audio_inspector.cpp
    src/domain_handler.cpp
    src/domain_handler_capture.cpp
    src/domain_handler_render.cpp
    src/domain_handler_inspector.cpp
    src/domain_runtime.cpp
    src/editor_url.cpp
    src/source_jump.cpp
    src/control_motion_executor.cpp
    src/motion_inspector.cpp
    src/motion_scrubber.cpp
    src/agent_request_queue.cpp
)

target_link_libraries(pulp-inspect
    PUBLIC pulp::view pulp::render pulp::state pulp::events pulp::audio pulp::dataplane
    PRIVATE
        pulp::inspect-runtime
        pulp::inspect-telemetry
        pulp::inspect-authoring)

if(PULP_UI_FROM_VELLUM_IN_TREE)
    # No <pulp/view> headers here: the overlay builds on Vellum's view mirror
    # (inspect/include/pulp/inspect/ui_spelling.hpp). ViewInspector is the
    # Vellum-view tree walker in pulp-vellum-components, and the atlas
    # inventory is a Pulp-owned header in the retained GPU device include root.
    target_link_libraries(pulp-inspect PUBLIC pulp::vellum-components pulp::gpu-device-api)
    target_compile_definitions(pulp-inspect PUBLIC PULP_INSPECT_VELLUM_SPELLING=1)
endif()
endif()

# Configure-time dependency proof: these base targets must remain usable
# without pulling the high-risk evaluator archive into their link closure.
foreach(_pulp_eval_free_target IN ITEMS
        pulp-inspect-protocol
        pulp-inspect-control
        pulp-inspect-client
        pulp-inspect-runtime
        pulp-inspect-sample-region-runtime
        pulp-inspect-offline-runtime
        pulp-inspect-telemetry
        pulp-inspect-authoring
        pulp-inspect
        pulp-format)
    if(TARGET ${_pulp_eval_free_target})
        get_target_property(_pulp_private_links ${_pulp_eval_free_target} LINK_LIBRARIES)
        get_target_property(_pulp_public_links ${_pulp_eval_free_target} INTERFACE_LINK_LIBRARIES)
        if("${_pulp_private_links};${_pulp_public_links}" MATCHES
           "pulp::inspect-runtime-eval|pulp-inspect-runtime-eval")
            message(FATAL_ERROR
                "${_pulp_eval_free_target} must not depend on pulp-inspect-runtime-eval")
        endif()
    endif()
endforeach()
unset(_pulp_eval_free_target)
unset(_pulp_private_links)
unset(_pulp_public_links)

# Configure-time dependency proof: the installed control SDK targets must stay
# free of the plugin-host archive. The installed-consumer smoke enforces the
# same contract, but only on a GPU macOS build tree; this fails closed on every
# platform that configures. A PRIVATE link is rejected too: on a static archive
# it still reaches the consumer as $<LINK_ONLY:pulp::host>.
foreach(_pulp_host_free_target IN ITEMS
        pulp-inspect-protocol
        pulp-inspect-control
        pulp-inspect-client
        pulp-inspect-runtime)
    if(TARGET ${_pulp_host_free_target})
        get_target_property(_pulp_private_links ${_pulp_host_free_target} LINK_LIBRARIES)
        get_target_property(_pulp_public_links ${_pulp_host_free_target} INTERFACE_LINK_LIBRARIES)
        if("${_pulp_private_links};${_pulp_public_links}" MATCHES
           "pulp::host|pulp-host")
            message(FATAL_ERROR
                "${_pulp_host_free_target} must not depend on pulp-host; "
                "host-backed control belongs in pulp-inspect-sample-region-runtime "
                "or another adapter archive")
        endif()
    endif()
endforeach()
unset(_pulp_host_free_target)
unset(_pulp_private_links)
unset(_pulp_public_links)
