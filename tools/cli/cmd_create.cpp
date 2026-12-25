// cmd_create.cpp — pulp create command

#include "cli_common.hpp"
#include "cli_sdk.hpp"
#include "create_build_commands.hpp"
#include "create_targets.hpp"
#include "json_parser.hpp"
#include "kit_commands.hpp"
#include "package_registry.hpp"
#include "projects_registry.hpp"
#include "tartci_lease.hpp"

#include <pulp/runtime/safe_relative_path.hpp>
#include <pulp/platform/child_process.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <random>
#include <sstream>

// ── Template helpers (local to this file) ───────────────────────────────────

static std::string to_class_name(const std::string& name) {
    std::string result;
    bool capitalize = true;
    for (char c : name) {
        if (c == ' ' || c == '-' || c == '_') { capitalize = true; continue; }
        if (capitalize) { result += static_cast<char>(std::toupper(c)); capitalize = false; }
        else result += c;
    }
    return result;
}

static std::string to_lower_name(const std::string& name) {
    std::string result;
    for (char c : name) {
        if (c == ' ' || c == '_') result += '-';
        else if (std::isalnum(c)) result += static_cast<char>(std::tolower(c));
    }
    return result;
}

static std::string to_namespace_name(const std::string& name) {
    std::string result;
    for (char c : name) {
        if (c == ' ' || c == '-') result += '_';
        else if (std::isalnum(c)) result += static_cast<char>(std::tolower(c));
    }
    return result;
}

static std::string make_plugin_code(const std::string& class_name) {
    std::string clean;
    for (char c : class_name) if (std::isalpha(c)) clean += c;
    if (clean.size() >= 4) return clean.substr(0, 4);
    return (clean + "xxxx").substr(0, 4);
}

static std::string make_aax_product_code(const std::string& class_name) {
    auto clean = make_plugin_code(class_name);
    if (clean.size() < 4) clean = (clean + "xxxx").substr(0, 4);
    clean[3] = 'P';
    return clean;
}

static std::string make_mfr_code(const std::string& mfr) {
    std::string clean;
    for (char c : mfr) if (std::isalpha(c)) clean += c;
    if (clean.size() >= 4) return clean.substr(0, 4);
    return (clean + "xxxx").substr(0, 4);
}

static std::string create_flag_hint(const std::string& flag) {
    if (flag.find('=') != std::string::npos)
        return "did you mean `--flag <value>`?";
    return "did you mean `--type`, `--template`, or `--manufacturer`?";
}

struct CreateGitResult {
    bool ok = false;
    std::string output;
};

static CreateGitResult run_create_git(const fs::path& directory,
                                      const std::vector<std::string>& arguments) {
    std::vector<std::string> argv;
    if (!directory.empty()) {
        argv.emplace_back("-C");
        argv.push_back(directory.string());
    }
    argv.insert(argv.end(), arguments.begin(), arguments.end());
    pulp::platform::ProcessOptions options;
    options.timeout_ms = 60000;
    options.max_output_bytes = 1u << 20;
    const auto result = pulp::platform::ChildProcess::run("git", argv, options);
    CreateGitResult git;
    git.ok = result.exit_code == 0 && !result.timed_out && !result.output_limit_exceeded;
    git.output = result.stdout_output;
    if (!result.stderr_output.empty()) {
        if (!git.output.empty())
            git.output += "\n";
        git.output += result.stderr_output;
    }
    return git;
}

static bool git_supports_sha256() {
    const auto result = run_create_git({}, {"--version"});
    if (!result.ok)
        return false;
    std::istringstream version(result.output);
    std::string ignored, number;
    version >> ignored >> ignored >> number;
    const auto dot = number.find('.');
    if (dot == std::string::npos)
        return false;
    try {
        const int major = std::stoi(number.substr(0, dot));
        const auto minor_end = number.find('.', dot + 1);
        const int minor = std::stoi(number.substr(dot + 1, minor_end - dot - 1));
        return major > 2 || (major == 2 && minor >= 29);
    } catch (...) {
        return false;
    }
}

// True when `text` has an `add_library(Pulp::vellum ...)` declaration (not
// `Pulp::vellum-audio`, and not a mention in a string, comment or
// `if(TARGET ...)`).
static bool text_declares_pulp_vellum_target(const std::string& text) {
    static const std::string call = "add_library(";
    static const std::string target = "Pulp::vellum";
    std::size_t pos = 0;
    while ((pos = text.find(call, pos)) != std::string::npos) {
        const auto line_start = text.rfind('\n', pos);
        const auto first =
            text.find_first_not_of(" \t", line_start == std::string::npos ? 0 : line_start + 1);
        const bool commented = first != std::string::npos && text[first] == '#';
        const bool at_command_start = first == pos;
        pos += call.size();
        if (commented || !at_command_start)
            continue;
        auto name = text.find_first_not_of(" \t", pos);
        if (name == std::string::npos || text.compare(name, target.size(), target) != 0)
            continue;
        const auto after = name + target.size();
        if (after >= text.size() || std::isspace(static_cast<unsigned char>(text[after])))
            return true;
    }
    return false;
}

static bool installed_pulp_package_has_vellum(const fs::path& prefix) {
    const auto targets = prefix / "lib" / "cmake" / "Pulp" / "PulpTargets.cmake";
    return fs::exists(targets) && text_declares_pulp_vellum_target(read_file_contents(targets));
}

static bool installed_pulp_package_exists(const fs::path& prefix) {
    const auto cmake_dir = prefix / "lib" / "cmake" / "Pulp";
    return fs::exists(cmake_dir / "PulpTargets.cmake") ||
           fs::exists(cmake_dir / "PulpConfig.cmake");
}

static bool reject_missing_installed_vellum(const std::string& ui, const fs::path& sdk_dir) {
    if (ui != "vellum")
        return false;
    std::vector<fs::path> prefixes;
    if (!sdk_dir.empty())
        prefixes.push_back(sdk_dir);
    if (const char* env = std::getenv("CMAKE_PREFIX_PATH"); env && *env) {
#ifdef _WIN32
        const char separator = ';';
#else
        const char separator = ':';
#endif
        std::string value = env;
        std::size_t start = 0;
        while (start <= value.size()) {
            const auto end = value.find(separator, start);
            const auto item = value.substr(start, end == std::string::npos ? end : end - start);
            if (!item.empty())
                prefixes.emplace_back(item);
            if (end == std::string::npos)
                break;
            start = end + 1;
        }
    }
    // CMake resolves find_package(Pulp) from the first prefix that has the
    // package, so only that prefix decides.
    for (const auto& prefix : prefixes) {
        if (!installed_pulp_package_exists(prefix))
            continue;
        if (installed_pulp_package_has_vellum(prefix))
            return false;
        std::cerr << "Error: the installed Pulp SDK for " << detect_platform()
                  << " does not include the Vellum UI. Run the same command without --ui to use "
                     "Pulp's own UI.\n";
        return true;
    }
    return false;
}

// The release SDK stages the Vellum package at
// <prefix>/share/pulp/vellum-sdk/<version>/sdk, and `pulp create` passes only
// the Pulp prefix, so the generated find hints every CMAKE_PREFIX_PATH entry
// itself (it may run before or after find_package(Pulp)).
static std::string vellum_find_lines() {
    return "set(_pulp_vellum_hints \"\")\n"
           "foreach(_pulp_prefix IN LISTS CMAKE_PREFIX_PATH)\n"
           "    file(GLOB _pulp_prefix_hints LIST_DIRECTORIES true\n"
           "        \"${_pulp_prefix}/share/pulp/vellum-sdk/*/sdk\")\n"
           "    list(APPEND _pulp_vellum_hints ${_pulp_prefix_hints})\n"
           "endforeach()\n"
           "find_package(Vellum CONFIG REQUIRED PATHS ${_pulp_vellum_hints})";
}

static std::string make_vst3_uid() {
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<uint32_t> dist;

    std::array<uint32_t, 4> words = {
        dist(gen), dist(gen), dist(gen), dist(gen)
    };

    std::ostringstream out;
    out << "Steinberg::FUID(";
    for (std::size_t i = 0; i < words.size(); ++i) {
        if (i > 0) out << ", ";
        out << "0x"
            << std::uppercase
            << std::hex
            << std::setw(8)
            << std::setfill('0')
            << words[i];
    }
    out << ")";
    return out.str();
}

static std::string expand_template_str(const std::string& tmpl,
                                        const std::vector<std::pair<std::string,std::string>>& vars) {
    std::string result = tmpl;
    for (auto& [key, val] : vars) {
        result = replace_all_str(result, "{{" + key + "}}", val);
    }
    return result;
}

struct TemplateKitSelection {
    fs::path root;
    fs::path template_dir;
    std::string id;
    std::string name;
    std::vector<std::string> dependency_packages;
};

static std::vector<std::string> json_string_array_field(const pulp::cli::pkg::JsonValue& value,
                                                        const std::string& key) {
    auto* field = value.get(key);
    if (!field || field->type != pulp::cli::pkg::JsonValue::Array) return {};
    return field->as_string_array();
}

static bool is_builtin_template_name(const std::string& template_arg) {
    return template_arg == "effect" || template_arg == "instrument" || template_arg == "app" ||
           template_arg == "bare" || template_arg == "gain" || template_arg == "agent-toolkit" ||
           template_arg == "from-figma" || template_arg == "from-v0";
}

static bool template_dependencies_available(
    const fs::path& project_root,
    const pulp::cli::kit::KitValidationResult& validation,
    std::string& error) {
    if (validation.summary.dependency_packages.empty()) return true;
    if (project_root.empty()) {
        error = "template kit `" + validation.summary.id
            + "` declares dependency packages; run from a Pulp project and install curated dependencies with `pulp add` before using it";
        return false;
    }

    auto registry_result = pulp::cli::pkg::load_registry(project_root / "tools" / "packages" / "registry.json");
    if (!registry_result.error.empty()) {
        error = "cannot resolve template kit dependency packages: " + registry_result.error;
        return false;
    }
    auto installed = pulp::cli::pkg::load_lock_file(project_root / "packages.lock.json");
    for (const auto& dep : validation.summary.dependency_packages) {
        if (registry_result.registry.packages.find(dep)
            == registry_result.registry.packages.end()) {
            error = "template kit `" + validation.summary.id
                + "` depends on unknown curated package `" + dep + "`";
            return false;
        }
        if (installed.packages.find(dep) == installed.packages.end()) {
            error = "template kit `" + validation.summary.id
                + "` depends on `" + dep + "`; run `pulp add " + dep
                + "` before using this template kit";
            return false;
        }
    }
    return true;
}

static fs::path find_package_dependency_root(fs::path dir) {
    if (fs::is_regular_file(dir)) dir = dir.parent_path();
    if (dir.empty()) dir = fs::current_path();
    while (!dir.empty()) {
        if (fs::exists(dir / "packages.lock.json")
            || fs::exists(dir / "tools" / "packages" / "registry.json")) {
            return dir;
        }
        auto parent = dir.parent_path();
        if (parent == dir) break;
        dir = parent;
    }
    return {};
}

static std::optional<TemplateKitSelection> resolve_template_kit(const std::string& template_arg,
                                                                const fs::path& project_root,
                                                                std::string& error) {
    if (template_arg.empty()) return std::nullopt;

    const bool path_like =
        template_arg.find('/') != std::string::npos
#if defined(_WIN32)
        || template_arg.find('\\') != std::string::npos
#endif
        || fs::path(template_arg).is_absolute()
        || template_arg == "."
        || template_arg == ".."
        || template_arg == "pulp.package.json";
    if (!path_like && is_builtin_template_name(template_arg)) return std::nullopt;

    fs::path input(template_arg);
    if (!input.is_absolute()) input = fs::current_path() / input;

    std::error_code ec;
    if (!fs::exists(input, ec)) return std::nullopt;
    if (!path_like && fs::is_directory(input, ec) && !fs::exists(input / "pulp.package.json", ec)) {
        return std::nullopt;
    }
    ec.clear();
    if (!path_like && fs::is_regular_file(input, ec) && input.filename() != "pulp.package.json") {
        return std::nullopt;
    }

    auto validation = pulp::cli::kit::validate_manifest_path(input, true);
    if (!validation.ok()) {
        error = "template kit manifest is invalid; run `pulp kit validate --strict "
            + template_arg + "`";
        return std::nullopt;
    }
    if (std::find(validation.summary.kinds.begin(),
                  validation.summary.kinds.end(),
                  "template") == validation.summary.kinds.end()) {
        error = "template kit `" + validation.summary.id + "` does not declare kind `template`";
        return std::nullopt;
    }
    if (!template_dependencies_available(project_root, validation, error)) {
        return std::nullopt;
    }

    auto manifest = validation.summary.manifest_path;
    auto text = read_file_contents(manifest);
    pulp::cli::pkg::JsonParser parser{text};
    auto root = parser.parse();
    auto* exports = root.get("exports");
    if (!exports || exports->type != pulp::cli::pkg::JsonValue::Object) {
        error = "template kit `" + validation.summary.id + "` has no exports object";
        return std::nullopt;
    }
    auto templates = json_string_array_field(*exports, "templates");
    if (templates.empty()) {
        error = "template kit `" + validation.summary.id + "` has no exports.templates entry";
        return std::nullopt;
    }
    if (templates.size() > 1) {
        error = "template kit `" + validation.summary.id
            + "` exports multiple templates; this CLI slice supports one template directory";
        return std::nullopt;
    }

    fs::path rel(templates.front());
    if (!pulp::runtime::is_safe_relative_path(rel)) {
        error = "template kit `" + validation.summary.id
            + "` exports an unsafe template path";
        return std::nullopt;
    }

    auto template_dir = validation.summary.root / rel;
    auto root_canon = fs::weakly_canonical(validation.summary.root, ec);
    if (ec) root_canon = validation.summary.root.lexically_normal();
    auto template_canon = fs::weakly_canonical(template_dir, ec);
    if (ec) template_canon = template_dir.lexically_normal();
    if (!path_is_within(template_canon, root_canon) || !fs::is_directory(template_canon, ec)) {
        error = "template kit `" + validation.summary.id
            + "` exports a missing or unsafe template directory";
        return std::nullopt;
    }
    if (!fs::exists(template_canon / "CMakeLists.txt.template")
        || !fs::exists(template_canon / "processor.hpp.template")) {
        error = "template kit `" + validation.summary.id
            + "` must export CMakeLists.txt.template and processor.hpp.template";
        return std::nullopt;
    }

    TemplateKitSelection selection;
    selection.root = validation.summary.root;
    selection.template_dir = template_canon;
    selection.id = validation.summary.id;
    selection.name = validation.summary.name;
    selection.dependency_packages = validation.summary.dependency_packages;
    return selection;
}

// ── cmd_create ──────────────────────────────────────────────────────────────

int cmd_create(const std::vector<std::string>& args) {
    auto root = find_project_root();
    if (root.empty()) {
        // Try to find root from current binary's build dir
        auto build_dir = build_dir_from_current_binary();
        if (!build_dir.empty()) {
            root = cmake_home_directory(build_dir);
            if (!root.empty() && (!fs::exists(root / "CMakeLists.txt") || !fs::exists(root / "core")))
                root.clear();
        }
    }

    // Parse args
    std::string name, type = "effect", output_path, tmpl, targets_arg, ui;
    std::optional<std::string> manufacturer;
    bool no_build = false;
    bool ci_mode = false;
    bool in_tree_mode = false;
    bool mpe_mode = false;
    bool git_setup = true;
    std::string object_format = "sha256";
    // Default new projects to floating-SDK mode (track latest)
    // instead of exact-pin. `--pin` opts into exact-version pinning at
    // create-time for users who want reproducibility from day one.
    bool pin_at_create = false;
    // 2026-05 build-default flip: scaffolded projects default to Release
    // builds. Debug is opt-in via `--debug` for developers who need
    // assertions / faster iteration. Was Debug-by-default; that
    // silently shipped 5–10× slower binaries for users running the
    // resulting app and didn't match the "build the app" mental model.
    bool debug_build = false;
    for (size_t i = 0; i < args.size(); ++i) {
        auto take_value = [&](std::string& out, const char* flag) -> bool {
            if (i + 1 >= args.size() || (!args[i + 1].empty() && args[i + 1][0] == '-')) {
                std::cerr << "pulp create: " << flag << " requires a value\n";
                return false;
            }
            out = args[++i];
            return true;
        };
        if (args[i] == "--type") { if (!take_value(type, "--type")) return 2; continue; }
        if (args[i] == "--mpe") { mpe_mode = true; continue; }
        if (args[i] == "--template") { if (!take_value(tmpl, "--template")) return 2; continue; }
        if (args[i] == "--manufacturer") {
            if (!take_value(manufacturer.emplace(), "--manufacturer"))
                return 2;
            continue;
        }
        if (args[i] == "--output") { if (!take_value(output_path, "--output")) return 2; continue; }
        if (args[i] == "--ui") {
            if (!take_value(ui, "--ui"))
                return 2;
            continue;
        }
        if (args[i] == "--targets" || args[i] == "--target") {
            if (!take_value(targets_arg, args[i].c_str())) return 2;
            continue;
        }
        if (args[i] == "--in-tree" || args[i] == "--example") { in_tree_mode = true; continue; }
        if (args[i] == "--git") {
            git_setup = true;
            continue;
        }
        if (args[i] == "--no-git") {
            git_setup = false;
            continue;
        }
        if (args[i] == "--object-format") {
            if (!take_value(object_format, "--object-format"))
                return 2;
            if (object_format != "sha1" && object_format != "sha256") {
                std::cerr << "pulp create: --object-format must be sha1 or sha256\n";
                return 2;
            }
            continue;
        }
        if (args[i] == "--no-build") { no_build = true; continue; }
        if (args[i] == "--no-interactive" || args[i] == "--ci") { ci_mode = true; continue; }
        if (args[i] == "--pin") { pin_at_create = true; continue; }
        if (args[i] == "--debug") { debug_build = true; continue; }
        if (args[i] == "--help" || args[i] == "-h") {
            std::cout << "pulp create — create a new plugin project\n\n";
            std::cout << "Usage: pulp create <name> [options]\n\n";
            std::cout << "Options:\n";
            std::cout << "  --type <effect|instrument|app|bare>  Plugin type (default: effect)\n";
            std::cout << "  --mpe                                Opt into MPE (per-note expression) — only with --type instrument\n";
            std::cout << "  --template <name-or-kit-dir>         Use named template (e.g. gain, "
                         "agent-toolkit) or local template kit\n";
            std::cout << "  --manufacturer <name>                Manufacturer (default: CHANGE-ME; "
                         "replace before shipping)\n";
            std::cout << "  --output <dir>                       Override output directory\n";
            std::cout << "  --ui <vellum|none>                   Select UI stack; none is "
                         "audio-only (default: template behavior)\n";
            std::cout << "  --targets <list>                     Comma-separated extra targets (e.g. android)\n";
            std::cout << "  --in-tree, --example                 Add the project to examples/ using the local Pulp checkout\n";
            std::cout << "  --git, --no-git                      Initialize a Git repository "
                         "(default: --git for standalone projects)\n";
            std::cout
                << "  --object-format <sha1|sha256>       Git object format (default: sha256)\n";
            std::cout << "  --no-build                           Skip build after scaffolding\n";
            std::cout << "  --no-interactive, --ci               Non-interactive mode (use defaults)\n";
            std::cout << "  --pin                                Write the current SDK version into pulp.toml (default: floating, tracks latest)\n";
            std::cout << "  --debug                              Configure CMAKE_BUILD_TYPE=Debug (default: Release)\n";
            std::cout << "\nDefault behavior: create a standalone product project, even inside the Pulp repo.\n";
            std::cout << "Inside the repo, the default location is next to the repo root unless\n";
            std::cout << "PULP_PROJECTS_DIR or ~/.pulp/config.toml overrides it.\n";
            std::cout << "\nSDK pinning: new projects default to floating mode (sdk_version = \"latest\")\n";
            std::cout << "  so they track the latest installed SDK and pick up framework fixes\n";
            std::cout << "  on every rebuild. Pass --pin to write the exact current SDK version\n";
            std::cout << "  instead, or run `pulp project pin <version>` from inside the project\n";
            std::cout << "  at any time.\n";
            return 0;
        }
        if (!args[i].empty() && args[i][0] == '-') {
            std::cerr << "pulp create: unknown flag: " << args[i] << " ("
                      << create_flag_hint(args[i]) << ")\n";
            std::cerr << "Usage: pulp create <name> [--type effect|instrument|app|bare] [options]\n";
            return 2;
        }
        if (name.empty() && !args[i].empty() && args[i][0] != '-') { name = args[i]; continue; }
    }

    // Parse --targets list (comma-separated, case-insensitive)
    bool want_android = false;
    if (!targets_arg.empty()) {
        std::string buf;
        auto flush = [&]() {
            std::string lower;
            for (char c : buf) lower += static_cast<char>(std::tolower(c));
            lower = trim(lower);
            if (lower == "android") want_android = true;
            // Desktop targets (vst3/au/clap/standalone) are already handled via
            // default_create_formats() — accepting them here is a no-op so the
            // flag can be used uniformly.
            buf.clear();
        };
        for (char c : targets_arg) {
            if (c == ',' || c == ' ') flush();
            else buf += c;
        }
        flush();
    }

    if (!ui.empty() && ui != "none" && ui != "vellum") {
        std::cerr << "Error: --ui " << ui << " is not a UI stack; use vellum or none\n";
        return 1;
    }
    if (name.empty()) {
        std::cerr << "Usage: pulp create <name> [--type effect|instrument|app|bare] [options]\n";
        return 1;
    }

    std::optional<TemplateKitSelection> template_kit;
    if (!tmpl.empty()) {
        std::string template_kit_error;
        auto dependency_root = find_package_dependency_root(fs::current_path());
        if (dependency_root.empty()) dependency_root = root;
        template_kit = resolve_template_kit(tmpl, dependency_root, template_kit_error);
        if (!template_kit_error.empty()) {
            std::cerr << "Error: " << template_kit_error << "\n";
            return 1;
        }
    }

    // The agent tool kit template is a controlled instrument: a Standalone
    // build the capability broker can drive, so it is always an instrument and
    // only builds that one format.
    const bool agent_toolkit_template = tmpl == "agent-toolkit";
    if (agent_toolkit_template)
        type = "instrument";

    std::string template_key = tmpl.empty() ? type : tmpl;

    if (tmpl.empty() && type != "effect" && type != "instrument" && type != "app" && type != "bare") {
        std::cerr << "Error: --type must be 'effect', 'instrument', 'app', or 'bare'\n";
        return 1;
    }

    if (in_tree_mode && root.empty()) {
        std::cerr << "Error: --in-tree/--example can only be used from inside the Pulp repo\n";
        return 1;
    }

    bool standalone_mode = !in_tree_mode;

    auto log = [&](const std::string& msg) {
        if (!ci_mode) std::cout << msg;
    };

    // Compute names
    std::string class_name = to_class_name(name);
    std::string lower_name = to_lower_name(name);
    std::string ns = to_namespace_name(name);
    std::string factory = ns;
    std::string plugin_code = make_plugin_code(class_name);
    std::string aax_product_code = make_aax_product_code(class_name);
    std::string mfr_code = make_mfr_code(manufacturer ? *manufacturer : class_name);
    const std::string vendor = manufacturer ? to_namespace_name(*manufacturer) : "example";
    std::string bundle_id = "com." + vendor + "." + ns;
    std::string header_name = replace_all_str(lower_name, "-", "_") + ".hpp";
    std::string source_name = replace_all_str(lower_name, "-", "_") + ".cpp";

    // Output directory
    fs::path out_dir;
    if (!output_path.empty()) {
        out_dir = fs::path(output_path);
        if (!out_dir.is_absolute()) out_dir = fs::current_path() / out_dir;
    } else if (in_tree_mode) {
        out_dir = root / "examples" / lower_name;
    } else {
        out_dir = resolve_create_projects_base_dir(root) / lower_name;
    }

    if (in_tree_mode) {
        auto examples_root = root / "examples";
        if (!path_is_within(out_dir, examples_root)) {
            std::cerr << "Error: --in-tree projects must live under " << examples_root.string() << "\n";
            return 1;
        }
    } else if (!root.empty() && path_is_within(out_dir, root)) {
        std::cerr << "Error: standalone product projects must live outside the Pulp repo\n";
        std::cerr << "  Use --in-tree to scaffold under examples/, or choose --output outside\n";
        std::cerr << "  " << root.string() << "\n";
        return 1;
    }

    if (fs::exists(out_dir)) {
        std::cerr << "Error: " << out_dir.string() << " already exists\n";
        return 1;
    }

    // Quick doctor check
    log("Checking environment...\n");
    auto checks = run_doctor_checks(standalone_mode ? fs::path{} : root, standalone_mode);
    bool env_ok = true;
    for (auto& c : checks) {
        if (c.passed) continue;
        if (doctor_check_gates_project_creation(c)) {
            std::cout << "  \xe2\x9c\x97 " << c.name;
            if (!c.fix.empty()) std::cout << " — fix: " << c.fix;
            std::cout << "\n";
            env_ok = false;
            continue;
        }
        // Optional checks are advisory — they surface fix advice but
        // must not gate `pulp create`. The pulp-mcp row is
        // optional because the binary is only needed for the Claude
        // Code plugin's MCP server, not for creating a Pulp project.
        // Release-only checks (e.g. RELEASE_BOT_TOKEN) describe how tags get
        // published. Scaffolding a project does not publish anything, and a
        // repo secret is not something a contributor can set, so gating here
        // made `pulp create` unusable on any machine without release
        // credentials. `pulp doctor` still fails on them.
        // Checkout-health rows (e.g. a stale git lock somewhere in the
        // worktree set) describe an existing checkout, not the ability
        // to scaffold a new project. `pulp doctor` still fails on them.
        log("  \xe2\x9a\xa0 " + c.name
            + (c.detail.empty() ? std::string{} : (" — " + c.detail)) + "\n");
    }
    if (!env_ok) {
        std::cerr << "\nEnvironment issues found. Run `pulp doctor --fix` first.\n";
        return 1;
    }
    log("  \xe2\x9c\x93 Environment OK\n\n");

    if (standalone_mode && !root.empty()) {
        const bool needs_vst3 = type != "app" && type != "bare" && !agent_toolkit_template &&
                                !checkout_supports_vst3(root);
#ifdef __APPLE__
        const bool needs_au = type != "app" && type != "bare" && !agent_toolkit_template &&
                              !checkout_supports_au(root);
#else
        const bool needs_au = false;
#endif
        if (needs_vst3 || needs_au) {
            log("Preparing current checkout dependencies for standalone plugin formats...\n");
            if (ensure_checkout_dependencies(root) != 0) {
                std::cerr << "Error: could not prepare checkout dependencies.\n";
                return 1;
            }
            log("\n");
        }
    }

    auto formats = default_create_formats(root, type);
    if (agent_toolkit_template)
        formats = "Standalone";
    if (standalone_mode && !root.empty() && type != "app" && type != "bare" &&
        !agent_toolkit_template) {
        if (formats.find("VST3") == std::string::npos) {
            print_warn("VST3 SDK unavailable in current checkout — generating without VST3 support");
        }
#ifdef __APPLE__
        if (formats.find("AU") == std::string::npos) {
            print_warn("AudioUnitSDK unavailable in current checkout — generating without AU support");
        }
#endif
    }
#if defined(__APPLE__) || defined(_WIN32)
    if (formats.find("AAX") != std::string::npos && find_aax_sdk_root().empty()) {
        log("AAX is optional. Build the other formats now, or install the AAX SDK later and set PULP_AAX_SDK_DIR.\n");
        log("See https://developer.avid.com/aax/ for the AAX SDK and DigiShell/AAX Validator downloads.\n\n");
    }
#endif

    fs::path sdk_dir;
    std::string sdk_version = PULP_SDK_VERSION;
    fs::path templates_base = root.empty() ? fs::path{} : root / "tools" / "templates";

    if (standalone_mode && root.empty()) {
        log("Standalone mode — fetching SDK...\n");
        sdk_dir = ensure_sdk(sdk_version);
        if (sdk_dir.empty()) {
            std::cerr << "Error: could not obtain Pulp SDK. Check your internet connection.\n";
            return 1;
        }
        templates_base = sdk_dir / "templates";
    } else if (standalone_mode) {
        log("Standalone mode — using templates from the current checkout.\n");
    }

    std::string lower_name_underscored = replace_all_str(lower_name, "-", "_");
    std::string test_name = "test_" + lower_name_underscored + ".cpp";

    // Template variables
    std::vector<std::pair<std::string, std::string>> vars = {
        {"PLUGIN_NAME", name},
        {"CLASS_NAME", class_name},
        {"LOWER_NAME", lower_name_underscored},
        {"PLUGIN_URI", "http://pulp.audio/plugins/" + lower_name},
        {"NAMESPACE", ns},
        {"FACTORY_NAME", factory},
        {"HEADER_NAME", header_name},
        {"SOURCE_NAME", source_name},
        {"TARGET_NAME", class_name},
        {"MANUFACTURER", manufacturer.value_or("CHANGE-ME")},
        {"MANUFACTURER_CODE", mfr_code},
        {"BUNDLE_ID", bundle_id},
        {"VERSION", "1.0.0"},
        {"PLUGIN_CODE", plugin_code},
        {"AAX_PRODUCT_CODE", formats.find("AAX") != std::string::npos ? aax_product_code : ""},
        {"AAX_NATIVE_CODE", formats.find("AAX") != std::string::npos ? plugin_code : ""},
        {"FORMATS", formats},
        {"DESCRIPTION", type == "app"    ? "A standalone Pulp audio application"
                        : type == "bare" ? "A minimal Pulp project"
                                         : "A Pulp audio " + type},
        {"VST3_UID", make_vst3_uid()},
        {"SDK_VERSION", sdk_version},
        {"UI_MODE_LINE", ui == "none" ? "NO_EDITOR" : ""},
        {"VIEW_HEADER", lower_name_underscored + "_view.hpp"},
        {"VIEW_TYPE", ns + "::" + class_name + "View"},
        {"VELLUM_FIND_LINE", ui == "vellum" ? vellum_find_lines() : std::string()},
        {"VELLUM_HELPER_LINE",
         ui == "vellum"
             ? "if(DEFINED PULP_ROOT_DIR)\n"
               "    "
               "include(\"${PULP_ROOT_DIR}/integrations/pulp-vellum/cmake/"
               "PulpVellumEditorPackage.cmake\")\n"
               "else()\n"
               "    include(\"${PULP_SDK_DIR}/lib/cmake/Pulp/PulpVellumEditorPackage.cmake\")\n"
               "endif()"
             : ""},
        {"UI_LINE",
         ui == "vellum" ? "UI " + class_name + "_VellumEditor" : (ui == "none" ? "NO_EDITOR" : "")},
    };

    auto source_template_dir = template_kit ? template_kit->template_dir
                                            : templates_base / template_key;
    auto cmake_template_dir = standalone_mode
        ? templates_base / "standalone" / template_key
        : source_template_dir;

    if (template_kit) {
        cmake_template_dir = source_template_dir;
    } else if (standalone_mode && !root.empty()) {
        auto local_templates_base = root / "tools" / "templates";
        if (!fs::exists(source_template_dir) && fs::exists(local_templates_base / template_key)) {
            source_template_dir = local_templates_base / template_key;
        }
        if (!fs::exists(cmake_template_dir) &&
            fs::exists(local_templates_base / "standalone" / template_key)) {
            cmake_template_dir = local_templates_base / "standalone" / template_key;
        }
    }

    if (standalone_mode && !fs::exists(cmake_template_dir)) {
        cmake_template_dir = source_template_dir;
    }

    if (!fs::exists(source_template_dir)) {
        std::cerr << "Error: template directory not found at " << source_template_dir.string() << "\n";
        if (!tmpl.empty())
            std::cerr << "Available templates: effect, instrument, gain, agent-toolkit\n";
        return 1;
    }
    if (template_kit) {
        std::vector<std::pair<std::string, fs::path>> supported_format_files = {
            {"VST3", source_template_dir / "vst3_entry.cpp.template"},
            {"CLAP", source_template_dir / "clap_entry.cpp.template"},
            {"AU", source_template_dir / "au_v2_entry.cpp.template"},
            {"AUv3", source_template_dir / "au_v3_entry.cpp.template"},
            {"LV2", source_template_dir / "lv2_entry.cpp.template"},
            {"AAX", source_template_dir / "aax_entry.cpp.template"},
            {"Standalone", source_template_dir / "CMakeLists.txt.template"},
        };
        std::string filtered_formats;
        std::istringstream in(formats);
        std::string token;
        while (in >> token) {
            auto it = std::find_if(
                supported_format_files.begin(),
                supported_format_files.end(),
                [&](const auto& candidate) {
                    return candidate.first == token && fs::exists(candidate.second);
                });
            if (it == supported_format_files.end()) continue;
            if (!filtered_formats.empty()) filtered_formats += " ";
            filtered_formats += token;
        }
        if (filtered_formats.empty()) {
            std::cerr << "Error: template kit " << template_kit->id
                      << " does not export any buildable format entry templates\n";
            return 1;
        }
        formats = filtered_formats;
        for (auto& [key, value] : vars) {
            if (key == "FORMATS") {
                value = formats;
                break;
            }
        }
    }

    const auto cmake_template = cmake_template_dir / "CMakeLists.txt.template";
    const auto cmake_content = read_file_contents(cmake_template);
    const bool organized_layout =
        !template_kit && cmake_content.find("tests/test_{{LOWER_NAME}}.cpp") != std::string::npos;
    const std::string source_prefix = organized_layout ? "src/" : "";
    const std::string entry_prefix = organized_layout ? "src/entry/" : "";
    const std::string test_prefix = organized_layout ? "tests/" : "";

    if (ui == "vellum") {
        const bool has_view_templates = fs::exists(source_template_dir / "view.hpp.template") &&
                                        fs::exists(source_template_dir / "view.cpp.template");
        if (!fs::exists(cmake_template) || cmake_content.find("{{UI_LINE}}") == std::string::npos ||
            !has_view_templates) {
            std::cerr << "Error: --ui vellum is not available for the " << template_key
                      << " template yet; it uses a script UI\n";
            return 1;
        }
    }
    if (standalone_mode && reject_missing_installed_vellum(ui, sdk_dir))
        return 1;

    std::string vellum_editor;
    if (ui == "vellum") {
        const auto view_include =
            organized_layout ? "${CMAKE_CURRENT_SOURCE_DIR}/src" : "${CMAKE_CURRENT_SOURCE_DIR}";
        vellum_editor = "pulp_add_vellum_editor_package(" + class_name + "_VellumEditor\n";
        vellum_editor += "    VIEW_HEADER \"" + lower_name_underscored + "_view.hpp\"\n";
        vellum_editor += "    VIEW_TYPE " + ns + "::" + class_name + "View\n";
        vellum_editor += std::string("    VIEW_INCLUDE_DIRS \"") + view_include + "\"\n";
        vellum_editor +=
            "    SOURCES \"" + source_prefix + lower_name_underscored + "_view.cpp\"\n)";
    }
    vars.emplace_back("VELLUM_EDITOR_LINE", vellum_editor);
    const std::string aax_factory = ns + "::create_" + factory;
    const std::string aax_generic_entry = "PULP_AAX_PLUGIN(" + aax_factory + ")";
    vars.emplace_back("AAX_ENTRY", ui == "vellum"
                                       ? "#if defined(__APPLE__)\nPULP_AAX_PLUGIN_WITH_GUI(" +
                                             aax_factory + ")\n#else\n" + aax_generic_entry +
                                             "\n#endif"
                                       : aax_generic_entry);

    fs::create_directories(out_dir);
    if (standalone_mode) {
        log("Mode: standalone product project (default)\n");
        if (!root.empty()) {
            log("  Creating outside the repo so the generated project behaves like an end-user install.\n");
            log("  Use --in-tree to add an example under examples/ instead.\n");
        }
    } else {
        log("Mode: in-tree example project\n");
        log("  Using the local checkout and adding the project to examples/.\n");
    }
    if (template_kit) {
        log("Template kit: " + template_kit->id + " (" + template_kit->name + ")\n");
    }
    log("Creating " + name + " (" + type + ") at " + out_dir.string() + "\n\n");

    struct FileMapping { std::string tmpl; std::string output; };
    std::vector<FileMapping> file_map = {
        {"processor.hpp.template", source_prefix + header_name},
        {"processor.cpp.template", source_prefix + source_name},
        {"view.hpp.template", source_prefix + lower_name_underscored + "_view.hpp"},
        {"view.cpp.template", source_prefix + lower_name_underscored + "_view.cpp"},
        {"agent_operations.cpp.template", source_prefix + "agent_operations.cpp"},
        {"CMakeLists.txt.template", "CMakeLists.txt"},
        {"clap_entry.cpp.template", entry_prefix + "clap_entry.cpp"},
        {"vst3_entry.cpp.template", entry_prefix + "vst3_entry.cpp"},
        {"lv2_entry.cpp.template", entry_prefix + "lv2_entry.cpp"},
        {"au_v2_entry.cpp.template", entry_prefix + "au_v2_entry.cpp"},
        {"aax_entry.cpp.template", entry_prefix + "aax_entry.cpp"},
        {"test.cpp.template", test_prefix + test_name},
    };

    if (mpe_mode && type != "instrument") {
        std::cerr << "Warning: --mpe has no effect unless --type instrument; ignoring.\n";
        mpe_mode = false;
    }

    for (auto& [tmpl_file, outfile] : file_map) {
        if (tmpl_file == "clap_entry.cpp.template" && formats.find("CLAP") == std::string::npos) continue;
        if (tmpl_file == "vst3_entry.cpp.template" && formats.find("VST3") == std::string::npos) continue;
        if (tmpl_file == "lv2_entry.cpp.template" && formats.find("LV2") == std::string::npos) continue;
        if (tmpl_file == "au_v2_entry.cpp.template" && formats.find("AU") == std::string::npos) continue;
        if (tmpl_file == "aax_entry.cpp.template" && formats.find("AAX") == std::string::npos) continue;
        if ((tmpl_file == "view.hpp.template" || tmpl_file == "view.cpp.template") &&
            ui != "vellum")
            continue;
        auto tmpl_path = (tmpl_file == "CMakeLists.txt.template")
            ? cmake_template_dir / tmpl_file
            : source_template_dir / tmpl_file;
        if (!fs::exists(tmpl_path)) continue;
        auto content = read_file_contents(tmpl_path);
        auto expanded = expand_template_str(content, vars);
        // --mpe post-processing: add supports_mpe = true to the descriptor
        // and insert an include for mpe_buffer.hpp in the processor header.
        if (mpe_mode && tmpl_file == "processor.hpp.template") {
            const std::string accepts_line = ".accepts_midi = true,";
            auto pos = expanded.find(accepts_line);
            if (pos != std::string::npos) {
                expanded.insert(pos + accepts_line.size(),
                    "\n        .supports_mpe = true,");
            }
            const std::string include_anchor = "#include <pulp/format/processor.hpp>";
            pos = expanded.find(include_anchor);
            if (pos != std::string::npos) {
                expanded.insert(pos + include_anchor.size(),
                    "\n#include <pulp/midi/mpe_buffer.hpp>");
            }
        }
        fs::create_directories((out_dir / outfile).parent_path());
        std::ofstream f(out_dir / outfile);
        f << expanded;
        log("  Created " + outfile +
            (mpe_mode && tmpl_file == "processor.hpp.template" ? " (MPE)" : "") + "\n");
    }

    // Standalone main.cpp
    if (formats.find("Standalone") != std::string::npos) {
        const auto main_path = out_dir / (source_prefix + "main.cpp");
        fs::create_directories(main_path.parent_path());
        std::ofstream f(main_path);
        f << "#include \"" << header_name << "\"\n";
        f << "#include <pulp/format/standalone.hpp>\n\n";
        f << "int main() {\n";
        f << "    pulp::format::StandaloneApp app(" << ns << "::create_" << factory << ");\n";
        f << "    pulp::format::StandaloneConfig config;\n";
        if (type == "instrument") {
            f << "    config.input_channels = 0;\n";
        } else {
            f << "    config.input_channels = 2;\n";
        }
        f << "    config.output_channels = 2;\n";
        f << "    app.set_config(config);\n";
        f << "    return app.run_with_editor(false) ? 0 : 1;\n";
        f << "}\n";
        log("  Created " + source_prefix + "main.cpp\n");
    }

    // Copy UI script directory if template includes one
    auto ui_template_dir = source_template_dir / "ui";
    if (fs::exists(ui_template_dir)) {
        auto ui_out_dir = out_dir / "ui";
        fs::create_directories(ui_out_dir);
        for (auto& entry : fs::directory_iterator(ui_template_dir)) {
            auto content = read_file_contents(entry.path());
            auto expanded = expand_template_str(content, vars);
            auto out_path = ui_out_dir / entry.path().filename();
            std::ofstream f(out_path);
            f << expanded;
            std::cout << "  Created ui/" << entry.path().filename().string() << "\n";
        }
    }

    // Generate pulp.toml for standalone projects
    if (standalone_mode) {
        std::ofstream f(out_dir / "pulp.toml");
        f << "[pulp]\n";
        // Floating-SDK default. Unpinned projects track the
        // latest installed SDK on every rebuild, so users automatically
        // pick up framework fixes without remembering to run an
        // explicit upgrade. `--pin` writes the exact resolved version
        // for users who want reproducibility from day one.
        //
        // The `"latest"` marker is interpreted by version_diag.cpp and
        // the SDK-resolution path in cmd_build / cmd_run / ... — it
        // resolves to the newest sibling under ~/.pulp/sdk/<ver>/ at
        // command time, falling back to the CLI's own SDK_VERSION if
        // no installed SDK exists.
        if (pin_at_create) {
            f << "sdk_version = \"" << sdk_version << "\"\n";
        } else {
            f << "sdk_version = \"latest\"\n";
        }
        const char* sha = std::getenv("PULP_BUILD_INFO_GIT_SHA");
        f << "generated_by = \"pulp " << PULP_SDK_VERSION << " (" << (sha && *sha ? sha : "unknown")
          << ")\"\n";
        log("  Created pulp.toml\n");
        if (!pin_at_create) {
            log("  SDK mode: floating (tracks latest installed) — pin with `pulp project pin <version>`\n");
        }
    }

    if (standalone_mode && organized_layout) {
        const auto common = templates_base / "standalone" / "common";
        for (const auto& [input, output] : std::array<FileMapping, 4>{{
                 {"README.md.template", "README.md"},
                 {"ci.yml.template", ".github/workflows/ci.yml"},
                 {"gitignore.template", ".gitignore"},
                 {"Testing.cmake.template", "cmake/Testing.cmake"},
             }}) {
            const auto source = common / input;
            const auto destination = out_dir / output;
            if (!fs::is_regular_file(source)) {
                std::cerr << "Error: missing template " << source.string() << "\n";
                return 1;
            }
            fs::create_directories(destination.parent_path());
            std::ofstream file(destination);
            file << expand_template_str(read_file_contents(source), vars);
            if (!file) {
                std::cerr << "Error: could not write " << destination.string() << "\n";
                return 1;
            }
            log("  Created " + output + "\n");
        }
    }

    // Android target scaffold (experimental).
    if (want_android) {
        auto android_tmpl_dir = templates_base / "android";
        if (!fs::exists(android_tmpl_dir) && !root.empty()) {
            android_tmpl_dir = root / "tools" / "templates" / "android";
        }
        if (!fs::exists(android_tmpl_dir)) {
            print_warn("Android template directory not found — skipping Android scaffold");
        } else {
            auto android_out = out_dir / "android";
            fs::create_directories(android_out);
            log("\nScaffolding Android project (experimental)...\n");

            // Walk the template tree and expand every .template file.
            for (auto& entry : fs::recursive_directory_iterator(android_tmpl_dir)) {
                if (!entry.is_regular_file()) continue;
                auto rel = fs::relative(entry.path(), android_tmpl_dir);
                auto rel_str = rel.generic_string();
                std::string out_rel = rel_str;
                if (out_rel.size() > 9 && out_rel.substr(out_rel.size() - 9) == ".template") {
                    out_rel = out_rel.substr(0, out_rel.size() - 9);
                }
                // Rename MainActivity placeholder path to real namespace package.
                // Template lives at app/src/main/java/MainActivity.kt.template;
                // put it under app/src/main/java/<namespace>/MainActivity.kt
                if (out_rel == "app/src/main/java/MainActivity.kt") {
                    out_rel = "app/src/main/java/" + ns + "/MainActivity.kt";
                }
                auto out_path = android_out / out_rel;
                fs::create_directories(out_path.parent_path());
                auto content = read_file_contents(entry.path());
                auto expanded = expand_template_str(content, vars);
                std::ofstream f(out_path);
                f << expanded;
                log("  Created android/" + out_rel + "\n");
            }
            log("\n  Android scaffold is experimental. See android/README.md for\n"
                "  build instructions and current limitations.\n");
        }
    }

    // Add to examples/CMakeLists.txt (in-tree mode only)
    if (in_tree_mode) {
        auto examples_cmake = root / "examples" / "CMakeLists.txt";
        auto rel_dir = fs::relative(out_dir, root / "examples").generic_string();

        if (fs::exists(examples_cmake)) {
            std::string cmake_content = read_file_contents(examples_cmake);
            std::string add_line = "add_subdirectory(" + rel_dir + ")";
            if (cmake_content.find(add_line) == std::string::npos) {
                std::ofstream f(examples_cmake, std::ios::app);
                f << "\n# " << name << " (generated by pulp create)\n"
                  << add_line << "\n";
                log("  Added to examples/CMakeLists.txt\n");
            }
        }
    }

    // Standalone projects start life as their own repository by default. All
    // Git configuration is scoped to these commands, so the user's config is
    // never changed. In-tree examples are always left in the checkout's repo.
    bool git_initialized = false;
    bool git_skipped_existing_worktree = false;
    if (standalone_mode && git_setup) {
        if (object_format == "sha256" && !git_supports_sha256()) {
            std::cout << "Git setup skipped: Git 2.29 or newer is required for SHA-256 "
                         "repositories (use --object-format sha1).\n";
        } else {
            const auto worktree = run_create_git(out_dir, {"rev-parse", "--is-inside-work-tree"});
            if (worktree.ok && trim(worktree.output) == "true") {
                git_skipped_existing_worktree = true;
                std::cout
                    << "Git setup skipped: target is already inside an existing Git work tree.\n";
            } else {
                // SHA-1 is Git's own default; naming it would need Git 2.29+.
                std::vector<std::string> init_args{"init", "-q"};
                if (object_format != "sha1")
                    init_args.push_back("--object-format=" + object_format);
                init_args.push_back("--initial-branch=main");
                auto initialized = run_create_git(out_dir, init_args);
                if (!initialized.ok && object_format == "sha1") {
                    // --initial-branch needs Git 2.28; older Git names the branch afterwards.
                    initialized = run_create_git(out_dir, {"init", "-q"});
                    if (initialized.ok)
                        initialized =
                            run_create_git(out_dir, {"symbolic-ref", "HEAD", "refs/heads/main"});
                }
                if (!initialized.ok) {
                    std::cerr << "Error: could not initialize the Git repository in "
                              << out_dir.string() << "\n";
                    return 1;
                }
                // The scaffold commit must not depend on the user's Git setup:
                // signing, hook directories and commit hooks are all disabled.
#ifdef _WIN32
                const char* no_hooks = "core.hooksPath=NUL";
#else
                const char* no_hooks = "core.hooksPath=/dev/null";
#endif
                if (!run_create_git(out_dir, {"add", "-A"}).ok ||
                    !run_create_git(out_dir,
                                    {"-c", "user.name=Pulp", "-c", "user.email=pulp@pulp.audio",
                                     "-c", "commit.gpgsign=false", "-c", no_hooks, "commit",
                                     "--no-verify", "--no-gpg-sign", "-qm", "Initial commit"})
                         .ok) {
                    std::cerr << "Error: could not create the initial Git commit in "
                              << out_dir.string() << "\n";
                    return 1;
                }
                git_initialized = true;
                std::cout << "  Initialized Git repository (" << object_format
                          << ") with an initial commit\n";
            }
        }
    }

    // Register the new project in ~/.pulp/projects.json so
    // `pulp doctor --versions` can report per-project skew without an
    // opt-in disk scan. The registry is a best-effort
    // diagnostic surface — a failure here is non-fatal and logged only
    // in non-CI mode so we don't clutter CI-driven scaffold output.
    {
        auto reg = pulp::cli::projects_registry::registry_path();
        // Check the write result rather than blindly printing
        // "Registered" — otherwise a
        // failed `write_registry()` in an unwritable $PULP_HOME
        // surfaces as "registered" to the user but the project is
        // missing from the file. Scaffold itself still succeeds
        // (the project tree IS on disk) — we just report honestly
        // that the diagnostic registry didn't persist.
        bool wrote_ok = false;
        pulp::cli::projects_registry::add_project(reg, out_dir, name, &wrote_ok);
        if (wrote_ok) {
            log("  Registered in " + reg.string() + "\n");
        } else {
            log("  (note) could not write registry at " + reg.string() + "\n");
        }
    }

    log("\n");

    if (!manufacturer)
        std::cout << "Note: Set --manufacturer before shipping.\n";

    if (no_build) {
        log("Scaffolding complete. Run `pulp build` to build.\n");
        return 0;
    }

    auto build_targets = pulp::cli::create_default_build_targets(
        class_name, type, formats, !template_kit.has_value());
    std::vector<std::string> build_args{"--target"};
    build_args.insert(build_args.end(), build_targets.begin(), build_targets.end());
    build_args.push_back("--config");
    build_args.push_back(pulp::cli::create_build_config(debug_build));

    // Build
    log("Building...\n");
    if (standalone_mode) {
        if (sdk_dir.empty()) {
            if (!root.empty()) {
                log("Preparing local SDK from the current checkout...\n");
                sdk_dir = ensure_checkout_sdk(root, sdk_version);
            } else {
                log("Fetching SDK for standalone build...\n");
                sdk_dir = ensure_sdk(sdk_version);
            }
            if (sdk_dir.empty()) {
                std::cerr << "Error: could not obtain Pulp SDK. ";
                if (!root.empty()) {
                    std::cerr << "Run with --no-build to scaffold only, or use --in-tree while developing Pulp.\n";
                } else {
                    std::cerr << "Check your internet connection.\n";
                }
                return 1;
            }
        }

        // Same generator choice as `pulp build`'s fresh configure; without it
        // the project gets CMake's platform default (Makefiles on macOS/Linux).
        const bool use_ninja =
            configure_ninja_available() && !fs::exists(out_dir / "build" / "CMakeCache.txt");
        std::string configure_cmd = pulp::cli::create_standalone_configure_command(
            out_dir, out_dir / "build", debug_build, sdk_dir, use_ninja);
        append_windows_visual_studio_generator_args(configure_cmd);
        int rc = run_with_spinner(configure_cmd, "Configuring");
        if (rc != 0) {
            std::cerr << "Configure failed.\n";
            return rc;
        }

        rc = run_governed_cmake_build(out_dir, out_dir / "build", build_args, "pulp create");
        if (rc != 0) {
            std::cerr << "Build failed.\n";
            return rc;
        }

        log("\nRunning tests...\n");
        rc = run(pulp::cli::create_standalone_ctest_command(out_dir / "build",
                                                            debug_build));
        if (rc != 0) {
            std::cerr << "Tests failed.\n";
            return rc;
        }
    } else {
        auto example_rel_dir = fs::relative(out_dir, root / "examples");
        std::string configure_cmd = "cmake -S " + shell_quote(root) + " -B "
                                  + shell_quote(root / "build")
                                  + " -DCMAKE_BUILD_TYPE="
                                  + (debug_build ? "Debug" : "Release");
        append_windows_visual_studio_generator_args(configure_cmd);
        int rc = run_with_spinner(configure_cmd, "Configuring");
        if (rc != 0) {
            std::cerr << "Configure failed.\n";
            return rc;
        }

        rc = run_governed_cmake_build(root, root / "build", build_args, "pulp create");
        if (rc != 0) {
            std::cerr << "Build failed.\n";
            return rc;
        }

        log("\nRunning tests...\n");
        auto test_binary = root / "build" / "examples" / example_rel_dir / (class_name + "-test");
        if (fs::exists(test_binary)) {
            rc = run(test_binary.string());
        } else {
            rc = run("ctest --test-dir " + (root / "build").string()
                     + " -C " + pulp::cli::create_build_config(debug_build)
                     + " -R \"" + name + "\" --output-on-failure");
        }
        if (rc != 0) {
            std::cerr << "Tests failed.\n";
            return rc;
        }
    }

    std::string test_filter = replace_all_str(lower_name, "-", "_");

    // Success report
    std::cout << "\n  \xe2\x9c\x93 " << name << " is ready!\n\n";
    std::cout << "  Source:     " << out_dir.string() << "\n";

    if (standalone_mode) {
        std::cout << "  SDK:        " << sdk_dir.string() << "\n";
    }

    auto build_dir = standalone_mode ? (out_dir / "build") : (root / "build");
    auto matches_format_artifact = [&](const fs::path& path, const std::string& fmt) {
        const auto filename = path.filename().string();
        if (fmt == "VST3") {
            return filename == class_name + ".vst3"
                || filename == class_name + ".dll"
                || filename == "lib" + class_name + ".so";
        }
        if (fmt == "CLAP") return filename == class_name + ".clap";
        if (fmt == "LV2") return filename == class_name + ".lv2";
        if (fmt == "AU") return filename == class_name + ".component";
        if (fmt == "AAX") return filename == class_name + ".aaxplugin";
        return false;
    };
    auto find_format_artifact = [&](const std::string& fmt) -> fs::path {
        auto fmt_dir = build_dir / fmt;
        if (!fs::exists(fmt_dir)) return {};
        for (auto& entry : fs::recursive_directory_iterator(fmt_dir)) {
            if (matches_format_artifact(entry.path(), fmt)) {
                return entry.path();
            }
        }
        return {};
    };
    for (auto fmt : {"VST3", "CLAP", "LV2", "AU", "AAX"}) {
        if (auto artifact = find_format_artifact(fmt); !artifact.empty()) {
            std::cout << "  " << fmt << ":       " << artifact.string() << "\n";
        }
    }
    auto find_standalone_artifact = [&]() -> fs::path {
        auto standalone_app = build_dir / (class_name + ".app");
        if (fs::exists(standalone_app)) return standalone_app;
        auto standalone_bin = build_dir / class_name;
        if (fs::exists(standalone_bin)) return standalone_bin;
        for (auto& entry : fs::recursive_directory_iterator(build_dir)) {
            const auto filename = entry.path().filename().string();
            if (filename == class_name + ".exe" || filename == class_name || filename == class_name + ".app") {
                return entry.path();
            }
        }
        return {};
    };
    if (auto standalone = find_standalone_artifact(); !standalone.empty()) {
        std::cout << "  Standalone: " << standalone.string() << "\n";
    }

    std::cout << "\n  Next steps:\n";
    if (standalone_mode) {
        std::cout << "    cd " << out_dir.string() << "\n";
    }
    std::cout << "    pulp build              # rebuild after changes\n";
    std::cout << "    pulp test -R " << test_filter << "  # run tests\n";
    std::cout << "    pulp validate           # validate plugin formats\n";
    if (git_initialized) {
        std::cout << "\n  Publish on GitHub (create the remote as SHA-256):\n";
        std::cout << "    gh api user/repos -f name=" << lower_name
                  << " -f private=true -f hash_algorithm=sha256\n";
        std::cout << "    git remote add origin https://github.com/<owner>/" << lower_name
                  << ".git\n";
        std::cout << "    git push -u origin main\n";
        std::cout << "  GitHub must create the remote repository as SHA-256; a SHA-1 repository "
                     "rejects a SHA-256 push.\n";
    } else if (git_skipped_existing_worktree) {
        std::cout
            << "  Git setup was skipped because this project is inside an existing work tree.\n";
    }
    return 0;
}
