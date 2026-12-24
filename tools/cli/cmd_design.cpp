// cmd_design.cpp — `pulp design`: route offline verbs, else launch the tool.
//
// The offline subcommand handlers live in cmd_design_subcommands.cpp; this file
// dispatches to them and otherwise discovers the project, builds, and launches
// the live GPU design tool.

#include "cli_common.hpp"
#if PULP_ENABLE_DESIGN_IMPORT
#include "cmd_design_subcommands.hpp"
#include "design_binding.hpp"
#include "ship_dev_build_guard.hpp"
#endif

#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// 1 in an SDK whose UI comes from Vellum, which builds no design import: the
// offline verbs are Vellum's (`vellum design`), and the live design tool is
// retired in favour of `vellum dev`.
#ifndef PULP_CLI_DESIGN_FROM_VELLUM
#define PULP_CLI_DESIGN_FROM_VELLUM 0
#endif

int cmd_design(const std::vector<std::string>& args) {
#if PULP_CLI_DESIGN_FROM_VELLUM
    // Pulp's verb, then Vellum's name for it.
    static constexpr std::pair<const char*, const char*> kVerbs[] = {
        {"lint", "md-lint"},      {"diff", "md-diff"},
        {"compile", "compile"},   {"lint-adherence", "lint-adherence"},
        {"record", "record"},     {"gallery", "gallery"},
        {"tweak", "tweak"},       {"handoff", "handoff"},
        {"variants", "variants"},
    };
    if (!args.empty()) {
        for (const auto& [pulp_verb, vellum_verb] : kVerbs) {
            if (args[0] != pulp_verb)
                continue;
            if (args[0] == std::string_view("gallery"))
                std::cerr << "pulp design gallery: forwarding to `vellum design gallery`, which "
                             "lists cards but does not render them yet.\n";
            std::vector<std::string> forwarded{vellum_verb};
            forwarded.insert(forwarded.end(), args.begin() + 1, args.end());
            return forward_to_vellum(std::string("design ") + pulp_verb, "design", forwarded);
        }
    }
    std::cerr << "pulp design: the live design tool is retired in this SDK, which serves its "
                 "UI from Vellum.\n"
                 "  Iterate on a Vellum UI with: vellum dev\n"
                 "  The offline verbs forward to `vellum design`: lint (md-lint), diff "
                 "(md-diff), compile, lint-adherence, record, gallery, tweak, handoff, "
                 "variants.\n";
    return 2;
#elif !PULP_ENABLE_DESIGN_IMPORT
    (void)args;
    std::cerr << "pulp design is unavailable in this SDK build; enable "
                 "PULP_ENABLE_DESIGN_IMPORT to build the authoring tools.\n";
    return 2;
#else
    using namespace pulp::cli::design;
    // `pulp design lint` and `pulp design diff` operate on DESIGN.md
    // files and do NOT launch the live design tool. They short-circuit
    // before the design-tool build path.
    if (!args.empty()) {
        if (args[0] == "lint") {
            return run_lint(std::vector<std::string>(args.begin() + 1, args.end()));
        }
        if (args[0] == "diff") {
            return run_diff(std::vector<std::string>(args.begin() + 1, args.end()));
        }
        if (args[0] == "compile") {
            return run_compile(std::vector<std::string>(args.begin() + 1, args.end()));
        }
        if (args[0] == "lint-adherence") {
            return run_lint_adherence(std::vector<std::string>(args.begin() + 1, args.end()));
        }
        if (args[0] == "record") {
            return run_record(std::vector<std::string>(args.begin() + 1, args.end()));
        }
        if (args[0] == "gallery") {
            return run_gallery(std::vector<std::string>(args.begin() + 1, args.end()));
        }
        if (args[0] == "tweak") {
            return run_tweak(std::vector<std::string>(args.begin() + 1, args.end()));
        }
        if (args[0] == "handoff") {
            return run_handoff(std::vector<std::string>(args.begin() + 1, args.end()));
        }
        if (args[0] == "variants") {
            return run_variants(std::vector<std::string>(args.begin() + 1, args.end()));
        }
    }

    fs::path cwd_root = find_project_root();
    fs::path build_dir;
    fs::path script_path;
    std::vector<std::string> pass_through;
    bool build_dir_explicit = false;
    std::string root_reason = cwd_root.empty() ? "" : "current checkout";
    std::string build_reason;
    std::string script_reason;

    bool watch_mode = false;

    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--watch" || args[i] == "-w") {
            watch_mode = true;
            continue;
        }
        if (args[i] == "--build-dir") {
            if (i + 1 >= args.size() || (!args[i + 1].empty() && args[i + 1][0] == '-')) {
                std::cerr << "pulp design: --build-dir requires a value\n";
                return 2;
            }
            build_dir = fs::absolute(args[++i]);
            build_dir_explicit = true;
            build_reason = "explicit --build-dir";
            continue;
        }
        if (args[i] == "--script") {
            if (i + 1 >= args.size() || (!args[i + 1].empty() && args[i + 1][0] == '-')) {
                std::cerr << "pulp design: --script requires a value\n";
                return 2;
            }
            script_path = fs::absolute(args[++i]);
            script_reason = "explicit --script";
            continue;
        }
        pass_through.push_back(args[i]);
    }

    if (script_path.empty() && !pass_through.empty() && !pass_through.front().empty()
        && pass_through.front()[0] != '-') {
        fs::path candidate = pass_through.front();
        auto ext = candidate.extension().string();
        if (ext == ".js" || ext == ".mjs" || ext == ".cjs") {
            script_path = candidate.is_absolute() ? candidate : fs::absolute(candidate);
            script_reason = "positional script argument";
            pass_through.erase(pass_through.begin());
        }
    }

    auto binary_build_dir = build_dir_from_current_binary();
    auto binary_root = cmake_home_directory(binary_build_dir);
    auto cache_root = cmake_home_directory(build_dir);
    pulp::cli::DesignBindingInput binding_input;
    binding_input.cwd_root = cwd_root;
    binding_input.build_dir = build_dir;
    binding_input.script_path = script_path;
    binding_input.script_root = script_path.empty() ? fs::path{} : find_project_root_from(script_path.parent_path());
    binding_input.build_dir_cache_root = cache_root;
    binding_input.binary_build_dir = binary_build_dir;
    binding_input.binary_root = binary_root;
    binding_input.build_dir_explicit = build_dir_explicit;
    binding_input.script_explicit = !script_reason.empty() && script_reason != "positional script argument";

    auto binding = pulp::cli::resolve_design_binding(binding_input);
    if (!binding.ok) {
        std::cerr << "Error: " << binding.error << "\n";
        return 1;
    }

    auto root = binding.root;
    build_dir = binding.build_dir;
    script_path = binding.script_path;
    root_reason = binding.root_reason;
    build_reason = binding.build_reason;
    script_reason = binding.script_reason;

    if (!fs::exists(script_path)) {
        std::cerr << "Error: design tool script not found at " << script_path << "\n";
        return 1;
    }

    std::cout << "Design root:  " << root << " (" << root_reason << ")\n";
    std::cout << "Build dir:    " << build_dir << " (" << build_reason << ")\n";
    std::cout << "Script:       " << script_path << " (" << script_reason << ")\n";

    if (const auto cache = pulp::cli::read_cmake_cache(build_dir);
        cache && pulp::cli::cmake_cache_flag_on(
                     pulp::cli::cmake_cache_value(*cache, "PULP_UI_FROM_VELLUM_IN_TREE")
                         .value_or(""))) {
        std::cerr << "Error: " << build_dir
                  << " takes its UI from Vellum, which cannot build the design tool. Pass "
                     "--build-dir with another directory, or iterate on a Vellum UI with: "
                     "vellum dev\n";
        return 1;
    }

    // pulp-design-tool lives under examples/, so this build needs them on.
    int rc = ensure_repo_build_configured(root, build_dir, /*examples=*/true);
    if (rc != 0) return rc;

    const auto governed_build = root / "tools" / "ci" / "governed-build.sh";
    std::string build_command = "bash " + shell_quote(governed_build) + " cmake --build " +
                                shell_quote(build_dir) + " --target pulp-design-tool";
    rc = run_with_spinner(build_command, "Building design tool");
    if (rc != 0) return rc;

    std::vector<fs::path> candidates = {
        platform_executable(build_dir / "tools" / "design" / "pulp-design"),
        platform_executable(build_dir / "examples" / "design-tool" / "pulp-design-tool"),
    };

    fs::path design_bin;
    for (const auto& candidate : candidates) {
        if (fs::exists(candidate)) {
            design_bin = candidate;
            break;
        }
    }

    if (design_bin.empty()) {
        std::cerr << "Error: pulp-design-tool not found after build in " << build_dir << "\n";
        return 1;
    }

    if (watch_mode) {
        // Watch mode: rebuild design tool on C++ changes, auto-relaunch.
        // JS hot-reload is handled by the design tool's internal HotReloader.
        WatchOptions opts;
        opts.root = root;
        opts.build_dir = build_dir;
        opts.build_args = {"--target", "pulp-design-tool"};
        opts.launch_target = design_bin.string();
        opts.launch_args = {script_path.string()};
        for (const auto& arg : pass_through) opts.launch_args.push_back(arg);
        return watch_loop(opts);
    }

    std::string cmd = shell_quote(design_bin) + " " + shell_quote(script_path);
    for (const auto& arg : pass_through) {
        cmd += " " + shell_quote(arg);
    }
    return run(cmd);
#endif
}
