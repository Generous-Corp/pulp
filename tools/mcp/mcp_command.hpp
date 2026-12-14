// mcp_command.hpp -- Typed results for MCP tools that run another program.
//
// A tool that shells to a binary must never hand back an empty or plausible
// result when that binary is absent or fails. These helpers turn the three
// ways a run can go wrong into one error shape, the same `{ok:false,error:{}}`
// evidence the UI and GPU tools return, with `isError:true` set:
//
//   binary-missing    the program is not on disk, or the shell could not find
//                     it (exit 127)
//   command-not-run   the process could not be started, or a signal ended it
//   command-failed    the program ran and exited non-zero
//
// The command's own output stays first in `content`, so a failing test run or
// a validation report remains readable; `structuredContent` carries the code,
// exit status and binary path for a client that branches on them.

#pragma once

#include "mcp_json.hpp"
#include "mcp_shell.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace pulp_mcp {

struct CommandFailure {
    std::string code;
    std::string message;
    std::filesystem::path binary;
    std::optional<int> exit_code;
    std::string output;      ///< stdout, or stdout and stderr merged
    std::string stderr_text; ///< stderr, when it was captured on its own
    std::string hint;        ///< what to do instead, when there is something
    std::string replacement; ///< the command or tool that now does this job
    std::string tracking;    ///< the issue that tracks a missing replacement
};

inline std::string command_error_result(const CommandFailure& failure) {
    std::string error =
        "{\"code\":" + json_string(failure.code) + ",\"message\":" + json_string(failure.message);
    if (!failure.binary.empty())
        error += ",\"binary\":" + json_string(failure.binary.string());
    if (failure.exit_code)
        error += ",\"exit_code\":" + std::to_string(*failure.exit_code);
    if (!failure.hint.empty())
        error += ",\"hint\":" + json_string(failure.hint);
    if (!failure.replacement.empty())
        error += ",\"replacement\":" + json_string(failure.replacement);
    if (!failure.tracking.empty())
        error += ",\"tracking\":" + json_string(failure.tracking);
    if (!failure.output.empty())
        error += ",\"output\":" + json_string(failure.output);
    if (!failure.stderr_text.empty())
        error += ",\"stderr\":" + json_string(failure.stderr_text);
    error += "}";

    std::string text = "Error (" + failure.code + "): " + failure.message;
    if (!failure.hint.empty())
        text += "\n" + failure.hint;
    if (!failure.replacement.empty())
        text += "\nUse instead: " + failure.replacement;
    if (!failure.tracking.empty())
        text += "\nTracked in " + failure.tracking;
    if (!failure.stderr_text.empty())
        text += "\n" + failure.stderr_text;
    if (!failure.output.empty())
        text += "\n" + failure.output;

    return "{\"content\":[{\"type\":\"text\",\"text\":" + json_string(text) +
           "}],\"isError\":true,\"structuredContent\":{\"ok\":false,\"error\":" + error + "}}";
}

/// A typed `capability-unavailable` result: this build cannot do what was
/// asked, and `replacement` (and `tracking`, when the replacement is not
/// there yet) say where the capability lives now.
inline std::string capability_unavailable_result(std::string message, std::string replacement,
                                                 std::string tracking = {}) {
    CommandFailure failure;
    failure.code = "capability-unavailable";
    failure.message = std::move(message);
    failure.replacement = std::move(replacement);
    failure.tracking = std::move(tracking);
    return command_error_result(failure);
}

/// A typed binary-missing result when `binary` is not a regular file.
inline std::optional<std::string> missing_binary_result(const std::filesystem::path& binary,
                                                        std::string_view label,
                                                        std::string_view hint = {}) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(binary, ec))
        return std::nullopt;
    CommandFailure failure;
    failure.code = "binary-missing";
    failure.message = std::string(label) + " was not found at " + binary.string();
    failure.binary = binary;
    failure.hint = std::string(hint);
    return command_error_result(failure);
}

/// Classify a finished shell run. Empty when it succeeded.
inline std::optional<CommandFailure> classify_command_run(const ExecResult& run,
                                                          std::string_view label,
                                                          const std::filesystem::path& binary) {
    if (!run.failed())
        return std::nullopt;
    CommandFailure failure;
    failure.binary = binary;
    failure.output = run.output;
    if (run.status < 0) {
        failure.code = "command-not-run";
        failure.message = std::string(label) + " could not be started or was killed";
    } else if (run.status == 127) {
        failure.code = "binary-missing";
        failure.exit_code = run.status;
        failure.message = std::string(label) + " could not be found by the shell";
    } else {
        failure.code = "command-failed";
        failure.exit_code = run.status;
        failure.message = std::string(label) + " exited with status " + std::to_string(run.status);
    }
    return failure;
}

/// Run `cmd` (whose program is `binary`) and return its output as a text tool
/// result. Stderr should already be merged into `cmd` with `2>&1`.
inline std::string run_text_tool(const std::filesystem::path& binary, const std::string& cmd,
                                 std::string_view label, std::string_view hint = {}) {
    if (auto missing = missing_binary_result(binary, label, hint))
        return *missing;
    const auto run = exec_with_status(cmd);
    if (auto failure = classify_command_run(run, label, binary))
        return command_error_result(*failure);
    return "{\"content\":[{\"type\":\"text\",\"text\":" + json_string(run.output) + "}]}";
}

/// As run_text_tool, for a program found on PATH (ctest, python3, bash).
inline std::string run_path_text_tool(const std::string& cmd, std::string_view label) {
    const auto run = exec_with_status(cmd);
    if (auto failure = classify_command_run(run, label, {}))
        return command_error_result(*failure);
    return "{\"content\":[{\"type\":\"text\",\"text\":" + json_string(run.output) + "}]}";
}

} // namespace pulp_mcp
