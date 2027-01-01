// cmd_upgrade.cpp — `pulp upgrade` subcommand
//
// Checks use the local cache. Only an explicit install by a standalone
// native pulp may reach the legacy installer. A paired pulp-cpp cannot
// replace itself with the launcher from the archive.
//
// URL/asset-name convention lives in upgrade_url.hpp — DO NOT bake
// the version into the filename. See .agents/skills/cli-maintenance
// "`pulp upgrade`" section and test_cli_upgrade_url.cpp.

#include "cli_common.hpp"
#include "cli_sdk.hpp"
#include "json_writer.hpp"
#include "migration_index.hpp"
#include "powershell_download.hpp"
#include "private_temp_dir.hpp"
#include "release_checksum.hpp"
#include "release_floors_gen.h"
#include "tar_program.hpp"
#include "update_check.hpp"
#include "upgrade_install.hpp"
#include "upgrade_url.hpp"

#include <pulp/platform/child_process.hpp>

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace uc = pulp::cli::update_check;
namespace mig = pulp::cli::migration;

#ifdef _WIN32
namespace {

std::optional<std::wstring> read_windows_registry_string(
    HKEY root, const wchar_t* subkey, const wchar_t* name) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subkey, 0, KEY_QUERY_VALUE, &key) !=
        ERROR_SUCCESS) {
        return std::nullopt;
    }
    DWORD type = 0;
    DWORD byte_count = 0;
    LONG result =
        RegQueryValueExW(key, name, nullptr, &type, nullptr, &byte_count);
    if (result != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ) ||
        byte_count < sizeof(wchar_t)) {
        RegCloseKey(key);
        return std::nullopt;
    }
    std::wstring value(byte_count / sizeof(wchar_t), L'\0');
    result = RegQueryValueExW(
        key, name, nullptr, &type,
        reinterpret_cast<BYTE*>(value.data()), &byte_count);
    RegCloseKey(key);
    if (result != ERROR_SUCCESS) return std::nullopt;
    while (!value.empty() && value.back() == L'\0') value.pop_back();
    return value;
}

bool write_windows_registry_string(HKEY root, const wchar_t* subkey,
                                   const wchar_t* name,
                                   const std::wstring& value) {
    HKEY key = nullptr;
    const LONG open_result = RegCreateKeyExW(
        root, subkey, 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_SET_VALUE,
        nullptr, &key, nullptr);
    if (open_result != ERROR_SUCCESS) return false;
    const auto byte_count =
        static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
    const LONG write_result = RegSetValueExW(
        key, name, 0, REG_SZ,
        reinterpret_cast<const BYTE*>(value.c_str()), byte_count);
    RegCloseKey(key);
    return write_result == ERROR_SUCCESS;
}

bool persist_windows_user_environment(const wchar_t* name,
                                      const std::wstring& value) {
    // REG_SZ is intentional: paths containing percent-delimited text must
    // remain literal rather than being expanded as environment references.
    if (!write_windows_registry_string(
            HKEY_CURRENT_USER, L"Environment", name, value)) {
        return false;
    }

    DWORD_PTR ignored = 0;
    SendMessageTimeoutW(
        HWND_BROADCAST, WM_SETTINGCHANGE, 0,
        reinterpret_cast<LPARAM>(L"Environment"),
        SMTO_ABORTIFHUNG, 5000, &ignored);
    return true;
}

}  // namespace
#endif

// ── Cache location helpers (shared with pulp_cli.cpp dispatch path) ─────────

fs::path update_cache_path() {
    auto home = pulp_home();
    if (home.empty()) return {};
    return home / "update-cache.json";
}

namespace {
namespace install = pulp::cli::upgrade_install;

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

bool single_tool(const fs::path& self) {
    // A missing launcher beside pulp-cpp is a broken pair. A broken symlink
    // still occupies its slot. Fail closed on unreadable directories.
    if (!self.is_absolute() || self.filename() != install::primary_binary_name())
        return false;
    std::error_code ec;
    if (!regular_tool(self) || fs::hard_link_count(self, ec) != 1 || ec)
        return false;
    for (const auto& name : {install::cpp_binary_name(), install::mcp_binary_name()}) {
        if (fs::symlink_status(self.parent_path() / name, ec).type() != fs::file_type::not_found)
            return false;
    }
    return true;
}

std::string probe_tool(const fs::path& tool, std::vector<std::string> args,
                       const fs::path& home = {}) {
    if (!tool.is_absolute() || !regular_tool(tool))
        return {};
    pulp::platform::ProcessOptions options;
    options.timeout_ms = 30000;
    options.max_output_bytes = 8192;
    options.working_directory = home.empty() ? tool.parent_path().string() : home.string();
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
    if (!home.empty()) {
        env.emplace_back("HOME=" + home.string());
        env.emplace_back("PULP_HOME=" + home.string());
    }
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
    std::cerr << "pulp upgrade: the native engine cannot replace an installed tool set.\n";
    const auto launcher = self.parent_path() / install::primary_binary_name();
    std::error_code ec;
    // An older launcher built with the same version can still lack the
    // release-set guard. Only ask for its version and read-only help.
    if (self.filename() == install::cpp_binary_name() &&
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
    std::cerr << "No matching release-set launcher verified beside this tool. "
                 "Rerun the Pulp installer to restore the complete CLI.\n";
    return 2;
}

// A pre-cutover native pulp may upgrade into a multi-tool release. Check
// that the incoming set can run before the first sibling is replaced.
bool valid_native_payload(const fs::path& root, const fs::path& home, const std::string& version) {
    using pulp::cli::release_checksum::version_at_or_above;
    const auto launcher = root / install::primary_binary_name();
    if (!regular_tool(launcher))
        return false;
    if (version_at_or_above(version, "1.310.0") &&
        probe_tool(launcher, {"--version"}, home) != version)
        return false;
    for (const bool engine : {true, false}) {
        const auto path = root / (engine ? install::cpp_binary_name() : install::mcp_binary_name());
        std::error_code ec;
        if (fs::symlink_status(path, ec).type() == fs::file_type::not_found &&
            !version_at_or_above(version, engine ? "0.78.0" : "0.102.0"))
            continue;
        const auto found = probe_tool(path, {engine ? "version" : "--version"}, home);
        if (found.substr(0, found.find_first_of("\r\n")) !=
            (engine ? "Pulp SDK version: " : "pulp-mcp ") + version)
            return false;
    }
    return true;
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
                << "pulp upgrade — inspect cached release information and migration notes\n\n"
                << "Usage: pulp upgrade [--check-only | --notes] [--json] [--from X] [--to Y]\n"
                << "       pulp upgrade --install [--to X.Y.Z] [--cli-only]\n\n"
                << "  --check-only  Read only the local cache (default, including --json).\n"
                << "                No release lookup or pending upgrade cleanup.\n"
                << "  --no-color    Accepted before or after upgrade.\n"
                << "  --notes       Read the embedded migration index.\n"
                << "  --json        Print checks or notes as JSON.\n"
                << "  --from X      Override the installed version for a comparison.\n"
                << "  --to Y        Select a target version.\n"
                << "  --install     In a paired install, print a repair command or installer "
                   "guidance.\n"
                << "                Only a standalone native pulp can replace itself and fetch the "
                   "SDK.\n"
                << "  --cli-only    Skip that SDK fetch. Project pins always stay unchanged.\n";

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
        std::cerr << "pulp upgrade: use --install --to X.Y.Z instead of a positional version\n";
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

    // ── --notes path ────────────────────────────────────────────────────────
    //
    // Print migration notes that apply to the hop `from` → `to` and
    // exit. No network, no binary swap. Defaults:
    //   from = PULP_SDK_VERSION (the version of the running binary)
    //   to   = cached latest_version (falls back to `from` if no cache)
    //
    // The JSON variant is stable-shape (see migration_index.hpp).
    // Printed to stdout so scripts can `pulp upgrade --notes --json | jq`
    // without stripping a banner.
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
    const auto& target_version = to_override;
    const auto executable = current_executable_path();
    if (!single_tool(executable))
        return refuse_native_install(executable, target_version);
    if (notes_json) {
        std::cerr << "pulp upgrade: --json is for checks or notes on this native CLI\n";
        return 2;
    }
    const std::string self_path = executable.string();
    const auto install_dir = executable.parent_path();
    const auto lock = install_dir / ".pulp-upgrade.lock";
    std::error_code ec;
    if (!fs::create_directory(lock, ec)) {
        std::cerr << "pulp upgrade: cannot reserve " << lock
                  << ". Check for another upgrade before retrying.\n";
        return 2;
    }
    struct ReleaseReservation {
        const fs::path& path;
        ~ReleaseReservation() {
            std::error_code ignored;
            fs::remove(path, ignored);
        }
    } reservation{lock};

    std::cout << "Checking for updates...\n";

    // Resolve the latest version. resolve_latest_with_persist handles the
    // empty/stale/fresh cases and writes the cache on a successful fetch
    // so the next invocation isn't stuck behind the unreliable detached
    // background refresh.
    std::string latest;
    if (target_version.empty()) {
        uc::GitHubReleasesFetcher fetcher;
        auto resolved = uc::resolve_latest_with_persist(
            fetcher, update_cache_path(), PULP_GITHUB_REPO,
            uc::now_epoch_sec(), 24);
        if (resolved.ok) latest = resolved.latest_version;
    }

    if (latest.empty() && target_version.empty()) {
        std::cerr << "Error: could not fetch latest version from GitHub.\n";
        std::cerr << "  Check your internet connection, or specify a version:\n";
        std::cerr << "    pulp upgrade --install --to 0.2.0\n";
        return 1;
    }

    std::string version = target_version.empty() ? latest : target_version;
    // The version is interpolated into a release URL, a directory name, and
    // shell commands below; only a plain M.m.p release tag may get that far.
    if (!pulp::cli::pulp_release_version_is_well_formed(version)) {
        std::cerr << "Error: '" << version
                  << "' is not a release version (expected M.m.p, e.g. 0.2.0)\n";
        return 1;
    }
    std::cout << "  Target version: " << version << "\n";

    std::string platform, arch;
#ifdef __APPLE__
    platform = "darwin";
#elif defined(_WIN32)
    platform = "windows";
#else
    platform = "linux";
#endif

#if defined(__aarch64__) || defined(__arm64__) || defined(_M_ARM64)
    arch = "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    // Release assets use "x64" (not "x86_64"). Keep this in sync with the
    // release workflow in .github/workflows/release-cli.yml — otherwise
    // `pulp upgrade` 404s on the download step.
    arch = "x64";
#else
    arch = "unknown";
#endif

    auto [tarball, url] = pulp::cli::pulp_upgrade_url_for(version, platform, arch);
    std::cout << "  Downloading " << tarball << "...\n";

    // Verify-then-extract runs in a directory this process created exclusively
    // under the user's own Pulp home, never a predictable name in the shared
    // system temp dir.
    const auto home = pulp_home();
    const auto tmp_root = home.empty() ? fs::path{} : fs::absolute(home / "tmp", ec);
    if (ec || tmp_root.empty()) {
        std::cerr << "pulp upgrade: cannot resolve Pulp home\n";
        return 1;
    }
    const auto private_dir = pulp::cli::make_private_temp_dir(tmp_root, "pulp-upgrade-" + version);
    if (!private_dir) {
        std::cerr << "Error: could not create a private download directory under " << tmp_root
                  << "\n";
        return 1;
    }
    const auto& tmp_dir = *private_dir;
    const auto discard_tmp = [&] {
        std::error_code ignored;
        fs::remove_all(*private_dir, ignored);
    };
    // `curl_flags` applies where curl runs. On Windows the shell takes ANSI
    // text, which cannot hold every path.
    const auto download = [](const std::string& curl_flags, const std::string& from,
                             const fs::path& to) {
#ifdef _WIN32
        (void)curl_flags;
        const auto result = pulp::platform::exec(
            "powershell", pulp::cli::powershell_download_arguments(from, to), 1800000);
        return result.exit_code;
#else
        return run("curl " + curl_flags + " -o " + shell_quote(to) + " " + shell_quote(from));
#endif
    };
    int rc = download("-fSL", url, fs::path(tmp_dir) / tarball);
    if (rc != 0) {
        std::cerr << "Download failed. Check: https://github.com/Generous-Corp/pulp/releases/tag/v" << version << "\n";
        discard_tmp();
        return 1;
    }

    {
        namespace relcheck = pulp::cli::release_checksum;
        const std::string sums_name(relcheck::kManifestAssetName);
        const fs::path sums_path = fs::path(tmp_dir) / sums_name;
        std::optional<std::string> sums;
        if (download("-fsL", pulp::cli::pulp_release_asset_url(version, sums_name), sums_path) == 0)
            sums = read_file_contents(sums_path);
        const auto verdict =
            relcheck::verify_release_archive(fs::path(tmp_dir) / tarball, tarball, version,
                                             PULP_RELEASE_CHECKSUM_MANIFEST_FLOOR, sums);
        if (!verdict.ok()) {
            std::cerr << "Error: " << verdict.message << "\n";
            std::cerr
                << "  Verify by hand from: https://github.com/Generous-Corp/pulp/releases/tag/v"
                << version << "\n";
            discard_tmp();
            return 1;
        }
        if (verdict.status == relcheck::Status::unverified_legacy)
            std::cerr << "WARNING: " << verdict.message << "\n";
        else
            std::cout << "  " << verdict.message << "\n";
    }

    // Keep the checksum manifest, archive and probe home out of the payload.
    const auto payload = tmp_dir / "payload";
    const auto probe_home = tmp_dir / "verify";
    if (!fs::create_directory(payload, ec) || !fs::create_directory(probe_home, ec)) {
        std::cerr << "pulp upgrade: cannot prepare a private release directory\n";
        discard_tmp();
        return 1;
    }
    const auto extract_result =
        pulp::platform::exec(pulp::cli::tar_executable(),
                             pulp::cli::tar_extract_arguments(tmp_dir / tarball, payload), 120000);
    rc = extract_result.exit_code;
    if (rc != 0 && !extract_result.stderr_output.empty())
        std::cerr << extract_result.stderr_output;
    if (rc != 0) {
        std::cerr << "Extraction failed.\n";
        discard_tmp();
        return 1;
    }

    if (!valid_native_payload(payload, probe_home, version) || !single_tool(executable)) {
        std::cerr << "pulp upgrade: incomplete or mismatched release, or installation changed. "
                     "Rerun the Pulp installer.\n";
        discard_tmp();
        return 1;
    }
    std::vector<fs::path> installed_payloads;
    try {
        installed_payloads = install::install_sibling_payloads_impl(
            payload, install_dir, payload / install::primary_binary_name(), tmp_dir / tarball,
            [](install::SiblingInstallPhase) {}, install::PrimaryInstall::replace_last);
    } catch (const std::exception& e) {
        std::cerr << "Error installing upgrade payload: " << e.what() << "\n";
        discard_tmp();
        return 1;
    }

    discard_tmp();

    std::cout << "\n  \xe2\x9c\x93 Pulp CLI upgraded to v" << version << "\n";
    if (pulp::cli::upgrade_install::installed_cpp_delegate(installed_payloads)) {
        std::cout << "    Installed pulp-cpp delegate alongside pulp.\n";
    }

    // pulp #path-on-update: self-heal PATH so `pulp` resolves in a fresh shell
    // even when the user first got the CLI via a source / SDK-prefix install
    // (e.g. `cmake --install --prefix ~/pulp-sdk`), which — unlike install.sh —
    // never touched a shell profile. Honors PULP_NO_MODIFY_PATH.
    {
        const char* path_env = std::getenv("PATH");
        const char* shell_env = std::getenv("SHELL");
        const char* home_env = std::getenv("HOME");
        const char* opt = std::getenv("PULP_NO_MODIFY_PATH");
        std::string shell_name = shell_env ? fs::path(shell_env).filename().string() : "";
        auto outcome = pulp::cli::upgrade_install::ensure_dir_on_path(
            install_dir, path_env ? path_env : "", shell_name,
            home_env ? fs::path(home_env) : fs::path{},
            opt && std::string(opt) == "1");
        using S = pulp::cli::upgrade_install::PathEnsureOutcome::Status;
        if (outcome.status == S::added) {
            std::cout << "    Added " << install_dir.string() << " to PATH in "
                      << outcome.profile.string() << "\n"
                      << "    Restart your shell or run: source "
                      << outcome.profile.string() << "\n";
        } else if (outcome.status == S::profile_unwritable ||
                   outcome.status == S::no_home) {
            std::cout << "    (note) add " << install_dir.string()
                      << " to your PATH to run `pulp` directly.\n";
        }

        const auto mcp_binary =
            pulp::cli::upgrade_install::installed_mcp_server(installed_payloads);
        if (!mcp_binary.empty()) {
#ifdef _WIN32
            if (!(opt && std::string(opt) == "1")) {
                const auto& native_mcp_binary = mcp_binary.native();
                const auto current_mcp = read_windows_registry_string(
                    HKEY_CURRENT_USER, L"Environment", L"PULP_MCP_BINARY")
                                             .value_or(L"");
                const auto managed_mcp = read_windows_registry_string(
                    HKEY_CURRENT_USER, L"Software\\Pulp",
                    L"ManagedPulpMcpBinary")
                                             .value_or(L"");
                const auto action =
                    pulp::cli::upgrade_install::decide_windows_mcp_env_action(
                        current_mcp, managed_mcp);
                using A =
                    pulp::cli::upgrade_install::WindowsMcpEnvAction;
                if (action == A::preserve_user_override) {
                    std::cout
                        << "    Preserved user-managed PULP_MCP_BINARY.\n";
                } else if (
                    persist_windows_user_environment(
                        L"PULP_MCP_BINARY", native_mcp_binary) &&
                    write_windows_registry_string(
                        HKEY_CURRENT_USER, L"Software\\Pulp",
                        L"ManagedPulpMcpBinary", native_mcp_binary)) {
                    _wputenv_s(
                        L"PULP_MCP_BINARY", native_mcp_binary.c_str());
                    std::cout << "    Configured PULP_MCP_BINARY for Claude Code.\n";
                } else {
                    std::cout << "    (note) set PULP_MCP_BINARY="
                              << mcp_binary.string()
                              << " before starting Claude Code.\n";
                }
            }
#else
            auto mcp_outcome = pulp::cli::upgrade_install::ensure_mcp_binary_env(
                mcp_binary, shell_name,
                home_env ? fs::path(home_env) : fs::path{},
                opt && std::string(opt) == "1");
            if (mcp_outcome.status == S::added) {
                std::cout << "    Added PULP_MCP_BINARY to "
                          << mcp_outcome.profile.string() << "\n"
                          << "    Restart your shell or run: source "
                          << mcp_outcome.profile.string() << "\n";
            } else if (mcp_outcome.status == S::profile_unwritable ||
                       mcp_outcome.status == S::no_home) {
                std::cout << "    (note) set PULP_MCP_BINARY="
                          << mcp_binary.string()
                          << " before starting Claude Code.\n";
            } else if (mcp_outcome.status == S::malformed_profile) {
                std::cout << "    (note) preserved malformed Pulp MCP markers in "
                          << mcp_outcome.profile.string() << ".\n"
                          << "    Repair the block so it has exactly one managed "
                             "start marker followed by one end marker,\n"
                          << "    then rerun the installer or set "
                             "PULP_MCP_BINARY="
                          << mcp_binary.string() << " before starting Claude Code.\n";
            }
#endif
        }
    }

    // Hint about the embedded migration notes — the `--notes` surface
    // lives in this same binary so the just-installed CLI can replay
    // the guidance for the hop the user just performed.
    std::string installed = PULP_SDK_VERSION;
    if (installed != version) {
        std::cout << "    Run `pulp upgrade --notes --from " << installed
                  << " --to " << version
                  << "` to see what changed.\n";
    }

    // By default, also install the matching SDK so the
    // CLI and SDK stay coherent. The CLI's own `sdk install` flow
    // handles caching, idempotence, and the GitHub-releases fetch.
    //
    // We spawn the NEWLY-installed CLI (not this process's binary, in
    // case the executable's been replaced) so the SDK install uses
    // the new version's release-asset URL conventions if those changed.
    //
    // If running inside a project that pins an explicit SDK in pulp.toml,
    // we install the latest SDK side-by-side but leave the project's
    // pin alone — pinning is sacred. The user is told how to opt out
    // of pinning if they want to track latest.
    bool sdk_failed = false;
    if (!cli_only) {
        std::cout << "\n  Installing matching SDK v" << version << "...\n";
        // Use shell quoting because self_path might contain spaces.
        int sdk_rc = run(shell_quote(self_path) + " sdk install --version " + shell_quote(version));
        if (sdk_rc == 0) {
            std::cout << "    \xe2\x9c\x93 SDK v" << version << " installed.\n";
            if (installed != version) {
                std::cout << "    Versions: CLI " << installed << " -> " << version << ", SDK "
                          << version << "\n";
            }
        } else {
            sdk_failed = true;
            std::cerr << "    SDK install failed. The CLI was updated.\n";
            std::cout << "    Retry with: pulp sdk install --version "
                      << version << "\n";
        }

        // Detect a pinned project in cwd and surface a clear non-action
        // notice so the user knows the pin wasn't touched. This is the
        // user-facing payload of "pinning is sacred" — without the
        // notice, users who type `pulp upgrade` from inside a pinned
        // project wonder why their build still uses the old SDK.
        auto cwd = fs::current_path();
        if (fs::exists(cwd / "pulp.toml") && !is_floating_sdk(cwd)) {
            auto pinned = read_raw_sdk_version(cwd);
            auto project_name = cwd.filename().string();
            std::cout << "\n  \xe2\x84\xb9 Project " << project_name
                      << " stays on pinned SDK " << pinned
                      << "; latest available is " << version << ".\n"
                      << "    Run `pulp project unpin` to start tracking latest,\n"
                      << "    or `pulp project pin " << version
                      << "` to migrate the pin.\n";
        }
    }

    // Honor update.bump_projects after a successful CLI upgrade.
    // The just-installed binary must own any future automatic
    // `pulp project pin --all` execution, so this command only emits
    // the post-upgrade nudge.
    //
    //   prompt (default) → print the hint; let the user run it
    //   auto             → print the same hint; accepted for compatibility
    //   off              → stay quiet
    //
    // The full "end-to-end silent" flow from the design doc needs the
    // replaced binary to be the one running `project pin`, which is
    // the NEXT invocation. This command deliberately stops at printing
    // the nudge.
    {
        auto bp = trim(read_user_config_value("update", "bump_projects"));
        if (bp.empty()) bp = "prompt";
        if (bp != "off") {
            std::cout << "\n  Pin projects to the new CLI version:\n"
                      << "    pulp project pin --all" << "\n";
        }
    }

    // Bump the banner-shown marker so we don't nag the user again
    // about the version they just installed.
    auto cache_path = update_cache_path();
    if (!cache_path.empty()) {
        auto cache = uc::read_cache_file(cache_path).value_or(uc::CacheEntry{});
        cache.banner_shown_for_version = version;
        cache.latest_version = version;
        cache.last_check_epoch_sec = uc::now_epoch_sec();
        uc::write_cache_file(cache_path, cache);
    }
    return sdk_failed ? 1 : 0;
}
