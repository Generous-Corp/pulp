// mcp_tools.hpp — MCP tool-call handlers for pulp-mcp.
//
// Each handler takes the raw `params` JSON of a tools/call request and
// returns the tool result payload (json_tool_payload-wrapped structured
// content).
//
// pulp_mcp.cpp's protocol dispatcher routes tool names to these.

#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace pulp_mcp {

struct InspectorMcpToolDescriptor {
    std::string_view name;
    std::string_view method;
};

struct TraceAnalyzeProcessLimits {
    int timeout_ms;
    std::size_t max_output_bytes;
};

std::span<const InspectorMcpToolDescriptor> inspector_mcp_tool_registry();
const InspectorMcpToolDescriptor* find_inspector_mcp_tool(std::string_view name);
std::string_view inspector_mcp_tool_capability(const InspectorMcpToolDescriptor& tool);
bool decorate_inspector_mcp_tool_descriptions(std::string& tools_json);

std::string handle_build(const std::string& params_json);
std::string handle_test(const std::string& params_json);
std::string handle_status(const std::string& params_json);
std::string handle_graph(const std::string& params_json);
void configure_graph_executable(std::string executable_path);
std::string handle_validate(const std::string& params_json);
std::string handle_gpu_doctor(const std::string& params_json);
std::string handle_gpu_recipes(const std::string& params_json);
std::string handle_gpu_probe(const std::string& params_json);
/// Capture pulp-mcp's launch identity before a tool call can change cwd.
void configure_gpu_doctor_executable(std::string executable_path);
std::string handle_trace_analyze(const std::string& params_json);
/// Capture pulp-mcp's launch identity for cwd-independent trace CLI resolution.
void configure_trace_analyze_executable(std::string executable_path);
/// The outer MCP allowance. It must remain strictly subordinate to the CLI's
/// own trace_processor deadline, output cap, and process-tree cleanup.
TraceAnalyzeProcessLimits trace_analyze_process_limits();
/// Tests only: scale the outer allowance without making production policy
/// controllable through inherited environment variables.
void configure_trace_analyze_process_limits_for_testing(
    std::optional<TraceAnalyzeProcessLimits> limits);
/// True when a UI tool call names a bundle and so runs on the Vellum app host.
bool ui_request_uses_vellum_host(const std::string& params_json);
/// Render a bundle through `vellum-app-host`; returns an MCP image block.
std::string handle_ui_screenshot(const std::string& params_json);
/// Render a built-in demo or script fixture through the source-built
/// `pulp-screenshot`; a missing or failing binary is a typed error.
std::string handle_fixture_screenshot(const std::string& params_json);
/// Tree dump (node ids and boxes) of a bundle through `vellum-app-host`.
std::string handle_ui_view_tree(const std::string& params_json);
/// Press a node (by id, or the deepest pressable node at x,y) and return the
/// resulting tree and frame.
std::string handle_ui_simulate_click(const std::string& params_json);
std::string handle_minos(const std::string& params_json);
std::string handle_kit(const std::string& params_json);
std::string handle_kit_search(const std::string& params_json);
std::string handle_kit_validate(const std::string& params_json);
std::string handle_kit_inspect(const std::string& params_json);
std::string handle_kit_plan(const std::string& params_json);
std::string handle_kit_verify(const std::string& params_json);
std::string handle_kit_apply(const std::string& params_json);
std::string handle_kit_remove(const std::string& params_json);
std::string handle_kit_pack(const std::string& params_json);
std::string handle_kit_publish_check(const std::string& params_json);
std::string handle_kit_init(const std::string& params_json);
std::string handle_content(const std::string& params_json);
std::string handle_content_validate(const std::string& params_json);
std::string handle_content_preview(const std::string& params_json);
std::string handle_content_install(const std::string& params_json);
std::string handle_content_update(const std::string& params_json);
std::string handle_content_list(const std::string& params_json);
std::string handle_content_rescan(const std::string& params_json);
std::string handle_content_remove(const std::string& params_json);
std::string handle_content_reveal(const std::string& params_json);
std::string handle_audio_model_status(const std::string& params_json);
std::string handle_audio_model_list(const std::string& params_json);
std::string handle_audio_model_activate(const std::string& params_json);
std::string handle_audio_read_bundle(const std::string& params_json);
std::string handle_audio_excerpt_find(const std::string& params_json);
std::string handle_audio_probe_json(const std::string& params_json);
std::string handle_audio_scope(const std::string& params_json);
std::string handle_audio_spectrogram(const std::string& params_json);
std::string handle_audio_waveform(const std::string& params_json);
std::string handle_audio_plugin_inspect(const std::string& params_json);
std::string handle_audio_file_inspect(const std::string& params_json);
std::string handle_audio_render(const std::string& params_json);
std::string handle_audio_validate(const std::string& params_json);
/// Capture the MCP launch path before an upgrade can replace the executable.
void configure_audio_cli_executable(std::string executable_path);
std::string handle_audio_compare(const std::string& params_json);
#if PULP_MCP_ENABLE_TIMELINE_TOOLS
std::string handle_timeline_project_open(const std::string& params_json);
std::string handle_timeline_command_apply(const std::string& params_json);
std::string handle_timeline_diff(const std::string& params_json);
std::string handle_timeline_undo(const std::string& params_json);
std::string handle_timeline_redo(const std::string& params_json);
std::string handle_timeline_validate(const std::string& params_json);
std::string handle_timeline_explain(const std::string& params_json);
std::string handle_timeline_render(const std::string& params_json);
std::string handle_timeline_export(const std::string& params_json);
std::string handle_timeline_import(const std::string& params_json);
std::string handle_timeline_view_outline(const std::string& params_json);
std::string handle_timeline_view_region(const std::string& params_json);
std::string handle_timeline_view_diff(const std::string& params_json);
std::string handle_timeline_device_catalog(const std::string& params_json);
std::optional<std::string> handle_timeline_tool(std::string_view name,
                                                const std::string& params_json);
/// Descriptors for the timeline read-projection tools.
///
/// These are hand-written rather than generated because the generated timeline
/// catalog is pinned to exactly the ten document-editing tools it describes.
std::string timeline_view_mcp_tools_json_fragment();
#endif
std::string handle_inspect_pending_requests(const std::string& params_json);

} // namespace pulp_mcp
