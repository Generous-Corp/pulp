// cli_delegate.cpp - Helper delegation for the Pulp CLI

#include "cli_common.hpp"
#include "json_writer.hpp"

#include <algorithm>
#include <choc/text/choc_JSON.h>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <pulp/runtime/crypto.hpp>
#include <sstream>
#include <utility>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace {

HANDLE inheritable_stdio_handle(DWORD std_handle, DWORD null_access) {
    const auto source = GetStdHandle(std_handle);
    HANDLE inherited = INVALID_HANDLE_VALUE;
    if (source != nullptr && source != INVALID_HANDLE_VALUE) {
        if (DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &inherited,
                            0, TRUE, DUPLICATE_SAME_ACCESS)) {
            return inherited;
        }
        return INVALID_HANDLE_VALUE;
    }

    SECURITY_ATTRIBUTES security{};
    security.nLength = sizeof(security);
    security.bInheritHandle = TRUE;
    return CreateFileA("NUL", null_access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

int run_delegate_inheriting_stdio(const fs::path& binary,
                                  const std::vector<std::string>& args) {
    std::string command_line = shell_quote(binary);
    for (const auto& arg : args) command_line += " " + shell_quote(arg);

    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    const auto is_valid = [](HANDLE handle) {
        return handle != nullptr && handle != INVALID_HANDLE_VALUE;
    };
    const auto close_stdio = [&] {
        if (is_valid(startup.hStdInput)) CloseHandle(startup.hStdInput);
        if (is_valid(startup.hStdOutput)) CloseHandle(startup.hStdOutput);
        if (is_valid(startup.hStdError)) CloseHandle(startup.hStdError);
    };
    DWORD stdio_error = ERROR_SUCCESS;
    const auto prepare_stdio = [&](HANDLE& destination, DWORD source, DWORD null_access) {
        destination = inheritable_stdio_handle(source, null_access);
        if (is_valid(destination)) return true;
        stdio_error = GetLastError();
        return false;
    };
    if (!prepare_stdio(startup.hStdInput, STD_INPUT_HANDLE, GENERIC_READ) ||
        !prepare_stdio(startup.hStdOutput, STD_OUTPUT_HANDLE, GENERIC_WRITE) ||
        !prepare_stdio(startup.hStdError, STD_ERROR_HANDLE, GENERIC_WRITE)) {
        close_stdio();
        std::cerr << "Error: could not prepare delegated standard streams"
                  << " (Windows error " << stdio_error << ")\n";
        return 127;
    }

    PROCESS_INFORMATION process{};
    const auto executable = binary.string();
    if (!CreateProcessA(executable.c_str(), command_line.data(), nullptr, nullptr,
                        TRUE, 0, nullptr, nullptr, &startup, &process)) {
        const auto error = GetLastError();
        close_stdio();
        std::cerr << "Error: could not launch " << executable
                  << " (Windows error " << error << ")\n";
        return 127;
    }
    close_stdio();

    CloseHandle(process.hThread);
    if (WaitForSingleObject(process.hProcess, INFINITE) == WAIT_FAILED) {
        const auto error = GetLastError();
        std::cerr << "Error: could not wait for " << executable
                  << " (Windows error " << error << ")\n";
        CloseHandle(process.hProcess);
        return 1;
    }

    DWORD exit_code = 1;
    if (!GetExitCodeProcess(process.hProcess, &exit_code)) {
        const auto error = GetLastError();
        std::cerr << "Error: could not read the exit status for " << executable
                  << " (Windows error " << error << ")\n";
        exit_code = 1;
    }
    CloseHandle(process.hProcess);
    return static_cast<int>(exit_code);
}

}  // namespace
#endif

int delegate_to_python_script(const fs::path& relative_script,
                              const std::vector<std::string>& args) {
    auto root = require_project_root();
    if (!root) return 1;
    auto script = *root / relative_script;
    if (!fs::exists(script)) {
        std::cerr << "Error: script not found at " << script.string() << "\n";
        return 1;
    }
    std::string cmd = "python3 " + shell_quote(script);
    for (auto& arg : args) cmd += " " + shell_quote(arg);
    return run(cmd);
}

namespace {

struct BuildBinaryLookup {
    fs::path binary;
    std::vector<fs::path> candidates;
    fs::path project_root;
};

BuildBinaryLookup lookup_build_binary(const fs::path& relative_binary) {
    // pulp #-friction-1+#-friction-2 - delegate lookup must NOT require
    // cwd to be inside a Pulp project. Sibling binaries (pulp-import-design,
    // pulp-design-debug) live next to the CLI binary itself, so we can
    // resolve them from argv[0] alone. Only fall back to the project root
    // when the self-path lookup misses (e.g. when an installed `pulp` is
    // dispatching to a build dir).
    std::vector<fs::path> candidates;
    auto add_candidate = [&](fs::path path) {
        path = platform_executable(std::move(path));
        for (const auto& existing : candidates) {
            if (existing == path) return;
        }
        candidates.push_back(std::move(path));
    };
    auto is_config_dir = [](const fs::path& name) {
        const auto text = name.string();
        return text == "Release" || text == "Debug" ||
               text == "RelWithDebInfo" || text == "MinSizeRel";
    };
    auto add_build_candidates = [&](const fs::path& build_dir,
                                    const std::string& preferred_config = {}) {
        if (build_dir.empty()) return;

        add_candidate(build_dir / relative_binary);

        const auto parent = relative_binary.parent_path();
        const auto leaf = relative_binary.filename();
        std::vector<std::string> configs;
        auto add_config = [&](std::string config) {
            if (config.empty()) return;
            if (std::find(configs.begin(), configs.end(), config) != configs.end()) {
                return;
            }
            configs.push_back(std::move(config));
        };
        add_config(preferred_config);
        add_config("Release");
        add_config("RelWithDebInfo");
        add_config("Debug");
        add_config("MinSizeRel");
        for (const auto& config : configs) {
            add_candidate(build_dir / parent / config / leaf);
        }
    };

    // Dev/CI builds can use matrix-scoped build directories such as
    // build-linux or build-macos. Resolve sibling helper binaries from the
    // running CLI's build tree before falling back to the legacy build/ path.
    auto self = current_executable_path();
    if (!self.empty()) {
        auto cli_dir = self.parent_path();
        std::string preferred_config;
        if (is_config_dir(cli_dir.filename())) {
            preferred_config = cli_dir.filename().string();
            cli_dir = cli_dir.parent_path();
        }
        // Release archives install delegate helpers beside `pulp`.
        add_candidate(cli_dir / relative_binary.filename());
        auto tools_dir = cli_dir.parent_path();
        auto build_dir = tools_dir.parent_path();
        if (cli_dir.filename() == "cli" && tools_dir.filename() == "tools" &&
            !build_dir.empty()) {
            add_build_candidates(build_dir, preferred_config);
        }
    }

    // Project-root-relative paths (and $PULP_BUILD_DIR overrides) are only
    // meaningful when the user is operating inside a Pulp checkout.
    // find_project_root() returns empty when there isn't one; we tolerate
    // that and rely on the self-path candidate above.
    fs::path root = find_project_root();  // empty if outside a project

    if (const char* env = std::getenv("PULP_BUILD_DIR"); env && *env) {
        fs::path build_dir(env);
        if (build_dir.is_relative() && !root.empty()) {
            build_dir = root / build_dir;
        }
        if (!build_dir.is_relative()) {
            add_build_candidates(build_dir);
        }
    }

    if (!root.empty()) {
        add_build_candidates(root / "build");
    }

    fs::path binary;
    for (const auto& candidate : candidates) {
        if (fs::exists(candidate)) {
            binary = candidate;
            break;
        }
    }
    return {std::move(binary), std::move(candidates), std::move(root)};
}

} // namespace

fs::path find_build_binary(const fs::path& relative_binary) {
    return lookup_build_binary(relative_binary).binary;
}

int delegate_to_build_binary(const fs::path& relative_binary, const std::vector<std::string>& args,
                             const std::string& prepend_flag) {
    auto lookup = lookup_build_binary(relative_binary);
    const auto& binary = lookup.binary;
    const auto& candidates = lookup.candidates;
    const auto& root = lookup.project_root;
    if (binary.empty()) {
        const auto leaf = fs::path(relative_binary).filename().string();
        std::cerr << "Error: " << leaf << " helper not found.\n";
        std::cerr << "  Looked in:\n";
        for (const auto& c : candidates) {
            std::cerr << "    " << c.string() << "\n";
        }
        std::cerr << "  Fix: from a Pulp checkout, run\n"
                  << "    cmake --build build --target " << leaf << "\n";
        if (root.empty()) {
            std::cerr << "  (cwd is not inside a Pulp project; set PULP_BUILD_DIR or\n"
                      << "  run from a checkout to use a project-relative build dir)\n";
        }
        return 1;
    }

#ifdef _WIN32
    std::vector<std::string> delegated_args;
    if (!prepend_flag.empty()) delegated_args.push_back(prepend_flag);
    delegated_args.insert(delegated_args.end(), args.begin(), args.end());
    return run_delegate_inheriting_stdio(binary, delegated_args);
#else
    std::string cmd = shell_quote(binary);
    if (!prepend_flag.empty()) cmd += " " + prepend_flag;
    for (auto& arg : args) cmd += " " + shell_quote(arg);
    return run(cmd);
#endif
}

#ifndef PULP_VELLUM_PINNED_VERSION
#error "PULP_VELLUM_PINNED_VERSION must name pulp.lock's pinned Vellum version"
#endif

const char* pinned_vellum_version() {
    return PULP_VELLUM_PINNED_VERSION;
}

fs::path bundled_vellum_sdk_root(const fs::path& executable) {
    std::error_code ec;
    const auto exe = fs::canonical(executable, ec);
    if (ec || exe.empty())
        return {};
    const auto expected =
        exe.parent_path().parent_path() / "share" / "pulp" / "vellum-sdk" / pinned_vellum_version();
    // The pinned directory must be itself, not a symlink to somewhere else.
    const auto root = fs::canonical(expected, ec);
    if (ec || root != expected || !fs::is_directory(root, ec))
        return {};
    const auto script = fs::canonical(root / "vellum_cli.py", ec);
    if (ec || script.parent_path() != root || !fs::is_regular_file(script, ec))
        return {};
    return root;
}

fs::path build_tree_vellum_sdk_root(const fs::path& executable) {
    std::error_code ec;
    const auto exe = fs::canonical(executable, ec);
    if (ec || exe.empty())
        return {};
    // A multi-config build puts the CLI one directory further down.
    auto cli_dir = exe.parent_path();
    if (cli_dir.filename() != "cli")
        cli_dir = cli_dir.parent_path();
    if (cli_dir.filename() != "cli" || cli_dir.parent_path().filename() != "tools")
        return {};
    std::ifstream in(cli_dir / "vellum-sdk-root");
    std::string line;
    if (!std::getline(in, line) || line.empty())
        return {};
    const fs::path root(line);
    return fs::is_regular_file(root / "vellum_cli.py", ec) ? root : fs::path{};
}

namespace {

// The Vellum SDK beside this CLI, whichever way it was laid out.
fs::path own_vellum_sdk_root() {
    const auto self = current_executable_path();
    auto root = bundled_vellum_sdk_root(self);
    return root.empty() ? build_tree_vellum_sdk_root(self) : root;
}

void set_child_env(const char* name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

// A bundled archive has no Vellum activation manifest. Check the staging
// receipt from pulp.lock before running the unpacked dispatcher. A project's
// verification level never changes the identity required of the bundle.
std::optional<std::string> import_file(const fs::path& path) {
    constexpr auto limit = 16 * 1024 * 1024;
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec || size > limit || !fs::is_regular_file(path, ec))
        return std::nullopt;
    std::ifstream in(path, std::ios::binary);
    std::string contents(static_cast<std::size_t>(size), '\0');
    if (!in.read(contents.data(), static_cast<std::streamsize>(size)) || in.peek() != EOF)
        return std::nullopt;
    return contents;
}

bool matches_import_archive(const fs::path& sdk) {
    // A Pulp installation puts the manifest beside the versioned SDKs.
    // A developer stage keeps the same bytes in the SDK itself.
    const auto packaged = sdk.parent_path().parent_path() / "vellum-sdk-manifest.txt";
    std::error_code ec;
    const auto manifest = fs::symlink_status(packaged, ec).type() == fs::file_type::not_found
                              ? sdk / "pulp-sdk-manifest.txt"
                              : packaged;
    const auto contents = import_file(manifest);
    if (!contents || pulp::runtime::sha256_hex(*contents) != PULP_VELLUM_IMPORT_MANIFEST)
        return false;
    std::istringstream rows(*contents);
    std::string row;
    if (!std::getline(rows, row) ||
        row != "pulp.vellum-sdk-manifest.v3\t" PULP_VELLUM_IMPORT_DIGEST)
        return false;

    // Check the files the Python and DesignIR dispatchers read, including
    // imports. Other SDK payloads (headers, libraries) belong to staging.
    bool cli = false, dispatcher = false, importer = false, metadata = false;
    while (std::getline(rows, row)) {
        const auto first = row.find('\t');
        const auto last = row.rfind('\t');
        if (first == last)
            return false;
        const auto name = row.substr(last + 1);
        if (name != "metadata.json" && !name.starts_with("design-ir/") &&
            !name.starts_with("node/bin/") &&
            !(name.ends_with(".py") && name.find('/') == std::string::npos))
            continue;
        const auto path = sdk / name;
        if (!fs::is_regular_file(path, ec) || fs::canonical(path, ec) != path ||
            pulp::runtime::sha256_file_hex(path, 256 * 1024 * 1024) !=
                row.substr(first + 1, last - first - 1))
            return false;
        cli |= name == "vellum_cli.py";
        dispatcher |= name == "vellum_backend.py";
        importer |= name == "design-ir/bin/vellum-backend.js";
        metadata |= name == "metadata.json";
    }
    return cli && dispatcher && importer && metadata;
}

fs::path project_lock(fs::path path) {
    if (!path.empty() && *path.begin() == "~") {
#ifdef _WIN32
        const char* home = std::getenv("USERPROFILE");
#else
        const char* home = std::getenv("HOME");
#endif
        if (!home || !*home)
            return {};
        path = fs::path(home) / path.lexically_relative("~");
    }
    std::error_code ec;
    path = fs::absolute(path, ec);
    if (ec)
        return {};
    path = fs::weakly_canonical(path, ec);
    while (!ec && !path.empty()) {
        const auto lock = path / "framework.lock";
        if (fs::is_regular_file(lock, ec))
            return lock;
        if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
            break;
        ec.clear();
        if (path == path.parent_path())
            break;
        path = path.parent_path();
    }
    return {};
}

bool matches_import_artifact(const choc::value::ValueView& artifact) {
    if (!artifact["verified"].isBool() || !artifact["target"].isString() ||
        !artifact.hasObjectMember("sha256") || !artifact.hasObjectMember("sourceCommit"))
        return false;
    if (!artifact["verified"].getBool())
        return artifact["target"].getString() == "local-development" &&
               artifact["sha256"].isVoid() && artifact["sourceCommit"].isVoid();
    return artifact["sha256"].isString() && artifact["sourceCommit"].isString() &&
           artifact["sha256"].getString() == PULP_VELLUM_IMPORT_DIGEST &&
           artifact["sourceCommit"].getString() == PULP_VELLUM_IMPORT_COMMIT &&
           artifact["target"].getString() == PULP_VELLUM_IMPORT_TARGET;
}

int check_archive_import(const fs::path& sdk, const std::vector<std::string>& args) {
    auto end = std::find(args.begin(), args.end(), "--");
    const auto fail = [&](int code, const char* status, const std::string& message) {
        if (std::find(args.begin(), end, "--json") != end) {
            using pulp::cli::json_string;
            std::cout << R"({"schema":"vellum.cli.result.v1","command":"import","ok":false,)"
                      << R"("data":{},"diagnostics":[],"cli_version":)"
                      << json_string(pinned_vellum_version()) << R"(,"status":)"
                      << json_string(status) << R"(,"message":)" << json_string(message) << "}\n";
        } else {
            std::cerr << "pulp import-design: " << message << '\n';
        }
        return code;
    };
    for (const auto* file : {"vellum_backend.py", "design-ir/bin/vellum-backend.js"}) {
        std::error_code ec;
        const auto path = sdk / file;
        if (!fs::is_regular_file(path, ec) || fs::canonical(path, ec) != path)
            return fail(2, "capability_unavailable",
                        "Missing bundled Vellum importer: " + path.string());
    }
    // In an activated install the dispatcher prefers a launcher to the
    // DesignIR package. An unpacked archive must use the checked package.
#ifdef _WIN32
    const auto launcher = sdk / "bin/vellum-import-backend.cmd";
#else
    const auto launcher = sdk / "bin/vellum-import-backend";
#endif
    std::error_code ec;
    if (fs::symlink_status(launcher, ec).type() != fs::file_type::not_found ||
        !matches_import_archive(sdk))
        return fail(3, "invalid_sdk_artifact",
                    "The bundled Vellum importer does not match this Pulp.");
    if (std::find(args.begin(), end, "--help") != end || std::find(args.begin(), end, "-h") != end)
        return 0;

    std::optional<std::string> project;
    for (auto it = args.begin(); it != end; ++it) {
        const auto flag = it->substr(0, it->find('='));
        if (!flag.starts_with("--p") || !std::string_view("--project").starts_with(flag))
            continue;
        if (project || flag != "--project")
            return fail(2, "invalid_arguments", "Specify --project exactly once.");
        if (*it == flag) {
            if (++it == end || it->starts_with("--"))
                return fail(2, "invalid_arguments", "--project requires a directory.");
            project = *it;
        } else {
            project = it->substr(flag.size() + 1);
        }
    }
    if (!project || project->empty())
        return fail(2, "invalid_arguments", "--project requires a directory.");
    if (project->front() == '~' && *fs::path(*project).begin() != "~")
        return fail(2, "invalid_arguments", "Expand the named user's home in --project first.");
    const auto path = project_lock(*project);
    if (path.empty())
        return fail(3, "project_not_found", "No framework.lock found at or above " + *project);
    // The archive dispatcher checks the full project schema and CLI API.
    // Only an activated Vellum install compares the project artifact itself.
    choc::value::Value lock;
    const auto contents = import_file(path);
    if (contents) {
        try {
            lock = choc::json::parse(*contents);
        } catch (const choc::json::ParseError&) {
            return fail(3, "invalid_project_lock", "Invalid project lock: " + path.string());
        } catch (const choc::value::Error&) {
            // Duplicate JSON keys fail when the parser builds the object.
            return fail(3, "invalid_project_lock", "Invalid project lock: " + path.string());
        }
    }
    if (!lock.isObject() || !lock["framework"].isObject() ||
        !lock["framework"]["artifact"].isObject())
        return fail(3, "invalid_project_lock", "Invalid project lock: " + path.string());
    const auto framework = lock["framework"];
    if (!framework["version"].isString())
        return fail(3, "invalid_project_lock", "Missing framework version: " + path.string());
    if (framework["version"].getString() != pinned_vellum_version())
        return fail(3, "sdk_version_mismatch", "The project requires a different Vellum version.");
    if (!matches_import_artifact(framework["artifact"]))
        return fail(3, "sdk_artifact_mismatch",
                    "The project artifact does not match the bundled Vellum SDK.");
    return 0;
}

void print_vellum_install(const std::string& vellum_command) {
    const std::string version = pinned_vellum_version();
    std::cerr << "  This Pulp uses Vellum " << version << ". Install it with:\n"
              << "    bootstrap_dir=\"$(mktemp -d)\"\n"
              << "    gh release download v" << version
              << " --repo Generous-Corp/vellum --pattern install.sh --dir \"$bootstrap_dir\"\n"
              << "    sh \"$bootstrap_dir/install.sh\" --version " << version << "\n"
              << "  then put ~/.local/bin on PATH (or set PULP_VELLUM_CLI) and run: vellum "
              << vellum_command << " ...\n";
}

// The version `vellum --version` reports ("vellum 0.1.7" gives "0.1.7"), or
// empty when the program prints anything else.
std::string reported_vellum_version(const fs::path& program) {
#ifdef _WIN32
    const std::string quiet = " --version 2>nul";
#else
    const std::string quiet = " --version 2>/dev/null";
#endif
    const auto output = exec_output(shell_quote(program) + quiet);
    const std::string prefix = "vellum ";
    if (output.rfind(prefix, 0) != 0 || output.find_first_of("\r\n") != std::string::npos)
        return {};
    return output.substr(prefix.size());
}

} // namespace

VellumCli find_vellum_cli() {
    if (const char* env = std::getenv("PULP_VELLUM_CLI"); env && *env) {
        fs::path explicit_path(env);
        std::error_code ec;
        return {fs::is_regular_file(explicit_path, ec) ? explicit_path : fs::path{}, {}};
    }
    // This Pulp's own Vellum before PATH: an older `vellum` there may lack the
    // command being forwarded, and would fail with nothing said about versions.
    if (auto root = own_vellum_sdk_root(); !root.empty()) {
        return {root / "vellum_cli.py", root};
    }
    if (auto on_path = find_executable_in_path("vellum"); !on_path.empty()) {
        return {fs::path(on_path), {}, true};
    }
    return {};
}

int forward_to_vellum(const std::string& pulp_command, const std::string& vellum_command,
                      const std::vector<std::string>& args, bool stdout_to_stderr) {
    const auto vellum = find_vellum_cli();
    if (vellum.program.empty()) {
        std::cerr << "pulp " << pulp_command << ": this command is provided by the Vellum CLI, "
                  << "which was not found.\n";
        print_vellum_install(vellum_command);
        return 2;
    }
    if (vellum.from_path) {
        const auto found = reported_vellum_version(vellum.program);
        if (found != pinned_vellum_version()) {
            std::cerr << "pulp " << pulp_command << ": the Vellum CLI found on PATH ("
                      << vellum.program.string() << ") "
                      << (found.empty() ? "did not report its version" : "is version " + found)
                      << ".\n";
            print_vellum_install(vellum_command);
            std::cerr << "  To use the one found anyway, set PULP_VELLUM_CLI to its path.\n";
            return 2;
        }
    }
    std::vector<std::string> forwarded{vellum_command};
    forwarded.insert(forwarded.end(), args.begin(), args.end());
    fs::path program = vellum.program;
    if (!vellum.sdk_root.empty()) {
        // The bundled Vellum, run the way Vellum's own `vellum` launcher runs it.
#ifdef _WIN32
        const auto python = find_executable_in_path("python");
#else
        const auto python = find_executable_in_path("python3");
#endif
        if (python.empty()) {
            std::cerr << "pulp " << pulp_command << ": the Vellum CLI this SDK carries ("
                      << vellum.sdk_root.string() << ") needs python3 on PATH.\n";
            return 2;
        }
        // Only an activated SDK has the manifest and backend launchers
        // selected by VELLUM_SDK_ROOT. A malformed manifest must still be
        // validated by Vellum, never reinterpreted as a missing one.
        std::error_code ec;
        const auto manifest = vellum.sdk_root / "install-manifest.json";
        if (vellum_command == "import" &&
            fs::symlink_status(manifest, ec).type() == fs::file_type::not_found) {
            if (int error = check_archive_import(vellum.sdk_root, args))
                return error;
            set_child_env("VELLUM_SDK_ROOT", "");
            set_child_env("VELLUM_BACKEND", "");
        } else {
            set_child_env("VELLUM_SDK_ROOT", vellum.sdk_root.string());
        }
        set_child_env("PYTHONDONTWRITEBYTECODE", "1");
        forwarded.insert(forwarded.begin(), vellum.program.string());
        program = python;
    }
#ifdef _WIN32
    // Vellum publishes no Windows SDK, so no supported caller relies on
    // redirecting its output on this platform.
    (void)stdout_to_stderr;
    return run_delegate_inheriting_stdio(program, forwarded);
#else
    std::string cmd = shell_quote(program);
    for (const auto& arg : forwarded)
        cmd += " " + shell_quote(arg);
    if (stdout_to_stderr)
        cmd += " 1>&2";
    return run(cmd);
#endif
}

int forward_design_debug(const std::vector<std::string>& args) {
    // Vellum's CLI looks for this tool in <root>/bin, but the SDK installs it
    // in <root>/sdk/bin, so name it. Only for the CLI of that same SDK: a
    // `vellum` chosen another way may be another version and finds its own tool.
    if (const char* chosen = std::getenv("VELLUM_DESIGN_DEBUG"); !chosen || !*chosen) {
        const auto sdk = find_vellum_cli().sdk_root;
        const auto tool = platform_executable(sdk / "sdk" / "bin" / "vellum-design-debug");
        std::error_code ec;
        if (!sdk.empty() && fs::is_regular_file(tool, ec))
            set_child_env("VELLUM_DESIGN_DEBUG", tool.string());
    }
    auto forwarded = args;
    // `--script=x` names a script too. Vellum refuses that form, and must be the
    // one to say so rather than run the default in its place.
    if (std::none_of(args.begin(), args.end(), [](const std::string& arg) {
            return arg == "--script" || arg.rfind("--script=", 0) == 0;
        })) {
        const auto root = find_project_root();
        const auto script = root / "examples" / "design-tool" / "design-tool-core.js";
        std::error_code ec;
        if (!root.empty() && fs::is_regular_file(script, ec)) {
            forwarded.push_back("--script");
            forwarded.push_back(script.string());
        }
    }
    return forward_to_vellum("design-debug", "design-debug", forwarded);
}
