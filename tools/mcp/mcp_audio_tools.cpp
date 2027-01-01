// mcp_audio_tools.cpp — Audio service, probe, render, and comparison MCP handlers.

#include "mcp_command.hpp"
#include "mcp_json.hpp"
#include "mcp_shell.hpp"
#include "mcp_tools.hpp"
#include "mcp_tools_internal.hpp"
#include "pulp_mcp_version.h"

#include "../audio_validation_catalog.hpp"
#include <choc/text/choc_JSON.h>
#include <pulp/platform/child_process.hpp>
#include <pulp/tools/audio/excerpt_service.hpp>
#include <pulp/tools/audio/model_store.hpp>
#include <pulp/tools/audio/service.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace pulp_mcp {

namespace {

std::mutex audio_cli_executable_mutex;
fs::path audio_cli_executable;

fs::path audio_server_path() {
    std::lock_guard lock(audio_cli_executable_mutex);
    return audio_cli_executable.empty() ? current_process_executable_path() : audio_cli_executable;
}

// The native engine that lists and runs the audio checks, and the build folder
// it comes from. The folder is empty for an installed pair.
struct AudioEngine {
    fs::path path;
    fs::path build;
};

// CMakeLists.txt and core/ also describe a project that only uses Pulp.
bool pulp_checkout(const fs::path& root) {
    std::error_code ec;
    return fs::is_regular_file(root / "tools" / "cli" / "pulp_cli.cpp", ec);
}

// The launcher named "pulp" is never an engine. It could delegate to a
// different installation through PATH.
bool audio_engine_ready(const fs::path& path) {
    return (path.filename() == "pulp-cpp" || path.filename() == "pulp-cpp.exe") &&
           executable_file(path);
}

// Listing and measuring select the same path. This listing starts no measurement engine.
// PULP_BUILD_DIR is an explicit choice, so a wrong value is reported and never
// replaced by another build. A Pulp checkout uses its own build. Other projects
// use a pulp-cpp they built, or else the installed pair.
AudioEngine select_audio_engine() {
    const auto root = find_project_root();
    if (const auto* named = std::getenv("PULP_BUILD_DIR"); named && *named) {
        // An absolute value replaces the folder in front of it.
        const auto build = (root.empty() ? fs::current_path() : root) / named;
        return {resolve_native_cli_binary(build), build};
    }
    if (!root.empty()) {
        const auto build = root / "build";
        const auto built = resolve_native_cli_binary(build);
        if (audio_engine_ready(built) || pulp_checkout(root))
            return {built, build};
    }
    return {sibling_pulp_cpp_path(audio_server_path()), {}};
}

// A run that was meant to write an artifact and did not. A non-zero exit keeps
// its own code; a clean exit that still wrote nothing is `missing-artifact`.
std::string missing_artifact_result(const ExecResult& run, const std::string& label,
                                    const std::string& what, const fs::path& binary) {
    if (auto failure = classify_command_run(run, label, binary)) {
        failure->message = label + " " + what;
        if (failure->exit_code)
            failure->message += " (exit status " + std::to_string(*failure->exit_code) + ")";
        return command_error_result(*failure);
    }
    CommandFailure failure;
    failure.code = "missing-artifact";
    failure.message = label + " " + what;
    failure.binary = binary;
    failure.exit_code = run.status;
    failure.output = run.output;
    return command_error_result(failure);
}

} // namespace

void configure_audio_cli_executable(std::string executable_path) {
    std::lock_guard lock(audio_cli_executable_mutex);
    audio_cli_executable = std::move(executable_path);
}

std::string handle_audio_model_status(const std::string& /*params_json*/) {
    auto status = pulp::tools::audio::query_model_status();
    return json_tool_payload(pulp::tools::audio::to_json(status));
}

std::string handle_audio_model_list(const std::string& /*params_json*/) {
    auto result = pulp::tools::audio::list_models();
    return json_tool_payload(pulp::tools::audio::to_json(result));
}

std::string handle_audio_model_activate(const std::string& params_json) {
    auto model_id = extract_string(params_json, "model_id");
    if (model_id.empty()) {
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: model_id is required\"}]}";
    }

    auto result = pulp::tools::audio::activate_model(model_id);
    return json_tool_payload(pulp::tools::audio::to_json(result));
}

std::string handle_audio_read_bundle(const std::string& params_json) {
    auto bundle_path = extract_string(params_json, "bundle_path");
    if (bundle_path.empty()) {
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: bundle_path is required\"}]}";
    }

    auto bundle = pulp::tools::audio::read_excerpt_bundle(bundle_path);
    return json_tool_payload(pulp::tools::audio::to_json(bundle));
}

std::string handle_audio_excerpt_find(const std::string& params_json) {
    auto text = extract_string(params_json, "text");
    auto input_path = extract_string(params_json, "input_path");
    if (text.empty() || input_path.empty()) {
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: text and input_path are "
               "required\"}]}";
    }

    pulp::tools::audio::ExcerptFindRequest request;
    request.text = text;
    request.input_path = input_path;
    request.model_id = extract_string(params_json, "model_id");
    request.recursive = extract_bool(params_json, "recursive", false);
    request.top_k = static_cast<std::size_t>(extract_int(params_json, "top", 5));
    request.window_ms = static_cast<uint64_t>(extract_int(params_json, "window_ms", 1500));
    request.hop_ms = static_cast<uint64_t>(extract_int(params_json, "hop_ms", 250));
    request.min_score = extract_double(params_json, "min_score", 0.0);
    request.max_candidates_per_file =
        static_cast<std::size_t>(extract_int(params_json, "max_candidates_per_file", 3));
    request.bundle_out = extract_string(params_json, "bundle_out");

    auto result = pulp::tools::audio::run_excerpt_find(request);
    return json_tool_payload(pulp::tools::audio::to_json(result));
}

std::string handle_audio_probe_json(const std::string& params_json) {
    auto root = find_project_root();
    if (root.empty()) {
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: not in a Pulp project\"}]}";
    }

    int frames = 90;
    auto frames_raw = extract_raw(params_json, "frames");
    if (!frames_raw.empty() && frames_raw != "null") {
        frames = extract_int(params_json, "frames", -1);
        if (frames <= 0) {
            return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: frames must be a positive "
                   "integer\"}]}";
        }
    }

    auto target = extract_string(params_json, "target");
    if (!target.empty() && target.front() == '-') {
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: target must be a standalone "
               "target name, not an option\"}]}";
    }
    std::string temp_error;
    auto temp = make_private_probe_json_temp(temp_error);
    if (temp.json_path.empty()) {
        return "{\"content\":[{\"type\":\"text\",\"text\":" + json_string("Error: " + temp_error) +
               "}]}";
    }
    const ProbeJsonTempGuard temp_guard(temp.directory);
    auto output_path = temp.json_path;

    std::string cmd = shell_quote(source_build_cli_path(root).string()) + " run";
    if (!target.empty())
        cmd += " " + shell_quote(target);
    cmd += " --audio-probe-json " + shell_quote(output_path.string());
    cmd += " --frames " + std::to_string(frames);
    cmd += " 2>&1";

    if (auto missing = missing_binary_result(source_build_cli_path(root), "pulp CLI"))
        return *missing;
    const auto run = exec_with_status(cmd);
    const auto& output = run.output;
    auto probe_json = read_text_file(output_path);
    std::error_code remove_ec;
    fs::remove_all(temp.directory, remove_ec);

    if (probe_json.empty())
        return missing_artifact_result(run, "pulp run", "did not write audio probe JSON",
                                       source_build_cli_path(root));
    std::string normalized_json;
    std::string parse_error;
    if (!normalize_structured_json(probe_json, normalized_json, parse_error)) {
        std::string message = "Error: " + parse_error + "\n" + probe_json;
        if (!output.empty())
            message += "\n" + output;
        return "{\"content\":[{\"type\":\"text\",\"text\":" + json_string(message) + "}]}";
    }

    return json_tool_payload(normalized_json);
}

std::string handle_audio_scope(const std::string& params_json) {
    auto root = find_project_root();
    if (root.empty()) {
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: not in a Pulp project\"}]}";
    }

    int frames = 90;
    auto frames_raw = extract_raw(params_json, "frames");
    if (!frames_raw.empty() && frames_raw != "null") {
        frames = extract_int(params_json, "frames", -1);
        if (frames <= 0) {
            return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: frames must be a positive "
                   "integer\"}]}";
        }
    }

    int window = 2048;
    auto window_raw = extract_raw(params_json, "window");
    if (!window_raw.empty() && window_raw != "null") {
        window = extract_int(params_json, "window", -1);
        if (window <= 0) {
            return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: window must be a positive "
                   "integer\"}]}";
        }
    }

    int channel = 0;
    auto channel_raw = extract_raw(params_json, "channel");
    if (!channel_raw.empty() && channel_raw != "null") {
        channel = extract_int(params_json, "channel", -1);
        if (channel < 0) {
            return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: channel must be a "
                   "non-negative integer\"}]}";
        }
    }

    auto trigger = extract_string(params_json, "trigger");
    if (trigger.empty())
        trigger = "rising-zero";
    auto normalized_trigger = trigger;
    std::replace(normalized_trigger.begin(), normalized_trigger.end(), '_', '-');
    if (normalized_trigger != "none" && normalized_trigger != "off" &&
        normalized_trigger != "raw" && normalized_trigger != "rising-zero") {
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: trigger must be one of none, "
               "raw, off, rising-zero\"}]}";
    }

    auto target = extract_string(params_json, "target");
    if (!target.empty() && target.front() == '-') {
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: target must be a standalone "
               "target name, not an option\"}]}";
    }

    auto input_wav = extract_string(params_json, "input_wav");
    auto png_path = extract_string(params_json, "png_path");
    if (!input_wav.empty() && !target.empty()) {
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: target and input_wav are "
               "mutually exclusive\"}]}";
    }
    if (!png_path.empty() && input_wav.empty()) {
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: png_path is only supported with "
               "input_wav\"}]}";
    }

    std::string temp_error;
    auto temp = make_private_probe_json_temp(temp_error);
    if (temp.json_path.empty()) {
        return "{\"content\":[{\"type\":\"text\",\"text\":" + json_string("Error: " + temp_error) +
               "}]}";
    }
    const ProbeJsonTempGuard temp_guard(temp.directory);
    auto output_path = temp.directory / "scope.json";

    std::string cmd = shell_quote(source_build_cli_path(root).string()) + " audio scope";
    if (!target.empty())
        cmd += " " + shell_quote(target);
    if (!input_wav.empty())
        cmd += " --input-wav " + shell_quote(input_wav);
    cmd += " --json " + shell_quote(output_path.string());
    cmd += " --frames " + std::to_string(frames);
    cmd += " --window " + std::to_string(window);
    cmd += " --trigger " + shell_quote(trigger);
    cmd += " --channel " + std::to_string(channel);
    if (!png_path.empty())
        cmd += " --png " + shell_quote(png_path);
    cmd += " 2>&1";

    if (auto missing = missing_binary_result(source_build_cli_path(root), "pulp CLI"))
        return *missing;
    const auto run = exec_with_status(cmd);
    const auto& output = run.output;
    auto scope_json = read_text_file(output_path);
    std::error_code remove_ec;
    fs::remove_all(temp.directory, remove_ec);

    if (scope_json.empty())
        return missing_artifact_result(run, "pulp audio scope", "did not write scope JSON",
                                       source_build_cli_path(root));

    std::string normalized_json;
    std::string parse_error;
    if (!normalize_structured_json(scope_json, normalized_json, parse_error)) {
        std::string message = "Error: " + parse_error + "\n" + scope_json;
        if (!output.empty())
            message += "\n" + output;
        return "{\"content\":[{\"type\":\"text\",\"text\":" + json_string(message) + "}]}";
    }

    return json_tool_payload(normalized_json);
}

std::string handle_audio_file_inspect(const std::string& params_json) {
    auto root = find_project_root();
    if (root.empty()) {
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: not in a Pulp project\"}]}";
    }
    auto arg_error = [](const std::string& msg) {
        return "{\"content\":[{\"type\":\"text\",\"text\":" + json_string(msg) + "}]}";
    };
    const auto path = extract_string(params_json, "path");
    if (path.empty() || path.front() == '-')
        return arg_error("Error: path is required and must be a file path");

    // The tool is a thin wrapper: every flag maps to the CLI verb so the JSON
    // an agent receives here is byte-for-byte the CLI's own report.
    std::string cmd = shell_quote(source_build_cli_path(root).string()) + " audio inspect " +
                      shell_quote(path) + " --json";
    if (extract_bool(params_json, "include_metadata_text", false))
        cmd += " --include-metadata-text";
    if (extract_bool(params_json, "absolute_paths", false))
        cmd += " --absolute-paths";

    auto has = [&](const char* key) {
        const auto raw = extract_raw(params_json, key);
        return !raw.empty() && raw != "null";
    };
    const bool raw = has("raw_format") || has("raw_channels") || has("raw_rate") ||
                     has("raw_endian") || has("raw_offset");
    if (raw) {
        cmd += " --raw";
        for (const char* key : {"raw_format", "raw_endian"}) {
            if (!has(key))
                continue;
            const auto value = extract_string(params_json, key);
            if (value.empty() || value.front() == '-')
                return arg_error(std::string("Error: ") + key + " must be a name, not an option");
            cmd += " --" + std::string(std::string_view(key).substr(4)) + " " + shell_quote(value);
        }
        for (const char* key : {"raw_channels", "raw_rate", "raw_offset"}) {
            if (!has(key))
                continue;
            const auto text = extract_raw(params_json, key);
            if (text.empty() ||
                !std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; }))
                return arg_error(std::string("Error: ") + key + " must be a non-negative integer");
            cmd += " --" + std::string(std::string_view(key).substr(4)) + " " + text;
        }
    }

    std::string temp_error;
    auto temp = make_private_probe_json_temp(temp_error);
    if (temp.json_path.empty())
        return arg_error("Error: " + temp_error);
    const ProbeJsonTempGuard temp_guard(temp.directory);
    const auto diagnostics_path = temp.directory / "diagnostics.txt";
    cmd += " 2> " + shell_quote(diagnostics_path.string());
    if (auto missing = missing_binary_result(source_build_cli_path(root), "pulp CLI"))
        return *missing;
    const auto run = exec_with_status(cmd);
    const auto diagnostics = read_text_file(diagnostics_path);
    std::error_code remove_ec;
    fs::remove_all(temp.directory, remove_ec);

    // Exit 2 means "container not recognized" and the report is still the
    // answer; exit 1 is a usage or read failure with nothing to parse.
    if (run.status == 1 || run.status < 0 || run.output.empty()) {
        std::string message = "Error: pulp audio inspect failed.";
        if (!diagnostics.empty())
            message += "\n" + diagnostics;
        if (!run.output.empty())
            message += "\n" + run.output;
        return arg_error(message);
    }
    std::string normalized;
    std::string parse_error;
    if (!normalize_structured_json(run.output, normalized, parse_error))
        return arg_error("Error: " + parse_error + "\n" + run.output);
    return json_tool_payload(normalized);
}

std::string handle_audio_plugin_inspect(const std::string& params_json) {
    auto root = find_project_root();
    if (root.empty()) {
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: not in a Pulp project\"}]}";
    }
    auto arg_error = [](const std::string& msg) {
        return "{\"content\":[{\"type\":\"text\",\"text\":" + json_string(msg) + "}]}";
    };
    const auto plugin = extract_string(params_json, "plugin");
    if (plugin.empty() || plugin.front() == '-')
        return arg_error("Error: plugin is required and must be a bundle path");

    std::string cmd = shell_quote(source_build_cli_path(root).string()) +
                      " audio plugin-inspect --plugin " + shell_quote(plugin);
    auto add_str = [&](const char* key, const char* flag) {
        const auto value = extract_string(params_json, key);
        if (!value.empty())
            cmd += std::string(" ") + flag + " " + shell_quote(value);
    };
    add_str("format", "--format");
    add_str("id", "--id");

    auto has = [&](const char* key) {
        const auto raw = extract_raw(params_json, key);
        return !raw.empty() && raw != "null";
    };
    auto add_int = [&](const char* key, const char* flag, int minimum) -> std::string {
        if (!has(key))
            return {};
        const int value = extract_int(params_json, key, minimum - 1);
        if (value < minimum)
            return std::string("Error: ") + key +
                   " must be an integer >= " + std::to_string(minimum);
        cmd += std::string(" ") + flag + " " + std::to_string(value);
        return {};
    };
    for (auto error : {add_int("block", "--block", 1), add_int("warmup_ms", "--warmup-ms", 0),
                       add_int("timeout_ms", "--timeout-ms", 1)}) {
        if (!error.empty())
            return arg_error(error);
    }
    if (has("sample_rate")) {
        const double rate = extract_double(params_json, "sample_rate", -1.0);
        if (!(std::isfinite(rate) && rate > 0.0))
            return arg_error("Error: sample_rate must be positive");
        cmd += " --sample-rate " + std::to_string(rate);
    }
    std::string temp_error;
    auto temp = make_private_probe_json_temp(temp_error);
    if (temp.json_path.empty())
        return arg_error("Error: " + temp_error);
    const ProbeJsonTempGuard temp_guard(temp.directory);
    const auto diagnostics_path = temp.directory / "diagnostics.txt";
    // Keep stdout as the JSON protocol. Vendor libraries and the host scanner
    // may write diagnostics to stderr even on success.
    cmd += " 2> " + shell_quote(diagnostics_path.string());
    if (auto missing = missing_binary_result(source_build_cli_path(root), "pulp CLI"))
        return *missing;
    const auto run = exec_with_status(cmd);
    const auto diagnostics = read_text_file(diagnostics_path);
    std::error_code remove_ec;
    fs::remove_all(temp.directory, remove_ec);
    if (run.failed()) {
        std::string message = "Error: isolated plugin inspection failed.";
        if (!diagnostics.empty())
            message += "\n" + diagnostics;
        if (!run.output.empty())
            message += "\n" + run.output;
        return arg_error(message);
    }
    std::string normalized;
    std::string parse_error;
    if (!normalize_structured_json(run.output, normalized, parse_error))
        return arg_error("Error: " + parse_error + "\n" + run.output);
    return json_tool_payload(normalized);
}

namespace {

std::string validation_refusal(const std::string& reason) {
    return json_tool_payload(R"({"schema_version":1,"exit_code":2,"available":false,"reason":)" +
                                 json_string(reason) + "}",
                             true);
}

// The launcher and the server accept exactly three canonical decimal
// components. Refuse ambiguous output such as a partial or suffixed version.
bool release_number(std::string_view version) {
    for (int i = 0; i < 3; ++i) {
        const auto dot = version.find('.');
        const auto part = version.substr(0, dot);
        if (part.empty() || (part.size() > 1 && part.front() == '0'))
            return false;
        std::uint32_t value{};
        const auto end = part.data() + part.size();
        const auto parsed = std::from_chars(part.data(), end, value);
        if (parsed.ec != std::errc{} || parsed.ptr != end)
            return false;
        if (dot == std::string_view::npos)
            return i == 2;
        version.remove_prefix(dot + 1);
    }
    return false;
}

fs::path audio_build_folder(const fs::path& executable, const char* kind) {
    auto dir = executable.parent_path();
    if (dir.filename() != kind)
        dir = dir.parent_path();
    return dir.filename() == kind && dir.parent_path().filename() == "tools"
               ? dir.parent_path().parent_path()
               : fs::path{};
}

// Probe only the executable selected for this call.
std::optional<std::string> check_audio_release(const AudioEngine& engine, std::string& identity) {
    const auto& cli = engine.path;
    const auto server = audio_server_path();
    const std::string version = PULP_MCP_SERVER_VERSION;
    const auto server_build = audio_build_folder(server, "mcp");
    // A user is free to name the install directory tools/cli.
    const auto selected_build = !engine.build.empty() ? engine.build
                                : cli.parent_path() == server.parent_path()
                                    ? fs::path{}
                                    : audio_build_folder(cli, "cli");
    const auto build = !selected_build.empty() ? selected_build : server_build;
    std::error_code ec;
    auto refuse = [&](const std::string& code, const std::string& found) {
        auto why = code + ". " + server.string() + " (" + version + ") selected " + cli.string() +
                   " (" + found + "). ";
        if (code == "probe-timeout")
            return why + "Version check exceeded 10 seconds. Retry when the host is less busy.";
        if (!build.empty())
            return why +
                   "Rebuild from the source root with tools/ci/governed-build.sh cmake --build " +
                   shell_quote(build.string()) + " --target pulp-cli";
        // A long-lived MCP process can predate the installation on disk.
        // Never recommend a downgrade to the version compiled into the server.
        const auto launcher =
            server.parent_path() / (server.extension() == ".exe" ? "pulp.exe" : "pulp");
        if (!fs::is_regular_file(launcher, ec))
            return why + "Restore the complete CLI package including " + launcher.string() +
                   " and restart MCP.";
        auto command = shell_quote(launcher.string()) + " doctor --versions --json";
        if (const auto* rollback = std::getenv("PULP_USE_CPP"); rollback && *rollback) {
#if defined(_WIN32)
            command = "cmd /d /c \"set PULP_USE_CPP=& " + command + "\"";
#else
            command = "/usr/bin/env -u PULP_USE_CPP " + command;
#endif
        }
        return why + "Restart MCP. Check the installed launcher for repair instructions with " +
               command;
    };
    if (!audio_engine_ready(cli))
        return refuse(
            "binary-missing. " +
                std::string(pulp::tools::validation::catalog_data()["missing"].getString()),
            "unknown");

    pulp::platform::ProcessOptions options;
    options.timeout_ms = 10000;
    options.max_output_bytes = 4096;
    const auto probe = pulp::platform::ChildProcess::run(cli.string(), {"version"}, options);
    if (probe.timed_out)
        return refuse("probe-timeout", "unknown");
    const auto line =
        std::string_view(probe.stdout_output).substr(0, probe.stdout_output.find('\n'));
    constexpr std::string_view prefix = "Pulp SDK version: ";
    if (probe.exit_code != 0 || probe.output_limit_exceeded || probe.was_cancelled ||
        !line.starts_with(prefix))
        return refuse("version-unknown", "unknown");
    auto number = line.substr(prefix.size());
    if (number.ends_with('\r') && line.size() < probe.stdout_output.size())
        number.remove_suffix(1);
    if (!release_number(number))
        return refuse("version-unknown", "unknown");
    const std::string found(number);
    if (found == version && (selected_build.empty() || selected_build == server_build))
        return std::nullopt;
    if (selected_build.empty())
        return refuse("version-mismatch", found);

    identity = R"({"launcher":)" + json_string(server.string()) + R"(,"launcher_version":)" +
               json_string(version) + R"(,"companion":)" + json_string(cli.string()) +
               R"(,"companion_version":)" + json_string(found) + R"(,"selection":"checkout"})";
    return std::nullopt;
}

// Only the caller can supply the release selection. Do not merge a second
// identity into an engine-controlled JSON object.
bool add_audio_release(std::string& report, const std::string& identity) {
    try {
        const auto parsed = choc::json::parse(report);
        if (!parsed.isObject() || parsed.hasObjectMember("release_pair"))
            return false;
    } catch (const std::exception&) {
        return false;
    }
    if (identity.empty())
        return true;
    const auto start = report.find_first_not_of(" \r\n\t");
    if (start == std::string::npos || report[start] != '{')
        return false;
    const auto first = report.find_first_not_of(" \r\n\t", start + 1);
    report.insert(start + 1, R"("release_pair":)" + identity +
                                 (first != std::string::npos && report[first] == '}' ? "" : ","));
    return true;
}

// A measured failure still has evidence. Only a refusal lacks a reading.
// Doctor may report separate checks without a top-level verdict.
bool matches_validation_exit(const choc::value::ValueView& report, int code, bool comparison) {
    if (!report.isObject() || report.hasObjectMember("release_pair") ||
        !report["exit_code"].isInt() || report["exit_code"].get<std::int64_t>() != code ||
        !report["available"].isBool() || report["available"].getBool() != (code != 2) ||
        !report["reason"].isString() || (code == 2 && report["reason"].getString().empty()))
        return false;
    if (!report.hasObjectMember("passed"))
        return !comparison || code == 2;
    return report["passed"].isBool() && report["passed"].getBool() == (code == 0);
}

// Pass argv directly so filenames and diagnostics never change the JSON stream.
std::string run_audio_validation(const std::vector<std::string>& arguments) {
    const auto engine = select_audio_engine();
    const auto& cli = engine.path;
    std::string identity;
    if (auto error = check_audio_release(engine, identity))
        return validation_refusal(*error);
    pulp::platform::ProcessOptions options;
    options.timeout_ms = 120000;
    options.max_output_bytes = 4 << 20;
    const auto run = pulp::platform::ChildProcess::run(cli.string(), arguments, options);
    if (!run.timed_out && !run.output_limit_exceeded && !run.was_cancelled && run.exit_code >= 0 &&
        run.exit_code <= 2) {
        try {
            const auto report = choc::json::parse(run.stdout_output);
            const bool comparison = arguments.size() > 2 && arguments[2] == "compare";
            if (matches_validation_exit(report, run.exit_code, comparison)) {
                auto body = choc::json::toString(report, false);
                if (!add_audio_release(body, identity))
                    return validation_refusal(
                        "companion-report-unavailable. Invalid release_pair.");
                return json_tool_payload(body, run.exit_code != 0);
            }
        } catch (const std::exception&) {
            // A missing or stale CLI may emit plain help instead of a measurement.
        }
        return validation_refusal(
            "companion-report-unavailable. Check the selected engine and its validation output.");
    }
    CommandFailure error;
    error.code = run.timed_out               ? "cli-timeout"
                 : run.output_limit_exceeded ? "cli-output-limit"
                                             : "invalid-cli-output";
    error.message = "No matching audio validation report. Check the CLI version and arguments";
    error.binary = cli;
    error.exit_code = run.exit_code;
    error.stderr_text = run.stderr_output;
    return command_error_result(error);
}

bool audio_number(const choc::value::ValueView& v) {
    return (v.isFloat() || v.isInt()) && std::isfinite(v.get<double>());
}

std::string validate_latency(const choc::value::Value& params, const std::string& file) {
    const auto ref = params["reference"];
    if (!ref.isString() || ref.getString().empty() || ref.getString().front() == '-' ||
        ref.getString().find('\0') != std::string_view::npos)
        return validation_refusal("Use reference for the dry file path");
    std::vector<std::string> args{
        "audio",     "validate", "doctor",      file,
        "--latency", "--json",   "--reference", std::string(ref.getString())};
    std::string error;
    params.getView().visitObjectMembers([&](std::string_view key,
                                            const choc::value::ValueView& value) {
        if (key == "operation" || key == "file" || key == "reference")
            return;
        if (key == "latency_policy") {
            if (!value.isString() ||
                (value.getString() != "delayed-null" && value.getString() != "marker")) {
                error = "Choose latency_policy delayed-null or marker";
                return;
            }
            args.emplace_back("--latency-policy");
            args.emplace_back(value.getString());
            return;
        }
        if (key != "reported_samples" && key != "latency_tolerance" && key != "latency_expect" &&
            key != "latency_marker" && key != "latency_intrinsic" && key != "latency_max_delay") {
            error = "Unexpected latency option: " + std::string(key);
            return;
        }
        if (!value.isInt() || value.get<std::int64_t>() < 0 ||
            value.get<std::int64_t>() > std::numeric_limits<int>::max()) {
            error = "Pass a nonnegative integer sample count in " + std::string(key);
            return;
        }
        auto flag = "--" + std::string(key);
        std::replace(flag.begin(), flag.end(), '_', '-');
        args.push_back(std::move(flag));
        args.push_back(choc::json::toString(value, false));
    });
    if (!error.empty())
        return validation_refusal(error);
    return run_audio_validation(args);
}

std::string validate_phase(const choc::value::Value& params, const std::string& file) {
    const auto ref = params["reference"];
    if (!ref.isString() || ref.getString().empty() || ref.getString().front() == '-' ||
        ref.getString().find('\0') != std::string_view::npos)
        return validation_refusal("Use reference for the dry file path");
    const auto frequencies = params["frequencies_hz"];
    if (!frequencies.isArray() || frequencies.size() == 0 || frequencies.size() > 128)
        return validation_refusal("Supply frequencies_hz as an array of 1 to 128 numbers");
    std::string list;
    for (const auto hz : frequencies) {
        if (!audio_number(hz))
            return validation_refusal("Each frequency must be a finite number");
        if (!list.empty())
            list += ',';
        list += choc::json::toString(hz, false);
    }
    std::vector<std::string> args{"audio",
                                  "validate",
                                  "doctor",
                                  file,
                                  "--json",
                                  "--reference",
                                  std::string(ref.getString()),
                                  "--phase",
                                  list};
    std::string error;
    params.getView().visitObjectMembers([&](std::string_view key, const auto& value) {
        if (key == "operation" || key == "file" || key == "reference" || key == "frequencies_hz")
            return;
        if (key != "channel" && key != "group_delay_expect" && key != "group_delay_tolerance") {
            error = "Unknown phase option: " + std::string(key);
            return;
        }
        if (!audio_number(value) || (key == "channel" && !value.isInt())) {
            error = "Expected a numeric value for " + std::string(key) + " and an integer channel";
            return;
        }
        auto flag = "--" + std::string(key);
        std::replace(flag.begin(), flag.end(), '_', '-');
        args.push_back(flag);
        args.push_back(choc::json::toString(value, false));
    });
    if (!error.empty())
        return validation_refusal(error);
    return run_audio_validation(args);
}

std::string validate_aliasing(const choc::value::Value& params, const std::string& file) {
    const auto fundamental = params["fundamental"];
    if (!audio_number(fundamental) || fundamental.get<double>() <= 0.0)
        return validation_refusal("Aliasing requires a finite positive fundamental");

    std::vector<std::string> args{
        "audio",  "validate",   "doctor",        file,
        "--json", "--aliasing", "--fundamental", choc::json::toString(fundamental, false)};
    std::string error;
    params.getView().visitObjectMembers([&](std::string_view key, const auto& value) {
        if (key == "operation" || key == "file" || key == "fundamental")
            return;
        if (key == "harmonics") {
            if (!value.isInt() || value.template get<int>() < 1 || value.template get<int>() > 1024)
                error = "harmonics must be an integer from 1 to 1024";
        } else if (key == "max_alias_hz") {
            if (!audio_number(value) || value.template get<double>() <= 0.0)
                error = "max_alias_hz must be a finite positive frequency";
        } else if (key == "max_alias_db") {
            if (!audio_number(value))
                error = "max_alias_db must be a finite dBc threshold";
        } else if (key == "channel" || key == "offset" || key == "length") {
            if (!value.isInt() || value.template get<int>() < 0)
                error = std::string(key) + " must be a nonnegative integer";
        } else {
            error = "Unknown aliasing option: " + std::string(key);
        }
        if (!error.empty())
            return;
        auto flag = "--" + std::string(key);
        std::replace(flag.begin(), flag.end(), '_', '-');
        args.push_back(flag);
        args.push_back(choc::json::toString(value, false));
    });
    if (!error.empty())
        return validation_refusal(error);
    return run_audio_validation(args);
}

std::string validate_sidebands(const choc::value::Value& params, const std::string& file) {
    const auto carrier = params["carrier"];
    const auto modulation = params["modulation"];
    if (!audio_number(carrier) || carrier.get<double>() <= 0.0)
        return validation_refusal("Sidebands require a finite positive carrier");
    if (!audio_number(modulation) || modulation.get<double>() < 0.0)
        return validation_refusal("Sidebands require a finite nonnegative modulation");

    std::vector<std::string> args{"audio",        "validate",
                                  "doctor",       file,
                                  "--json",       "--sidebands",
                                  "--carrier",    choc::json::toString(carrier, false),
                                  "--modulation", choc::json::toString(modulation, false)};
    std::string error;
    params.getView().visitObjectMembers([&](std::string_view key, const auto& value) {
        if (key == "operation" || key == "file" || key == "carrier" || key == "modulation")
            return;
        if (key == "max_order") {
            if (!value.isInt() || value.template get<int>() < 0 || value.template get<int>() > 256)
                error = "max_order must be an integer from 0 to 256";
        } else if (key == "fft_length") {
            if (!value.isInt() || value.template get<int>() < 16 ||
                value.template get<int>() > (1 << 20) ||
                (value.template get<int>() & (value.template get<int>() - 1)) != 0)
                error = "fft_length must be a power of two from 16 through 1048576";
        } else if (key == "max_residual_db") {
            if (!audio_number(value))
                error = "max_residual_db must be a finite dBc threshold";
        } else if (key == "channel" || key == "offset") {
            if (!value.isInt() || value.template get<int>() < 0)
                error = std::string(key) + " must be a nonnegative integer";
        } else {
            error = "Unknown sidebands option: " + std::string(key);
        }
        if (!error.empty())
            return;
        auto flag = "--" + std::string(key);
        std::replace(flag.begin(), flag.end(), '_', '-');
        args.push_back(flag);
        args.push_back(choc::json::toString(value, false));
    });
    if (!error.empty())
        return validation_refusal(error);
    return run_audio_validation(args);
}

std::string validate_loudness(const choc::value::Value& params, const std::string& file) {
    std::vector<std::string> args{"audio", "validate", "doctor", file, "--loudness", "--json"};
    std::string error;
    params.getView().visitObjectMembers([&](std::string_view key, const auto& value) {
        if (key == "operation" || key == "file")
            return;
        if (key != "integrated_lufs_min" && key != "integrated_lufs_max" && key != "lra_max" &&
            key != "true_peak_max") {
            error = "Unknown loudness option: " + std::string(key);
            return;
        }
        if (!audio_number(value)) {
            error = "Expected a finite numeric value for " + std::string(key);
            return;
        }
        auto flag = "--" + std::string(key);
        std::replace(flag.begin(), flag.end(), '_', '-');
        args.push_back(std::move(flag));
        args.push_back(choc::json::toString(value, false));
    });
    if (!error.empty())
        return validation_refusal(error);
    return run_audio_validation(args);
}

std::string validate_compare(const choc::value::Value& params, const std::string& file) {
    const auto ref = params["reference"];
    if (!ref.isString() || ref.getString().empty() || ref.getString().front() == '-' ||
        ref.getString().find('\0') != std::string_view::npos)
        return validation_refusal("Compare requires reference as the baseline WAV path");

    std::string mode = "null";
    if (params.hasObjectMember("mode")) {
        const auto value = params["mode"];
        if (!value.isString() || (value.getString() != "null" && value.getString() != "spectral"))
            return validation_refusal("mode must be null or spectral");
        mode = std::string(value.getString());
    }
    std::string error;
    params.getView().visitObjectMembers([&](std::string_view key, const auto&) {
        if (key == "operation" || key == "file" || key == "reference" || key == "mode" ||
            key == "tolerance")
            return;
        error = "Unknown compare option: " + std::string(key);
    });
    if (!error.empty())
        return validation_refusal(error);

    std::vector<std::string> args{"audio", "validate", "compare", std::string(ref.getString()),
                                  file,    "--mode",   mode,      "--json"};
    if (params.hasObjectMember("tolerance")) {
        const auto value = params["tolerance"];
        if (!audio_number(value))
            return validation_refusal("tolerance must be a finite dBFS number");
        args.push_back("--tolerance");
        args.push_back(choc::json::toString(value, false));
    }
    return run_audio_validation(args);
}

} // namespace

std::string handle_audio_validate(const std::string& params_json) {
    choc::value::Value params;
    try {
        params = choc::json::parse(params_json);
    } catch (const std::exception&) {
        return validation_refusal("Pass an object with operation and file");
    }
    if (!params.isObject() || !params["operation"].isString())
        return validation_refusal("Pass operation and file as strings");
    if (params["operation"].getString() == "list") {
        if (params.size() != 1)
            return validation_refusal("For discovery pass only operation=list");
        return json_tool_payload(
            pulp::tools::validation::catalog(audio_engine_ready(select_audio_engine().path), true));
    }
    if (!params["file"].isString())
        return validation_refusal("Pass operation and file as strings");
    const std::string file(params["file"].getString());
    if (file.empty() || file.front() == '-' || file.find('\0') != std::string::npos)
        return validation_refusal("Pass the captured file path in file");
    const auto operation = params["operation"].getString();
    if (operation == "latency")
        return validate_latency(params, file);
    if (operation == "phase")
        return validate_phase(params, file);
    if (operation == "aliasing")
        return validate_aliasing(params, file);
    if (operation == "sidebands")
        return validate_sidebands(params, file);
    if (operation == "loudness")
        return validate_loudness(params, file);
    if (operation == "compare")
        return validate_compare(params, file);
    return validation_refusal(
        "Unsupported operation. Call operation=list to see available analyzers and next steps");
}

std::string handle_audio_render(const std::string& params_json) {

    auto plugin = extract_string(params_json, "plugin");
    if (plugin.empty()) {
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: plugin is required (path to a "
               "plugin bundle)\"}]}";
    }
    if (plugin.front() == '-') {
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: plugin must be a bundle path, "
               "not an option\"}]}";
    }

    auto out = extract_string(params_json, "out");
    if (!out.empty() && out.front() == '-') {
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: out must be a file path, not an "
               "option\"}]}";
    }

    auto has = [&](const char* key) {
        auto raw = extract_raw(params_json, key);
        return !raw.empty() && raw != "null";
    };
    auto arg_error = [](const std::string& msg) {
        return "{\"isError\":true,\"content\":[{\"type\":\"text\",\"text\":" + json_string(msg) +
               "}]}";
    };

    // ── Validate every argument BEFORE creating any temp dir, so an early
    //    rejection can't leak one. The command flags are accumulated here. ──
    std::string flags;

    // Exactly one duration source (mirrors the CLI's mutually-exclusive contract).
    const bool has_ms = has("duration_ms");
    const bool has_frames = has("duration_frames");
    if (has_ms == has_frames) {
        return arg_error("Error: pass exactly one of duration_ms / duration_frames");
    }
    if (has_ms) {
        int ms = extract_int(params_json, "duration_ms", -1);
        if (ms <= 0)
            return arg_error("Error: duration_ms must be a positive integer");
        flags += " --duration-ms " + std::to_string(ms);
    } else {
        int fr = extract_int(params_json, "duration_frames", -1);
        if (fr <= 0)
            return arg_error("Error: duration_frames must be a positive integer");
        flags += " --duration-frames " + std::to_string(fr);
    }

    auto add_str = [&](const char* key, const char* flag) {
        auto v = extract_string(params_json, key);
        if (!v.empty())
            flags += std::string(" ") + flag + " " + shell_quote(v);
    };
    add_str("format", "--format");
    add_str("id", "--id");
    add_str("input", "--input");
    add_str("input_signal", "--input-signal");
    add_str("initial_param", "--initial-param");
    add_str("wav_format", "--wav-format");
    add_str("param", "--param"); // a single id=value[@frame]; multiple → use the CLI
    add_str("midi", "--midi");   // a single note:n,vel,on[,off]; multiple → use the CLI

    auto add_int = [&](const char* key, const char* flag, int min_value) -> std::string {
        if (has(key)) {
            int v = extract_int(params_json, key, min_value - 1);
            if (v < min_value)
                return std::string("Error: ") + key +
                       " must be an integer >= " + std::to_string(min_value);
            flags += std::string(" ") + flag + " " + std::to_string(v);
        }
        return {};
    };
    for (auto err :
         {add_int("block", "--block", 1), add_int("in_channels", "--in-channels", 0),
          add_int("out_channels", "--out-channels", 1), add_int("warmup_ms", "--warmup-ms", 0),
          add_int("settle_ms", "--settle-ms", 0), add_int("timeout_ms", "--timeout-ms", 1),
          add_int("tail_ms", "--tail-ms", 0)}) {
        if (!err.empty())
            return arg_error(err);
    }
    if (has("sample_rate")) {
        double sr = extract_double(params_json, "sample_rate", -1.0);
        if (sr <= 0.0)
            return arg_error("Error: sample_rate must be positive");
        flags += " --sample-rate " + std::to_string(sr);
    }

    // ── All args valid. Now make a private temp dir (for the metrics manifest,
    //    and the WAV when `out` is omitted); it is cleaned on every exit below. ──
    std::string temp_error;
    auto temp = make_private_probe_json_temp(temp_error);
    if (temp.json_path.empty()) {
        return arg_error("Error: " + temp_error);
    }
    const ProbeJsonTempGuard temp_guard(temp.directory);
    const fs::path temp_dir = temp.directory;
    if (out.empty())
        out = (temp_dir / "render.wav").string();
    const auto manifest_path = (temp_dir / "metrics.json").string();

    // Latency proof: opt-in. `latency: true` asks the render to prove that the
    // plugin's reported latency matches the delay actually in its output.
    const bool want_latency = has("latency") && extract_bool(params_json, "latency", false);
    const auto latency_path = (temp_dir / "latency.json").string();

    const auto engine = select_audio_engine();
    const auto& cli = engine.path;
    std::string cmd = shell_quote(cli.string()) + " audio render";
    cmd += " --plugin " + shell_quote(plugin);
    cmd += " --out " + shell_quote(out);
    cmd += " --manifest " + shell_quote(manifest_path);
    if (want_latency) {
        cmd += " --latency-report " + shell_quote(latency_path);
        add_str("latency_policy", "--latency-policy");
        if (has("latency_tolerance")) {
            const int tol = extract_int(params_json, "latency_tolerance", -1);
            if (tol < 0)
                return arg_error("Error: latency_tolerance must be an integer >= 0");
            cmd += " --latency-tolerance " + std::to_string(tol);
        }
        if (has("latency_intrinsic")) {
            const int intrinsic = extract_int(params_json, "latency_intrinsic", -1);
            if (intrinsic < 0)
                return arg_error("Error: latency_intrinsic must be an integer >= 0");
            cmd += " --latency-intrinsic " + std::to_string(intrinsic);
        }
        if (has("latency_expect")) {
            const int expect = extract_int(params_json, "latency_expect", -1);
            if (expect < 0)
                return arg_error("Error: latency_expect must be an integer >= 0");
            cmd += " --latency-expect " + std::to_string(expect);
        }
    }
    cmd += flags;
    // Read the manifest from a FILE (like audio scope) so stderr — plugin load /
    // prepare / write failures, objc warnings — can be captured via 2>&1 and
    // surfaced on failure instead of corrupting the JSON or vanishing.
    cmd += " 2>&1";

    // Keep the EXIT STATUS. Merging stderr into stdout above means the status is
    // the only signal left that the render failed, and a latency proof fails by
    // exiting nonzero while still writing a perfectly well-formed report. Reading
    // only the artifact would report a DISPROVEN latency to the agent as a
    // success — the exact conflation this proof exists to prevent.
    std::string identity;
    if (auto error = check_audio_release(engine, identity))
        return validation_refusal(*error);
    const auto run = exec_with_status(cmd);
    const auto& output = run.output;

    auto manifest_json = read_text_file(manifest_path);
    auto latency_json = want_latency ? read_text_file(latency_path) : std::string{};
    std::error_code ec;
    fs::remove_all(temp_dir, ec);

    // Invalid stimuli stop before a manifest exists. Preserve CLI status 2
    // and the diagnostic in the same typed error as other audio probes.
    if (manifest_json.empty())
        return missing_artifact_result(run, "pulp audio render", "did not write a metrics manifest",
                                       cli);

    std::string normalized_json;
    std::string parse_error;
    if (!normalize_structured_json(manifest_json, normalized_json, parse_error)) {
        std::string message = "Error: " + parse_error + "\n" + manifest_json;
        if (!output.empty())
            message += "\n" + output;
        return arg_error(message);
    }

    if (!add_audio_release(normalized_json, identity))
        return validation_refusal("companion-report-unavailable. Invalid release_pair.");
    if (want_latency) {
        if (latency_json.empty())
            return missing_artifact_result(run, "pulp audio render",
                                           "did not write a latency report", cli);
        // A failed proof is an ERROR result, not a payload the caller has to
        // remember to inspect. The evidence goes with it so the reason is right
        // there: which delay was measured, which was reported, or why neither.
        if (!add_audio_release(latency_json, identity))
            return validation_refusal("companion-report-unavailable. Invalid release_pair.");
        return json_tool_payload(latency_json, run.failed());
    }

    if (auto failure = classify_command_run(run, "pulp audio render", cli)) {
        failure->output += "\n" + normalized_json;
        return command_error_result(*failure);
    }
    return json_tool_payload(normalized_json);
}

std::string handle_audio_compare(const std::string& params_json) {
    auto arg_error = [](const std::string& msg) {
        return "{\"content\":[{\"type\":\"text\",\"text\":" + json_string(msg) + "}]}";
    };

    auto root = find_project_root();
    if (root.empty())
        return arg_error("Error: not in a Pulp project. Run pulp_audio_compare from a source "
                         "checkout or use pulp audio compare --help");

    auto reference = extract_string(params_json, "reference");
    auto candidate = extract_string(params_json, "candidate");
    if (reference.empty() || candidate.empty()) {
        return arg_error("Error: reference and candidate are required (paths to WAV files)");
    }
    if (reference.front() == '-' || candidate.front() == '-') {
        return arg_error("Error: reference and candidate must be WAV paths, not options");
    }

    std::string flags;
    auto profile = extract_string(params_json, "profile");
    if (!profile.empty()) {
        // Passthrough: the valid profile SET lives in the Python `_AXES` registry (surfaced as the
        // CLI's argparse `choices`), which is the single source of truth and grows as axes are
        // added — so this mirror is not re-edited per new axis. Guard only that it is not an
        // option-looking string; an unknown profile is rejected downstream by the delegated CLI.
        if (profile.front() == '-')
            return arg_error("Error: profile must be an axis name, not an option");
        flags += " --profile " + shell_quote(profile);
    }
    auto role = extract_string(params_json, "reference_role");
    if (!role.empty()) {
        if (role != "peer" && role != "golden")
            return arg_error("Error: reference_role must be peer or golden");
        flags += " --reference-role " + shell_quote(role);
    }
    auto align = extract_string(params_json, "align");
    if (!align.empty()) {
        // Validate the MODE prefix here for a fast, helpful error; the full `mode[:param]` grammar
        // (e.g. varispeed:1.5) is owned + re-validated by the Python alignment.parse layer.
        auto mode = align.substr(0, align.find(':'));
        if (mode != "none" && mode != "latency" && mode != "varispeed" && mode != "stretch" &&
            mode != "pitch" && mode != "ratio")
            return arg_error("Error: align must be none, latency, varispeed:<ratio>, "
                             "stretch:<ratio>, pitch:<semitones>, or ratio:auto");
        flags += " --align " + shell_quote(align);
    }
    if (auto raw = extract_raw(params_json, "threshold"); !raw.empty() && raw != "null") {
        double t = extract_double(params_json, "threshold", -1.0);
        // Passthrough: the VALID range is per-axis and lives in the Python registry (a
        // dimensionless fraction in (0,1) for tonal-balance, a dB magnitude for added-hf), which
        // is the single source of truth and rejects an out-of-range value itself. Guarding only
        // the universal invariant here — a threshold is a finite positive magnitude
        // (abs(delta) >= threshold) — so a valid dB threshold like 3.0 is no longer rejected by a
        // hardcoded (0,1) fraction bound that only fits one axis.
        if (!(std::isfinite(t) && t > 0.0))
            return arg_error("Error: threshold must be a finite positive number");
        // Shortest round-trippable form — std::to_string fixes 6 decimals and would
        // silently floor a small threshold (e.g. 1e-4 → "0.000100", 1e-7 → "0.000000").
        const auto formatted = format_double_arg(t);
        if (!formatted)
            return arg_error("Error: threshold could not be formatted");
        flags += " --threshold " + shell_quote(*formatted);
    }

    // Always capture the structured report to a temp file and return it — the MCP
    // caller wants the typed evidence envelope, not the human summary line.
    std::string temp_error;
    auto temp = make_private_probe_json_temp(temp_error);
    if (temp.json_path.empty()) {
        return arg_error("Error: " + temp_error);
    }
    const ProbeJsonTempGuard temp_guard(temp.directory);
    const fs::path temp_dir = temp.directory;
    const auto report_path = (temp_dir / "compare.json").string();

    std::string cmd = shell_quote(source_build_cli_path(root).string()) + " audio compare";
    cmd += " " + shell_quote(reference) + " " + shell_quote(candidate);
    cmd += flags;
    cmd += " --json " + shell_quote(report_path);
    cmd += " 2>&1"; // capture the install hint / tool stderr so failures surface as text
    if (auto missing = missing_binary_result(source_build_cli_path(root), "pulp CLI"))
        return *missing;
    const auto run = exec_with_status(cmd);
    const auto& output = run.output;

    auto report_json = read_text_file(report_path);
    std::error_code ec;
    fs::remove_all(temp_dir, ec);

    if (report_json.empty()) {
        // No report written: the opt-in tool is absent or could not run. The
        // captured output (e.g. "Audio Quality Lab is not installed") rides along.
        return missing_artifact_result(
            run, "pulp audio compare",
            "produced no report (is the Audio Quality Lab tool installed? `pulp tool install "
            "audio-quality-lab`)",
            source_build_cli_path(root));
    }

    std::string normalized_json;
    std::string parse_error;
    if (!normalize_structured_json(report_json, normalized_json, parse_error)) {
        std::string message = "Error: " + parse_error + "\n" + report_json;
        if (!output.empty())
            message += "\n" + output;
        return arg_error(message);
    }
    return json_tool_payload(normalized_json);
}

} // namespace pulp_mcp

// ── Display-only image verbs ───────────────────────────────────────────────
// `pulp audio spectrogram` / `pulp audio waveform` wrappers. Both shell to the
// CLI and return the PNG path plus the parsed pulp.audio.image.v1 sidecar. A
// nonzero CLI exit is an MCP error carrying the CLI's own message: an image
// that was not written is not a result.

namespace pulp_mcp {

namespace {

std::string handle_audio_image(const std::string& params_json, const std::string& verb) {
    auto root = find_project_root();
    if (root.empty()) {
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Error: not in a Pulp project\"}]}";
    }
    auto arg_error = [](const std::string& msg) {
        return "{\"content\":[{\"type\":\"text\",\"text\":" + json_string(msg) + "}]}";
    };
    auto present = [&](const char* key) {
        const auto raw = extract_raw(params_json, key);
        return !raw.empty() && raw != "null";
    };

    const auto file = extract_string(params_json, "file");
    if (file.empty() || file.front() == '-')
        return arg_error("Error: file is required and must be an audio file path");
    const auto png_path = extract_string(params_json, "png_path");
    if (png_path.empty() || png_path.front() == '-')
        return arg_error("Error: png_path is required and must be an output path");
    const auto json_path = extract_string(params_json, "json_path");
    if (!json_path.empty() && json_path.front() == '-')
        return arg_error("Error: json_path must be an output path, not an option");

    std::string cmd = shell_quote(source_build_cli_path(root).string()) + " audio " + verb + " " +
                      shell_quote(file) + " --png " + shell_quote(png_path);
    if (!json_path.empty())
        cmd += " --json " + shell_quote(json_path);

    // One table drives validation and forwarding: which flag a key maps to,
    // how its value is typed, and which verb may use it. Adding an option is
    // one row, not a fourth copy of the "spectrogram-only" check.
    enum class Kind { non_negative_int, positive_int, non_negative_seconds, positive_db, name };
    struct Option {
        const char* key;
        const char* flag;
        Kind kind;
        bool spectrogram_only;
    };
    static constexpr Option kOptions[] = {
        {"channel", "--channel", Kind::non_negative_int, false},
        {"width", "--width", Kind::positive_int, false},
        {"height", "--height", Kind::positive_int, false},
        {"start", "--start", Kind::non_negative_seconds, false},
        {"end", "--end", Kind::non_negative_seconds, false},
        {"fft", "--fft", Kind::positive_int, true},
        {"hop", "--hop", Kind::positive_int, true},
        {"db_range", "--db-range", Kind::positive_db, true},
        {"window", "--window", Kind::name, true},
        {"scale", "--scale", Kind::name, true},
    };
    for (const Option& option : kOptions) {
        const bool is_name = option.kind == Kind::name;
        const auto name_value = is_name ? extract_string(params_json, option.key) : std::string();
        if (is_name ? name_value.empty() : !present(option.key))
            continue;
        if (option.spectrogram_only && verb != "spectrogram")
            return arg_error(std::string("Error: ") + option.key +
                             " applies only to pulp_audio_spectrogram");
        switch (option.kind) {
        case Kind::non_negative_int:
        case Kind::positive_int: {
            const int value = extract_int(params_json, option.key, -1);
            const bool positive = option.kind == Kind::positive_int;
            if (value < 0 || (positive && value == 0))
                return arg_error(std::string("Error: ") + option.key + " must be a " +
                                 (positive ? "positive" : "non-negative") + " integer");
            cmd += std::string(" ") + option.flag + " " + std::to_string(value);
            break;
        }
        case Kind::non_negative_seconds:
        case Kind::positive_db: {
            const double value = extract_double(params_json, option.key, -1.0);
            const bool positive = option.kind == Kind::positive_db;
            if (!(positive ? value > 0.0 : value >= 0.0))
                return arg_error(
                    std::string("Error: ") + option.key + " must be a " +
                    (positive ? "positive number of dB" : "non-negative number of seconds"));
            const auto formatted = format_double_arg(value);
            if (!formatted)
                return arg_error(std::string("Error: ") + option.key + " could not be formatted");
            cmd += std::string(" ") + option.flag + " " + *formatted;
            break;
        }
        case Kind::name:
            if (name_value.front() == '-')
                return arg_error(std::string("Error: ") + option.key +
                                 " must be a name, not an option");
            cmd += std::string(" ") + option.flag + " " + shell_quote(name_value);
            break;
        }
    }
    if (extract_bool(params_json, "absolute_paths", false))
        cmd += " --absolute-paths";
    cmd += " 2>&1";

    if (auto missing = missing_binary_result(source_build_cli_path(root), "pulp CLI"))
        return *missing;
    auto result = exec_with_status(cmd);
    if (result.failed()) {
        std::string message =
            "Error: pulp audio " + verb + " exited " + std::to_string(result.status);
        if (!result.output.empty())
            message += "\n" + result.output;
        return arg_error(message);
    }

    const std::string sidecar_path = json_path.empty() ? png_path + ".json" : json_path;
    const auto sidecar = read_text_file(sidecar_path);
    if (sidecar.empty())
        return arg_error("Error: pulp audio " + verb + " did not write the sidecar " +
                         sidecar_path + (result.output.empty() ? "" : "\n" + result.output));
    std::string normalized;
    std::string parse_error;
    if (!normalize_structured_json(sidecar, normalized, parse_error))
        return arg_error("Error: " + parse_error + "\n" + sidecar);

    std::string payload = "{\"png_path\":" + json_string(png_path) +
                          ",\"sidecar_path\":" + json_string(sidecar_path) +
                          ",\"sidecar\":" + normalized + "}";
    return json_tool_payload(payload);
}

} // namespace

std::string handle_audio_spectrogram(const std::string& params_json) {
    return handle_audio_image(params_json, "spectrogram");
}

std::string handle_audio_waveform(const std::string& params_json) {
    return handle_audio_image(params_json, "waveform");
}

} // namespace pulp_mcp
