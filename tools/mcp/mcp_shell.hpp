// mcp_shell.hpp — shell-execution + project-root helpers for pulp-mcp.
//
// Both the tool handlers (mcp_tools.cpp) and the protocol dispatcher
// (pulp_mcp.cpp) shell out to the `pulp` CLI and need to locate the
// enclosing project root, so these helpers live in a shared header
// rather than being duplicated.

#pragma once

#include <array>
#include <charconv>
#include <cstdlib>
#include <cstdio>
#include <optional>
#include <filesystem>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace pulp_mcp {

#if defined(_WIN32)
#define PULP_MCP_POPEN _popen
#define PULP_MCP_PCLOSE _pclose
#else
#define PULP_MCP_POPEN popen
#define PULP_MCP_PCLOSE pclose
#endif

/// A command's stdout AND its exit status.
struct ExecResult {
    int status = 0;      ///< Exit code. 0 is success; -1 means it never ran.
    std::string output;  ///< Captured stdout.
    bool failed() const { return status != 0; }
};

/// Run `cmd`, capturing stdout and preserving the exit status.
///
/// Use this — not `exec()` — whenever the exit code carries meaning. A command
/// can fail and still print a perfectly well-formed report to stdout: that is
/// exactly what a validation gate or a latency proof does when it DISPROVES
/// something. `exec()` throws the status away whenever there is any output, so
/// routing such a command through it reports the failure to the caller as a
/// success. An agent reading that result would conclude the plugin passed.
inline ExecResult exec_with_status(const std::string& cmd) {
    ExecResult result;
#if defined(_WIN32)
    // _popen runs `cmd.exe /c <cmd>`. When the command line starts with a quote
    // and holds more than two quotes (a quoted executable followed by a quoted
    // argument), cmd strips the first and the last quote and runs the
    // remainder, which is no longer a command. One extra outer pair is what
    // `cmd /?` prescribes; cmd removes exactly that pair.
    const std::string wrapped = "\"" + cmd + "\"";
    FILE* pipe = PULP_MCP_POPEN(wrapped.c_str(), "r");
#else
    FILE* pipe = PULP_MCP_POPEN(cmd.c_str(), "r");
#endif
    if (!pipe) {
        result.status = -1;
        result.output = "Error: failed to run command";
        return result;
    }
    char buffer[256];
    while (fgets(buffer, sizeof(buffer), pipe))
        result.output += buffer;

    const int raw = PULP_MCP_PCLOSE(pipe);
#if defined(_WIN32)
    result.status = raw;
#else
    // pclose() hands back a wait status, not an exit code. A command killed by
    // a signal never "exited", so report it as a generic failure rather than
    // decoding a WEXITSTATUS that is not there.
    result.status = WIFEXITED(raw) ? WEXITSTATUS(raw) : (raw == 0 ? 0 : -1);
#endif
    return result;
}

// Run `cmd` via popen and capture stdout. On a non-zero exit with no
// captured output, returns a "Command failed with status N" string so
// the caller always has something to surface.
//
// Discards the exit status when the command produced output. Prefer
// exec_with_status() when a failure must stay a failure.
inline std::string exec(const std::string& cmd) {
    auto result = exec_with_status(cmd);
    if (result.failed() && result.output.empty())
        result.output = "Command failed with status " + std::to_string(result.status);
    return result.output;
}

/// Shortest round-trippable decimal form of a double for a CLI argument.
/// std::to_string fixes six decimals and silently floors a small value
/// (1e-4 → "0.000100", 1e-7 → "0.000000"); this keeps every digit the CLI
/// needs to parse the same number back. Empty when the value is not finite.
inline std::optional<std::string> format_double_arg(double value) {
    std::array<char, 32> buf{};
    auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), value);
    if (ec != std::errc())
        return std::nullopt;
    return std::string(buf.data(), ptr);
}

inline std::string shell_quote(const std::string& value) {
#if defined(_WIN32)
    std::string out = "\"";
    for (char c : value) {
        if (c == '"') out += "\\\"";
        else out += c;
    }
    out += "\"";
    return out;
#else
    std::string out = "'";
    for (char c : value) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
#endif
}

// Walk up from the current directory to the nearest Pulp source tree
// (a directory with both CMakeLists.txt and core/). Empty path if none.
inline std::filesystem::path find_project_root() {
    auto dir = std::filesystem::current_path();
    while (!dir.empty()) {
        if (std::filesystem::exists(dir / "CMakeLists.txt") &&
            std::filesystem::exists(dir / "core"))
            return dir;
        auto parent = dir.parent_path();
        if (parent == dir) break;
        dir = parent;
    }
    return {};
}

// CI and governed local builds may use a named build directory (for example
// `build-linux`). Keep MCP's source-tree lookup aligned with the build that
// supplied the running server instead of silently falling back to `<root>/build`.
inline std::filesystem::path resolve_build_dir(const std::filesystem::path& root) {
    if (const auto* configured = std::getenv("PULP_BUILD_DIR"); configured && *configured) {
        std::filesystem::path candidate{configured};
        if (candidate.is_relative())
            candidate = root / candidate;
        if (std::filesystem::is_directory(candidate))
            return candidate;
    }
    return root / "build";
}

inline std::filesystem::path resolve_cli_binary(const std::filesystem::path& root) {
    const auto build_dir = resolve_build_dir(root);
    const auto cli_dir = build_dir / "tools" / "cli";
    std::vector<std::filesystem::path> candidates;

    auto add_pulp_binary_candidates = [&](const std::filesystem::path& dir) {
        candidates.push_back(dir / "pulp");
        candidates.push_back(dir / "pulp.exe");
    };
    auto add_delegate_candidates = [&](const std::filesystem::path& dir) {
        candidates.push_back(dir / "pulp");
        candidates.push_back(dir / "pulp.exe");
        candidates.push_back(dir / "pulp-cpp");
        candidates.push_back(dir / "pulp-cpp.exe");
    };

    add_pulp_binary_candidates(build_dir);
    for (const char* config : {"Release", "RelWithDebInfo", "Debug", "MinSizeRel"})
        add_pulp_binary_candidates(build_dir / config);

    add_delegate_candidates(cli_dir);
    for (const char* config : {"Release", "RelWithDebInfo", "Debug", "MinSizeRel"})
        add_delegate_candidates(cli_dir / config);

    for (const auto& candidate : candidates) {
        if (std::filesystem::exists(candidate)) return candidate;
    }
#if defined(_WIN32)
    return build_dir / "pulp.exe";
#else
    return build_dir / "pulp";
#endif
}

/// Resolve the native C++ CLI inside one build directory.
///
/// Supports both single-config and multi-config generators.
inline std::filesystem::path resolve_native_cli_binary(const std::filesystem::path& build_dir) {
    const auto cli_dir = build_dir / "tools" / "cli";
    std::vector<std::filesystem::path> candidates;
    auto add_candidates = [&](const std::filesystem::path& dir) {
        candidates.push_back(dir / "pulp-cpp");
        candidates.push_back(dir / "pulp-cpp.exe");
    };

    add_candidates(cli_dir);
    for (const char* config : {"Release", "RelWithDebInfo", "Debug", "MinSizeRel"})
        add_candidates(cli_dir / config);

    // A file that this user cannot run must not hide a usable one in the same build.
    for (const auto& candidate : candidates) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(candidate, ec))
            continue;
#if !defined(_WIN32)
        if (::access(candidate.c_str(), X_OK) != 0)
            continue;
#endif
        return candidate;
    }
    for (const auto& candidate : candidates) {
        if (std::filesystem::exists(candidate)) return candidate;
    }
#if defined(_WIN32)
    return cli_dir / "pulp-cpp.exe";
#else
    return cli_dir / "pulp-cpp";
#endif
}

/// Resolve the source-built C++ CLI that owns the native `inspect` command.
///
/// The top-level `build/pulp` is the Rust CLI and may delegate unknown verbs
/// through PATH. MCP already knows the source root, so use the native binary
/// directly.
inline std::filesystem::path resolve_inspect_cli_binary(const std::filesystem::path& root) {
    return resolve_native_cli_binary(resolve_build_dir(root));
}

}  // namespace pulp_mcp
