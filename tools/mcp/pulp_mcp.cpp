// pulp-mcp — MCP (Model Context Protocol) server for Pulp
// Exposes Pulp operations as tools via stdin/stdout JSON-RPC 2.0

#include <algorithm>
#include <iterator>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if PULP_MCP_ENABLE_INSPECTOR_CLIENT
#include <pulp/inspect/control_inspector_client.hpp>
#endif
#include <pulp/inspect/capabilities.hpp>
#include <pulp/inspect/protocol.hpp>
#include <pulp/tools/audio/excerpt_service.hpp>
#include <pulp/tools/audio/model_store.hpp>
#include <pulp/tools/audio/service.hpp>
#include <pulp_tooling/gpu_probe/probe_result.hpp>

#include <choc/text/choc_JSON.h>

#include "gpu_health_result_schema.h"
#include "gpu_probe_result_schema.h"
#include "mcp_command.hpp"
#include "mcp_compat.hpp"
#include "mcp_control_tools.hpp"
#include "mcp_json.hpp"
#include "mcp_server.hpp"
#include "mcp_shell.hpp"
#include "mcp_tools.hpp"
#include "mcp_tools_internal.hpp"
#include "pulp_mcp_version.h"
#if PULP_MCP_ENABLE_TIMELINE_TOOLS
#include "timeline_mcp_tools.h"
#endif

namespace fs = std::filesystem;

// JSON-RPC framing + field extraction live in mcp_json.hpp, and project
// SDK-compat resolution lives in mcp_compat.hpp. Pull the helpers into
// file scope so the rest of this TU keeps its existing unqualified call
// sites.
using pulp_mcp::compare_semver;
using pulp_mcp::compat_error_payload;
using pulp_mcp::extract_bool;
using pulp_mcp::extract_double;
using pulp_mcp::extract_int;
using pulp_mcp::extract_raw;
using pulp_mcp::extract_string;
using pulp_mcp::handle_compat;
using pulp_mcp::json_error;
using pulp_mcp::json_result;
using pulp_mcp::json_string;
using pulp_mcp::json_tool_payload;
using pulp_mcp::min_sdk_for_tool;
using pulp_mcp::resolve_project_sdk_version;
// Shell-execution + tool handlers live in mcp_shell.hpp /
// mcp_tools.{hpp,cpp}.
using pulp_mcp::exec;
using pulp_mcp::find_inspector_mcp_tool;
using pulp_mcp::find_project_root;
using pulp_mcp::handle_audio_compare;
using pulp_mcp::handle_audio_excerpt_find;
using pulp_mcp::handle_audio_file_inspect;
using pulp_mcp::handle_audio_model_activate;
using pulp_mcp::handle_audio_model_list;
using pulp_mcp::handle_audio_model_status;
using pulp_mcp::handle_audio_plugin_inspect;
using pulp_mcp::handle_audio_probe_json;
using pulp_mcp::handle_audio_read_bundle;
using pulp_mcp::handle_audio_render;
using pulp_mcp::handle_audio_scope;
using pulp_mcp::handle_audio_spectrogram;
using pulp_mcp::handle_audio_validate;
using pulp_mcp::handle_audio_waveform;
using pulp_mcp::handle_build;
using pulp_mcp::handle_content;
using pulp_mcp::handle_content_install;
using pulp_mcp::handle_content_list;
using pulp_mcp::handle_content_preview;
using pulp_mcp::handle_content_remove;
using pulp_mcp::handle_content_rescan;
using pulp_mcp::handle_content_reveal;
using pulp_mcp::handle_content_update;
using pulp_mcp::handle_content_validate;
using pulp_mcp::handle_gpu_doctor;
using pulp_mcp::handle_gpu_probe;
using pulp_mcp::handle_gpu_recipes;
using pulp_mcp::handle_inspect_pending_requests;
using pulp_mcp::handle_kit;
using pulp_mcp::handle_kit_apply;
using pulp_mcp::handle_kit_init;
using pulp_mcp::handle_kit_inspect;
using pulp_mcp::handle_kit_pack;
using pulp_mcp::handle_kit_plan;
using pulp_mcp::handle_kit_publish_check;
using pulp_mcp::handle_kit_remove;
using pulp_mcp::handle_kit_search;
using pulp_mcp::handle_kit_validate;
using pulp_mcp::handle_kit_verify;
using pulp_mcp::handle_minos;
using pulp_mcp::handle_status;
using pulp_mcp::handle_test;
using pulp_mcp::handle_trace_analyze;
using pulp_mcp::handle_ui_screenshot;
using pulp_mcp::handle_ui_simulate_click;
using pulp_mcp::handle_ui_view_tree;
using pulp_mcp::ui_request_uses_vellum_host;
#if PULP_MCP_ENABLE_TIMELINE_TOOLS
using pulp_mcp::handle_timeline_tool;
#endif
using pulp_mcp::handle_validate;
using pulp_mcp::shell_quote;

namespace {

#if PULP_MCP_ENABLE_INSPECTOR_CLIENT
std::shared_ptr<pulp::inspect::InspectorControlSessionOpener> g_trace_session_opener;

struct InspectorCommandResult {
    pulp::inspect::InspectorClientResult client;
    std::string output;

    bool succeeded() const {
        return client.succeeded();
    }
};

InspectorCommandResult
format_inspector_command_result(pulp::inspect::InspectorClientResult result) {
    const auto output = result.response.is_error
                            ? "Error [" + result.response.error_code +
                                  "]: " + result.response.params_json +
                                  (result.response.error_data_json.empty() ||
                                           result.response.error_data_json == "{}"
                                       ? std::string{}
                                       : "\n" + result.response.error_data_json)
                            : result.response.params_json;
    return {std::move(result), output};
}

InspectorCommandResult run_control_trace_command(const std::string& method,
                                                 const std::string& params_json = "{}") {
    if (g_trace_session_opener)
        return format_inspector_command_result(
            pulp::inspect::request_control_inspector(*g_trace_session_opener, method, params_json));
    return format_inspector_command_result(
        pulp::inspect::request_control_inspector(method, params_json));
}
#else
std::string inspector_component_unavailable_payload() {
    constexpr auto message = "Development Inspector unavailable: pulp-mcp was built with "
                             "PULP_ENABLE_INSPECTOR=OFF";
    return std::string("{\"content\":[{\"type\":\"text\",\"text\":") + json_string(message) +
           "}],\"isError\":true,\"structuredContent\":{\"ok\":false,"
           "\"error\":{\"code\":\"component_unavailable\",\"message\":" +
           json_string(message) + ",\"data\":{}}}}";
}

struct InspectorCommandResult {
    std::string output;

    bool succeeded() const {
        return false;
    }
};

InspectorCommandResult run_control_trace_command(const std::string&, const std::string& = "{}") {
    return {inspector_component_unavailable_payload()};
}
#endif

struct InspectorToolArguments {
    choc::value::Value arguments;
    bool has_legacy_selector = false;
};

bool strict_json_lexemes(std::string_view json) {
    const auto is_hex = [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    };
    const auto is_delimiter = [](char c) {
        return c == ',' || c == ']' || c == '}' || c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };

    bool in_string = false;
    for (std::size_t i = 0; i < json.size(); ++i) {
        const auto c = json[i];
        if (in_string) {
            if (static_cast<unsigned char>(c) < 0x20)
                return false;
            if (c == '"') {
                in_string = false;
            } else if (c == '\\') {
                if (++i >= json.size())
                    return false;
                const auto escaped = json[i];
                if (escaped == 'u') {
                    if (i + 4 >= json.size())
                        return false;
                    for (int digit = 0; digit < 4; ++digit)
                        if (!is_hex(json[++i]))
                            return false;
                } else if (std::string_view("\"\\/bfnrt").find(escaped) == std::string_view::npos) {
                    return false;
                }
            }
            continue;
        }
        if (c == '"') {
            in_string = true;
            continue;
        }
        if (c == '+')
            return false;
        if (c != '-' && (c < '0' || c > '9'))
            continue;

        std::size_t end = i;
        if (json[end] == '-' && (++end >= json.size() || json[end] < '0' || json[end] > '9'))
            return false;
        if (json[end] == '0') {
            ++end;
            if (end < json.size() && json[end] >= '0' && json[end] <= '9')
                return false;
        } else {
            while (end < json.size() && json[end] >= '0' && json[end] <= '9')
                ++end;
        }
        if (end < json.size() && json[end] == '.') {
            ++end;
            const auto fraction_start = end;
            while (end < json.size() && json[end] >= '0' && json[end] <= '9')
                ++end;
            if (end == fraction_start)
                return false;
        }
        if (end < json.size() && (json[end] == 'e' || json[end] == 'E')) {
            ++end;
            if (end < json.size() && (json[end] == '+' || json[end] == '-'))
                ++end;
            const auto exponent_start = end;
            while (end < json.size() && json[end] >= '0' && json[end] <= '9')
                ++end;
            if (end == exponent_start)
                return false;
        }
        if (end < json.size() && !is_delimiter(json[end]))
            return false;
        i = end - 1;
    }
    return !in_string;
}

// choc stores JSON numbers as doubles. A literal such as 1e-400 therefore
// becomes zero before pulp_audio_validate can apply its strict finite parser.
// Keep this guard scoped to that tool at the request boundary, where the
// original numeric lexeme is still available. Quoted paths and other strings
// are skipped by the same string-state rules as strict_json_lexemes.
bool json_contains_underflow_number(std::string_view json) {
    const auto is_delimiter = [](char c) {
        return c == ',' || c == ']' || c == '}' || c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    bool in_string = false;
    for (std::size_t i = 0; i < json.size(); ++i) {
        const auto c = json[i];
        if (in_string) {
            if (c == '\\') {
                if (++i >= json.size())
                    return false;
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        if (c == '"') {
            in_string = true;
            continue;
        }
        if (c != '-' && (c < '0' || c > '9'))
            continue;
        std::size_t end = i;
        while (end < json.size() && !is_delimiter(json[end]))
            ++end;
        const std::string token(json.substr(i, end - i));
        errno = 0;
        char* parsed_end = nullptr;
        const double value = std::strtod(token.c_str(), &parsed_end);
        if (parsed_end == token.c_str() + token.size() && errno == ERANGE && value == 0.0)
            return true;
        i = end == 0 ? end : end - 1;
    }
    return false;
}

bool has_one_complete_root_object(std::string_view json) {
    std::size_t start = 0;
    while (start < json.size() && std::isspace(static_cast<unsigned char>(json[start])))
        ++start;
    if (start == json.size() || json[start] != '{')
        return false;

    std::vector<char> delimiters;
    bool in_string = false;
    bool escaped = false;
    std::size_t end = start;
    for (; end < json.size(); ++end) {
        const auto c = json[end];
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        if (c == '"') {
            in_string = true;
        } else if (c == '{' || c == '[') {
            delimiters.push_back(c);
        } else if (c == '}' || c == ']') {
            if (delimiters.empty() || (c == '}' && delimiters.back() != '{') ||
                (c == ']' && delimiters.back() != '['))
                return false;
            delimiters.pop_back();
            if (delimiters.empty()) {
                ++end;
                break;
            }
        }
    }
    if (in_string || !delimiters.empty())
        return false;
    while (end < json.size() && std::isspace(static_cast<unsigned char>(json[end])))
        ++end;
    return end == json.size();
}

bool has_unique_object_members(const choc::value::ValueView& object) {
    if (!object.isObject())
        return false;
    std::unordered_set<std::string> names;
    for (std::uint32_t i = 0; i < object.size(); ++i) {
        const auto member = object.getObjectMemberAt(i);
        if (!names.emplace(member.name).second)
            return false;
    }
    return true;
}

std::optional<InspectorToolArguments>
parse_inspector_tool_arguments(const choc::value::ValueView& request,
                               std::string_view expected_name, std::string& error) {
    try {
        if (!has_unique_object_members(request) || !request.hasObjectMember("params") ||
            !request["params"].isObject()) {
            error = "Error: malformed MCP tool request";
            return std::nullopt;
        }
        const auto params = request["params"];
        if (!has_unique_object_members(params) || !params.hasObjectMember("name") ||
            !params["name"].isString() || params["name"].getString() != expected_name ||
            (params.hasObjectMember("arguments") && !params["arguments"].isObject())) {
            error = "Error: malformed MCP inspector tool request";
            return std::nullopt;
        }
        const auto arguments = params.hasObjectMember("arguments")
                                   ? choc::value::Value(params["arguments"])
                                   : choc::value::createObject("");
        if (!has_unique_object_members(arguments)) {
            error = "Error: inspector tool arguments must not contain duplicate fields";
            return std::nullopt;
        }

        InspectorToolArguments parsed;
        parsed.arguments = choc::value::Value(arguments);
        parsed.has_legacy_selector =
            arguments.hasObjectMember("session_id") || arguments.hasObjectMember("instance_id") ||
            arguments.hasObjectMember("publication_id") || arguments.hasObjectMember("host") ||
            arguments.hasObjectMember("port");

        return parsed;
    } catch (...) {
        error = "Error: malformed JSON in inspector tool request";
        return std::nullopt;
    }
}

std::string inspector_argument_json(const InspectorToolArguments& tool, std::string_view name) {
    const auto key = std::string(name);
    if (!tool.arguments.hasObjectMember(key))
        return {};
    return choc::json::toString(tool.arguments[key], false);
}

#if PULP_MCP_ENABLE_INSPECTOR_CLIENT
std::string inspector_tool_payload(InspectorCommandResult command) {
    auto payload =
        "{\"content\":[{\"type\":\"text\",\"text\":" + json_string(command.output) + "}]";
    if (command.succeeded()) {
        payload += ",\"structuredContent\":{\"ok\":true,\"result\":";
        try {
            (void)choc::json::parse(command.client.response.params_json);
            payload += command.client.response.params_json;
        } catch (...) {
            payload += json_string(command.client.response.params_json);
        }
        payload += "}";
    } else {
        const auto& response = command.client.response;
        payload += ",\"isError\":true,\"structuredContent\":{"
                   "\"ok\":false,\"error\":{\"code\":" +
                   json_string(response.error_code) +
                   ",\"message\":" + json_string(response.params_json) + ",\"data\":";
        if (response.error_data_json.empty()) {
            payload += "{}";
        } else {
            try {
                (void)choc::json::parse(response.error_data_json);
                payload += response.error_data_json;
            } catch (...) {
                payload += json_string(response.error_data_json);
            }
        }
        payload += "}}";
    }
    payload += "}";
    return payload;
}
#else
std::string inspector_tool_payload(InspectorCommandResult command) {
    return std::move(command.output);
}
#endif

std::string inspector_error_payload(const std::string& message) {
    return "{\"content\":[{\"type\":\"text\",\"text\":" + json_string(message) +
           "}],\"isError\":true,\"structuredContent\":{\"ok\":false,\"error\":{\"code\":"
           "\"invalid_arguments\",\"message\":" +
           json_string(message) + ",\"data\":{}}}}";
}

std::string inspector_metadata_payload(const choc::value::Value& result) {
    const auto json = choc::json::toString(result, false);
    return "{\"content\":[{\"type\":\"text\",\"text\":" + json_string(json) +
           "}],\"structuredContent\":{\"ok\":true,\"result\":" + json + "}}";
}

std::string inspector_profiles_payload() {
    auto profiles = choc::value::createEmptyArray();
    for (const auto profile :
         {pulp::inspect::InspectorProfile::Off, pulp::inspect::InspectorProfile::Observe,
          pulp::inspect::InspectorProfile::Develop}) {
        auto value = choc::value::createObject("");
        value.addMember("id", choc::value::createString(pulp::inspect::profile_id(profile)));
        auto capabilities = choc::value::createEmptyArray();
        for (const auto capability : pulp::inspect::profile_capabilities(profile)) {
            capabilities.addArrayElement(
                choc::value::createString(pulp::inspect::capability_id(capability)));
        }
        value.addMember("capabilities", capabilities);
        profiles.addArrayElement(value);
    }
    auto result = choc::value::createObject("");
    result.addMember("schema_version", choc::value::createInt32(1));
    result.addMember("profiles", profiles);
    return inspector_metadata_payload(result);
}

} // namespace

// ── MCP Protocol Handler ─────────────────────────────────────────────────────

void pulp_mcp::server::set_trace_control_session_opener_for_test(
    std::shared_ptr<pulp::inspect::InspectorControlSessionOpener> opener) {
#if PULP_MCP_ENABLE_INSPECTOR_CLIENT
    g_trace_session_opener = std::move(opener);
#else
    (void)opener;
#endif
}

std::string pulp_mcp::server::tools_list_json() {
    std::string out;
    out.reserve(32 * 1024);
    out += R"JSON({"tools":[)JSON";
#if PULP_MCP_ENABLE_TIMELINE_TOOLS
    for (std::size_t i = 0; i < pulp_mcp::kTimelineMcpTools.size(); ++i) {
        if (i != 0)
            out += ',';
        out += pulp_mcp::kTimelineMcpTools[i];
    }
    out += ",";
    out += pulp_mcp::timeline_view_mcp_tools_json_fragment();
    out += ",";
#endif
    const auto control_tools = pulp_mcp::control_mcp_tools_json_fragment();
    if (!control_tools.empty()) {
        out += control_tools;
        out += ",";
    }
    out +=
        R"JSON({"name":"pulp_build","description":"Build the Pulp project (configure + compile)","inputSchema":{"type":"object","properties":{}}},)JSON";
    out +=
        R"JSON({"name":"pulp_test","description":"Run the Pulp test suite","inputSchema":{"type":"object","properties":{"filter":{"type":"string","description":"Test name filter (regex)"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_graph","description":"Inspect, strictly validate, explain, render, format notation, discover the runtime catalog, probe or report on .pulpgraph/.pat files without loading plugin code. The diff operation compares two saved-identity documents named by before and after, read-only; a comparison that finds differences is a successful result. Application Processor types require an application-owned public C++ catalog. Probe introspection is bounded and read-only; audio, control and event edge observations are selected by edge_kind; plan, latency/PDC and per-node load sections are opt-in.","inputSchema":{"type":"object","properties":{"path":{"type":"string"},"operation":{"type":"string","enum":["inspect","validate","explain","render","probe","report","fmt","catalog","diff"]},"before":{"type":"string","description":"diff only: the BEFORE saved-identity document."},"after":{"type":"string","description":"diff only: the AFTER saved-identity document."},"input":{"type":"string","description":"Input WAV. Required by probe, and by render when the graph has an audio_in node; render takes its sample rate, channel count and length from this file."},"source_node":{"type":"string"},"source_port":{"type":"string"},"destination_node":{"type":"string"},"destination_port":{"type":"string"},"edge_kind":{"type":"string","enum":["audio","control","event"],"default":"audio"},"destination_param":{"type":"integer","minimum":0},"block_frames":{"type":"integer","minimum":1,"maximum":4096,"default":64},"plan":{"type":"boolean","description":"Include the deterministic authored graph plan."},"latency":{"type":"boolean","description":"Include prepared latency and PDC connection delays."},"node_loads":{"type":"boolean","description":"Include opt-in per-node CPU load snapshots."}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_status","description":"Show Pulp project status","inputSchema":{"type":"object","properties":{}}},)JSON";
    out +=
        R"JSON({"name":"pulp_validate","description":"Run plugin format validators (CLAP, VST3/pluginval, AU, optional AAX). Use screenshot=true to save capture_view-backed editor PNGs under artifacts/screenshots/. Returns JSON report.","inputSchema":{"type":"object","properties":{"all":{"type":"boolean","description":"Run all validators including vstvalidator and full AAX validation"},"json":{"type":"boolean","description":"Return JSON report (default true via MCP)"},"screenshot":{"type":"boolean","description":"Also run pulp validate --screenshot and save capture_view-backed editor PNGs under artifacts/screenshots/"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_gpu_doctor","description":"Run the installed native GPU health doctor and return its typed JSON evidence. Exit 0 is healthy, 1 is an observed failure, and 2 is unavailable or unverified.","inputSchema":{"type":"object","additionalProperties":false,"properties":{"no_render":{"type":"boolean","description":"Skip the active render probe and report it as unverified"}}},"outputSchema":{"type":"object","additionalProperties":false,"required":["exit_code","evidence"],"properties":{"exit_code":{"type":"integer","enum":[0,1,2],"description":"Native pulp-cpp process exit code"},"evidence":)JSON";
    out += pulp_mcp::kGpuHealthResultSchemaJson;
    out +=
        R"JSON(,"rendering":{"type":"object","additionalProperties":false,"required":["forwarded_to","compute_verdict","report"],"description":"Where the UI comes from Vellum: the rendering check forwarded to vellum diagnose-gpu, reported separately from the Pulp-only evidence","properties":{"forwarded_to":{"type":"string","const":"vellum diagnose-gpu"},"compute_verdict":{"type":"string","enum":["pass","fail","unavailable","unverified"]},"report":{"type":"string"}}}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_gpu_recipes","description":"Discover the canonical installed GPU evidence recipes by id or symptom. Every canonical row is visible; callable reports whether the matched native CLI build can run it. This tool never runs GPU work or scaffolds files.","inputSchema":{"type":"object","additionalProperties":false,"properties":{"action":{"type":"string","enum":["list","show"],"description":"Discovery action; defaults to list"},"recipe":{"type":"string","description":"Canonical recipe id; required for show"},"symptom":{"type":"string","description":"Exact symptom token filter; valid for list"}}},"outputSchema":{"type":"object","required":["schema","catalog_revision","recipes"],"properties":{"schema":{"type":"string","const":"pulp.gpu-recipes-discovery.v1"},"catalog_revision":{"type":"integer","const":1},"recipes":{"type":"array","items":{"type":"object"}}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_gpu_probe","description":"Run one installed deterministic GPU evidence recipe and return its typed result. The artifact directory must be absolute and may not traverse symlinks. Non-passing evidence remains an MCP error carrying the result.","inputSchema":{"type":"object","additionalProperties":false,"required":["recipe","artifacts"],"properties":{"recipe":{"type":"string","enum":[)JSON";
    const auto gpu_probe_recipes = pulp::tooling::gpu_probe::recipes();
    for (std::size_t index = 0; index < gpu_probe_recipes.size(); ++index) {
        if (index != 0)
            out += ',';
        out += json_string(std::string(gpu_probe_recipes[index].id));
    }
    out +=
        R"JSON(]},"artifacts":{"type":"string","description":"Absolute output directory for bounded hash-declared artifacts"},"negative_control":{"type":"boolean","description":"Apply the recipe's seeded detectable mutation"}}},"outputSchema":{"type":"object","additionalProperties":false,"required":["exit_code","evidence"],"properties":{"exit_code":{"type":"integer","enum":[0,1,2],"description":"Native pulp-cpp process exit code: 0 pass, 1 completed failure, 2 unavailable or unverified"},"evidence":)JSON";
    out += pulp_mcp::kGpuProbeResultSchemaJson;
    out += R"JSON(}}},)JSON";
    out +=
        R"JSON({"name":"pulp_kit","description":"Umbrella wrapper for kit subcommands. Use search/validate/inspect/plan/verify/apply/remove/pack/init/publish for local Pulp kit manifests or .pulpkit archives; search also discovers verified local .pulpcontent archives; no package code is executed before apply/verify approval.","inputSchema":{"type":"object","required":["subcommand"],"properties":{"subcommand":{"type":"string","enum":["search","validate","inspect","show","plan","verify","apply","remove","uninstall","pack","publish","publish-check","init"],"description":"Kit subcommand to run"},"query":{"type":"string","description":"Search query for local package manifests or archives"},"root":{"type":"string","description":"Search root override for kit search"},"lane":{"type":"string","enum":["kit","content"],"description":"Optional kit search lane filter"},"path":{"type":"string","description":"Path for validate/inspect/plan/verify/apply/pack/publish; consuming commands accept .pulpkit archives"},"output":{"type":"string","description":"Archive output path for pack"},"registry_manifest":{"type":"string","description":"Optional local signed registry manifest for publish dry-run"},"yes":{"type":"boolean","description":"Required for apply/remove after reviewing the plan or ownership"},"strict":{"type":"boolean","description":"Validate in strict mode"},"id":{"type":"string","description":"Package id for init or installed kit id for remove"},"kit_id":{"type":"string","description":"Installed kit id for remove"},"kind":{"type":"string","description":"Kind filter for search, or kind for init"},"name":{"type":"string","description":"Display name for init"},"dir":{"type":"string","description":"Directory for init"},"force":{"type":"boolean","description":"Overwrite existing manifest for init"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_kit_search","description":"Search local Pulp package manifests and verified local .pulpkit/.pulpcontent archives without executing package code. Results are classified into kit vs content lanes so arbitrary artifacts do not look like curated pulp add dependencies.","inputSchema":{"type":"object","properties":{"query":{"type":"string","description":"Optional search query"},"root":{"type":"string","description":"Directory, archive, or pulp.package.json file to search"},"kind":{"type":"string","description":"Optional package kind filter, e.g. ui-kit or content-pack"},"lane":{"type":"string","enum":["kit","content"],"description":"Optional trust/workflow lane filter"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_kit_validate","description":"Validate a local kit/content directory, pulp.package.json, .pulpkit archive, or .pulpcontent archive without executing package code. Archives must include files.sha256.json and list every payload file. Template kits must include validation.generatedProjectDiffs review evidence.","inputSchema":{"type":"object","required":["path"],"properties":{"path":{"type":"string","description":"Path to a kit/content directory, pulp.package.json, .pulpkit archive, or .pulpcontent archive"},"strict":{"type":"boolean","description":"Promote review-required warnings to errors"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_kit_inspect","description":"Inspect a local Pulp kit/content directory, manifest, .pulpkit archive, or .pulpcontent archive and return its JSON summary. No package code is executed; content-pack manifests are inspectable but cannot be planned/applied as kits.","inputSchema":{"type":"object","required":["path"],"properties":{"path":{"type":"string","description":"Path to a kit/content directory, pulp.package.json, .pulpkit archive, or .pulpcontent archive"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_kit_plan","description":"Create a reviewable local kit composition plan from a directory, manifest, or .pulpkit archive without mutating the project or executing package code. Rejects content-pack manifests; use pulp_content_preview/install/update for data-only packs.","inputSchema":{"type":"object","required":["path"],"properties":{"path":{"type":"string","description":"Path to a kit directory, pulp.package.json, or .pulpkit archive"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_kit_verify","description":"Run declared kit validation-profile checks after plan review. Accepts directories, manifests, or verified .pulpkit archives. Default mode is metadata-only and includes UI-kit integration preview artifacts when applicable; set execute_screenshots=true to explicitly render exported UI scripts through pulp-screenshot and compare expectedImage baselines when declared, honoring optional visualToleranceBytes.","inputSchema":{"type":"object","required":["path"],"properties":{"path":{"type":"string","description":"Path to a kit directory, pulp.package.json, or .pulpkit archive"},"execute_screenshots":{"type":"boolean","description":"Explicitly run Pulp screenshot profiles after plan review"},"screenshot_backend":{"type":"string","description":"Optional pulp-screenshot backend, e.g. auto, skia, gpu, coregraphics"},"screenshot_output_dir":{"type":"string","description":"Optional directory for rendered screenshot artifacts and logs"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_kit_apply","description":"Apply a previously reviewed local kit plan from a directory, manifest, or .pulpkit archive. Rejects content-pack manifests; requires yes=true and still does not execute package code.","inputSchema":{"type":"object","required":["path","yes"],"properties":{"path":{"type":"string","description":"Path to a kit directory, pulp.package.json, or .pulpkit archive"},"yes":{"type":"boolean","description":"Must be true after plan review"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_kit_remove","description":"Remove an installed kit using only constrained lock-recorded kit paths under pulp-kits/<kit-id>/ plus known generated lock/CMake files. Requires yes=true.","inputSchema":{"type":"object","required":["id","yes"],"properties":{"id":{"type":"string","description":"Installed kit id"},"yes":{"type":"boolean","description":"Must be true after ownership review"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_kit_pack","description":"Pack a local kit/content manifest directory into a .pulpkit or .pulpcontent archive with files.sha256.json.","inputSchema":{"type":"object","required":["path"],"properties":{"path":{"type":"string","description":"Path to a kit directory or pulp.package.json"},"output":{"type":"string","description":"Archive output path"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_kit_publish_check","description":"Run the metadata-only kit publish dry-run gate for a local kit directory, manifest, or .pulpkit archive. Rejects content-pack manifests; enforces strict manifest validation, license inventory, NOTICE-compatible license files via exports.licenses, human review, validation profiles, kind-specific evidence, and optional signed registry-manifest verification. Does not publish remotely.","inputSchema":{"type":"object","required":["path"],"properties":{"path":{"type":"string","description":"Path to a kit directory, pulp.package.json, or .pulpkit archive"},"registry_manifest":{"type":"string","description":"Optional local pulp-registry-manifest-v1 JSON to verify against the package manifest"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_kit_init","description":"Scaffold a local developer kit manifest. Writes metadata only; it does not install or apply anything.","inputSchema":{"type":"object","required":["kind","id"],"properties":{"kind":{"type":"string","enum":["source","ui-kit","template"],"description":"Developer fixture manifest kind"},"id":{"type":"string","description":"Package id"},"name":{"type":"string","description":"Display name"},"dir":{"type":"string","description":"Directory to write pulp.package.json into"},"force":{"type":"boolean","description":"Overwrite an existing manifest"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_content","description":"Umbrella wrapper for data-only content-pack subcommands. .pulpcontent archives must include files.sha256.json. Use validate/preview/list/reveal/rescan freely; install/update/remove require yes=true after review.","inputSchema":{"type":"object","required":["subcommand"],"properties":{"subcommand":{"type":"string","enum":["validate","preview","install","update","list","rescan","remove","uninstall","reveal"],"description":"Content subcommand to run"},"path":{"type":"string","description":"Path for validate/preview/install/update"},"plugin_runtime":{"type":"string","description":"Path to trusted pulp.plugin-runtime.json for preview"},"plugin":{"type":"string","description":"Target plugin id"},"id":{"type":"string","description":"Installed content package id for remove/reveal"},"package_id":{"type":"string","description":"Installed content package id for remove/reveal"},"version":{"type":"string","description":"Optional content package version"},"root":{"type":"string","description":"Optional content data root override"},"yes":{"type":"boolean","description":"Required for install/update/remove after review"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_content_validate","description":"Validate a local .pulpcontent archive or content-pack directory without executing package code. Archives must include files.sha256.json, every payload file must be listed there, and hashes must match.","inputSchema":{"type":"object","required":["path"],"properties":{"path":{"type":"string","description":"Path to .pulpcontent archive or content-pack directory"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_content_preview","description":"Preview content-pack compatibility and reload policy against a trusted plugin runtime manifest without installing anything. Archives must include files.sha256.json.","inputSchema":{"type":"object","required":["path","plugin_runtime"],"properties":{"path":{"type":"string","description":"Path to .pulpcontent archive or content-pack directory"},"plugin_runtime":{"type":"string","description":"Path to trusted pulp.plugin-runtime.json"},"plugin":{"type":"string","description":"Optional expected target plugin id"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_content_install","description":"Install a validated data-only content pack for a plugin. .pulpcontent archives must include files.sha256.json. Requires yes=true after reviewing the target.","inputSchema":{"type":"object","required":["path","plugin","yes"],"properties":{"path":{"type":"string","description":"Path to .pulpcontent archive or content-pack directory"},"plugin":{"type":"string","description":"Target plugin id"},"root":{"type":"string","description":"Optional content data root override"},"yes":{"type":"boolean","description":"Must be true after install target review"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_content_update","description":"Update a data-only content pack from an explicit local path. .pulpcontent archives must include files.sha256.json. Requires yes=true after review; rolls back a replaced local version on failure.","inputSchema":{"type":"object","required":["path","plugin","yes"],"properties":{"path":{"type":"string","description":"Path to .pulpcontent archive or content-pack directory"},"plugin":{"type":"string","description":"Target plugin id"},"root":{"type":"string","description":"Optional content data root override"},"yes":{"type":"boolean","description":"Must be true after update target review"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_content_list","description":"List installed data-only content packs.","inputSchema":{"type":"object","properties":{"plugin":{"type":"string","description":"Optional plugin id filter"},"root":{"type":"string","description":"Optional content data root override"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_content_rescan","description":"Rebuild the installed content index from local content-pack manifests. Metadata-only; no package code is executed.","inputSchema":{"type":"object","properties":{"root":{"type":"string","description":"Optional content data root override"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_content_remove","description":"Remove an installed content pack by package id/plugin/version. Requires yes=true.","inputSchema":{"type":"object","required":["id","plugin","yes"],"properties":{"id":{"type":"string","description":"Installed content package id"},"plugin":{"type":"string","description":"Target plugin id"},"version":{"type":"string","description":"Optional content package version"},"root":{"type":"string","description":"Optional content data root override"},"yes":{"type":"boolean","description":"Must be true after installed content review"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_content_reveal","description":"Return the local install path for an installed content pack.","inputSchema":{"type":"object","required":["id","plugin"],"properties":{"id":{"type":"string","description":"Installed content package id"},"plugin":{"type":"string","description":"Target plugin id"},"version":{"type":"string","description":"Optional content package version"},"root":{"type":"string","description":"Optional content data root override"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_audio_model_list","description":"List registered audio models and their current install state.","inputSchema":{"type":"object","properties":{}}},)JSON";
    out +=
        R"JSON({"name":"pulp_audio_model_status","description":"Show the configured audio model and whether its recorded checkpoint is loadable now.","inputSchema":{"type":"object","properties":{}}},)JSON";
    out +=
        R"JSON({"name":"pulp_audio_model_activate","description":"Activate an installed audio model by logical id.","inputSchema":{"type":"object","required":["model_id"],"properties":{"model_id":{"type":"string","description":"Registered audio model id"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_audio_excerpt_find","description":"Run WAV-first excerpt-find with the deterministic null backend and create a bundle.","inputSchema":{"type":"object","required":["text","input_path"],"properties":{"text":{"type":"string","description":"Natural language excerpt query"},"input_path":{"type":"string","description":"File or directory path to scan"},"model_id":{"type":"string","description":"Optional registered audio model id"},"recursive":{"type":"boolean","description":"Recurse into input directories"},"top":{"type":"integer","description":"Maximum ranked results to return"},"window_ms":{"type":"integer","description":"Excerpt window size in milliseconds"},"hop_ms":{"type":"integer","description":"Window hop size in milliseconds"},"min_score":{"type":"number","description":"Minimum deterministic stub score threshold"},"max_candidates_per_file":{"type":"integer","description":"Per-file candidate cap before global ranking"},"bundle_out":{"type":"string","description":"Directory to create excerpt bundles in"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_audio_read_bundle","description":"Read an excerpt-find artifact bundle and return parsed manifest/result summary.","inputSchema":{"type":"object","required":["bundle_path"],"properties":{"bundle_path":{"type":"string","description":"Path to an excerpt-find bundle directory"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_audio_probe_json","description":"Run a standalone through `pulp run --audio-probe-json` and return live output-boundary probe metrics JSON. This uses the existing pulp-mcp server as a one-shot wrapper; it does not start a second MCP server or persistent live socket.","inputSchema":{"type":"object","properties":{"target":{"type":"string","description":"Optional standalone target name to pass to `pulp run`"},"frames":{"type":"integer","description":"Frame delay before reading the probe snapshot (default 90)"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_audio_scope","description":"Return versioned audio scope JSON from a live standalone target or a speakerless offline WAV input. Live target mode opens the audio device; input_wav mode does not emit sound.","inputSchema":{"type":"object","properties":{"target":{"type":"string","description":"Optional standalone target name to pass to `pulp audio scope` for live capture"},"input_wav":{"type":"string","description":"Optional WAV path for speakerless offline scope analysis"},"png_path":{"type":"string","description":"Optional PNG artifact path for offline WAV scope traces"},"frames":{"type":"integer","description":"Frame delay before reading the live scope window (default 90)"},"window":{"type":"integer","description":"Acquisition window in samples (default 2048)"},"trigger":{"type":"string","description":"Trigger mode: none, raw, off, rising-zero"},"channel":{"type":"integer","description":"Source channel index"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_audio_spectrogram","description":"Render a display-only spectrogram PNG of an audio file through `pulp audio spectrogram` and return the PNG path plus its pulp.audio.image.v1 sidecar (input basename and SHA-256, decoder, time range, settings, unclamped sample peak). Never gates: images are for looking, measurements come from the audio tools. Long files stream through memory-mapped windows.","inputSchema":{"type":"object","properties":{"file":{"type":"string","description":"Audio file path (WAV, AIFF, FLAC, MP3, Ogg, or platform-decoded formats)"},"png_path":{"type":"string","description":"Output PNG path"},"json_path":{"type":"string","description":"Optional sidecar path (default <png_path>.json)"},"fft":{"type":"integer","description":"FFT length, power of two >= 16 (default 2048)"},"hop":{"type":"integer","description":"Hop in samples (default 512)"},"window":{"type":"string","description":"rectangular, hann, hamming, blackman, flat_top or kaiser (default hann)"},"scale":{"type":"string","description":"Frequency axis: linear, log or mel (HTK) (default linear)"},"db_range":{"type":"number","description":"Dynamic range below 0 dBFS (default 90)"},"start":{"type":"number","description":"Range start in seconds"},"end":{"type":"number","description":"Range end in seconds"},"channel":{"type":"integer","description":"Channel index (default 0)"},"width":{"type":"integer","description":"Plot width in pixels"},"height":{"type":"integer","description":"Plot height in pixels"},"absolute_paths":{"type":"boolean","description":"Write full paths into the sidecar instead of basenames"}},"required":["file","png_path"]}},)JSON";
    out +=
        R"JSON({"name":"pulp_audio_waveform","description":"Render a display-only peak waveform PNG of an audio file through `pulp audio waveform` (WaveformOverview peaks, red clip markers at or above full scale) and return the PNG path plus its pulp.audio.image.v1 sidecar with the unclamped sample peak. Never gates.","inputSchema":{"type":"object","properties":{"file":{"type":"string","description":"Audio file path"},"png_path":{"type":"string","description":"Output PNG path"},"json_path":{"type":"string","description":"Optional sidecar path (default <png_path>.json)"},"start":{"type":"number","description":"Range start in seconds"},"end":{"type":"number","description":"Range end in seconds"},"channel":{"type":"integer","description":"Channel index (default 0)"},"width":{"type":"integer","description":"Plot width in pixels"},"height":{"type":"integer","description":"Plot height in pixels"},"absolute_paths":{"type":"boolean","description":"Write full paths into the sidecar instead of basenames"}},"required":["file","png_path"]}},)JSON";
    out +=
        R"JSON({"name":"pulp_audio_file_inspect","description":"Report an audio file's byte layout without decoding it: regions with offsets and sizes, parsed header fields, stream facts, specification-violation warnings, and whether the in-memory decoder would accept it. Bounded reads only (header window plus seeks), so a multi-gigabyte file is as cheap as a 44-byte one. Returns exactly the `pulp audio inspect --json` document (schema pulp.audio.file_inspect.v1). Metadata text is omitted and the input is named by basename unless asked otherwise.","inputSchema":{"type":"object","required":["path"],"properties":{"path":{"type":"string","description":"Audio file to inspect (WAV/RF64/W64, AIFF/AIFC, FLAC, Ogg, MP3, MP4/M4A, or raw PCM with the raw_* fields)"},"include_metadata_text":{"type":"boolean","description":"Lift free text (bext, LIST-INFO, iXML, comments, ID3) into metadata.text (default false)"},"absolute_paths":{"type":"boolean","description":"Report input.name as the path given instead of its basename (default false)"},"raw_format":{"type":"string","description":"Raw PCM sample format: s8, u8, s16, s24, s32, f32, f64. Raw mode requires every raw_* field; nothing is guessed."},"raw_channels":{"type":"integer","description":"Raw PCM channel count"},"raw_rate":{"type":"integer","description":"Raw PCM sample rate in Hz"},"raw_endian":{"type":"string","description":"Raw PCM byte order: little or big"},"raw_offset":{"type":"integer","description":"Byte offset where raw PCM sample data begins"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_audio_plugin_inspect","description":"Load a third-party plugin in an isolated worker and return its host-visible metadata, buses, latency, tail, and complete parameter API. This inspects observable host contracts, not the plugin's private algorithm or native editor UI.","inputSchema":{"type":"object","required":["plugin"],"properties":{"plugin":{"type":"string","description":"Path to the plugin bundle"},"format":{"type":"string","description":"Plugin format: clap, vst3, au, auv3, or lv2 (default clap)"},"id":{"type":"string","description":"Descriptor/component identity when the bundle contains more than one plugin"},"sample_rate":{"type":"number","description":"Preparation sample rate in Hz (default 48000)"},"block":{"type":"integer","description":"Preparation block size (default 512)"},"warmup_ms":{"type":"integer","description":"Discarded initialization pre-roll while native host events are pumped (default 1000 for AU, 0 otherwise)"},"timeout_ms":{"type":"integer","description":"Isolated worker timeout in milliseconds (default at least 30000 and scales with warmup_ms)"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_audio_render","description":"Render a plugin bundle offline through `pulp audio render` and return the audio-analysis metrics JSON (peak/RMS/DC/clip/NaN per channel). A mismatched installed pulp-cpp returns exit_code 2 before loading the plugin. No DAW, no audio device, no sound. Drives an explicit plugin bundle with a test signal plus optional parameter/MIDI automation. Pass exactly one of duration_ms / duration_frames. param and midi take a SINGLE token each (use the CLI for multiple). Set latency:true to PROVE the plugin's reported latency matches the delay actually in its output. This returns latency evidence in place of metrics and reports an ERROR if the claim is disproven or cannot be proven.","inputSchema":{"type":"object","required":["plugin"],"properties":{"plugin":{"type":"string","description":"Path to the plugin bundle to render"},"out":{"type":"string","description":"Optional output WAV path to keep; omitted → a temp WAV is rendered and discarded, only the metrics JSON is returned"},"duration_ms":{"type":"integer","description":"Render length in milliseconds (exactly one of duration_ms / duration_frames)"},"duration_frames":{"type":"integer","description":"Render length in frames (exactly one of duration_ms / duration_frames)"},"format":{"type":"string","description":"Plugin format: clap, vst3, au, auv3, lv2 (default clap)"},"id":{"type":"string","description":"Descriptor URI / unique-id (LV2, multi-plugin CLAP bundles)"},"sample_rate":{"type":"number","description":"Render sample rate in Hz (default 48000)"},"block":{"type":"integer","description":"Max block size in frames (default 512)"},"in_channels":{"type":"integer","description":"Input bus channel count (default 2; 0 for instruments)"},"out_channels":{"type":"integer","description":"Output bus channel count (default 2)"},"input":{"type":"string","description":"Input WAV path (used as-is at sample_rate, no resampling)"},"input_signal":{"type":"string","description":"Generated input: silence, sine:<hz>[,<dbfs>], noise[:<seed>], impulse[:<frame>], step:<onset>,<dB>, burst:<Hz>,<onset>,<length>,<dB>, stepped-levels:<Hz>,<dB>,<dB>[,...], log-sweep:<startHz>,<endHz>,<dB>, multitone:<Hz>,<dB>,<Hz>,<dB>[,...], twin-tone:<Hz>,<dB>,<Hz>,<dB> or pink-noise:<uint64 seed>. Onset and length in frames. New levels are -200..0 dBFS per tone. Use distinct sub-Nyquist tones and equal frames per stepped level. A latency proof needs noise (delayed-null) or impulse (marker) — silence and sine cannot reveal a delay."},"warmup_ms":{"type":"integer","description":"Discarded initialization pre-roll while native host events are pumped (default 1000 for AU, 0 otherwise)"},"initial_param":{"type":"string","description":"One plain-domain id=value applied after warm-up and before settling; use the CLI for multiple"},"settle_ms":{"type":"integer","description":"Discarded processing after the initial parameter write (default 250 for AU when initial_param is set)"},"timeout_ms":{"type":"integer","description":"Isolated render-worker timeout in milliseconds"},"tail_ms":{"type":"integer","description":"Silent-input tail appended after the requested stimulus duration"},"wav_format":{"type":"string","description":"Output encoding: int16, int24, or float32 (default int16)"},"param":{"type":"string","description":"A single parameter change id=value[@frame]; value is the PLAIN native domain, @frame is sample-accurate"},"midi":{"type":"string","description":"A single note event note:<note>,<vel>,<on>[,<off>]"},"latency":{"type":"boolean","description":"Prove the plugin's reported latency against its rendered audio. Requires an input_signal of noise or impulse. Returns latency evidence (reported vs measured samples, delta, verdict) instead of metrics; an unproven or disproven claim comes back as an error, never a silent pass."},"latency_policy":{"type":"string","description":"delayed-null (default with noise): null the output against the input delayed by D, sweeping D — needs the plugin in a pass-through/bypass/fully-dry mode, which you arrange with param. marker (default with impulse): locate the single onset; for plugins that reshape the signal."},"latency_tolerance":{"type":"integer","description":"Samples of drift allowed between the reported and measured latency (default 0)"},"latency_intrinsic":{"type":"integer","description":"Delay the plugin adds that is NOT latency (e.g. leading silence in a known IR). Subtracted before comparing. marker policy only."},"latency_expect":{"type":"integer","description":"The latency this plugin is SUPPOSED to have, pinned independently of what it reports. Without it the proof is self-consistency only: a plugin whose true delay AND report both grew together still passes, because the host compensates it correctly — it just got slower. Set this to catch that."}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_audio_validate","description":"Call with operation=list alone for offline checks, CLI availability and optional Audio Quality Lab status. A mismatched installed pulp-cpp returns exit_code 2 with recovery instructions and no verdict. Restart MCP and check the installed launcher. For measurements, pass operation and file. Phase measures transfer phase and group delay. Latency requires reference (dry) and file (wet). Supply reported_samples, including zero, to check the delay. Without it the measured value is retained on exit 2. Loudness measures integrated LUFS, LRA, sample peak and true peak. Aliasing reports modeled fold components, detection floor, residual noise and model limits. Sidebands report modeled modulation lines and residual dBc over a fixed 20 Hz to 20 kHz band. The evaluator requires sample rate >=40 kHz for sidebands. Compare checks null or whole-record spectral RMS. Operation-specific fields are validated by the handler. Check exit_code (0 pass, 1 failed assertion, 2 unavailable) and availability for each reading.","inputSchema":{"type":"object","required":["operation"],"if":{"properties":{"operation":{"const":"list"}}},"then":{"maxProperties":1},"else":{"required":["file"]},"additionalProperties":false,"properties":{"operation":{"type":"string","enum":["list","phase","latency","aliasing","sidebands","loudness","compare"]},"file":{"type":"string","description":"Captured output file; omit only for operation=list"},"reference":{"type":"string","description":"Matching dry WAV for phase or latency, baseline WAV for compare. Required for all three."},"frequencies_hz":{"type":"array","items":{"type":"number","minimum":0},"minItems":1,"maxItems":128,"description":"Phase checkpoints from DC to Nyquist in Hz, required for phase"},"fundamental":{"type":"number","exclusiveMinimum":0,"description":"Fundamental frequency in Hz, required for aliasing"},"harmonics":{"type":"integer","minimum":1,"maximum":1024,"description":"Modeled alias orders, default 64"},"max_alias_hz":{"type":"number","exclusiveMinimum":0,"description":"Upper modeled alias band in Hz, default 20000"},"max_alias_db":{"type":"number","description":"Maximum modeled alias level in dBc, default -80"},"carrier":{"type":"number","exclusiveMinimum":0,"description":"Carrier frequency in Hz, required for sidebands"},"modulation":{"type":"number","minimum":0,"description":"Modulation frequency in Hz, required for sidebands. Zero is the unmodulated control."},"max_order":{"type":"integer","minimum":0,"maximum":256,"description":"Modeled sideband orders, default 8"},"fft_length":{"type":"integer","minimum":16,"maximum":1048576,"description":"Power-of-two sideband FFT length that fits inside the capture"},"max_residual_db":{"type":"number","description":"Maximum residual energy in dBc, default -60"},"channel":{"type":"integer","minimum":0,"default":0,"description":"Zero-based channel"},"offset":{"type":"integer","minimum":0,"description":"Analysis offset in frames"},"length":{"type":"integer","minimum":0,"description":"Alias analysis length in frames"},"group_delay_expect":{"type":"number","description":"Expected group delay in samples at all requested phase bins"},"group_delay_tolerance":{"type":"number","minimum":0,"description":"Allowed phase delay deviation in samples, default 0.01"},"reported_samples":{"type":"integer","minimum":0,"maximum":2147483647,"description":"Latency only: host report in samples, including zero"},"latency_policy":{"type":"string","enum":["delayed-null","marker"],"description":"Latency only: delayed-null for broadband passthrough, marker for a single onset"},"latency_tolerance":{"type":"integer","minimum":0,"maximum":2147483647,"description":"Latency only: allowed error in samples"},"latency_expect":{"type":"integer","minimum":0,"maximum":2147483647,"description":"Latency only: independent intended latency in samples"},"latency_max_delay":{"type":"integer","minimum":3,"maximum":65536,"description":"Latency only: final delayed-null search sample"},"latency_marker":{"type":"integer","minimum":0,"maximum":2147483647,"description":"Latency only: input marker frame for marker policy"},"latency_intrinsic":{"type":"integer","minimum":0,"maximum":2147483647,"description":"Latency only: known intrinsic response offset in marker policy"},"mode":{"type":"string","enum":["null","spectral"],"description":"Compare method, default null. Spectral uses an untapered FFT. Truncation can change magnitudes."},"tolerance":{"type":"number","exclusiveMinimum":-200,"maximum":0,"description":"Compare residual must be strictly below this dBFS limit. Defaults to -120 for null and -60 for spectral."},"integrated_lufs_min":{"type":"number","description":"Loudness only: minimum integrated LUFS"},"integrated_lufs_max":{"type":"number","description":"Loudness only: maximum integrated LUFS"},"lra_max":{"type":"number","description":"Maximum loudness range in LU for loudness. Uses separately gated 3 s windows. A measured range above this limit returns exit 1."},"true_peak_max":{"type":"number","description":"Loudness only: maximum true peak in dBTP"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_audio_compare","description":"Advisory, agent-facing before/after judgment between two WAVs (measure -> compare -> judge) via `pulp audio compare`. Delegates to the opt-in Audio Quality Lab tool (no DSP in the CLI); level-matches, runs one measurement axis, and returns the typed quality_lab.compare.v1 report JSON (evidence envelope + verdict: regression_suspected | material_change_detected | no_material_change_detected | inconclusive | invalid). Advisory, never a gate. Requires a Pulp source project and the optional tool. Run pulp tool install audio-quality-lab from the checkout.","inputSchema":{"type":"object","required":["reference","candidate"],"properties":{"reference":{"type":"string","description":"Path to the reference (before) WAV"},"candidate":{"type":"string","description":"Path to the candidate (after) WAV"},"profile":{"type":"string","description":"Measurement axis: tonal-balance (LTAS centroid), added-hf (band-relative >=8kHz dB), noise-roughness (HNR drop), graininess (spectral-flux rise), stereo-width (side/mid + phase; needs 2-channel input), or transient-integrity (per-onset attack smear; needs percussive material). Default tonal-balance"},"reference_role":{"type":"string","description":"peer (neutral A/B, default) or golden (reference is known-good; enables regression_suspected)"},"align":{"type":"string","description":"Time-align before measuring: none (default), latency (trim a constant delay/offset so a pure shift is not read as a material change), varispeed:R (undo a declared tape-style speed change by resampling to the reference time base), stretch:R (a declared pitch-preserving time-stretch — measure warp-invariant axes directly, warp-normalize graininess + corroboration), pitch:S (a declared duration-preserving pitch shift in semitones — compensate tonal-balance for the expected centroid move), or ratio:auto (ESTIMATE a uniform stretch ratio, double-gated). Refuses if the audio does not support the request"},"threshold":{"type":"number","description":"Materiality override (finite positive; the per-axis valid range is enforced by the tool); defaults to the axis's own default"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_screenshot","description":"Render a built-in demo or JavaScript UI fixture to PNG (base64). Pass bundle to render a Vellum authoring bundle through the Vellum app host instead (scale 1 or 2; the host takes no theme, width or height). Where the SDK's UI comes from Vellum, the demo also renders on the Vellum app host and script needs a selected project with pulp-screenshot. The host is the installed SDK's staged vellum-app-host, or the path in PULP_VELLUM_APP_HOST (set it when running from a source tree). For project plugin screenshots in a Pulp-UI build, use pulp_validate with screenshot=true or the CLI's pulp run --headless --screenshot path; for a Vellum project, use the bundle form or the Vellum host tools.","inputSchema":{"type":"object","properties":{"bundle":{"type":"string","description":"Vellum authoring bundle to render through the Vellum app host"},"scale":{"type":"integer","description":"Vellum host capture scale, 1 or 2 (default 1)"},"script":{"type":"string","description":"Path to JS UI script"},"width":{"type":"integer","description":"Width in points (default 400)"},"height":{"type":"integer","description":"Height in points (default 300)"},"theme":{"type":"string","description":"Theme: dark, light, pro_audio"},"demo":{"type":"boolean","description":"Render built-in demo UI"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_simulate_click","description":"Press a node of a Vellum authoring bundle (the built-in demo panel when no bundle is given) through the Vellum app host, by node_id or by x,y (the deepest pressable node under the point), and return the resulting view tree and a PNG of the frame.","inputSchema":{"type":"object","properties":{"bundle":{"type":"string","description":"Vellum authoring bundle path (default: built-in demo panel)"},"node_id":{"type":"string","description":"Node to press"},"x":{"type":"number","description":"X coordinate in design units"},"y":{"type":"number","description":"Y coordinate in design units"},"scale":{"type":"integer","description":"Capture scale, 1 or 2 (default 1)"},"capture":{"type":"boolean","description":"Include a PNG of the frame after the press (default true)"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_get_view_tree","description":"Get the node ids, types and boxes of a Vellum authoring bundle (the built-in demo panel when no bundle is given) through the Vellum app host.","inputSchema":{"type":"object","properties":{"bundle":{"type":"string","description":"Vellum authoring bundle path (default: built-in demo panel)"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_create","description":"Scaffold a new plugin project from templates","inputSchema":{"type":"object","properties":{"name":{"type":"string","description":"Plugin name"},"type":{"type":"string","enum":["effect","instrument"],"description":"Plugin type"},"manufacturer":{"type":"string","description":"Manufacturer name"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_docs_check","description":"Validate docs consistency against the codebase","inputSchema":{"type":"object","properties":{}}},)JSON";
    out +=
        R"JSON({"name":"pulp_docs_search","description":"Search local docs for a query string","inputSchema":{"type":"object","properties":{"query":{"type":"string","description":"Search query"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_control_profiles","description":"List the stable capability-control profiles and their declared capabilities from the canonical registry. This is static metadata and does not connect to the broker.","inputSchema":{"type":"object","properties":{}}},)JSON";
    out +=
        R"JSON({"name":"pulp_inspect_profiles","description":"Deprecated compatibility alias for pulp_control_profiles. Installed in-process client; it will be removed in Pulp 0.800.0 on 2026-10-01.","inputSchema":{"type":"object","properties":{}}},)JSON";
    out +=
        R"JSON({"name":"pulp_inspect_pending_requests","description":"Read the pull-based agent-request queue (.pulp-design-requests.json) for a design project: the not-yet-consumed free-text requests a human raised from the running design's send-to-agent affordance. Returns a JSON array of pending requests, each with id, text, design, screen, editmode_state, screenshot_path, created_at, and consumed. An empty or absent queue returns an empty array, not an error.","inputSchema":{"type":"object","properties":{"project_dir":{"type":"string","description":"Design project directory containing .pulp-design-requests.json (defaults to the enclosing Pulp project root)"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_trace_start","description":"Begin trace capture through the canonical capability-control client. The broker owns authenticated target selection, consent, grants, and receipts; legacy Inspector publication and raw host/port selectors are not accepted.","inputSchema":{"type":"object","properties":{"categories":{"type":"array","description":"Span categories to record (e.g. dsp, render, gpu, text, js, layout). Empty lets the host pick its default taxonomy.","items":{"type":"string"}},"ring_mb":{"type":"integer","minimum":1,"maximum":512,"description":"In-process ring size in mebibytes (default 80; range 1 through 512)"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_trace_stop","description":"Stop trace capture through the canonical capability-control client. The broker resolves the authorized target; legacy Inspector publication and raw host/port selectors are not accepted.","inputSchema":{"type":"object","properties":{}}},)JSON";
    out +=
        R"JSON({"name":"pulp_minos","description":"Measure the minimum OS a built binary needs, read straight from the artifact (macOS deployment target / Linux glibc symbol version / Windows PE subsystem). Point it at any Mach-O / ELF / PE / static archive or a plugin bundle's inner binary. The floor of a binary is the MAX minimum among everything linked into it. The multi-repo consumer sweep (rebuild every downstream project and compare floors) is CLI-only: `pulp minos sweep`, because it clones and builds many repositories.","inputSchema":{"type":"object","required":["binary"],"properties":{"binary":{"type":"string","description":"Path to a built binary: a .dylib/.so/.dll, a .a static archive, an executable, or a plugin bundle's inner binary (e.g. Foo.vst3/Contents/MacOS/Foo)"}}}},)JSON";
    out +=
        R"JSON({"name":"pulp_compat","description":"Report pulp-mcp / MCP protocol / project SDK versions plus per-tool min_sdk_version floors so clients can pre-filter their tool list. Use this once at startup to detect SDK skew.","inputSchema":{"type":"object","properties":{}}})JSON";
    out += R"JSON(]})JSON";
    if (!pulp_mcp::decorate_inspector_mcp_tool_descriptions(out))
        return R"JSON({"tools":[],"error":"invalid inspector MCP registry"})JSON";
    // This offline tool intentionally does not participate in Inspector's
    // pulp_trace_* lifecycle registry: it reads a flushed artifact via the
    // sibling installed CLI and has no live-selection authority.
    out.insert(
        out.size() - 2,
        R"JSON(,{"name":"pulp_trace_analyze","description":"Ask one closed GPU question over an already-flushed Perfetto trace. This offline operation does not use canonical capability-control or select a live target. It uses the same checked-in PerfettoSQL view and typed result as the CLI, reports cold versus steady contributors, exposes scheduler-backed CPU versus non-running attribution when present, fails closed on capture-loss evidence, and accepts no free-form SQL.","inputSchema":{"type":"object","required":["question","trace"],"additionalProperties":false,"properties":{"question":{"type":"string","enum":["gpu-startup","gpu-health","gpu-probe"]},"trace":{"type":"string","description":"Path to an already-flushed .pftrace artifact"}}},"outputSchema":{"type":"object","required":["schema","question","verdict","capture_complete","capture_integrity","scheduler_evidence_available","cold_start_contributors","steady_state_contributors"],"properties":{"schema":{"type":"string","const":"pulp.trace-gpu-analysis.v1"},"question":{"type":"string","enum":["gpu-startup","gpu-health","gpu-probe"]},"verdict":{"type":"string","enum":["pass","fail","unavailable","unverified"]},"capture_complete":{"type":"boolean"},"capture_integrity":{"type":"object"},"scheduler_evidence_available":{"type":"boolean"},"cold_start_contributors":{"type":"array"},"steady_state_contributors":{"type":"array"}}}})JSON");
    return out;
}

// MCP spec: stdio transport messages are line-delimited and MUST NOT
// contain embedded `\n` or `\r`. Several response builders use
// multi-line R"JSON(...)" raw strings for readability. Strip those
// here so every wire-bound response is a single line.
//
// Applied at the bottom of handle_request, so the contract holds for every
// caller. Pinned by `test/test_mcp_server.cpp` "MCP wire output never
// contains embedded newlines" [issue-2091].
static std::string compact_for_wire(std::string s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c != '\n' && c != '\r')
            out += c;
    }
    return out;
}

// The broker must select and authenticate the target before we decide whether
// this SDK can serve an operation. A separately built target may still provide
// a control operation even when this MCP client was built with Vellum. Add
// replacement guidance only when that selected target reports NotBuilt.
static std::optional<std::string> vellum_mode_control_guidance(const std::string& name,
                                                               const std::string& result) {
    if (!pulp_mcp::ui_from_vellum())
        return std::nullopt;
    const auto response = choc::json::parse(result);
    if (!response["isError"].isBool() || !response["isError"].getBool())
        return std::nullopt;
    const auto error = response["structuredContent"]["error"];
    const bool trace_alias = name == "pulp_trace_start" || name == "pulp_trace_stop";
    // Opaque admission/session failures also cover consent, authentication and
    // connection failures. Preserve them; only typed absence earns guidance.
    // The client must not infer target capabilities from its own build mode.
    if (!error["code"].isString() ||
        (error["code"].getString() != "not_built" &&
         error["code"].getString() != "capability-unavailable" &&
         !(trace_alias && error["code"].getString() == "tracing_unavailable")))
        return std::nullopt;

    // Keep the broker's correlation, receipt and progress data in the error.
    const auto guidance = [&](std::string message, std::string replacement, std::string tracking) {
        auto guided = choc::json::parse(pulp_mcp::capability_unavailable_result(
            std::move(message), std::move(replacement), std::move(tracking)));
        auto structured = choc::value::Value(guided["structuredContent"]);
        auto guided_error = choc::value::Value(structured["error"]);
        if (error.hasObjectMember("data"))
            guided_error.setMember("data", choc::value::Value(error["data"]));
        structured.setMember("error", std::move(guided_error));
        guided.setMember("structuredContent", std::move(structured));
        return choc::json::toString(guided, false);
    };
    const auto broker_message = std::string(error["message"].getString());
    if (trace_alias || name == "pulp_control_trace_session_control")
        return guidance(
            broker_message,
            "select a target that provides trace session control, built with -DPULP_TRACING=ON",
            "https://github.com/Generous-Corp/pulp/issues/13180");
    constexpr const char* kEditorTracking = "https://github.com/Generous-Corp/pulp/issues/13175";
    if (name == "pulp_control_ui_capture" || name == "pulp_control_ui_input" ||
        name == "pulp_control_ui_observe")
        return guidance(
            name + " is unavailable on the selected target (" + broker_message +
                "); the target may come from Vellum mode",
            "pulp_screenshot, pulp_get_view_tree and pulp_simulate_click with bundle (a Vellum "
            "authoring bundle on vellum-app-host); for a built plug-in's live editor, a "
            "Standalone built with -DPULP_UI_FROM_VELLUM_IN_TREE=OFF",
            kEditorTracking);
    if (name == "pulp_control_gpu_health_read")
        return guidance(
            "pulp_control_gpu_health_read is unavailable on the selected target (" +
                broker_message + "); the target may come from Vellum mode",
            "`vellum diagnose-gpu` for the GPU and renderer; "
            "`pulp gpu probe --recipe gpu-compute.magnitude.v1 --artifacts ./gpu-artifacts --json` "
            "for GPU compute in a GPU-enabled SDK; only the control host installed with an SDK "
            "that has Pulp's own UI serves this operation, never a plug-in",
            "https://github.com/Generous-Corp/vellum/issues/891");
    return guidance(
        name + " is unavailable on the selected target (" + broker_message +
            "); the target may come from Vellum mode",
        "pulp_control_state_read and pulp_control_instance_read for reads; a Standalone "
        "built with -DPULP_UI_FROM_VELLUM_IN_TREE=OFF for this operation",
        kEditorTracking);
}

static std::string handle_request_raw(const std::string& json);

static std::string control_resource_result(const std::string& id, std::string payload) {
    if (payload.find("\"isError\":true") == std::string::npos)
        return json_result(id, payload);
    const auto message = extract_string(payload, "message");
    return json_error(id, -32002,
                      message.empty() ? "Capability-control resource request failed" : message);
}

std::string pulp_mcp::server::handle_request(const std::string& json) {
    return compact_for_wire(handle_request_raw(json));
}

static std::string handle_request_unguarded(const std::string& json);

// A handler that throws must not take the server down with it: every later
// call from the client would fail with a dead pipe and no reason. The throw
// becomes a typed `internal-error` result for a tool call, and a JSON-RPC
// internal error for anything else.
static std::string handle_request_raw(const std::string& json) {
    std::string what;
    try {
        return handle_request_unguarded(json);
    } catch (const std::exception& exception) {
        what = exception.what();
    } catch (...) {
        what = "unknown exception";
    }
    std::string id = "null";
    std::string method;
    try {
        const auto request = choc::json::parse(json);
        if (request.isObject() && request.hasObjectMember("id"))
            id = choc::json::toString(request["id"], false);
        if (request.isObject() && request.hasObjectMember("method") && request["method"].isString())
            method = std::string(request["method"].getString());
    } catch (...) {
    }
    const auto message = "the request handler threw: " + what;
    if (method != "tools/call")
        return json_error(id, -32603, "Internal error: " + message);
    const auto evidence =
        "{\"ok\":false,\"error\":{\"code\":\"internal-error\",\"message\":" + json_string(message) +
        "}}";
    return json_result(id, "{\"content\":[{\"type\":\"text\",\"text\":" +
                               json_string("Error (internal-error): " + message) +
                               "}],\"isError\":true,\"structuredContent\":" + evidence + "}");
}

static std::string handle_request_unguarded(const std::string& json) {
    choc::value::Value request;
    try {
        if (!strict_json_lexemes(json) || !has_one_complete_root_object(json))
            return json_error("null", -32700, "Parse error");
        request = choc::json::parse(json);
    } catch (...) {
        return json_error("null", -32700, "Parse error");
    }
    if (!has_unique_object_members(request))
        return json_error("null", -32600, "Invalid Request");

    std::string method;
    if (request.hasObjectMember("method") && request["method"].isString())
        method = std::string(request["method"].getString());
    std::string id = "null";
    if (request.hasObjectMember("id"))
        id = choc::json::toString(request["id"], false);

    if (method == "initialize") {
        // serverInfo.version tracks the SDK/CLI release. It is wired to
        // PROJECT_VERSION via tools/mcp/pulp_mcp_version.h.in so
        // doctor/launcher can see real drift between an old installed
        // pulp-mcp and a newer plugin.
        std::string payload =
            std::string(
                R"JSON({"protocolVersion":"2024-11-05","capabilities":{"tools":{},"resources":{"subscribe":false,"listChanged":false}},"serverInfo":{"name":"pulp-mcp","version":")JSON") +
            PULP_MCP_SERVER_VERSION + std::string(R"JSON("}})JSON");
        return json_result(id, payload);
    }

    if (method == "notifications/initialized") {
        return {}; // No response for notifications
    }

    if (method == "tools/list") {
        return json_result(id, pulp_mcp::server::tools_list_json());
    }

    if (method == "resources/templates/list")
        return json_result(id, pulp_mcp::control_mcp_resource_templates_payload());

    if (method == "resources/list")
        return control_resource_result(id, pulp_mcp::control_mcp_resources_list_payload());

    if (method == "resources/read") {
        if (!request.hasObjectMember("params") || !request["params"].isObject() ||
            !has_unique_object_members(request["params"]) ||
            !request["params"].hasObjectMember("uri") || !request["params"]["uri"].isString())
            return json_error(id, -32602, "Invalid control resource params");
        const auto uri = std::string(request["params"]["uri"].getString());
        return control_resource_result(id, pulp_mcp::control_mcp_resource_read_payload(uri));
    }

    if (method == "tools/call") {
        if (!request.hasObjectMember("params") || !request["params"].isObject() ||
            !has_unique_object_members(request["params"]))
            return json_error(id, -32602, "Invalid tools/call params");
        const auto params = request["params"];
        if (!params.hasObjectMember("name") || !params["name"].isString())
            return json_error(id, -32602, "Invalid tools/call name");
        const auto name = std::string(params["name"].getString());
        if (name == "pulp_audio_validate" && json_contains_underflow_number(json)) {
            const auto refusal =
                R"({"schema_version":1,"exit_code":2,"available":false,"reason":"numeric underflow is not representable; pass zero or a representable finite value"})";
            return json_result(id, json_tool_payload(refusal, true));
        }
        std::string args_json = "{}";
        if (params.hasObjectMember("arguments")) {
            if (!params["arguments"].isObject())
                return json_error(id, -32602, "Invalid tools/call arguments");
            args_json = choc::json::toString(params["arguments"], false);
        }
        std::string progress_token;
        if (params.hasObjectMember("_meta") && params["_meta"].isObject() &&
            params["_meta"].hasObjectMember("progressToken") &&
            (params["_meta"]["progressToken"].isString() ||
             params["_meta"]["progressToken"].isInt32() ||
             params["_meta"]["progressToken"].isInt64()))
            progress_token = choc::json::toString(params["_meta"]["progressToken"], false);

        // Per-tool feature detection. If the tool declares a min_sdk floor
        // and the project pins an older SDK, return a structured error result
        // with `isError: true` so the LLM gets actionable upgrade guidance
        // instead of silently running the newer behavior. `pulp_compat` is
        // exempt — clients invoke it
        // *to* discover skew and must always be able to read the
        // matrix. Tools left out of the table default to "0.0.0" so
        // existing behavior is unchanged.
        if (name != "pulp_compat") {
            auto min_sdk = min_sdk_for_tool(name);
            if (min_sdk != "0.0.0") {
                auto project_sdk = resolve_project_sdk_version();
                if (!project_sdk.empty() && compare_semver(project_sdk, min_sdk) < 0) {
                    return json_result(id, compat_error_payload(name, min_sdk, project_sdk));
                }
                // If we couldn't resolve the project SDK at all, fall open.
                // The launcher has already started; gating on "no project
                // root" would make pulp-mcp unusable from `/tmp` or similar.
            }
        }

        std::string result;
        const auto* inspector_tool = find_inspector_mcp_tool(name);
        std::optional<InspectorToolArguments> inspector_arguments;
        if (inspector_tool != nullptr) {
            std::string parse_error;
            inspector_arguments = parse_inspector_tool_arguments(request, name, parse_error);
            if (!inspector_arguments)
                return json_result(id, inspector_error_payload(parse_error));
        }
        if (pulp_mcp::is_control_mcp_tool(name)) {
            result = pulp_mcp::handle_control_mcp_tool(name, args_json, progress_token);
            if (auto guidance = vellum_mode_control_guidance(name, result))
                result = std::move(*guidance);
        } else if (name == "pulp_control_profiles" || name == "pulp_inspect_profiles") {
            result = inspector_profiles_payload();
        } else if (name == "pulp_compat")
            result = handle_compat();
        else if (name == "pulp_build")
            result = handle_build(args_json);
        else if (name == "pulp_test")
            result = handle_test(args_json);
        else if (name == "pulp_status")
            result = handle_status(args_json);
        else if (name == "pulp_graph")
            result = pulp_mcp::handle_graph(args_json);
        else if (name == "pulp_validate")
            result = handle_validate(args_json);
        else if (name == "pulp_gpu_doctor")
            result = handle_gpu_doctor(args_json);
        else if (name == "pulp_gpu_recipes")
            result = handle_gpu_recipes(args_json);
        else if (name == "pulp_gpu_probe")
            result = handle_gpu_probe(args_json);
        else if (name == "pulp_minos")
            result = handle_minos(args_json);
        else if (name == "pulp_kit")
            result = handle_kit(args_json);
        else if (name == "pulp_kit_search")
            result = handle_kit_search(args_json);
        else if (name == "pulp_kit_validate")
            result = handle_kit_validate(args_json);
        else if (name == "pulp_kit_inspect")
            result = handle_kit_inspect(args_json);
        else if (name == "pulp_kit_plan")
            result = handle_kit_plan(args_json);
        else if (name == "pulp_kit_verify")
            result = handle_kit_verify(args_json);
        else if (name == "pulp_kit_apply")
            result = handle_kit_apply(args_json);
        else if (name == "pulp_kit_remove")
            result = handle_kit_remove(args_json);
        else if (name == "pulp_kit_pack")
            result = handle_kit_pack(args_json);
        else if (name == "pulp_kit_publish_check")
            result = handle_kit_publish_check(args_json);
        else if (name == "pulp_kit_init")
            result = handle_kit_init(args_json);
        else if (name == "pulp_content")
            result = handle_content(args_json);
        else if (name == "pulp_content_validate")
            result = handle_content_validate(args_json);
        else if (name == "pulp_content_preview")
            result = handle_content_preview(args_json);
        else if (name == "pulp_content_install")
            result = handle_content_install(args_json);
        else if (name == "pulp_content_update")
            result = handle_content_update(args_json);
        else if (name == "pulp_content_list")
            result = handle_content_list(args_json);
        else if (name == "pulp_content_rescan")
            result = handle_content_rescan(args_json);
        else if (name == "pulp_content_remove")
            result = handle_content_remove(args_json);
        else if (name == "pulp_content_reveal")
            result = handle_content_reveal(args_json);
        else if (name == "pulp_audio_model_list")
            result = handle_audio_model_list(args_json);
        else if (name == "pulp_audio_model_status")
            result = handle_audio_model_status(args_json);
        else if (name == "pulp_audio_model_activate")
            result = handle_audio_model_activate(args_json);
        else if (name == "pulp_audio_excerpt_find")
            result = handle_audio_excerpt_find(args_json);
        else if (name == "pulp_audio_read_bundle")
            result = handle_audio_read_bundle(args_json);
        else if (name == "pulp_audio_probe_json")
            result = handle_audio_probe_json(args_json);
        else if (name == "pulp_audio_scope")
            result = handle_audio_scope(args_json);
        else if (name == "pulp_audio_spectrogram")
            result = handle_audio_spectrogram(args_json);
        else if (name == "pulp_audio_waveform")
            result = handle_audio_waveform(args_json);
        else if (name == "pulp_audio_file_inspect")
            result = handle_audio_file_inspect(args_json);
        else if (name == "pulp_audio_plugin_inspect")
            result = handle_audio_plugin_inspect(args_json);
        else if (name == "pulp_audio_render")
            result = handle_audio_render(args_json);
        else if (name == "pulp_audio_validate")
            result = handle_audio_validate(args_json);
        else if (name == "pulp_audio_compare")
            result = handle_audio_compare(args_json);
        else if (name == "pulp_trace_analyze")
            result = handle_trace_analyze(args_json);
#if PULP_MCP_ENABLE_TIMELINE_TOOLS
        else if (auto timeline = handle_timeline_tool(name, args_json))
            result = std::move(*timeline);
#endif
        else if (name == "pulp_simulate_click") {
            result = handle_ui_simulate_click(args_json);
        } else if (name == "pulp_get_view_tree") {
            result = handle_ui_view_tree(args_json);
        } else if (name == "pulp_screenshot" && ui_request_uses_vellum_host(args_json)) {
            result = handle_ui_screenshot(args_json);
        } else if (name == "pulp_screenshot") {
            result = pulp_mcp::handle_fixture_screenshot(args_json);
        } else if (name == "pulp_create") {
            auto root = find_project_root();
            if (root.empty()) {
                result =
                    "{\"content\":[{\"type\":\"text\",\"text\":\"Error: not in a Pulp project\"}]}";
            } else {
                auto plugin_name = extract_string(args_json, "name");
                auto plugin_type = extract_string(args_json, "type");
                auto manufacturer = extract_string(args_json, "manufacturer");
                if (plugin_name.empty()) {
                    result =
                        "{\"content\":[{\"type\":\"text\",\"text\":\"Error: name is required\"}]}";
                } else {
                    std::string cmd =
                        "python3 " + shell_quote((root / "tools" / "create-project.py").string());
                    cmd += " " + shell_quote(plugin_name);
                    if (!plugin_type.empty())
                        cmd += " --type " + shell_quote(plugin_type);
                    if (!manufacturer.empty())
                        cmd += " --manufacturer " + shell_quote(manufacturer);
                    result = pulp_mcp::run_path_text_tool(cmd + " 2>&1", "create-project.py");
                }
            }
        } else if (name == "pulp_docs_check") {
            auto root = find_project_root();
            if (root.empty()) {
                result =
                    "{\"content\":[{\"type\":\"text\",\"text\":\"Error: not in a Pulp project\"}]}";
            } else {
                const auto script = root / "tools" / "check-docs.sh";
                result = pulp_mcp::run_text_tool(
                    script, "bash " + shell_quote(script.string()) + " 2>&1", "check-docs.sh");
            }
        } else if (name == "pulp_docs_search") {
            auto root = find_project_root();
            auto query = extract_string(args_json, "query");
            if (root.empty()) {
                result =
                    "{\"content\":[{\"type\":\"text\",\"text\":\"Error: not in a Pulp project\"}]}";
            } else if (query.empty()) {
                result =
                    "{\"content\":[{\"type\":\"text\",\"text\":\"Error: query is required\"}]}";
            } else {
                const auto cli = pulp_mcp::resolve_cli_binary(root);
                result = pulp_mcp::run_text_tool(
                    cli, shell_quote(cli.string()) + " docs search " + shell_quote(query) + " 2>&1",
                    "pulp CLI");
            }
        }
        // Perfetto lifecycle is control-plane-only. No trace tool may enter
        // project discovery or the legacy Inspector publication path.
        else if (inspector_tool != nullptr && name.starts_with("pulp_trace_")) {
            std::string inspector_method(inspector_tool->method);
            std::string inspector_params = "{}";
            if (name == "pulp_trace_start") {
                const auto categories = inspector_argument_json(*inspector_arguments, "categories");
                const auto ring_mb = inspector_argument_json(*inspector_arguments, "ring_mb");
                inspector_params = "{";
                if (!categories.empty())
                    inspector_params += "\"categories\":" + categories;
                if (!ring_mb.empty()) {
                    if (inspector_params.size() != 1)
                        inspector_params += ",";
                    inspector_params += "\"ring_mb\":" + ring_mb;
                }
                inspector_params += "}";
            }

            if (inspector_arguments->has_legacy_selector) {
                result = inspector_error_payload(
                    "Error: canonical trace lifecycle does not accept legacy "
                    "host, port, session_id, instance_id, or publication_id selectors");
            } else {
                result = inspector_tool_payload(
                    run_control_trace_command(inspector_method, inspector_params));
                if (auto guidance = vellum_mode_control_guidance(name, result))
                    result = std::move(*guidance);
            }
        }
        // Pending agent-request queue — an in-process read of the
        // pulp::inspect queue core (no CLI shell-out, no audio device).
        // Kept as its own branch because it resolves its own project dir
        // and returns a structured JSON array rather than proxying the
        // inspector wire.
        else if (name == "pulp_inspect_pending_requests")
            result = handle_inspect_pending_requests(args_json);
        else
            return json_error(id, -32601, "Unknown tool: " + name);

        return json_result(id, result);
    }

    if (method == "ping") {
        return json_result(id, "{}");
    }

    return json_error(id, -32601, "Method not found: " + method);
}

// ── Main: stdio JSON-RPC transport ───────────────────────────────────────────

int pulp_mcp::server::run(int argc, char* argv[]) {
    if (argc > 0 && argv != nullptr && argv[0] != nullptr) {
        const auto executable = pulp_mcp::current_process_executable_path(argv[0]);
        pulp_mcp::configure_audio_cli_executable(executable.string());
        pulp_mcp::configure_control_mcp_executable(executable.string());
        pulp_mcp::configure_gpu_doctor_executable(executable.string());
        pulp_mcp::configure_graph_executable(executable.string());
        pulp_mcp::configure_trace_analyze_executable(executable.string());
#if PULP_MCP_ENABLE_INSPECTOR_CLIENT
        g_trace_session_opener = std::shared_ptr<pulp::inspect::InspectorControlSessionOpener>(
            pulp::inspect::make_installed_inspector_control_session_opener({}));
#endif
    }
    std::mutex output_mutex;
    std::atomic_bool content_length_mode{false};
    pulp_mcp::set_control_mcp_notification_sink([&output_mutex,
                                                 &content_length_mode](std::string notification) {
        std::lock_guard lock(output_mutex);
        if (content_length_mode.load())
            std::cout << "Content-Length: " << notification.size() << "\r\n\r\n" << notification;
        else
            std::cout << notification << "\n";
        std::cout.flush();
    });
    // Flag-only invocations short-circuit the JSON-RPC loop so the
    // release-CLI smoke gate and `pulp doctor` can probe the binary
    // without speaking MCP framing. Keep this list narrow — anything
    // that consumes stdin must fall through to the loop below.
    for (int i = 1; i < argc; ++i) {
        std::string_view arg{argv[i]};
        if (arg == "--version" || arg == "-V") {
            std::cout << "pulp-mcp " << PULP_MCP_SERVER_VERSION << "\n";
            return 0;
        }
        if (arg == "--help" || arg == "-h") {
            std::cout << "pulp-mcp " << PULP_MCP_SERVER_VERSION << "\n"
                      << "MCP (Model Context Protocol) server for Pulp.\n"
                      << "Speaks JSON-RPC 2.0 over stdin/stdout — normally\n"
                      << "invoked by .mcp.json using the PULP_MCP_BINARY path.\n"
                      << "\n"
                      << "Flags:\n"
                      << "  --version, -V   Print version and exit\n"
                      << "  --help, -h      Show this help\n";
            return 0;
        }
        std::cerr << "pulp-mcp: unknown flag '" << arg << "'. Try --help.\n";
        return 2;
    }

    // MCP spec: messages on the stdio transport are delimited by
    // newlines and MUST NOT contain embedded `\n` or `\r`. The
    // newline-stripping contract lives inside `handle_request` itself,
    // so callers here just pass through.

    std::vector<std::future<void>> cancellation_requests;
    std::mutex request_mutex;
    std::condition_variable request_condition;
    std::deque<std::pair<std::string, bool>> requests;
    bool input_finished = false;
    const auto write_response = [&output_mutex](std::string response, bool content_length_framed) {
        if (response.empty())
            return;
        std::lock_guard lock(output_mutex);
        if (content_length_framed)
            std::cout << "Content-Length: " << response.size() << "\r\n\r\n" << response;
        else
            std::cout << response << "\n";
        std::cout.flush();
    };
    std::thread request_worker([&] {
        while (true) {
            std::pair<std::string, bool> request;
            {
                std::unique_lock lock(request_mutex);
                request_condition.wait(lock, [&] { return input_finished || !requests.empty(); });
                if (requests.empty())
                    return;
                request = std::move(requests.front());
                requests.pop_front();
            }
            write_response(handle_request(request.first), request.second);
        }
    });
    const auto is_cancellation = [](std::string_view body) {
        try {
            const auto request = choc::json::parse(body);
            return request.isObject() && request.hasObjectMember("method") &&
                   request["method"].isString() && request["method"].getString() == "tools/call" &&
                   request.hasObjectMember("params") && request["params"].isObject() &&
                   request["params"].hasObjectMember("name") &&
                   request["params"]["name"].isString() &&
                   request["params"]["name"].getString() == "pulp_control_cancel";
        } catch (...) {
            return false;
        }
    };
    const auto dispatch = [&](std::string body, bool content_length_framed) {
        if (!is_cancellation(body)) {
            {
                std::lock_guard lock(request_mutex);
                if (requests.size() >= 64) {
                    auto id = extract_raw(body, "id");
                    write_response(
                        json_error(id.empty() ? "null" : id, -32001, "MCP request queue is full"),
                        content_length_framed);
                    return;
                }
                requests.emplace_back(std::move(body), content_length_framed);
            }
            request_condition.notify_one();
            return;
        }
        std::erase_if(cancellation_requests, [](std::future<void>& request) {
            if (request.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                return false;
            request.get();
            return true;
        });
        if (cancellation_requests.size() >= 64) {
            cancellation_requests.front().get();
            cancellation_requests.erase(cancellation_requests.begin());
        }
        cancellation_requests.emplace_back(std::async(
            std::launch::async, [body = std::move(body), content_length_framed, &write_response] {
                write_response(handle_request(body), content_length_framed);
            }));
    };

    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty())
            continue;

        // MCP uses Content-Length header framing
        if (line.find("Content-Length:") == 0) {
            content_length_mode.store(true);
            int length = std::stoi(line.substr(15));
            std::getline(std::cin, line); // empty line
            std::string body(length, '\0');
            std::cin.read(body.data(), length);

            dispatch(std::move(body), true);
            continue;
        }

        // Also handle bare JSON (for simpler testing AND the
        // newline-delimited MCP stdio transport that Claude Code uses).
        dispatch(line, false);
    }

    {
        std::lock_guard lock(request_mutex);
        input_finished = true;
    }
    request_condition.notify_one();
    request_worker.join();
    for (auto& request : cancellation_requests)
        request.get();
    pulp_mcp::set_control_mcp_notification_sink({});

    return 0;
}
