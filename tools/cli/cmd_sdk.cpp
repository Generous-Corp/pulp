// cmd_sdk.cpp — pulp sdk command

#include "cli_common.hpp"
#include "local_sdk_install.hpp"
#include "local_sdk_profile.hpp"
#include "shell_redirect.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <regex>
#include <string>
#include <vector>

namespace {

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

        // One request per page, following pagination until a page has no
        // releases or the page cap is reached. PULP_SDK_RELEASES_URL replaces
        // the endpoint ("{page}" is substituted with the page number) so a
        // fixture can serve the pages without the network.
        constexpr int kMaxPages = 10;
        std::string url_template = "https://api.github.com/repos/" + std::string(PULP_GITHUB_REPO) +
                                   "/releases?per_page=100&page={page}";
        if (const char* override_url = std::getenv("PULP_SDK_RELEASES_URL");
            override_url && *override_url) {
            url_template = override_url;
        }

        // Match each `tag_name`, then read the `prerelease` flag that follows
        // it within the same release object (before the next `tag_name`).
        // Custom raw-string delimiter `RE` — the default `R"(...)"` form
        // closes prematurely at the first `)"` inside the regex.
        std::regex tag_re(R"RE("tag_name"\s*:\s*"([^"]*)")RE");
        std::regex prerelease_re(R"RE("prerelease"\s*:\s*(true|false))RE");
        std::regex sdk_tag_re(R"RE(v([0-9]+\.[0-9]+\.[0-9]+))RE");

        std::vector<std::string> tags;
        int pages_fetched = 0;
        bool hit_cap = false;
        for (int page = 1; page <= kMaxPages; ++page) {
            std::string url = url_template;
            const auto at = url.find("{page}");
            if (at != std::string::npos)
                url.replace(at, 6, std::to_string(page));
            std::string cmd = "curl -fsSL -H 'Accept: application/vnd.github+json' " +
                              shell_quote(url) + " 2>/dev/null";
            // Mirror the _WIN32 popen/pclose mapping used elsewhere in
            // tools/cli/ so this builds on the Windows
            // CLI lane. Other call sites (cmd_overflow.cpp, cmd_macos.cpp,
            // update_check.cpp) carry the same pattern.
#if defined(_WIN32)
            FILE* pipe = _popen(cmd.c_str(), "r");
#else
            FILE* pipe = popen(cmd.c_str(), "r");
#endif
            if (!pipe) {
                std::cerr << "Error: could not invoke curl.\n";
                return 1;
            }
            std::string body;
            char buf[4096];
            while (size_t n = fread(buf, 1, sizeof(buf), pipe)) {
                body.append(buf, n);
            }
#if defined(_WIN32)
            int rc = _pclose(pipe);
#else
            int rc = pclose(pipe);
#endif
            if (rc != 0 || body.empty()) {
                std::cerr << "Error: GitHub releases query failed";
                if (rc != 0)
                    std::cerr << " (curl exit " << rc << ")";
                std::cerr << ".\n";
                std::cerr << "  Check: curl -fsSL " << url << "\n";
                return 1;
            }
            ++pages_fetched;

            std::vector<std::smatch> releases;
            for (auto it = std::sregex_iterator(body.begin(), body.end(), tag_re);
                 it != std::sregex_iterator{}; ++it) {
                releases.push_back(*it);
            }
            if (releases.empty())
                break; // past the last page

            for (std::size_t r = 0; r < releases.size(); ++r) {
                const auto from = releases[r].position(0) + releases[r].length(0);
                const auto to = r + 1 < releases.size()
                                    ? static_cast<std::size_t>(releases[r + 1].position(0))
                                    : body.size();
                const std::string object = body.substr(from, to - from);
                std::smatch pre;
                if (std::regex_search(object, pre, prerelease_re) && pre[1].str() == "true")
                    continue;
                const std::string tag = releases[r][1].str();
                std::smatch sdk;
                if (!std::regex_match(tag, sdk, sdk_tag_re))
                    continue;
                const std::string version = sdk[1].str();
                if (std::find(tags.begin(), tags.end(), version) == tags.end())
                    tags.push_back(version);
            }
            if (page == kMaxPages)
                hit_cap = true;
        }

        if (tags.empty()) {
            std::cout << "  (no releases found)\n";
        } else {
            for (const auto& v : tags) {
                std::cout << "  v" << v;
                if (v == installed_pinned)
                    std::cout << "  (CLI's pinned SDK version)";
                std::cout << "\n";
            }
        }
        if (hit_cap) {
            std::cout << "\n  (list truncated after " << kMaxPages
                      << " pages; older releases are not shown)\n";
        }
        if (tags.empty())
            return 0;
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
