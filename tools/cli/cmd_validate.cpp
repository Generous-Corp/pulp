// cmd_validate.cpp — pulp validate command

#include "cli_common.hpp"
#include "mac_runtime_validators.hpp"
#include "validator_discovery.hpp"
#include "inspector_shipping_report.hpp"

#include <fstream>
#include <iostream>
#include <sstream>

#include <pulp/runtime/system.hpp>
#include <pulp/state/store.hpp>

// 0 when the UI comes from Vellum in tree: `--screenshot` captures through
// Pulp's own view layer, which that mode does not build.
#ifndef PULP_CLI_VIEW_CAPTURE
#define PULP_CLI_VIEW_CAPTURE 1
#endif
#if PULP_CLI_VIEW_CAPTURE
#include <pulp/view/screenshot.hpp>
#include <pulp/format/editor_ui.hpp>
#endif

namespace {

#if !PULP_CLI_VIEW_CAPTURE
void print_retired_screenshot_message() {
    std::cerr << "--screenshot is retired in this SDK, which serves its UI from Vellum.\n"
                 "  Capture a Vellum UI offscreen with: vellum screenshot --bundle B "
                 "--output editor.png\n"
                 "  Capturing a built plug-in's editor is tracked in "
                 "https://github.com/Generous-Corp/vellum/issues/894\n";
}
#endif

#if PULP_CLI_VIEW_CAPTURE
const char* validate_capture_backend_name(pulp::view::ScreenshotBackend backend) {
    switch (backend) {
        case pulp::view::ScreenshotBackend::default_backend: return "default";
        case pulp::view::ScreenshotBackend::coregraphics: return "coregraphics";
        case pulp::view::ScreenshotBackend::skia: return "skia";
        case pulp::view::ScreenshotBackend::gpu: return "gpu";
        case pulp::view::ScreenshotBackend::auto_select: return "auto";
    }
    return "unknown";
}
#endif

fs::path inspector_evidence_root(fs::path artifact) {
    if (artifact.extension() == ".app")
        return artifact / "Contents/MacOS";
    if (!fs::is_directory(artifact))
        return artifact.parent_path();
    return artifact;
}

} // namespace

int cmd_validate(const std::vector<std::string>& args) {
    // Parse flags first so invalid flags fail loud before any project-root /
    // build-dir work. The shellout test must distinguish `--strict` from any
    // other unknown flag before the project-root check can bail out.
    bool run_all = false;
    bool json_output = false;
    bool screenshot = false;
    bool strict = false;   // #51: skipped-because-missing-tool ⇒ fail
    std::string report_path;
    // `--target` selects the macOS runtime validator(s) to run against
    // a passed bundle. When set, we bypass the build-dir-walking format
    // flow and run the targeted validators on the explicit bundle
    // argument(s).
    std::string target_name;
    std::vector<std::string> positional;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--all") run_all = true;
        else if (args[i] == "--json") json_output = true;
        else if (args[i] == "--screenshot") screenshot = true;
        else if (args[i] == "--strict") strict = true;
        else if (args[i] == "--report") {
            if (i + 1 >= args.size() || args[i + 1].empty()) {
                std::cerr << "pulp validate: --report requires a path\n";
                return 2;
            }
            report_path = args[++i];
        }
        else if (args[i] == "--target") {
            if (i + 1 >= args.size() || args[i + 1].empty()) {
                std::cerr << "pulp validate: --target requires a name "
                             "(standalone|auv3|macho|all)\n";
                return 2;
            }
            target_name = args[++i];
        }
        else if (args[i].size() >= 2 && args[i].substr(0, 2) == "--") {
            std::cerr << "pulp validate: unknown flag: " << args[i] << "\n";
            std::cerr << "Known flags: --all --json --screenshot --strict "
                         "--report <path> --target "
                         "<standalone|auv3|macho|all>\n";
            return 2;
        }
        else {
            // First non-flag positional is a bundle path for --target.
            positional.push_back(args[i]);
        }
    }

    // ── --target dispatch ─────────────────────────────────────────────
    //
    // When --target is set, we run the requested validator(s) on the
    // bundle path(s) supplied as positional args and exit. We do NOT
    // fall through into the normal format-walk flow because (a) the
    // bundle isn't necessarily inside `build/` and (b) the targets are
    // meant for chainer-plan operators who already know which bundle
    // they want validated.
    if (!target_name.empty()) {
        namespace mr = pulp::cli::mac_runtime;
        auto targets = mr::expand_target_name(target_name);
        if (targets.empty()) {
            std::cerr << "pulp validate: unknown --target value: "
                      << target_name
                      << " (expected standalone|auv3|macho|all)\n";
            return 2;
        }
        if (positional.empty()) {
            std::cerr << "pulp validate --target " << target_name
                      << ": requires a bundle path argument\n";
            return 2;
        }
        auto env = mr::make_default_env();
        std::vector<mr::ValidatorResult> results;
        for (const auto& bundle_str : positional) {
            fs::path bundle = bundle_str;
            for (const auto& t : targets) {
                if (t == "standalone")
                    results.push_back(mr::run_standalone_validator(bundle, env));
                else if (t == "auv3")
                    results.push_back(mr::run_auv3_validator(bundle, env));
                else if (t == "macho")
                    results.push_back(mr::run_macho_validator(bundle, env));
            }
        }
        int fail_count = 0;
        int skip_count = 0;
        for (const auto& r : results) {
            std::cout << "[" << r.target << "] "
                      << fs::path(r.bundle).filename().string()
                      << " (" << r.tool << ") "
                      << (r.status == "pass" ? "PASSED"
                          : r.status == "fail" ? "FAILED"
                          : "SKIPPED");
            if (!r.summary.empty())
                std::cout << " — " << r.summary;
            std::cout << "\n";
            if (r.status == "fail") ++fail_count;
            else if (r.status == "skip") ++skip_count;
        }
        // In the Vellum mode, --screenshot is a retired capability even when
        // a targeted validator itself passes. Count it as a failure before
        // returning so a passing target cannot hide the retired flag.
        std::string retired_screenshot_entry;
#if !PULP_CLI_VIEW_CAPTURE
        if (screenshot) {
            print_retired_screenshot_message();
            ++fail_count;
            retired_screenshot_entry =
                "    {\"type\": \"screenshot\", \"status\": \"unavailable\", "
                "\"code\": \"capability-unavailable\", "
                "\"replacement\": \"vellum screenshot --bundle B --output editor.png\", "
                "\"tracking\": \"https://github.com/Generous-Corp/vellum/issues/894\"}";
        }
#endif
        bool inspector_evidence_complete = true;
        auto inspector_report = pulp::cli::inspector_shipping::empty_report();
        if (std::find(targets.begin(), targets.end(), "standalone") !=
            targets.end()) {
            std::vector<pulp::cli::inspector_shipping::Report> artifact_reports;
            for (const auto& artifact_string : positional) {
                const fs::path artifact = artifact_string;
                fs::path executable;
                if (artifact.extension() == ".app") {
                    executable = mr::resolve_standalone_executable(artifact, env);
                } else if (fs::is_regular_file(artifact)) {
                    executable = artifact;
                } else {
                    continue;
                }
                auto artifact_report = executable.empty()
                    ? pulp::cli::inspector_shipping::Report{}
                    : pulp::cli::inspector_shipping::load_exact_artifact_report(
                          executable, inspector_evidence_root(artifact));
                if (executable.empty())
                    artifact_report.error =
                        "could not resolve standalone executable for inspector "
                        "capability scan: " + artifact.string();
                artifact_reports.push_back(std::move(artifact_report));
            }
            inspector_report = pulp::cli::inspector_shipping::combine_reports(
                std::move(artifact_reports));
        }
        inspector_evidence_complete = inspector_report.complete;
        if (!inspector_evidence_complete)
            std::cerr << "Inspector capability evidence incomplete: "
                      << inspector_report.error << "\n";
        if (json_output || !report_path.empty()) {
            std::ostringstream report;
            const bool tgt_install_ready = (fail_count == 0) &&
                !(strict && skip_count > 0) && inspector_evidence_complete;
            report << "{\n  \"version\": 1,\n  \"target\": \""
                   << target_name << "\",\n";
            report << "  \"summary\": {\"failed\": " << fail_count
                   << ", \"skipped\": " << skip_count << "},\n";
            report << "  \"install_ready\": " << (tgt_install_ready ? "true" : "false")
                   << ",\n";
            report << "  \"inspector_capability_evidence_complete\": "
                   << (inspector_evidence_complete ? "true" : "false") << ",\n";
            report << "  \"inspector_capabilities\": "
                   << inspector_report.json << ",\n";
            report << "  \"results\": [\n";
            for (size_t i = 0; i < results.size(); ++i) {
                const auto& r = results[i];
                report << "    {\"target\": \"" << r.target << "\", "
                       << "\"tool\": \"" << r.tool << "\", "
                       << "\"bundle\": \"" << r.bundle << "\", "
                       << "\"status\": \"" << r.status << "\", "
                       << "\"exit_code\": " << r.exit_code;
                if (!r.summary.empty()) {
                    // crude JSON-escape — newlines + quotes; sufficient
                    // for stdout/stderr surfaces produced by the
                    // validators we shell out to. Don't recreate a
                    // full json encoder here; the contract is "report
                    // is parseable", and the macOS validators emit
                    // plain ASCII in practice.
                    std::string esc;
                    esc.reserve(r.summary.size());
                    for (char c : r.summary) {
                        if (c == '"') esc += "\\\"";
                        else if (c == '\\') esc += "\\\\";
                        else if (c == '\n') esc += "\\n";
                        else if (c == '\r') esc += "\\r";
                        else if (c == '\t') esc += "\\t";
                        else esc += c;
                    }
                    report << ", \"summary\": \"" << esc << "\"";
                }
                report << "}";
                if (i + 1 < results.size() || !retired_screenshot_entry.empty())
                    report << ",";
                report << "\n";
            }
            if (!retired_screenshot_entry.empty())
                report << retired_screenshot_entry << "\n";
            report << "  ]\n}\n";
            if (json_output) std::cout << "\n" << report.str();
            if (!report_path.empty()) {
                std::ofstream f(report_path);
                if (f.good()) {
                    f << report.str();
                    std::cout << "Report written to " << report_path << "\n";
                } else {
                    std::cerr << "Failed to write report to "
                              << report_path << "\n";
                }
            }
        }
        const bool strict_fail_target = strict && skip_count > 0;
        return (fail_count > 0 || strict_fail_target ||
                !inspector_evidence_complete) ? 1 : 0;
    }

    auto root = resolve_active_project_root(nullptr);
    if (root.empty()) {
        std::cerr << "Error: not in a Pulp project directory\n";
        return 1;
    }

    auto build_dir = root / "build";
    if (!fs::exists(build_dir)) {
        std::cerr << "Build directory not found. Run `pulp build` first.\n";
        return 1;
    }

    // Validator-discovery preflight (#743). Catches the ripped-out-of-
    // bundle failure mode (`/usr/local/bin/pluginval` with a detached
    // signature → amfid SIGKILLs it mid-run, exit 137, zero stderr) by
    // running `spctl --assess` on each validator before we shell out.
    // Missing validators are left to the existing `--strict` advisory
    // below; only *broken* copies abort here, because broken copies
    // silently kill the run in a way the user can't diagnose without
    // already knowing about this class of failure.
    {
        namespace vd = pulp::cli::validator_discovery;
        auto env = vd::make_default_env();
        auto reports = vd::discover_validators(env);
        if (vd::has_broken_validator(reports)) {
            std::cerr << "\n" << color::red()
                      << "pulp validate: aborting — one or more validators "
                         "have a broken code signature." << color::reset()
                      << "\n"
                      << "This is almost always a copy of the validator "
                         "ripped out of its .app\nbundle; running it would "
                         "be killed by amfid (exit 137) with no useful\n"
                         "diagnostic. Details:\n\n";
            std::cerr << vd::render_report(reports, g_color_enabled);
            std::cerr << "\nRun " << color::cyan()
                      << "`pulp doctor --validators --fix`" << color::reset()
                      << " to clean up user-owned copies, or follow the\n"
                         "`fix:` line above for root-owned copies.\n";
            return 1;
        }
    }

    int total = 0, passed = 0, failed = 0, skipped = 0;
    int skipped_missing_tool = 0;  // #51: subset of `skipped` we care about

    // Missing-tool tracking (#51 / #356). A "skipped because the
    // validator isn't installed" outcome is otherwise invisible — under
    // --strict we upgrade it to a hard failure, and under default mode
    // we print a loud warning at the end listing which tools are gone
    // and how to install them.
    struct MissingTool {
        std::string tool;
        std::string format;
        std::string install_hint;
    };
    std::vector<MissingTool> missing_tools;
    auto note_missing = [&](const std::string& tool,
                            const std::string& format,
                            const std::string& hint) {
        for (const auto& m : missing_tools) {
            if (m.tool == tool) return;  // only report each tool once
        }
        missing_tools.push_back({tool, format, hint});
    };
    auto disable_plugin_editor = [](std::string cmd) {
#ifdef _WIN32
        return std::string("set \"PULP_DISABLE_PLUGIN_EDITOR=1\" && "
                           "set \"PULP_HEADLESS=1\" && "
                           "set \"PULP_AUDIO_DEVICE=null\" && "
                           "set \"PULP_TEST_MODE=1\" && ") +
               cmd;
#else
        return std::string("PULP_DISABLE_PLUGIN_EDITOR=1 "
                           "PULP_HEADLESS=1 "
                           "PULP_AUDIO_DEVICE=null "
                           "PULP_TEST_MODE=1 ") +
               cmd;
#endif
    };

    // JSON report accumulator
    std::vector<std::string> report_entries;

    auto record = [&](const std::string& tool, const std::string& plugin_path,
                      const std::string& format, const std::string& status,
                      int exit_code, const std::string& error_msg) {
        if (json_output || !report_path.empty()) {
            std::ostringstream e;
            e << "    {\"type\": \"validator\", \"status\": \"" << status << "\", "
              << "\"target\": \"" << fs::path(plugin_path).filename().string() << "\", "
              << "\"validator\": {"
              << "\"tool\": \"" << tool << "\", "
              << "\"plugin_path\": \"" << plugin_path << "\", "
              << "\"plugin_format\": \"" << format << "\", "
              << "\"exit_code\": " << exit_code;
            if (!error_msg.empty()) e << ", \"stderr\": \"" << error_msg << "\"";
            e << "}}";
            report_entries.push_back(e.str());
        }
    };

    // CLAP validation

    auto clap_dir = build_dir / "CLAP";
    if (fs::exists(clap_dir)) {
        bool has_clap_validator = !find_executable_in_path("clap-validator").empty();

        for (auto& entry : fs::directory_iterator(clap_dir)) {
            if (entry.path().extension() == ".clap") {
                auto name = entry.path().stem().string();

                if (!bundle_contains_payload(entry.path())) {
                    std::cout << "CLAP: " << name << " SKIPPED (bundle directory exists but plugin binary is missing)\n";
                    ++skipped;
                    record("clap-validator", entry.path().string(), "clap", "skip", -1,
                           "bundle directory exists but plugin binary is missing");
                    continue;
                }

                ++total;

                if (has_clap_validator) {
                    std::cout << "CLAP: validating " << name << "... ";
                    auto clap_path = entry.path().string();
                    int rc = run(disable_plugin_editor(
                        "clap-validator validate \"" + clap_path + "\" 2>/dev/null"));
                    if (rc == 0) {
                        std::cout << "PASSED\n";
                        ++passed;
                        record("clap-validator", clap_path, "clap", "pass", 0, "");
                    } else {
                        std::cout << "FAILED\n";
                        ++failed;
                        record("clap-validator", clap_path, "clap", "fail", rc, "");
                    }
                } else {
                    // Fallback: dlopen test. Still count the missing
                    // validator against the strict gate so CI knows.
                    note_missing("clap-validator", "clap",
                                 "cargo install clap-validator");
                    ++skipped_missing_tool;
                    std::cout << "CLAP: " << name << " (dlopen check only, clap-validator not installed)... ";
                    auto test_cmd = "ctest --test-dir " + build_dir.string() + " -R clap-dlopen-" + name + " --output-on-failure 2>/dev/null";
                    int rc = run(test_cmd);
                    if (rc == 0) {
                        std::cout << "PASSED\n";
                        ++passed;
                        record("clap-validator", entry.path().string(), "clap", "pass", 0, "dlopen only");
                    } else {
                        std::cout << "FAILED\n";
                        ++failed;
                        record("clap-validator", entry.path().string(), "clap", "fail", rc, "dlopen only");
                    }
                }
            }
        }
    }

    // ── VST3 validation (pluginval) ─────────────────────────────────────

    auto vst3_dir = build_dir / "VST3";
    if (fs::exists(vst3_dir)) {
        bool has_pluginval = !find_executable_in_path("pluginval").empty();

        for (auto& entry : fs::directory_iterator(vst3_dir)) {
            if (entry.path().extension() == ".vst3") {
                auto name = entry.path().stem().string();
                ++total;

                if (has_pluginval) {
                    std::cout << "VST3: validating " << name << " (pluginval)... ";
                    auto vst3_path = entry.path().string();
                    int rc = run(disable_plugin_editor(
                        "pluginval --strictness-level 5 --timeout-ms 30000 --validate \""
                        + vst3_path + "\" 2>/dev/null"));
                    if (rc == 0) {
                        std::cout << "PASSED\n";
                        ++passed;
                        record("pluginval", vst3_path, "vst3", "pass", 0, "");
                    } else {
                        std::cout << "FAILED\n";
                        ++failed;
                        record("pluginval", vst3_path, "vst3", "fail", rc, "");
                    }
                } else {
                    std::cout << "VST3: " << name << " SKIPPED (pluginval not installed)\n";
                    ++skipped;
                    ++skipped_missing_tool;
                    note_missing("pluginval", "vst3",
                                 "brew install pluginval (macOS) "
                                 "| https://github.com/Tracktion/pluginval/releases");
                    record("pluginval", entry.path().string(), "vst3", "skip", -1,
                           "pluginval not found in PATH");
                }
            }
        }
    }

    // ── vstvalidator (evaluation: run if --all and tool is available) ────

    if (run_all && fs::exists(vst3_dir)) {
        bool has_vstvalidator = !find_executable_in_path("vstvalidator").empty();

        if (has_vstvalidator) {
            for (auto& entry : fs::directory_iterator(vst3_dir)) {
                if (entry.path().extension() == ".vst3") {
                    auto name = entry.path().stem().string();

                    if (!bundle_contains_payload(entry.path())) {
                        std::cout << "VST3: " << name << " SKIPPED (bundle directory exists but plugin binary is missing)\n";
                        ++skipped;
                        record("pluginval", entry.path().string(), "vst3", "skip", -1,
                               "bundle directory exists but plugin binary is missing");
                        continue;
                    }

                    ++total;
                    std::cout << "VST3: validating " << name << " (vstvalidator)... ";
                    auto vst3_path = entry.path().string();
                    int rc = run(disable_plugin_editor(
                        "vstvalidator \"" + vst3_path + "\" 2>/dev/null"));
                    if (rc == 0) {
                        std::cout << "PASSED\n";
                        ++passed;
                        record("vstvalidator", vst3_path, "vst3", "pass", 0, "");
                    } else {
                        std::cout << "FAILED\n";
                        ++failed;
                        record("vstvalidator", vst3_path, "vst3", "fail", rc, "");
                    }
                }
            }
        } else {
            std::cout << "VST3: vstvalidator not found — skipping vstvalidator checks.\n";
            std::cout << "      vstvalidator is the Steinberg VST3 SDK validator.\n";
            std::cout << "      It is not widely distributed; build it from the VST3 SDK if needed.\n";
            std::cout << "      Go/no-go: optional — pluginval covers most VST3 validation needs.\n";
        }
    }

    // ── AU validation (macOS only) ──────────────────────────────────────

#ifdef __APPLE__
    auto au_dir = build_dir / "AU";
    if (fs::exists(au_dir)) {
        for (auto& entry : fs::directory_iterator(au_dir)) {
            if (entry.path().extension() == ".component") {
                auto name = entry.path().stem().string();

                if (!bundle_contains_payload(entry.path())) {
                    std::cout << "AU: " << name << " SKIPPED (bundle directory exists but plugin binary is missing)\n";
                    ++skipped;
                    record("auval", entry.path().string(), "au", "skip", -1,
                           "bundle directory exists but plugin binary is missing");
                    continue;
                }

                ++total;
                std::cout << "AU: " << name << " (auval check)... ";

                if (!find_executable_in_path("auval").empty()) {
                    auto test_cmd = disable_plugin_editor(
                        "ctest --test-dir " + build_dir.string() + " -R auval-" + name
                        + " --output-on-failure 2>/dev/null");
                    int rc = run(test_cmd);
                    if (rc == 0) {
                        std::cout << "PASSED\n";
                        ++passed;
                        record("auval", entry.path().string(), "au", "pass", 0, "");
                    } else {
                        std::cout << "FAILED\n";
                        ++failed;
                        record("auval", entry.path().string(), "au", "fail", rc, "");
                    }
                } else {
                    std::cout << "SKIPPED (auval not found)\n";
                    ++skipped;
                    ++skipped_missing_tool;
                    note_missing("auval", "au",
                                 "ships with Xcode Command Line Tools "
                                 "(`xcode-select --install`)");
                    record("auval", entry.path().string(), "au", "skip", -1,
                           "auval not found");
                }
            }
        }
    }
#endif

#if defined(__APPLE__) || defined(_WIN32)
    // ── AAX validation (optional validator) ─────────────────────────────

    auto aax_dir = build_dir / "AAX";
    if (fs::exists(aax_dir)) {
        auto validator_root = find_aax_validator_root();
        bool has_aax_validator = !validator_root.empty();
        bool printed_guidance = false;

        for (auto& entry : fs::directory_iterator(aax_dir)) {
            if (entry.path().extension() != ".aaxplugin") continue;

            auto name = entry.path().stem().string();

            if (!bundle_contains_payload(entry.path())) {
                std::cout << "AAX: " << name << " SKIPPED (bundle directory exists but plugin binary is missing)\n";
                ++skipped;
                record("aax-validator", entry.path().string(), "aax", "skip", -1,
                       "bundle directory exists but plugin binary is missing");
                continue;
            }

            ++total;

            if (!has_aax_validator) {
                std::cout << "AAX: " << name << " SKIPPED (AAX validator not installed)\n";
                ++skipped;
                ++skipped_missing_tool;
                note_missing("aax-validator", "aax",
                             "ships with the Avid AAX SDK — see "
                             "`.agents/skills/aax/SKILL.md`");
                record("aax-validator", entry.path().string(), "aax", "skip", -1,
                       "AAX validator not found");
                if (!printed_guidance) {
                    print_aax_setup_guidance(false, true);
                    printed_guidance = true;
                }
                continue;
            }

            std::cout << "AAX: validating " << name
                      << (run_all ? " (aaxval full)... " : " (aaxval describe)... ");
            const auto validator_result = run_aax_validator(validator_root, entry.path(), run_all);
            auto summary = truncate_message(validator_result.summary, 400);

            if (validator_result.passed) {
                std::cout << "PASSED\n";
                ++passed;
                record("aax-validator", entry.path().string(), "aax", "pass", 0, "");
            } else {
                std::cout << "FAILED (" << summary << ")\n";
                ++failed;
                record("aax-validator", entry.path().string(), "aax", "fail", 1, summary);
            }
        }
    }
#endif

    // Retired before the report is written, so the report's failed count and
    // install_ready agree with the exit status.
#if !PULP_CLI_VIEW_CAPTURE
    if (screenshot) {
        print_retired_screenshot_message();
        ++total;
        ++failed;
        if (json_output || !report_path.empty())
            report_entries.push_back(
                "    {\"type\": \"screenshot\", \"status\": \"unavailable\", "
                "\"code\": \"capability-unavailable\", "
                "\"replacement\": \"vellum screenshot --bundle B --output editor.png\", "
                "\"tracking\": \"https://github.com/Generous-Corp/vellum/issues/894\"}");
    }
#endif

    // ── Summary ─────────────────────────────────────────────────────────

    std::cout << "\nValidation Summary: " << total << " total, "
              << passed << " passed, " << failed << " failed, "
              << skipped << " skipped\n";

    // ── Missing-validator advisory (#51 / #356) ────────────────────────
    //
    // Without this, a green `pulp validate` on a machine that lacks
    // pluginval/clap-validator/auval looks identical to one that ran
    // every validator and all passed. Print a loud warning listing
    // which tools are absent. Under --strict, turn the warning into
    // a hard failure so CI can actually gate on it.
    if (!missing_tools.empty()) {
        std::cerr << "\n";
        std::cerr << (strict ? "ERROR" : "WARNING")
                  << ": " << missing_tools.size()
                  << " validator(s) not installed — coverage is incomplete.\n";
        for (const auto& m : missing_tools) {
            std::cerr << "  - " << m.tool << " (" << m.format << "): "
                      << m.install_hint << "\n";
        }
        std::cerr << "\n";
        std::cerr << "Skipped-because-missing-tool count: "
                  << skipped_missing_tool << "\n";
        if (!strict) {
            std::cerr << "Re-run with --strict to treat missing validators "
                         "as failures (e.g. in CI).\n";
        }
    }

    const bool strict_fail = strict && skipped_missing_tool > 0;
    const auto inspector_report =
        pulp::cli::inspector_shipping::load_artifact_report(build_dir);
    const bool inspector_evidence_complete = inspector_report.complete;
    if (!inspector_evidence_complete)
        std::cerr << "Inspector capability evidence incomplete: "
                  << inspector_report.error << "\n";

    // JSON report output

    if (json_output || !report_path.empty()) {
        auto git_ref = exec_output("git -C \"" + root.string() + "\" rev-parse --short HEAD 2>/dev/null");

        auto now = std::time(nullptr);
        char ts[64];
        auto utc = pulp::runtime::gmtime_utc(now);
        std::strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &utc);

        std::ostringstream report;
        report << "{\n";
        report << "  \"version\": 1,\n";
        report << "  \"timestamp\": \"" << ts << "\",\n";
        if (!git_ref.empty())
            report << "  \"git_ref\": \"" << git_ref << "\",\n";
        // Aggregate evidence + install/package readiness: a bundle is install-safe
        // only when nothing failed (and, under --strict, nothing was skipped),
        // matching `pulp build --install`'s "validation is the gate" policy.
        const bool install_ready = (failed == 0) && !(strict && skipped > 0) &&
            inspector_evidence_complete;
        report << "  \"summary\": {\"total\": " << total
               << ", \"passed\": " << passed
               << ", \"failed\": " << failed
               << ", \"skipped\": " << skipped
               << ", \"skipped_missing_tool\": " << skipped_missing_tool << "},\n";
        report << "  \"install_ready\": " << (install_ready ? "true" : "false") << ",\n";
        report << "  \"inspector_capability_evidence_complete\": "
               << (inspector_evidence_complete ? "true" : "false") << ",\n";
        report << "  \"inspector_capabilities\": " << inspector_report.json << ",\n";
        report << "  \"reports\": [\n";
        for (size_t i = 0; i < report_entries.size(); ++i) {
            report << report_entries[i];
            if (i + 1 < report_entries.size()) report << ",";
            report << "\n";
        }
        report << "  ]\n";
        report << "}\n";

        if (json_output) {
            std::cout << "\n" << report.str();
        }
        if (!report_path.empty()) {
            std::ofstream f(report_path);
            if (f.good()) {
                f << report.str();
                std::cout << "Report written to " << report_path << "\n";
            } else {
                std::cerr << "Failed to write report to " << report_path << "\n";
            }
        }
    }

    // ── Screenshot capture (--screenshot) ───────────────────────────────────
#if PULP_CLI_VIEW_CAPTURE
    if (screenshot) {
        auto screenshots_dir = root / "artifacts" / "screenshots";
        fs::create_directories(screenshots_dir);
        int captured = 0;

        for (auto dir_name : {"VST3", "CLAP", "AU"}) {
            auto dir = build_dir / dir_name;
            if (!fs::exists(dir)) continue;

            for (auto& entry : fs::directory_iterator(dir)) {
                auto ext = entry.path().extension().string();
                if (ext != ".vst3" && ext != ".clap" && ext != ".component") continue;

                auto name = entry.path().stem().string();
                auto png_name = name + "-" + dir_name + ".png";
                auto png_path = screenshots_dir / png_name;

                pulp::state::StateStore store;
                auto editor_ui = pulp::format::build_editor_ui(store, false);

                if (!editor_ui.root) {
                    std::cout << "  Screenshot: " << name << " (" << dir_name << ") — no editor, skipping\n";
                    continue;
                }

                uint32_t w = 400, h = 300;
                auto capture = pulp::view::capture_view(*editor_ui.root, w, h);
                if (capture.ok) {
                    std::ofstream png_out(png_path.string(), std::ios::binary);
                    png_out.write(reinterpret_cast<const char*>(capture.png.data()),
                                  static_cast<std::streamsize>(capture.png.size()));
                    if (png_out.good()) {
                        std::cout << "  Screenshot: " << png_path.filename().string()
                                  << " (capture_view/"
                                  << validate_capture_backend_name(capture.used) << ")\n";
                        ++captured;
                    } else {
                        std::cerr << "  Screenshot FAILED: " << name << " (" << dir_name
                                  << ") — could not write " << png_path.string() << "\n";
                    }
                } else {
                    std::cerr << "  Screenshot FAILED: " << name << " (" << dir_name << ")";
                    if (!capture.reason.empty()) {
                        std::cerr << " — " << capture.reason;
                    }
                    std::cerr << "\n";
                    if (!capture.png.empty()) {
                        std::ofstream png_out(png_path.string(), std::ios::binary);
                        png_out.write(reinterpret_cast<const char*>(capture.png.data()),
                                      static_cast<std::streamsize>(capture.png.size()));
                        if (png_out.good()) {
                            std::cerr << "  Debug capture saved to "
                                      << png_path.filename().string() << "\n";
                        }
                    }
                }
            }
        }

        if (captured > 0)
            std::cout << captured << " screenshot(s) saved to " << screenshots_dir.string() << "\n";
        else
            std::cout << "No plugin screenshots captured.\n";
    }
#endif

    return (failed > 0 || strict_fail || !inspector_evidence_complete) ? 1 : 0;
}
