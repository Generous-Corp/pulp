// The launcher owns CLI replacement. Direct engine calls can inspect local
// release data or show how to recover an installation, even without a launcher.
#include "cli_common.hpp"
#include "json_writer.hpp"
#include "migration_index.hpp"
#include "update_check.hpp"
#include "upgrade_url.hpp"

#include <pulp/platform/child_process.hpp>

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace uc = pulp::cli::update_check;
namespace mig = pulp::cli::migration;

// ── Cache location helpers (shared with pulp_cli.cpp dispatch path) ─────────

fs::path update_cache_path() {
    auto home = pulp_home();
    if (home.empty())
        return {};
    return home / "update-cache.json";
}

namespace {

#ifdef _WIN32
constexpr auto kLauncher = "pulp.exe";
constexpr auto kEngine = "pulp-cpp.exe";
#else
constexpr auto kLauncher = "pulp";
constexpr auto kEngine = "pulp-cpp";
#endif

bool updates_disabled() {
    return pulp::runtime::get_env("PULP_UPDATE_CHECK_DISABLED") == "1";
}

bool regular_tool(const fs::path& tool) {
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(tool, ec)))
        return false;
    const auto size = fs::file_size(tool, ec);
    if (ec || size == 0)
        return false;
#ifndef _WIN32
    constexpr auto executable =
        fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec;
    if ((fs::status(tool, ec).permissions() & executable) == fs::perms::none || ec)
        return false;
#endif
    return true;
}

std::string probe_tool(const fs::path& tool, std::vector<std::string> args) {
    if (!tool.is_absolute() || !regular_tool(tool))
        return {};
    pulp::platform::ProcessOptions options;
    options.timeout_ms = 30000;
    options.max_output_bytes = 8192;
    options.working_directory = tool.parent_path().string();
#ifdef _WIN32
    // Refuse an ambiguous identity when a launcher could delegate or override its version.
    for (const auto* key : {"PULP_USE_CPP", "PULP_RS_CLI_VERSION", "PULP_RS_CPP_BINARY"}) {
        if (const char* value = std::getenv(key); value && *value)
            return {};
    }
    const auto command = tool.string();
#else
    std::vector<std::string> env{"-u",
                                 "PULP_USE_CPP",
                                 "-u",
                                 "PULP_RS_CPP_BINARY",
                                 "-u",
                                 "PULP_RS_CLI_VERSION",
                                 "-u",
                                 "PULP_UPGRADE_INSTALL_TARBALL_DIR",
                                 "PULP_NO_UPDATE_CHECK=1",
                                 "PULP_UPDATE_CHECK_DISABLED=1"};
    env.push_back(tool.string());
    env.insert(env.end(), args.begin(), args.end());
    const std::string command = "/usr/bin/env";
    args.swap(env);
#endif
    pulp::platform::ChildProcess child;
    if (!child.start_with_standard_input(command, args, std::span<const std::uint8_t>{}, options))
        return {};
    auto result = child.wait();
    if (result.exit_code != 0 || result.timed_out || result.output_limit_exceeded)
        return {};
    return trim(result.stdout_output);
}

// The matching launcher describes its reservation in --install help. The
// lock name survives wrapping and wording changes. If the launcher predates
// this contract, direct the user to the installer instead.
bool supports_release_set(const fs::path& launcher) {
    const auto help = probe_tool(launcher, {"upgrade", "--help"});
    return help.find("--install") != std::string::npos &&
           help.find("--check-only") != std::string::npos &&
           help.find("--to ") != std::string::npos &&
           help.find(".pulp-upgrade.lock") != std::string::npos;
}

int refuse_native_install(const fs::path& self, const std::string& target) {
    std::cerr << "pulp upgrade: the native engine cannot install CLI tools.\n";
    const auto launcher = self.parent_path() / kLauncher;
    std::error_code ec;
    // An older launcher built with the same version can still lack the
    // release-set guard. Only ask for its version and read-only help.
    if (self.is_absolute() && self.filename() == kEngine &&
        launcher.string().find_first_of("\r\n") == std::string::npos &&
        !fs::equivalent(self, launcher, ec) && !ec &&
        probe_tool(launcher, {"--version"}) == PULP_SDK_VERSION && supports_release_set(launcher)) {
#ifdef _WIN32
        auto path = launcher.string();
        for (size_t i = 0; (i = path.find('\'', i)) != std::string::npos; i += 2)
            path.insert(i, 1, '\'');
        std::cerr << "Run in PowerShell: & '" << path << "'";
#else
        std::cerr << "Run: /usr/bin/env -u PULP_USE_CPP " << shell_quote(launcher);
#endif
        std::cerr << " upgrade --install";
        if (!target.empty())
            std::cerr << " --to " << target;
        std::cerr << "\n";
        return 2;
    }
    std::cerr << "No matching launcher verified beside this tool. "
                 "Restore the CLI with the Pulp installer:\n";
#ifdef _WIN32
    if (!target.empty())
        std::cerr << "$env:PULP_VERSION = '" << target << "'\n";
    std::cerr << "irm https://www.generouscorp.com/pulp/install.ps1 | iex\n";
#else
    std::cerr << "curl -fsSL https://www.generouscorp.com/pulp/install.sh | sh";
    if (!target.empty())
        std::cerr << " -s -- --version " << target;
    std::cerr << "\n";
#endif
    return 2;
}

int report_native_version(bool json, const std::string& from, const std::string& to) {
    const bool disabled = updates_disabled();
    const auto path = update_cache_path();
    const auto cache =
        disabled || !to.empty() || path.empty() ? std::nullopt : uc::read_cache_file(path);
    const std::string installed = from.empty() ? PULP_SDK_VERSION : from;
    const auto latest = disabled ? std::string{} : cache ? cache->latest_version : to;
    const auto url = cache ? cache->release_notes_url : std::string{};
    if (json) {
        using pulp::cli::json_string;
        const auto source = disabled          ? "disabled"
                            : !to.empty()     ? "override"
                            : !latest.empty() ? "cache"
                                              : "empty";
        std::cout << "{\"installed\":" << json_string(installed)
                  << ",\"latest\":" << json_string(latest) << ",\"is_newer\":"
                  << (!latest.empty() && uc::is_newer(installed, latest) ? "true" : "false")
                  << ",\"release_notes_url\":" << json_string(url)
                  << ",\"source\":" << json_string(source) << "}\n";
    } else {
        std::cout << "Installed:  v" << installed << "\n";
        if (latest.empty()) {
            std::cout << (disabled
                              ? "Latest:     update check disabled; not queried\n"
                              : "Latest:     no cached release. Check with the Pulp launcher.\n");
        } else {
            std::cout << (to.empty() ? "Cached:     v" : "Target:     v") << latest << "\n";
            if (!url.empty())
                std::cout << "Notes:      " << url << "\n";
        }
    }
    return 0;
}

} // namespace

int cmd_upgrade(const std::vector<std::string>& args) {
    bool check_only = false;
    bool notes_only = false;
    bool notes_json = false;
    bool install_requested = false;
    bool cli_only = false;
    std::string from_override;
    std::string to_override;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--help" || args[i] == "-h") {
            std::cout
                << "pulp-cpp upgrade — inspect cached release information and migration notes\n\n"
                << "Usage: pulp-cpp upgrade [--check-only | --notes] [--json] [--from X] [--to Y]\n"
                << "       pulp-cpp upgrade --install [--to X.Y.Z] [--cli-only]\n\n"
                << "  --check-only  Read only the local cache (default, including --json).\n"
                << "                No release lookup or pending upgrade cleanup.\n"
                << "  --no-color    Accepted before or after upgrade.\n"
                << "  --notes       Read the embedded migration index.\n"
                << "  --json        Print checks or notes as JSON.\n"
                << "  --from X      Override the installed version for a comparison.\n"
                << "  --to Y        Select a target version.\n"
                << "  --install     Refuse installation (exit 2) and print repair guidance.\n"
                << "                Only the Rust launcher installs CLI tools.\n"
                << "  --cli-only    Accepted with --install for older scripts. No files change.\n";

            return 0;
        }
        if (args[i] == "--install") {
            if (install_requested) {
                std::cerr << "pulp upgrade: specify --install once\n";
                return 2;
            }
            install_requested = true;
            continue;
        }
        if (args[i] == "--check-only") {
            check_only = true;
            continue;
        }
        if (args[i] == "--cli-only") {
            cli_only = true;
            continue;
        }
        if (args[i] == "--notes") {
            notes_only = true;
            continue;
        }
        if (args[i] == "--json") {
            notes_json = true;
            continue;
        }
        if (args[i] == "--from") {
            if (i + 1 >= args.size() || args[i + 1].empty() || args[i + 1][0] == '-') {
                std::cerr << "pulp upgrade: --from requires a value\n";
                return 2;
            }
            if (!from_override.empty()) {
                std::cerr << "pulp upgrade: --from must be specified only once\n";
                return 2;
            }
            from_override = args[++i];
            continue;
        }
        if (args[i] == "--to") {
            if (i + 1 >= args.size() || args[i + 1].empty() || args[i + 1][0] == '-') {
                std::cerr << "pulp upgrade: --to requires a value\n";
                return 2;
            }
            if (!to_override.empty()) {
                std::cerr << "pulp upgrade: --to must be specified only once\n";
                return 2;
            }
            to_override = args[++i];
            continue;
        }
        if (!args[i].empty() && args[i][0] == '-') {
            std::cerr << "pulp upgrade: unknown flag: " << args[i] << "\n";
            return 2;
        }
        std::cerr << "pulp upgrade: use --to X.Y.Z instead of a positional version\n";
        return 2;
    }

    if ((cli_only && !install_requested) || (check_only && notes_only) ||
        (install_requested && (check_only || notes_only || !from_override.empty()))) {
        std::cerr << "pulp upgrade: use a separate --install command with one --to X.Y.Z target\n";
        return 2;
    }
    if ((!to_override.empty() && !pulp::cli::pulp_release_version_is_well_formed(to_override)) ||
        (!from_override.empty() &&
         !pulp::cli::pulp_release_version_is_well_formed(from_override))) {
        std::cerr << "pulp upgrade: expected a release version (X.Y.Z)\n";
        return 2;
    }

    // Without a cached release, show an empty hop from the installed version.
    if (notes_only) {
        std::string from = !from_override.empty() ? from_override : std::string(PULP_SDK_VERSION);
        std::string to = to_override;
        if (to.empty()) {
            auto cache_path = update_cache_path();
            if (!cache_path.empty()) {
                if (auto cache = uc::read_cache_file(cache_path);
                    cache && !cache->latest_version.empty()) {
                    to = cache->latest_version;
                }
            }
            if (to.empty())
                to = from; // no cache; degenerate hop = no notes
        }

        auto entries = mig::applicable_entries(from, to);
        if (notes_json) {
            std::cout << mig::render_notes_json(entries, from, to);
        } else {
            std::cout << mig::render_notes_text(entries, from, to);
        }
        return 0;
    }

    if (!install_requested)
        return report_native_version(notes_json, from_override, to_override);
    if (updates_disabled()) {
        std::cerr << "pulp upgrade: installation disabled by PULP_UPDATE_CHECK_DISABLED=1\n";
        return 2;
    }
    return refuse_native_install(current_executable_path(), to_override);
}
