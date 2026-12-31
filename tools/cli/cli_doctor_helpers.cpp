// cli_doctor_helpers.cpp — `pulp doctor` check implementations.
//
// Public API stays declared in `cli_common.hpp` (DoctorCheck struct and
// the run_doctor_* entry points). This translation unit owns the
// implementation details so doctor-specific edits do not churn the
// shared CLI helpers.

#include "cli_common.hpp"

#include <pulp/platform/child_process.hpp>
#include "design_file_io.hpp"
#include "git_lock_health.hpp"
#include "package_registry.hpp"

#ifndef PULP_CLI_HAS_CONTROL_HEALTH
#define PULP_CLI_HAS_CONTROL_HEALTH 0
#endif

#if PULP_CLI_HAS_CONTROL_HEALTH
#include <pulp/inspect/control_carrier.hpp>
#include <pulp/inspect/control_health.hpp>
#endif

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

// Case-insensitive substring filter helper. When `only_filter` is
// empty, returns true (probes always run). Otherwise probes whose name
// doesn't match are skipped — no process spawn, no file IO. This keeps
// `pulp doctor --only` targeted instead of display-only.
bool doctor_check_matches_only_filter(const std::string& only_filter,
                                      const std::string& check_name) {
    if (only_filter.empty()) return true;
    std::string a = only_filter;
    std::string b = check_name;
    for (auto& c : a) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (auto& c : b) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return b.find(a) != std::string::npos;
}

// File-local helper used only by the doctor checks below.
namespace {
std::string first_line(std::string text) {
    auto newline = text.find_first_of("\r\n");
    if (newline != std::string::npos) {
        text.erase(newline);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.pop_back();
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.erase(text.begin());
    }
    return text;
}

void fnv1a64_update(std::uint64_t& value, const char* data, std::size_t size) {
    constexpr std::uint64_t prime = 0x100000001b3ULL;
    for (std::size_t i = 0; i < size; ++i) {
        value ^= static_cast<unsigned char>(data[i]);
        value *= prime;
    }
}

void fnv1a64_update(std::uint64_t& value, const std::string& data) {
    fnv1a64_update(value, data.data(), data.size());
}

std::vector<char> normalized_text_bytes(const std::vector<char>& data) {
    std::vector<char> normalized;
    normalized.reserve(data.size());
    for (std::size_t i = 0; i < data.size(); ++i) {
        if (data[i] == '\r') {
            normalized.push_back('\n');
            if (i + 1 < data.size() && data[i + 1] == '\n') ++i;
        } else {
            normalized.push_back(data[i]);
        }
    }
    return normalized;
}

std::string widget_bridge_input_fingerprint(const fs::path& repo_root,
                                            const std::vector<fs::path>& input_rels) {
    constexpr std::uint64_t offset = 0xcbf29ce484222325ULL;
    std::uint64_t value = offset;
    const char separator = '\0';

    for (const auto& rel : input_rels) {
        auto label = rel.generic_string();
        fnv1a64_update(value, label);
        fnv1a64_update(value, &separator, 1);

        std::ifstream stream(repo_root / rel, std::ios::binary);
        std::vector<char> data((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
        auto normalized = normalized_text_bytes(data);
        fnv1a64_update(value, normalized.data(), normalized.size());
        fnv1a64_update(value, &separator, 1);
    }

    std::ostringstream out;
    out << "fnv1a64:" << std::hex << std::setfill('0') << std::setw(16) << value;
    return out.str();
}

bool file_contains_text(const fs::path& path, const std::string& needle) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return false;
    std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    return text.find(needle) != std::string::npos;
}

DoctorCheck control_broker_check() {
    DoctorCheck check{"Control broker", false, {}, {}, true};
#if PULP_CLI_HAS_CONTROL_HEALTH
    pulp::inspect::ControlHealthProbeConfig config{
        .endpoint_path = pulp::inspect::default_control_endpoint_path(),
        .connect_timeout = std::chrono::milliseconds(250),
        .write_timeout = std::chrono::milliseconds(250),
        .frame_read_timeout = std::chrono::milliseconds(250),
    };
    const auto result = pulp::inspect::probe_control_broker(config);
    switch (result.status) {
        case pulp::inspect::ControlBrokerHealthProbeStatus::Unavailable:
            check.detail = "unavailable — no accepting local control carrier";
            break;
        case pulp::inspect::ControlBrokerHealthProbeStatus::ReachableUnverified:
            check.detail = "reachable-unverified — the local carrier accepted a connection, "
                           "but broker identity was not verified";
            break;
        case pulp::inspect::ControlBrokerHealthProbeStatus::HealthyVerified:
        case pulp::inspect::ControlBrokerHealthProbeStatus::Incompatible:
        case pulp::inspect::ControlBrokerHealthProbeStatus::Malformed:
            check.detail = "unavailable — the observation returned an invalid untrusted result";
            break;
    }
#else
    check.detail = "unavailable — control health support is not compiled into this CLI";
#endif
    return check;
}
}  // namespace

namespace {

// The validator writes counts as strings of digits; integers are accepted too.
std::optional<std::int64_t> validator_count(const choc::value::ValueView& value) {
    if (value.isInt64())
        return value.getInt64();
    if (!value.isString())
        return std::nullopt;
    const auto text = value.getString();
    if (text.empty() || text.find_first_not_of("0123456789") != std::string_view::npos)
        return std::nullopt;
    std::int64_t count = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), count);
    if (parsed.ec != std::errc{})
        return std::nullopt;
    return count;
}

} // namespace

std::string aax_validator_result_error(const std::string& json) {
    const auto result = pulp::cli::design::parse_json_document(json);
    if (!result || !result->isObject())
        return "result file is not a JSON object";
    const auto status = (*result)["result_status"];
    if (!status.isString())
        return "result has no status";
    if (status.getString() != "E_COMPLETED_PASS")
        return "result status is " + std::string(status.getString());
    const auto summary = (*result)["summary"];
    if (!summary.isObject())
        return "result has no summary";
    const auto total = validator_count(summary["total"]);
    const auto successful = validator_count(summary["successful"]);
    if (!total || !successful)
        return "result counts are not whole numbers";
    if (*total <= 0)
        return "result reports no tests";
    if (*successful != *total)
        return "not every test was successful";
    return {};
}

namespace {

struct ValidatorRunDirectory {
    fs::path path;

    ~ValidatorRunDirectory() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

// Paths are written unquoted into a `{key: value, ...}` command line, so a
// character that ends the value or the line cannot be sent.
bool safe_for_validator_command(const std::string& path) {
    for (const unsigned char c : path) {
        if (c < 0x20 || c == 0x7f || std::string_view("{}[],").find(c) != std::string_view::npos)
            return false;
    }
    return path.find(": ") == std::string::npos && path.find(" #") == std::string::npos;
}

std::string validator_result_file_error(const fs::path& result_file) {
    std::error_code ec;
    const auto status = fs::symlink_status(result_file, ec);
    if (status.type() == fs::file_type::not_found)
        return "validator wrote no result file";
    if (ec || !fs::is_regular_file(status))
        return "result is not a regular file";
    std::string contents;
    if (!pulp::cli::design::read_text_file_checked(result_file, contents))
        return "cannot read the result file";
    return aax_validator_result_error(contents);
}

AaxValidatorResult run_aax_validator_test(const fs::path& executable, const std::string& bundle,
                                          const std::string& test_id, int timeout_ms) {
    AaxValidatorResult result;
    std::error_code ec;
    const auto temp = fs::temp_directory_path(ec);
    if (ec) {
        result.summary = "cannot locate temporary directory";
        return result;
    }
    const auto run_dir =
        temp / ("pulp-aax-validator-" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto result_file = run_dir / "result.json";
    if (!safe_for_validator_command(result_file.generic_string())) {
        result.summary = "temporary directory path cannot be sent to the validator";
        return result;
    }
    if (!fs::create_directory(run_dir, ec)) {
        result.summary = "cannot create validator result directory";
        return result;
    }
    const ValidatorRunDirectory cleanup{run_dir};
    // Without `quit` the validator shell does not exit at end of input.
    const auto script = "load_dish [aaxval]\nruntest {test: test." + test_id + ", path: " + bundle +
                        ", detail: all, stringformat: yaml, runmode: serial}\n"
                        "saveresult {result_ref: r1, result_path: " +
                        result_file.generic_string() + ", stringformat: json}\nquit\n";
    pulp::platform::ProcessOptions options;
    options.working_directory = executable.parent_path().string();
    options.timeout_ms = timeout_ms;
    const auto input = std::vector<std::uint8_t>(script.begin(), script.end());
    pulp::platform::ChildProcess child;
    if (!child.start_with_standard_input(executable.string(), {}, input, options)) {
        result.summary = "cannot start validator";
        return result;
    }

    const auto process = child.wait();
    result.exit_code = process.exit_code;
    result.timed_out = process.timed_out;
    if (process.timed_out)
        result.summary = "validator timed out";
    else if (process.exit_code != 0)
        result.summary = "validator exited with code " + std::to_string(process.exit_code);
    else
        result.summary = validator_result_file_error(result_file);
    result.passed = result.summary.empty();
    return result;
}

} // namespace

AaxValidatorResult run_aax_validator(const fs::path& validator_root, const fs::path& plugin_path,
                                     bool run_all, int timeout_ms) {
    std::error_code ec;
    const auto tool_dir = aax_validator_commandline_dir(validator_root);
    if (tool_dir.empty())
        return {.summary = "validator executable not found"};
    const auto executable = platform_executable(fs::absolute(tool_dir, ec) / "dsh");
    if (ec || !fs::is_regular_file(executable, ec))
        return {.summary = "validator executable not found"};
    auto bundle = fs::absolute(plugin_path, ec).lexically_normal().generic_string();
    if (ec)
        return {.summary = "cannot resolve bundle path"};
    if (!bundle.ends_with('/'))
        bundle += '/';
    if (!safe_for_validator_command(bundle))
        return {.summary = "bundle path has characters the validator command cannot carry"};

    const std::vector<std::string> tests =
        run_all ? std::vector<std::string>{"describe_validation", "load_unload", "parameters",
                                           "data_model", "parameter_traversal.random.fast"}
                : std::vector<std::string>{"describe_validation"};
    AaxValidatorResult aggregate{.passed = true, .exit_code = 0, .summary = {}};
    for (const auto& test : tests) {
        const auto current = run_aax_validator_test(executable, bundle, test, timeout_ms);
        if (!current.passed && aggregate.passed) {
            aggregate = current;
            aggregate.summary = test + ": " + current.summary;
        }
        aggregate.timed_out = aggregate.timed_out || current.timed_out;
    }
    return aggregate;
}

// -- Doctor checks -------------------------------------------------------------

static bool sdk_config_ready(const fs::path& sdk_dir) {
    if (sdk_dir.empty()) return false;
    return fs::exists(sdk_dir / "lib" / "cmake" / "Pulp" / "PulpConfig.cmake");
}

#ifdef _WIN32
std::string visual_studio_query(const std::string& property) {
    return "\"%ProgramFiles(x86)%\\Microsoft Visual Studio\\Installer\\vswhere.exe\""
           " -latest -products * -requiresAny"
           " -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64"
           " -requires Microsoft.VisualStudio.Component.VC.Tools.ARM64"
           " -property " +
           property + " 2>nul";
}
#endif

std::vector<DoctorCheck> run_doctor_checks(const fs::path& active_root, bool standalone_mode,
                                           const std::string& only_filter) {
    std::vector<DoctorCheck> checks;
    auto repo_root = standalone_mode ? fs::path{} : active_root;

    if (doctor_check_matches_only_filter(only_filter, "Control broker")) {
        checks.push_back(control_broker_check());
    }

    // 1. C++20 compiler
    if (doctor_check_matches_only_filter(only_filter, "C++20 compiler")) {
        DoctorCheck c{"C++20 compiler", false, {}, {}};
#ifdef __APPLE__
        auto ver = first_line(exec_output("clang++ --version 2>&1"));
        if (!ver.empty()) {
            c.passed = true;
            c.detail = ver;
        } else {
            c.fix = "xcode-select --install";
        }
#elif defined(_WIN32)
        // Without cl.exe the shell answers with its own error text on stderr.
        const bool has_cl = !find_executable_in_path("cl").empty();
        auto ver = has_cl ? first_line(exec_output("cl 2>&1")) : std::string{};
        if (!ver.empty()) {
            c.passed = true;
            c.detail = ver;
        } else {
            auto vswhere = first_line(exec_output(visual_studio_query("displayName")));
            if (!vswhere.empty()) {
                c.passed = true;
                c.detail = vswhere + " (cl.exe is not on PATH; CMake finds this installation)";
            } else {
                c.fix = "Install Visual Studio Build Tools 2022+:\n"
                        "    https://visualstudio.microsoft.com/downloads/#build-tools-for-visual-studio-2022\n"
                        "    Select workload: 'Desktop development with C++'\n"
                        "    Or: winget install Microsoft.VisualStudio.2022.BuildTools";
            }
        }
#else
        auto ver = first_line(exec_output("g++ --version 2>&1"));
        if (ver.empty()) ver = first_line(exec_output("clang++ --version 2>&1"));
        if (!ver.empty()) {
            c.passed = true;
            c.detail = ver;
        } else {
            auto distro_id = exec_output("grep '^ID=' /etc/os-release 2>/dev/null | cut -d= -f2 | tr -d '\"'");
            if (distro_id == "ubuntu" || distro_id == "debian" || distro_id == "pop" || distro_id == "mint")
                c.fix = "sudo apt install g++-13";
            else if (distro_id == "fedora" || distro_id == "rhel" || distro_id == "centos")
                c.fix = "sudo dnf install gcc-c++";
            else if (distro_id == "arch" || distro_id == "manjaro")
                c.fix = "sudo pacman -S gcc";
            else if (distro_id == "opensuse" || distro_id == "sles")
                c.fix = "sudo zypper install gcc-c++";
            else
                c.fix = "Install g++-13 or clang++-15 (check your distro's package manager)";
        }
#endif
        checks.push_back(c);
    }

    // 2. CMake version
    if (doctor_check_matches_only_filter(only_filter, "CMake >= 3.24")) {
        DoctorCheck c{"CMake >= 3.24", false, {}, {}};
        auto ver_str = first_line(exec_output("cmake --version 2>&1"));
        if (!ver_str.empty()) {
            auto pos = ver_str.find_first_of("0123456789");
            if (pos != std::string::npos) {
                auto ver_num = ver_str.substr(pos);
                auto dot1 = ver_num.find('.');
                auto dot2 = (dot1 != std::string::npos) ? ver_num.find('.', dot1 + 1) : std::string::npos;
                int major = 0, minor = 0;
                try {
                    major = std::stoi(ver_num.substr(0, dot1));
                    if (dot1 != std::string::npos)
                        minor = std::stoi(ver_num.substr(dot1 + 1, dot2 - dot1 - 1));
                } catch (...) {}

                if (major > 3 || (major == 3 && minor >= 24)) {
                    c.passed = true;
                    c.detail = "cmake " + ver_num.substr(0, dot2 != std::string::npos ? dot2 + 2 : std::string::npos);
                } else {
                    c.detail = "cmake " + ver_num.substr(0, dot2 != std::string::npos ? dot2 + 2 : std::string::npos) + " (too old)";
#ifdef __APPLE__
                    c.fix = "brew upgrade cmake";
#elif defined(_WIN32)
                    c.fix = "winget install Kitware.CMake";
#else
                    c.fix = "Install CMake 3.24+ from https://cmake.org/download/ or your package manager";
#endif
                }
            }
        } else {
#ifdef __APPLE__
            c.fix = "brew install cmake";
#elif defined(_WIN32)
            c.fix = "winget install Kitware.CMake";
#else
            c.fix = "Install CMake 3.24+ from https://cmake.org/download/ or your package manager";
#endif
        }
        checks.push_back(c);
    }

    // 3. git
    if (doctor_check_matches_only_filter(only_filter, "git")) {
        DoctorCheck c{"git", false, {}, {}};
        auto ver = first_line(exec_output("git --version 2>&1"));
        if (!ver.empty() && ver.find("git version") != std::string::npos) {
            c.passed = true;
            c.detail = ver;
        } else {
#ifdef __APPLE__
            c.fix = "xcode-select --install (includes git) or brew install git";
#elif defined(_WIN32)
            c.fix = "Install Git for Windows: https://gitforwindows.org/";
#else
            c.fix = "sudo apt install git";
#endif
        }
        checks.push_back(c);
    }

    // 4. git-lfs
    if (doctor_check_matches_only_filter(only_filter, "git-lfs")) {
        DoctorCheck c{"git-lfs", false, {}, {}};
        // Only a Pulp source checkout can hold LFS files. A project built from
        // an installed SDK has none, so a missing git-lfs must not stop it.
        c.optional = repo_root.empty();
        auto ver = first_line(exec_output("git lfs version 2>&1"));
#if !defined(_WIN32)
        if (ver.empty() || ver.find("git-lfs") == std::string::npos) {
            auto local_git_lfs = user_home_dir() / ".local" / "bin" / "git-lfs";
            if (fs::exists(local_git_lfs)) {
                ver = first_line(exec_output(shell_quote(local_git_lfs.string()) + " version 2>&1"));
                if (!ver.empty() && ver.find("git-lfs") != std::string::npos) {
                    ver += " (" + local_git_lfs.string() + ")";
                }
            }
        }
#endif
        if (!ver.empty() && ver.find("git-lfs") != std::string::npos) {
            c.passed = true;
            c.detail = ver;
        } else {
#ifdef __APPLE__
            c.fix = "brew install git-lfs && git lfs install";
#elif defined(_WIN32)
            c.fix = "Install Git for Windows if needed, then run: git lfs install";
#else
            c.fix = "sudo apt install git-lfs && git lfs install (or add ~/.local/bin to the non-interactive PATH)";
#endif
        }
        checks.push_back(c);
    }

    // 5. Stale git locks. A leftover `*.lock` fails every index- or
    // ref-writing git command in the checkout while reads keep
    // working, so nothing else in this report notices it.
    if (!active_root.empty() && doctor_check_matches_only_filter(only_filter, "git locks")) {
        namespace git_lock = pulp::cli::git_lock;
        DoctorCheck c{"git locks", false, {}, {}};
        c.checkout_health = true;
        const auto threshold = git_lock::default_stale_after();
        const auto report = git_lock::find_stale_locks(active_root, threshold,
                                                       git_lock::probe_holder_with_lsof);
        const auto& stale = report.stale;
        if (stale.empty()) {
            c.passed = true;
            c.detail = fs::exists(active_root / ".git") ? "No stale lock files"
                                                        : "Not a git checkout";
        } else {
            constexpr std::size_t max_listed = 10;
            std::ostringstream detail;
            detail << stale.size() << (stale.size() == 1 ? " stale lock" : " stale locks")
                   << " (unheld, older than " << (threshold.count() / 60) << "m):";
            for (std::size_t i = 0; i < stale.size() && i < max_listed; ++i) {
                detail << "\n      " << stale[i].path.string() << "  ("
                       << (stale[i].age.count() / 3600) << "h old)";
            }
            if (stale.size() > max_listed)
                detail << "\n      ... and " << (stale.size() - max_listed) << " more";
            if (report.truncated)
                detail << "\n      (scan stopped at the holder-probe limit; there may be more)";
            c.detail = detail.str();
            // Deliberately not an executable remediation: deleting a
            // lock a live process is about to use is worse than the
            // stale lock itself, so a human confirms before removing.
            c.fix = "Confirm no git process is running against that checkout, then delete the "
                    "listed lock file(s)";
        }
        checks.push_back(c);
    }

    if (standalone_mode && !active_root.empty()) {
        if (doctor_check_matches_only_filter(only_filter, "pulp.toml")) {
            DoctorCheck c{"pulp.toml", false, {}, {}};
            auto pulp_toml = active_root / "pulp.toml";
            if (fs::exists(pulp_toml)) {
                c.passed = true;
                c.detail = pulp_toml.string();
            } else {
                c.detail = "Not found";
            }
            checks.push_back(c);
        }

        const bool check_installed_sdk =
            doctor_check_matches_only_filter(only_filter, "Installed SDK");
        const bool check_sdk_checkout =
            doctor_check_matches_only_filter(only_filter, "SDK checkout");
        if (check_installed_sdk || check_sdk_checkout) {
            auto sdk_resolution = resolve_standalone_sdk(active_root, false);
            auto version = sdk_resolution.requested_version;
            auto sdk_hint = sdk_resolution.sdk_path_hint;
            auto checkout_hint = sdk_resolution.sdk_checkout_hint;

            if (check_installed_sdk) {
                DoctorCheck sdk{"Installed SDK", false, {}, {}};
                if (!sdk_hint.empty() &&
                    sdk_resolution.sdk_path_version_known &&
                    !sdk_resolution.sdk_path_version_matches) {
                    sdk.detail = sdk_resolution.warning;
                    sdk.fix = "pulp build";
                } else if (sdk_resolution.used_sdk_path_hint &&
                           sdk_resolution.sdk_path_custom_unverifiable) {
                    sdk.passed = true;
                    sdk.detail = sdk_hint.string() + " (custom sdk_path; version unverifiable)";
                } else if (sdk_resolution.used_sdk_path_hint) {
                    sdk.passed = true;
                    sdk.detail = sdk_hint.string();
                } else if (!sdk_resolution.resolved_sdk_dir.empty()) {
                    sdk.passed = true;
                    auto local_sdk = local_sdk_cache_path(version);
                    auto downloaded_sdk = sdk_cache_path(version);
                    if (sdk_resolution.resolved_sdk_dir == local_sdk) {
                        sdk.detail = sdk_resolution.resolved_sdk_dir.string() + " (local cache)";
                    } else if (sdk_resolution.resolved_sdk_dir == downloaded_sdk) {
                        sdk.detail = sdk_resolution.resolved_sdk_dir.string() + " (download cache)";
                    } else {
                        sdk.detail = sdk_resolution.resolved_sdk_dir.string();
                    }
                } else if (!sdk_hint.empty()) {
                    sdk.detail = sdk_hint.string() + " missing PulpConfig.cmake";
                    sdk.fix = "pulp build";
                } else if (!checkout_hint.empty()) {
                    sdk.detail = "SDK v" + version + " not materialized from checkout";
                    sdk.fix = "pulp build";
                } else {
                    sdk.detail = "SDK v" + version + " not installed";
                    sdk.fix = "pulp build";
                }
                checks.push_back(sdk);
            }

            if (check_sdk_checkout && !checkout_hint.empty()) {
                DoctorCheck checkout{"SDK checkout", false, {}, {}};
                if (fs::exists(checkout_hint / "setup.sh")) {
                    checkout.passed = true;
                    checkout.detail = checkout_hint.string();
                } else {
                    checkout.detail = checkout_hint.string() + " missing setup.sh";
                }
                checks.push_back(checkout);
            }
        }
    }

    if (!repo_root.empty()) {
        if (doctor_check_matches_only_filter(only_filter, "LFS files pulled")) {
            DoctorCheck c{"LFS files pulled", false, {}, {}};
            bool found_pointer = false;
            bool found_any = false;
            auto skia_dir = repo_root / "external" / "skia-build";
            if (fs::exists(skia_dir)) {
                for (auto& entry : fs::recursive_directory_iterator(skia_dir)) {
                    auto ext = entry.path().extension().string();
                    if (ext == ".a" || ext == ".lib") {
                        found_any = true;
                        std::ifstream f(entry.path(), std::ios::binary);
                        char buf[40] = {};
                        f.read(buf, 39);
                        if (std::string(buf).find("version https://git-lfs") != std::string::npos) {
                            found_pointer = true;
                            break;
                        }
                    }
                }
            }
            if (found_pointer) {
                c.detail = "Skia files are LFS pointers, not binaries";
                c.fix = "git lfs pull";
            } else if (found_any) {
                c.passed = true;
                c.detail = "Skia binaries present";
            } else {
                c.passed = true;
                c.detail = "No LFS-tracked binaries found (OK if Skia not needed)";
            }
            checks.push_back(c);
        }

        if (doctor_check_matches_only_filter(only_filter, "WidgetBridge generated API")) {
            DoctorCheck c{"WidgetBridge generated API", false, {}, {}};
            const std::vector<fs::path> input_rels{
                fs::path("tools") / "scripts" / "generate_widget_bridge_api.py",
                fs::path("core") / "view" / "src" / "widget_bridge_api_manifest.tsv",
                fs::path("core") / "runtime" / "include" / "pulp" / "runtime" /
                    "reload_autocaps.hpp",
                fs::path("core") / "runtime" / "include" / "pulp" / "runtime" /
                    "reload_capabilities.hpp",
            };
            const std::vector<fs::path> output_rels{
                fs::path("packages") / "pulp-react" / "src" / "bridge-globals.generated.d.ts",
                fs::path("packages") / "pulp-react" / "src" / "bridge-mock-functions.generated.ts",
                fs::path("packages") / "pulp-react" / "src" / "bridge-mock-safe-functions.generated.ts",
                fs::path("docs") / "reference" / "js-bridge.md",
            };

            fs::path missing;
            for (const auto& rel : input_rels) {
                if (!fs::exists(repo_root / rel)) {
                    missing = rel;
                    break;
                }
            }
            if (missing.empty()) {
                for (const auto& rel : output_rels) {
                    if (!fs::exists(repo_root / rel)) {
                        missing = rel;
                        break;
                    }
                }
            }

            if (!missing.empty()) {
                c.detail = "required generated API input/output missing: " + missing.generic_string();
            } else {
                const auto expected = widget_bridge_input_fingerprint(repo_root, input_rels);
                const auto marker = std::string("Pulp-WidgetBridge-Input-Fingerprint: ") + expected;
                std::vector<std::string> stale_outputs;
                for (const auto& rel : output_rels) {
                    if (!file_contains_text(repo_root / rel, marker)) {
                        stale_outputs.push_back(rel.generic_string());
                    }
                }
                if (stale_outputs.empty()) {
                    c.passed = true;
                    c.detail = "generated WidgetBridge declarations, mock lists, and docs input fingerprint matches";
                } else {
                    c.detail = "generated bridge declarations, mock lists, or docs have stale input fingerprints: ";
                    for (std::size_t i = 0; i < stale_outputs.size(); ++i) {
                        if (i != 0) c.detail += ", ";
                        c.detail += stale_outputs[i];
                    }
                }
            }
            checks.push_back(c);
        }
    }

    if (!repo_root.empty()) {
        if (doctor_check_matches_only_filter(only_filter, "VST3 SDK")) {
            DoctorCheck c{"VST3 SDK", false, {}, {}};
            auto vst3_dir = repo_root / "external" / "vst3sdk";
            if (fs::exists(vst3_dir / "pluginterfaces")) {
                c.passed = true;
                c.detail = "external/vst3sdk/";
            } else if (fs::is_symlink(vst3_dir)) {
                c.detail = "Broken symlink at external/vst3sdk";
                c.fix = "rm external/vst3sdk && ./setup.sh";
            } else {
                c.detail = "Not found";
                c.fix = "git clone --depth 1 --recursive https://github.com/steinbergmedia/vst3sdk.git external/vst3sdk";
            }
            checks.push_back(c);
        }
    }

#ifdef __APPLE__
    if (!repo_root.empty()) {
        if (doctor_check_matches_only_filter(only_filter, "AudioUnitSDK")) {
            DoctorCheck c{"AudioUnitSDK", false, {}, {}};
            auto au_dir = repo_root / "external" / "AudioUnitSDK";
            if (fs::exists(au_dir / "include")) {
                c.passed = true;
                c.detail = "external/AudioUnitSDK/";
            } else if (fs::is_symlink(au_dir)) {
                c.detail = "Broken symlink at external/AudioUnitSDK";
                c.fix = "rm external/AudioUnitSDK && ./setup.sh";
            } else {
                c.detail = "Not found";
                c.fix = "git clone --depth 1 https://github.com/apple/AudioUnitSDK.git external/AudioUnitSDK";
            }
            checks.push_back(c);
        }
    }
#endif

#if defined(__APPLE__) || defined(_WIN32)
    if (doctor_check_matches_only_filter(only_filter, "AAX SDK (optional)")) {
        DoctorCheck c{"AAX SDK (optional)", true, {}, {}};
        if (auto sdk_root = find_aax_sdk_root(); !sdk_root.empty()) {
            c.detail = sdk_root.string();
        } else {
            c.detail = "Not configured (download AAX SDK from https://developer.avid.com/aax/)";
        }
        checks.push_back(c);
    }
    if (doctor_check_matches_only_filter(only_filter, "AAX validator (optional)")) {
        DoctorCheck c{"AAX validator (optional)", true, {}, {}};
        if (auto validator_root = find_aax_validator_root(); !validator_root.empty()) {
            c.detail = validator_root.string();
        } else {
            c.detail = "Not installed (download DigiShell and AAX Validator from https://developer.avid.com/aax/)";
        }
        checks.push_back(c);
    }
#else
    if (doctor_check_matches_only_filter(only_filter, "AAX")) {
        DoctorCheck c{"AAX", true, {}, {}};
        c.detail = "Unsupported on Linux/Ubuntu";
        checks.push_back(c);
    }
#endif

#ifdef __linux__
    // What building against the SDK needs besides a compiler. The Linux guide
    // (docs/guides/platforms/linux.md) lists the same packages, and CI builds
    // a plug-in on a machine with only those.
    struct DevPackages {
        const char* check;
        const char* includes; // preprocessed, because pkg-config may be absent
        const char* detail;
        const char* apt;
        const char* dnf;
        const char* pacman;
        const char* zypper;
    };
    static constexpr DevPackages kDevPackages[] = {
        {"ALSA dev headers", "#include <alsa/asoundlib.h>", "alsa/asoundlib.h", "libasound2-dev",
         "alsa-lib-devel", "alsa-lib", "alsa-devel"},
        {"X11 and fontconfig dev headers",
         "#include <X11/Xlib.h>\\n#include <fontconfig/fontconfig.h>",
         "for plug-ins with an editor", "libx11-dev libfontconfig-dev",
         "libX11-devel fontconfig-devel", "libx11 fontconfig", "libX11-devel fontconfig-devel"},
    };
    for (const auto& need : kDevPackages) {
        if (!doctor_check_matches_only_filter(only_filter, need.check))
            continue;
        DoctorCheck c{need.check, false, {}, {}};
        const std::string probe = std::string("printf '") + need.includes +
                                  "\\n' | ${CXX:-c++} -E -x c++ - >/dev/null 2>&1";
        if (std::system(probe.c_str()) == 0) {
            c.passed = true;
            c.detail = need.detail;
        } else {
            const auto distro =
                exec_output("grep '^ID=' /etc/os-release 2>/dev/null | cut -d= -f2 | tr -d '\"'");
            if (distro == "ubuntu" || distro == "debian" || distro == "pop" ||
                distro == "linuxmint")
                c.fix = std::string("sudo apt install ") + need.apt;
            else if (distro == "fedora" || distro == "rhel" || distro == "centos")
                c.fix = std::string("sudo dnf install ") + need.dnf;
            else if (distro == "arch" || distro == "manjaro")
                c.fix = std::string("sudo pacman -S ") + need.pacman;
            else if (distro.starts_with("opensuse") || distro == "sles")
                c.fix = std::string("sudo zypper install ") + need.zypper;
            else
                c.fix = std::string("Install the development packages for ") + need.check +
                        " (Debian names: " + need.apt + ")";
        }
        checks.push_back(c);
    }
#endif

    if (!active_root.empty()) {
        if (doctor_check_matches_only_filter(only_filter, "Build configured")) {
            DoctorCheck c{"Build configured", false, {}, {}};
            if (fs::exists(active_root / "build" / "CMakeCache.txt")) {
                c.passed = true;
                c.detail = "build/CMakeCache.txt present";
            } else {
                c.detail = "Not yet configured";
                c.fix = "pulp build  (or cmake -B build)";
            }
            checks.push_back(c);
        }
    }

    // Package health checks
    if (!active_root.empty()) {
        auto lock_path = active_root / "packages.lock.json";
        auto reg_path = active_root / "tools" / "packages" / "registry.json";

        {
            if (doctor_check_matches_only_filter(only_filter, "Package lock file")) {
                DoctorCheck c{"Package lock file", false, {}, {}};
                if (!fs::exists(lock_path)) {
                    c.passed = true;
                    c.detail = "No packages installed (OK)";
                } else if (!fs::exists(reg_path)) {
                    c.passed = false;
                    c.detail = "Lock file exists but registry missing";
                } else {
                    c.passed = true;
                    std::ifstream f(lock_path);
                    std::string content((std::istreambuf_iterator<char>(f)),
                                         std::istreambuf_iterator<char>());
                    int count = 0;
                    std::string::size_type pos = 0;
                    while ((pos = content.find("\"version\"", pos)) != std::string::npos) {
                        ++count; ++pos;
                    }
                    c.detail = std::to_string(count) + " package(s) installed";
                }
                checks.push_back(c);
            }
        }

        if (fs::exists(lock_path) && fs::exists(reg_path)) {
            if (doctor_check_matches_only_filter(only_filter, "Package platform alignment")) {
                DoctorCheck c{"Package platform alignment", false, {}, {}};
                auto targets = pulp::cli::pkg::read_project_targets(active_root);
                auto [reg, err] = pulp::cli::pkg::load_registry(reg_path);
                auto lock = pulp::cli::pkg::load_lock_file(lock_path);
                int gaps = 0;
                for (auto& [id, lp] : lock.packages) {
                    auto it = reg.packages.find(id);
                    if (it == reg.packages.end()) continue;
                    auto unsup = pulp::cli::pkg::unsupported_targets(it->second, targets);
                    gaps += static_cast<int>(unsup.size());
                }
                if (gaps == 0) {
                    c.passed = true;
                    c.detail = "All packages support all project targets";
                } else {
                    c.detail = std::to_string(gaps) + " platform gap(s)";
                    c.fix = "pulp audit --platforms";
                }
                checks.push_back(c);
            }
        }
    }

    // Cmajor CLI check — only if project has .cmajorpatch files outside
    // examples/ and test/ (those are Pulp's own bundled patches, not the
    // developer's). Standalone projects always check.
    if (!active_root.empty()) {
        bool has_patches = false;
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(active_root,
                 fs::directory_options::skip_permission_denied, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (ec) { ec.clear(); continue; }
            if (it->is_directory()) {
                auto name = it->path().filename().string();
                // Always skip build artifacts and VCS dirs.
                // In source-tree mode, also skip examples/ and test/ (Pulp's own bundled patches).
                // In standalone mode, those are user-owned and should be scanned.
                if (name == "build" || name == "external" || name == ".git" || name == "node_modules" ||
                    (!standalone_mode && (name == "examples" || name == "test")))
                    it.disable_recursion_pending();
                continue;
            }
            if (it->path().extension() == ".cmajorpatch") {
                has_patches = true;
                break;
            }
        }
        if (has_patches) {
            if (doctor_check_matches_only_filter(only_filter, "Cmajor CLI (cmaj)")) {
                DoctorCheck c{"Cmajor CLI (cmaj)", false, {}, {}};
                auto cmaj_path = find_executable_in_path("cmaj");
                if (!cmaj_path.empty()) {
                    c.passed = true;
                    c.detail = cmaj_path;
                } else if (auto env = std::getenv("CMAJ_BIN"); env &&
                           fs::exists(env) && fs::is_regular_file(env)) {
                    c.passed = true;
                    c.detail = std::string(env) + " (via CMAJ_BIN)";
                } else {
                    c.detail = "Project has .cmajorpatch files but cmaj is not installed";
                    c.fix = "Download from https://cmajor.dev or set CMAJ_BIN=/path/to/cmaj";
                }
                checks.push_back(c);
            }
        }
    }

    // Release-bot token check (best-effort, repo-aware).
    // The auto-release workflow falls back to GITHUB_TOKEN when
    // RELEASE_BOT_TOKEN isn't set, but tags pushed by GITHUB_TOKEN
    // don't trigger downstream workflows (GitHub anti-infinite-loop
    // safety), so the binary release pipeline silently never fires.
    // Surfacing this in doctor is the cheapest way to keep contributors
    // out of that trap. Skipped silently when:
    //   - we can't detect the GitHub repo (not a checkout, no remote)
    //   - `gh` is unavailable or unauthenticated
    //   - the user lacks `actions:read` for the repo
    // because none of those mean the user did anything wrong; the
    // existing `gh` row already reports the gh tool's health.
    // Filtered BEFORE any `gh` call: the two network round-trips cost seconds,
    // and every `--only` caller (including `pulp status`'s broker line) would
    // otherwise pay them for a row it discards.
    if (doctor_check_matches_only_filter(only_filter, "RELEASE_BOT_TOKEN secret")) {
        auto repo_result = pulp::platform::exec(
            "gh", {"repo", "view", "--json", "nameWithOwner", "-q", ".nameWithOwner"});
        auto repo_slug = repo_result.exit_code == 0
            ? first_line(repo_result.stdout_output)
            : std::string{};
        if (!repo_slug.empty() && repo_slug.find('/') != std::string::npos) {
            // Probe WITHOUT --jq so we can distinguish:
            //   - empty-response-from-gh (means gh errored: no auth, no
            //     actions:read, network fail) → skip the check silently.
            //   - non-empty JSON with zero secrets → repo genuinely has no
            //     secrets yet, which is exactly the bootstrap scenario this
            //     check needs to flag. The previous version used --jq
            //     '.secrets[].name' and gated on the output being non-empty,
            //     which made the bootstrap case (zero secrets) look the
            //     same as the "gh failed" case and skipped silently.
            auto secrets_result = pulp::platform::exec(
                "gh", {"api", "repos/" + repo_slug + "/actions/secrets", "--paginate"});
            auto raw = secrets_result.exit_code == 0
                ? std::move(secrets_result.stdout_output)
                : std::string{};
            if (!raw.empty()) {
                if (doctor_check_matches_only_filter(only_filter, "RELEASE_BOT_TOKEN secret")) {
                    DoctorCheck c{"RELEASE_BOT_TOKEN secret", false, {}, {}};
                    // Publishing capability, not a build prerequisite:
                    // `pulp doctor` still fails on it, `pulp create` does not.
                    c.release_only = true;
                    // Any occurrence of "name":"RELEASE_BOT_TOKEN" across all
                    // pages means it's configured. --paginate concatenates
                    // page bodies so the substring check catches it whether
                    // it's on page 1 or page N.
                    bool present = raw.find("\"name\":\"RELEASE_BOT_TOKEN\"") != std::string::npos
                                || raw.find("\"name\": \"RELEASE_BOT_TOKEN\"") != std::string::npos;
                    if (present) {
                        c.passed = true;
                        c.detail = "configured on " + repo_slug
                                 + " — auto-release tags will trigger release-cli.yml + sign-and-release.yml";
                    } else {
                        c.detail = "missing on " + repo_slug
                                 + " — auto-release tags will fall back to GITHUB_TOKEN, "
                                   "which does NOT trigger the binary release workflows";
                        c.fix =
                            "Create a fine-grained PAT and store as RELEASE_BOT_TOKEN:\n"
                            "    1. github.com -> Settings -> Developer settings -> Personal access tokens\n"
                            "       -> Fine-grained tokens -> Generate new token\n"
                            "    2. Repo access: only " + repo_slug + "\n"
                            "    3. Permission: Contents = Read and write\n"
                            "    4. github.com/" + repo_slug + "/settings/secrets/actions\n"
                            "       -> New repository secret named RELEASE_BOT_TOKEN\n"
                            "    See docs/guides/versioning.md for the full walkthrough.";
                    }
                    checks.push_back(c);
                }
            }
        }
    }

    // pulp-mcp presence (#2067). Optional: the binary is only needed by
    // users running the Claude Code plugin (or another MCP client), so
    // never gate the doctor exit code on it. Just tell the user where
    // the gap is so the plugin's "/mcp" doesn't fail mysteriously.
    //
    // Probe in this order:
    //   1. `PULP_MCP_BINARY` (the exact path used by `.mcp.json`).
    //   2. `pulp-mcp` on $PATH.
    //   3. `~/.pulp/bin/pulp-mcp` (the install location, in case PATH
    //      didn't get reloaded yet in this shell).
    //   4. `<repo_root>/build/tools/mcp/pulp-mcp[.exe]` (single-config
    //      source builds — Ninja, Make on Unix).
    //   5. `<repo_root>/build/tools/mcp/{Release,Debug}/pulp-mcp.exe`
    //      (multi-config Windows source builds — MSBuild). Without this
    //      contributor Windows checkouts that have NOT installed via
    //      install.ps1 would see "not found" even though the binary
    //      exists alongside their pulp.exe build.
    //
    // We require `<binary> --version` to actually run AND emit the
    // expected `pulp-mcp <semver>` prefix before marking the check
    // passed — a stale / unrunnable binary on the resolved path must
    // not lie to the user as "✓ pulp-mcp" when /mcp will still fail.
    if (doctor_check_matches_only_filter(only_filter, "pulp-mcp")) {
        DoctorCheck c{"pulp-mcp", false, {}, {}, true};

        auto trim = [](std::string s) {
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r' ||
                                  s.back() == ' '  || s.back() == '\t')) {
                s.pop_back();
            }
            return s;
        };

        std::vector<fs::path> candidates;
#ifdef _WIN32
        const char* mcp_basename = "pulp-mcp.exe";
#else
        const char* mcp_basename = "pulp-mcp";
#endif

        const char* configured = std::getenv("PULP_MCP_BINARY");
        const bool has_configured =
            configured != nullptr && *configured != '\0';
        if (has_configured) {
            // This is the exact command used by .mcp.json. Never hide a stale
            // or missing configured path by succeeding on another candidate.
            candidates.emplace_back(configured);
        } else {
            auto path_resolved = trim(first_line(exec_output(
#ifdef _WIN32
                "where pulp-mcp 2>nul"
#else
                "command -v pulp-mcp 2>/dev/null"
#endif
            )));
            if (!path_resolved.empty() && fs::exists(path_resolved)) {
                candidates.push_back(path_resolved);
            }
            if (const char* home = std::getenv(
#ifdef _WIN32
                           "USERPROFILE"
#else
                           "HOME"
#endif
                       )) {
                fs::path installed = fs::path(home) / ".pulp" / "bin"
                                   / mcp_basename;
                if (fs::exists(installed)) candidates.push_back(installed);
            }
            if (!repo_root.empty()) {
                fs::path mcp_dir = repo_root / "build" / "tools" / "mcp";
                candidates.push_back(mcp_dir / mcp_basename);
#ifdef _WIN32
                // Multi-config MSBuild emits to a config subdir; release-cli.yml
                // packages from `Release/`, so look there first.
                candidates.push_back(mcp_dir / "Release" / mcp_basename);
                candidates.push_back(mcp_dir / "Debug" / mcp_basename);
#endif
            }
        }

        // Walk candidates in priority order; the first one that exists
        // AND produces the expected version line wins. A path that
        // exists but exec()'s to a bad version (stale binary, missing
        // dylib, no execute bit) is treated as "no match" so we don't
        // claim success on a binary that won't actually run.
        fs::path found;
        fs::path missing_configured;
        std::string version_line;
        std::string last_exec_attempt;
        for (const auto& cand : candidates) {
            if (!fs::exists(cand)) {
                if (has_configured) missing_configured = cand;
                continue;
            }
            last_exec_attempt = cand.string();
            auto ver = trim(first_line(exec_output(
                shell_quote(cand.string()) + " --version 2>&1")));
            // The expected output is `pulp-mcp <semver>`; reject empty
            // strings, error messages, and anything that doesn't match
            // the contract. `--version` is a short-circuit before the
            // JSON-RPC loop, so it should always emit cleanly if the
            // binary runs at all.
            if (ver == std::string("pulp-mcp ") + PULP_SDK_VERSION) {
                found = cand;
                version_line = std::move(ver);
                break;
            }
        }

        if (!found.empty()) {
            c.passed = true;
            c.detail = found.string()
                     + " (" + version_line + ")"
                     + "  [CLI " + std::string(PULP_SDK_VERSION) + "]";
        } else if (!missing_configured.empty()) {
            c.detail = missing_configured.string()
                     + " does not exist — PULP_MCP_BINARY must name the "
                       "installed pulp-mcp executable used by .mcp.json";
            c.fix = "Refresh it:\n"
                    "      curl -fsSL https://www.generouscorp.com/pulp/install.sh | sh\n"
                    "    or set PULP_MCP_BINARY to a source build:\n"
                    "      export PULP_MCP_BINARY=\"$PWD/build/tools/mcp/pulp-mcp\"";
        } else if (!last_exec_attempt.empty()) {
            // A binary exists but won't run cleanly. Tell the user
            // exactly which path failed so they can investigate
            // (permissions, codesign, missing dylib, etc.) rather
            // than chasing a "missing" diagnostic.
            c.detail = last_exec_attempt
                     + " found but `--version` did not return the "
                       "expected `pulp-mcp "
                     + std::string(PULP_SDK_VERSION)
                     + "` — the configured binary is stale, unsigned, "
                       "or missing a runtime dependency";
            c.fix = "Refresh it:\n"
                    "      curl -fsSL https://www.generouscorp.com/pulp/install.sh | sh\n"
                    "    or rebuild in a source checkout:\n"
                    "      cmake --build build --target pulp-mcp";
        } else {
            c.detail = "not found — the Claude Code plugin's MCP server "
                       "will fail with 'cannot locate pulp-mcp binary'";
            c.fix = "Install or refresh the CLI tarball:\n"
                    "      curl -fsSL https://www.generouscorp.com/pulp/install.sh | sh\n"
                    "    or, in a source checkout:\n"
                    "      cmake --build build --target pulp-mcp\n"
                    "    For a source or non-default build, launch Claude Code with\n"
                    "    PULP_MCP_BINARY set to the full pulp-mcp executable path.";
        }
        checks.push_back(c);
    }

    return checks;
}

// ── pulp doctor android (#8 / #355) ─────────────────────────────────────────
//
// Detects: ANDROID_HOME / ANDROID_SDK_ROOT, the SDK layout under the
// per-host default if env vars aren't set, NDK, platform-tools (adb),
// emulator + at least one configured AVD, and the optional Google
// Android CLI (#355) — treated as an accelerator, NOT a hard
// requirement. Per-host install hints fall through OS detection so
// `pulp doctor android` is the single place a contributor goes to
// figure out what they're missing.

static fs::path detect_android_sdk_root() {
    if (const char* env = std::getenv("ANDROID_HOME"); env && *env) {
        if (fs::exists(env)) return env;
    }
    if (const char* env = std::getenv("ANDROID_SDK_ROOT"); env && *env) {
        if (fs::exists(env)) return env;
    }
#ifdef __APPLE__
    if (const char* home = std::getenv("HOME")) {
        fs::path mac_path = fs::path(home) / "Library" / "Android" / "sdk";
        if (fs::exists(mac_path)) return mac_path;
    }
#elif defined(__linux__)
    if (const char* home = std::getenv("HOME")) {
        fs::path linux_path = fs::path(home) / "Android" / "Sdk";
        if (fs::exists(linux_path)) return linux_path;
    }
#elif defined(_WIN32)
    if (const char* localapp = std::getenv("LOCALAPPDATA")) {
        fs::path win_path = fs::path(localapp) / "Android" / "Sdk";
        if (fs::exists(win_path)) return win_path;
    }
#endif
    return {};
}

static fs::path detect_android_cli() {
    std::string found = find_executable_in_path("android");
    if (!found.empty()) return fs::path(found);
    if (const char* home = std::getenv("HOME")) {
        fs::path local = fs::path(home) / ".android-cli" / "bin" / "android";
        if (fs::exists(local)) return local;
    }
    return {};
}

std::vector<DoctorCheck> run_doctor_android_checks(const std::string& only_filter) {
    std::vector<DoctorCheck> checks;
    auto sdk = detect_android_sdk_root();

    if (doctor_check_matches_only_filter(only_filter, "Android SDK")) {
        DoctorCheck c{"Android SDK", false, {}, {}};
        if (!sdk.empty()) {
            c.passed = true;
            c.detail = sdk.string();
        } else {
#ifdef __APPLE__
            c.fix = "Install via Android Studio or:\n"
                    "    brew install --cask android-commandlinetools\n"
                    "    export ANDROID_HOME=$HOME/Library/Android/sdk\n"
                    "    Then sdkmanager 'platform-tools' 'platforms;android-34' 'ndk;27.0.12077973'";
#elif defined(__linux__)
            c.fix = "Install Android Studio or commandline-tools:\n"
                    "    https://developer.android.com/studio#command-line-tools-only\n"
                    "    Then export ANDROID_HOME=$HOME/Android/Sdk and add platform-tools to PATH";
#elif defined(_WIN32)
            c.fix = "Install Android Studio (preferred) or:\n"
                    "    winget install Google.AndroidStudio\n"
                    "    Then set ANDROID_HOME=%LOCALAPPDATA%\\Android\\Sdk";
#else
            c.fix = "Install Android Studio + Android SDK from https://developer.android.com/studio";
#endif
        }
        checks.push_back(c);
    }

    if (doctor_check_matches_only_filter(only_filter, "Android NDK")) {
        DoctorCheck c{"Android NDK", false, {}, {}};
        if (!sdk.empty()) {
            fs::path ndk_root = sdk / "ndk";
            if (fs::exists(ndk_root)) {
                std::string versions;
                for (auto& entry : fs::directory_iterator(ndk_root)) {
                    if (entry.is_directory()) {
                        if (!versions.empty()) versions += ", ";
                        versions += entry.path().filename().string();
                    }
                }
                if (!versions.empty()) {
                    c.passed = true;
                    c.detail = versions;
                }
            }
        }
        if (!c.passed) {
            c.fix = "Install NDK r27 or newer via Android Studio's SDK Manager,"
                    " or: sdkmanager 'ndk;27.0.12077973'";
        }
        checks.push_back(c);
    }

    if (doctor_check_matches_only_filter(only_filter, "adb (platform-tools)")) {
        DoctorCheck c{"adb (platform-tools)", false, {}, {}};
        std::string adb = find_executable_in_path("adb");
        if (adb.empty() && !sdk.empty()) {
            // Default Android SDK installs ship adb.exe on Windows,
            // adb on macOS / Linux — probe both so the fallback
            // doesn't miss a perfectly valid SDK.
            auto candidate = sdk / "platform-tools" / "adb";
            auto candidate_exe = sdk / "platform-tools" / "adb.exe";
            if (fs::exists(candidate_exe)) adb = candidate_exe.string();
            else if (fs::exists(candidate))  adb = candidate.string();
        }
        if (!adb.empty()) {
            // Shell-quote the path — SDK installs under directories
            // with spaces (e.g. Windows `Program Files`, macOS
            // `Application Support`) would otherwise split on
            // whitespace and the probe would silently fail while
            // c.passed stayed true, producing a false positive.
            auto detail = first_line(
                exec_output(shell_quote(adb) + " version 2>&1"));
            // If the probe failed (empty output), don't claim pass —
            // surface the missing version detail so the user can see
            // something is off even though we found the binary.
            c.passed = !detail.empty();
            c.detail = detail.empty()
                ? "found at " + adb + " but `version` probe returned no output"
                : detail;
        } else {
            c.fix = "sdkmanager 'platform-tools' or install via Android Studio.\n"
                    "    Then add $ANDROID_HOME/platform-tools to PATH.";
        }
        checks.push_back(c);
    }

    if (doctor_check_matches_only_filter(only_filter, "Android emulator + AVD")) {
        DoctorCheck c{"Android emulator + AVD", false, {}, {}};
        std::string emu = find_executable_in_path("emulator");
        if (emu.empty() && !sdk.empty()) {
            auto candidate = sdk / "emulator" / "emulator";
            auto candidate_exe = sdk / "emulator" / "emulator.exe";
            if (fs::exists(candidate_exe)) emu = candidate_exe.string();
            else if (fs::exists(candidate))  emu = candidate.string();
        }
        if (!emu.empty()) {
            // Shell-quote for the same argv-split risk as the adb
            // fallback above. SDK paths
            // with spaces would otherwise produce a misleading
            // "No AVDs configured" failure.
            auto avds = exec_output(shell_quote(emu) + " -list-avds 2>/dev/null");
            avds.erase(0, avds.find_first_not_of(" \t\r\n"));
            if (!avds.empty()) {
                c.passed = true;
                std::string first;
                for (char ch : avds) {
                    if (ch == '\n') break;
                    first += ch;
                }
                c.detail = first.empty() ? "AVDs configured" : ("first: " + first);
            } else {
                c.fix = "No AVDs configured. Create one via Android Studio's Device Manager,"
                        " or: avdmanager create avd -n pulp_test"
                        " -k 'system-images;android-34;google_apis;arm64-v8a'";
            }
        } else {
            c.fix = "Install the emulator package: sdkmanager 'emulator'"
                    " or via Android Studio's SDK Manager.";
        }
        checks.push_back(c);
    }

    // Google Android CLI (#355) — OPTIONAL accelerator. Per Google's
    // published support matrix: macOS arm64, Linux x86_64, Windows
    // x86_64 are supported. Linux arm64, Windows arm64, and macOS
    // Intel are NOT (no published binaries). Detail-only when missing
    // or unsupported; never the cause of overall doctor failure on
    // its own.
    if (doctor_check_matches_only_filter(only_filter, "Google Android CLI (optional accelerator, #355)")) {
        DoctorCheck c{"Google Android CLI (optional accelerator, #355)",
                      false, {}, {}, /*optional=*/true};
        auto cli = detect_android_cli();

        // Detect host platform support. macOS we assume arm64 because
        // x86_64 macOS isn't in Google's support matrix; arch detect
        // would be more rigorous but every supported macOS host is
        // arm64 by 2026.
#if defined(__APPLE__)
        const bool platform_supported = true;
        const char* platform_label    = "macOS arm64 (supported)";
#elif defined(__linux__) && defined(__x86_64__)
        const bool platform_supported = true;
        const char* platform_label    = "Linux x86_64 (supported)";
#elif defined(__linux__) && defined(__aarch64__)
        const bool platform_supported = false;
        const char* platform_label    = "Linux arm64 (NOT supported by Google)";
#elif defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
        const bool platform_supported = true;
        const char* platform_label    = "Windows x86_64 (supported — note: `android emulator` subcommand is currently disabled on Windows; use `emulator` from $ANDROID_HOME/emulator instead)";
#elif defined(_WIN32) && (defined(_M_ARM64) || defined(__aarch64__))
        const bool platform_supported = false;
        const char* platform_label    = "Windows arm64 (NOT supported by Google)";
#else
        const bool platform_supported = false;
        const char* platform_label    = "host arch not in Google's support matrix";
#endif

        if (!cli.empty()) {
            c.passed = true;
            c.detail = std::string(platform_label) + " — installed at " + cli.string()
                + " (Gradle stays the authoritative build path; the CLI is for"
                  " fast inner-loop iteration only — see android skill for"
                  " when to reach for it)";
        } else if (!platform_supported) {
            // Treat as PASSED (it's optional and we can't install it
            // here anyway). Detail explains why.
            c.passed = true;
            c.detail = std::string(platform_label)
                + " — Google does not publish a binary for this arch."
                  " Use Gradle (the authoritative path) on this host."
                  " Stay on a supported host (macOS arm64, Linux x86_64, Windows x86_64)"
                  " when you want CLI-accelerated iteration.";
        } else {
            c.detail = std::string(platform_label) + " — not installed (optional)";
            c.fix =
#ifdef __APPLE__
                "Install (macOS arm64 — supported):\n"
                "    mkdir -p ~/.android-cli/bin\n"
                "    curl -fsSL -o ~/.android-cli/bin/android \\\n"
                "        https://dl.google.com/android/cli/latest/darwin_arm64/android\n"
                "    chmod +x ~/.android-cli/bin/android\n"
                "    export PATH=\"$HOME/.android-cli/bin:$PATH\"\n"
                "  Then accept the ToS on first run: `android --version`.\n"
                "  See .agents/skills/android/SKILL.md for when to use it."
#elif defined(__linux__) && defined(__x86_64__)
                "Install (Linux x86_64 — supported):\n"
                "    curl -fsSL https://dl.google.com/android/cli/latest/linux_x86_64/install.sh | bash\n"
                "  See .agents/skills/android/SKILL.md for when to use it."
#elif defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
                "Install (Windows x86_64 — supported):\n"
                "    curl.exe -fsSL https://dl.google.com/android/cli/latest/windows_x86_64/install.cmd"
                " -o \"%TEMP%\\i.cmd\" && \"%TEMP%\\i.cmd\"\n"
                "  See .agents/skills/android/SKILL.md for when to use it."
#else
                "See https://developer.android.com/tools/agents for install"
                " instructions on supported platforms (macOS arm64,"
                " Linux x86_64, Windows x86_64)."
#endif
            ;
        }
        checks.push_back(c);
    }

    return checks;
}

// ── pulp doctor ios ─────────────────────────────────────────────────────────

std::vector<DoctorCheck> run_doctor_ios_checks(const std::string& only_filter) {
    std::vector<DoctorCheck> checks;

#ifndef __APPLE__
    DoctorCheck c{"iOS development", false, "macOS-only",
        "iOS development requires macOS + Xcode. Use a Mac for iOS work;"
        " Pulp's other targets are cross-platform."};
    checks.push_back(c);
    return checks;
#else
    // Fan out the four independent probes concurrently. xcodebuild -showsdks
    // and `xcrun simctl list devices available` each take ~20-40s on cold
    // github-hosted ARM64 runners under CI load; serially that crossed the
    // test harness's 90s ceiling (#684). They share no data, so running
    // them in parallel collapses total wall time to max() of the slowest.
    auto xc_path_fut = std::async(std::launch::async, [] {
        return first_line(exec_output("xcode-select -p 2>/dev/null"));
    });
    auto xcrun_ver_fut = std::async(std::launch::async, [] {
        return first_line(exec_output("xcrun --version 2>&1"));
    });
    auto sdks_fut = std::async(std::launch::async, [] {
        return exec_output("xcodebuild -showsdks 2>/dev/null");
    });
    auto sims_fut = std::async(std::launch::async, [] {
        return exec_output("xcrun simctl list devices available 2>/dev/null");
    });

    if (doctor_check_matches_only_filter(only_filter, "Xcode")) {
        DoctorCheck c{"Xcode", false, {}, {}};
        auto xc_path = xc_path_fut.get();
        auto xcrun_ver = xcrun_ver_fut.get();
        if (!xc_path.empty()) {
            c.passed = true;
            c.detail = xc_path
                + (xcrun_ver.empty() ? "" : " (" + xcrun_ver + ")");
        } else {
            c.fix = "Install Xcode from the App Store, then:\n"
                    "    sudo xcode-select -s /Applications/Xcode.app\n"
                    "    sudo xcodebuild -license accept";
        }
        checks.push_back(c);
    }

    if (doctor_check_matches_only_filter(only_filter, "iOS SDK installed")) {
        DoctorCheck c{"iOS SDK installed", false, {}, {}};
        auto sdks = sdks_fut.get();
        if (sdks.find("iphoneos") != std::string::npos
         || sdks.find("iphonesimulator") != std::string::npos) {
            c.passed = true;
            c.detail = "iphoneos / iphonesimulator SDK present";
        } else {
            c.fix = "Open Xcode > Settings > Components and install the iOS SDK.";
        }
        checks.push_back(c);
    }

    if (doctor_check_matches_only_filter(only_filter, "iOS Simulator runtime + at least one device")) {
        DoctorCheck c{"iOS Simulator runtime + at least one device",
                      false, {}, {}};
        auto sims = sims_fut.get();
        if (sims.find("iPhone") != std::string::npos
         || sims.find("iPad") != std::string::npos) {
            c.passed = true;
            c.detail = "at least one iOS Simulator device available";
        } else {
            c.fix = "Open Xcode > Settings > Components > Simulators, install a runtime,"
                    " then add an iOS device from Window > Devices and Simulators.";
        }
        checks.push_back(c);
    }

    return checks;
#endif
}
