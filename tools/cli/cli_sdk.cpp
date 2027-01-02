// cli_sdk.cpp — SDK resolution, project-config, and version-banner
// helpers for the pulp CLI.
//
// Owns SDK cache/checkout resolution, pulp.toml + project-CMake version
// reads, the newer-SDK banner, CLI/project compatibility enforcement,
// PR-workflow + user-config accessors, and the pinned-Shipyard-version
// probe. Public functions stay declared in cli_common.hpp; this file
// contains their definitions plus file-local helpers.

#include "cli_common.hpp"
#include "fetchcontent_cache.hpp"
#include "move_directory.hpp"
#include "powershell_download.hpp"
#include "private_temp_dir.hpp"
#include "release_checksum.hpp"
#include "upgrade_url.hpp"
#include "release_floors_gen.h"
#include "tar_program.hpp"
#include "tartci_lease.hpp"
#include "version_diag.hpp"
#include "update_check.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <map>
#include <optional>
#include <regex>
#include <sstream>
#include <thread>
#include <tuple>

#include <pulp/platform/child_process.hpp>
#include <pulp/runtime/system.hpp>

// SDK / Config

bool source_checkout_dependencies_enabled(const fs::path& project_root,
                                          const fs::path& cache_path) {
    std::ifstream contract_file(project_root / "tools/deps/shared-source-contract.txt");
    std::ifstream cache(cache_path);
    if (!contract_file || !cache) return false;
    std::string expected_contract;
    std::getline(contract_file, expected_contract);
    expected_contract = trim(expected_contract);
    if (expected_contract.empty()) return false;

    bool has_vst3 = false;
    bool requires_dependencies = false;
    bool has_ausdk = false;
    bool has_ausdk_requirement = false;
    bool requires_ausdk = false;
    bool contract_matches = false;
    std::string line;
    while (std::getline(cache, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const auto key = trim(line.substr(0, eq));
        auto value = trim(line.substr(eq + 1));
        if (key == "PULP_CHECKOUT_DEPENDENCY_CONTRACT:INTERNAL") {
            contract_matches = value == expected_contract;
            continue;
        }
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        const bool enabled = value == "on" || value == "true" || value == "1" || value == "yes";
        if (key == "PULP_HAS_VST3:INTERNAL") has_vst3 = enabled;
        if (key == "PULP_REQUIRE_CHECKOUT_DEPENDENCIES:BOOL") requires_dependencies = enabled;
        if (key == "PULP_HAS_AUSDK:INTERNAL") has_ausdk = enabled;
        if (key == "PULP_CHECKOUT_REQUIRES_AUSDK:INTERNAL") {
            has_ausdk_requirement = true;
            requires_ausdk = enabled;
        }
    }
    const bool vst3_link_ready = fs::exists(project_root / "external/vst3sdk/pluginterfaces");
    const bool ausdk_link_ready = !requires_ausdk
        || fs::exists(project_root / "external/AudioUnitSDK/include/AudioUnitSDK/AUBase.h");
    return contract_matches && requires_dependencies && has_vst3 && has_ausdk_requirement
        && vst3_link_ready && ausdk_link_ready && (!requires_ausdk || has_ausdk);
}

fs::path pulp_home() {
    if (auto pulp_home_env = pulp::runtime::get_env("PULP_HOME"))
        return fs::path(*pulp_home_env);

    auto home = pulp::runtime::get_env("HOME");
#ifdef _WIN32
    if (!home) home = pulp::runtime::get_env("USERPROFILE");
#endif
    if (!home) return {};
    return fs::path(*home) / ".pulp";
}

fs::path sdk_cache_path(const std::string& version) {
    return pulp_home() / "sdk" / version;
}

// Shell command that downloads `url` to `dest`; non-zero exit on any failure,
// including an HTTP error status. Windows uses the direct process API below so
// cmd.exe cannot expand percent signs in a user-controlled path.
#ifndef _WIN32
static std::string download_command(const std::string& url, const std::string& dest) {
    return "curl -fsSL -o " + shell_quote(dest) + " " + shell_quote(url);
}
#endif

static int download_file(const std::string& url, const fs::path& dest, const std::string& label) {
#ifdef _WIN32
    const auto result = pulp::platform::exec(
        "powershell", pulp::cli::powershell_download_arguments(url, dest), 300000);
    if (!result.stderr_output.empty())
        std::cerr << result.stderr_output;
    return result.exit_code;
#else
    return run_with_spinner(download_command(url, dest.string()), label);
#endif
}

static void remove_tree(const fs::path& path) {
    std::error_code ec;
    fs::remove_all(path, ec);
}

fs::path local_sdk_cache_path(const std::string& version) {
    return pulp_home() / "sdk-local" / detect_platform() / version;
}

// SDK tarball filename helpers live in tools/cli/sdk_cache_paths.cpp so
// the matching unit test can compile + link them standalone.

std::string detect_platform() {
#ifdef __APPLE__
    #if defined(__aarch64__) || defined(__arm64__)
        return "darwin-arm64";
    #else
        return "darwin-x64";
    #endif
#elif defined(_WIN32)
    #if defined(_M_ARM64) || defined(__aarch64__) || defined(__arm64__)
        return "windows-arm64";
    #else
        return "windows-x64";
    #endif
#elif defined(__linux__)
    #if defined(__aarch64__)
        return "linux-arm64";
    #else
        return "linux-x64";
    #endif
#else
    return "unknown";
#endif
}

// ── Newer-SDK-available banner ──────────────────────────────────────────
//
// Emit a one-line banner when a newer SDK is available on GitHub Releases. To
// keep CLI invocations fast and avoid hitting GitHub on every command, we cache
// the result at `~/.pulp/cache/latest_release.txt` with a 24h TTL. Cache is
// plain text — first line is the version string (no leading `v`), second line
// is the Unix timestamp of the fetch. Cache miss / stale → opportunistic
// refresh via curl with a hard 2s timeout so a slow network never blocks the
// user.

namespace {

constexpr int kLatestReleaseCacheTtlSeconds = 24 * 60 * 60;

fs::path latest_release_cache_path() {
    auto home = pulp_home();
    return home.empty() ? fs::path{} : (home / "cache" / "latest_release.txt");
}

bool semver_strictly_greater(const std::string& a, const std::string& b) {
    // Compare two `X.Y.Z` strings. Returns true iff a > b. Tolerates
    // a leading `v` on either side and any pre-release suffix (which
    // we ignore — pre-releases are intentionally not surfaced by the
    // banner, the user opted into them by installing).
    auto parse = [](std::string s) -> std::array<int, 3> {
        if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s.erase(0, 1);
        auto dash = s.find('-');
        if (dash != std::string::npos) s.resize(dash);
        std::array<int, 3> out{0, 0, 0};
        std::sscanf(s.c_str(), "%d.%d.%d", &out[0], &out[1], &out[2]);
        return out;
    };
    auto pa = parse(a);
    auto pb = parse(b);
    return pa > pb;
}

}  // namespace

std::string latest_available_sdk_version() {
    auto cache = latest_release_cache_path();
    if (cache.empty()) return {};

    // Try cache first.
    if (fs::exists(cache)) {
        std::ifstream in(cache);
        std::string version_line, timestamp_line;
        std::getline(in, version_line);
        std::getline(in, timestamp_line);
        try {
            auto ts = std::stoll(timestamp_line);
            auto now = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            if (!version_line.empty()
                && (now - ts) < kLatestReleaseCacheTtlSeconds) {
                return version_line;
            }
        } catch (...) {
            // Bad cache — fall through to refresh.
        }
    }

    // Refresh — 2s timeout so a slow network never costs the user
    // more than ~2 seconds. Failure is silent (returns empty); the
    // banner just doesn't print this run.
    std::string url = "https://api.github.com/repos/"
                      + std::string(PULP_GITHUB_REPO)
                      + "/releases/latest";
    std::string cmd = "curl -fsSL --max-time 2 -H 'Accept: application/vnd.github+json' "
                      + shell_quote(url) + " 2>/dev/null";
    // Mirror the _WIN32 popen/pclose mapping used elsewhere in
    // tools/cli/ so this builds on Windows.
#if defined(_WIN32)
    FILE* pipe = _popen(cmd.c_str(), "r");
#else
    FILE* pipe = popen(cmd.c_str(), "r");
#endif
    if (!pipe) return {};
    std::string body;
    char buf[4096];
    while (size_t n = fread(buf, 1, sizeof(buf), pipe)) body.append(buf, n);
#if defined(_WIN32)
    if (_pclose(pipe) != 0 || body.empty()) return {};
#else
    if (pclose(pipe) != 0 || body.empty()) return {};
#endif

    // Custom raw-string delimiter `RE` — the default `R"(...)"` form
    // would close at the first `)"` inside the regex (after the
    // version-capture group), splitting the literal. CI on GCC caught
    // this. The delimiter eliminates the ambiguity.
    std::regex tag_re(R"RE("tag_name"\s*:\s*"v?([0-9]+\.[0-9]+\.[0-9]+)")RE");
    std::smatch m;
    if (!std::regex_search(body, m, tag_re)) return {};
    std::string version = m[1].str();

    // Write cache (best-effort; ignore failures).
    std::error_code ec;
    fs::create_directories(cache.parent_path(), ec);
    if (!ec) {
        std::ofstream out(cache);
        if (out) {
            auto now = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            out << version << "\n" << now << "\n";
        }
    }
    return version;
}

void maybe_print_newer_sdk_banner(const std::string& installed) {
    if (installed.empty()) return;
    auto latest = latest_available_sdk_version();
    if (latest.empty()) return;
    if (!semver_strictly_greater(latest, installed)) return;
    std::cout << "  (Note: Pulp SDK v" << latest << " is available — installed: v" << installed
              << ". Run `pulp sdk install --version " << latest << "` to update.)\n";
}

fs::path ensure_sdk(const std::string& version) {
    auto sdk_dir = sdk_cache_path(version);

    // Already cached?
    if (fs::exists(sdk_dir / "version.txt")) {
        return sdk_dir;
    }

    auto platform = detect_platform();
    if (platform == "unknown") {
        std::cerr << "Error: unsupported platform for SDK download.\n";
        return {};
    }

    std::string ext = (platform.find("windows") != std::string::npos) ? "tar.gz" : "tar.gz";
    std::string tarball = "pulp-sdk-" + platform + ".tar.gz";
    std::string url = "https://github.com/" + std::string(PULP_GITHUB_REPO)
                    + "/releases/download/v" + version + "/" + tarball;

    if (!pulp::cli::pulp_release_version_is_well_formed(version)) {
        std::cerr << "Error: '" << version
                  << "' is not a release version (expected M.m.p, e.g. 0.2.0)\n";
        return {};
    }
    std::cout << "Downloading Pulp SDK v" << version << " (" << platform << ")...\n";

    // Create cache directory
    fs::create_directories(sdk_dir);

    // Verify-then-extract runs in a directory this process created exclusively
    // under the user's own Pulp home, never a predictable name in the shared
    // system temp dir.
    const fs::path tmp_root = pulp_home() / "tmp";
    const auto private_dir =
        pulp::cli::make_private_temp_dir(tmp_root, "pulp-sdk-download-" + version);
    if (!private_dir) {
        std::cerr << "Error: could not create a private download directory under " << tmp_root
                  << "\n";
        fs::remove_all(sdk_dir);
        return {};
    }
    const auto& tmp_dir = *private_dir;

    // Download
    const fs::path archive_path = tmp_dir / tarball;
    int rc = download_file(url, archive_path, "Downloading SDK");
    if (rc != 0) {
        std::cerr << "Error: failed to download SDK from:\n  " << url << "\n";
        std::cerr << "Check your internet connection or download manually.\n";
        fs::remove_all(sdk_dir);
        remove_tree(tmp_dir);
        return {};
    }

    // Verify against the release's SHA256SUMS before anything extracts it.
    {
        namespace relcheck = pulp::cli::release_checksum;
        const std::string sums_name(relcheck::kManifestAssetName);
        const fs::path sums_path = tmp_dir / sums_name;
        const std::string sums_url = "https://github.com/" + std::string(PULP_GITHUB_REPO) +
                                     "/releases/download/v" + version + "/" + sums_name;
        std::optional<std::string> sums;
        if (download_file(sums_url, sums_path, "Downloading checksum manifest") == 0)
            sums = read_file_contents(sums_path);
        const auto verdict = relcheck::verify_release_archive(
            archive_path, tarball, version, PULP_RELEASE_CHECKSUM_MANIFEST_FLOOR, sums);
        if (!verdict.ok()) {
            std::cerr << "Error: " << verdict.message << "\n";
            std::cerr << "  Verify by hand from: https://github.com/" << PULP_GITHUB_REPO
                      << "/releases/tag/v" << version << "\n";
            fs::remove_all(sdk_dir);
            remove_tree(tmp_dir);
            return {};
        }
        if (verdict.status == relcheck::Status::unverified_legacy)
            std::cerr << "WARNING: " << verdict.message << "\n";
        else
            std::cout << "  " << verdict.message << "\n";
    }

    // Extract through the direct process API so a SystemRoot or temporary path
    // containing shell metacharacters remains data rather than command syntax.
    std::cout << "Extracting SDK...\n";
    const auto extract_result =
        pulp::platform::exec(pulp::cli::tar_executable(),
                             pulp::cli::tar_extract_arguments(archive_path, tmp_dir), 120000);
    rc = extract_result.exit_code;
    if (rc != 0 && !extract_result.stderr_output.empty())
        std::cerr << extract_result.stderr_output;
    if (rc != 0) {
        std::cerr << "Error: failed to extract SDK archive.\n";
        fs::remove_all(sdk_dir);
        remove_tree(tmp_dir);
        return {};
    }

    // Move extracted SDK into cache location
    auto extracted = tmp_dir / "pulp-sdk";
    if (!fs::exists(extracted)) {
        extracted = tmp_dir;
    }

    try {
        pulp::cli::move_directory_contents(extracted, sdk_dir);
    } catch (const std::exception& e) {
        std::cerr << "Error installing SDK to cache: " << e.what() << "\n";
        fs::remove_all(sdk_dir);
        remove_tree(tmp_dir);
        return {};
    }

    remove_tree(tmp_dir);

    if (!fs::exists(sdk_dir / "version.txt")) {
        std::cerr << "Error: SDK installation incomplete — version.txt not found.\n";
        fs::remove_all(sdk_dir);
        return {};
    }

    print_ok("SDK v" + version + " cached at " + sdk_dir.string());
    return sdk_dir;
}

int ensure_checkout_dependencies(const fs::path& repo_root) {
    if (const char* skip = std::getenv("PULP_SKIP_DEPENDENCY_BOOTSTRAP");
        skip && std::string(skip) != "0") {
        print_warn("Skipping checkout dependency bootstrap because "
                   "PULP_SKIP_DEPENDENCY_BOOTSTRAP is set");
        return 0;
    }

    auto script = repo_root /
#ifdef _WIN32
        "setup.ps1";
#else
        "setup.sh";
#endif
    if (!fs::exists(script)) {
        std::cerr << "Error: bootstrap script not found in checkout at " << repo_root.string() << "\n";
        return 1;
    }

#ifdef _WIN32
    std::string cmd = "powershell -NoProfile -ExecutionPolicy Bypass -File "
        + shell_quote(script) + " --deps-only --non-interactive";
#else
    std::string cmd = "cd " + shell_quote(repo_root)
        + " && ./setup.sh --deps-only --non-interactive";
#endif
    return run_with_spinner(cmd, "Preparing checkout dependencies");
}

fs::path ensure_checkout_sdk(const fs::path& repo_root, const std::string& version) {
    auto sdk_dir = local_sdk_cache_path(version);
    auto config = sdk_dir / "lib" / "cmake" / "Pulp" / "PulpConfig.cmake";
    if (fs::exists(config) && fs::exists(sdk_dir / "version.txt")) {
        return sdk_dir;
    }

    if (ensure_checkout_dependencies(repo_root) != 0) {
        return {};
    }

    auto build_dir = pulp_home() / "sdk-build" / (detect_platform() + "-" + version);
    fs::create_directories(build_dir.parent_path());
    fs::create_directories(sdk_dir);

    std::string configure_cmd =
        "cmake -S " + shell_quote(repo_root.string()) + " -B " + shell_quote(build_dir.string()) +
        " -DCMAKE_BUILD_TYPE=Release" + " -DCMAKE_INSTALL_PREFIX=" + shell_quote(sdk_dir.string()) +
        // The from-source SDK cache is a developer SDK, not a release
        // artifact, by decision: it keeps the dev profile
        // (tools/cmake/PulpProfiles.cmake) so hot reload and the dev bridge
        // keep working for a project built against it, its stamp records
        // build_profile "dev", and it passes the stripped set explicitly: no
        // tests, examples or audio probes, and the shell exec/execAsync JS
        // bridge compiled out. Do not "harden" this to release:
        // pulp-test-cli-local-sdk-profile reads this configure out of the
        // source and fails on it. A release SDK comes only from
        // release-cli.yml with PULP_PROFILE=release.
        " -DPULP_PROFILE=dev" + " -DPULP_BUILD_TESTS=OFF" + " -DPULP_BUILD_EXAMPLES=OFF" +
        " -DPULP_ENABLE_AUDIO_PROBES=OFF" +
        " -DPULP_DEV_BRIDGE_EXEC=OFF"
        // Disable the standalone visual Cmd+I overlay in this local SDK build.
        // This option does not itself prove endpoint or archive stripping; GPU
        // is disabled separately below.
        + " -DPULP_ENABLE_INSPECTOR=OFF"
        // Strip the design-import authoring subsystem (importers, codegen, lock,
        // runtime design-import) from the shipped SDK. The runtime W3C token API
        // stays. Re-enable with -DPULP_ENABLE_DESIGN_IMPORT=ON for a plugin that
        // needs runtime design import.
        + " -DPULP_ENABLE_DESIGN_IMPORT=OFF" +
        " -DPULP_ENABLE_GPU=OFF"
        // Projects built against this SDK use Pulp's own view headers, so it
        // keeps Pulp's UI where a source build would default to Vellum's.
        // `pulp sdk install --local --profile forge-dev-vellum` builds the other.
        + " -DPULP_UI_FROM_VELLUM_IN_TREE=OFF";
    if (run_with_spinner(configure_cmd, "Configuring local SDK") != 0) {
        return {};
    }

    // SDK installation is an execution-bearing build just like `pulp build`.
    // Use the same lease/QoS/watchdog/lock policy so a checkout-triggered SDK
    // materialization cannot oversubscribe the host or race another build in
    // the same directory.
    if (run_governed_cmake_build(repo_root, build_dir, {"--target", "install"}, "sdk-checkout",
                                 GovernedBuildOutput::Spinner, "Installing local SDK",
                                 "Error: could not acquire build capacity: ") != 0) {
        return {};
    }

    if (!fs::exists(config)) {
        std::cerr << "Error: local SDK installation incomplete �� " << config.string() << " not found.\n";
        return {};
    }

    print_ok("Local SDK cached at " + sdk_dir.string());
    return sdk_dir;
}

std::string read_pulp_toml_value(const fs::path& project_root, const std::string& key) {
    auto toml_path = project_root / "pulp.toml";
    if (!fs::exists(toml_path)) return {};

    std::ifstream f(toml_path);
    std::string line;
    while (std::getline(f, line)) {
        auto stripped = trim(line);
        if (stripped.empty() || stripped.front() == '#') continue;

        auto pos = stripped.find(key);
        if (pos != 0) continue;

        auto eq = stripped.find('=', key.size());
        if (eq == std::string::npos) continue;

        auto between_key_and_eq = stripped.substr(key.size(), eq - key.size());
        if (!trim(between_key_and_eq).empty()) continue;

        auto q1 = stripped.find('"', eq + 1);
        auto q2 = stripped.find('"', q1 + 1);
        if (q1 != std::string::npos && q2 != std::string::npos) {
            return stripped.substr(q1 + 1, q2 - q1 - 1);
        }
    }
    return {};
}

// Return the newest semver triple under ~/.pulp/sdk/<x.y.z>/. Skips
// directories whose name doesn't parse as semver, and skips entries
// without a version.txt (those are interrupted installs). Used by
// the "latest" floating-SDK resolution in read_sdk_version.
std::string newest_installed_sdk() {
    auto home = pulp_home();
    if (home.empty()) return {};
    auto sdk_base = home / "sdk";
    if (!fs::exists(sdk_base)) return {};

    auto parse_triple = [](const std::string& s, int& maj, int& min, int& patch) -> bool {
        maj = min = patch = -1;
        std::size_t i = 0;
        auto eat = [&](int& out) {
            if (i >= s.size() || s[i] < '0' || s[i] > '9') return false;
            int v = 0;
            while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
                v = v * 10 + (s[i] - '0'); ++i;
            }
            out = v; return true;
        };
        if (!eat(maj)) return false;
        if (i >= s.size() || s[i] != '.') return false; ++i;
        if (!eat(min)) return false;
        if (i >= s.size() || s[i] != '.') return false; ++i;
        if (!eat(patch)) return false;
        return true;
    };

    std::string best;
    int bM = -1, bm = -1, bp = -1;
    for (auto& entry : fs::directory_iterator(sdk_base)) {
        if (!entry.is_directory()) continue;
        auto ver = entry.path().filename().string();
        int M, m, p;
        if (!parse_triple(ver, M, m, p)) continue;
        if (!fs::exists(entry.path() / "version.txt")) continue;
        bool newer = best.empty() || M > bM ||
                     (M == bM && m > bm) ||
                     (M == bM && m == bm && p > bp);
        if (newer) { best = ver; bM = M; bm = m; bp = p; }
    }
    return best;
}

std::string read_raw_sdk_version(const fs::path& project_root) {
    return read_pulp_toml_value(project_root, "sdk_version");
}

bool is_floating_sdk(const fs::path& project_root) {
    auto raw = read_raw_sdk_version(project_root);
    if (raw.empty()) return false;  // no project / no pin = not floating
    // Case-insensitive compare against "latest"
    std::string lower;
    lower.reserve(raw.size());
    for (char c : raw) lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return lower == "latest";
}

std::string read_sdk_version(const fs::path& project_root) {
    auto version = read_raw_sdk_version(project_root);
    // Empty (no pulp.toml or no sdk_version key) preserves legacy
    // behavior: fall back to the CLI's own SDK version. This is the
    // "no project at all" path — read_sdk_version is called from
    // contexts that have no project root, and returning newest-installed
    // there would surprise downstream code that expects PULP_SDK_VERSION.
    if (version.empty()) return PULP_SDK_VERSION;
    // Floating SDK mode: ONLY an explicit `sdk_version = "latest"`
    // resolves to the newest installed SDK at command time. The CLI's
    // own SDK version is the final fallback when no SDKs are installed
    // under ~/.pulp/sdk/ yet — common on a fresh `curl install.sh`
    // machine before the user has run `pulp sdk install`.
    std::string lower;
    lower.reserve(version.size());
    for (char c : version) lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lower == "latest") {
        auto resolved = newest_installed_sdk();
        if (!resolved.empty()) return resolved;
        return PULP_SDK_VERSION;
    }
    if (version.front() == 'v' || version.front() == 'V')
        version.erase(0, 1);
    return version;
}

fs::path read_sdk_path_hint(const fs::path& project_root) {
    auto value = read_pulp_toml_value(project_root, "sdk_path");
    return value.empty() ? fs::path{} : fs::path(value);
}

fs::path read_sdk_checkout_hint(const fs::path& project_root) {
    auto value = read_pulp_toml_value(project_root, "sdk_checkout");
    return value.empty() ? fs::path{} : fs::path(value);
}

static bool sdk_config_exists(const fs::path& sdk_dir) {
    if (sdk_dir.empty()) return false;
    return fs::exists(sdk_dir / "lib" / "cmake" / "Pulp" / "PulpConfig.cmake");
}

static std::string read_sdk_dir_version(const fs::path& sdk_dir) {
    auto version_file = sdk_dir / "version.txt";
    if (!fs::exists(version_file)) return {};
    std::ifstream f(version_file);
    if (!f.is_open()) return {};
    std::string line;
    std::getline(f, line);
    return trim(line);
}

StandaloneSdkResolution resolve_standalone_sdk(const fs::path& project_root,
                                               bool materialize) {
    StandaloneSdkResolution out;
    out.requested_version = read_sdk_version(project_root);
    out.sdk_path_hint = read_sdk_path_hint(project_root);
    out.sdk_checkout_hint = read_sdk_checkout_hint(project_root);

    if (!out.sdk_path_hint.empty()) {
        out.sdk_path_config_ready = sdk_config_exists(out.sdk_path_hint);
        if (out.sdk_path_config_ready) {
            out.sdk_path_version = read_sdk_dir_version(out.sdk_path_hint);
            out.sdk_path_version_known = !out.sdk_path_version.empty();
            if (out.sdk_path_version_known) {
                auto actual = out.sdk_path_version;
                if (!actual.empty() && (actual.front() == 'v' || actual.front() == 'V')) {
                    actual.erase(0, 1);
                }
                out.sdk_path_version_matches = actual == out.requested_version;
                if (out.sdk_path_version_matches) {
                    out.resolved_sdk_dir = out.sdk_path_hint;
                    out.used_sdk_path_hint = true;
                    return out;
                }
                out.warning = "sdk_path points at SDK v" + actual +
                              " but pulp.toml requests v" +
                              out.requested_version + "; ignoring sdk_path";
            } else {
                out.sdk_path_custom_unverifiable = true;
                out.resolved_sdk_dir = out.sdk_path_hint;
                out.used_sdk_path_hint = true;
                return out;
            }
        }
    }

    if (!out.sdk_checkout_hint.empty() && fs::exists(out.sdk_checkout_hint)) {
        if (materialize) {
            out.resolved_sdk_dir = ensure_checkout_sdk(out.sdk_checkout_hint,
                                                       out.requested_version);
            if (!out.resolved_sdk_dir.empty()) return out;
        } else {
            auto local = local_sdk_cache_path(out.requested_version);
            if (sdk_config_exists(local)) {
                out.resolved_sdk_dir = local;
                return out;
            }
        }
    }

    auto downloaded = sdk_cache_path(out.requested_version);
    if (sdk_config_exists(downloaded)) {
        out.resolved_sdk_dir = downloaded;
        return out;
    }

    if (materialize) {
        out.resolved_sdk_dir = ensure_sdk(out.requested_version);
    }
    return out;
}

bool enforce_project_cli_compatibility(const fs::path& project_root,
                                       const std::string& command_name,
                                       bool allow_unsupported_sdk) {
    if (allow_unsupported_sdk || project_root.empty()) return true;

    namespace vd = pulp::cli::version_diag;
    const auto bare = [](std::string value) {
        if (!value.empty() && (value.front() == 'v' || value.front() == 'V'))
            value.erase(0, 1);
        return value;
    };
    const auto cli = vd::parse_semver(PULP_SDK_VERSION);
    const auto raw_sdk = read_raw_sdk_version(project_root);
    const auto sdk = read_sdk_version(project_root);
    auto project_cli_min = vd::read_project_cli_min_version(project_root);
    for (const auto& [key, raw, valid] :
         {std::tuple{"sdk_version", raw_sdk, pulp::cli::pulp_release_version_is_well_formed(sdk)},
          std::tuple{"cli_min_version", project_cli_min.raw, project_cli_min.comparable}}) {
        if (!raw.empty() && !valid) {
            std::cerr << "Error: " << command_name << " blocked: invalid " << key
                      << " in pulp.toml (expected X.Y.Z, optionally prefixed with v).\n";
            return false;
        }
    }
    project_cli_min.raw = bare(project_cli_min.raw);
    const auto project_sdk = vd::parse_semver(sdk);
    auto preflight = vd::analyze_execution_preflight(cli, project_sdk, project_cli_min);
    if (preflight.supported) return true;

    auto format_semver = [](const vd::Semver& value) {
        return value.raw.empty() ? std::string("(unknown)")
                                 : "v" + value.raw;
    };

    std::cerr << "Error: " << command_name
              << " blocked: project requires a newer Pulp CLI.\n";
    std::cerr << "  Installed CLI: " << format_semver(cli) << "\n";
    if (!project_sdk.raw.empty()) {
        std::cerr << "  Project SDK:   " << format_semver(project_sdk) << "\n";
    }
    if (project_cli_min.comparable) {
        std::cerr << "  CLI minimum:   " << format_semver(project_cli_min) << "\n";
    }
    std::cerr << "  Project root:  " << project_root.string() << "\n";
    for (const auto& blocker : preflight.blockers) {
        std::cerr << "  - " << blocker << "\n";
    }
    std::cerr << "\n";
    const auto& minimum = preflight.required_cli.raw;
    std::cerr << "With the Rust launcher, run `pulp upgrade --check-only`. "
              << "If it reports " << minimum << ", run `pulp upgrade --install --to " << minimum
              << "` and retry. If it reports a newer release, use that version.\n";
    std::cerr << "Use `pulp doctor --versions` to inspect the mismatch.\n";
    std::cerr << "If you need to bypass this guard, rerun with "
              << "`--allow-unsupported-sdk` (unsupported).\n";
    return false;
}

bool cache_preflight_check(const fs::path& project_root,
                           const std::string& command_name) {
    namespace fcc = pulp::cli::fetchcontent_cache;

    // Escape hatch — CI environments that intentionally maintain a
    // sealed cache can opt out. Mirrors the `--allow-unsupported-sdk`
    // shape used by the version preflight above.
    if (const char* skip = std::getenv("PULP_SKIP_CACHE_PREFLIGHT");
        skip && skip[0] != '\0' && std::string(skip) != "0") {
        return true;
    }

    auto cache_root = fcc::default_cache_root();
    if (cache_root.empty()) return true;  // no derivable cache root → nothing to check

    fcc::DeclaredRefs refs;
    if (!project_root.empty()) {
        refs = fcc::parse_declared_refs_from_file(
            project_root / "CMakeLists.txt");
    }
    auto env = fcc::make_real_env(cache_root, refs);
    auto entries = fcc::discover_fetchcontent_cache(env);
    // Only gate on states that genuinely break configure/build —
    // StaleCommit entries are harmless because CMake's override path
    // keys on the *current* sanitized ref. See blocks_preflight().
    if (!fcc::blocks_preflight(entries)) return true;

    std::cerr << "Error: " << command_name
              << " blocked by FetchContent cache health check.\n";
    (void)fcc::render_preflight(entries, cache_root, std::cerr);
    return false;
}

std::string read_user_config_value(const std::string& section, const std::string& key) {
    auto config_path = pulp_home() / "config.toml";
    if (!fs::exists(config_path)) return {};

    std::ifstream f(config_path);
    if (!f.is_open()) return {};

    std::string line;
    std::string current_section;
    while (std::getline(f, line)) {
        auto comment = line.find('#');
        if (comment != std::string::npos) line = line.substr(0, comment);

        auto trimmed = trim(line);
        if (trimmed.empty()) continue;

        if (trimmed.front() == '[' && trimmed.back() == ']') {
            current_section = trim(trimmed.substr(1, trimmed.size() - 2));
            continue;
        }

        if (current_section != section) continue;

        auto eq = trimmed.find('=');
        if (eq == std::string::npos) continue;

        auto parsed_key = trim(trimmed.substr(0, eq));
        if (parsed_key != key) continue;

        return strip_quotes(trim(trimmed.substr(eq + 1)));
    }

    return {};
}

std::string normalize_pr_workflow(std::string workflow) {
    workflow = trim(strip_quotes(workflow));
    std::transform(workflow.begin(), workflow.end(), workflow.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return workflow;
}

bool is_valid_pr_workflow(const std::string& workflow) {
    const auto normalized = normalize_pr_workflow(workflow);
    return normalized == "shipyard" ||
           normalized == "github" ||
           normalized == "manual";
}

PrWorkflowSelection resolve_pr_workflow(const std::string& cli_override) {
    auto make = [](std::string raw, std::string source) {
        PrWorkflowSelection out;
        out.workflow = normalize_pr_workflow(raw);
        out.source = std::move(source);
        if (!is_valid_pr_workflow(out.workflow)) {
            out.error = "pr.workflow must be one of: shipyard, github, manual";
        }
        return out;
    };

    if (!trim(cli_override).empty()) {
        return make(cli_override, "cli");
    }
    if (const char* env = std::getenv("PULP_PR_WORKFLOW"); env && *env) {
        return make(env, "env:PULP_PR_WORKFLOW");
    }
    auto configured = read_user_config_value("pr", "workflow");
    if (!configured.empty()) {
        return make(configured, "config:pr.workflow");
    }
    return PrWorkflowSelection{"shipyard", "default", {}};
}

std::string read_pinned_shipyard_version(const fs::path& root) {
    std::ifstream f(root / "tools" / "shipyard.toml");
    if (!f) return {};
    std::string line;
    while (std::getline(f, line)) {
        auto t = trim(line);
        if (t.rfind("version", 0) != 0) continue;
        auto eq = t.find('=');
        if (eq == std::string::npos) continue;
        auto rhs = trim(t.substr(eq + 1));
        if (rhs.size() >= 2 && rhs.front() == '"' && rhs.back() == '"') {
            return rhs.substr(1, rhs.size() - 2);
        }
        return rhs;
    }
    return {};
}

namespace {

// [v]MAJOR.MINOR.PATCH, digits only, exactly three parts.
std::optional<std::array<unsigned long long, 3>> semver_triple(const std::string& version) {
    std::string core = version;
    if (!core.empty() && core.front() == 'v') core.erase(0, 1);
    std::array<unsigned long long, 3> parts{};
    std::size_t start = 0;
    for (std::size_t i = 0; i < 3; ++i) {
        auto end = core.find('.', start);
        if ((i < 2) != (end != std::string::npos)) return std::nullopt;
        auto field = core.substr(start, i < 2 ? end - start : std::string::npos);
        if (field.empty() || field.size() > 18 ||
            field.find_first_not_of("0123456789") != std::string::npos) {
            return std::nullopt;
        }
        parts[i] = std::stoull(field);
        start = end + 1;
    }
    return parts;
}

}  // namespace

bool shipyard_pin_accepts(const std::string& pinned, const std::string& installed) {
    auto pin = semver_triple(pinned);
    auto have = semver_triple(installed);
    if (!pin || !have) return pinned == installed;
    return (*have)[0] == (*pin)[0] && *have >= *pin;
}

std::vector<std::string> read_opt_in_shipyard_targets(const fs::path& root) {
    std::ifstream f(root / ".shipyard" / "config.toml");
    if (!f)
        return {};
    std::vector<std::string> out;
    std::string target; // non-empty only inside a `[targets.<name>]` table
    std::string line;
    while (std::getline(f, line)) {
        if (auto hash = line.find('#'); hash != std::string::npos)
            line.erase(hash);
        auto t = trim(line);
        if (t.empty())
            continue;
        if (t.front() == '[') {
            target.clear();
            const std::string prefix = "[targets.";
            if (t.rfind(prefix, 0) == 0 && t.back() == ']') {
                auto name = t.substr(prefix.size(), t.size() - prefix.size() - 1);
                // `[targets.mac.changed_surface_selection]` is a sub-table.
                if (!name.empty() && name.find('.') == std::string::npos)
                    target = name;
            }
            continue;
        }
        if (target.empty())
            continue;
        auto eq = t.find('=');
        if (eq == std::string::npos)
            continue;
        if (trim(t.substr(0, eq)) == "default" && trim(t.substr(eq + 1)) == "false" &&
            std::find(out.begin(), out.end(), target) == out.end()) {
            out.push_back(target);
        }
    }
    return out;
}

static std::string parse_shipyard_version_output(std::string out) {
    for (char& c : out) {
        if (c == ',' || c == '(' || c == ')') c = ' ';
    }
    std::istringstream tokens(out);
    std::string token;
    while (tokens >> token) {
        while (!token.empty() &&
               (token.back() == ',' || token.back() == ';' || token.back() == ':')) {
            token.pop_back();
        }
        auto check = token;
        if (!check.empty() && check.front() == 'v') check.erase(check.begin());
        if (check.empty() || !std::isdigit(static_cast<unsigned char>(check.front()))) {
            continue;
        }
        if (check.find('.') == std::string::npos) continue;
        return token.front() == 'v' ? token : ("v" + token);
    }
    return {};
}

std::string capture_shipyard_version(const std::string& shipyard_bin) {
    if (shipyard_bin.empty()) return {};
    auto out = exec_output(shell_quote(shipyard_bin) + " --version 2>&1");
    return parse_shipyard_version_output(trim(out));
}

bool write_user_config_value(const std::string& section,
                             const std::string& key,
                             const std::string& value) {
    auto home = pulp_home();
    if (home.empty()) return false;
    auto path = home / "config.toml";

    std::string contents;
    if (fs::exists(path)) {
        std::ifstream f(path);
        if (f.is_open()) {
            std::ostringstream buf;
            buf << f.rdbuf();
            contents = buf.str();
        }
    }

    auto rewritten = pulp::cli::update_check::write_toml_key_in_section(
        contents, section, key, value);

    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return false;
    f << rewritten;
    return f.good();
}

std::string read_project_cmake_version(const fs::path& project_root) {
    auto cmake_path = project_root / "CMakeLists.txt";
    if (!fs::exists(cmake_path)) return {};

    std::ifstream f(cmake_path);
    const std::string text{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    std::regex version_re(R"(project\s*\([^)]*VERSION\s+(\d+\.\d+\.\d+))");
    std::smatch match;
    return std::regex_search(text, match, version_re) ? match[1].str() : std::string{};
}
