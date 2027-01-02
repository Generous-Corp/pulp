// The launcher owns CLI replacement. Direct engine calls can inspect local
// release data or show how to recover an installation, even without a launcher.
#include "cli_common.hpp"
#include "json_writer.hpp"
#include "migration_index.hpp"
#include "update_check.hpp"
#include "upgrade_repair.hpp"
#include "upgrade_url.hpp"

#include <pulp/platform/win32_sane.hpp>

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <regex>
#include <sstream>
#include <charconv>
#include <optional>
#include <string>
#include <vector>

namespace uc = pulp::cli::update_check;
namespace mig = pulp::cli::migration;

namespace {

bool updates_disabled() {
    return pulp::runtime::get_env("PULP_UPDATE_CHECK_DISABLED") == "1";
}

// Even a version query can trigger an older tool's startup hook. Build the
// instructions from this executable's path without inspecting or running siblings.
int refuse_native_install(const std::string& target) {
    std::cerr << "pulp upgrade: the native engine cannot install CLI tools.\n"
                 "If the Rust launcher works, run: pulp upgrade --install";
    if (!target.empty())
        std::cerr << " --to " << target;
    std::cerr << "\n";

#ifdef _WIN32
    std::wstring path(32768, L'\0');
    const auto n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    path.resize(n < path.size() ? n : 0);
    auto quoted = pulp::cli::windows_repair_directory(path);
#else
    const auto self = current_executable_path();
    std::string quoted;
    if (self.is_absolute() && self.has_filename() &&
        self.native().find_first_of("\r\n") == std::string::npos) {
        quoted = "'";
        for (const char c : self.parent_path().string()) {
            if (c == '\'')
                quoted += "'\\''";
            else
                quoted += c;
        }
        quoted += '\'';
    }
#endif
    if (quoted.empty()) {
        std::cerr << "The installation directory must be given. Replace the placeholder:\n# ";
        quoted = "'<absolute-install-directory>'";
    } else {
        std::cerr << "Otherwise, restore this directory with the installer:\n";
    }
#ifdef _WIN32
    std::cerr << "$env:PULP_INSTALL_DIR = " << quoted << "; ";
    if (!target.empty())
        std::cerr << "$env:PULP_VERSION = '" << target << "'; ";
    std::cerr << "irm https://www.generouscorp.com/pulp/install.ps1 | iex\n";
#else
    std::cerr << "curl -fsSL https://www.generouscorp.com/pulp/install.sh | sh -s -- --dir="
              << quoted;
    if (!target.empty())
        std::cerr << " --version=" << target;
    std::cerr << "\n";
#endif
    return 2;
}

} // namespace

// ── Cache location helpers (shared with pulp_cli.cpp dispatch path) ─────────

fs::path update_cache_path() {
    auto home = pulp_home();
    if (home.empty()) return {};
    return home / "update-cache.json";
}

namespace {

std::optional<std::vector<std::string>> release_parts(std::string& version) {
    if (!version.empty() && (version.front() == 'v' || version.front() == 'V'))
        version.erase(0, 1);
    static const std::regex shape(
        R"(^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(-([0-9A-Za-z-]+(\.[0-9A-Za-z-]+)*))?(\+[0-9A-Za-z-]+(\.[0-9A-Za-z-]+)*)?$)");
    std::smatch match;
    if (!std::regex_match(version, match, shape))
        return std::nullopt;
    std::vector<std::string> parts;
    for (int i = 1; i <= 3; ++i) {
        const auto text = match[i].str();
        uint64_t value;
        if (std::from_chars(text.data(), text.data() + text.size(), value).ec != std::errc{})
            return std::nullopt;
        parts.push_back(text);
    }
    std::istringstream pre(match[5].str());
    for (std::string part; std::getline(pre, part, '.');) {
        if (part.size() > 1 && part.front() == '0' &&
            part.find_first_not_of("0123456789") == std::string::npos)
            return std::nullopt;
        parts.push_back(part);
    }
    return parts;
}

bool release_is_newer(std::string installed, std::string latest) {
    const auto a = release_parts(installed), b = release_parts(latest);
    if (!a || !b || (a->size() == 4 && (*a)[3] == "dev"))
        return false;
    for (size_t i = 0; i < std::min(a->size(), b->size()); ++i) {
        if ((*a)[i] == (*b)[i])
            continue;
        const bool an = (*a)[i].find_first_not_of("0123456789") == std::string::npos;
        const bool bn = (*b)[i].find_first_not_of("0123456789") == std::string::npos;
        if (an != bn)
            return an;
        if (an && (*a)[i].size() != (*b)[i].size())
            return (*a)[i].size() < (*b)[i].size();
        return (*a)[i] < (*b)[i];
    }
    if (a->size() == b->size())
        return false;
    if (a->size() == 3 || b->size() == 3)
        return b->size() == 3;
    return a->size() < b->size();
}

int report_native_version(bool json, const std::string& from, const std::string& to) {
    const bool disabled = updates_disabled();
    const auto path = update_cache_path();
    const auto cache =
        disabled || !to.empty() || path.empty() ? std::nullopt : uc::read_cache_file(path);
    const std::string installed = from.empty() ? PULP_SDK_VERSION : from;
    auto latest = disabled ? std::string{} : cache ? cache->latest_version : to;
    if (!latest.empty() && !release_parts(latest)) {
        std::cerr << "pulp upgrade: invalid cached release version\n";
        return 2;
    }
    const auto url = cache ? cache->release_notes_url : std::string{};
    if (json) {
        using pulp::cli::json_string;
        const auto source = disabled          ? "disabled"
                            : !to.empty()     ? "override"
                            : !latest.empty() ? "cache"
                                              : "empty";
        std::cout << "{\"installed\":" << json_string(installed)
                  << ",\"latest\":" << json_string(latest) << ",\"is_newer\":"
                  << (!latest.empty() && release_is_newer(installed, latest) ? "true" : "false")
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
    if ((!to_override.empty() && !release_parts(to_override)) ||
        (!from_override.empty() && !release_parts(from_override))) {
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
    return refuse_native_install(to_override);
}
