#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <numbers>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <cerrno>
#include <csignal>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "mcp_server_test_support.hpp"

#include "mcp_compat.hpp"
#include "mcp_json.hpp"
#include "mcp_server.hpp"
#include "mcp_shell.hpp"
#include "mcp_tools.hpp"
#include "mcp_tools_internal.hpp"
#include "pulp_mcp_version.h"
#if PULP_MCP_ENABLE_TIMELINE_TOOLS
#include "timeline_mcp_tools.h"
#endif

#include <choc/text/choc_JSON.h>
#include <pulp/inspect/agent_request_queue.hpp>
#include <pulp/inspect/capabilities.hpp>
#include <pulp/inspect/protocol.hpp>
#include <pulp_tooling/gpu_health/health_result.hpp>
#include <pulp_tooling/gpu_probe/probe_result.hpp>

#include "support/fixture_root.hpp"
#include "support/wav_fixture_builders.hpp"

namespace {

using namespace mcp_test;
using namespace pulp_mcp;
using namespace pulp_mcp::server;
namespace gp = pulp::tooling::gpu_probe;

gp::ProbeResult gpu_probe_evidence(gp::Verdict verdict, bool negative_control = false,
                                   std::string_view recipe_id = "gpu-compute.magnitude.v1") {
    const auto* recipe = gp::find_recipe(recipe_id);
    if (recipe == nullptr)
        throw std::runtime_error("missing GPU probe recipe");
    gp::ProbeResult result;
    result.gpu_evidence_id = "0123456789abcdef0123456789abcdef";
    result.recipe_id = std::string(recipe->id);
    result.source_digest = std::string(64, 'a');
    result.signature_digest = std::string(64, 'b');
    result.dimensions = recipe->dimensions;
    result.seed = recipe->seed;
    result.clock = std::string(recipe->clock);
    result.input_format = std::string(recipe->input_format);
    result.output_format = std::string(recipe->output_format);
    result.encoding = std::string(recipe->encoding);
    result.tolerance = recipe->tolerance;
    result.adapter_policy = recipe->adapter_policy;
    result.adapter.status = verdict == gp::Verdict::pass ? gp::IdentityStatus::authentic
                                                         : gp::IdentityStatus::unavailable;
    result.adapter.classification =
        verdict == gp::Verdict::pass ? gp::AdapterClass::hardware : gp::AdapterClass::unknown;
    result.adapter.backend = "test-backend";
    result.numeric_sample_count = std::min<std::uint32_t>(16, recipe->bounds.max_numeric_samples);
    result.verdict = verdict;
    for (std::size_t i = 0; i < recipe->semantic_passes.size(); ++i) {
        const auto pass_verdict =
            i + 1 == recipe->semantic_passes.size() ? verdict : gp::Verdict::pass;
        result.passes.push_back({static_cast<std::uint32_t>(i),
                                 std::string(recipe->semantic_passes[i]),
                                 pass_verdict,
                                 pass_verdict == gp::Verdict::pass,
                                 {},
                                 {},
                                 {},
                                 "gpu.probe.test"});
    }
    if (negative_control)
        result.mutation = std::string(recipe->negative_mutation);
    result.artifacts.push_back(
        {"values.json", gp::ArtifactKind::json, "application/json", 16, std::string(64, 'c')});
    std::string error;
    if (!gp::validate(result, &error))
        throw std::runtime_error("invalid test GPU probe evidence: " + error);
    return result;
}

class ScopedStreamRedirect {
  public:
    ScopedStreamRedirect(std::ostream& stream, std::streambuf* replacement)
        : stream_(stream), original_(stream.rdbuf(replacement)) {}

    ~ScopedStreamRedirect() {
        stream_.rdbuf(original_);
    }

    ScopedStreamRedirect(const ScopedStreamRedirect&) = delete;
    ScopedStreamRedirect& operator=(const ScopedStreamRedirect&) = delete;

  private:
    std::ostream& stream_;
    std::streambuf* original_;
};

class ScopedEnvVar {
  public:
    ScopedEnvVar(std::string name, std::string value) : name_(std::move(name)) {
        if (const char* previous = std::getenv(name_.c_str())) {
            had_previous_ = true;
            previous_ = previous;
        }
#if defined(_WIN32)
        _putenv_s(name_.c_str(), value.c_str());
#else
        setenv(name_.c_str(), value.c_str(), 1);
#endif
    }

    ~ScopedEnvVar() {
#if defined(_WIN32)
        if (had_previous_) {
            _putenv_s(name_.c_str(), previous_.c_str());
        } else {
            _putenv_s(name_.c_str(), "");
        }
#else
        if (had_previous_) {
            setenv(name_.c_str(), previous_.c_str(), 1);
        } else {
            unsetenv(name_.c_str());
        }
#endif
    }

    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

  private:
    std::string name_;
    std::string previous_;
    bool had_previous_ = false;
};

class ScopedTraceAnalyzeProcessLimits {
  public:
    explicit ScopedTraceAnalyzeProcessLimits(TraceAnalyzeProcessLimits limits) {
        configure_trace_analyze_process_limits_for_testing(limits);
    }
    ~ScopedTraceAnalyzeProcessLimits() {
        configure_trace_analyze_process_limits_for_testing(std::nullopt);
    }
    ScopedTraceAnalyzeProcessLimits(const ScopedTraceAnalyzeProcessLimits&) = delete;
    ScopedTraceAnalyzeProcessLimits& operator=(const ScopedTraceAnalyzeProcessLimits&) = delete;
};

// Several tests below shell out to `git -C <tempdir> …` on throwaway repos.
// If this binary is launched from a git-invoked context — a hook (pre-push),
// `shipyard`, or any parent `git` process — then GIT_DIR / GIT_WORK_TREE are
// inherited in the environment. A set GIT_DIR *overrides* `git -C <dir>`
// repository discovery, so those commands would silently operate on the
// SOURCE worktree's repo instead of their temp repo: stray "initial" commits,
// throwaway branches, and `core.bare` flips in the shared config. Clearing the
// inherited git environment makes temp-repo git deterministic regardless of
// who launched the test. (The pre-push hook and local_diff_cover.sh scrub the
// same vars; this is the in-process belt-and-suspenders for other runners.)
void clear_inherited_git_env() {
    for (const char* var :
         {"GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_OBJECT_DIRECTORY", "GIT_COMMON_DIR",
          "GIT_PREFIX", "GIT_NAMESPACE", "GIT_QUARANTINE_PATH"}) {
#if defined(_WIN32)
        _putenv_s(var, "");
#else
        ::unsetenv(var);
#endif
    }
}

bool has_repo_markers(const std::filesystem::path& candidate) {
    return std::filesystem::exists(candidate / "CMakeLists.txt") &&
           std::filesystem::exists(candidate / "tools" / "mcp" / "pulp_mcp.cpp");
}

std::filesystem::path normalize_path(const std::filesystem::path& path) {
    std::error_code ec;
    auto normalized = std::filesystem::weakly_canonical(path, ec);
    if (!ec)
        return normalized;
    return std::filesystem::absolute(path);
}

std::filesystem::path find_repo_root() {
    auto root = normalize_path(pulp_test::fixture_root());
    return has_repo_markers(root) ? root : std::filesystem::path{};
}

std::filesystem::path repo_root_path() {
    auto root = find_repo_root();
    REQUIRE_FALSE(root.empty());
    return root;
}

std::string repo_root() {
    return repo_root_path().string();
}

void require_tool_name(const std::string& tools, std::string_view name) {
    const auto compact = "\"name\":\"" + std::string(name) + "\"";
    const auto formatted = "\"name\" : \"" + std::string(name) + "\"";
    INFO("missing tool: " << name);
    REQUIRE(
        (tools.find(compact) != std::string::npos || tools.find(formatted) != std::string::npos));
}

std::filesystem::path make_fake_pulp_cli(const std::filesystem::path& root) {
    const auto cli = root / "build" / "tools" / "cli" / "pulp";
    std::filesystem::create_directories(cli.parent_path());
    std::ofstream script(cli);
#if defined(_WIN32)
    script << "@echo off\r\n"
           << "echo fake-pulp";
#else
    script << "#!/bin/sh\n"
           << "printf 'fake-pulp'\n"
           << "for arg in \"$@\"; do printf ' [%s]' \"$arg\"; done\n";
#endif
    script.close();
    std::filesystem::permissions(cli,
                                 std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
    return cli;
}

std::filesystem::path make_fake_inspector_cli(const std::filesystem::path& root) {
#if defined(_WIN32)
    const auto cli = root / "build" / "tools" / "cli" / "pulp-cpp.exe";
#else
    const auto cli = root / "build" / "tools" / "cli" / "pulp-cpp";
#endif
    std::filesystem::create_directories(cli.parent_path());
    std::ofstream script(cli);
#if defined(_WIN32)
    script << "fake";
#else
    script << "#!/bin/sh\n"
           << "printf 'fake-inspector'\n"
           << "for arg in \"$@\"; do printf ' [%s]' \"$arg\"; done\n";
#endif
    script.close();
    std::filesystem::permissions(cli,
                                 std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
    return cli;
}

std::filesystem::path make_package_workflow_fake_pulp_cli(const std::filesystem::path& root,
                                                          const std::filesystem::path& log_path) {
    const auto cli = root / "build" / "tools" / "cli" / "pulp";
    std::filesystem::create_directories(cli.parent_path());
    std::ofstream script(cli);
#if defined(_WIN32)
    script << "@echo off\r\n"
           << "echo package workflow fake CLI is POSIX-only";
#else
    script << "#!/bin/sh\n"
           << "log=" << shell_quote(log_path.string()) << "\n"
           << "printf '%s\\n' \"$*\" >> \"$log\"\n"
           << "case \"$1 $2\" in\n"
           << "  'kit search') echo "
              "'{\"ok\":true,\"lane\":\"kit\",\"results\":[{\"id\":\"dev.pulp.fixtures.basic-ui-"
              "kit\",\"lane\":\"kit\"}]}' ;;\n"
           << "  'kit inspect') echo "
              "'{\"ok\":true,\"summary\":{\"id\":\"dev.pulp.fixtures.basic-ui-kit\"}}' ;;\n"
           << "  'kit plan') echo "
              "'{\"ok\":true,\"actions\":[{\"kind\":\"lock-entry\"},{\"kind\":\"generated-cmake\"}]"
              "}' ;;\n"
           << "  'kit apply') echo 'OK: Applied kit dev.pulp.fixtures.basic-ui-kit' ;;\n"
           << "  'content validate') echo "
              "'{\"ok\":true,\"content\":{\"id\":\"dev.pulp.fixtures.basic-content-pack\"}}' ;;\n"
           << "  'content preview') echo "
              "'{\"ok\":true,\"requires_restart\":false,\"install_policy\":[{\"kind\":\"presets\","
              "\"policy\":\"manual-rescan\"}]}' ;;\n"
           << "  'content install') echo 'OK: Installed content pack "
              "dev.pulp.fixtures.basic-content-pack' ;;\n"
           << "  'validate --json') echo '{\"ok\":true,\"reports\":[]}' ;;\n"
           << "  *) echo \"fake-pulp $*\" ;;\n"
           << "esac\n";
#endif
    script.close();
    std::filesystem::permissions(cli,
                                 std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
    return cli;
}

std::filesystem::path make_fake_command(const std::filesystem::path& dir, const std::string& name,
                                        const std::string& label) {
    std::filesystem::create_directories(dir);
    const auto command = dir / name;
    std::ofstream script(command);
#if defined(_WIN32)
    script << "@echo off\r\n"
           << "echo " << label;
#else
    script << "#!/bin/sh\n"
           << "printf '" << label << "'\n"
           << "for arg in \"$@\"; do printf ' [%s]' \"$arg\"; done\n";
#endif
    script.close();
    std::filesystem::permissions(command,
                                 std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
    return command;
}

void make_fake_governed_build(const std::filesystem::path& project) {
    const auto governor = project / "tools" / "ci" / "governed-build.sh";
    std::filesystem::create_directories(governor.parent_path());
    std::ofstream script(governor);
    script << "#!/bin/sh\n"
           << "[ \"$1\" = cmake ] && shift\n"
           << "exec cmake \"$@\"\n";
    script.close();
    std::filesystem::permissions(governor,
                                 std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
}

// Pins pulp-mcp's "UI comes from Vellum" answer for one test and restores the
// build's own answer on exit, so a default-mode case behaves the same in a
// Vellum-mode build.
struct UiFromVellumOverride {
    explicit UiFromVellumOverride(bool value) {
        configure_ui_from_vellum_for_testing(value);
    }
    ~UiFromVellumOverride() {
        configure_ui_from_vellum_for_testing(std::nullopt);
    }
    UiFromVellumOverride(const UiFromVellumOverride&) = delete;
    UiFromVellumOverride& operator=(const UiFromVellumOverride&) = delete;
};

} // namespace

TEST_CASE("MCP JSON helpers escape and parse primitive fields", "[mcp][json]") {
    const auto escaped = json_string(std::string("quote \" slash \\ newline\nreturn\rtab\tunit") +
                                     static_cast<char>(0x01) + static_cast<char>(0x1f));
    require_contains(escaped, "\\\"");
    require_contains(escaped, "\\\\");
    require_contains(escaped, "\\n");
    require_contains(escaped, "\\r");
    require_contains(escaped, "\\t");
    require_contains(escaped, "\\u0001");
    require_contains(escaped, "\\u001f");

    const std::string payload = "{"
                                "\"int\":7,\"intWs\":42  ,\"intTab\":42\t,"
                                "\"partialInt\":12junk,\"badInt\":\"abc\","
                                "\"dbl\":1.25,\"dblWs\":2.5  ,\"dblTab\":2.5\t,"
                                "\"partialDbl\":3.14oops,\"badDbl\":\"nope\","
                                "\"yes\":true,\"no\":false,\"maybe\":\"??\",\"nil\":null"
                                "}";

    REQUIRE(extract_int(payload, "int", 3) == 7);
    REQUIRE(extract_int(payload, "intWs", 3) == 42);
    REQUIRE(extract_int(payload, "intTab", 3) == 42);
    REQUIRE(extract_int(payload, "partialInt", 3) == 3);
    REQUIRE(extract_int(payload, "badInt", 3) == 3);
    REQUIRE(extract_int(payload, "missing", 3) == 3);
    REQUIRE(extract_int(payload, "nil", 3) == 3);

    REQUIRE(extract_double(payload, "dbl", 2.0) == 1.25);
    REQUIRE(extract_double(payload, "dblWs", 2.0) == 2.5);
    REQUIRE(extract_double(payload, "dblTab", 2.0) == 2.5);
    REQUIRE(extract_double(payload, "partialDbl", 2.0) == 2.0);
    REQUIRE(extract_double(payload, "badDbl", 2.0) == 2.0);
    REQUIRE(extract_double(payload, "missing", 2.0) == 2.0);
    REQUIRE(extract_double(payload, "nil", 2.0) == 2.0);

    REQUIRE(extract_bool(payload, "yes", false));
    REQUIRE_FALSE(extract_bool(payload, "no", true));
    REQUIRE(extract_bool(payload, "maybe", true));
    REQUIRE_FALSE(extract_bool(payload, "missing", false));
    REQUIRE(extract_bool(payload, "nil", true));
}

TEST_CASE("MCP JSON helpers preserve raw tokens and reject partial scalars", "[mcp][json]") {
    const std::string payload = "{"
                                "\"message\":\"hello \\\"pulp\\\"\","
                                "\"negative\":-12,\"positive\":+7,"
                                "\"floatExp\":6.25e-2,\"badFloat\":6.25e-2x,"
                                "\"truthy\":true,\"falsy\":false,"
                                "\"word\":\"true\",\"array\":[1,2],"
                                "\"spaced\":  5 \n,"
                                "\"tabbed\":\t9\t"
                                "}";

    REQUIRE(extract_string(payload, "message") == R"(hello \"pulp\")");
    REQUIRE(extract_string(payload, "negative").empty());
    REQUIRE(extract_raw(payload, "message") == "\"hello \\\"pulp\\\"\"");
    REQUIRE(extract_raw(payload, "negative") == "-12");
    REQUIRE(extract_raw(payload, "positive") == "+7");
    REQUIRE(extract_raw(payload, "floatExp") == "6.25e-2");
    REQUIRE(extract_raw(payload, "truthy") == "true");
    REQUIRE(extract_raw(payload, "falsy") == "false");
    REQUIRE(extract_raw(payload, "missing").empty());

    REQUIRE(extract_int(payload, "negative", 0) == -12);
    REQUIRE(extract_int(payload, "positive", 0) == 7);
    REQUIRE(extract_int(payload, "spaced", 0) == 5);
    REQUIRE(extract_int(payload, "tabbed", 0) == 9);
    REQUIRE(extract_int(payload, "floatExp", 99) == 99);
    REQUIRE(extract_int(payload, "array", 99) == 99);

    REQUIRE(extract_double(payload, "negative", 0.0) == -12.0);
    REQUIRE(extract_double(payload, "floatExp", 0.0) == 0.0625);
    REQUIRE(extract_double(payload, "badFloat", 1.5) == 1.5);
    REQUIRE(extract_double(payload, "array", 1.5) == 1.5);

    REQUIRE(extract_bool(payload, "truthy", false));
    REQUIRE_FALSE(extract_bool(payload, "falsy", true));
    REQUIRE(extract_bool(payload, "word", true));
    REQUIRE_FALSE(extract_bool(payload, "array", false));
}

TEST_CASE("MCP JSON helpers keep adjacent keys and string escapes isolated", "[mcp][json]") {
    const std::string payload =
        R"({"tool":"pulp_build","tool_extra":"wrong","text":"a \"quoted\" value","n":17})";

    REQUIRE(extract_string(payload, "tool") == "pulp_build");
    REQUIRE(extract_string(payload, "tool_extra") == "wrong");
    REQUIRE(extract_string(payload, "text") == R"(a \"quoted\" value)");
    REQUIRE(extract_raw(payload, "n") == "17");

    auto wrapped = json_tool_payload(R"({"ok":true,"value":"x"})");
    require_contains(wrapped, R"("structuredContent":{"ok":true,"value":"x"})");
    require_contains(wrapped, R"("text":"{\"ok\":true,\"value\":\"x\"}")");
}

TEST_CASE("MCP JSON helpers keep numeric-looking keys distinct", "[mcp][json]") {
    const std::string payload =
        R"({"id":5,"id2":99,"id_text":"5","method":"tools/call","methodExtra":"wrong"})";

    REQUIRE(extract_int(payload, "id", -1) == 5);
    REQUIRE(extract_int(payload, "id2", -1) == 99);
    REQUIRE(extract_int(payload, "id_text", -1) == -1);
    REQUIRE(extract_string(payload, "method") == "tools/call");
    REQUIRE(extract_string(payload, "methodExtra") == "wrong");
    REQUIRE(extract_raw(payload, "missing").empty());
}

TEST_CASE("MCP JSON-RPC envelopes escape structured payloads", "[mcp][json]") {
    const auto error = json_error("null", -32602, "bad \"arg\"\nline");
    require_contains(error, R"JSON("jsonrpc":"2.0")JSON");
    require_contains(error, R"JSON("id":null)JSON");
    require_contains(error, R"JSON("code":-32602)JSON");
    require_contains(error, R"JSON("message":"bad \"arg\"\nline")JSON");
    REQUIRE(error.find('\n') == std::string::npos);

    const auto result = json_result("7", R"JSON({"ok":true,"count":3})JSON");
    REQUIRE(result == R"JSON({"jsonrpc":"2.0","id":7,"result":{"ok":true,"count":3}})JSON");

    const auto payload =
        json_tool_payload(R"JSON({"ok":true,"text":"a \"quoted\" value","items":[1,2]})JSON");
    require_contains(payload, R"JSON("content":[{"type":"text","text":")JSON");
    require_contains(payload, R"JSON(\"text\":\"a \\\"quoted\\\" value\")JSON");
    require_contains(
        payload,
        R"JSON("structuredContent":{"ok":true,"text":"a \"quoted\" value","items":[1,2]})JSON");
    REQUIRE(payload.find('\n') == std::string::npos);
    REQUIRE(payload.find(R"JSON("isError")JSON") == std::string::npos);
}

TEST_CASE("MCP shell_quote keeps shell arguments atomic", "[mcp][shell]") {
#if defined(_WIN32)
    REQUIRE(shell_quote(R"(C:\Program Files\Pulp\pulp.exe)") ==
            R"("C:\Program Files\Pulp\pulp.exe")");
    REQUIRE(shell_quote(R"(say "hi")") == "\"say \\\"hi\\\"\"");
#else
    REQUIRE(shell_quote("/tmp/Pulp Project/build") == "'/tmp/Pulp Project/build'");
    REQUIRE(shell_quote("MCP protocol's edge") == "'MCP protocol'\\''s edge'");
    REQUIRE(shell_quote("") == "''");
#endif
}

TEST_CASE("MCP exec runs a quoted executable that takes a quoted argument", "[mcp][shell]") {
    // A directory with a space forces quotes around the program; the argument
    // needs them too, which is the shape cmd.exe mangles without an outer pair.
    TempDir project;
    const auto dir = project.path / "tool dir";
    std::filesystem::create_directories(dir);
#if defined(_WIN32)
    const auto script = dir / "say args.cmd";
    std::ofstream(script) << "@echo off\r\necho got:%~1\r\n";
#else
    const auto script = dir / "say args.sh";
    std::ofstream(script) << "#!/bin/sh\necho got:\"$1\"\n";
    std::filesystem::permissions(script, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::add);
#endif
    const auto run =
        pulp_mcp::exec_with_status(shell_quote(script.string()) + " " + shell_quote("two words"));
    REQUIRE(run.status == 0);
    REQUIRE(run.output.find("got:two words") != std::string::npos);
}

TEST_CASE("MCP CLI resolver finds Windows multi-config delegates", "[mcp][shell]") {
    TempDir project;
    const ScopedEnvVar build_dir("PULP_BUILD_DIR", "build");
    const auto cli = project.path / "build" / "tools" / "cli" / "Release" / "pulp-cpp.exe";
    std::filesystem::create_directories(cli.parent_path());
    std::ofstream(cli) << "fake";

    REQUIRE(pulp_mcp::resolve_cli_binary(project.path) == cli);
    REQUIRE(pulp_mcp::resolve_inspect_cli_binary(project.path) == cli);
}

TEST_CASE("MCP inspector CLI resolver selects pulp-cpp over the Rust CLI",
          "[mcp][shell][inspect]") {
    TempDir project;
    const ScopedEnvVar build_dir("PULP_BUILD_DIR", "build");
    const auto rust_cli = project.path / "build" / "pulp";
    std::filesystem::create_directories(rust_cli.parent_path());
    std::ofstream(rust_cli) << "fake";
    const auto inspect_cli = make_fake_inspector_cli(project.path);

    REQUIRE(pulp_mcp::resolve_inspect_cli_binary(project.path) == inspect_cli);
}

TEST_CASE("MCP CLI resolvers use the build directory PULP_BUILD_DIR names",
          "[mcp][shell][inspect]") {
    TempDir project;
    const auto named = project.path / "build-other" / "tools" / "cli" / "pulp-cpp";
    for (const auto& cli : {named, project.path / "build" / "tools" / "cli" / "pulp-cpp"}) {
        std::filesystem::create_directories(cli.parent_path());
        std::ofstream(cli) << "fake";
    }

    for (const auto& value :
         {std::string("build-other"), (project.path / "build-other").string()}) {
        const ScopedEnvVar build_dir("PULP_BUILD_DIR", value);
        INFO(value);
        CHECK(pulp_mcp::resolve_inspect_cli_binary(project.path) == named);
        CHECK(pulp_mcp::resolve_cli_binary(project.path) == named);
    }
    // One that does not exist falls back to build/.
    const ScopedEnvVar missing("PULP_BUILD_DIR", "build-missing");
    CHECK(pulp_mcp::resolve_inspect_cli_binary(project.path) ==
          project.path / "build" / "tools" / "cli" / "pulp-cpp");
}

TEST_CASE("MCP source audio resolver honors named builds and executable fallback",
          "[mcp][shell][audio]") {
    TempDir project;
    const auto build = project.path / "named-build";
    const auto cpp = build / "tools" / "cli" / "pulp-cpp";
    const auto rust = build / "pulp";
    std::filesystem::create_directories(cpp.parent_path());
    std::ofstream(cpp) << "non-executable";
    std::ofstream(rust) << "launcher";
#if !defined(_WIN32)
    std::filesystem::permissions(rust, std::filesystem::perms::owner_exec,
                                 std::filesystem::perm_options::add);
#endif
    const ScopedEnvVar build_dir("PULP_BUILD_DIR", "named-build");
#if defined(_WIN32)
    // Windows has no executable bit, so any regular file is a candidate.
    REQUIRE(source_build_cli_path(project.path) == cpp);
#else
    REQUIRE(source_build_cli_path(project.path) == rust);
#endif

    std::filesystem::permissions(cpp, std::filesystem::perms::owner_exec,
                                 std::filesystem::perm_options::add);
    REQUIRE(source_build_cli_path(project.path) == cpp);

    std::filesystem::remove(cpp);
    std::filesystem::remove(rust);
    const auto release_cpp = build / "tools" / "cli" / "Release" / "pulp-cpp";
    std::filesystem::create_directories(release_cpp.parent_path());
    std::ofstream(release_cpp) << "release";
#if !defined(_WIN32)
    std::filesystem::permissions(release_cpp, std::filesystem::perms::owner_exec,
                                 std::filesystem::perm_options::add);
#endif
    REQUIRE(source_build_cli_path(project.path) == release_cpp);
}

TEST_CASE("MCP GPU doctor resolver selects deterministic installed and build peers",
          "[mcp][shell][gpu-doctor]") {
    TempDir install;
#if defined(_WIN32)
    const auto mcp = install.path / "bin" / "pulp-mcp.exe";
    const auto expected = install.path / "bin" / "pulp-cpp.exe";
#else
    const auto mcp = install.path / "bin" / "pulp-mcp";
    const auto expected = install.path / "bin" / "pulp-cpp";
#endif
    REQUIRE(sibling_pulp_cpp_path(mcp) == expected);

#if defined(_WIN32)
    const auto source_mcp = install.path / "build" / "tools" / "mcp" / "pulp-mcp.exe";
    const auto source_cli = install.path / "build" / "tools" / "cli" / "pulp-cpp.exe";
    const auto multi_mcp = install.path / "multi" / "tools" / "mcp" / "Release" / "pulp-mcp.exe";
    const auto multi_cli = install.path / "multi" / "tools" / "cli" / "Release" / "pulp-cpp.exe";
#else
    const auto source_mcp = install.path / "build" / "tools" / "mcp" / "pulp-mcp";
    const auto source_cli = install.path / "build" / "tools" / "cli" / "pulp-cpp";
    const auto multi_mcp = install.path / "multi" / "tools" / "mcp" / "Release" / "pulp-mcp";
    const auto multi_cli = install.path / "multi" / "tools" / "cli" / "Release" / "pulp-cpp";
#endif
    std::filesystem::create_directories(source_cli.parent_path());
    std::ofstream(source_cli) << "fake";
    REQUIRE(sibling_pulp_cpp_path(source_mcp) == source_cli);
    std::filesystem::create_directories(multi_cli.parent_path());
    std::ofstream(multi_cli) << "fake";
    REQUIRE(sibling_pulp_cpp_path(multi_mcp) == multi_cli);
}

TEST_CASE("MCP resolves the running image independently of argv0 and cwd",
          "[mcp][shell][gpu-doctor]") {
    TempDir unrelated;
    ScopedCurrentPath cwd(unrelated.path);
    const auto executable = current_process_executable_path("pulp-mcp");
    REQUIRE(executable.is_absolute());
    REQUIRE(std::filesystem::is_regular_file(executable));
    REQUIRE(executable.filename().string().find("pulp-test-mcp-server") != std::string::npos);
}

TEST_CASE("MCP shell exec returns stdout and failure diagnostics", "[mcp][shell]") {
#if defined(_WIN32)
    auto ok = exec("cmd /c echo|set /p=pulp-mcp");
#else
    auto ok = exec("printf 'pulp-mcp'");
#endif
    REQUIRE(ok == "pulp-mcp");

#if defined(_WIN32)
    auto failed = exec("cmd /c exit 7");
#else
    auto failed = exec("sh -c 'exit 7'");
#endif
    REQUIRE(failed.find("Command failed with status") != std::string::npos);
}

TEST_CASE("MCP find_project_root walks upward and reports absence", "[mcp][shell]") {
    TempDir temp;
    auto project = temp.path / "project";
    auto nested = project / "plugins" / "demo";
    std::filesystem::create_directories(nested);
    std::filesystem::create_directories(project / "core");
    {
        std::ofstream cmake(project / "CMakeLists.txt");
        cmake << "cmake_minimum_required(VERSION 3.25)\n";
    }

    {
        ScopedCurrentPath cwd(nested);
        REQUIRE(std::filesystem::weakly_canonical(find_project_root()) ==
                std::filesystem::weakly_canonical(project));
    }

    auto not_project = temp.path / "not-project" / "child";
    std::filesystem::create_directories(not_project);
    {
        ScopedCurrentPath cwd(not_project);
        REQUIRE(find_project_root().empty());
    }
}

TEST_CASE("MCP protocol handles initialize ping notification and unknown methods",
          "[mcp][protocol]") {
    auto initialize = handle_request(R"JSON({"jsonrpc":"2.0","id":1,"method":"initialize"})JSON");
    require_contains(initialize, R"JSON("id":1)JSON");
    require_contains(initialize, R"JSON("protocolVersion":"2024-11-05")JSON");
    require_contains(
        initialize,
        R"JSON("capabilities":{"tools":{},"resources":{"subscribe":false,"listChanged":false}})JSON");
    // serverInfo.version now tracks PROJECT_VERSION (via
    // tools/mcp/pulp_mcp_version.h.in). Hard-coding "0.1.0" caused
    // every CLI release to look identical from the plugin side.
    require_contains(initialize, R"JSON("serverInfo":{"name":"pulp-mcp","version":")JSON");
    require_contains(initialize, std::string(R"JSON("version":")JSON") + PULP_MCP_SERVER_VERSION +
                                     R"JSON("}})JSON");

    auto ping = handle_request(R"JSON({"jsonrpc":"2.0","id":2,"method":"ping"})JSON");
    require_contains(ping, R"JSON("id":2)JSON");
    require_contains(ping, R"JSON("result":{})JSON");

    REQUIRE(handle_request(R"JSON({"jsonrpc":"2.0","method":"notifications/initialized"})JSON")
                .empty());

    auto unknown = handle_request(R"JSON({"jsonrpc":"2.0","id":3,"method":"nope"})JSON");
    require_contains(unknown, R"JSON("id":3)JSON");
    require_contains(unknown, R"JSON("code":-32601)JSON");
    require_contains(unknown, "Method not found: nope");
}

TEST_CASE("MCP pulp_minos tool measures a binary and validates its arg", "[mcp][minos]") {
    // A project root so handle_minos gets past its "not in a Pulp project"
    // guard and exercises the full body (resolve CLI, shell out, return).
    TempDir temp;
    auto project = temp.path / "project";
    std::filesystem::create_directories(project / "core");
    {
        std::ofstream cmake(project / "CMakeLists.txt");
        cmake << "cmake_minimum_required(VERSION 3.25)\n";
    }
    ScopedCurrentPath cwd(project);

    // pulp_minos appears in the advertised tool list.
    require_contains(tools_list_json(), R"JSON("name":"pulp_minos")JSON");

    // With a binary argument the whole handler runs and wraps the CLI's
    // measurement output in an MCP text-content envelope. (The measured value
    // depends on the host binary; we only assert the envelope shape so the test
    // is deterministic regardless of whether a CLI binary is resolvable here.)
    auto ok = handle_request(
        R"JSON({"jsonrpc":"2.0","id":41,"method":"tools/call","params":{"name":"pulp_minos","arguments":{"binary":"/some/binary"}}})JSON");
    require_contains(ok, R"JSON("id":41)JSON");
    require_contains(ok, R"JSON("content")JSON");

    // Missing the required binary is a clear, shell-out-free error.
    auto err = handle_request(
        R"JSON({"jsonrpc":"2.0","id":42,"method":"tools/call","params":{"name":"pulp_minos","arguments":{}}})JSON");
    require_contains(err, "binary is required");
}

TEST_CASE("MCP graph exposes read-only operations and refuses edits", "[mcp][tools][graph]") {
#if defined(_WIN32)
    SKIP("fake extensionless pulp CLI is only executable through popen on POSIX");
#else
    TempDir project;
    std::ofstream(project.path / "CMakeLists.txt") << "project(FakePulp VERSION 1.2.3)\n";
    std::filesystem::create_directories(project.path / "core");
    make_fake_pulp_cli(project.path);
    ScopedCurrentPath cwd(project.path);

    const auto tools = handle_request(R"JSON({"jsonrpc":"2.0","id":70,"method":"tools/list"})JSON");
    require_contains(tools, R"JSON("name":"pulp_graph")JSON");
    require_contains(tools, R"JSON("inspect","validate","explain","render","probe","report")JSON");

    for (const auto& operation : {"explain", "render", "report"}) {
        const auto response = handle_request(
            tool_call("71", "pulp_graph",
                      std::string(R"JSON({"path":"graph.pulpgraph","operation":")JSON") +
                          operation + R"JSON("})JSON"));
        require_contains(response, std::string("fake-pulp [graph] [") + operation +
                                       "] [graph.pulpgraph] [--json]");
    }

    const auto render_input = handle_request(tool_call(
        "73", "pulp_graph",
        R"JSON({"path":"graph.pulpgraph","operation":"render","input":"in put.wav"})JSON"));
    require_contains(
        render_input,
        "fake-pulp [graph] [render] [graph.pulpgraph] [--json] [--input] [in put.wav]");

    for (const auto& operation : {"save", "canonicalize"}) {
        const auto response = handle_request(
            tool_call("72", "pulp_graph",
                      std::string(R"JSON({"path":"graph.pulpgraph","operation":")JSON") +
                          operation + R"JSON("})JSON"));
        require_contains(response,
                         "Error: operation is not available through the read-only MCP surface");
        REQUIRE(response.find("fake-pulp") == std::string::npos);
    }
#endif
}

TEST_CASE("MCP graph passes the CLI diagnostic codes through unchanged", "[mcp][tools][graph]") {
#if defined(_WIN32)
    SKIP("fake extensionless pulp CLI is only executable through popen on POSIX");
#else
    TempDir project;
    std::ofstream(project.path / "CMakeLists.txt") << "project(FakePulp VERSION 1.2.3)\n";
    std::filesystem::create_directories(project.path / "core");
    const auto cli = make_fake_pulp_cli(project.path);
    // The stand-in CLI reports a typed C++ code name; the tool must neither
    // rename nor wrap it, for failures and for success.
    struct Case {
        const char* code;
        int exit_code;
    };
    for (const auto& item :
         {Case{"InvalidDocument", 1}, Case{"FileUnreadable", 1}, Case{"UnknownPort", 1},
          Case{"SampleRateMismatch", 1}, Case{"UnsupportedChannelLayout", 1}, Case{"Ok", 0}}) {
        {
            std::ofstream script(cli, std::ios::trunc);
            script << "#!/bin/sh\nprintf '{\"valid\":" << (item.exit_code == 0 ? "true" : "false")
                   << ",\"code\":\"" << item.code << "\"}'\nexit " << item.exit_code << "\n";
        }
        ScopedCurrentPath cwd(project.path);
        const auto response = handle_request(tool_call(
            "74", "pulp_graph", R"JSON({"path":"graph.pulpgraph","operation":"validate"})JSON"));
        require_contains(response, std::string("\\\"code\\\":\\\"") + item.code + "\\\"");
        REQUIRE(response.find("invalid_graph") == std::string::npos);
        REQUIRE(response.find(item.exit_code == 0 ? "\"isError\":false" : "\"isError\":true") !=
                std::string::npos);
    }
#endif
}

namespace {
struct ScopedGraphExecutable {
    explicit ScopedGraphExecutable(const std::filesystem::path& executable) {
        configure_graph_executable(executable.string());
    }
    ~ScopedGraphExecutable() {
        configure_graph_executable("");
    }
};
} // namespace

TEST_CASE("MCP graph diff delegates to the matched CLI and maps only refusals to errors",
          "[mcp][tools][graph][diff]") {
#if defined(_WIN32)
    SKIP("fake extensionless pulp-cpp is only executable on POSIX");
#else
    TempDir project;
    const auto bin = project.path / "bin";
    std::filesystem::create_directories(bin);
    const auto sibling = bin / "pulp-cpp";
    {
        // Echoes argv as JSON text. A BEFORE argument containing "refuse" exits
        // 1 like a CLI refusal; anything else exits 0 like a comparison, even
        // one that reports differences.
        std::ofstream script(sibling);
        script << "#!/bin/sh\n"
               << "printf '{\"argv\":\"'\n"
               << "for arg in \"$@\"; do printf '[%s]' \"$arg\"; done\n"
               << "printf '\"}'\n"
               << "case \"$3\" in *refuse*) exit 1;; esac\n"
               << "exit 0\n";
    }
    std::filesystem::permissions(sibling,
                                 std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
    ScopedGraphExecutable executable(bin / "pulp-mcp");

    const auto tools = handle_request(R"JSON({"jsonrpc":"2.0","id":80,"method":"tools/list"})JSON");
    require_contains(tools, R"JSON("catalog","diff"])JSON");
    require_contains(tools, R"JSON("before":{"type":"string")JSON");

    // Before and after reach the CLI in order, as separate argv entries (a
    // shell metacharacter is data), with the CLI's own --json.
    const auto ok = handle_request(tool_call(
        "81", "pulp_graph",
        R"JSON({"operation":"diff","before":"a b;$(x).pulpgraph","after":"later.pulpgraph"})JSON"));
    require_contains(ok, "[graph][diff][a b;$(x).pulpgraph][later.pulpgraph][--json]");
    REQUIRE(ok.find("\"isError\":false") != std::string::npos);

    // Control: a CLI refusal is an MCP error.
    const auto refused = handle_request(tool_call(
        "82", "pulp_graph",
        R"JSON({"operation":"diff","before":"refuse.pulpgraph","after":"later.pulpgraph"})JSON"));
    REQUIRE(refused.find("\"isError\":true") != std::string::npos);

    // Input mistakes are refused here as the CLI would, without running it.
    for (const auto& arguments :
         {R"JSON({"operation":"diff","before":"a.pulpgraph"})JSON",
          R"JSON({"operation":"diff","after":"a.pulpgraph"})JSON",
          R"JSON({"operation":"diff","before":"","after":"a.pulpgraph"})JSON"}) {
        const auto response = handle_request(tool_call("83", "pulp_graph", arguments));
        require_contains(response, "missing_input");
        REQUIRE(response.find("\"isError\":true") != std::string::npos);
        REQUIRE(response.find("argv") == std::string::npos);
    }
    for (const auto& arguments :
         {R"JSON({"operation":"diff","path":"a.pulpgraph","before":"a","after":"b"})JSON",
          R"JSON({"operation":"diff","before":"a","after":"b","input":"x.wav"})JSON",
          R"JSON({"operation":"diff","before":"a","after":"b","plan":true})JSON"}) {
        const auto response = handle_request(tool_call("84", "pulp_graph", arguments));
        require_contains(response, "invalid_option");
        REQUIRE(response.find("\"isError\":true") != std::string::npos);
        REQUIRE(response.find("argv") == std::string::npos);
    }

    // Without a matched sibling the tool fails closed rather than falling back
    // to PATH or the working directory.
    std::filesystem::remove(sibling);
    const auto missing = handle_request(
        tool_call("85", "pulp_graph",
                  R"JSON({"operation":"diff","before":"a.pulpgraph","after":"b.pulpgraph"})JSON"));
    require_contains(missing, "matched sibling pulp-cpp is unavailable");
    REQUIRE(missing.find("\"isError\":true") != std::string::npos);
#endif
}

TEST_CASE("MCP graph diff hands the CLI the decoded before and after paths",
          "[mcp][tools][graph][diff]") {
#if defined(_WIN32)
    SKIP("fake extensionless pulp-cpp is only executable on POSIX");
#else
    TempDir project;
    const auto bin = project.path / "bin";
    std::filesystem::create_directories(bin);
    const auto sibling = bin / "pulp-cpp";
    const auto argv_file = bin / "argv.txt";
    {
        // Writes each argument on its own line, byte for byte. A BEFORE
        // argument containing "silent" exits 3 having printed nothing.
        std::ofstream script(sibling);
        script
            << "#!/bin/sh\n"
            << ": > \"$(dirname \"$0\")/argv.txt\"\n"
            << "for arg in \"$@\"; do printf '%s\\n' \"$arg\" >> \"$(dirname \"$0\")/argv.txt\"; "
               "done\n"
            << "case \"$3\" in *silent*) exit 3;; esac\n"
            << "printf '{}'\n"
            << "exit 0\n";
    }
    std::filesystem::permissions(sibling,
                                 std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
    ScopedGraphExecutable executable(bin / "pulp-mcp");
    const auto argv_lines = [&] {
        std::ifstream in(argv_file);
        std::vector<std::string> lines;
        for (std::string line; std::getline(in, line);)
            lines.push_back(line);
        return lines;
    };

    struct Case {
        const char* arguments;
        const char* before;
        const char* after;
    };
    for (
        const auto& item : {
            // Control: a plain path is unchanged.
            Case{R"JSON({"operation":"diff","before":"a.pulpgraph","after":"b.pulpgraph"})JSON",
                 "a.pulpgraph", "b.pulpgraph"},
            Case{
                R"JSON({"operation":"diff","before":"C:\\work\\a.pulpgraph","after":"C:\\work\\"})JSON",
                R"(C:\work\a.pulpgraph)", R"(C:\work\)"},
            Case{
                R"JSON({"operation":"diff","before":"say \"hi\".pulpgraph","after":"x\/caf\u00e9 \ud83c\udfb5.pulpgraph"})JSON",
                R"(say "hi".pulpgraph)", "x/caf\xc3\xa9 \xf0\x9f\x8e\xb5.pulpgraph"},
        }) {
        CAPTURE(item.arguments);
        std::filesystem::remove(argv_file);
        const auto response = handle_request(tool_call("86", "pulp_graph", item.arguments));
        REQUIRE(response.find("\"isError\":false") != std::string::npos);
        const auto argv = argv_lines();
        REQUIRE(argv ==
                std::vector<std::string>{"graph", "diff", item.before, item.after, "--json"});
    }

    // A before or after that is not a string is refused here, without
    // running the CLI.
    for (const auto& arguments : {R"JSON({"operation":"diff","before":5,"after":"b"})JSON",
                                  R"JSON({"operation":"diff","before":"a","after":true})JSON"}) {
        CAPTURE(arguments);
        std::filesystem::remove(argv_file);
        const auto response = handle_request(tool_call("87", "pulp_graph", arguments));
        require_contains(response, "invalid_option");
        REQUIRE(response.find("\"isError\":true") != std::string::npos);
        REQUIRE_FALSE(std::filesystem::exists(argv_file));
    }

    // A refusal that prints nothing still says why it failed.
    const auto silent = handle_request(tool_call(
        "88", "pulp_graph",
        R"JSON({"operation":"diff","before":"silent.pulpgraph","after":"b.pulpgraph"})JSON"));
    REQUIRE(silent.find("\"isError\":true") != std::string::npos);
    require_contains(silent, "graph diff exited with code 3");
#endif
}

TEST_CASE("MCP JSON string decoding resolves escapes and refuses what cannot be text",
          "[mcp][json]") {
    std::string out;
    REQUIRE(extract_decoded_string(R"({"k": "a\\b\"c\/d\né🎵"})", "k", out));
    REQUIRE(out == "a\\b\"c/d\n\xc3\xa9\xf0\x9f\x8e\xb5");
    REQUIRE(extract_decoded_string(R"({"k":"ends\\"})", "k", out));
    REQUIRE(out == "ends\\");
    REQUIRE(extract_decoded_string(R"({"k":""})", "k", out));
    REQUIRE(out.empty());
    for (const char* json : {R"({"k":5})", R"({"other":"x"})", R"({"k":"open)", R"({"k":"bad\x"})",
                             R"({"k":"\u0000"})", R"({"k":"\ud83c"})", R"({"k":"\udfb5"})",
                             R"({"k":"\ud83cx"})", R"({"k":"\u12"})", "{\"k\":\"tab\there\"}"}) {
        CAPTURE(json);
        REQUIRE_FALSE(extract_decoded_string(json, "k", out));
    }
}

TEST_CASE("pulp-mcp flag-only invocations do not enter the JSON-RPC loop", "[mcp][main]") {
    std::ostringstream out;
    std::ostringstream err;
    ScopedStreamRedirect capture_out(std::cout, out.rdbuf());
    ScopedStreamRedirect capture_err(std::cerr, err.rdbuf());

    char program[] = "pulp-mcp";
    char version[] = "--version";
    char help[] = "--help";
    char unknown[] = "--bad";

    char* version_argv[] = {program, version};
    REQUIRE(pulp_mcp::server::run(2, version_argv) == 0);
    require_contains(out.str(), std::string("pulp-mcp ") + PULP_MCP_SERVER_VERSION);
    REQUIRE(err.str().empty());

    out.str("");
    out.clear();
    err.str("");
    err.clear();
    char* help_argv[] = {program, help};
    REQUIRE(pulp_mcp::server::run(2, help_argv) == 0);
    require_contains(out.str(), "MCP (Model Context Protocol) server for Pulp.");
    require_contains(out.str(), "--version, -V");
    REQUIRE(err.str().empty());

    out.str("");
    out.clear();
    err.str("");
    err.clear();
    char* unknown_argv[] = {program, unknown};
    REQUIRE(pulp_mcp::server::run(2, unknown_argv) == 2);
    REQUIRE(out.str().empty());
    require_contains(err.str(), "unknown flag '--bad'");
}

// MCP spec (JSON-RPC over stdio) requires that response messages not
// contain embedded `\n` or `\r` — the transport delimits messages with
// a single newline. A response carrying a raw newline gets split and
// the client (Claude Code, Codex CLI, etc.) reads only the first
// fragment, then times out waiting for the rest. The fix pipes every wire-bound
// response through a `compact_for_wire` strip; this test pins the contract so a
// future regression on the strip itself surfaces immediately.
//
// Pulp #2087 follow-up (B4 first cut): the bug shipped because there
// was no protocol-shape test. The full B4 split is queued separately.
TEST_CASE("MCP wire output never contains embedded newlines", "[mcp][protocol][issue-2091]") {
    const std::vector<std::string> requests = {
        // initialize — large multi-key response.
        R"JSON({"jsonrpc":"2.0","id":1,"method":"initialize"})JSON",
        // tools/list — historically the largest response shape (~7KB
        // for the full advertised set). The original bug surfaced
        // here first because client parsers gave up on long messages.
        R"JSON({"jsonrpc":"2.0","id":2,"method":"tools/list"})JSON",
        // An unknown method — the error envelope must also be on one line.
        R"JSON({"jsonrpc":"2.0","id":3,"method":"does/not/exist"})JSON",
        // An unknown tool — error envelope routed through the tool path.
        tool_call("4", "pulp_does_not_exist"),
    };
    for (const auto& req : requests) {
        auto reply = handle_request(req);
        INFO("request: " << req);
        INFO("reply length: " << reply.size());
        REQUIRE(reply.find('\n') == std::string::npos);
        REQUIRE(reply.find('\r') == std::string::npos);
    }
}

TEST_CASE("MCP JSON scalar extraction rejects partial typed values", "[mcp][json]") {
    const std::string payload =
        R"JSON({"whole":12,"partial":"12x","truth":true,"lie":false,"nil":null,"float":3.25,"badFloat":"3.25x","quoted":"hello \"pulp\""})JSON";

    REQUIRE(extract_raw(payload, "whole") == "12");
    REQUIRE(extract_string(payload, "quoted") == R"JSON(hello \"pulp\")JSON");
    REQUIRE(extract_int(payload, "whole", -1) == 12);
    REQUIRE(extract_int(payload, "partial", -1) == -1);
    REQUIRE(extract_double(payload, "float", -1.0) == 3.25);
    REQUIRE(extract_double(payload, "badFloat", -1.0) == -1.0);
    REQUIRE(extract_bool(payload, "truth", false));
    REQUIRE_FALSE(extract_bool(payload, "lie", true));
    REQUIRE(extract_bool(payload, "nil", true));
    REQUIRE_FALSE(extract_bool(payload, "missing", false));
}

TEST_CASE("MCP tool listing and unknown dispatch stay stable", "[mcp][tools]") {
    auto tools = handle_request(R"JSON({"jsonrpc":"2.0","id":4,"method":"tools/list"})JSON");
    require_contains(tools, R"JSON("id":4)JSON");
    require_contains(tools, R"JSON("name":"pulp_build")JSON");
    require_contains(tools, R"JSON("name":"pulp_test")JSON");
    require_contains(tools, R"JSON("name":"pulp_audio_model_status")JSON");
    require_contains(tools, R"JSON("name":"pulp_audio_excerpt_find")JSON");
    require_contains(tools, R"JSON("name":"pulp_audio_probe_json")JSON");
    require_contains(tools, R"JSON("name":"pulp_audio_scope")JSON");
    require_contains(tools, R"JSON("name":"pulp_audio_spectrogram")JSON");
    require_contains(tools, R"JSON("name":"pulp_audio_waveform")JSON");
    require_contains(tools, R"JSON("name":"pulp_audio_plugin_inspect")JSON");
    require_contains(tools, R"JSON("name":"pulp_audio_render")JSON");
    require_contains(tools, "stepped-levels:<Hz>");
    require_contains(tools, "pink-noise:<uint64 seed>");
    require_contains(tools, R"JSON("name":"pulp_audio_compare")JSON");
    require_contains(tools, R"JSON("name":"pulp_gpu_doctor")JSON");
    require_contains(tools, R"JSON("name":"pulp_gpu_probe")JSON");
    require_contains(tools, R"JSON("name":"pulp_gpu_recipes")JSON");
    require_contains(tools, "Every canonical row is visible");
    require_contains(tools, R"JSON("gpu-compute.magnitude.v1")JSON");
    require_contains(tools, R"JSON("artifacts":{"type":"string")JSON");
    require_contains(tools, R"JSON("no_render":{"type":"boolean")JSON");
    require_contains(tools, R"JSON("outputSchema":{"type":"object")JSON");
    require_contains(tools, R"JSON("exit_code":{"type":"integer","enum":[0,1,2])JSON");
    require_contains(tools, R"JSON("schema": { "const": "pulp.gpu-health-result.v2")JSON");
    require_contains(tools, R"JSON("required": { "type": "boolean")JSON");
    require_contains(tools, R"JSON("name":"pulp_docs_search")JSON");
    REQUIRE(tools.find(R"JSON("name":"pulp_inspect_audio")JSON") == std::string::npos);
    require_contains(tools, R"JSON("name":"pulp_kit")JSON");
    require_contains(tools, R"JSON("name":"pulp_kit_search")JSON");
    require_contains(tools, R"JSON("name":"pulp_kit_validate")JSON");
    require_contains(tools, "validation.generatedProjectDiffs review evidence");
    require_contains(tools, R"JSON("name":"pulp_kit_plan")JSON");
    require_contains(tools, R"JSON("name":"pulp_kit_verify")JSON");
    require_contains(tools, "UI-kit integration preview artifacts");
    require_contains(tools, R"JSON("name":"pulp_kit_apply")JSON");
    require_contains(tools, R"JSON("name":"pulp_kit_remove")JSON");
    require_contains(tools, "constrained lock-recorded kit paths");
    require_contains(tools, R"JSON("name":"pulp_kit_pack")JSON");
    require_contains(tools, R"JSON("name":"pulp_kit_publish_check")JSON");
    require_contains(tools, R"JSON("name":"pulp_content")JSON");
    require_contains(tools, R"JSON("name":"pulp_content_validate")JSON");
    require_contains(tools, R"JSON("name":"pulp_content_preview")JSON");
    require_contains(tools, R"JSON("name":"pulp_content_install")JSON");
    require_contains(tools, R"JSON("name":"pulp_content_update")JSON");
    require_contains(tools, R"JSON("name":"pulp_content_list")JSON");
    require_contains(tools, R"JSON("name":"pulp_content_rescan")JSON");
    require_contains(tools, R"JSON("name":"pulp_content_remove")JSON");
    require_contains(tools, R"JSON("name":"pulp_content_reveal")JSON");
#if PULP_MCP_ENABLE_TIMELINE_TOOLS
    require_tool_name(tools, "pulp_timeline_project_open");
    require_tool_name(tools, "pulp_timeline_command_apply");
    require_tool_name(tools, "pulp_timeline_diff");
    require_tool_name(tools, "pulp_timeline_undo");
    require_tool_name(tools, "pulp_timeline_redo");
    require_tool_name(tools, "pulp_timeline_validate");
    require_tool_name(tools, "pulp_timeline_explain");
    require_tool_name(tools, "pulp_timeline_render");
    require_tool_name(tools, "pulp_timeline_export");
    require_tool_name(tools, "pulp_timeline_import");
    require_contains(tools, "pulp.timeline.command.set_clip_playback_properties");
#else
    REQUIRE(tools.find("pulp_timeline_") == std::string::npos);
#endif

    auto unknown = handle_request(tool_call("5", "pulp_does_not_exist"));
    require_contains(unknown, R"JSON("id":5)JSON");
    require_contains(unknown, R"JSON("code":-32601)JSON");
    require_contains(unknown, "Unknown tool: pulp_does_not_exist");
}

TEST_CASE("MCP GPU doctor preserves typed evidence and status", "[mcp][tools][gpu-doctor]") {
    // Default-mode evidence: the exit must equal the verdict's here.
    const UiFromVellumOverride default_mode(false);
    TempDir install;
    const auto bin = install.path / "bin";
    std::filesystem::create_directories(bin);
#if defined(_WIN32)
    const auto mcp = bin / "pulp-mcp.exe";
    const auto cli = bin / "pulp-cpp.exe";
#else
    const auto mcp = bin / "pulp-mcp";
    const auto cli = bin / "pulp-cpp";
#endif
    const auto evidence_path = bin / "gpu-health-evidence.json";
    const auto argv_path = bin / "gpu-health-argv.txt";
    const auto write_cli = [&](int status, const std::string& fixture_name,
                               bool active_contract = true) {
        std::ifstream fixture(repo_root_path() / "test" / "fixtures" / "gpu-ux" / fixture_name);
        REQUIRE(fixture);
        std::string active_json{std::istreambuf_iterator<char>(fixture),
                                std::istreambuf_iterator<char>()};
        if (active_contract) {
            const auto schema_offset =
                active_json.find("\"schema\": \"pulp.gpu-health-result.v1\"");
            REQUIRE(schema_offset != std::string::npos);
            active_json.replace(
                schema_offset,
                std::string("\"schema\": \"pulp.gpu-health-result.v1\"").size(),
                "\"schema\": \"pulp.gpu-health-result.v2\"");
            const auto version_offset = active_json.find("\"version\": 1");
            REQUIRE(version_offset != std::string::npos);
            active_json.replace(version_offset, std::string("\"version\": 1").size(),
                                "\"version\": 2");
            const auto render_offset = active_json.find("\"render_requested\"");
            REQUIRE(render_offset != std::string::npos);
            active_json.insert(render_offset,
                               "\"measured_at_utc\": \"2026-09-01T07:00:00Z\",\n  ");
        }
        std::ofstream evidence(evidence_path, std::ios::trunc);
        evidence << active_json;
        evidence.close();
        std::ofstream script(cli, std::ios::trunc);
#if defined(_WIN32)
        script << "@echo off\r\n"
               << "(for %%A in (%*) do @echo %%~A)> \"" << argv_path.string() << "\"\r\n"
               << "type \"" << evidence_path.string() << "\"\r\n"
               << "exit /b " << status << "\r\n";
#else
        script << "#!/bin/sh\n"
               << "printf '%s\\n' \"$@\" > " << pulp_mcp::shell_quote(argv_path.string())
               << "\n"
               << "cat " << pulp_mcp::shell_quote(evidence_path.string()) << "\n"
               << "exit " << status << "\n";
#endif
        script.close();
        std::filesystem::permissions(cli,
                                     std::filesystem::perms::owner_exec |
                                         std::filesystem::perms::owner_read |
                                         std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::add);
    };

    configure_gpu_doctor_executable(mcp.string());
    const auto unrelated_cwd = install.path / "unrelated" / "working-directory";
    std::filesystem::create_directories(unrelated_cwd);
    ScopedCurrentPath cwd(unrelated_cwd);
    struct Outcome {
        int status;
        const char* fixture;
        const char* verdict;
        bool no_render;
    };
    const std::array<Outcome, 3> outcomes = {
        Outcome{0, "pass-hardware.json", "pass", false},
        Outcome{1, "fail-async-invalid-wgsl.json", "fail", false},
        Outcome{2, "unverified-no-render.json", "unverified", true},
    };
    for (const auto& outcome : outcomes) {
        write_cli(outcome.status, outcome.fixture);
        const auto response =
            handle_request(tool_call("51", "pulp_gpu_doctor",
                                     outcome.no_render ? R"JSON({"no_render":true})JSON"
                                                       : R"JSON({"no_render":false})JSON"));
        require_contains(response, "\"exit_code\":" + std::to_string(outcome.status));
        require_contains(response, R"JSON("schema":"pulp.gpu-health-result.v2")JSON");
        require_contains(response, "\"verdict\":\"" + std::string(outcome.verdict) + "\"");
        if (outcome.status == 0)
            REQUIRE(response.find(R"JSON("isError":true)JSON") == std::string::npos);
        else
            require_contains(response, R"JSON("isError":true)JSON");
        std::ifstream argv(argv_path);
        const std::string invoked{std::istreambuf_iterator<char>(argv),
                                  std::istreambuf_iterator<char>()};
        REQUIRE(invoked == std::string{"doctor\ngpu\n--json\n"} +
                               (outcome.no_render ? "--no-render\n" : ""));
    }

    const auto invalid =
        handle_request(tool_call("52", "pulp_gpu_doctor", R"JSON({"no_render":"yes"})JSON"));
    require_contains(invalid, "invalid-arguments");
    require_contains(invalid, R"JSON("isError":true)JSON");
    REQUIRE(invalid.find(R"JSON("structuredContent")JSON") == std::string::npos);

    const auto unknown =
        handle_request(tool_call("53", "pulp_gpu_doctor", R"JSON({"bogus":true})JSON"));
    require_contains(unknown, "invalid-arguments");
    REQUIRE(unknown.find(R"JSON("structuredContent")JSON") == std::string::npos);

    write_cli(2, "pass-hardware.json");
    const auto exit_mismatch =
        handle_request(tool_call("54", "pulp_gpu_doctor", R"JSON({"no_render":false})JSON"));
    require_contains(exit_mismatch, "incoherent-cli-output");
    REQUIRE(exit_mismatch.find(R"JSON("structuredContent")JSON") == std::string::npos);

    write_cli(0, "pass-hardware.json");
    const auto mode_mismatch =
        handle_request(tool_call("55", "pulp_gpu_doctor", R"JSON({"no_render":true})JSON"));
    require_contains(mode_mismatch, "incoherent-cli-output");

    write_cli(0, "pass-hardware.json", false);
    const auto stale_contract =
        handle_request(tool_call("551", "pulp_gpu_doctor", R"JSON({"no_render":false})JSON"));
    require_contains(stale_contract, "incompatible-cli-contract");
    require_contains(stale_contract, "reinstall pulp-cpp and pulp-mcp from the same release");
    REQUIRE(stale_contract.find(R"JSON("structuredContent")JSON") == std::string::npos);

    std::ofstream(evidence_path, std::ios::trunc) << "{}\n";
    const auto malformed =
        handle_request(tool_call("56", "pulp_gpu_doctor", R"JSON({"no_render":false})JSON"));
    require_contains(malformed, "malformed-cli-output");
    REQUIRE(malformed.find(R"JSON("structuredContent")JSON") == std::string::npos);

    auto wrong_version =
        std::ifstream(repo_root_path() / "test" / "fixtures" / "gpu-ux" / "pass-hardware.json");
    REQUIRE(wrong_version);
    std::string wrong_json{std::istreambuf_iterator<char>(wrong_version),
                           std::istreambuf_iterator<char>()};
    const auto version_offset = wrong_json.find("\"version\": 1");
    REQUIRE(version_offset != std::string::npos);
    wrong_json.replace(version_offset, std::string("\"version\": 1").size(), "\"version\": 2");
    std::ofstream(evidence_path, std::ios::trunc) << wrong_json;
    const auto unsupported =
        handle_request(tool_call("57", "pulp_gpu_doctor", R"JSON({"no_render":false})JSON"));
    require_contains(unsupported, "malformed-cli-output");

    std::ifstream pass_fixture(repo_root_path() / "test" / "fixtures" / "gpu-ux" /
                               "pass-hardware.json");
    REQUIRE(pass_fixture);
    std::ofstream(evidence_path, std::ios::trunc) << pass_fixture.rdbuf();
    std::filesystem::copy_file(PULP_TEST_GPU_PROBE_FAKE_CLI, cli,
                               std::filesystem::copy_options::overwrite_existing);
    ScopedEnvVar evidence_env("PULP_TEST_GPU_PROBE_EVIDENCE", evidence_path.string());
    ScopedEnvVar argv_env("PULP_TEST_GPU_PROBE_ARGV", argv_path.string());
    ScopedEnvVar capped_status_env("PULP_TEST_GPU_PROBE_STATUS", "0");
    ScopedEnvVar capped_output_env("PULP_TEST_GPU_PROBE_STDOUT_TRAILING_BYTES",
                                   std::to_string((1 << 20) + 4096));
    const auto capped =
        handle_request(tool_call("58", "pulp_gpu_doctor", R"JSON({"no_render":false})JSON"));
    require_contains(capped, "cli-output-limit");
    require_contains(capped, R"JSON("isError":true)JSON");
    REQUIRE(capped.find(R"JSON("structuredContent")JSON") == std::string::npos);
}

TEST_CASE("MCP GPU doctor reports a CLI that prints no evidence instead of aborting",
          "[mcp][tools][gpu-doctor]") {
#if defined(_WIN32)
    SKIP("POSIX fake script assertions are only used on non-Windows");
#else
    const UiFromVellumOverride default_mode(false);
    TempDir install;
    const auto bin = install.path / "bin";
    std::filesystem::create_directories(bin);
    const auto cli = bin / "pulp-cpp";
    {
        std::ofstream script(cli);
        script << "#!/bin/sh\n"
               << "printf 'pulp doctor gpu: unavailable in this SDK\\n' >&2\n"
               << "exit 2\n";
    }
    std::filesystem::permissions(cli,
                                 std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
    configure_gpu_doctor_executable((bin / "pulp-mcp").string());

    const auto response = handle_request(tool_call("140", "pulp_gpu_doctor", "{}"));
    require_contains(response, R"JSON("id":140)JSON");
    require_contains(response, R"JSON("isError":true)JSON");
    require_contains(response, "malformed-cli-output");
    require_contains(response, "unavailable in this SDK");

    // The server still answers the next request.
    require_contains(handle_request(R"JSON({"jsonrpc":"2.0","id":141,"method":"ping"})JSON"),
                     R"JSON("id":141)JSON");
#endif
}

TEST_CASE("MCP GPU doctor accepts the Vellum rendering forward where the UI comes from Vellum",
          "[mcp][tools][gpu-doctor]") {
#if defined(_WIN32)
    SKIP("POSIX fake script assertions are only used on non-Windows");
#else
    TempDir install;
    const auto bin = install.path / "bin";
    std::filesystem::create_directories(bin);
    const auto cli = bin / "pulp-cpp";
    const auto evidence_path = bin / "evidence.json";
    // Stage a v2 result from a fixture, with its single probe renamed to the
    // compute probe when `compute` is set, and a CLI that prints it, reports
    // Vellum's check on stderr and exits `status`.
    const auto stage = [&](const char* fixture_name, bool compute, int status) {
        std::ifstream fixture(repo_root_path() / "test" / "fixtures" / "gpu-ux" / fixture_name);
        REQUIRE(fixture);
        std::string json{std::istreambuf_iterator<char>(fixture), std::istreambuf_iterator<char>()};
        const auto replace = [&](const std::string& from, const std::string& to) {
            const auto at = json.find(from);
            REQUIRE(at != std::string::npos);
            json.replace(at, from.size(), to);
        };
        replace("\"schema\": \"pulp.gpu-health-result.v1\"",
                "\"schema\": \"pulp.gpu-health-result.v2\"");
        replace("\"version\": 1", "\"version\": 2");
        replace("\"render_requested\"",
                "\"measured_at_utc\": \"2026-09-01T07:00:00Z\",\n  \"render_requested\"");
        if (compute)
            replace("\"probe_id\": \"gpu-health\"", "\"probe_id\": \"gpu-compute-magnitude\"");
        std::ofstream(evidence_path, std::ios::trunc) << json;
        std::ofstream script(cli, std::ios::trunc);
        script << "#!/bin/sh\n"
               << "cat " << pulp_mcp::shell_quote(evidence_path.string()) << "\n"
               << "printf 'Rendering health (vellum diagnose-gpu): adapter probe missing\\n' >&2\n"
               << "exit " << status << "\n";
        script.close();
        std::filesystem::permissions(cli,
                                     std::filesystem::perms::owner_exec |
                                         std::filesystem::perms::owner_read |
                                         std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::add);
    };
    const UiFromVellumOverride vellum_mode(true);
    configure_gpu_doctor_executable((bin / "pulp-mcp").string());
    const auto call = [](const char* id) {
        return handle_request(tool_call(id, "pulp_gpu_doctor", R"JSON({"no_render":false})JSON"));
    };

    // A passing compute probe with Vellum's check unavailable: typed evidence,
    // exit 2, and Vellum's report carried along.
    stage("pass-hardware.json", true, 2);
    const auto unavailable = call("150");
    require_contains(unavailable, R"JSON("exit_code":2)JSON");
    require_contains(unavailable, R"JSON("isError":true)JSON");
    require_contains(unavailable, R"JSON("forwarded_to":"vellum diagnose-gpu")JSON");
    require_contains(unavailable, R"JSON("compute_verdict":"pass")JSON");
    require_contains(unavailable, "adapter probe missing");

    // The advertised output schema admits every member the forward returns:
    // `additionalProperties` is false at both levels, so an undeclared
    // `rendering` (or a new member inside it) would break a strict client.
    {
        const auto listed = choc::json::parse(
            handle_request(R"JSON({"jsonrpc":"2.0","id":160,"method":"tools/list"})JSON"));
        const auto tools = listed["result"]["tools"];
        choc::value::Value schema;
        for (uint32_t index = 0; index < tools.size(); ++index)
            if (tools[index]["name"].getString() == "pulp_gpu_doctor")
                schema = tools[index]["outputSchema"];
        REQUIRE(schema.isObject());
        const auto response = choc::json::parse(unavailable);
        const auto structured = response["result"]["structuredContent"];
        REQUIRE(structured.isObject());
        const auto declared = schema["properties"];
        for (uint32_t index = 0; index < structured.size(); ++index) {
            const std::string member{structured.getObjectMemberAt(index).name};
            INFO(member);
            CHECK(declared.hasObjectMember(member));
        }
        const auto rendering = structured["rendering"];
        const auto rendering_declared = declared["rendering"]["properties"];
        for (uint32_t index = 0; index < rendering.size(); ++index) {
            const std::string member{rendering.getObjectMemberAt(index).name};
            INFO(member);
            CHECK(rendering_declared.hasObjectMember(member));
        }
    }

    stage("pass-hardware.json", true, 0);
    const auto healthy = call("151");
    require_contains(healthy, R"JSON("exit_code":0)JSON");
    REQUIRE(healthy.find(R"JSON("isError":true)JSON") == std::string::npos);

    // A failing compute probe can never exit anything but 1.
    stage("fail-async-invalid-wgsl.json", true, 2);
    require_contains(call("152"), "incoherent-cli-output");
    stage("fail-async-invalid-wgsl.json", true, 1);
    require_contains(call("153"), R"JSON("compute_verdict":"fail")JSON");

    // An unavailable compute probe can never exit 0, whatever Vellum said.
    stage("unavailable-no-adapter.json", true, 0);
    require_contains(call("158"), "incoherent-cli-output");
    stage("unavailable-no-adapter.json", true, 2);
    require_contains(call("159"), R"JSON("compute_verdict":"unavailable")JSON");

    // The shape the forward really prints: the renderer probes recorded
    // unavailable (rendering health is Vellum's), so the verdict is
    // `unavailable` while a passing compute probe and a passing Vellum check
    // exit 0.
    {
        namespace gh = pulp::tooling::gpu_health;
        const auto read = [](const char* name) {
            std::ifstream in(repo_root_path() / "test" / "fixtures" / "gpu-ux" / name);
            std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
            std::string error;
            auto parsed = gh::from_json(text, &error);
            INFO(error);
            REQUIRE(parsed);
            return *parsed;
        };
        auto result = read("pass-hardware.json");
        const auto missing = read("unavailable-no-adapter.json").probes.front();
        result.schema = std::string(gh::kSchema);
        result.version = gh::kVersion;
        result.measured_at_utc = "2026-09-01T07:00:00Z";
        result.probes.front().probe_id = "gpu-compute-magnitude";
        for (const char* id : {"renderer3d", "skia-graphite-headless"}) {
            auto probe = missing;
            probe.probe_id = id;
            result.probes.push_back(probe);
        }
        std::uint32_t sequence = 0;
        for (auto& probe : result.probes)
            for (auto& event : probe.events)
                event.sequence = sequence++;
        result.verdict = gh::Verdict::unavailable;
        result.health_state = gh::HealthState::unavailable;
        std::string error;
        const bool valid = gh::validate(result, &error);
        INFO(error);
        REQUIRE(valid);
        std::ofstream(evidence_path, std::ios::trunc) << gh::to_json(result);
        std::ofstream script(cli, std::ios::trunc);
        script << "#!/bin/sh\n"
               << "cat " << pulp_mcp::shell_quote(evidence_path.string()) << "\n"
               << "printf 'Rendering health (vellum diagnose-gpu): pass\\n' >&2\n"
               << "exit 0\n";
        script.close();
        const auto forwarded = call("156");
        require_contains(forwarded, R"JSON("exit_code":0)JSON");
        require_contains(forwarded, R"JSON("verdict":"unavailable")JSON");
        require_contains(forwarded, R"JSON("compute_verdict":"pass")JSON");
        REQUIRE(forwarded.find(R"JSON("isError":true)JSON") == std::string::npos);

        // Control: outside the mode that exit-0-on-unavailable is incoherent.
        configure_ui_from_vellum_for_testing(false);
        require_contains(call("157"), "incoherent-cli-output");
        configure_ui_from_vellum_for_testing(true);
    }

    // Evidence without the compute probe is not the forward's shape.
    stage("pass-hardware.json", false, 0);
    require_contains(call("154"), "has no GPU compute probe");

    // Control: outside the mode the same evidence and exit are incoherent,
    // because a passing verdict must exit 0.
    configure_ui_from_vellum_for_testing(false);
    stage("pass-hardware.json", true, 2);
    const auto outside = call("155");
    require_contains(outside, "incoherent-cli-output");
    REQUIRE(outside.find("forwarded_to") == std::string::npos);
#endif
}

TEST_CASE("MCP GPU probe preserves argv and typed status evidence", "[mcp][tools][gpu-probe]") {
    const auto advertised =
        handle_request(R"JSON({"jsonrpc":"2.0","id":57,"method":"tools/list"})JSON");
    const auto recipes_offset = advertised.find(R"JSON("name":"pulp_gpu_recipes")JSON");
    REQUIRE(recipes_offset != std::string::npos);
    const auto probe_offset = advertised.find(R"JSON("name":"pulp_gpu_probe")JSON");
    REQUIRE(probe_offset != std::string::npos);
    require_contains(advertised.substr(recipes_offset, probe_offset - recipes_offset),
                     R"JSON("outputSchema":{"type":"object")JSON");
    const auto advertised_json = choc::json::parse(advertised);
    const auto tools = advertised_json["result"]["tools"];
    choc::value::Value probe_tool;
    for (uint32_t index = 0; index < tools.size(); ++index)
        if (tools[index]["name"].getString() == "pulp_gpu_probe")
            probe_tool = tools[index];
    REQUIRE(probe_tool.isObject());
    const auto recipe_enum = probe_tool["inputSchema"]["properties"]["recipe"]["enum"];
    const auto native_recipes = gp::recipes();
    REQUIRE(native_recipes.size() == 4);
    REQUIRE(recipe_enum.size() == native_recipes.size());
    for (uint32_t index = 0; index < recipe_enum.size(); ++index)
        REQUIRE(recipe_enum[index].getString() == native_recipes[index].id);

    TempDir install;
    const auto bin = install.path / "bin";
    std::filesystem::create_directories(bin);
#if defined(_WIN32)
    const auto mcp = bin / "pulp-mcp.exe";
    const auto cli = bin / "pulp-cpp.exe";
#else
    const auto mcp = bin / "pulp-mcp";
    const auto cli = bin / "pulp-cpp";
#endif
    const auto evidence_path = install.path / "evidence.json";
    const auto argv_path = install.path / "argv.txt";
    ScopedEnvVar evidence_env("PULP_TEST_GPU_PROBE_EVIDENCE", evidence_path.string());
    ScopedEnvVar argv_env("PULP_TEST_GPU_PROBE_ARGV", argv_path.string());
    configure_gpu_doctor_executable(mcp.string());

    {
        const auto response = handle_request(
            tool_call("56", "pulp_gpu_recipes", R"JSON({"action":"list"})JSON"));
        require_contains(response, R"JSON("schema":"pulp.gpu-recipes-discovery.v1")JSON");
        for (const auto& recipe : gp::recipes())
            require_contains(response, std::string(recipe.id));
        REQUIRE(response.find(R"JSON("isError":true)JSON") == std::string::npos);
        REQUIRE_FALSE(std::filesystem::exists(argv_path));
    }

    {
        const auto response = handle_request(
            tool_call("57", "pulp_gpu_recipes",
                      R"JSON({"action":"list","symptom":"compute-readback-mismatch"})JSON"));
        require_contains(response, R"JSON("schema":"pulp.gpu-recipes-discovery.v1")JSON");
        require_contains(response, R"JSON("structuredContent":{"schema")JSON");
        require_contains(response, "gpu-compute.magnitude.v1");
        REQUIRE(response.find("renderer3d.hardcoded-cube.v1") == std::string::npos);
        REQUIRE(response.find(R"JSON("isError":true)JSON") == std::string::npos);
        const auto unknown_discovery = handle_request(
            tool_call("60", "pulp_gpu_recipes",
                      R"JSON({"action":"list","symptom":"unknown-symptom"})JSON"));
        require_contains(unknown_discovery, "not-found");
        REQUIRE(unknown_discovery.find(R"JSON("structuredContent")JSON") == std::string::npos);
    }
    require_contains(
        handle_request(tool_call("61", "pulp_gpu_recipes", R"JSON({"action":"show"})JSON")),
        "recipe is required for show");

    std::filesystem::copy_file(PULP_TEST_GPU_PROBE_FAKE_CLI, cli);
    const auto artifacts = (install.path / "artifacts %PULP_MCP_EXPAND% & quoted").string();
    const auto params =
        "{\"recipe\":\"gpu-compute.magnitude.v1\",\"artifacts\":" + json_string(artifacts) +
        ",\"negative_control\":false}";
    struct Outcome {
        gp::Verdict verdict;
        int status;
        const char* name;
    };
    const std::array<Outcome, 4> outcomes{{
        {gp::Verdict::pass, 0, "pass"},
        {gp::Verdict::fail, 1, "fail"},
        {gp::Verdict::unavailable, 2, "unavailable"},
        {gp::Verdict::unverified, 2, "unverified"},
    }};
    for (const auto& outcome : outcomes) {
        std::ofstream(evidence_path, std::ios::trunc)
            << gp::to_json(gpu_probe_evidence(outcome.verdict));
        ScopedEnvVar status_env("PULP_TEST_GPU_PROBE_STATUS", std::to_string(outcome.status));
        const auto response = handle_request(tool_call("58", "pulp_gpu_probe", params));
        require_contains(response, "\"exit_code\":" + std::to_string(outcome.status));
        require_contains(response, "\"verdict\":\"" + std::string(outcome.name) + "\"");
        if (outcome.status == 0)
            REQUIRE(response.find(R"JSON("isError":true)JSON") == std::string::npos);
        else
            require_contains(response, R"JSON("isError":true)JSON");
    }

    std::ifstream recorded(argv_path);
    const std::string argv{std::istreambuf_iterator<char>(recorded),
                           std::istreambuf_iterator<char>()};
    require_contains(argv, "gpu\nprobe\n--recipe\ngpu-compute.magnitude.v1\n");
    require_contains(argv, "--artifacts\n" + artifacts + "\n--json\n");

    std::ofstream(evidence_path, std::ios::trunc)
        << gp::to_json(gpu_probe_evidence(gp::Verdict::fail, true));
    ScopedEnvVar status_env("PULP_TEST_GPU_PROBE_STATUS", "1");
    const auto negative =
        handle_request(tool_call("59", "pulp_gpu_probe",
                                 "{\"recipe\":\"gpu-compute.magnitude.v1\",\"artifacts\":" +
                                     json_string(artifacts) + ",\"negative_control\":true}"));
    require_contains(negative, R"JSON("mutation":"wgsl-imaginary-weight")JSON");
    std::ifstream recorded_negative(argv_path);
    const std::string negative_argv{std::istreambuf_iterator<char>(recorded_negative),
                                    std::istreambuf_iterator<char>()};
    require_contains(negative_argv, "--negative-control\n");

    std::ofstream(evidence_path, std::ios::trunc) << gp::to_json(gpu_probe_evidence(
#if PULP_GPU_PROBE_THREEJS_CALLABLE
        gp::Verdict::pass,
#else
        gp::Verdict::unavailable,
#endif
        false, "threejs.multi-pass.v1"));
    ScopedEnvVar threejs_status_env(
        "PULP_TEST_GPU_PROBE_STATUS",
#if PULP_GPU_PROBE_THREEJS_CALLABLE
        "0"
#else
        "2"
#endif
    );
    const auto threejs = handle_request(tool_call(
        "60", "pulp_gpu_probe",
        "{\"recipe\":\"threejs.multi-pass.v1\",\"artifacts\":" + json_string(artifacts) + "}"));
    require_contains(threejs, R"JSON("recipe_id":"threejs.multi-pass.v1")JSON");
#if PULP_GPU_PROBE_THREEJS_CALLABLE
    REQUIRE(threejs.find(R"JSON("isError":true)JSON") == std::string::npos);
#else
    require_contains(threejs, R"JSON("verdict":"unavailable")JSON");
    require_contains(threejs, R"JSON("exit_code":2)JSON");
    require_contains(threejs, R"JSON("isError":true)JSON");
#endif

    std::ofstream(evidence_path, std::ios::trunc)
        << gp::to_json(gpu_probe_evidence(gp::Verdict::pass));
    ScopedEnvVar capped_status_env("PULP_TEST_GPU_PROBE_STATUS", "0");
    ScopedEnvVar capped_output_env("PULP_TEST_GPU_PROBE_STDOUT_TRAILING_BYTES",
                                   std::to_string((1 << 20) + 4096));
    const auto capped = handle_request(tool_call("61", "pulp_gpu_probe", params));
    require_contains(capped, "cli-output-limit");
    require_contains(capped, R"JSON("isError":true)JSON");
    REQUIRE(capped.find(R"JSON("structuredContent")JSON") == std::string::npos);
}

TEST_CASE("MCP trace analyzer preserves typed verdicts and closed questions",
          "[mcp][tools][trace]") {
    const auto advertised =
        handle_request(R"JSON({"jsonrpc":"2.0","id":57,"method":"tools/list"})JSON");
    const auto trace_offset = advertised.find(R"JSON("name":"pulp_trace_analyze")JSON");
    REQUIRE(trace_offset != std::string::npos);
    require_contains(advertised.substr(trace_offset),
                     R"JSON("outputSchema":{"type":"object")JSON");
    TempDir install;
    const auto bin = install.path / "bin";
    std::filesystem::create_directories(bin);
#if defined(_WIN32)
    const auto mcp = bin / "pulp-mcp.exe";
    const auto cli = bin / "pulp.exe";
#else
    const auto mcp = bin / "pulp-mcp";
    const auto cli = bin / "pulp";
#endif
    const auto result_path = bin / "trace-result.json";
    const auto argv_path = bin / "trace-argv.txt";
    std::filesystem::copy_file(PULP_TEST_GPU_PROBE_FAKE_CLI, cli);
    ScopedEnvVar evidence_env("PULP_TEST_GPU_PROBE_EVIDENCE", result_path.string());
    ScopedEnvVar argv_env("PULP_TEST_GPU_PROBE_ARGV", argv_path.string());
    const auto write_cli = [&](const std::string& question, const std::string& verdict) {
        std::ofstream(result_path, std::ios::trunc)
            << "{\"schema\":\"pulp.trace-gpu-analysis.v1\",\"question\":\"" << question
            << "\",\"verdict\":\"" << verdict
            << "\",\"capture_complete\":true,\"capture_integrity\":{},"
               "\"scheduler_evidence_available\":false,"
               "\"cold_start_contributors\":[],\"steady_state_contributors\":[],"
               "\"contributors\":[],"
               "\"evidence_ids\":[],\"next_actions\":[],\"ui_correlation\":{}}\n";
    };

    configure_trace_analyze_executable(mcp.string());
    const auto unrelated_cwd = install.path / "unrelated";
    std::filesystem::create_directories(unrelated_cwd);
    ScopedCurrentPath cwd(unrelated_cwd);
    struct Outcome {
        int status;
        const char* question;
        const char* verdict;
        const char* trace;
    };
    const std::array<Outcome, 3> outcomes = {
        Outcome{0, "gpu-health", "pass",
                R"(C:\Users\Example User\Pulp Traces\ordinary capture.pftrace)"},
        Outcome{1, "gpu-probe", "fail",
                R"(C:\Pulp Traces\a "quoted" capture & whoami | more <nul >nul ^()%!.pftrace)"},
        Outcome{2, "gpu-startup", "unverified", "/tmp/input trace.pftrace"},
    };
    for (const auto& outcome : outcomes) {
        write_cli(outcome.question, outcome.verdict);
        ScopedEnvVar status_env("PULP_TEST_GPU_PROBE_STATUS", std::to_string(outcome.status));
        const auto response =
            handle_request(tool_call("58", "pulp_trace_analyze",
                                     "{\"question\":" +
                                         json_string(outcome.question) + ",\"trace\":" +
                                         json_string(outcome.trace) + "}"));
        require_contains(response, R"JSON("schema":"pulp.trace-gpu-analysis.v1")JSON");
        require_contains(response, "\"verdict\":\"" + std::string(outcome.verdict) + "\"");
        require_contains(response, R"JSON("structuredContent":)JSON");
        if (outcome.status == 0)
            REQUIRE(response.find(R"JSON("isError":true)JSON") == std::string::npos);
        else
            require_contains(response, R"JSON("isError":true)JSON");

        std::ifstream argv(argv_path);
        const std::string invoked{std::istreambuf_iterator<char>(argv),
                                  std::istreambuf_iterator<char>()};
        REQUIRE(invoked == "trace\n" + std::string(outcome.question) + "\n--trace\n" +
                               outcome.trace + "\n--json\n");
    }

    for (const auto& malformed_result : {
             std::string{
                 R"JSON({"schema":"pulp.trace-gpu-analysis.v1","question":"gpu-health","verdict":"pass"})JSON"},
             std::string{
                 R"JSON({"schema":"pulp.trace-gpu-analysis.v1","question":"gpu-health","verdict":"pass","capture_complete":"yes"})JSON"},
         }) {
        std::ofstream(result_path, std::ios::trunc) << malformed_result << '\n';
        ScopedEnvVar status_env("PULP_TEST_GPU_PROBE_STATUS", "0");
        const auto response = handle_request(tool_call(
            "61", "pulp_trace_analyze",
            R"JSON({"question":"gpu-health","trace":"x.pftrace"})JSON"));
        require_contains(response, "malformed-cli-output");
        REQUIRE(response.find(R"JSON("structuredContent")JSON") == std::string::npos);
    }

    const auto invalid_question = handle_request(tool_call(
        "59", "pulp_trace_analyze",
        R"JSON({"question":"startup","trace":"x.pftrace"})JSON"));
    require_contains(invalid_question, "invalid-arguments");
    REQUIRE(invalid_question.find(R"JSON("structuredContent")JSON") == std::string::npos);
    const auto freeform_sql = handle_request(tool_call(
        "60", "pulp_trace_analyze",
        R"JSON({"question":"gpu-health","trace":"x.pftrace","sql":"select 1"})JSON"));
    require_contains(freeform_sql, "invalid-arguments");
    REQUIRE(freeform_sql.find(R"JSON("structuredContent")JSON") == std::string::npos);
}

TEST_CASE("MCP trace analyzer leaves time and output headroom for CLI-owned cleanup",
          "[mcp][tools][trace]") {
    const auto production = trace_analyze_process_limits();
    REQUIRE(production.timeout_ms > 122 * 1000);
    REQUIRE(production.max_output_bytes > 4 * 1024 * 1024);

    TempDir install;
    const auto bin = install.path / "bin";
    std::filesystem::create_directories(bin);
#if defined(_WIN32)
    const auto mcp = bin / "pulp-mcp.exe";
    const auto cli = bin / "pulp.exe";
#else
    const auto mcp = bin / "pulp-mcp";
    const auto cli = bin / "pulp";
#endif
    const auto result_path = bin / "trace-result.json";
    const auto argv_path = bin / "trace-argv.txt";
    std::filesystem::copy_file(PULP_TEST_GPU_PROBE_FAKE_CLI, cli);
    std::ofstream(result_path)
        << R"JSON({"schema":"pulp.trace-gpu-analysis.v1","question":"gpu-health","verdict":"pass","capture_complete":true,"capture_integrity":{},"scheduler_evidence_available":false,"cold_start_contributors":[],"steady_state_contributors":[]})JSON";
    configure_trace_analyze_executable(mcp.string());
    ScopedEnvVar evidence_env("PULP_TEST_GPU_PROBE_EVIDENCE", result_path.string());
    ScopedEnvVar argv_env("PULP_TEST_GPU_PROBE_ARGV", argv_path.string());
    ScopedEnvVar status_env("PULP_TEST_GPU_PROBE_STATUS", "0");
    ScopedEnvVar delay_env("PULP_TEST_GPU_PROBE_DELAY_MS", "150");
    ScopedEnvVar flood_env("PULP_TEST_GPU_PROBE_STDERR_BYTES", "131072");
    // The copied CLI waits 150 ms. The rest is for starting a new program,
    // which may be slow for an x86_64 build under Rosetta.
    ScopedTraceAnalyzeProcessLimits scaled_limits({10000, 256 * 1024});

    const auto response = handle_request(tool_call(
        "62", "pulp_trace_analyze",
        R"JSON({"question":"gpu-health","trace":"headroom.pftrace"})JSON"));
    require_contains(response, R"JSON("verdict":"pass")JSON");
    REQUIRE(response.find("cli-timeout") == std::string::npos);
    REQUIRE(response.find("cli-output-limit") == std::string::npos);
}

TEST_CASE("MCP trace analyzer rejects output beyond its retained cap",
          "[mcp][tools][trace]") {
    TempDir install;
    const auto bin = install.path / "bin";
    std::filesystem::create_directories(bin);
#if defined(_WIN32)
    const auto mcp = bin / "pulp-mcp.exe";
    const auto cli = bin / "pulp.exe";
#else
    const auto mcp = bin / "pulp-mcp";
    const auto cli = bin / "pulp";
#endif
    const auto result_path = bin / "trace-result.json";
    const auto argv_path = bin / "trace-argv.txt";
    std::filesystem::copy_file(PULP_TEST_GPU_PROBE_FAKE_CLI, cli);
    std::ofstream(result_path)
        << R"JSON({"schema":"pulp.trace-gpu-analysis.v1","question":"gpu-health","verdict":"pass","capture_complete":true,"capture_integrity":{},"scheduler_evidence_available":false,"cold_start_contributors":[],"steady_state_contributors":[]})JSON";
    configure_trace_analyze_executable(mcp.string());
    ScopedEnvVar evidence_env("PULP_TEST_GPU_PROBE_EVIDENCE", result_path.string());
    ScopedEnvVar argv_env("PULP_TEST_GPU_PROBE_ARGV", argv_path.string());
    ScopedEnvVar status_env("PULP_TEST_GPU_PROBE_STATUS", "0");
    ScopedEnvVar flood_env("PULP_TEST_GPU_PROBE_STDERR_BYTES", "300000");
    ScopedTraceAnalyzeProcessLimits scaled_limits({1000, 256 * 1024});

    const auto response = handle_request(tool_call(
        "64", "pulp_trace_analyze",
        R"JSON({"question":"gpu-health","trace":"overflow.pftrace"})JSON"));
    require_contains(response, "cli-output-limit");
    REQUIRE(response.find(R"JSON("structuredContent")JSON") == std::string::npos);
}

#if !defined(_WIN32)
TEST_CASE("MCP trace analyzer permits CLI-owned hanging descendant cleanup",
          "[mcp][tools][trace]") {
    TempDir install;
    const auto bin = install.path / "bin";
    std::filesystem::create_directories(bin);
    const auto mcp = bin / "pulp-mcp";
    const auto cli = bin / "pulp";
    const auto result_path = bin / "trace-result.json";
    const auto pid_path = bin / "descendant.pid";
    std::ofstream(result_path)
        << R"JSON({"schema":"pulp.trace-gpu-analysis.v1","question":"gpu-health","verdict":"pass","capture_complete":true,"capture_integrity":{},"scheduler_evidence_available":false,"cold_start_contributors":[],"steady_state_contributors":[]})JSON";
    std::ofstream(cli)
        << "#!/bin/sh\n"
           "sleep 30 &\n"
           "child=$!\n"
           "printf '%s\\n' \"$child\" > \"$PULP_TEST_TRACE_DESCENDANT_PID\"\n"
           "sleep 0.15\n"
           "kill \"$child\"\n"
           "wait \"$child\" 2>/dev/null || true\n"
           "cat \"$PULP_TEST_GPU_PROBE_EVIDENCE\"\n";
    std::filesystem::permissions(cli, std::filesystem::perms::owner_exec |
                                          std::filesystem::perms::owner_read |
                                          std::filesystem::perms::owner_write);
    configure_trace_analyze_executable(mcp.string());
    ScopedEnvVar evidence_env("PULP_TEST_GPU_PROBE_EVIDENCE", result_path.string());
    ScopedEnvVar pid_env("PULP_TEST_TRACE_DESCENDANT_PID", pid_path.string());
    // The budget only has to outlast the CLI: its own 150 ms wait plus shell
    // and process start-up, which a loaded sanitizer runner stretched past
    // 500 ms into cli-timeout. What this checks is that the CLI's cleanup of
    // its own descendant is permitted, not how fast it runs.
    ScopedTraceAnalyzeProcessLimits scaled_limits({10000, 256 * 1024});

    const auto response = handle_request(tool_call(
        "63", "pulp_trace_analyze",
        R"JSON({"question":"gpu-health","trace":"hanging-child.pftrace"})JSON"));
    require_contains(response, R"JSON("verdict":"pass")JSON");
    std::ifstream pid_file(pid_path);
    pid_t descendant = -1;
    pid_file >> descendant;
    REQUIRE(descendant > 0);
    errno = 0;
    REQUIRE(::kill(descendant, 0) == -1);
    REQUIRE(errno == ESRCH);
}

TEST_CASE("MCP trace output overflow waits for CLI descendant cleanup",
          "[mcp][tools][trace]") {
    TempDir install;
    const auto bin = install.path / "bin";
    std::filesystem::create_directories(bin);
    const auto mcp = bin / "pulp-mcp";
    const auto cli = bin / "pulp";
    const auto result_path = bin / "trace-result.json";
    const auto pid_path = bin / "overflow-descendant.pid";
    std::ofstream(result_path)
        << R"JSON({"schema":"pulp.trace-gpu-analysis.v1","question":"gpu-health","verdict":"pass","capture_complete":true,"capture_integrity":{},"scheduler_evidence_available":false,"cold_start_contributors":[],"steady_state_contributors":[]})JSON";
    std::ofstream(cli)
        << "#!/bin/sh\n"
           "sleep 30 &\n"
           "child=$!\n"
           "printf '%s\\n' \"$child\" > \"$PULP_TEST_TRACE_DESCENDANT_PID\"\n"
           "cat \"$PULP_TEST_GPU_PROBE_EVIDENCE\"\n"
           "dd if=/dev/zero bs=131072 count=1 2>/dev/null | tr '\\000' ' '\n"
           "kill \"$child\"\n"
           "wait \"$child\" 2>/dev/null || true\n";
    std::filesystem::permissions(cli, std::filesystem::perms::owner_exec |
                                          std::filesystem::perms::owner_read |
                                          std::filesystem::perms::owner_write);
    configure_trace_analyze_executable(mcp.string());
    ScopedEnvVar evidence_env("PULP_TEST_GPU_PROBE_EVIDENCE", result_path.string());
    ScopedEnvVar pid_env("PULP_TEST_TRACE_DESCENDANT_PID", pid_path.string());
    ScopedTraceAnalyzeProcessLimits scaled_limits({1000, 64 * 1024});

    const auto response = handle_request(tool_call(
        "65", "pulp_trace_analyze",
        R"JSON({"question":"gpu-health","trace":"overflow-child.pftrace"})JSON"));
    require_contains(response, "cli-output-limit");
    std::ifstream pid_file(pid_path);
    pid_t descendant = -1;
    pid_file >> descendant;
    REQUIRE(descendant > 0);
    errno = 0;
    REQUIRE(::kill(descendant, 0) == -1);
    REQUIRE(errno == ESRCH);
}
#endif

#if PULP_MCP_ENABLE_TIMELINE_TOOLS
template <typename Chunks>
std::string join_timeline_mcp_chunks(const Chunks& chunks) {
    std::string joined;
    for (const auto chunk : chunks)
        joined += chunk;
    return joined;
}

TEST_CASE("generated timeline MCP chunks preserve the schema artifact",
          "[mcp][tools][timeline][generated]") {
    std::ifstream artifact(repo_root_path() /
                           "core/timeline/schema/timeline_mcp_tools.json",
                           std::ios::binary);
    REQUIRE(artifact);
    const std::string expected_document{std::istreambuf_iterator<char>(artifact),
                                        std::istreambuf_iterator<char>()};
    REQUIRE(join_timeline_mcp_chunks(kTimelineMcpToolsDocumentChunks) ==
            expected_document);

    const auto expected = choc::json::parse(expected_document);
    std::string emitted_document = "{\"tools\":[";
    for (std::size_t i = 0; i < kTimelineMcpTools.size(); ++i) {
        if (i != 0)
            emitted_document += ',';
        emitted_document += kTimelineMcpTools[i];
    }
    emitted_document += "]}";
    const auto emitted = choc::json::parse(emitted_document);
    REQUIRE(choc::json::toString(emitted["tools"], false) ==
            choc::json::toString(expected["tools"], false));
}

TEST_CASE("generated timeline MCP names are advertised and callable", "[mcp][tools][timeline]") {
    const auto tools = handle_request(R"JSON({"jsonrpc":"2.0","id":41,"method":"tools/list"})JSON");
    for (const auto name : pulp_mcp::kTimelineMcpToolNames) {
        require_tool_name(tools, name);
    }

    std::ifstream fixture(repo_root_path() / "test/fixtures/timeline/v1/minimal.json");
    REQUIRE(fixture);
    const std::string project{std::istreambuf_iterator<char>(fixture),
                              std::istreambuf_iterator<char>()};
    const auto project_args = "{\"project\":" + json_string(project) + "}";

    require_contains(
        handle_request(tool_call("410", std::string(kTimelineProjectOpenToolName), project_args)),
        R"JSON("project":)JSON");
    require_contains(
        handle_request(tool_call("411", std::string(kTimelineCommandApplyToolName),
                                 "{\"commands\":[],\"project\":" + json_string(project) + "}")),
        "commands must be a non-empty array");
    require_contains(handle_request(tool_call("412", std::string(kTimelineDiffToolName), "{}")),
                     "session_id is required");
    require_contains(handle_request(tool_call("413", std::string(kTimelineUndoToolName), "{}")),
                     "session_id is required");
    require_contains(handle_request(tool_call("414", std::string(kTimelineRedoToolName), "{}")),
                     "session_id is required");
    require_contains(
        handle_request(tool_call("415", std::string(kTimelineValidateToolName), project_args)),
        R"JSON("diagnostics":[])JSON");
    require_contains(
        handle_request(tool_call("416", std::string(kTimelineExplainToolName), project_args)),
        R"JSON("tracks":[])JSON");
    require_contains(
        handle_request(tool_call("417", std::string(kTimelineRenderToolName), project_args)),
        "project and output are required");
    require_contains(
        handle_request(tool_call("418", std::string(kTimelineExportToolName), project_args)),
        "project and format are required");
    require_contains(handle_request(tool_call("419", std::string(kTimelineImportToolName), "{}")),
                     "input, format, and output are required");
}

TEST_CASE("generated timeline bindings preserve protocol apply undo redo lifecycle",
          "[mcp][tools][timeline][iteration]") {
    std::ifstream fixture(repo_root_path() / "test/fixtures/timeline/v4/sequence-markers.json");
    REQUIRE(fixture);
    const std::string project{std::istreambuf_iterator<char>(fixture),
                              std::istreambuf_iterator<char>()};
    const auto opened = handle_request(tool_call("420", std::string(kTimelineProjectOpenToolName),
                                                 "{\"project\":" + json_string(project) + "}"));
    const auto session_id = extract_string(opened, "session_id");
    REQUIRE_FALSE(session_id.empty());
    const auto session_argument = "\"session_id\":" + json_string(session_id);
    const std::string commands =
        R"JSON([{"data":{"marker":{"data":{"id":"8","name":"protocol-marker","position":"0"},"type_name":"pulp.timeline.marker","version":1},"sequence_id":"2"},"type_name":"pulp.timeline.command.insert_marker","version":1}])JSON";

    const auto applied =
        handle_request(tool_call("421", std::string(kTimelineCommandApplyToolName),
                                 "{\"commands\":" + commands + "," + session_argument + "}"));
    require_contains(applied, "protocol-marker");
    require_contains(applied, R"JSON("can_undo":true)JSON");

    const auto undone = handle_request(
        tool_call("422", std::string(kTimelineUndoToolName), "{" + session_argument + "}"));
    REQUIRE(undone.find("protocol-marker") == std::string::npos);
    require_contains(undone, R"JSON("can_redo":true)JSON");

    const auto redone = handle_request(
        tool_call("423", std::string(kTimelineRedoToolName), "{" + session_argument + "}"));
    require_contains(redone, "protocol-marker");
    require_contains(redone, R"JSON("can_undo":true)JSON");
}
#endif

// pulp #1997 — gap 1: every advertised MCP tool is named in tools/list.
// One missing entry = one silently broken tool, so the list-membership
// check is the cheapest possible smoke test for each tool. Failing this
// catches regressions where the JSON literal in tools_list_json() is
// edited but a tool name is dropped.
TEST_CASE("MCP tools/list advertises every tool the dispatcher handles",
          "[mcp][tools][issue-1997]") {
    auto tools = handle_request(R"JSON({"jsonrpc":"2.0","id":40,"method":"tools/list"})JSON");
    // The full set of tools advertised today. Keep this list
    // sorted alphabetically so additions are obvious in a diff.
    const auto expected = {
        "pulp_audio_compare",
        "pulp_audio_excerpt_find",
        "pulp_audio_file_inspect",
        "pulp_audio_model_activate",
        "pulp_audio_model_list",
        "pulp_audio_model_status",
        "pulp_audio_plugin_inspect",
        "pulp_audio_probe_json",
        "pulp_audio_read_bundle",
        "pulp_audio_render",
        "pulp_audio_scope",
        "pulp_audio_spectrogram",
        "pulp_audio_validate",
        "pulp_audio_waveform",
        "pulp_build",
        "pulp_compat",
        "pulp_content",
        "pulp_content_install",
        "pulp_content_list",
        "pulp_content_preview",
        "pulp_content_rescan",
        "pulp_content_remove",
        "pulp_content_reveal",
        "pulp_content_update",
        "pulp_content_validate",
        "pulp_create",
        "pulp_docs_check",
        "pulp_docs_search",
        "pulp_get_view_tree",
        "pulp_control_profiles",
        "pulp_inspect_profiles",
        "pulp_kit",
        "pulp_kit_apply",
        "pulp_kit_init",
        "pulp_kit_inspect",
        "pulp_kit_plan",
        "pulp_kit_search",
        "pulp_kit_verify",
        "pulp_kit_validate",
        "pulp_kit_remove",
        "pulp_kit_pack",
        "pulp_kit_publish_check",
        // pulp_trace_* wrappers expose the Perfetto Trace.* live-session
        // inspector RPCs as first-class MCP tools (client-side doctor / open /
        // fetch and offline `query --trace` have no inspector RPC, so no tool).
        "pulp_trace_start",
        "pulp_trace_stop",
        "pulp_screenshot",
        "pulp_simulate_click",
        "pulp_status",
        "pulp_test",
#if PULP_MCP_ENABLE_TIMELINE_TOOLS
        "pulp_timeline_command_apply",
        "pulp_timeline_diff",
        "pulp_timeline_explain",
        "pulp_timeline_export",
        "pulp_timeline_import",
        "pulp_timeline_project_open",
        "pulp_timeline_redo",
        "pulp_timeline_render",
        "pulp_timeline_undo",
        "pulp_timeline_validate",
#endif
        "pulp_validate",
    };
    for (const char* name : expected) {
        require_tool_name(tools, name);
    }
}

TEST_CASE("MCP tool input schemas have no top-level combinators", "[mcp][tools][schemas]") {
    const auto list =
        choc::json::parse(handle_request(R"({"jsonrpc":"2.0","id":5,"method":"tools/list"})"));
    const auto tools = list["result"]["tools"];
    REQUIRE(tools.isArray());
    REQUIRE(tools.size() > 0);
    for (const auto tool : tools) {
        const auto name = tool["name"].getString();
        CAPTURE(name);
        const auto schema = tool["inputSchema"];
        REQUIRE(schema.isObject());
        for (const auto* keyword : {"oneOf", "anyOf", "allOf", "not", "if", "then", "else"}) {
            CAPTURE(keyword);
            CHECK_FALSE(schema.hasObjectMember(keyword));
        }
    }
}

TEST_CASE("MCP tools report required argument errors before side effects", "[mcp][tools]") {
    ScopedCurrentPath cwd(repo_root());

    const auto cases = {
        std::pair{"pulp_audio_model_activate", "Error: model_id is required"},
        std::pair{"pulp_audio_excerpt_find", "Error: text and input_path are required"},
        std::pair{"pulp_audio_read_bundle", "Error: bundle_path is required"},
        std::pair{"pulp_audio_plugin_inspect", "Error: plugin is required"},
        std::pair{"pulp_audio_render", "Error: plugin is required"},
        std::pair{"pulp_audio_validate", "Pass operation and file as strings"},
        std::pair{"pulp_audio_compare", "Error: reference and candidate are required"},
        std::pair{"pulp_create", "Error: name is required"},
        std::pair{"pulp_docs_search", "Error: query is required"},
        std::pair{"pulp_content", "Error: subcommand is required"},
        std::pair{"pulp_content_validate", "Error: path is required"},
        std::pair{"pulp_content_preview", "Error: path is required"},
        std::pair{"pulp_content_install", "Error: path is required"},
        std::pair{"pulp_content_update", "Error: path is required"},
        std::pair{"pulp_content_remove", "Error: id is required"},
        std::pair{"pulp_content_reveal", "Error: id is required"},
        std::pair{"pulp_kit", "Error: subcommand is required"},
        std::pair{"pulp_kit_validate", "Error: path is required"},
        std::pair{"pulp_kit_inspect", "Error: path is required"},
        std::pair{"pulp_kit_plan", "Error: path is required"},
        std::pair{"pulp_kit_verify", "Error: path is required"},
        std::pair{"pulp_kit_apply", "Error: path is required"},
        std::pair{"pulp_kit_remove", "Error: id is required"},
        std::pair{"pulp_kit_pack", "Error: path is required"},
        std::pair{"pulp_kit_publish_check", "Error: path is required"},
        std::pair{"pulp_kit_init", "Error: kind and id are required"},
#if PULP_MCP_ENABLE_TIMELINE_TOOLS
        std::pair{"pulp_timeline_project_open", "Error: project is required"},
        std::pair{"pulp_timeline_command_apply",
                  "Error: exactly one of project or session_id is required"},
        std::pair{"pulp_timeline_diff", "Error: session_id is required"},
        std::pair{"pulp_timeline_undo", "Error: session_id is required"},
        std::pair{"pulp_timeline_redo", "Error: session_id is required"},
        std::pair{"pulp_timeline_validate", "Error: project is required"},
        std::pair{"pulp_timeline_explain", "Error: project is required"},
        std::pair{"pulp_timeline_render", "Error: project and output are required"},
        std::pair{"pulp_timeline_export", "Error: project and format are required"},
        std::pair{"pulp_timeline_import", "Error: input, format, and output are required"},
#endif
    };

    int id = 10;
    for (const auto& [tool, error] : cases) {
        auto response = handle_request(tool_call(std::to_string(id++), tool));
        require_contains(response, error);
    }
}

TEST_CASE("MCP exposes canonical profiles and retains the dated inspector alias",
          "[mcp][tools][inspect][metadata]") {
    const auto canonical = handle_request(tool_call("601", "pulp_control_profiles"));
    const auto alias = handle_request(tool_call("602", "pulp_inspect_profiles"));
    require_contains(canonical, R"JSON("schema_version": 1)JSON");
    require_contains(canonical, R"JSON("id": "observe")JSON");
    REQUIRE(canonical.substr(canonical.find("\"structuredContent\":")) ==
            alias.substr(alias.find("\"structuredContent\":")));

    const auto tools =
        handle_request(R"JSON({"jsonrpc":"2.0","id":603,"method":"tools/list","params":{}})JSON");
    require_contains(tools, "Deprecated compatibility alias for pulp_control_profiles");
    require_contains(tools, "Pulp 0.800.0 on 2026-10-01");
    for (const char* removed :
         {"pulp_inspect_list", "pulp_inspect_capabilities", "pulp_inspect_doctor"}) {
        REQUIRE(tools.find(std::string(R"JSON("name":")JSON") + removed + '"') ==
                std::string::npos);
        const auto response = handle_request(tool_call("603", removed));
        require_contains(response, "Unknown tool");
    }
}

TEST_CASE("pulp_audio_compare validates its arguments before shelling out", "[mcp][tools][audio]") {
    // Each invocation drives one guard branch in handle_audio_compare so the
    // typed validation fails fast (with an actionable message) instead of
    // spawning the delegated command on bad input.
    CliProjectRoot project(built_cli());
    ScopedCurrentPath cwd(project.path());
    int id = 70;
    auto call = [&](const char* args) {
        return handle_request(tool_call(std::to_string(id++), "pulp_audio_compare", args));
    };

    // Option-looking paths (leading '-') are rejected, not forwarded as flags.
    require_contains(call(R"JSON({"reference":"-x.wav","candidate":"b.wav"})JSON"),
                     "must be WAV paths, not options");
    // Profile is now passed THROUGH to the Python `_AXES` registry (the single source of truth for
    // the valid set, which grows as axes are added); the MCP only rejects an option-looking value.
    // reference_role stays a small closed set validated locally.
    require_contains(call(R"JSON({"reference":"a.wav","candidate":"b.wav","profile":"-x"})JSON"),
                     "profile must be an axis name, not an option");
    require_contains(
        call(R"JSON({"reference":"a.wav","candidate":"b.wav","reference_role":"truth"})JSON"),
        "reference_role must be peer or golden");
    // A newer axis (not in the old hardcoded pair) flows straight through to a well-formed result.
    require_contains(
        call(
            R"JSON({"reference":"/nope/a.wav","candidate":"/nope/b.wav","profile":"noise-roughness"})JSON"),
        kCompareRanMarker);
    // Threshold is passed through to the Python registry (the per-axis source of truth: a
    // fraction for tonal-balance, dB for added-hf); the MCP guards only the universal invariant
    // that it is a finite positive magnitude. A negative threshold is rejected here...
    require_contains(call(R"JSON({"reference":"a.wav","candidate":"b.wav","threshold":-0.5})JSON"),
                     "threshold must be a finite positive number");
    // ...but a dB-scale threshold (e.g. 3.0, valid for added-hf) is NO LONGER rejected by a
    // hardcoded (0,1) fraction bound — it flows through to the delegated tool.
    require_contains(
        call(
            R"JSON({"reference":"a.wav","candidate":"b.wav","profile":"added-hf","threshold":3.0})JSON"),
        kCompareRanMarker);
}

TEST_CASE("pulp_audio_compare forwards valid options through the delegated shell-out",
          "[mcp][tools][audio]") {
    // Valid profile + reference_role + a tiny threshold flow past every guard and
    // into the shell-out tail (the threshold is serialized via std::to_chars, so a
    // small value is preserved rather than floored to fixed decimals). The opt-in
    // tool is absent under the staged empty home, so this build's CLI answers with
    // its install hint, which only a real run of the CLI prints.
    CliProjectRoot project(built_cli());
    ScopedCurrentPath cwd(project.path());
    auto response = handle_request(tool_call(
        "68", "pulp_audio_compare",
        R"JSON({"reference":"/nonexistent/ref.wav","candidate":"/nonexistent/cand.wav",)JSON"
        R"JSON("profile":"added-hf","reference_role":"golden","threshold":0.0001})JSON"));
    require_contains(response, R"JSON("jsonrpc":"2.0")JSON");
    require_contains(response, kCompareRanMarker);
}

TEST_CASE("pulp_audio_compare dispatch reaches the delegated shell-out", "[mcp][tools][audio]") {
    // Exercise handle_audio_compare's tail past argument validation: from a project
    // root it makes the private temp report dir, builds the `pulp audio compare …
    // --json <temp>` command, shells out, and folds the result. The opt-in Audio
    // Quality Lab tool is absent under the staged empty home, so this build's CLI
    // writes no report and prints its install hint, which the handler surfaces
    // (the temp-dir → exec → empty-report → hint branch).
    CliProjectRoot project(built_cli());
    ScopedCurrentPath cwd(project.path());
    auto response = handle_request(tool_call(
        "62", "pulp_audio_compare",
        R"JSON({"reference":"/nonexistent/ref.wav","candidate":"/nonexistent/cand.wav"})JSON"));
    require_contains(response, R"JSON("jsonrpc":"2.0")JSON");
    require_contains(response, "pulp audio compare produced no report");
    require_contains(response, kCompareRanMarker);
}

TEST_CASE("pulp audio shell-outs say so when no CLI is there to run", "[mcp][tools][audio]") {
    // The negative control for the cases above: the same calls from a project
    // root with no CLI staged. Neither CLI-only line can appear, so a response
    // that carries one proves the staged binary ran.
    CliProjectRoot project({});
    ScopedCurrentPath cwd(project.path());
    const auto compare = handle_request(tool_call(
        "63", "pulp_audio_compare",
        R"JSON({"reference":"/nonexistent/ref.wav","candidate":"/nonexistent/cand.wav"})JSON"));
    require_contains(compare, "binary-missing");
    require_contains(compare, R"JSON("isError":true)JSON");
    REQUIRE(compare.find(kCompareRanMarker) == std::string::npos);
    const auto render = handle_request(tool_call(
        "64", "pulp_audio_render", R"({"plugin":"X.clap","duration_ms":100})"));
    require_contains(render, "binary-missing");
    require_contains(render, R"JSON("isError":true)JSON");
    REQUIRE(render.find("pulp audio render: failed to load") == std::string::npos);
}

TEST_CASE("MCP project-root dependent tools reject non-project directories", "[mcp][tools]") {
    TempDir temp;
    ScopedCurrentPath cwd(temp.path);

    auto response = handle_request(tool_call("20", "pulp_status"));
    require_contains(response, "Error: not in a Pulp project");

    // pulp_audio_compare resolves the delegated CLI relative to the project root,
    // so it too must refuse to run outside a project.
    auto compare = handle_request(tool_call(
        "21", "pulp_audio_compare", R"JSON({"reference":"a.wav","candidate":"b.wav"})JSON"));
    require_contains(compare, "Error: not in a Pulp project");
}

TEST_CASE("MCP audio probe JSON validates frames before shelling out", "[mcp][tools][audio]") {
    ScopedCurrentPath cwd(repo_root_path());

    auto zero_frames =
        handle_request(tool_call("45", "pulp_audio_probe_json", R"JSON({"frames":0})JSON"));
    require_contains(zero_frames, R"JSON("id":45)JSON");
    require_contains(zero_frames, "Error: frames must be a positive integer");
    REQUIRE(zero_frames.find("Unknown tool") == std::string::npos);

    auto string_frames =
        handle_request(tool_call("46", "pulp_audio_probe_json", R"JSON({"frames":"90"})JSON"));
    require_contains(string_frames, R"JSON("id":46)JSON");
    require_contains(string_frames, "Error: frames must be a positive integer");
    REQUIRE(string_frames.find("Unknown tool") == std::string::npos);

    auto option_target =
        handle_request(tool_call("49", "pulp_audio_probe_json", R"JSON({"target":"--watch"})JSON"));
    require_contains(option_target, R"JSON("id":49)JSON");
    require_contains(option_target,
                     "Error: target must be a standalone target name, not an option");
    REQUIRE(option_target.find("Unknown tool") == std::string::npos);
}

TEST_CASE("MCP audio probe JSON reports missing project roots", "[mcp][tools][audio]") {
    TempDir temp;
    ScopedCurrentPath cwd(temp.path);

    auto response = handle_request(tool_call("54", "pulp_audio_probe_json"));
    require_contains(response, R"JSON("id":54)JSON");
    require_contains(response, "Error: not in a Pulp project");
    REQUIRE(response.find("Unknown tool") == std::string::npos);
}

TEST_CASE("MCP audio file inspect validates its path before shelling out",
          "[mcp][tools][audio][inspect]") {
    ScopedCurrentPath cwd(repo_root_path());
    auto missing = handle_request(tool_call("57", "pulp_audio_file_inspect", R"JSON({})JSON"));
    require_contains(missing, R"JSON("id":57)JSON");
    require_contains(missing, "Error: path is required");
    auto option =
        handle_request(tool_call("58", "pulp_audio_file_inspect", R"JSON({"path":"--json"})JSON"));
    require_contains(option, "Error: path is required and must be a file path");
    auto bad_raw = handle_request(tool_call("59", "pulp_audio_file_inspect",
                                            R"JSON({"path":"a.pcm","raw_channels":"two"})JSON"));
    require_contains(bad_raw, "raw_channels must be a non-negative integer");
}

TEST_CASE("MCP audio file inspect returns exactly the CLI's JSON document",
          "[mcp][tools][audio][inspect]") {
    // The tool is a wrapper over `pulp audio inspect --json`; an agent must
    // see the same document either way, so both are parsed and compared.
    CliProjectRoot project(built_cli());
    ScopedCurrentPath cwd(project.path());
    const auto wav = project.path() / "fixture.wav";
    {
        // 44-byte PCM header plus two 16-bit frames and a bext chunk with text.
        using namespace pulp_test::wav;
        Bytes bext(602u, 0u);
        const std::string description = "MCP parity description";
        std::copy(description.begin(), description.end(), bext.begin());
        Bytes data;
        append_sample(data, std::int16_t{0});
        append_sample(data, std::int16_t{1000});
        const auto bytes =
            make_wav_with_chunks(make_format(1u, 1u, 48'000u, 16u), data, {{"bext", bext}});
        std::ofstream out(wav, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }

    auto compare = [&](const std::string& cli_flags, const std::string& tool_args) {
        const auto cli = exec_with_status(shell_quote(built_cli().string()) + " audio inspect " +
                                          shell_quote(wav.string()) + " --json" + cli_flags);
        REQUIRE(cli.status == 0);
        const auto expected = choc::json::parse(cli.output);
        const auto response = handle_request(tool_call("60", "pulp_audio_file_inspect", tool_args));
        const auto parsed = choc::json::parse(response);
        REQUIRE(parsed["result"].hasObjectMember("structuredContent"));
        // Deep-copy: a view into `parsed` would dangle once the lambda returns.
        choc::value::Value actual(parsed["result"]["structuredContent"]);
        CHECK(choc::json::toString(actual, true) == choc::json::toString(expected, true));
        return actual;
    };
    const auto redacted = compare("", "{\"path\":" + json_string(wav.string()) + "}");
    CHECK(redacted["schema"].getString() == "pulp.audio.file_inspect.v1");
    CHECK(redacted["input"]["name"].getString() == "fixture.wav");
    CHECK_FALSE(redacted["metadata"].hasObjectMember("text"));
    const auto full = compare(" --include-metadata-text --absolute-paths",
                              "{\"path\":" + json_string(wav.string()) +
                                  ",\"include_metadata_text\":true,\"absolute_paths\":true}");
    CHECK(full["input"]["name"].getString() == wav.string());
    CHECK(full["metadata"].hasObjectMember("text"));

    // A tool error from the CLI (exit 1) surfaces as an error, not a document.
    const auto broken = handle_request(
        tool_call("61", "pulp_audio_file_inspect",
                  "{\"path\":" + json_string(wav.string()) + ",\"raw_format\":\"s16\"}"));
    require_contains(broken, "Error: pulp audio inspect failed.");
    require_contains(broken, "--raw requires every one of");
}

TEST_CASE("MCP audio scope validates parameters before shelling out",
          "[mcp][tools][audio][scope]") {
    ScopedCurrentPath cwd(repo_root_path());

    auto zero_frames =
        handle_request(tool_call("61", "pulp_audio_scope", R"JSON({"frames":0})JSON"));
    require_contains(zero_frames, R"JSON("id":61)JSON");
    require_contains(zero_frames, "Error: frames must be a positive integer");

    auto zero_window =
        handle_request(tool_call("62", "pulp_audio_scope", R"JSON({"window":0})JSON"));
    require_contains(zero_window, "Error: window must be a positive integer");

    auto bad_channel =
        handle_request(tool_call("63", "pulp_audio_scope", R"JSON({"channel":-1})JSON"));
    require_contains(bad_channel, "Error: channel must be a non-negative integer");

    auto bad_trigger =
        handle_request(tool_call("64", "pulp_audio_scope", R"JSON({"trigger":"smooth"})JSON"));
    require_contains(bad_trigger, "Error: trigger must be one of none, raw, off, rising-zero");

    auto option_target =
        handle_request(tool_call("65", "pulp_audio_scope", R"JSON({"target":"--watch"})JSON"));
    require_contains(option_target,
                     "Error: target must be a standalone target name, not an option");

    auto live_and_offline = handle_request(
        tool_call("67", "pulp_audio_scope", R"JSON({"target":"Demo","input_wav":"in.wav"})JSON"));
    require_contains(live_and_offline, "Error: target and input_wav are mutually exclusive");

    auto png_without_offline =
        handle_request(tool_call("68", "pulp_audio_scope", R"JSON({"png_path":"scope.png"})JSON"));
    require_contains(png_without_offline, "Error: png_path is only supported with input_wav");
    REQUIRE(option_target.find("Unknown tool") == std::string::npos);
}

TEST_CASE("MCP build and test handlers quote project paths and filters", "[mcp][tools][shell]") {
#if defined(_WIN32)
    SKIP("PATH-injected POSIX fake tools are only used on non-Windows");
#else
    TempDir scratch;
    const auto project = scratch.path / "Project With Spaces";
    std::filesystem::create_directories(project / "core");
    std::filesystem::create_directories(project / "build");
    std::ofstream(project / "CMakeLists.txt") << "project(FakePulp VERSION 1.2.3)\n";

    TempDir fake_bin;
    make_fake_command(fake_bin.path, "cmake", "fake-cmake");
    make_fake_command(fake_bin.path, "ctest", "fake-ctest");
    make_fake_governed_build(project);
    const char* old_path = std::getenv("PATH");
    ScopedEnvVar path_env("PATH", fake_bin.path.string() + ":" + (old_path ? old_path : ""));
    ScopedCurrentPath cwd(project);
    const auto canonical_build = normalize_path(project / "build").string();

    auto build_response = handle_request(tool_call("41", "pulp_build"));
    require_contains(build_response, R"JSON("id":41)JSON");
    require_contains(build_response, "fake-cmake [--build] [" + canonical_build + "]");
    REQUIRE(build_response.find("[Project]") == std::string::npos);
    REQUIRE(build_response.find("[With]") == std::string::npos);
    REQUIRE(build_response.find("[Spaces/build]") == std::string::npos);

    auto test_response =
        handle_request(tool_call("42", "pulp_test", R"JSON({"filter":"MCP protocol's edge"})JSON"));
    require_contains(test_response, R"JSON("id":42)JSON");
    require_contains(test_response, "fake-ctest [--test-dir] [" + canonical_build + "]");
    require_contains(test_response, "[--output-on-failure] [-R] [MCP protocol's edge]");
    REQUIRE(test_response.find("[MCP] [protocol") == std::string::npos);
#endif
}

TEST_CASE("MCP docs_search and create quote user arguments", "[mcp][tools][shell]") {
#if defined(_WIN32)
    SKIP("POSIX fake script assertions are only used on non-Windows");
#else
    TempDir scratch;
    const auto project = scratch.path / "Project With Spaces";
    std::filesystem::create_directories(project / "core");
    std::filesystem::create_directories(project / "tools");
    std::ofstream(project / "CMakeLists.txt") << "project(FakePulp VERSION 1.2.3)\n";
    make_fake_pulp_cli(project);

    const auto create_project = project / "tools" / "create-project.py";
    {
        std::ofstream script(create_project);
        script << "#!/usr/bin/env python3\n"
               << "import sys\n"
               << "print('fake-create' + ''.join(f' [{arg}]' for arg in sys.argv[1:]))\n";
    }

    ScopedCurrentPath cwd(project);

    auto docs_search = handle_request(
        tool_call("43", "pulp_docs_search", R"JSON({"query":"gain staging's guide"})JSON"));
    require_contains(docs_search, R"JSON("id":43)JSON");
    require_contains(docs_search, "fake-pulp [docs] [search] [gain staging's guide]");
    REQUIRE(docs_search.find("[gain] [staging") == std::string::npos);

    auto kit_validate = handle_request(
        tool_call("45", "pulp_kit_validate",
                  R"JSON({"path":"fixtures/packages/basic ui's kit","strict":true})JSON"));
    require_contains(kit_validate, R"JSON("id":45)JSON");
    require_contains(
        kit_validate,
        "fake-pulp [kit] [validate] [fixtures/packages/basic ui's kit] [--json] [--strict]");
    REQUIRE(kit_validate.find("[fixtures/packages/basic] [ui") == std::string::npos);

    auto kit_umbrella = handle_request(tool_call(
        "48", "pulp_kit",
        R"JSON({"subcommand":"validate","path":"fixtures/packages/basic ui's kit"})JSON"));
    require_contains(kit_umbrella, R"JSON("id":48)JSON");
    require_contains(kit_umbrella,
                     "fake-pulp [kit] [validate] [fixtures/packages/basic ui's kit] [--json]");

    auto kit_preview_alias = handle_request(
        tool_call("52", "pulp_kit",
                  R"JSON({"subcommand":"preview","path":"fixtures/packages/basic ui's kit"})JSON"));
    require_contains(kit_preview_alias, R"JSON("id":52)JSON");
    require_contains(kit_preview_alias,
                     "Error: use kit plan; preview is reserved for content compatibility checks");
    REQUIRE(kit_preview_alias.find("[kit] [plan]") == std::string::npos);

    auto kit_inspect = handle_request(tool_call(
        "46", "pulp_kit_inspect", R"JSON({"path":"fixtures/packages/basic ui's kit"})JSON"));
    require_contains(kit_inspect, R"JSON("id":46)JSON");
    require_contains(kit_inspect,
                     "fake-pulp [kit] [inspect] [fixtures/packages/basic ui's kit] [--json]");

    auto kit_plan = handle_request(
        tool_call("49", "pulp_kit_plan", R"JSON({"path":"fixtures/packages/basic ui's kit"})JSON"));
    require_contains(kit_plan, R"JSON("id":49)JSON");
    require_contains(kit_plan,
                     "fake-pulp [kit] [plan] [fixtures/packages/basic ui's kit] [--project]");
    require_contains(kit_plan, "[--json]");
    REQUIRE(kit_plan.find("[fixtures/packages/basic] [ui") == std::string::npos);

    auto kit_verify = handle_request(tool_call(
        "50", "pulp_kit_verify", R"JSON({"path":"fixtures/packages/basic ui's kit"})JSON"));
    require_contains(kit_verify, R"JSON("id":50)JSON");
    require_contains(kit_verify,
                     "fake-pulp [kit] [verify] [fixtures/packages/basic ui's kit] [--project]");
    require_contains(kit_verify, "[--json]");
    REQUIRE(kit_verify.find("[fixtures/packages/basic] [ui") == std::string::npos);

    auto kit_verify_screenshots = handle_request(tool_call(
        "51", "pulp_kit_verify",
        R"JSON({"path":"fixtures/packages/basic ui's kit","execute_screenshots":true,"screenshot_backend":"skia","screenshot_output_dir":"artifacts/kit shots"})JSON"));
    require_contains(kit_verify_screenshots, R"JSON("id":51)JSON");
    require_contains(kit_verify_screenshots,
                     "fake-pulp [kit] [verify] [fixtures/packages/basic ui's kit] [--project]");
    require_contains(kit_verify_screenshots,
                     "[--json] [--execute-screenshots] [--screenshot-backend] [skia] "
                     "[--screenshot-output-dir] [artifacts/kit shots]");
    REQUIRE(kit_verify_screenshots.find("[artifacts/kit] [shots]") == std::string::npos);

    auto kit_apply_missing_yes = handle_request(tool_call(
        "54", "pulp_kit_apply", R"JSON({"path":"fixtures/packages/basic ui's kit"})JSON"));
    require_contains(kit_apply_missing_yes, R"JSON("id":54)JSON");
    require_contains(kit_apply_missing_yes, "Error: yes=true is required");

    auto kit_apply = handle_request(
        tool_call("55", "pulp_kit_apply",
                  R"JSON({"path":"fixtures/packages/basic ui's kit","yes":true})JSON"));
    require_contains(kit_apply, R"JSON("id":55)JSON");
    require_contains(kit_apply,
                     "fake-pulp [kit] [apply] [fixtures/packages/basic ui's kit] [--project]");
    require_contains(kit_apply, "[--yes]");
    REQUIRE(kit_apply.find("[fixtures/packages/basic] [ui") == std::string::npos);

    auto kit_remove_missing_yes =
        handle_request(tool_call("56", "pulp_kit_remove", R"JSON({"id":"dev.pulp.fixture"})JSON"));
    require_contains(kit_remove_missing_yes, R"JSON("id":56)JSON");
    require_contains(kit_remove_missing_yes, "Error: yes=true is required");

    auto kit_remove = handle_request(
        tool_call("57", "pulp_kit_remove", R"JSON({"id":"dev.pulp.fixture","yes":true})JSON"));
    require_contains(kit_remove, R"JSON("id":57)JSON");
    require_contains(kit_remove, "fake-pulp [kit] [remove] [dev.pulp.fixture] [--project]");
    require_contains(kit_remove, "[--yes]");

    auto kit_pack = handle_request(tool_call(
        "58", "pulp_kit_pack",
        R"JSON({"path":"fixtures/packages/basic ui's kit","output":"dist/basic ui's kit.pulpkit"})JSON"));
    require_contains(kit_pack, R"JSON("id":58)JSON");
    require_contains(kit_pack, "fake-pulp [kit] [pack] [fixtures/packages/basic ui's kit] [--json] "
                               "[--output] [dist/basic ui's kit.pulpkit]");
    REQUIRE(kit_pack.find("[dist/basic] [ui") == std::string::npos);

    auto kit_publish = handle_request(tool_call(
        "59", "pulp_kit_publish_check",
        R"JSON({"path":"fixtures/packages/basic ui's kit","registry_manifest":"registry/signed manifest's.json"})JSON"));
    require_contains(kit_publish, R"JSON("id":59)JSON");
    require_contains(kit_publish,
                     "fake-pulp [kit] [publish] [fixtures/packages/basic ui's kit] [--dry-run] "
                     "[--json] [--registry-manifest] [registry/signed manifest's.json]");
    REQUIRE(kit_publish.find("[fixtures/packages/basic] [ui") == std::string::npos);

    auto kit_search = handle_request(tool_call(
        "58", "pulp_kit_search",
        R"JSON({"query":"basic ui","root":"fixtures/packages with spaces","kind":"ui-kit","lane":"kit"})JSON"));
    require_contains(kit_search, R"JSON("id":58)JSON");
    require_contains(kit_search, "fake-pulp [kit] [search] [basic ui] [--root] [fixtures/packages "
                                 "with spaces] [--kind] [ui-kit] [--lane] [kit] [--json]");
    REQUIRE(kit_search.find("[basic] [ui]") == std::string::npos);

    auto kit_init = handle_request(tool_call(
        "47", "pulp_kit_init",
        R"JSON({"kind":"ui-kit","id":"dev.pulp.fixture","name":"Fixture UI","dir":"tmp/kit dir","force":true})JSON"));
    require_contains(kit_init, R"JSON("id":47)JSON");
    require_contains(kit_init, "fake-pulp [kit] [init] [--kind] [ui-kit] [--id] [dev.pulp.fixture] "
                               "[--name] [Fixture UI] [--dir] [tmp/kit dir] [--force]");
    REQUIRE(kit_init.find("[Fixture] [UI]") == std::string::npos);

    auto content_validate =
        handle_request(tool_call("59", "pulp_content_validate",
                                 R"JSON({"path":"packs/basic content's pack.pulpcontent"})JSON"));
    require_contains(content_validate, R"JSON("id":59)JSON");
    require_contains(
        content_validate,
        "fake-pulp [content] [validate] [packs/basic content's pack.pulpcontent] [--json]");
    REQUIRE(content_validate.find("[packs/basic] [content") == std::string::npos);

    auto content_umbrella = handle_request(tool_call(
        "60", "pulp_content",
        R"JSON({"subcommand":"validate","path":"packs/basic content's pack.pulpcontent"})JSON"));
    require_contains(content_umbrella, R"JSON("id":60)JSON");
    require_contains(
        content_umbrella,
        "fake-pulp [content] [validate] [packs/basic content's pack.pulpcontent] [--json]");

    auto content_preview = handle_request(tool_call(
        "70", "pulp_content_preview",
        R"JSON({"path":"packs/basic content's pack.pulpcontent","plugin_runtime":"bundles/My Plugin/pulp.plugin-runtime.json","plugin":"dev.pulp fixture"})JSON"));
    require_contains(content_preview, R"JSON("id":70)JSON");
    require_contains(
        content_preview,
        "fake-pulp [content] [preview] [packs/basic content's pack.pulpcontent] [--plugin-runtime] "
        "[bundles/My Plugin/pulp.plugin-runtime.json] [--json] [--plugin] [dev.pulp fixture]");
    REQUIRE(content_preview.find("[My] [Plugin]") == std::string::npos);
    REQUIRE(content_preview.find("[dev.pulp] [fixture]") == std::string::npos);

    auto content_install_missing_yes = handle_request(tool_call(
        "61", "pulp_content_install",
        R"JSON({"path":"packs/basic content's pack.pulpcontent","plugin":"dev.pulp fixture"})JSON"));
    require_contains(content_install_missing_yes, R"JSON("id":61)JSON");
    require_contains(content_install_missing_yes, "Error: yes=true is required");

    auto content_install = handle_request(tool_call(
        "62", "pulp_content_install",
        R"JSON({"path":"packs/basic content's pack.pulpcontent","plugin":"dev.pulp fixture","root":"tmp/content root","yes":true})JSON"));
    require_contains(content_install, R"JSON("id":62)JSON");
    require_contains(content_install,
                     "fake-pulp [content] [install] [packs/basic content's pack.pulpcontent] "
                     "[--plugin] [dev.pulp fixture] [--yes] [--root] [tmp/content root]");
    REQUIRE(content_install.find("[dev.pulp] [fixture]") == std::string::npos);

    auto content_update_missing_yes = handle_request(tool_call(
        "68", "pulp_content_update",
        R"JSON({"path":"packs/basic content's pack.pulpcontent","plugin":"dev.pulp fixture"})JSON"));
    require_contains(content_update_missing_yes, R"JSON("id":68)JSON");
    require_contains(content_update_missing_yes, "Error: yes=true is required");

    auto content_update = handle_request(tool_call(
        "69", "pulp_content_update",
        R"JSON({"path":"packs/basic content's pack.pulpcontent","plugin":"dev.pulp fixture","root":"tmp/content root","yes":true})JSON"));
    require_contains(content_update, R"JSON("id":69)JSON");
    require_contains(content_update,
                     "fake-pulp [content] [update] [packs/basic content's pack.pulpcontent] "
                     "[--plugin] [dev.pulp fixture] [--yes] [--root] [tmp/content root]");
    REQUIRE(content_update.find("[dev.pulp] [fixture]") == std::string::npos);

    auto content_list = handle_request(
        tool_call("63", "pulp_content_list",
                  R"JSON({"plugin":"dev.pulp fixture","root":"tmp/content root"})JSON"));
    require_contains(content_list, R"JSON("id":63)JSON");
    require_contains(content_list, "fake-pulp [content] [list] [--json] [--plugin] [dev.pulp "
                                   "fixture] [--root] [tmp/content root]");

    auto content_rescan = handle_request(
        tool_call("67", "pulp_content_rescan", R"JSON({"root":"tmp/content root"})JSON"));
    require_contains(content_rescan, R"JSON("id":67)JSON");
    require_contains(content_rescan,
                     "fake-pulp [content] [rescan] [--json] [--root] [tmp/content root]");

    auto content_remove_missing_yes = handle_request(
        tool_call("64", "pulp_content_remove",
                  R"JSON({"id":"dev.pulp.content","plugin":"dev.pulp fixture"})JSON"));
    require_contains(content_remove_missing_yes, R"JSON("id":64)JSON");
    require_contains(content_remove_missing_yes, "Error: yes=true is required");

    auto content_remove = handle_request(tool_call(
        "65", "pulp_content_remove",
        R"JSON({"id":"dev.pulp.content","plugin":"dev.pulp fixture","version":"0.1.0","root":"tmp/content root","yes":true})JSON"));
    require_contains(content_remove, R"JSON("id":65)JSON");
    require_contains(content_remove,
                     "fake-pulp [content] [remove] [dev.pulp.content] [--plugin] [dev.pulp "
                     "fixture] [--yes] [--version] [0.1.0] [--root] [tmp/content root]");

    auto content_reveal = handle_request(tool_call(
        "66", "pulp_content_reveal",
        R"JSON({"id":"dev.pulp.content","plugin":"dev.pulp fixture","version":"0.1.0","root":"tmp/content root"})JSON"));
    require_contains(content_reveal, R"JSON("id":66)JSON");
    require_contains(content_reveal,
                     "fake-pulp [content] [reveal] [dev.pulp.content] [--plugin] [dev.pulp "
                     "fixture] [--version] [0.1.0] [--root] [tmp/content root]");

    auto create = handle_request(
        tool_call("44", "pulp_create",
                  R"JSON({"name":"Tape Echo","type":"effect","manufacturer":"ACME Audio"})JSON"));
    require_contains(create, R"JSON("id":44)JSON");
    require_contains(create,
                     "fake-create [Tape Echo] [--type] [effect] [--manufacturer] [ACME Audio]");
    REQUIRE(create.find("[Tape] [Echo]") == std::string::npos);
    REQUIRE(create.find("[ACME] [Audio]") == std::string::npos);
#endif
}

TEST_CASE("MCP docs_check runs the project docs check script", "[mcp][tools][docs]") {
#if defined(_WIN32)
    SKIP("POSIX fake script assertions are only used on non-Windows");
#else
    TempDir scratch;
    const auto project = scratch.path / "Project With Docs Check";
    std::filesystem::create_directories(project / "core");
    std::filesystem::create_directories(project / "tools");
    std::ofstream(project / "CMakeLists.txt") << "project(FakePulp VERSION 1.2.3)\n";

    {
        std::ofstream script(project / "tools" / "check-docs.sh");
        script << "#!/bin/sh\n"
               << "printf 'fake-docs-check [%s]\\n' \"$PWD\"\n";
    }

    ScopedCurrentPath cwd(project);
    auto response = handle_request(tool_call("44", "pulp_docs_check"));
    require_contains(response, R"JSON("id":44)JSON");
    require_contains(response, "fake-docs-check");
    REQUIRE(response.find("Error: not in a Pulp project") == std::string::npos);
#endif
}

TEST_CASE("MCP package workflow preserves inspect plan approve apply gates",
          "[mcp][tools][packages][workflow]") {
#if defined(_WIN32)
    SKIP("POSIX fake script assertions are only used on non-Windows");
#else
    // The workflow's screenshot step uses the project's pulp-screenshot, which
    // only the default mode does; the Vellum mode renders a demo on
    // vellum-app-host (test_mcp_ui_tools.cpp).
    const UiFromVellumOverride default_mode(false);
    TempDir scratch;
    const auto project = scratch.path / "Project";
    const auto bin = scratch.path / "bin";
    const auto log = scratch.path / "package-workflow.log";
    std::filesystem::create_directories(project / "core");
    std::filesystem::create_directories(project / "build" / "tools" / "screenshot");
    std::ofstream(project / "CMakeLists.txt") << "project(FakePulp VERSION 1.2.3)\n";
    std::ofstream(project / "build" / "CMakeCache.txt") << "CMAKE_BUILD_TYPE:STRING=Release\n";
    make_package_workflow_fake_pulp_cli(project, log);
    make_fake_command(bin, "cmake", "fake-cmake");
    make_fake_governed_build(project);
    {
        const auto screenshot = project / "build" / "tools" / "screenshot" / "pulp-screenshot";
        std::ofstream script(screenshot);
        script << "#!/bin/sh\n"
               << "printf 'iVBORfakePackageWorkflowPng'\n";
        script.close();
        std::filesystem::permissions(screenshot,
                                     std::filesystem::perms::owner_exec |
                                         std::filesystem::perms::owner_read |
                                         std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::add);
    }

    const auto previous_path =
        std::getenv("PATH") ? std::string(std::getenv("PATH")) : std::string{};
    ScopedEnvVar path_env("PATH", bin.string() + ":" + previous_path);
    ScopedCurrentPath cwd(project);
    const auto effective_project = std::filesystem::current_path().string();

    auto search = handle_request(
        tool_call("101", "pulp_kit_search",
                  R"JSON({"query":"basic","root":"fixtures/packages","lane":"kit"})JSON"));
    require_contains(search, R"JSON("id":101)JSON");
    require_contains(search, "dev.pulp.fixtures.basic-ui-kit");

    auto inspect = handle_request(tool_call(
        "102", "pulp_kit_inspect", R"JSON({"path":"fixtures/packages/basic-ui-kit"})JSON"));
    require_contains(inspect, R"JSON("id":102)JSON");
    require_contains(inspect, "dev.pulp.fixtures.basic-ui-kit");

    auto plan = handle_request(
        tool_call("103", "pulp_kit_plan", R"JSON({"path":"fixtures/packages/basic-ui-kit"})JSON"));
    require_contains(plan, R"JSON("id":103)JSON");
    require_contains(plan, R"JSON(\"kind\":\"lock-entry\")JSON");

    auto apply_missing_yes = handle_request(
        tool_call("104", "pulp_kit_apply", R"JSON({"path":"fixtures/packages/basic-ui-kit"})JSON"));
    require_contains(apply_missing_yes, "Error: yes=true is required after reviewing the kit plan");

    auto apply = handle_request(
        tool_call("105", "pulp_kit_apply",
                  R"JSON({"path":"fixtures/packages/basic-ui-kit","yes":true})JSON"));
    require_contains(apply, "OK: Applied kit dev.pulp.fixtures.basic-ui-kit");

    auto build = handle_request(tool_call("106", "pulp_build"));
    require_contains(build, "fake-cmake [--build]");

    auto validate = handle_request(tool_call("107", "pulp_validate"));
    require_contains(validate, R"JSON(\"ok\":true)JSON");

    auto screenshot =
        handle_request(tool_call("108", "pulp_screenshot", R"JSON({"demo":true})JSON"));
    require_contains(screenshot, R"JSON("mimeType":"image/png")JSON");
    require_contains(screenshot, "iVBORfakePackageWorkflowPng");

    auto content_validate =
        handle_request(tool_call("109", "pulp_content_validate",
                                 R"JSON({"path":"fixtures/packages/basic-content-pack"})JSON"));
    require_contains(content_validate, "dev.pulp.fixtures.basic-content-pack");

    auto content_preview = handle_request(tool_call(
        "110", "pulp_content_preview",
        R"JSON({"path":"fixtures/packages/basic-content-pack","plugin_runtime":"pulp.plugin-runtime.json","plugin":"dev.pulp.fixtures.content-target"})JSON"));
    require_contains(content_preview, R"JSON(\"requires_restart\":false)JSON");

    auto content_install_missing_yes = handle_request(tool_call(
        "111", "pulp_content_install",
        R"JSON({"path":"fixtures/packages/basic-content-pack","plugin":"dev.pulp.fixtures.content-target"})JSON"));
    require_contains(content_install_missing_yes,
                     "Error: yes=true is required after reviewing the content install target");

    auto content_install = handle_request(tool_call(
        "112", "pulp_content_install",
        R"JSON({"path":"fixtures/packages/basic-content-pack","plugin":"dev.pulp.fixtures.content-target","root":"content-root","yes":true})JSON"));
    require_contains(content_install,
                     "OK: Installed content pack dev.pulp.fixtures.basic-content-pack");

    std::ifstream log_stream(log);
    const std::string log_text((std::istreambuf_iterator<char>(log_stream)),
                               std::istreambuf_iterator<char>());
    require_contains(log_text, "kit search basic --root fixtures/packages --lane kit --json");
    require_contains(log_text, "kit inspect fixtures/packages/basic-ui-kit --json");
    require_contains(log_text, "kit plan fixtures/packages/basic-ui-kit --project " +
                                   effective_project + " --json");
    require_contains(log_text, "kit apply fixtures/packages/basic-ui-kit --project " +
                                   effective_project + " --yes");
    require_contains(log_text, "validate --json");
    require_contains(log_text, "content validate fixtures/packages/basic-content-pack --json");
    require_contains(log_text,
                     "content preview fixtures/packages/basic-content-pack --plugin-runtime "
                     "pulp.plugin-runtime.json --json --plugin dev.pulp.fixtures.content-target");
    require_contains(log_text, "content install fixtures/packages/basic-content-pack --plugin "
                               "dev.pulp.fixtures.content-target --yes --root content-root");
    REQUIRE(log_text.find("kit apply fixtures/packages/basic-ui-kit --project " +
                          effective_project + " --json") == std::string::npos);
#endif
}

// A minimal Pulp project root for pulp_status. Run from the checkout, the
// tool lists core/ and test/ and asks git for the branch, so the test would
// read the whole tree; these cases only need it to find a project.
static std::filesystem::path make_status_project(const std::filesystem::path& dir) {
    std::filesystem::create_directories(dir / "core");
    std::filesystem::create_directories(dir / "test");
    std::ofstream(dir / "CMakeLists.txt") << "project(StatusFixture VERSION 1.0.0)\n";
    return dir;
}

TEST_CASE("MCP status reports import-design defaults", "[mcp][tools]") {
    TempDir home;
    {
        std::ofstream cfg(home.path / "config.toml");
        cfg << "[import_design]\n"
            << "default_mode = 'baked'\n";
    }
    ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
    ScopedEnvVar mode_env("PULP_IMPORT_DESIGN_DEFAULT_MODE", "");
    ScopedEnvVar emit_env("PULP_IMPORT_DESIGN_DEFAULT_EMIT", "");
    TempDir project;
    ScopedCurrentPath cwd(make_status_project(project.path));

    auto response = handle_request(tool_call("21", "pulp_status"));
    require_contains(response,
                     "Import design defaults: --mode baked (config:import_design.default_mode), "
                     "--emit ir-json (implied by config:import_design.default_mode)");
}

TEST_CASE("MCP status quotes project roots before reading Git branch", "[mcp][tools][shell]") {
#if defined(_WIN32)
    SKIP("POSIX shell quoting assertion is only used on non-Windows");
#else
    clear_inherited_git_env(); // never let an inherited GIT_DIR hijack `git -C`
    TempDir scratch;
    const auto project = scratch.path / "Project With Spaces And 'Quotes'";
    std::filesystem::create_directories(project / "core");
    std::filesystem::create_directories(project / "test");
    std::filesystem::create_directories(project / "build");
    std::ofstream(project / "CMakeLists.txt") << "project(FakePulp VERSION 1.2.3)\n";

    REQUIRE(std::system(("git -C " + shell_quote(project.string()) + " init --quiet").c_str()) ==
            0);
    REQUIRE(std::system(("git -C " + shell_quote(project.string()) +
                         " checkout -b mcp-status-quoted-root --quiet")
                            .c_str()) == 0);

    ScopedCurrentPath cwd(project);
    auto response = handle_request(tool_call("37", "pulp_status"));
    require_contains(response, R"JSON("id":37)JSON");
    require_contains(response, "Project With Spaces And 'Quotes'");
    require_contains(response, "Branch: mcp-status-quoted-root");
#endif
}

// Regression: a throwaway temp repo must stay isolated even when the process
// inherited a GIT_DIR/GIT_WORK_TREE pointing at another repo (as happens when
// the suite runs under a git hook). Before the fix, `git -C <temp>` honored the
// inherited GIT_DIR and mutated the WRONG repo — corrupting live worktrees
// during pre-push / shipyard ctest runs.
TEST_CASE("temp-repo git stays isolated despite an inherited GIT_DIR",
          "[mcp][git-isolation][regression]") {
#if defined(_WIN32)
    SKIP("POSIX git-environment isolation assertion is only used on non-Windows");
#else
    // A "sentinel" repo standing in for the source worktree. If isolation
    // breaks, the temp-repo git commands below would land here.
    TempDir sentinel;
    REQUIRE(std::system(
                ("git -C " + shell_quote(sentinel.path.string()) + " init --quiet").c_str()) == 0);
    REQUIRE(std::system(("git -C " + shell_quote(sentinel.path.string()) +
                         " symbolic-ref HEAD refs/heads/sentinel-main")
                            .c_str()) == 0);

    // Simulate the hook environment: export GIT_DIR/GIT_WORK_TREE at the
    // sentinel, exactly what a parent `git` process would inject.
    ScopedEnvVar git_dir("GIT_DIR", (sentinel.path / ".git").string());
    ScopedEnvVar git_work_tree("GIT_WORK_TREE", sentinel.path.string());

    // The code under test: scrub the inherited git environment.
    clear_inherited_git_env();
    REQUIRE(std::getenv("GIT_DIR") == nullptr);
    REQUIRE(std::getenv("GIT_WORK_TREE") == nullptr);

    // Now a temp-repo git op must target the temp repo, not the sentinel.
    TempDir project;
    REQUIRE(std::system(
                ("git -C " + shell_quote(project.path.string()) + " init --quiet").c_str()) == 0);
    REQUIRE(std::system(("git -C " + shell_quote(project.path.string()) +
                         " checkout -b isolated-branch --quiet")
                            .c_str()) == 0);

    // The project's own repo was created and switched (proves the temp-repo
    // git commands actually ran against the temp repo).
    REQUIRE(std::filesystem::exists(project.path / ".git" / "HEAD"));
    // The sentinel repo is untouched: it still has no isolated-branch.
    const int sentinel_has_branch =
        std::system(("git -C " + shell_quote(sentinel.path.string()) +
                     " rev-parse --verify --quiet refs/heads/isolated-branch >/dev/null")
                        .c_str());
    REQUIRE(sentinel_has_branch != 0); // sentinel must NOT have the branch
#endif
}

TEST_CASE("MCP status resolves import-design defaults from config and env",
          "[mcp][tools][import-design]") {
    TempDir project;
    ScopedCurrentPath cwd(make_status_project(project.path));

    SECTION("built-ins stay live and js when no config or env is present") {
        TempDir home;
        ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
        ScopedEnvVar mode_env("PULP_IMPORT_DESIGN_DEFAULT_MODE", "");
        ScopedEnvVar emit_env("PULP_IMPORT_DESIGN_DEFAULT_EMIT", "");

        auto response = handle_request(tool_call("22", "pulp_status"));
        require_contains(response, "Import design defaults: --mode live (built-in)");
        require_contains(response, "--emit js (built-in)");
        REQUIRE(response.find("Import design defaults: invalid") == std::string::npos);
        REQUIRE(response.find("implied by") == std::string::npos);
    }

    SECTION("config emit ir-json implies baked mode") {
        TempDir home;
        {
            std::ofstream cfg(home.path / "config.toml");
            cfg << "# leading comments are ignored\n"
                << "[other]\n"
                << "default_emit = 'js'\n"
                << "[import_design]\n"
                << "default_emit = 'ir-json' # inline comments are ignored\n";
        }
        ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
        ScopedEnvVar mode_env("PULP_IMPORT_DESIGN_DEFAULT_MODE", "");
        ScopedEnvVar emit_env("PULP_IMPORT_DESIGN_DEFAULT_EMIT", "");

        auto response = handle_request(tool_call("23", "pulp_status"));
        require_contains(
            response,
            "Import design defaults: --mode baked (implied by config:import_design.default_emit)");
        require_contains(response, "--emit ir-json (config:import_design.default_emit)");
        REQUIRE(response.find("[other]") == std::string::npos);
        REQUIRE(response.find("Import design defaults: invalid") == std::string::npos);
    }

    SECTION("config baked mode implies ir-json emit") {
        TempDir home;
        {
            std::ofstream cfg(home.path / "config.toml");
            cfg << "[import_design]\n"
                << "default_mode = \"baked\"\n";
        }
        ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
        ScopedEnvVar mode_env("PULP_IMPORT_DESIGN_DEFAULT_MODE", "");
        ScopedEnvVar emit_env("PULP_IMPORT_DESIGN_DEFAULT_EMIT", "");

        auto response = handle_request(tool_call("24", "pulp_status"));
        require_contains(response, "--mode baked (config:import_design.default_mode)");
        require_contains(response, "--emit ir-json (implied by config:import_design.default_mode)");
        REQUIRE(response.find("built-in") == std::string::npos);
        REQUIRE(response.find("Import design defaults: invalid") == std::string::npos);
    }

    SECTION("config emit cpp also implies baked mode") {
        TempDir home;
        {
            std::ofstream cfg(home.path / "config.toml");
            cfg << "[import_design]\n"
                << "default_emit = \"cpp\"\n";
        }
        ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
        ScopedEnvVar mode_env("PULP_IMPORT_DESIGN_DEFAULT_MODE", "");
        ScopedEnvVar emit_env("PULP_IMPORT_DESIGN_DEFAULT_EMIT", "");

        auto response = handle_request(tool_call("25", "pulp_status"));
        require_contains(
            response,
            "Import design defaults: --mode baked (implied by config:import_design.default_emit)");
        require_contains(response, "--emit cpp (config:import_design.default_emit)");
        REQUIRE(response.find("--mode live") == std::string::npos);
        REQUIRE(response.find("Import design defaults: invalid") == std::string::npos);
    }

    SECTION("empty env vars are ignored so config still applies") {
        TempDir home;
        {
            std::ofstream cfg(home.path / "config.toml");
            cfg << "[import_design]\n"
                << "default_mode = 'baked'\n"
                << "default_emit = 'ir-json'\n";
        }
        ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
        ScopedEnvVar mode_env("PULP_IMPORT_DESIGN_DEFAULT_MODE", "");
        ScopedEnvVar emit_env("PULP_IMPORT_DESIGN_DEFAULT_EMIT", "");

        auto response = handle_request(tool_call("26", "pulp_status"));
        require_contains(response, "--mode baked (config:import_design.default_mode)");
        require_contains(response, "--emit ir-json (config:import_design.default_emit)");
        REQUIRE(response.find("env:PULP_IMPORT_DESIGN_DEFAULT_MODE") == std::string::npos);
        REQUIRE(response.find("env:PULP_IMPORT_DESIGN_DEFAULT_EMIT") == std::string::npos);
    }

    SECTION("environment values override config and normalize case") {
        TempDir home;
        {
            std::ofstream cfg(home.path / "config.toml");
            cfg << "[import_design]\n"
                << "default_mode = 'live'\n"
                << "default_emit = 'js'\n";
        }
        ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
        ScopedEnvVar mode_env("PULP_IMPORT_DESIGN_DEFAULT_MODE", "BAKED");
        ScopedEnvVar emit_env("PULP_IMPORT_DESIGN_DEFAULT_EMIT", "CPP");

        auto response = handle_request(tool_call("27", "pulp_status"));
        require_contains(
            response, "Import design defaults: --mode baked (env:PULP_IMPORT_DESIGN_DEFAULT_MODE)");
        require_contains(response, "--emit cpp (env:PULP_IMPORT_DESIGN_DEFAULT_EMIT)");
        REQUIRE(response.find("config:import_design.default_mode") == std::string::npos);
        REQUIRE(response.find("config:import_design.default_emit") == std::string::npos);
    }

    SECTION("environment can explicitly pair live mode with ir-json emit") {
        TempDir home;
        ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
        ScopedEnvVar mode_env("PULP_IMPORT_DESIGN_DEFAULT_MODE", "LIVE");
        ScopedEnvVar emit_env("PULP_IMPORT_DESIGN_DEFAULT_EMIT", "IR-JSON");

        auto response = handle_request(tool_call("28", "pulp_status"));
        require_contains(
            response, "Import design defaults: --mode live (env:PULP_IMPORT_DESIGN_DEFAULT_MODE)");
        require_contains(response, "--emit ir-json (env:PULP_IMPORT_DESIGN_DEFAULT_EMIT)");
        REQUIRE(response.find("implied by") == std::string::npos);
        REQUIRE(response.find("Import design defaults: invalid") == std::string::npos);
    }

    SECTION("environment emit overrides config while config mode still applies") {
        TempDir home;
        {
            std::ofstream cfg(home.path / "config.toml");
            cfg << "[import_design]\n"
                << "default_mode = 'baked'\n"
                << "default_emit = 'ir-json'\n";
        }
        ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
        ScopedEnvVar mode_env("PULP_IMPORT_DESIGN_DEFAULT_MODE", "");
        ScopedEnvVar emit_env("PULP_IMPORT_DESIGN_DEFAULT_EMIT", "js");

        auto response = handle_request(tool_call("34", "pulp_status"));
        require_contains(response, "--mode baked (config:import_design.default_mode)");
        require_contains(response, "--emit js (env:PULP_IMPORT_DESIGN_DEFAULT_EMIT)");
        REQUIRE(response.find("config:import_design.default_emit") == std::string::npos);
        REQUIRE(response.find("implied by") == std::string::npos);
        REQUIRE(response.find("Import design defaults: invalid") == std::string::npos);
        REQUIRE(response.find("ir-json") == std::string::npos);
    }

    SECTION("environment mode overrides config while config emit still applies") {
        TempDir home;
        {
            std::ofstream cfg(home.path / "config.toml");
            cfg << "[import_design]\n"
                << "default_mode = 'baked'\n"
                << "default_emit = 'cpp'\n";
        }
        ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
        ScopedEnvVar mode_env("PULP_IMPORT_DESIGN_DEFAULT_MODE", "live");
        ScopedEnvVar emit_env("PULP_IMPORT_DESIGN_DEFAULT_EMIT", "");

        auto response = handle_request(tool_call("35", "pulp_status"));
        require_contains(response, "--mode live (env:PULP_IMPORT_DESIGN_DEFAULT_MODE)");
        require_contains(response, "--emit cpp (config:import_design.default_emit)");
        REQUIRE(response.find("config:import_design.default_mode") == std::string::npos);
        REQUIRE(response.find("implied by") == std::string::npos);
        REQUIRE(response.find("Import design defaults: invalid") == std::string::npos);
        REQUIRE(response.find("--mode baked") == std::string::npos);
    }

    SECTION("config parser trims section names keys values and inline comments") {
        TempDir home;
        {
            std::ofstream cfg(home.path / "config.toml");
            cfg << "[ import_design ]\n"
                << " default_mode = ' BAKED ' # whitespace is trimmed before validation\n"
                << " default_emit = \" CPP \" # quoted values normalize\n";
        }
        ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
        ScopedEnvVar mode_env("PULP_IMPORT_DESIGN_DEFAULT_MODE", "");
        ScopedEnvVar emit_env("PULP_IMPORT_DESIGN_DEFAULT_EMIT", "");

        auto response = handle_request(tool_call("36", "pulp_status"));
        require_contains(response, "--mode baked (config:import_design.default_mode)");
        require_contains(response, "--emit cpp (config:import_design.default_emit)");
        REQUIRE(response.find("Import design defaults: invalid") == std::string::npos);
        REQUIRE(response.find("#") == std::string::npos);
        REQUIRE(response.find(" BAKED ") == std::string::npos);
        REQUIRE(response.find(" CPP ") == std::string::npos);
    }

    SECTION("environment trims quoted defaults before validation") {
        TempDir home;
        ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
        ScopedEnvVar mode_env("PULP_IMPORT_DESIGN_DEFAULT_MODE", "  'BAKED'  ");
        ScopedEnvVar emit_env("PULP_IMPORT_DESIGN_DEFAULT_EMIT", "  \"CPP\"  ");

        auto response = handle_request(tool_call("29", "pulp_status"));
        require_contains(
            response, "Import design defaults: --mode baked (env:PULP_IMPORT_DESIGN_DEFAULT_MODE)");
        require_contains(response, "--emit cpp (env:PULP_IMPORT_DESIGN_DEFAULT_EMIT)");
        REQUIRE(response.find("Import design defaults: invalid") == std::string::npos);
    }

    SECTION("invalid environment mode reports env source after valid emit") {
        TempDir home;
        {
            std::ofstream cfg(home.path / "config.toml");
            cfg << "[import_design]\n"
                << "default_mode = 'baked'\n"
                << "default_emit = 'ir-json'\n";
        }
        ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
        ScopedEnvVar mode_env("PULP_IMPORT_DESIGN_DEFAULT_MODE", "native");
        ScopedEnvVar emit_env("PULP_IMPORT_DESIGN_DEFAULT_EMIT", "cpp");

        auto response = handle_request(tool_call("30", "pulp_status"));
        require_contains(response,
                         "Import design defaults: invalid (import_design.default_mode must be one "
                         "of: live, baked from env:PULP_IMPORT_DESIGN_DEFAULT_MODE)");
        REQUIRE(response.find("--emit cpp") == std::string::npos);
        REQUIRE(response.find("config:import_design.default_mode") == std::string::npos);
    }

    SECTION("invalid emit reports its source before considering mode") {
        TempDir home;
        ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
        ScopedEnvVar mode_env("PULP_IMPORT_DESIGN_DEFAULT_MODE", "baked");
        ScopedEnvVar emit_env("PULP_IMPORT_DESIGN_DEFAULT_EMIT", "python");

        auto response = handle_request(tool_call("31", "pulp_status"));
        require_contains(response,
                         "Import design defaults: invalid (import_design.default_emit must be one "
                         "of: js, ir-json, cpp from env:PULP_IMPORT_DESIGN_DEFAULT_EMIT)");
        REQUIRE(response.find("--mode baked") == std::string::npos);
        REQUIRE(response.find("--emit") == std::string::npos);
        REQUIRE(response.find("config:") == std::string::npos);
    }

    SECTION("invalid config emit reports config source") {
        TempDir home;
        {
            std::ofstream cfg(home.path / "config.toml");
            cfg << "[import_design]\n"
                << "default_emit = 'python'\n";
        }
        ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
        ScopedEnvVar mode_env("PULP_IMPORT_DESIGN_DEFAULT_MODE", "");
        ScopedEnvVar emit_env("PULP_IMPORT_DESIGN_DEFAULT_EMIT", "");

        auto response = handle_request(tool_call("32", "pulp_status"));
        require_contains(response,
                         "Import design defaults: invalid (import_design.default_emit must be one "
                         "of: js, ir-json, cpp from config:import_design.default_emit)");
        REQUIRE(response.find("--emit python") == std::string::npos);
        REQUIRE(response.find("env:PULP_IMPORT_DESIGN_DEFAULT_EMIT") == std::string::npos);
        REQUIRE(response.find("implied by") == std::string::npos);
    }

    SECTION("invalid mode reports config source when env is absent") {
        TempDir home;
        {
            std::ofstream cfg(home.path / "config.toml");
            cfg << "[import_design]\n"
                << "default_mode = 'native'\n"
                << "default_emit = 'js'\n";
        }
        ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
        ScopedEnvVar mode_env("PULP_IMPORT_DESIGN_DEFAULT_MODE", "");
        ScopedEnvVar emit_env("PULP_IMPORT_DESIGN_DEFAULT_EMIT", "");

        auto response = handle_request(tool_call("33", "pulp_status"));
        require_contains(response,
                         "Import design defaults: invalid (import_design.default_mode must be one "
                         "of: live, baked from config:import_design.default_mode)");
        require_contains(response, "Pulp Project:");
        REQUIRE(response.find("--mode native") == std::string::npos);
        REQUIRE(response.find("env:PULP_IMPORT_DESIGN_DEFAULT_MODE") == std::string::npos);
    }
}

TEST_CASE("MCP validate only passes --all for the explicit all flag", "[mcp][tools][validate]") {
#if defined(_WIN32)
    SKIP("fake extensionless pulp CLI is only executable through popen on POSIX");
#else
    TempDir project;
    std::ofstream(project.path / "CMakeLists.txt") << "project(FakePulp VERSION 1.2.3)\n";
    std::filesystem::create_directories(project.path / "core");
    make_fake_pulp_cli(project.path);

    ScopedCurrentPath cwd(project.path);

    auto default_response = handle_request(tool_call("50", "pulp_validate"));
    require_contains(default_response, R"JSON("id":50)JSON");
    require_contains(default_response, "fake-pulp [validate] [--json]");
    REQUIRE(default_response.find("[--all]") == std::string::npos);

    auto all_response = handle_request(tool_call("51", "pulp_validate", R"JSON({"all":true})JSON"));
    require_contains(all_response, R"JSON("id":51)JSON");
    require_contains(all_response, "fake-pulp [validate] [--json] [--all]");

    auto false_with_other_true =
        handle_request(tool_call("52", "pulp_validate", R"JSON({"all":false,"json":true})JSON"));
    require_contains(false_with_other_true, R"JSON("id":52)JSON");
    require_contains(false_with_other_true, "fake-pulp [validate] [--json]");
    REQUIRE(false_with_other_true.find("[--all]") == std::string::npos);
    REQUIRE(false_with_other_true.find("[--screenshot]") == std::string::npos);

    auto string_true =
        handle_request(tool_call("53", "pulp_validate", R"JSON({"all":"true"})JSON"));
    require_contains(string_true, R"JSON("id":53)JSON");
    require_contains(string_true, "fake-pulp [validate] [--json]");
    REQUIRE(string_true.find("[--all]") == std::string::npos);

    auto screenshot_response =
        handle_request(tool_call("54", "pulp_validate", R"JSON({"screenshot":true})JSON"));
    require_contains(screenshot_response, R"JSON("id":54)JSON");
    require_contains(screenshot_response, "fake-pulp [validate] [--json] [--screenshot]");
    REQUIRE(screenshot_response.find("[--all]") == std::string::npos);

    auto screenshot_false =
        handle_request(tool_call("55", "pulp_validate", R"JSON({"screenshot":false})JSON"));
    require_contains(screenshot_false, R"JSON("id":55)JSON");
    require_contains(screenshot_false, "fake-pulp [validate] [--json]");
    REQUIRE(screenshot_false.find("[--screenshot]") == std::string::npos);
#endif
}

TEST_CASE("MCP audio probe JSON wraps pulp run and returns structured content",
          "[mcp][tools][audio]") {
#if defined(_WIN32)
    SKIP("POSIX fake script assertions are only used on non-Windows");
#else
    TempDir project;
    std::filesystem::create_directories(project.path / "core");
    std::filesystem::create_directories(project.path / "build");
    std::ofstream(project.path / "CMakeLists.txt") << "project(FakePulp VERSION 1.2.3)\n";

    const auto cli = project.path / "build" / "tools" / "cli" / "Release" / "pulp-cpp.exe";
    std::filesystem::create_directories(cli.parent_path());
    {
        std::ofstream script(cli);
        script << "#!/bin/sh\n"
               << "out=''\n"
               << "frames=''\n"
               << "target_seen=false\n"
               << "while [ \"$#\" -gt 0 ]; do\n"
               << "  case \"$1\" in\n"
               << "    \"Special Target\") target_seen=true ;;\n"
               << "    --audio-probe-json) shift; out=\"$1\" ;;\n"
               << "    --frames) shift; frames=\"$1\" ;;\n"
               << "  esac\n"
               << "  shift\n"
               << "done\n"
               << "printf "
                  "'{\"stage\":\"standalone_output_boundary\",\"frames\":%s,\"target_seen\":%s,"
                  "\"callbacks\":7}' \"$frames\" \"$target_seen\" > \"$out\"\n";
    }
    std::filesystem::permissions(cli,
                                 std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);

    ScopedCurrentPath cwd(project.path);
    auto response = handle_request(tool_call("47", "pulp_audio_probe_json",
                                             R"JSON({"target":"Special Target","frames":42})JSON"));
    require_contains(response, R"JSON("id":47)JSON");
    require_contains(response, R"JSON("structuredContent")JSON");
    require_contains(response, R"JSON("stage": "standalone_output_boundary")JSON");
    require_contains(response, R"JSON("frames": 42)JSON");
    require_contains(response, R"JSON("target_seen": true)JSON");
    require_contains(response, R"JSON("callbacks": 7)JSON");
    REQUIRE(response.find("Error:") == std::string::npos);
#endif
}

TEST_CASE("MCP audio scope wraps pulp audio scope and returns structured content",
          "[mcp][tools][audio][scope]") {
#if defined(_WIN32)
    SKIP("POSIX fake script assertions are only used on non-Windows");
#else
    TempDir project;
    std::filesystem::create_directories(project.path / "core");
    std::filesystem::create_directories(project.path / "build");
    std::ofstream(project.path / "CMakeLists.txt") << "project(FakePulp VERSION 1.2.3)\n";

    const auto cli = project.path / "build" / "tools" / "cli" / "Release" / "pulp-cpp.exe";
    std::filesystem::create_directories(cli.parent_path());
    {
        std::ofstream script(cli);
        script << "#!/bin/sh\n"
               << "out=''\n"
               << "frames=''\n"
               << "window=''\n"
               << "trigger=''\n"
               << "channel=''\n"
               << "input_wav=''\n"
               << "png_path=''\n"
               << "target_seen=false\n"
               << "while [ \"$#\" -gt 0 ]; do\n"
               << "  case \"$1\" in\n"
               << "    audio|scope) ;;\n"
               << "    \"Special Target\") target_seen=true ;;\n"
               << "    --input-wav) shift; input_wav=\"$1\" ;;\n"
               << "    --png) shift; png_path=\"$1\"; printf 'PNG' > \"$png_path\" ;;\n"
               << "    --json) shift; out=\"$1\" ;;\n"
               << "    --frames) shift; frames=\"$1\" ;;\n"
               << "    --window) shift; window=\"$1\" ;;\n"
               << "    --trigger) shift; trigger=\"$1\" ;;\n"
               << "    --channel) shift; channel=\"$1\" ;;\n"
               << "  esac\n"
               << "  shift\n"
               << "done\n"
               << "printf "
                  "'{\"schema\":\"pulp.audio.scope.v1\",\"frames\":%s,\"window\":%s,\"trigger\":\"%"
                  "s\",\"channel\":%s,\"target_seen\":%s,\"input_wav\":\"%s\",\"png_path\":\"%s\"}'"
                  " \"$frames\" \"$window\" \"$trigger\" \"$channel\" \"$target_seen\" "
                  "\"$input_wav\" \"$png_path\" > \"$out\"\n";
    }
    std::filesystem::permissions(cli,
                                 std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);

    ScopedCurrentPath cwd(project.path);
    auto response = handle_request(tool_call(
        "66", "pulp_audio_scope",
        R"JSON({"target":"Special Target","frames":42,"window":512,"trigger":"raw","channel":0})JSON"));
    require_contains(response, R"JSON("id":66)JSON");
    require_contains(response, R"JSON("structuredContent")JSON");
    require_contains(response, R"JSON("schema": "pulp.audio.scope.v1")JSON");
    require_contains(response, R"JSON("frames": 42)JSON");
    require_contains(response, R"JSON("window": 512)JSON");
    require_contains(response, R"JSON("trigger": "raw")JSON");
    require_contains(response, R"JSON("channel": 0)JSON");
    require_contains(response, R"JSON("target_seen": true)JSON");
    REQUIRE(response.find("Error:") == std::string::npos);

    const auto png = project.path / "scope.png";
    auto offline = handle_request(tool_call(
        "69", "pulp_audio_scope",
        std::string(
            R"JSON({"input_wav":"tone.wav","window":256,"trigger":"rising-zero","channel":1,"png_path":")JSON") +
            png.string() + R"JSON("})JSON"));
    require_contains(offline, R"JSON("id":69)JSON");
    require_contains(offline, R"JSON("input_wav": "tone.wav")JSON");
    require_contains(offline, std::string(R"JSON("png_path": ")JSON") + png.string());
    REQUIRE(std::filesystem::exists(png));
#endif
}

TEST_CASE("MCP audio probe JSON rejects malformed child output", "[mcp][tools][audio]") {
#if defined(_WIN32)
    SKIP("POSIX fake script assertions are only used on non-Windows");
#else
    TempDir project;
    std::filesystem::create_directories(project.path / "core");
    std::filesystem::create_directories(project.path / "build");
    std::ofstream(project.path / "CMakeLists.txt") << "project(FakePulp VERSION 1.2.3)\n";

    const auto cli = project.path / "build" / "tools" / "cli" / "pulp-cpp";
    std::filesystem::create_directories(cli.parent_path());
    {
        std::ofstream script(cli);
        script << "#!/bin/sh\n"
               << "out=''\n"
               << "while [ \"$#\" -gt 0 ]; do\n"
               << "  if [ \"$1\" = \"--audio-probe-json\" ]; then shift; out=\"$1\"; fi\n"
               << "  shift\n"
               << "done\n"
               << "printf 'not-json' > \"$out\"\n";
    }
    std::filesystem::permissions(cli,
                                 std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);

    ScopedCurrentPath cwd(project.path);
    auto response = handle_request(tool_call("48", "pulp_audio_probe_json"));
    require_contains(response, R"JSON("id":48)JSON");
    require_contains(response, "Error: failed to parse audio probe JSON");
    REQUIRE(response.find(R"JSON("structuredContent")JSON") == std::string::npos);
    REQUIRE(response.find(R"JSON("code":-32601)JSON") == std::string::npos);
#endif
}

TEST_CASE("MCP audio probe JSON reports child runs that write no JSON", "[mcp][tools][audio]") {
#if defined(_WIN32)
    SKIP("POSIX fake script assertions are only used on non-Windows");
#else
    TempDir project;
    std::filesystem::create_directories(project.path / "core");
    std::filesystem::create_directories(project.path / "build");
    std::ofstream(project.path / "CMakeLists.txt") << "project(FakePulp VERSION 1.2.3)\n";

    const auto cli = project.path / "build" / "tools" / "cli" / "pulp-cpp";
    std::filesystem::create_directories(cli.parent_path());
    {
        std::ofstream script(cli);
        script << "#!/bin/sh\n"
               << "printf 'probe script ran without output file\\n'\n";
    }
    std::filesystem::permissions(cli,
                                 std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);

    ScopedCurrentPath cwd(project.path);
    auto response = handle_request(tool_call("55", "pulp_audio_probe_json"));
    require_contains(response, R"JSON("id":55)JSON");
    require_contains(response, "pulp run did not write audio probe JSON");
    require_contains(response, "missing-artifact");
    require_contains(response, R"JSON("isError":true)JSON");
    require_contains(response, "probe script ran without output file");
#endif
}

// pulp #1997 — gap 1: pulp_audio_model_list goes straight through to
// the audio service (no project-root gate), so its routing test lives
// here. The service returns a JSON tool payload regardless of model
// install state — we only assert the envelope shape, not the inner
// model registry contents (which depend on test-time fixture state).
TEST_CASE("MCP pulp_audio_model_list returns the structured tool-payload envelope",
          "[mcp][tools][issue-1997]") {
    auto response = handle_request(tool_call("60", "pulp_audio_model_list"));
    require_contains(response, R"JSON("id":60)JSON");
    // json_tool_payload() always emits both the human "content" array
    // and the machine-parsable "structuredContent" object. Either one
    // missing is a regression in the audio service tool envelope.
    require_contains(response, R"JSON("content")JSON");
    require_contains(response, R"JSON("structuredContent")JSON");
    // Should not be a JSON-RPC error envelope. The audio service may
    // include an inner "error":"" field as part of its model-status
    // payload, so we look for the JSON-RPC -32601 error code rather
    // than the bare "error" key.
    REQUIRE(response.find(R"JSON("code":-32601)JSON") == std::string::npos);
}

TEST_CASE("MCP audio tools return structured diagnostics without a project root",
          "[mcp][tools][audio]") {
    TempDir home;
    ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
    TempDir cwd_dir;
    ScopedCurrentPath cwd(cwd_dir.path);

    auto status = handle_request(tool_call("61", "pulp_audio_model_status"));
    require_contains(status, R"JSON("id":61)JSON");
    require_contains(status, R"JSON("structuredContent")JSON");
    require_contains(status, R"JSON("state_file_found": false)JSON");
    require_contains(status, R"JSON("loadable": false)JSON");
    require_contains(status, "no configured audio model");
    REQUIRE(status.find(R"JSON("code":-32601)JSON") == std::string::npos);

    auto list = handle_request(tool_call("62", "pulp_audio_model_list"));
    require_contains(list, R"JSON("id":62)JSON");
    require_contains(list, R"JSON("structuredContent")JSON");
    require_contains(list, R"JSON("active_model_id": "")JSON");
    require_contains(list, R"JSON("status": "not_installed")JSON");
    require_contains(list, "clap_music_audioset_v1");
    REQUIRE(list.find(R"JSON("code":-32601)JSON") == std::string::npos);

    auto activate = handle_request(tool_call("63", "pulp_audio_model_activate",
                                             R"JSON({"model_id":"definitely_missing_model"})JSON"));
    require_contains(activate, R"JSON("id":63)JSON");
    require_contains(activate, R"JSON("structuredContent")JSON");
    require_contains(activate, R"JSON("ok": false)JSON");
    require_contains(activate, "unknown model_id: definitely_missing_model");
}

TEST_CASE("MCP audio excerpt-find validates request fields through the handler",
          "[mcp][tools][audio]") {
    TempDir home;
    ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
    TempDir temp;
    ScopedCurrentPath cwd(temp.path);
    auto input = temp.path / "input.wav";
    {
        std::ofstream file(input);
        file << "not needed for pre-audio validation";
    }

    auto only_text =
        handle_request(tool_call("64", "pulp_audio_excerpt_find", R"JSON({"text":"texture"})JSON"));
    require_contains(only_text, R"JSON("id":64)JSON");
    require_contains(only_text, "Error: text and input_path are required");
    REQUIRE(only_text.find(R"JSON("structuredContent")JSON") == std::string::npos);

    auto only_input = handle_request(
        tool_call("65", "pulp_audio_excerpt_find",
                  std::string(R"JSON({"input_path":")JSON") + input.string() + R"JSON("})JSON"));
    require_contains(only_input, R"JSON("id":65)JSON");
    require_contains(only_input, "Error: text and input_path are required");

    auto bad_top =
        handle_request(tool_call("66", "pulp_audio_excerpt_find",
                                 std::string(R"JSON({"text":"texture","input_path":")JSON") +
                                     input.string() + R"JSON(","top":0})JSON"));
    require_contains(bad_top, R"JSON("id":66)JSON");
    require_contains(bad_top, R"JSON("structuredContent")JSON");
    require_contains(bad_top, R"JSON("ok": false)JSON");
    require_contains(bad_top, "top and max_candidates_per_file must be >= 1");

    auto bad_window =
        handle_request(tool_call("67", "pulp_audio_excerpt_find",
                                 std::string(R"JSON({"text":"texture","input_path":")JSON") +
                                     input.string() + R"JSON(","window_ms":0})JSON"));
    require_contains(bad_window, R"JSON("id":67)JSON");
    require_contains(bad_window, "window_ms and hop_ms must be >= 1");

    auto unknown_model =
        handle_request(tool_call("68", "pulp_audio_excerpt_find",
                                 std::string(R"JSON({"text":"texture","input_path":")JSON") +
                                     input.string() + R"JSON(","model_id":"missing_model"})JSON"));
    require_contains(unknown_model, R"JSON("id":68)JSON");
    require_contains(unknown_model, R"JSON("query": "texture")JSON");
    require_contains(unknown_model, "unknown model_id: missing_model");
    REQUIRE(unknown_model.find(R"JSON("code":-32601)JSON") == std::string::npos);
}

TEST_CASE("MCP audio read-bundle reports missing bundles as structured content",
          "[mcp][tools][audio]") {
    TempDir home;
    ScopedEnvVar pulp_home("PULP_HOME", home.path.string());
    TempDir temp;

    auto response =
        handle_request(tool_call("69", "pulp_audio_read_bundle",
                                 std::string(R"JSON({"bundle_path":")JSON") +
                                     (temp.path / "missing-bundle").string() + R"JSON("})JSON"));

    require_contains(response, R"JSON("id":69)JSON");
    require_contains(response, R"JSON("structuredContent")JSON");
    require_contains(response, R"JSON("ok": false)JSON");
    require_contains(response, "bundle path does not exist");
    REQUIRE(response.find(R"JSON("code":-32601)JSON") == std::string::npos);
}

TEST_CASE("MCP inspector registry derives methods, capabilities, and descriptions",
          "[mcp][tools][inspect][registry]") {
    using namespace pulp::inspect;
    const auto expected = std::to_array<InspectorMcpToolDescriptor>({
        {"pulp_trace_start", methods::kTraceStartSession},
        {"pulp_trace_stop", methods::kTraceStopSession},
    });

    const auto registry = inspector_mcp_tool_registry();
    REQUIRE(registry.size() == expected.size());
    const auto tools = tools_list_json();
    for (std::size_t i = 0; i < expected.size(); ++i) {
        CAPTURE(i, expected[i].name, expected[i].method);
        REQUIRE(registry[i].name == expected[i].name);
        REQUIRE(registry[i].method == expected[i].method);
        REQUIRE(find_inspector_mcp_tool(expected[i].name) == &registry[i]);

        const auto* method = find_inspector_method(registry[i].method);
        REQUIRE(method != nullptr);
        REQUIRE(method->kind == InspectorMethodKind::Request);
        const auto capability = capability_id(method->capability);
        REQUIRE(inspector_mcp_tool_capability(registry[i]) == capability);
        require_contains(tools, "\"name\":\"" + std::string(registry[i].name) +
                                    "\",\"description\":\"Inspector method " +
                                    std::string(registry[i].method) + " (capability " +
                                    std::string(capability) + "). ");
    }
    REQUIRE(find_inspector_mcp_tool("pulp_inspect_dom") == nullptr);

    auto unregistered = tools + R"({"name":"pulp_trace_unregistered","description":""})";
    REQUIRE_FALSE(decorate_inspector_mcp_tool_descriptions(unregistered));
}

TEST_CASE("compare_semver orders pulp version triples", "[mcp][compat][issue-2070]") {
    REQUIRE(compare_semver("0.99.0", "0.100.0") < 0); // 99 < 100 by numeric, not lex
    REQUIRE(compare_semver("0.100.0", "0.99.0") > 0);
    REQUIRE(compare_semver("1.0.0", "1.0.0") == 0);
    REQUIRE(compare_semver("1.0.0", "0.999.999") > 0);
    REQUIRE(compare_semver("0.0.0", "0.0.0") == 0);
    // Unparseable inputs fail open (treated as equal) so a malformed
    // pulp.toml or CMakeLists.txt can't strand a user out of every tool.
    REQUIRE(compare_semver("garbage", "0.99.0") == 0);
    REQUIRE(compare_semver("0.99.0", "not-a-version") == 0);
}

TEST_CASE("min_sdk_for_tool defaults to 0.0.0 for unlisted tools", "[mcp][compat][issue-2070]") {
    // Default for any tool not in TOOL_MIN_SDK_TABLE: no floor. This
    // preserves pre-#2070 behavior — only tools that explicitly opt in
    // get gated.
    REQUIRE(min_sdk_for_tool("pulp_build") == "0.0.0");
    REQUIRE(min_sdk_for_tool("pulp_audio_excerpt_find") == "0.0.0");
    REQUIRE(min_sdk_for_tool("a_tool_that_does_not_exist") == "0.0.0");
}

TEST_CASE("min_sdk_for_tool reports explicit floors for listed tools", "[mcp][compat]") {
    REQUIRE(min_sdk_for_tool("pulp_audio_render") == "0.513.0");
    REQUIRE(min_sdk_for_tool("pulp_audio_plugin_inspect") == "0.671.0");
}

TEST_CASE("pulp_compat reports versions and tool min_sdk map", "[mcp][compat][issue-2070]") {
    // Run from a project root so resolve_project_sdk_version() finds
    // the in-tree CMakeLists.txt VERSION (the source-tree fallback).
    ScopedCurrentPath cwd(repo_root());

    auto response = handle_request(tool_call("70", "pulp_compat"));
    require_contains(response, R"JSON("id":70)JSON");
    // Build version comes from PULP_MCP_SERVER_VERSION (generated header).
    require_contains(response, std::string(R"JSON("pulp_mcp_version":")JSON") +
                                   PULP_MCP_SERVER_VERSION + R"JSON(")JSON");
    // MCP wire protocol — independent of build version, tracks upstream spec.
    require_contains(response, R"JSON("mcp_protocol_version":"2024-11-05")JSON");
    // Should not be null when invoked from a Pulp project root.
    require_contains(response, R"JSON("project_sdk":")JSON");
    // The tool_min_sdk map MUST be present (even if empty) — clients
    // depend on the field existing so they can iterate it without a
    // null check.
    require_contains(response, R"JSON("tool_min_sdk":)JSON");
    require_contains(response, R"JSON("pulp_audio_render":"0.513.0")JSON");
    require_contains(response, R"JSON("pulp_audio_plugin_inspect":"0.671.0")JSON");
}

TEST_CASE("pulp_audio_render is gated for older pinned project SDKs", "[mcp][compat][audio]") {
    TempDir scratch;
    const auto project = scratch.path / "old-project";
    std::filesystem::create_directories(project / "core");
    std::ofstream(project / "CMakeLists.txt") << "cmake_minimum_required(VERSION 3.24)\n"
                                              << "project(OldPulpProject VERSION 0.512.0)\n";

    ScopedCurrentPath cwd(project);
    auto response = handle_request(tool_call(
        "72", "pulp_audio_render", R"JSON({"plugin":"Demo.clap","duration_frames":64})JSON"));
    require_contains(response, R"JSON("id":72)JSON");
    require_contains(response, R"JSON("isError":true)JSON");
    require_contains(response, R"JSON("tool":"pulp_audio_render")JSON");
    require_contains(response, R"JSON("required_sdk":"0.513.0")JSON");
    require_contains(response, R"JSON("project_sdk":"0.512.0")JSON");
    require_contains(response, "pulp project bump");
}

TEST_CASE("pulp_compat handles missing project root by emitting null",
          "[mcp][compat][issue-2070]") {
    // Outside any Pulp project — emulate a user running pulp-mcp from a
    // scratch directory (or via the Claude plugin's launcher before
    // it's been pointed at a project).
    TempDir temp;
    ScopedCurrentPath cwd(temp.path);
    auto response = handle_request(tool_call("71", "pulp_compat"));
    // Build + protocol versions still resolve.
    require_contains(response, std::string(R"JSON("pulp_mcp_version":")JSON") +
                                   PULP_MCP_SERVER_VERSION + R"JSON(")JSON");
    require_contains(response, R"JSON("mcp_protocol_version":"2024-11-05")JSON");
    // project_sdk explicitly null so clients can tell "no project"
    // apart from "project pinned to 0.0.0".
    require_contains(response, R"JSON("project_sdk":null)JSON");
}

TEST_CASE("compat_error_payload renders an isError result with actionable text",
          "[mcp][compat][issue-2070]") {
    auto body = compat_error_payload("pulp_future_tool", "0.110.0", "0.99.0");
    // isError must be exactly the JSON literal true so MCP clients can
    // branch on it without parsing the content text.
    require_contains(body, R"JSON("isError":true)JSON");
    // structuredContent carries machine-readable fields.
    require_contains(body, R"JSON("error":"sdk_too_old")JSON");
    require_contains(body, R"JSON("tool":"pulp_future_tool")JSON");
    require_contains(body, R"JSON("required_sdk":"0.110.0")JSON");
    require_contains(body, R"JSON("project_sdk":"0.99.0")JSON");
    // Human-readable text mentions both versions and the upgrade path.
    require_contains(body, "0.110.0");
    require_contains(body, "0.99.0");
    require_contains(body, "pulp project bump");
}

TEST_CASE("parse_cmake_project_version extracts VERSION from project()",
          "[mcp][compat][issue-2070]") {
    // Read the active repo's CMakeLists.txt and verify the parser hits
    // a sane semver triple. This is the path resolve_project_sdk_version
    // uses in source-tree mode.
    auto cmake_path = repo_root_path() / "CMakeLists.txt";
    REQUIRE(std::filesystem::exists(cmake_path));
    std::ifstream in(cmake_path);
    std::stringstream buf;
    buf << in.rdbuf();
    const auto version = pulp_mcp::parse_cmake_project_version(buf.str());
    // Must look like x.y.z.
    int dots = 0;
    for (char c : version)
        if (c == '.')
            ++dots;
    INFO("parsed CMakeLists.txt version='" << version << "'");
    REQUIRE(dots == 2);
    REQUIRE_FALSE(version.empty());
}

TEST_CASE("parse_cmake_project_version handles plugin VERSION fallback", "[mcp][compat]") {
    REQUIRE(pulp_mcp::parse_cmake_project_version(
                "cmake_minimum_required(VERSION 3.25)\n"
                "pulp_add_plugin(MyPlugin VERSION \"1.2.3\")\n") == "1.2.3");

    REQUIRE(pulp_mcp::parse_cmake_project_version("pulp_add_plugin(\n"
                                                  "  MyPlugin\n"
                                                  "  FORMAT VST3\n"
                                                  "  VERSION 2.3.4\n"
                                                  ")\n") == "2.3.4");

    REQUIRE(pulp_mcp::parse_cmake_project_version(
                "project(Product VERSION 4.5.6)\n"
                "pulp_add_plugin(MyPlugin VERSION \"1.2.3\")\n") == "4.5.6");

    REQUIRE(pulp_mcp::parse_cmake_project_version("pulp_add_plugin(MyPlugin NAME Only)\n").empty());
    REQUIRE(pulp_mcp::parse_cmake_project_version("pulp_add_plugin(MyPlugin VERSION \"1.2\")\n")
                .empty());
    REQUIRE(pulp_mcp::parse_cmake_project_version("pulp_add_plugin(MyPlugin VERSION \"1.2.3.4\")\n")
                .empty());
    REQUIRE(pulp_mcp::parse_cmake_project_version(
                "pulp_add_plugin(MyPlugin VERSION \"1.2.3-beta\")\n") == "1.2.3");
}

TEST_CASE("compare_semver tolerates metadata and leading zeroes", "[mcp][compat]") {
    REQUIRE(compare_semver("1.2.3-alpha", "1.2.3") == 0);
    REQUIRE(compare_semver("1.2.4+build", "1.2.3") > 0);
    REQUIRE(compare_semver("01.002.0003", "1.2.3") == 0);
    REQUIRE(compare_semver("1.10.0", "1.2.99") > 0);
    REQUIRE(compare_semver("2.0", "1.9.9") == 0);
    REQUIRE(compare_semver("", "1.9.9") == 0);
}

// MCP stdio transport: messages are delimited by newlines and MUST
// NOT contain embedded newlines (per the MCP spec). Pre-fix,
// tools_list_json() returned a multi-line R"JSON(...)" raw string with
// literal `\n` between tool entries — Claude Code would read the first
// line, see an unclosed `[`, and time out with `MCP error -32001:
// Request timed out` on tools/list. This test pins the contract that
// every response body sent on the wire stays on a single line.
TEST_CASE("MCP tools/list response contains no embedded newlines (wire-safe)",
          "[mcp][protocol][issue-2087]") {
    // handle_request itself can produce multi-line bodies (the raw-
    // string sources are multi-line for readability). main()'s
    // compact_for_wire hook strips \n/\r before they hit the wire.
    // This test re-applies that strip and verifies the wire form is
    // single-line + parseable.
    auto strip_newlines = [](std::string s) {
        std::string out;
        out.reserve(s.size());
        for (char c : s)
            if (c != '\n' && c != '\r')
                out += c;
        return out;
    };

    auto initialize_wire =
        strip_newlines(handle_request(R"JSON({"jsonrpc":"2.0","id":1,"method":"initialize"})JSON"));
    auto tools_list_wire =
        strip_newlines(handle_request(R"JSON({"jsonrpc":"2.0","id":2,"method":"tools/list"})JSON"));

    REQUIRE(initialize_wire.find('\n') == std::string::npos);
    REQUIRE(initialize_wire.find('\r') == std::string::npos);
    REQUIRE(tools_list_wire.find('\n') == std::string::npos);
    REQUIRE(tools_list_wire.find('\r') == std::string::npos);

    // Sanity-check the stripped wire body is still well-formed JSON
    // shape (rough — opens/closes braces, contains the tools array).
    REQUIRE(tools_list_wire.front() == '{');
    REQUIRE(tools_list_wire.back() == '}');
    REQUIRE(tools_list_wire.find("\"tools\":[") != std::string::npos);
    REQUIRE(tools_list_wire.find("pulp_build") != std::string::npos);
}

// Canonical trace lifecycle operations fail closed without a control session;
// retired trace utility tools are absent rather than falling back to Inspector.
TEST_CASE("MCP canonical trace lifecycle is default denied", "[mcp][tools][trace]") {
    TempDir temp;
    ScopedCurrentPath cwd(temp.path);

    int id = 90;
#if PULP_MCP_ENABLE_INSPECTOR_CLIENT
    constexpr auto unavailable_code = "control_session_unavailable";
#else
    constexpr auto unavailable_code = "component_unavailable";
#endif

    auto start =
        handle_request(tool_call(std::to_string(id++), "pulp_trace_start",
                                 R"JSON({"categories":["dsp","render"],"ring_mb":32})JSON"));
    require_contains(start, unavailable_code);
    REQUIRE(start.find("Unknown tool") == std::string::npos);

    auto stop = handle_request(tool_call(std::to_string(id++), "pulp_trace_stop"));
    require_contains(stop, unavailable_code);
    REQUIRE(stop.find("Unknown tool") == std::string::npos);

    const auto tools =
        handle_request(R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}})");
    const auto trace_start = tools.find(R"("name":"pulp_trace_start")");
    REQUIRE(trace_start != std::string::npos);
    const auto trace_stop = tools.find(R"("name":"pulp_trace_stop")", trace_start);
    REQUIRE(trace_stop != std::string::npos);
    const auto trace_schema = tools.substr(trace_start, trace_stop - trace_start);
    require_contains(trace_schema, R"("minimum":1)");
    require_contains(trace_schema, R"("maximum":512)");
    REQUIRE(trace_schema.find(R"JSON("session_id":{"type":"string")JSON") == std::string::npos);
    REQUIRE(trace_schema.find(R"JSON("instance_id":{"type":"string")JSON") == std::string::npos);
    REQUIRE(trace_schema.find(R"JSON("publication_id":{"type":"string")JSON") == std::string::npos);
    REQUIRE(trace_schema.find(R"("out_path")") == std::string::npos);
    const auto trace_stop_schema =
        tools.substr(trace_stop, tools.find(R"("name":"pulp_minos")", trace_stop) - trace_stop);
    REQUIRE(trace_stop_schema.find(R"JSON("required":[)JSON") == std::string::npos);

    auto query = handle_request(tool_call(std::to_string(id++), "pulp_trace_query",
                                          R"JSON({"sql":"select 1","format":"json"})JSON"));
    require_contains(query, "Unknown tool");

    auto explain = handle_request(tool_call(std::to_string(id++), "pulp_trace_explain",
                                            R"JSON({"question":"why is startup slow?"})JSON"));
    require_contains(explain, "Unknown tool");
}

// Code-shape check that lifecycle tools enter canonical control and removed
// live trace utilities have no registered mapping.
TEST_CASE("MCP pulp_trace_* tools map to expected Trace.* methods", "[mcp][tools][trace]") {
    auto src_path = repo_root_path() / "tools" / "mcp" / "pulp_mcp.cpp";
    REQUIRE(std::filesystem::exists(src_path));

    std::ifstream in(src_path);
    std::stringstream buf;
    buf << in.rdbuf();
    const std::string src = buf.str();

    REQUIRE(src.find("run_control_trace_command") != std::string::npos);
    for (const char* removed : {"pulp_trace_snapshot", "pulp_trace_query", "pulp_trace_explain"}) {
        REQUIRE(src.find(std::string("\"name\":\"") + removed + "\"") == std::string::npos);
    }
}

TEST_CASE("MCP pulp_trace_* tools carry discoverable input schemas", "[mcp][tools][trace]") {
    auto tools = handle_request(R"JSON({"jsonrpc":"2.0","id":98,"method":"tools/list"})JSON");

    // Every trace tool needs a description + an inputSchema object.
    const auto all_trace_tools = {"pulp_trace_start", "pulp_trace_stop"};
    for (const char* tool : all_trace_tools) {
        INFO("trace tool: " << tool);
        std::string name_key = std::string(R"JSON("name":")JSON") + tool + R"JSON(")JSON";
        auto pos = tools.find(name_key);
        REQUIRE(pos != std::string::npos);
        auto window = tools.substr(pos, 900);
        REQUIRE(window.find(R"JSON("description":")JSON") != std::string::npos);
        REQUIRE(window.find(R"JSON("inputSchema":{"type":"object")JSON") != std::string::npos);
    }
}

TEST_CASE("parse_pulp_toml_sdk_version extracts the top-level scalar",
          "[mcp][compat][issue-2070]") {
    // Hand-rolled scanner — confirm the obvious cases and the trap
    // case where another key contains 'sdk_version' as a substring
    // (e.g., min_sdk_version) doesn't poison the result.
    REQUIRE(pulp_mcp::parse_pulp_toml_sdk_version("sdk_version = \"0.99.0\"\n") == "0.99.0");
    REQUIRE(pulp_mcp::parse_pulp_toml_sdk_version("  sdk_version=\"1.2.3\"\n") == "1.2.3");
    REQUIRE(pulp_mcp::parse_pulp_toml_sdk_version("# sdk_version commented out\n").empty());
    // The substring trap: min_sdk_version must NOT be returned as the
    // top-level sdk_version.
    REQUIRE(pulp_mcp::parse_pulp_toml_sdk_version("min_sdk_version = \"0.50.0\"\n").empty());
    // When both are present, the top-level wins.
    REQUIRE(pulp_mcp::parse_pulp_toml_sdk_version(
                "min_sdk_version = \"0.50.0\"\nsdk_version = \"0.99.0\"\n") == "0.99.0");
    // SDK-mode projects generated by `pulp create` put the pin under
    // [pulp]; unrelated section-local sdk_version keys describe something
    // else and must not be accepted.
    REQUIRE(pulp_mcp::parse_pulp_toml_sdk_version("[pulp]\nsdk_version = \"1.2.3\"\n") == "1.2.3");
    REQUIRE(pulp_mcp::parse_pulp_toml_sdk_version(
                "[pulp]\nsdk_version = \"1.2.3\"\n[dependency]\nsdk_version = \"9.9.9\"\n") ==
            "1.2.3");
    REQUIRE(
        pulp_mcp::parse_pulp_toml_sdk_version("[dependency]\nsdk_version = \"9.9.9\"\n").empty());
    REQUIRE(pulp_mcp::parse_pulp_toml_sdk_version(
                "sdk_version = \"1.2.3\"\n[dependency]\nsdk_version = \"9.9.9\"\n") == "1.2.3");
}

TEST_CASE("parse_pulp_toml_sdk_version rejects ambiguous sdk pins", "[mcp][compat]") {
    REQUIRE(
        pulp_mcp::parse_pulp_toml_sdk_version("[pulp.extra]\nsdk_version = \"9.9.9\"\n").empty());
    REQUIRE(pulp_mcp::parse_pulp_toml_sdk_version("sdk_version = '1.2.3'\n").empty());
    REQUIRE(pulp_mcp::parse_pulp_toml_sdk_version("sdk_version = 1.2.3\n").empty());
    REQUIRE(pulp_mcp::parse_pulp_toml_sdk_version("sdk_versionish = \"1.2.3\"\n").empty());
    REQUIRE(pulp_mcp::parse_pulp_toml_sdk_version("sdk_version = \"1.2.3\n").empty());
    REQUIRE(pulp_mcp::parse_pulp_toml_sdk_version(
                "[pulp]\nsdk_version = \"2.3.4\" # generated pin\n") == "2.3.4");
    REQUIRE(pulp_mcp::parse_pulp_toml_sdk_version(
                "[tools]\nsdk_version = \"9.9.9\"\n[pulp]\nsdk_version = \"2.3.4\"\n") == "2.3.4");
}

TEST_CASE("pulp_inspect_pending_requests returns a project's unconsumed queue",
          "[mcp][tools][agent-queue]") {
    namespace fs = std::filesystem;
    auto dir = fs::temp_directory_path() / "pulp_mcp_pending_requests_test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const std::string project = dir.string();
    const std::string path = pulp::inspect::queue_path(project);
    auto args = [&] { return std::string(R"({"project_dir":")") + project + R"("})"; };

    // An absent queue reads as an empty array, never an error.
    auto empty = handle_request(tool_call("80", "pulp_inspect_pending_requests", args()));
    require_contains(empty, R"JSON("jsonrpc":"2.0")JSON");
    require_contains(empty, "[]");

    // Seed one pending + one consumed request; only the pending one comes back.
    pulp::inspect::AgentRequest a;
    a.text = "make it airy";
    a.design = "synth-panel";
    a.created_at = "2026-07-06T18:00:00Z";
    REQUIRE(pulp::inspect::enqueue_to_file(path, a).has_value());
    pulp::inspect::AgentRequest b;
    b.text = "already handled";
    auto id_b = pulp::inspect::enqueue_to_file(path, b);
    REQUIRE(id_b.has_value());
    REQUIRE(pulp::inspect::ack_in_file(path, *id_b));

    auto resp = handle_request(tool_call("81", "pulp_inspect_pending_requests", args()));
    require_contains(resp, "make it airy");
    require_contains(resp, "synth-panel");
    REQUIRE(resp.find("already handled") == std::string::npos); // consumed → filtered

    fs::remove_all(dir, ec);
}

TEST_CASE("MCP audio validation discovery is passive and actionable",
          "[mcp][tools][audio][discovery]") {
    const auto response =
        handle_request(tool_call("72", "pulp_audio_validate", R"({"operation":"list"})"));
    const auto doc = choc::json::parse(response);
    const auto report = doc["result"]["structuredContent"];
    REQUIRE(report["schema"].getString() == "pulp.audio.validate-discovery.v1");
    REQUIRE(report["operations"].size() == 11);
    int paired = 0;
    int cli_only = 0;
    bool found_gate = false;
    for (const auto row : report["operations"]) {
        if (row["mcp"].getBool())
            ++paired;
        else
            ++cli_only;
        if (row["id"].getString() == "gate") {
            found_gate = true;
            CHECK_FALSE(row["mcp"].getBool());
            CHECK(row["next_step"].getString() == "pulp audio validate gate FILE --json");
        }
        CHECK(row["available"].getBool() == report["available"].getBool());
        CHECK_FALSE(row["next_step"].getString().empty());
    }
    CHECK(paired == 6);
    CHECK(cli_only == 5);
    CHECK(found_gate);
    for (const auto& [args, reason] :
         {std::pair{R"({"operation":"list","file":"foo"})",
                    "For discovery pass only operation=list"},
          std::pair{R"({"operation":"list","channel":0})",
                    "For discovery pass only operation=list"},
          std::pair{R"({"operation":"loudness"})", "Pass operation and file as strings"}}) {
        const auto refusal =
            choc::json::parse(handle_request(tool_call("73", "pulp_audio_validate", args)));
        const auto result = refusal["result"];
        CHECK(result["structuredContent"]["exit_code"].get<int>() == 2);
        CHECK(result["structuredContent"]["reason"].getString() == reason);
        CHECK(result["isError"].getBool());
    }
    CHECK_FALSE(doc["result"]["isError"].getWithDefault<bool>(false));
}

TEST_CASE("MCP phase keeps measured failures distinct from missing evidence",
          "[mcp][tools][audio][phase-doctor]") {
    const auto tools = handle_request(R"({"jsonrpc":"2.0","id":4,"method":"tools/list"})");
    require_contains(tools, R"("name":"pulp_audio_validate")");
    require_contains(tools, "frequencies_hz");
    require_contains(tools, "group_delay_expect");

    CliProjectRoot project(built_cli());
    ScopedCurrentPath cwd(project.path());
    using namespace pulp_test::wav;
    const auto write = [](const std::string& path, int onset) {
        Bytes samples;
        for (int i = 0; i < 256; ++i)
            append_sample(samples, static_cast<std::int16_t>(i == onset ? 8192 : 0));
        const auto bytes = make_wav(make_format(1u, 1u, 48000u, 16u), samples);
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
        REQUIRE(out.good());
    };
    write("dry.wav", 9);
    const auto call = [&](const std::string& args, int code) {
        const auto response = handle_request(tool_call("73", "pulp_audio_validate", args));
        INFO(response);
        const auto doc = choc::json::parse(response);
        const auto result = doc["result"];
        CHECK(result["isError"].getWithDefault<bool>(false) == (code != 0));
        REQUIRE(result.hasObjectMember("structuredContent"));
        const auto report = result["structuredContent"];
        CHECK(report["exit_code"].get<int>() == code);
        CHECK(report["available"].getBool() == (code != 2));
        CHECK(report["reason"].getString().empty() == (code == 0));
        const auto text = choc::json::parse(result["content"][0]["text"].getString());
        CHECK(choc::json::toString(text) == choc::json::toString(report));
        return choc::value::Value(report);
    };
    const std::string args =
        R"({"operation":"phase","file":"wet take.wav","reference":"dry.wav","frequencies_hz":[750,3000],"group_delay_expect":7,"group_delay_tolerance":0.01})";
    for (const int onset : {16, 17, -1}) {
        write("wet take.wav", onset);
        const int code = onset < 0 ? 2 : onset == 16 ? 0 : 1;
        const auto report = call(args, code);
        const auto point = report["checkpoints"][1];
        CHECK(point["availability"]["phase_rad"]["available"].getBool() == (code != 2));
        if (code == 2) {
            CHECK_FALSE(point.hasObjectMember("group_delay_samples"));
        } else {
            CHECK(std::abs(point["group_delay_samples"].get<double>() - (onset - 9)) < 1e-7);
        }
    }

    write("wet take.wav", 16);
    const auto fractional =
        R"({"operation":"phase","file":"wet take.wav","reference":"dry.wav","frequencies_hz":[750,3000],"group_delay_expect":7.5})";
    const auto narrow = call(fractional, 1);
    CHECK(narrow["exit_code"].get<int>() == 1);
    const auto wide = call(
        R"({"operation":"phase","file":"wet take.wav","reference":"dry.wav","frequencies_hz":[750,3000],"group_delay_expect":7.5,"group_delay_tolerance":1})",
        0);
    CHECK(wide["exit_code"].get<int>() == 0);
    for (const auto& bad : {R"("channel":0.5)", R"("channel":"0")", R"("group_delay_expet":7)"})
        call(args.substr(0, args.size() - 1) + "," + bad + "}", 2);
    call(R"({"operation":"phase","file":"dry.wav","frequencies_hz":[3000]})", 2);
    call(R"({"operation":"phase","file":"dry.wav","reference":"dry.wav","frequencies_hz":[]})", 2);
    call(R"({"operation":"phase","file":"dry.wav","reference":"dry.wav","frequencies_hz":["750"]})",
         2);
}

TEST_CASE("MCP latency keeps clean, faulted and unmeasurable evidence distinct",
          "[mcp][tools][audio][latency-doctor]") {
    const auto tools = handle_request(R"({"jsonrpc":"2.0","id":4,"method":"tools/list"})");
    require_contains(
        tools, R"("enum":["list","phase","latency","aliasing","sidebands","loudness","compare"])");
    require_contains(tools, "reported_samples");

    CliProjectRoot project(built_cli());
    ScopedCurrentPath cwd(project.path());
    using namespace pulp_test::wav;
    constexpr int frames = 256;
    constexpr int delay = 7;
    Bytes dry_samples, wet_samples;
    for (int i = 0; i < frames; ++i) {
        append_sample(dry_samples, static_cast<std::int16_t>(i == 0 ? 8192 : 0));
        append_sample(wet_samples, static_cast<std::int16_t>(i == delay ? 8192 : 0));
    }
    const auto write = [](const char* path, const Bytes& samples) {
        const auto bytes = make_wav(make_format(1u, 1u, 48000u, 16u), samples);
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
        REQUIRE(out.good());
    };
    write("dry.wav", dry_samples);
    write("wet.wav", wet_samples);

    const auto call = [&](const std::string& args, int code) {
        const auto response = handle_request(tool_call("76", "pulp_audio_validate", args));
        INFO(response);
        const auto doc = choc::json::parse(response);
        const auto result = doc["result"];
        CHECK(result["isError"].getWithDefault<bool>(false) == (code != 0));
        REQUIRE(result.hasObjectMember("structuredContent"));
        const auto report = result["structuredContent"];
        CHECK(report["exit_code"].get<int>() == code);
        CHECK(report["available"].getBool() == (code != 2));
        CHECK(report["reason"].getString().empty() == (code == 0));
        return choc::value::Value(report);
    };

    const auto clean = call(
        R"({"operation":"latency","file":"wet.wav","reference":"dry.wav","latency_policy":"marker","reported_samples":7})",
        0);
    CHECK(clean["measured_samples"].get<int>() == delay);
    CHECK(clean["contract_outcome"].getString() == "satisfied");

    const auto fault = call(
        R"({"operation":"latency","file":"wet.wav","reference":"dry.wav","latency_policy":"marker","reported_samples":6})",
        1);
    CHECK(fault["contract_outcome"].getString() == "violated");

    const auto invalid = call(
        R"({"operation":"latency","file":"wet.wav","reference":"missing.wav","latency_policy":"marker","reported_samples":7})",
        2);
    CHECK_FALSE(invalid["availability"]["measured_samples"]["available"].getBool());
    const auto partial = call(
        R"({"operation":"latency","file":"wet.wav","reference":"dry.wav","latency_policy":"marker"})",
        2);
    CHECK(partial["availability"]["measured_samples"]["available"].getBool());
    CHECK_FALSE(partial["availability"]["reported_samples"]["available"].getBool());
    CHECK(partial["measured_samples"].get<int>() == delay);
    for (const auto* bad : {R"("reported_samples":-1)", R"("reported_samples":0.5)",
                            R"("reported_samples":2147483648)", R"("latency_policy":"other")",
                            R"("group_delay_expect":7)", R"("latency_expect":"7")"}) {
        const auto refused =
            call(std::string(R"({"operation":"latency","file":"wet.wav","reference":"dry.wav",)") +
                     bad + "}",
                 2);
        CHECK_FALSE(refused.hasObjectMember("measured_samples"));
    }
}

TEST_CASE("MCP audio validation dispatches aliasing and sidebands by operation",
          "[mcp][tools][audio][aliasing][sidebands]") {
    const auto tools = handle_request(R"({"jsonrpc":"2.0","id":4,"method":"tools/list"})");
    require_contains(tools, "For every other operation, file is required.");
    require_contains(
        tools, R"("enum":["list","phase","latency","aliasing","sidebands","loudness","compare"])");
    require_contains(tools, "fixed 20 Hz to 20 kHz band");
    require_contains(tools, "sample rate >=40 kHz");

    CliProjectRoot project(built_cli());
    ScopedCurrentPath cwd(project.path());
    using namespace pulp_test::wav;
    const auto write_wav = [](const std::string& path, double sample_rate, int frames,
                              auto sample_at) {
        Bytes samples;
        for (int i = 0; i < frames; ++i) {
            const double value = sample_at(i, sample_rate);
            append_sample(samples, static_cast<std::int16_t>(std::lround(value * 32767.0)));
        }
        const auto bytes =
            make_wav(make_format(1u, 1u, static_cast<std::uint32_t>(sample_rate), 16u), samples);
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
        REQUIRE(out.good());
    };
    write_wav("alias.wav", 48000.0, 48000, [](int i, double rate) {
        return 0.25 * std::sin(2.0 * std::numbers::pi * 4100.0 * i / rate);
    });
    write_wav("sidebands-nyquist.wav", 40000.0, 16384, [](int i, double rate) {
        const double t = static_cast<double>(i) / rate;
        return 0.5 * std::sin(2.0 * std::numbers::pi * 5000.0 * t) +
               0.03125 * ((i & 1) == 0 ? 1.0 : -1.0);
    });
    const auto call = [&](const std::string& args) {
        const auto response = handle_request(tool_call("74", "pulp_audio_validate", args));
        INFO(response);
        const auto doc = choc::json::parse(response);
        REQUIRE(doc["result"].hasObjectMember("structuredContent"));
        return choc::value::Value(doc["result"]["structuredContent"]);
    };
    const auto refused = [&](const std::string& args, std::string_view reason) {
        const auto value = call(args);
        CHECK(value["exit_code"].get<int>() == 2);
        CHECK_FALSE(value["available"].getBool());
        if (!reason.empty())
            CHECK(value["reason"].getString().find(reason) != std::string::npos);
        return value;
    };
    const auto alias =
        call(R"({"operation":"aliasing","file":"alias.wav","fundamental":4100,"harmonics":20})");
    CHECK(alias["exit_code"].get<int>() == 0);
    CHECK(alias["available"].getBool());
    CHECK(alias["num_harmonics"].get<int>() == 20);
    CHECK(alias["availability"]["detection_floor_db"]["available"].getBool());
    const auto nyquist = call(
        R"({"operation":"sidebands","file":"sidebands-nyquist.wav","carrier":5000,"modulation":0,"fft_length":16384,"max_residual_db":-22})");
    CHECK(nyquist["exit_code"].get<int>() == 1);
    CHECK_FALSE(nyquist["passed"].getBool());
    CHECK(std::abs(nyquist["residual_db"].get<double>() - (-21.0721)) < 0.1);

    refused(R"({"operation":"aliasing","file":"alias.wav"})", "fundamental");
    refused(R"({"operation":"sidebands","file":"alias.wav","carrier":4100})", "modulation");
    refused(
        R"({"operation":"aliasing","file":"alias.wav","fundamental":4100,"max_residual_db":-200})",
        "Unknown aliasing option");
    refused(
        R"({"operation":"sidebands","file":"alias.wav","carrier":4100,"modulation":0,"fundamental":10})",
        "Unknown sidebands option");
    refused(R"({"operation":"aliasing","file":"","fundamental":4100})", {});
}

TEST_CASE("MCP audio validate rejects literal numeric underflow",
          "[mcp][tools][audio][phase-doctor]") {
    CliProjectRoot project(built_cli());
    ScopedCurrentPath cwd(project.path());
    using namespace pulp_test::wav;
    const auto write = [](const std::string& path, int onset) {
        Bytes samples;
        for (int i = 0; i < 256; ++i)
            append_sample(samples, static_cast<std::int16_t>(i == onset ? 8192 : 0));
        const auto bytes = make_wav(make_format(1u, 1u, 48000u, 16u), samples);
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
        REQUIRE(out.good());
    };
    write("dry.wav", 9);
    write("wet.wav", 16);

    const auto call = [](const std::string& args) {
        const auto response = handle_request(tool_call("74", "pulp_audio_validate", args));
        INFO(response);
        const auto doc = choc::json::parse(response);
        REQUIRE(doc["result"].hasObjectMember("structuredContent"));
        return choc::value::Value(doc["result"]["structuredContent"]);
    };
    for (const auto literal : {"1e-400", "-1e-400"}) {
        const auto refused = call(
            std::string(
                R"({"operation":"phase","file":"wet.wav","reference":"dry.wav","frequencies_hz":[750],"group_delay_expect":)") +
            literal + "}");
        CHECK(refused["exit_code"].get<int>() == 2);
        CHECK_FALSE(refused["available"].getBool());
        CHECK(refused["reason"].getString().find("underflow") != std::string::npos);
    }
    const auto zero = call(
        R"({"operation":"phase","file":"wet.wav","reference":"dry.wav","frequencies_hz":[750],"group_delay_expect":0})");
    CHECK(zero["exit_code"].get<int>() == 1);
    const auto representable = call(
        R"({"operation":"phase","file":"wet.wav","reference":"dry.wav","frequencies_hz":[750],"group_delay_expect":1e-200})");
    CHECK(representable["exit_code"].get<int>() == 1);

    write("1e-400.wav", 16);
    const auto quoted_path = call(
        R"({"operation":"phase","file":"1e-400.wav","reference":"dry.wav","frequencies_hz":[750]})");
    CHECK(quoted_path["exit_code"].get<int>() == 0);
}

TEST_CASE("MCP advertises comparison on the shared validator", "[mcp][tools][audio][spectral]") {
    const auto list =
        choc::json::parse(handle_request(R"({"jsonrpc":"2.0","id":5,"method":"tools/list"})"));
    const auto contains = [](const auto& array, std::string_view item) {
        for (const auto value : array)
            if (value.getString() == item)
                return true;
        return false;
    };
    int count = 0;
    for (const auto tool : list["result"]["tools"]) {
        if (tool["name"].getString() != "pulp_audio_validate")
            continue;
        ++count;
        const auto schema = tool["inputSchema"];
        const auto required = schema["required"];
        REQUIRE(required.size() == 1);
        CHECK(contains(required, "operation"));
        const auto description = tool["description"].getString();
        CHECK(description.find("For list, pass only operation.") != std::string_view::npos);
        CHECK(description.find("For every other operation, file is required.") !=
              std::string_view::npos);
        const auto props = schema["properties"];
        CHECK(contains(props["operation"]["enum"], "phase"));
        CHECK(contains(props["operation"]["enum"], "compare"));
        CHECK(contains(props["mode"]["enum"], "spectral"));
        CHECK(contains(props["mode"]["enum"], "null"));
        CHECK(props["tolerance"]["type"].getString() == "number");
        CHECK(props["reference"]["type"].getString() == "string");
    }
    REQUIRE(count == 1);
}

TEST_CASE("MCP spectral compare preserves evidence, operand order and threshold",
          "[mcp][tools][audio][spectral]") {
    CliProjectRoot project(built_cli());
    ScopedCurrentPath cwd(project.path());
    using namespace pulp_test::wav;
    const auto write = [](const std::string& path, const std::vector<std::int16_t>& values,
                          unsigned rate = 48000) {
        Bytes samples;
        for (auto value : values)
            append_sample(samples, value);
        const auto bytes = make_wav(make_format(1u, 1u, rate, 16u), samples);
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
        REQUIRE(out.good());
    };
    const auto call = [&](const std::string& args, int code) {
        const auto response = handle_request(tool_call("75", "pulp_audio_validate", args));
        INFO(response);
        const auto doc = choc::json::parse(response);
        const auto result = doc["result"];
        CHECK(result["isError"].getWithDefault<bool>(false) == (code != 0));
        REQUIRE(result.hasObjectMember("structuredContent"));
        const auto report = result["structuredContent"];
        CHECK(report["exit_code"].get<int>() == code);
        CHECK(report["reason"].getString().empty() == (code == 0));
        CHECK(report["available"].getBool() == (code != 2));
        CHECK(report.hasObjectMember("residual_dbfs") == (code != 2));
        const auto text = choc::json::parse(result["content"][0]["text"].getString());
        CHECK(choc::json::toString(text) == choc::json::toString(report));
        return choc::value::Value(report);
    };
    const std::string pair = R"({"operation":"compare","file":"take 2.wav","reference":"ref.wav")";
    const auto spectral = pair + R"(,"mode":"spectral")";
    write("ref.wav", std::vector<std::int16_t>(1000, 16384));
    write("take 2.wav", std::vector<std::int16_t>(1000, 16547));
    for (const auto& [limit, code] :
         std::vector<std::pair<int, int>>{{-40, 0}, {-70, 1}, {-200, 2}, {-201, 2}, {1, 2}}) {
        const auto r = call(spectral + R"(,"tolerance":)" + std::to_string(limit) + "}", code);
        CHECK(r["method"].getString() == "spectral");
        CHECK(r["reference"].getString() == "ref.wav");
        CHECK(r["candidate"].getString() == "take 2.wav");
        CHECK(r["tolerance_dbfs"].get<double>() == limit);
        if (code != 2)
            CHECK(std::abs(r["residual_dbfs"].get<double>() - 20 * std::log10(163.0 / 32768)) <
                  1e-9);
    }
    for (const auto* invalid : {R"(,"tolerance":"abc"})", R"(,"tolerance":false})",
                                R"(,"frequencies_hz":[750]})", R"(,"channel":0})"})
        call(spectral + invalid, 2);
    call(pair + R"(,"mode":"unknown"})", 2);
    call(R"({"operation":"compare","file":"take 2.wav"})", 2);
    call(R"({"operation":"compare","reference":"ref.wav"})", 2);

    for (const bool impulse : {true, false}) {
        std::vector<std::int16_t> a(impulse ? 1000 : 1024), b(a.size());
        if (impulse) {
            a.front() = b.back() = 16384;
        } else {
            for (std::size_t i = 0; i < a.size(); i += 4) {
                a[i] = b[i + 1] = 16384;
                a[i + 2] = b[i + 3] = -16384;
            }
        }
        write("ref.wav", a);
        write("take 2.wav", b);
        const auto spectrum = call(spectral + "}", 0);
        CHECK(spectrum["residual_dbfs"].get<double>() < -180);
        const auto null = call(pair + "}", 1);
        CHECK(null["method"].getString() == "null");
        CHECK(std::abs(null["residual_dbfs"].get<double>() + 6.020599913279624) < 1e-10);
    }
    write("ref.wav", {8192, 0});
    write("take 2.wav", {8192, 0, 0});
    std::filesystem::resize_file("take 2.wav", std::filesystem::file_size("take 2.wav") - 2);
    call(spectral + "}", 2);
    write("ref.wav", {0, 0});
    write("take 2.wav", {0, 0});
    const auto silent = call(spectral + "}", 2);
    CHECK_FALSE(silent["channels"][0].hasObjectMember("magnitude_difference_dbfs"));
    CHECK_FALSE(silent["availability"]["residual_dbfs"]["available"].getBool());
    write("take 2.wav", {16384, 0}, 44100);
    call(spectral + "}", 2);
    std::ofstream("take 2.wav") << "invalid WAV";
    call(spectral + "}", 2);
}

TEST_CASE("MCP render accepts offline stimulus requests outside a source tree",
          "[mcp][tools][audio][phase-doctor]") {
    TempDir folder;
    ScopedCurrentPath cwd(folder.path);
    // Stop before host loading. An installed MCP has no checkout to discover.
    const auto response = handle_request(tool_call(
        "74", "pulp_audio_render", R"({"plugin":"unused.clap","input_signal":"impulse:0"})"));
    require_contains(response, "exactly one of duration_ms / duration_frames");
}

TEST_CASE("MCP loudness uses one operation route and preserves CLI evidence",
          "[mcp][tools][audio][loudness-doctor]") {
    const auto tools = handle_request(R"({"jsonrpc":"2.0","id":4,"method":"tools/list"})");
    require_contains(tools, R"("name":"pulp_audio_validate")");
    require_contains(
        tools, R"("enum":["list","phase","latency","aliasing","sidebands","loudness","compare"])");
    require_contains(tools, "integrated_lufs_max");

    CliProjectRoot project(built_cli());
    ScopedCurrentPath cwd(project.path());
    using namespace pulp_test::wav;
    const auto write_capture = [](const char* name, std::size_t frames) {
        constexpr std::size_t rate = 48000;
        const double loud = std::pow(10.0, -12.0 / 20.0);
        const double quiet = std::pow(10.0, -33.0 / 20.0);
        Bytes samples;
        samples.reserve(frames * sizeof(float));
        for (std::size_t i = 0; i < frames; ++i) {
            const auto level = i < 6 * rate ? loud : quiet;
            const auto sample = level * std::sin(2.0 * std::numbers::pi * 1000.0 * i / rate);
            append_sample(samples, static_cast<float>(sample));
        }
        const auto bytes = make_wav(make_format(3u, 1u, rate, 32u), samples);
        std::ofstream out(name, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
        REQUIRE(out.good());
    };

    const auto call = [&](const std::string& args, int code) {
        const auto response = handle_request(tool_call("75", "pulp_audio_validate", args));
        INFO(response);
        const auto doc = choc::json::parse(response);
        const auto result = doc["result"];
        CHECK(result["isError"].getWithDefault<bool>(false) == (code != 0));
        REQUIRE(result.hasObjectMember("structuredContent"));
        const auto report = result["structuredContent"];
        CHECK(report["exit_code"].get<int>() == code);
        CHECK(report["available"].getBool() == (code != 2));
        CHECK(report["reason"].getString().empty() == (code == 0));
        const auto text = choc::json::parse(result["content"][0]["text"].getString());
        CHECK(choc::json::toString(text) == choc::json::toString(report));
        return choc::value::Value(report);
    };

    write_capture("capture.wav", 144'000);
    const auto clean = call(R"({"operation":"loudness","file":"capture.wav"})", 0);
    CHECK(clean["analyzer"].getString() == "loudness");
    CHECK(clean["scenario"].getString() == "capture.wav");
    for (const auto field : {"integrated_lufs", "lra_lu", "sample_peak_dbfs", "true_peak_dbtp"})
        CHECK(clean["availability"][field]["available"].getBool());
    const auto failed =
        call(R"({"operation":"loudness","file":"capture.wav","integrated_lufs_max":-40})", 1);
    CHECK_FALSE(failed["limits"]["integrated_lufs_max"]["passed"].getBool());

    write_capture("levels.wav", 864'000);
    const auto step = call(R"({"operation":"loudness","file":"levels.wav","lra_max":15})", 1);
    CHECK(std::abs(step["lra_lu"].get<double>() - 21.0) < 0.02);
    CHECK_FALSE(step["limits"]["lra_max"]["passed"].getBool());
    const auto pass = call(R"({"operation":"loudness","file":"levels.wav","lra_max":22})", 0);
    CHECK(pass["limits"]["lra_max"]["passed"].getBool());
    CHECK(pass["lra_lu"].get<double>() == step["lra_lu"].get<double>());

    write_capture("short.wav", 143'999);
    const auto partial = call(R"({"operation":"loudness","file":"short.wav","lra_max":15})", 2);
    CHECK_FALSE(partial.hasObjectMember("lra_lu"));
    CHECK_FALSE(partial["availability"]["lra_lu"]["available"].getBool());
    CHECK(partial["padded_frames"].getInt64() == 1);
    CHECK(partial["availability"]["integrated_lufs"]["available"].getBool());

    const auto unknown =
        call(R"({"operation":"loudness","file":"capture.wav","frequencies_hz":[750]})", 2);
    CHECK(unknown["reason"].getString().find("Unknown loudness option") != std::string::npos);
    const auto empty_limit =
        call(R"({"operation":"loudness","file":"capture.wav","true_peak_max":""})", 2);
    CHECK(empty_limit["reason"].getString().find("finite numeric value") != std::string::npos);
    call(R"({"operation":"loudness"})", 2);
}

TEST_CASE("MCP audio handlers use the matched installed sibling outside a source tree",
          "[mcp][tools][audio][phase-doctor]") {
#if defined(_WIN32)
    SKIP("fake extensionless pulp-cpp is only executable on POSIX");
#else
    TempDir install;
    const auto bin = install.path / "bin";
    std::filesystem::create_directories(bin);
    const auto mcp = bin / "pulp-mcp";
    const auto sibling = bin / "pulp-cpp";
    {
        std::ofstream script(sibling);
        script
            << "#!/bin/sh\n"
            << "if [ \"$1\" = version ]; then echo 'Pulp SDK version: " << PULP_MCP_SERVER_VERSION
            << "'; exit 0; fi\n"
            << "manifest=''\n"
            << "out=''\n"
            << "prev=''\n"
            << "for arg in \"$@\"; do\n"
            << "  if [ \"$prev\" = \"--manifest\" ]; then manifest=\"$arg\"; fi\n"
            << "  if [ \"$prev\" = \"--out\" ]; then out=\"$arg\"; fi\n"
            << "  prev=\"$arg\"\n"
            << "done\n"
            << "case \"$2\" in\n"
            << "  render) printf '%s\\n' '{\"schema_version\":1,\"source\":\"installed-sibling\"}' "
               "> \"$manifest\"; : > \"$out\" ;;\n"
            << "  validate) printf '%s\\n' "
               "'{\"schema_version\":1,\"exit_code\":0,\"available\":true,\"reason\":\"\","
               "\"analyzer\":\"group_delay\",\"source\":\"installed-sibling\"}' ;;\n"
            << "esac\n"
            << "exit 0\n";
    }
    std::filesystem::permissions(sibling,
                                 std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
    struct ScopedAudioCli {
        explicit ScopedAudioCli(const std::filesystem::path& path) {
            configure_audio_cli_executable(path.string());
        }
        ~ScopedAudioCli() {
            configure_audio_cli_executable("");
        }
    } configured(mcp);

    TempDir folder;
    ScopedCurrentPath cwd(folder.path);
    const ScopedEnvVar no_named_build("PULP_BUILD_DIR", "");
    // This must exercise the production empty-project-root fallback. The
    // staged path supplies only the MCP launch identity, not a pre-resolved CLI.
    REQUIRE(find_project_root().empty());
    const auto render = handle_request(tool_call(
        "90", "pulp_audio_render",
        R"JSON({"plugin":"unused.clap","duration_frames":8,"input_signal":"impulse:0"})JSON"));
    require_contains(render, "installed-sibling");
    REQUIRE(render.find("\"isError\":true") == std::string::npos);

    const auto phase = handle_request(tool_call(
        "91", "pulp_audio_validate",
        R"JSON({"operation":"phase","file":"wet.wav","reference":"dry.wav","frequencies_hz":[750]})JSON"));
    require_contains(phase, "installed-sibling");
    REQUIRE(phase.find("\"isError\":true") == std::string::npos);

    std::filesystem::remove(sibling);
    const auto missing = handle_request(tool_call(
        "92", "pulp_audio_validate",
        R"JSON({"operation":"phase","file":"wet.wav","reference":"dry.wav","frequencies_hz":[750]})JSON"));
    require_contains(missing, "binary-missing");
    require_contains(missing, "was not found");
#endif
}

TEST_CASE("pulp_audio_render preserves a rejected stimulus as a typed measurement error",
          "[mcp][tools][audio][stimuli]") {
    CliProjectRoot project(built_cli());
    ScopedCurrentPath cwd(project.path());
    const auto response = handle_request(tool_call(
        "89", "pulp_audio_render",
        R"JSON({"plugin":"unused.clap","duration_frames":4800,"input_signal":"pink-noise:"})JSON"));
    require_contains(response, R"JSON("isError":true)JSON");
    require_contains(response, R"JSON("exit_code":2)JSON");
    require_contains(response, "invalid --input-signal");
}

TEST_CASE("pulp_audio_render validates its latency arguments before shelling out",
          "[mcp][tools][audio][latency]") {
    // Each guard below returns an actionable arg_error BEFORE the CLI is
    // spawned, so a bad latency request costs nothing and says what is wrong.
    // The proof itself is exercised end-to-end by the CLI shellout tests; what
    // is asserted here is that the MCP surface refuses garbage rather than
    // forwarding it.
    CliProjectRoot project(built_cli());
    ScopedCurrentPath cwd(project.path());
    int id = 90;
    auto call = [&](const char* args) {
        return handle_request(tool_call(std::to_string(id++), "pulp_audio_render", args));
    };

    {
        // The refusals run with a private temp directory, so the assertion below
        // sees only what this tool left behind: a refusal must not leak the
        // private probe directory the tool creates before it reads these args.
        namespace fs = std::filesystem;
        std::error_code ec;
        const auto private_tmp = project.path() / "private-tmp";
        fs::create_directories(private_tmp, ec);
        REQUIRE_FALSE(ec);
#if defined(_WIN32)
        ScopedEnvVar tmp_env("TMP", private_tmp.string());
#else
        ScopedEnvVar tmp_env("TMPDIR", private_tmp.string());
#endif
        REQUIRE(fs::equivalent(fs::temp_directory_path(), private_tmp));

        // A negative tolerance / intrinsic / expected latency is not a delay.
        require_contains(
            call(R"({"plugin":"X.clap","duration_ms":100,"latency":true,"latency_tolerance":-1})"),
            "latency_tolerance must be an integer >= 0");
        require_contains(
            call(R"({"plugin":"X.clap","duration_ms":100,"latency":true,"latency_intrinsic":-5})"),
            "latency_intrinsic must be an integer >= 0");
        require_contains(
            call(R"({"plugin":"X.clap","duration_ms":100,"latency":true,"latency_expect":-2})"),
            "latency_expect must be an integer >= 0");

        std::vector<std::string> left;
        for (const auto& entry : fs::directory_iterator(private_tmp))
            left.push_back(entry.path().filename().string());
        INFO("left in the private temp directory: " << left.size());
        REQUIRE(left.empty());
    }

    // A well-formed latency request reaches the shellout, which assembles the CLI
    // flags. This build's CLI runs and refuses the plugin, because none exists:
    // only a real run of it prints that refusal.
    auto ok = call(R"({"plugin":"X.clap","duration_ms":100,"latency":true,
                       "input_signal":"noise","latency_policy":"delayed-null",
                       "latency_tolerance":0,"latency_expect":512})");
    require_contains(ok, R"JSON("jsonrpc":"2.0")JSON");
    require_contains(ok, "pulp audio render: failed to load 'X.clap'");
}

namespace {

// A Pulp project root with no build tree, so every source-built binary the
// tools look for is absent.
std::filesystem::path make_unbuilt_project(const std::filesystem::path& dir) {
    std::filesystem::create_directories(dir / "core");
    std::ofstream(dir / "CMakeLists.txt") << "project(FakePulp VERSION 1.2.3)\n";
    return dir;
}

// Stage an executable shell script at `path`.
void write_script(const std::filesystem::path& path, const std::string& body) {
    std::filesystem::create_directories(path.parent_path());
    {
        std::ofstream script(path);
        script << "#!/bin/sh\n" << body;
    }
    std::filesystem::permissions(path,
                                 std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
}

} // namespace

TEST_CASE("pulp_screenshot without a bundle refuses a missing pulp-screenshot",
          "[mcp][tools][shell]") {
    // Default mode: a demo renders through the project's pulp-screenshot. In
    // the Vellum mode it renders on vellum-app-host instead (covered in
    // test_mcp_ui_tools.cpp).
    const UiFromVellumOverride default_mode(false);
    TempDir scratch;
    const auto project = make_unbuilt_project(scratch.path / "Project");
    // A configured build dir elsewhere must not stand in for this project's.
    ScopedEnvVar build_dir("PULP_BUILD_DIR", "");
    ScopedCurrentPath cwd(project);

    const auto response =
        handle_request(tool_call("120", "pulp_screenshot", R"JSON({"demo":true})JSON"));
    require_contains(response, R"JSON("isError":true)JSON");
    require_contains(response, R"JSON("code":"binary-missing")JSON");
    require_contains(response, "pulp-screenshot");
    require_contains(response, "vellum-app-host");
    REQUIRE(response.find(R"JSON("type":"image")JSON") == std::string::npos);
}

TEST_CASE("pulp_screenshot without a bundle surfaces a failing run's stderr and status",
          "[mcp][tools][shell]") {
#if defined(_WIN32)
    SKIP("POSIX fake script assertions are only used on non-Windows");
#else
    // Default mode, as above: the demo goes through the project's binary.
    const UiFromVellumOverride default_mode(false);
    TempDir scratch;
    const auto project = make_unbuilt_project(scratch.path / "Project");
    const auto binary = project / "build" / "tools" / "screenshot" / "pulp-screenshot";
    ScopedEnvVar build_dir("PULP_BUILD_DIR", "");
    ScopedCurrentPath cwd(project);

    write_script(binary, "printf 'renderer refused the demo\\n' >&2\nexit 3\n");
    const auto failed =
        handle_request(tool_call("121", "pulp_screenshot", R"JSON({"demo":true})JSON"));
    require_contains(failed, R"JSON("isError":true)JSON");
    require_contains(failed, R"JSON("code":"command-failed")JSON");
    require_contains(failed, R"JSON("exit_code":3)JSON");
    require_contains(failed, "renderer refused the demo");
    REQUIRE(failed.find(R"JSON("type":"image")JSON") == std::string::npos);

    write_script(binary, "exit 0\n");
    const auto silent =
        handle_request(tool_call("122", "pulp_screenshot", R"JSON({"demo":true})JSON"));
    require_contains(silent, R"JSON("isError":true)JSON");
    require_contains(silent, R"JSON("code":"empty-output")JSON");
    REQUIRE(silent.find(R"JSON("type":"image")JSON") == std::string::npos);

    // Positive control: the same staging with a working binary yields the image.
    write_script(binary, "printf 'iVBORfakeScreenshot\\n'\n");
    const auto ok = handle_request(tool_call("123", "pulp_screenshot", R"JSON({"demo":true})JSON"));
    REQUIRE(ok.find(R"JSON("isError":true)JSON") == std::string::npos);
    require_contains(ok, R"JSON("data":"iVBORfakeScreenshot")JSON");
#endif
}

TEST_CASE("MCP CLI-backed tools return typed errors for a missing or failing CLI",
          "[mcp][tools][shell]") {
#if defined(_WIN32)
    SKIP("POSIX fake script assertions are only used on non-Windows");
#else
    TempDir scratch;
    const auto project = make_unbuilt_project(scratch.path / "Project");
    ScopedEnvVar build_dir("PULP_BUILD_DIR", "");
    ScopedCurrentPath cwd(project);

    for (const auto& [id, tool, args] :
         std::vector<std::tuple<std::string, std::string, std::string>>{
             {"130", "pulp_validate", "{}"},
             {"131", "pulp_kit_validate", R"JSON({"path":"kit"})JSON"},
             {"132", "pulp_content_list", "{}"},
             {"133", "pulp_docs_search", R"JSON({"query":"gain"})JSON"},
             {"134", "pulp_audio_probe_json", "{}"}}) {
        INFO(tool);
        const auto response = handle_request(tool_call(id, tool, args));
        require_contains(response, R"JSON("isError":true)JSON");
        require_contains(response, R"JSON("code":"binary-missing")JSON");
    }

    write_script(project / "build" / "tools" / "cli" / "pulp",
                 "printf 'validation report: 2 failures\\n'\n"
                 "printf 'auval not found\\n' >&2\nexit 1\n");
    const auto validate = handle_request(tool_call("135", "pulp_validate"));
    require_contains(validate, R"JSON("isError":true)JSON");
    require_contains(validate, R"JSON("code":"command-failed")JSON");
    require_contains(validate, R"JSON("exit_code":1)JSON");
    require_contains(validate, "validation report: 2 failures");
    require_contains(validate, "auval not found");

    write_script(project / "build" / "tools" / "cli" / "pulp", "printf '{\"ok\":true}'\n");
    const auto passing = handle_request(tool_call("136", "pulp_validate"));
    REQUIRE(passing.find(R"JSON("isError":true)JSON") == std::string::npos);
    require_contains(passing, R"JSON(\"ok\":true)JSON");
#endif
}
