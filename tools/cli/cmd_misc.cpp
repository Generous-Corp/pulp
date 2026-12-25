// cmd_misc.cpp — pulp test, status, clean, cache commands
//
// Note: `pulp upgrade` lives in cmd_upgrade.cpp so the update-check
// surface can grow independently.

#include "cli_common.hpp"
#include "powershell_download.hpp"
#include "sdk_cache_paths.hpp"
#include "shell_redirect.hpp"
#include "tartci_lease.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <utility>
#include <vector>

#if defined(__APPLE__) || defined(__linux__)
#include <sys/wait.h>
#endif

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#ifdef _WIN32
#include <pulp/platform/win32_sane.hpp>
// MSVC std::system() returns the child exit code directly, not a
// wait(2)-encoded status, so the POSIX helpers are identity shims.
#ifndef WIFEXITED
#define WIFEXITED(status) (true)
#endif
#ifndef WEXITSTATUS
#define WEXITSTATUS(status) (status)
#endif
#endif

namespace {

std::string normalize_import_design_pref(std::string value) {
    value = strip_quotes(trim(value));
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

bool valid_import_design_mode(const std::string& value) {
    const auto normalized = normalize_import_design_pref(value);
    return normalized == "live" || normalized == "baked";
}

bool valid_import_design_emit(const std::string& value) {
    const auto normalized = normalize_import_design_pref(value);
    return normalized == "js" || normalized == "ir-json" || normalized == "cpp";
}

struct ImportDesignDefaultStatus {
    std::string mode = "live";
    std::string emit = "js";
    std::string mode_source = "built-in";
    std::string emit_source = "built-in";
    std::string error;
};

ImportDesignDefaultStatus resolve_import_design_default_status() {
    ImportDesignDefaultStatus out;

    auto apply_emit = [&](std::string raw, std::string source) -> bool {
        raw = normalize_import_design_pref(std::move(raw));
        if (!valid_import_design_emit(raw)) {
            out.error = "import_design.default_emit must be one of: js, ir-json, cpp from " + source;
            out.emit_source = std::move(source);
            return false;
        }
        out.emit = std::move(raw);
        out.emit_source = std::move(source);
        return true;
    };
    auto apply_mode = [&](std::string raw, std::string source) -> bool {
        raw = normalize_import_design_pref(std::move(raw));
        if (!valid_import_design_mode(raw)) {
            out.error = "import_design.default_mode must be one of: live, baked from " + source;
            out.mode_source = std::move(source);
            return false;
        }
        out.mode = std::move(raw);
        out.mode_source = std::move(source);
        return true;
    };

    if (const char* env = std::getenv("PULP_IMPORT_DESIGN_DEFAULT_EMIT"); env && *env) {
        if (!apply_emit(env, "env:PULP_IMPORT_DESIGN_DEFAULT_EMIT")) return out;
    } else if (auto configured = read_user_config_value("import_design", "default_emit");
               !configured.empty()) {
        if (!apply_emit(configured, "config:import_design.default_emit")) return out;
    }

    if (const char* env = std::getenv("PULP_IMPORT_DESIGN_DEFAULT_MODE"); env && *env) {
        if (!apply_mode(env, "env:PULP_IMPORT_DESIGN_DEFAULT_MODE")) return out;
    } else if (auto configured = read_user_config_value("import_design", "default_mode");
               !configured.empty()) {
        if (!apply_mode(configured, "config:import_design.default_mode")) return out;
    }

    if (out.emit_source == "built-in" && out.mode == "baked") {
        out.emit = "ir-json";
        out.emit_source = "implied by " + out.mode_source;
    }
    if (out.mode_source == "built-in" && (out.emit == "ir-json" || out.emit == "cpp")) {
        out.mode = "baked";
        out.mode_source = "implied by " + out.emit_source;
    }
    return out;
}

void print_import_design_default_status() {
    const auto defaults = resolve_import_design_default_status();
    if (!defaults.error.empty()) {
        std::cout << "Import design defaults: invalid (" << defaults.error << ")\n";
        return;
    }
    std::cout << "Import design defaults: --mode " << defaults.mode << " ("
              << defaults.mode_source << "), --emit " << defaults.emit
              << " (" << defaults.emit_source << ")\n";
}

void print_pr_workflow_status(const fs::path& root, bool source_tree_mode) {
    auto workflow = resolve_pr_workflow();
    if (!workflow.error.empty()) {
        std::cout << "PR workflow: invalid (" << workflow.source << ")\n";
        std::cout << "PR workflow detail: " << workflow.error << "\n";
        return;
    }

    if (!source_tree_mode) {
        std::cout << "PR workflow: project-owned (Pulp source ship flow not active)\n";
        return;
    }

    std::cout << "PR workflow: " << workflow.workflow << " (" << workflow.source << ")\n";

    if (workflow.workflow == "shipyard") {
        // A target Shipyard skips by default must say so, or its silence
        // reads as a lane that broke.
        if (auto opt_in = read_opt_in_shipyard_targets(root); !opt_in.empty()) {
            std::cout << "Shipyard targets:\n";
            for (const auto& name : opt_in) {
                std::cout << "  " << name << ": opt-in, not run (GitHub required checks decide)\n";
            }
        }
        auto shipyard = find_executable_in_path("shipyard");
        auto pinned = read_pinned_shipyard_version(root);
        if (shipyard.empty()) {
            std::cout << "Shipyard: missing (run `./tools/install-shipyard.sh` in this checkout)\n";
            if (!pinned.empty()) {
                std::cout << "Shipyard pinned: " << pinned << "\n";
            }
            return;
        }

        auto actual = capture_shipyard_version(shipyard);
        std::cout << "Shipyard: " << shipyard;
        if (!actual.empty()) std::cout << " (" << actual << ")";
        if (!pinned.empty()) {
            std::cout << " pinned " << pinned;
            if (!actual.empty() && !shipyard_pin_accepts(pinned, actual)) {
                std::cout << " [pin mismatch]";
            }
        }
        std::cout << "\n";
        return;
    }

    if (workflow.workflow == "github") {
        auto gh = find_executable_in_path("gh");
        if (gh.empty()) {
            std::cout << "GitHub CLI: missing (`gh` required for github workflow)\n";
        } else {
            std::cout << "GitHub CLI: " << gh << "\n";
        }
        std::cout << "Shipyard tracking: disabled by pr.workflow=github\n";
        return;
    }

    std::cout << "PR automation: manual (no push or PR creation by `pulp pr`)\n";
    std::cout << "Shipyard tracking: disabled by pr.workflow=manual\n";
}

void print_control_broker_status(const fs::path& root, bool standalone_mode) {
    const auto checks = run_doctor_checks(root, standalone_mode, "Control broker");
    if (checks.empty()) {
        std::cout << "Control broker: unavailable\n";
        return;
    }
    std::cout << "Control broker: " << checks.front().detail << "\n";
}

bool build_has_tracing_enabled(const fs::path& cache_path) {
    std::ifstream cache(cache_path);
    std::string line;
    while (std::getline(cache, line)) {
        if (line == "PULP_TRACING:BOOL=ON") return true;
    }
    return false;
}

}  // namespace

// ── cmd_test ────────────────────────────────────────────────────────────────

int cmd_test(const std::vector<std::string>& args) {
    bool standalone_mode = false;
    auto project_root = resolve_active_project_root(&standalone_mode);
    if (project_root.empty()) {
        std::cerr << "Error: not in a Pulp project directory\n";
        return 1;
    }

    auto build_dir = project_root / "build";
    if (!fs::exists(build_dir / "CMakeCache.txt")
        || (!standalone_mode
            && !source_checkout_dependencies_enabled(project_root, build_dir / "CMakeCache.txt"))) {
        // FetchContent cache preflight — same gate cmd_build
        // applies. Catching it here too means cold or pin-stale `pulp test`
        // produce the same fail-fast remediation message instead of
        // tunneling through cmd_build's stdout. cmd_build runs its own
        // preflight on the configure path, so a healthy cache makes the
        // second call a no-op.
        if (!cache_preflight_check(project_root, "pulp test")) {
            return 1;
        }
        std::cout << "Build directory not found, building first...\n";
        int rc = cmd_build({});
        if (rc != 0) return rc;
    }

    std::string test_cmd = "ctest --test-dir " + build_dir.string() + " --output-on-failure";

    for (auto& arg : args) {
        test_cmd += " " + arg;
    }

    return run(test_cmd);
}

// ── cmd_status ──────────────────────────────────────────────────────────────

int cmd_status(const std::vector<std::string>& args) {
    // The broker observation needs no project: the installer's health probe
    // runs from wherever `curl | sh` was started, usually outside one.
    if (args.size() == 1 && args[0] == "--broker-only") {
        print_control_broker_status({}, false);
        return 0;
    }
    if (!args.empty()) {
        std::cerr << "Unexpected status argument: " << args[0] << "\n";
        return 2;
    }

    bool standalone_mode = false;
    auto root = resolve_active_project_root(&standalone_mode);
    if (root.empty()) {
        std::cerr << "Error: not in a Pulp project directory\n";
        return 1;
    }

    std::cout << "Pulp Project Status\n";
    std::cout << "====================\n";
    std::cout << "Root: " << root.string() << "\n";
    if (standalone_mode) {
        std::cout << "Mode: sdk mode\n";
        std::cout << "Mode detail: external project using an installed Pulp SDK artifact\n";
    } else {
        std::cout << "Mode: source-tree mode\n";
        std::cout << "Mode detail: repo/examples build against the current checkout\n";
    }

    // This is a connection-only observation with no trusted peer expectation.
    // It cannot open a session or send a control request, and therefore reports
    // an accepting socket as reachable-unverified rather than healthy.
    print_control_broker_status(root, standalone_mode);

    auto branch = exec_output("git -C " + shell_quote(root.string()) +
                              " branch --show-current" + stderr_to_null());
    auto commit = exec_output("git -C " + shell_quote(root.string()) +
                              " log --oneline -1" + stderr_to_null());
    if (!branch.empty()) std::cout << "Branch: " << branch << "\n";
    if (!commit.empty()) std::cout << "Commit: " << commit << "\n";

    auto build_dir = root / "build";
    if (fs::exists(build_dir / "CMakeCache.txt")) {
        std::cout << "Build: configured\n";
        if (build_has_tracing_enabled(build_dir / "CMakeCache.txt")) {
            std::cout << "⚠ Perfetto tracing is COMPILED IN this build (dev only) — do NOT ship; "
                         "reconfigure with -DPULP_TRACING=OFF to disable.\n";
        }
    } else {
        std::cout << "Build: not configured (run `pulp build`)\n";
    }

    // Tracing lives in its own build tree, so an ordinary `build/` without it
    // says nothing about whether this project can trace. Report the capability
    // explicitly: an empty capture from a build that was never configured for
    // tracing looks exactly like an empty capture from a bug.
    if (build_has_tracing_enabled(root / "build-trace" / "CMakeCache.txt")) {
        std::cout << "Tracing: available (build-trace/ configured with PULP_TRACING=ON)\n";
    } else if (build_has_tracing_enabled(build_dir / "CMakeCache.txt")) {
        std::cout << "Tracing: available (build/ configured with PULP_TRACING=ON)\n";
    } else {
        std::cout << "Tracing: not built (run `pulp build --trace`)\n";
    }

    const auto governance = detect_build_governance();
    std::cout << "Build governance: Tier " << governance.tier
              << " (" << governance.detail << ")\n";

    print_pr_workflow_status(root, !standalone_mode);
    print_import_design_default_status();

    if (standalone_mode) {
        const auto version = read_sdk_version(root);
        const auto sdk_hint = read_sdk_path_hint(root);
        const auto checkout_hint = read_sdk_checkout_hint(root);
        std::cout << "SDK version: " << version << "\n";
        if (!sdk_hint.empty()) {
            std::cout << "SDK path: " << sdk_hint.string();
            std::cout << (fs::exists(sdk_hint / "lib" / "cmake" / "Pulp" / "PulpConfig.cmake") ? " (ready)\n" : " (missing)\n");
        } else if (auto local_sdk_dir = local_sdk_cache_path(version); fs::exists(local_sdk_dir)) {
            std::cout << "SDK local cache: " << local_sdk_dir.string() << "\n";
        } else if (auto downloaded_sdk_dir = sdk_cache_path(version); fs::exists(downloaded_sdk_dir)) {
            std::cout << "SDK download cache: " << downloaded_sdk_dir.string() << "\n";
        }
        if (!checkout_hint.empty()) {
            std::cout << "SDK checkout: " << checkout_hint.string();
            std::cout << (fs::exists(checkout_hint / "setup.sh") ? " (ready)\n" : " (missing)\n");
        }
        return 0;
    }

    // Count source files
    int cpp_count = 0, hpp_count = 0, test_count = 0;
    for (auto& entry : fs::recursive_directory_iterator(root / "core")) {
        auto ext = entry.path().extension().string();
        if (ext == ".cpp" || ext == ".mm") ++cpp_count;
        if (ext == ".hpp" || ext == ".h") ++hpp_count;
    }
    for (auto& entry : fs::directory_iterator(root / "test")) {
        if (entry.path().extension() == ".cpp") ++test_count;
    }
    std::cout << "Source files: " << cpp_count << " impl, " << hpp_count << " headers\n";
    std::cout << "Test files: " << test_count << "\n";

    int example_count = 0;
    if (fs::exists(root / "examples")) {
        for (auto& entry : fs::directory_iterator(root / "examples")) {
            if (entry.is_directory()) ++example_count;
        }
    }
    std::cout << "Examples: " << example_count << "\n";

    std::cout << "\nPlugin Formats:\n";
    if (fs::exists(root / "external" / "vst3sdk"))
        std::cout << "  VST3: available\n";
    else
        std::cout << "  VST3: SDK not found\n";

    if (fs::exists(root / "external" / "AudioUnitSDK"))
        std::cout << "  AU:   available\n";
    else
        std::cout << "  AU:   SDK not found\n";

    std::cout << "  CLAP: available (fetched via CMake)\n";

    if (aax_supported_on_host()) {
        auto sdk_root = find_aax_sdk_root();
        if (!sdk_root.empty()) {
            std::cout << "  AAX:  optional SDK found at " << sdk_root.string() << "\n";
        } else {
            std::cout << "  AAX:  optional (set PULP_AAX_SDK_DIR after downloading "
                      << aax_sdk_download_label() << " from " << aax_download_url() << ")\n";
        }
    } else {
        std::cout << "  AAX:  unsupported on Linux/Ubuntu\n";
    }

    return 0;
}

// ── cmd_clean ───────────────────────────────────────────────────────────────

int cmd_clean(const std::vector<std::string>& args) {
    if (!args.empty()) {
        std::cerr << "Unexpected clean argument: " << args[0] << "\n";
        return 2;
    }

    auto root = resolve_active_project_root(nullptr);
    if (root.empty()) {
        std::cerr << "Error: not in a Pulp project directory\n";
        return 1;
    }

    auto build_dir = root / "build";
    if (fs::exists(build_dir)) {
        std::cout << "Removing build directory...\n";
        fs::remove_all(build_dir);
        std::cout << "Clean.\n";
    } else {
        std::cout << "Nothing to clean.\n";
    }
    return 0;
}

// ── cmd_fmt ─────────────────────────────────────────────────────────────────
//
// Surface clang-format against the project root's .clang-format. Walks
// `core/`, `examples/`, `inspect/`, `test/`, `tools/`, and `ship/` for
// .cpp / .hpp / .h / .mm files and runs `clang-format -i` per file.
// `--dry-run` prints what would change (clang-format --dry-run
// --Werror, exit 1 on any diff). `--check` is a CI-friendly alias that
// doesn't rewrite.
//
// See the migration guides under docs/guides/ or `.clang-format` itself for
// the full LLVM-derived formatting rules.

int cmd_fmt(const std::vector<std::string>& args) {
    auto root = resolve_active_project_root(nullptr);
    if (root.empty()) {
        std::cerr << "Error: not in a Pulp project directory\n";
        return 1;
    }
    if (!fs::exists(root / ".clang-format")) {
        std::cerr << "pulp fmt: no .clang-format at project root.\n"
                     "  Expected: " << (root / ".clang-format").string()
                  << "\n";
        return 1;
    }

    bool dry_run = false;
    bool check_mode = false;  // alias for --dry-run + non-zero on diff
    std::vector<std::string> extra_paths;
    for (const auto& a : args) {
        if (a == "--dry-run") dry_run = true;
        else if (a == "--check") { dry_run = true; check_mode = true; }
        else if (a.rfind("--", 0) == 0) {
            std::cerr << "pulp fmt: unknown flag: " << a << "\n";
            std::cerr << "Usage: pulp fmt [--dry-run|--check] [path...]\n";
            return 2;
        } else {
            extra_paths.push_back(a);
        }
    }

    // Default tree roots — every project layout we ship has these.
    // The walk is forgiving: missing dirs are silently skipped so
    // `pulp fmt` works in plugin scaffolds that don't ship every
    // top-level directory.
    std::vector<fs::path> roots;
    if (extra_paths.empty()) {
        for (const char* sub : {"core", "examples", "inspect", "test",
                                "tools", "ship"}) {
            auto p = root / sub;
            if (fs::exists(p)) roots.push_back(p);
        }
    } else {
        for (const auto& p : extra_paths) {
            roots.push_back(fs::absolute(p));
        }
    }

    auto is_cpp_source = [](const fs::path& p) {
        auto ext = p.extension().string();
        return ext == ".cpp" || ext == ".hpp" || ext == ".h" ||
               ext == ".mm" || ext == ".cc" || ext == ".cxx";
    };

    std::vector<fs::path> files;
    for (const auto& r : roots) {
        if (!fs::is_directory(r)) {
            if (fs::is_regular_file(r) && is_cpp_source(r)) {
                files.push_back(r);
            }
            continue;
        }
        for (auto it = fs::recursive_directory_iterator(r);
             it != fs::end(it); ++it) {
            const auto& p = it->path();
            // Skip generated / vendored / build directories.
            auto rel = fs::relative(p, root).string();
            if (rel.find("/build/") != std::string::npos ||
                rel.find("/_deps/") != std::string::npos ||
                rel.find("/generated/") != std::string::npos ||
                rel.find("/external/") != std::string::npos) {
                if (it->is_directory()) it.disable_recursion_pending();
                continue;
            }
            if (it->is_regular_file() && is_cpp_source(p)) {
                files.push_back(p);
            }
        }
    }

    if (files.empty()) {
        std::cout << "pulp fmt: nothing to format.\n";
        return 0;
    }

    std::cout << "pulp fmt: " << files.size()
              << (dry_run ? " files (dry run)" : " files")
              << "\n";

    int worst_exit = 0;
    for (const auto& f : files) {
        std::string cmd = "clang-format -style=file";
        if (dry_run) {
            cmd += " --dry-run --Werror";
        } else {
            cmd += " -i";
        }
        cmd += " \"" + f.string() + "\"";
        int rc = std::system(cmd.c_str());
        // std::system returns the implementation-defined status. On POSIX
        // it's a wait(2)-style word; on Windows it's the child's exit code
        // directly. Use the platform-appropriate decoder so Windows builds
        // (no <sys/wait.h>) compile cleanly.
#if defined(__APPLE__) || defined(__linux__)
        const int exit_status = WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
#else
        const int exit_status = rc;
#endif
        if (exit_status != 0) {
            if (dry_run) {
                worst_exit = 1;  // diff detected — keep going
            } else {
                std::cerr << "pulp fmt: clang-format failed on "
                          << f.string() << " (exit " << exit_status << ")\n";
                worst_exit = exit_status;
            }
        }
    }

    if (check_mode && worst_exit != 0) {
        std::cerr << "pulp fmt --check: formatting issues detected. "
                     "Run `pulp fmt` to fix.\n";
    }
    return worst_exit;
}

// ── cmd_cache ───────────────────────────────────────────────────────────────

namespace {

// Bytes held by one entry of the asset cache: a file's size, or the regular
// files below a directory (the browser-capture probe keeps one there). An
// entry that cannot be read counts as zero rather than ending the listing.
std::uintmax_t cache_entry_bytes(const fs::path& path) {
    std::error_code ec;
    if (fs::is_regular_file(path, ec)) {
        const auto size = fs::file_size(path, ec);
        return ec ? 0 : size;
    }
    if (!fs::is_directory(path, ec))
        return 0;
    std::uintmax_t total = 0;
    for (fs::recursive_directory_iterator
             it(path, fs::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
        std::error_code entry_ec;
        if (!it->is_regular_file(entry_ec))
            continue;
        const auto size = it->file_size(entry_ec);
        if (!entry_ec)
            total += size;
    }
    return total;
}

} // namespace

int cmd_cache(const std::vector<std::string>& args) {
    auto home = pulp_home();
    if (home.empty()) {
        std::cerr << "Error: could not determine home directory.\n";
        return 1;
    }

    auto cache_dir = home / "cache";

    if (args.empty()) {
        std::cout << "pulp cache — manage the Pulp SDK and asset cache (~/.pulp/ by default)\n\n";
        std::cout << "Subcommands:\n";
        std::cout << "  status           Show cache contents and sizes\n";
        std::cout << "  fetch skia       Download Skia GPU rendering binaries\n";
        std::cout << "  clean            Remove all cached assets\n";
        return 0;
    }

    std::string sub = args[0];

    if (sub == "status") {
        if (args.size() > 1) {
            std::cerr << "Unexpected cache status argument: " << args[1] << "\n";
            return 2;
        }
        std::cout << "Pulp Cache\n";
        std::cout << "==========\n\n";
        std::cout << "Location: " << home.string() << "\n\n";

        auto sdk_base = home / "sdk";
        if (fs::exists(sdk_base)) {
            std::cout << "SDKs:\n";
            for (auto& entry : fs::directory_iterator(sdk_base)) {
                if (entry.is_directory()) {
                    std::cout << "  v" << entry.path().filename().string();
                    if (fs::exists(entry.path() / "version.txt"))
                        std::cout << " (complete)";
                    else
                        std::cout << " (incomplete)";
                    std::cout << "\n";
                }
            }
        } else {
            std::cout << "SDKs: none cached\n";
        }

        if (fs::exists(cache_dir)) {
            std::cout << "\nAssets:\n";
            bool any = false;
            for (auto& entry : fs::directory_iterator(cache_dir)) {
                any = true;
                const auto size = cache_entry_bytes(entry.path());
                std::error_code dir_ec;
                const bool is_dir = entry.is_directory(dir_ec);
                std::string size_str;
                if (size > 1024 * 1024)
                    size_str = std::to_string(size / (1024 * 1024)) + " MB";
                else if (size > 1024)
                    size_str = std::to_string(size / 1024) + " KB";
                else
                    size_str = std::to_string(size) + " B";
                std::cout << "  " << entry.path().filename().string() << (is_dir ? "/" : "") << " ("
                          << size_str << ")\n";
            }
            if (!any) std::cout << "  (empty)\n";
        } else {
            std::cout << "\nAssets: none cached\n";
        }

        return 0;
    }

    if (sub == "fetch") {
        if (args.size() < 2) {
            std::cerr << "Usage: pulp cache fetch <asset>\n";
            std::cerr << "Available assets: skia\n";
            return 1;
        }
        if (args.size() > 2) {
            std::cerr << "Unexpected cache fetch argument: " << args[2] << "\n";
            return 2;
        }

        std::string asset = args[1];
        if (asset != "skia") {
            std::cerr << "Unknown asset: " << asset << "\n";
            std::cerr << "Available assets: skia\n";
            return 1;
        }

        auto platform = detect_platform();
        const std::string version = PULP_SDK_VERSION;

        // Versioned cache filename — `pulp-sdk-v<version>-<platform>.tar.gz`.
        // The version pin in the filename means a stale tarball from a
        // prior release cannot silently shadow a fresh download because
        // the filename lookup misses.
        std::string sdk_tarball_name = pulp::cli::sdk_tarball_filename(version, platform);
        auto sdk_cache = cache_dir / sdk_tarball_name;

        // Best-effort cleanup of the legacy unversioned tarball so it
        // doesn't sit in ~/.pulp/cache/ forever eating ~20 MB. Skipped
        // silently on any error — this is purely housekeeping.
        {
            auto legacy_cache = cache_dir / pulp::cli::legacy_unversioned_sdk_tarball_filename(platform);
            if (fs::exists(legacy_cache)) {
                std::error_code ec;
                fs::remove(legacy_cache, ec);
                if (!ec) {
                    std::cout << "Removed legacy unversioned cache: "
                              << legacy_cache.string() << "\n";
                }
            }
        }

        if (fs::exists(sdk_cache)) {
            std::cout << "SDK v" << version << " (includes Skia) already cached at "
                      << sdk_cache.string() << "\n";
            return 0;
        }

        fs::create_directories(cache_dir);
        // GitHub release assets are uploaded with the unversioned filename;
        // the version lives in the path segment. Local filename is
        // versioned so consumers can tell from `ls ~/.pulp/cache/` which
        // SDK is actually downloaded.
        std::string remote_filename = pulp::cli::legacy_unversioned_sdk_tarball_filename(platform);
        std::string url = "https://github.com/" + std::string(PULP_GITHUB_REPO)
                        + "/releases/download/v" + version
                        + "/" + remote_filename;

        std::cout << "Downloading SDK v" << version << " (Skia binaries for "
                  << platform << ")...\n";

        std::string download_cmd;
#ifdef _WIN32
        download_cmd = "powershell -NoProfile -Command \"" +
                       pulp::cli::powershell_download(url, sdk_cache.string()) + "\"";
#else
        download_cmd = "curl -fSL -o " + sdk_cache.string() + " " + url;
#endif

        int rc = run_with_spinner(download_cmd, "Downloading Skia");
        if (rc != 0) {
            std::cerr << "Error: failed to download Skia binaries.\n";
            std::cerr << "  URL: " << url << "\n";
            std::cerr << "  Skia may not be available for this platform/version.\n";
            fs::remove(sdk_cache);
            return 1;
        }

        print_ok("SDK v" + version + " cached at " + sdk_cache.string());
        return 0;
    }

    if (sub == "clean") {
        if (args.size() > 1) {
            std::cerr << "Unexpected cache clean argument: " << args[1] << "\n";
            return 2;
        }
        if (fs::exists(cache_dir)) {
            fs::remove_all(cache_dir);
            std::cout << "Cache cleared.\n";
        } else {
            std::cout << "Cache already empty.\n";
        }
        return 0;
    }

    std::cerr << "Unknown cache subcommand: " << sub << "\n";
    std::cerr << "Run `pulp cache` for usage.\n";
    return 1;
}
