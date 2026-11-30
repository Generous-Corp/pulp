// mcp_tools.cpp — Project build, test, status, and validation MCP handlers.

#include "mcp_tools.hpp"
#include "mcp_command.hpp"
#include "mcp_json.hpp"
#include "mcp_shell.hpp"
#include "mcp_tools_internal.hpp"
#include <pulp/platform/child_process.hpp>

#include <filesystem>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>

namespace fs = std::filesystem;

namespace pulp_mcp {

namespace {
std::mutex graph_executable_mutex;
fs::path graph_executable;
} // namespace

void configure_graph_executable(std::string executable_path) {
    std::lock_guard lock(graph_executable_mutex);
    graph_executable = std::move(executable_path);
}

std::string handle_build(const std::string& /*params_json*/) {
    auto root = find_project_root();
    if (root.empty())
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: not in a Pulp project\"}]}";

    auto build_dir = root / "build";
    std::string output;

    if (!fs::exists(build_dir / "CMakeCache.txt")) {
        const auto configure = exec_with_status("cmake -B " + shell_quote(build_dir.string()) +
                                                " -S " + shell_quote(root.string()) + " 2>&1");
        if (auto failure = classify_command_run(configure, "cmake configure", {}))
            return command_error_result(*failure);
        output += configure.output;
    }

    // MCP invokes the same governor as shell and CLI build entry points. Keep
    // the command's output and exit status visible to the caller; `exec()`
    // would turn a failing build with diagnostic output into a successful
    // handler response.
    const auto governor = root / "tools" / "ci" / "governed-build.sh";
    const auto build = "bash " + shell_quote(governor.string()) + " cmake --build " +
                       shell_quote(build_dir.string()) + " 2>&1";
    const auto result = exec_with_status(build);
    output += result.output;
    if (auto failure = classify_command_run(result, "governed build", governor)) {
        failure->output = output;
        return command_error_result(*failure);
    }

    return "{\"content\":[{\"type\":\"text\",\"text\":" + json_string(output) + "}]}";
}

std::string handle_test(const std::string& params_json) {
    auto root = find_project_root();
    if (root.empty())
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: not in a Pulp project\"}]}";

    auto build_dir = root / "build";
    std::string cmd =
        "ctest --test-dir " + shell_quote(build_dir.string()) + " --output-on-failure";

    auto filter = extract_string(params_json, "filter");
    if (!filter.empty())
        cmd += " -R " + shell_quote(filter);

    return run_path_text_tool(cmd + " 2>&1", "ctest");
}

std::string handle_status(const std::string& /*params_json*/) {
    auto root = find_project_root();
    if (root.empty())
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: not in a Pulp project\"}]}";

    std::ostringstream out;
    out << "Pulp Project: " << root.string() << "\n";

    auto branch =
        exec("git -C " + shell_quote(root.string()) + " branch --show-current 2>/dev/null");
    if (!branch.empty()) {
        while (!branch.empty() && branch.back() == '\n')
            branch.pop_back();
        out << "Branch: " << branch << "\n";
    }

    auto build_dir = root / "build";
    out << "Build: " << (fs::exists(build_dir / "CMakeCache.txt") ? "configured" : "not configured")
        << "\n";
    out << import_design_defaults_line();

    int src = 0, hdr = 0, tests = 0;
    for (auto& e : fs::recursive_directory_iterator(root / "core")) {
        auto ext = e.path().extension().string();
        if (ext == ".cpp" || ext == ".mm")
            ++src;
        if (ext == ".hpp" || ext == ".h")
            ++hdr;
    }
    if (fs::exists(root / "test")) {
        for (auto& e : fs::directory_iterator(root / "test")) {
            if (e.path().extension() == ".cpp")
                ++tests;
        }
    }
    out << "Sources: " << src << " impl, " << hdr << " headers, " << tests << " test files\n";

    return "{\"content\":[{\"type\":\"text\",\"text\":" + json_string(out.str()) + "}]}";
}

std::string handle_validate(const std::string& params_json) {
    auto root = find_project_root();
    if (root.empty())
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: not in a Pulp project\"}]}";

    std::string cmd = shell_quote(resolve_cli_binary(root).string()) + " validate --json";
    if (extract_bool(params_json, "all", false)) {
        cmd += " --all";
    }
    if (extract_bool(params_json, "screenshot", false)) {
        if (ui_from_vellum())
            return capability_unavailable_result(
                "pulp validate --screenshot captures the editor through Pulp's view layer, which "
                "this SDK does not build: its UI comes from Vellum",
                "`vellum screenshot --bundle B --output shot.png` for a Vellum authoring bundle; "
                "capturing a built plug-in's Vellum editor is not available yet",
                "https://github.com/Generous-Corp/vellum/issues/894");
        cmd += " --screenshot";
    }
    cmd += " 2>&1";

    return run_text_tool(resolve_cli_binary(root), cmd, "pulp CLI");
}

std::string handle_minos(const std::string& params_json) {
    auto root = find_project_root();
    if (root.empty())
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: not in a Pulp project\"}]}";

    auto binary = extract_string(params_json, "binary");
    if (binary.empty()) {
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: binary is required\"}]}";
    }
    // Delegate to `pulp minos measure <binary>` so the CLI, slash command,
    // and this MCP tool all share one path down to measure_min_os.py.
    std::string cmd = shell_quote(resolve_cli_binary(root).string()) + " minos measure " +
                      shell_quote(binary) + " 2>&1";
    return run_text_tool(resolve_cli_binary(root), cmd, "pulp CLI");
}

namespace {
std::string graph_tool_result(bool failed, const std::string& text) {
    return "{\"isError\":" + std::string(failed ? "true" : "false") +
           ",\"content\":[{\"type\":\"text\",\"text\":" + json_string(text) + "}]}";
}

// The refusal the CLI prints for a bad diff invocation, so an MCP caller sees
// the same GraphError object whether the mistake is caught here or there.
std::string graph_diff_input_error(const std::string& code, const std::string& message) {
    return graph_tool_result(true, "{\"valid\":false,\"code\":" + json_string(code) +
                                       ",\"message\":" + json_string(message) + "}\n");
}

// A failed diff that printed nothing (a timeout, an output cap, a
// cancellation or a crash) still tells the caller why it failed.
std::string graph_diff_silent_failure_text(const pulp::platform::ProcessResult& process) {
    if (process.timed_out)
        return "Error: graph diff timed out";
    if (process.output_limit_exceeded)
        return "Error: graph diff output exceeded its limit";
    if (process.was_cancelled)
        return "Error: graph diff was cancelled";
    return "Error: graph diff exited with code " + std::to_string(process.exit_code) +
           " and no output";
}

// Delegates to `pulp-cpp graph diff BEFORE AFTER --json`, the one
// implementation the CLI runs. The process is the matched sibling of this
// server, started without a shell, with a deadline and an output cap. A
// comparison that finds differences exits 0 and is a successful result; only
// a refusal (CLI exit 1 or 2) is an MCP error.
std::string handle_graph_diff(const std::string& params_json) {
    if (!extract_string(params_json, "path").empty())
        return graph_diff_input_error("invalid_option", "diff takes before and after, not path");
    for (const char* key : {"input", "source_node", "source_port", "destination_node",
                            "destination_port", "edge_kind", "destination_param", "block_frames"}) {
        if (!extract_raw(params_json, key).empty())
            return graph_diff_input_error("invalid_option",
                                          std::string("diff does not accept ") + key);
    }
    if (extract_bool(params_json, "plan", false) || extract_bool(params_json, "latency", false) ||
        extract_bool(params_json, "node_loads", false))
        return graph_diff_input_error("invalid_option",
                                      "plan, latency and node_loads are only valid for probe");
    // The paths are decoded JSON strings: an escaped backslash in a Windows
    // path, an escaped quote or a \u escape reaches the CLI as the character
    // it denotes, not as its escape sequence.
    std::string before, after;
    for (auto [key, value] : {std::pair{"before", &before}, std::pair{"after", &after}}) {
        if (!extract_decoded_string(params_json, key, *value) &&
            !extract_raw(params_json, key).empty())
            return graph_diff_input_error("invalid_option",
                                          std::string(key) + " must be a valid JSON string");
    }
    if (before.empty() || after.empty())
        return graph_diff_input_error("missing_input",
                                      "diff requires exactly two graph files: BEFORE AFTER");
    fs::path binary;
    {
        std::lock_guard lock(graph_executable_mutex);
        if (!graph_executable.empty())
            binary = sibling_pulp_cpp_path(graph_executable);
    }
    if (binary.empty() || !fs::is_regular_file(binary))
        return "{\"isError\":true,\"content\":[{\"type\":\"text\",\"text\":\"Error: matched "
               "sibling pulp-cpp is unavailable\"}]}";
    pulp::platform::ProcessOptions options;
    options.timeout_ms = 30000;
    options.max_output_bytes = 2 * 1024 * 1024;
    const auto process = pulp::platform::ChildProcess::run(
        binary.string(), {"graph", "diff", before, after, "--json"}, options);
    const bool failed = process.exit_code != 0 || process.timed_out ||
                        process.output_limit_exceeded || process.was_cancelled;
    auto output = process.stdout_output.empty() ? process.stderr_output : process.stdout_output;
    if (failed && output.empty())
        output = graph_diff_silent_failure_text(process);
    return graph_tool_result(failed, output);
}
} // namespace

std::string handle_graph(const std::string& params_json) {
    auto path = extract_string(params_json, "path");
    auto op = extract_string(params_json, "operation");
    if (op == "diff")
        return handle_graph_diff(params_json);
    if (path.empty() && op != "catalog")
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: path is required\"}]}";
    if (op.empty())
        op = "inspect";
    if (op != "inspect" && op != "validate" && op != "explain" && op != "render" && op != "probe" &&
        op != "report" && op != "fmt" && op != "catalog")
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: operation is not available "
               "through the read-only MCP surface\"}]}";
    if (op != "probe" &&
        (extract_bool(params_json, "plan", false) || extract_bool(params_json, "latency", false) ||
         extract_bool(params_json, "node_loads", false)))
        return "{\"isError\":true,\"content\":[{\"type\":\"text\",\"text\":\"Error: "
               "plan, latency and node_loads are only valid for probe\"}]}";
    fs::path binary;
    if (op == "probe") {
        std::lock_guard lock(graph_executable_mutex);
        if (!graph_executable.empty())
            binary = sibling_pulp_cpp_path(graph_executable);
        if (binary.empty() || !fs::is_regular_file(binary))
            return "{\"isError\":true,\"content\":[{\"type\":\"text\",\"text\":\"Error: matched "
                   "sibling pulp-cpp is unavailable\"}]}";
    } else {
        const auto root = find_project_root();
        if (root.empty())
            return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: not in a Pulp project\"}]}";
        binary = resolve_cli_binary(root);
    }
    auto command = shell_quote(binary.string()) + " graph " + shell_quote(op) + " " +
                   shell_quote(path) + " --json";
    if (op == "probe") {
        std::vector<std::string> arguments{"graph", "probe", path, "--json"};
        for (const auto& [key, flag] : {std::pair{"input", "--input"},
                                        {"source_node", "--source-node"},
                                        {"source_port", "--source-port"},
                                        {"destination_node", "--destination-node"},
                                        {"destination_port", "--destination-port"},
                                        {"edge_kind", "--edge-kind"},
                                        {"destination_param", "--destination-param"}}) {
            // MCP's destination_param is a JSON integer, while the process
            // boundary consumes argv strings. Preserve its raw numeric token
            // instead of treating it as a missing string and dropping the
            // control-edge selector before invoking the sibling CLI.
            const auto value = key == "destination_param" ? extract_raw(params_json, key)
                                                          : extract_string(params_json, key);
            if (!value.empty() && value != "null") {
                arguments.emplace_back(flag);
                arguments.push_back(value);
            }
        }
        for (const auto& [key, flag] : {std::pair{"plan", "--plan"},
                                        {"latency", "--latency"},
                                        {"node_loads", "--node-loads"}}) {
            if (extract_bool(params_json, key, false))
                arguments.emplace_back(flag);
        }
        const auto block = extract_raw(params_json, "block_frames");
        if (!block.empty()) {
            arguments.emplace_back("--block-frames");
            arguments.push_back(std::to_string(extract_int(params_json, "block_frames", -1)));
        }
        pulp::platform::ProcessOptions options;
        options.timeout_ms = 30000;
        options.max_output_bytes = 2 * 1024 * 1024;
        const auto process = pulp::platform::ChildProcess::run(binary.string(), arguments, options);
        const bool failed = process.exit_code != 0 || process.timed_out ||
                            process.output_limit_exceeded || process.was_cancelled;
        const auto output =
            process.stdout_output.empty() ? process.stderr_output : process.stdout_output;
        return "{\"isError\":" + std::string(failed ? "true" : "false") +
               ",\"content\":[{\"type\":\"text\",\"text\":" + json_string(output) + "}]}";
    }
    if (op == "fmt")
        command += " --notation";
    // A graph that reads audio_in refuses to render without a source, so the
    // read-only render forwards the input WAV; the output WAV stays CLI-only.
    if (op == "render") {
        const auto input = extract_string(params_json, "input");
        if (!input.empty())
            command += " --input " + shell_quote(input);
    }
    const auto result = exec_with_status(command + " 2>&1");
    return "{\"isError\":" + std::string(result.failed() ? "true" : "false") +
           ",\"content\":[{\"type\":\"text\",\"text\":" + json_string(result.output) + "}]}";
}

} // namespace pulp_mcp
