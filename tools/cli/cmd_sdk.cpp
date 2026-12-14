// cmd_sdk.cpp — pulp sdk command

#include "cli_common.hpp"
#include "local_sdk_install.hpp"
#include "local_sdk_profile.hpp"
#include "sdk_release_list.hpp"
#include "shell_quote.hpp"
#include "shell_redirect.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <optional>
#include <sstream>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

namespace {

// One releases page via curl; headers go to a scratch file so the Link
// header survives alongside the body on stdout.
std::optional<pulp::cli::sdk_releases::Page> fetch_release_page(const std::string& url) {
    namespace fs = std::filesystem;
    static unsigned counter = 0;
    std::error_code ec;
    fs::path headers_path = fs::temp_directory_path(ec)
        / ("pulp-sdk-headers-"
           + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
           + "-" + std::to_string(counter++));
    std::string cmd = "curl -fsSL -D " + shell_quote(headers_path)
                      + " -H 'Accept: application/vnd.github+json' "
                      + shell_quote(url) + " 2>/dev/null";
#if defined(_WIN32)
    FILE* pipe = _popen(cmd.c_str(), "r");
#else
    FILE* pipe = popen(cmd.c_str(), "r");
#endif
    if (!pipe) return std::nullopt;
    pulp::cli::sdk_releases::Page page;
    char buf[4096];
    while (size_t n = fread(buf, 1, sizeof(buf), pipe)) page.body.append(buf, n);
#if defined(_WIN32)
    int rc = _pclose(pipe);
#else
    int rc = pclose(pipe);
#endif
    {
        std::ifstream in(headers_path, std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        page.headers = ss.str();
    }
    fs::remove(headers_path, ec);
    if (rc != 0 || page.body.empty()) return std::nullopt;
    return page;
}

} // namespace

int cmd_sdk(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cout << "pulp sdk — manage the Pulp SDK installation\n\n";
        std::cout << "Subcommands:\n";
        std::cout << "  install [--version X.Y.Z]   Download and cache the SDK from GitHub releases\n";
        std::cout << "  install --local             Build and install the SDK from the current checkout\n";
        std::cout << "  install --local --profile forge-dev [--print-path]\n";
        std::cout << "  install --local --profile forge-dev-vellum [--print-path]\n";
        std::cout << "                              Build an immutable arm64 Forge development SDK\n";
        std::cout << "  install --local --profile trace [--print-path]\n";
        std::cout << "                              Same, with Perfetto tracing compiled in.\n";
        std::cout << "                              Refuses to publish unless the built archives\n";
        std::cout << "                              really contain Perfetto. Development only —\n";
        std::cout << "                              never ship a binary built against it.\n";
        std::cout << "  available                   List SDK versions available on GitHub releases\n";
        std::cout << "  status                      Show installed SDK versions\n";
        std::cout << "  clean                       Remove all cached SDK versions\n";
        return 0;
    }

    auto home = pulp_home();
    if (home.empty()) {
        std::cerr << "Error: could not determine home directory.\n";
        return 1;
    }

    std::string sub = args[0];

    if (sub == "install") {
        std::vector<std::string> install_args(args.begin() + 1, args.end());
        const auto request =
            pulp::cli::local_sdk::parse_install_arguments(install_args, PULP_SDK_VERSION);
        if (!request.ok) {
            std::cerr << "pulp sdk install: " << request.error << "\n";
            return 2;
        }

        if (request.from_local) {
            auto repo_root = find_project_root();
            if (repo_root.empty()) {
                std::cerr << "Error: --local requires running from inside a Pulp checkout.\n";
                return 1;
            }
            ScopedStdoutRedirect redirect_progress(request.print_path);
            if (request.print_path && !redirect_progress.ready()) {
                std::cerr << "Error: could not reserve stdout for --print-path.\n";
                return 1;
            }
            if (!request.print_path)
                std::cout << "Building SDK from local checkout...\n";
            fs::path sdk;
            if (request.profile == pulp::cli::local_sdk::kTraceProfileName)
                sdk = ensure_trace_sdk(repo_root);
            else if (request.profile == pulp::cli::local_sdk::kForgeProfileName)
                sdk = ensure_forge_dev_sdk(repo_root);
            else if (request.profile == pulp::cli::local_sdk::kForgeVellumProfileName)
                sdk = ensure_forge_vellum_sdk(repo_root);
            else
                sdk = ensure_checkout_sdk(repo_root, request.version);
            if (sdk.empty()) {
                std::cerr << "SDK build failed.\n";
                return 1;
            }
            if (request.print_path) {
                if (!redirect_progress.write_original(sdk.string() + "\n")) {
                    std::cerr << "Error: could not write the SDK path to stdout.\n";
                    return 1;
                }
            } else if (request.profile == pulp::cli::local_sdk::kTraceProfileName) {
                // Name the next command. A developer who just paid for a traced
                // build should never have to guess how to get a trace out of it.
                std::cout << "Traced SDK installed at " << sdk.string() << "\n";
                std::cout << "  Build against it:  pulp build --sdk " << sdk.string() << "\n";
                std::cout << "  Then capture:      pulp trace start  ->  pulp trace stop\n";
                std::cout << "  Development only — do not ship binaries built against this SDK.\n";
            } else {
                std::cout << "SDK v" << request.version << " installed at " << sdk.string() << "\n";
            }
        } else {
            std::cout << "Downloading SDK v" << request.version << "...\n";
            auto sdk = ensure_sdk(request.version);
            if (sdk.empty()) {
                std::cerr << "SDK download failed.\n";
                return 1;
            }
            std::cout << "SDK v" << request.version << " installed at " << sdk.string() << "\n";
        }
        return 0;
    }

    if (sub == "status") {
        std::cout << "Pulp SDK Status\n";
        std::cout << "===============\n\n";

        auto sdk_base = home / "sdk";
        bool found = false;
        if (fs::exists(sdk_base)) {
            for (auto& entry : fs::directory_iterator(sdk_base)) {
                if (!entry.is_directory()) continue;
                auto ver = entry.path().filename().string();
                auto vt = entry.path() / "version.txt";
                if (fs::exists(vt)) {
                    std::cout << "  v" << ver << " (downloaded) — " << entry.path().string() << "\n";
                    found = true;
                }
            }
        }

        auto local_base = home / "sdk-local";
        if (fs::exists(local_base)) {
            for (auto& plat : fs::directory_iterator(local_base)) {
                if (!plat.is_directory()) continue;
                for (auto& ver_entry : fs::directory_iterator(plat.path())) {
                    if (!ver_entry.is_directory()) continue;
                    auto config = ver_entry.path() / "lib" / "cmake" / "Pulp" / "PulpConfig.cmake";
                    if (fs::exists(config)) {
                        std::cout << "  v" << ver_entry.path().filename().string()
                                  << " (local build, " << plat.path().filename().string()
                                  << ") — " << ver_entry.path().string() << "\n";
                        found = true;
                    }
                }
            }
        }

        auto dev_base = home / "sdk-dev";
        if (fs::exists(dev_base)) {
            for (auto& entry : fs::recursive_directory_iterator(dev_base)) {
                if (!entry.is_regular_file() || entry.path().filename() != "sdk-provenance.json")
                    continue;
                // Report the profile the marker itself claims rather than
                // assuming forge-dev: several profiles live under sdk-dev/, and
                // a prefix that misreports which one it is would be the same
                // class of defect the trace profile exists to prevent.
                std::string marker;
                {
                    std::ifstream in(entry.path());
                    marker.assign(std::istreambuf_iterator<char>(in),
                                  std::istreambuf_iterator<char>());
                }
                std::string profile = "unknown-profile";
                if (auto pos = marker.find("\"profile\""); pos != std::string::npos) {
                    auto open_quote = marker.find('"', marker.find(':', pos));
                    auto close_quote = marker.find('"', open_quote + 1);
                    if (open_quote != std::string::npos && close_quote != std::string::npos)
                        profile = marker.substr(open_quote + 1, close_quote - open_quote - 1);
                }
                std::cout << "  " << profile << " (development-only"
                          << (marker.find("\"tracing\": true") != std::string::npos
                                  ? ", Perfetto tracing"
                                  : "")
                          << ") — " << entry.path().parent_path().string() << "\n";
                found = true;
            }
        }

        if (!found) {
            std::cout << "  No SDK versions installed.\n";
            std::cout << "  Run: pulp sdk install\n";
        }
        // Print a one-line banner if a newer SDK is available on GitHub
        // Releases. Cached at ~/.pulp/cache/latest_release.txt with a 24h TTL
        // — no network call in the hot path most of the time.
        //
        // Only fire the banner against an actually-installed SDK
        // version. Falling back to
        // PULP_SDK_VERSION (the CLI's compile-time pin) here would
        // print contradictory output on a fresh machine: "No SDK
        // versions installed" followed by "installed: v..." against
        // the pin. Skip cleanly when nothing is installed.
        std::string installed = newest_installed_sdk();
        if (!installed.empty()) {
            maybe_print_newer_sdk_banner(installed);
        }
        return 0;
    }

    if (sub == "available") {
        // List SDK versions available on GitHub Releases. Shells out to `curl`
        // and parses the JSON response manually (no JSON dep needed — we only
        // want the `tag_name` values). Network failures degrade to a clear
        // message; ad-blockers / proxies are the common failure mode and we
        // don't want to mask them.
        std::string installed_pinned = PULP_SDK_VERSION;
        std::cout << "Pulp SDK — available releases\n";
        std::cout << "==============================\n\n";

        std::string url = "https://api.github.com/repos/"
                          + std::string(PULP_GITHUB_REPO)
                          + "/releases?per_page=100";
        auto listing = pulp::cli::sdk_releases::collect(url, fetch_release_page);
        if (listing.failed) {
            std::cerr << "Error: GitHub releases query failed (" << listing.error << ").\n";
            std::cerr << "  Check: curl -fsSL " << url << "\n";
            return 1;
        }
        if (listing.versions.empty()) {
            std::cout << "  (no releases found)\n";
            return 0;
        }
        for (const auto& v : listing.versions) {
            std::cout << "  v" << v;
            if (v == installed_pinned) std::cout << "  (CLI's pinned SDK version)";
            std::cout << "\n";
        }
        if (listing.truncated) {
            std::cout << "\nList truncated after "
                      << pulp::cli::sdk_releases::kMaxPages
                      << " pages of releases; older SDK versions are not shown.\n";
        }
        std::cout << "\nInstall with: pulp sdk install --version <X.Y.Z>\n";
        return 0;
    }

    if (sub == "clean") {
        auto sdk_base = home / "sdk";
        auto local_base = home / "sdk-local";
        auto build_base = home / "sdk-build";
        auto dev_base = home / "sdk-dev";
        auto dev_build_base = home / "sdk-build-dev";
        auto dev_source_base = home / "sdk-source-dev";
        int removed = 0;
        for (auto* dir :
             {&sdk_base, &local_base, &build_base, &dev_base, &dev_build_base, &dev_source_base}) {
            if (fs::exists(*dir)) {
                fs::remove_all(*dir);
                ++removed;
            }
        }
        std::cout << "Removed " << removed << " SDK cache directories.\n";
        return 0;
    }

    std::cerr << "Unknown sdk subcommand: " << sub << "\n";
    std::cerr << "Run `pulp sdk` for usage.\n";
    return 1;
}
