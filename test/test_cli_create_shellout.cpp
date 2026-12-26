#include <catch2/catch_test_macros.hpp>
#include <pulp/platform/child_process.hpp>

#include "support/unique_temp_dir.hpp"
#include "test_cli_shellout_util.hpp"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <algorithm>
#include <regex>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>
#include <fstream>
#include <initializer_list>

namespace fs = std::filesystem;

namespace {

class ScopedEnvVar {
public:
    ScopedEnvVar(const char* name, const char* value) : name_(name) {
        if (const char* old = std::getenv(name)) {
            had_old_ = true;
            old_value_ = old;
        }
        // A null value removes the variable for the scope.
#if defined(_WIN32)
        _putenv_s(name_.c_str(), value ? value : "");
#else
        if (value) {
            setenv(name_.c_str(), value, 1);
        } else {
            unsetenv(name_.c_str());
        }
#endif
    }

    ~ScopedEnvVar() {
#if defined(_WIN32)
        _putenv_s(name_.c_str(), had_old_ ? old_value_.c_str() : "");
#else
        if (had_old_) {
            setenv(name_.c_str(), old_value_.c_str(), 1);
        } else {
            unsetenv(name_.c_str());
        }
#endif
    }

private:
    std::string name_;
    bool had_old_ = false;
    std::string old_value_;
};

struct TempDir {
    fs::path path;

    explicit TempDir(const std::string& prefix) {
        path = pulp::test::make_unique_temp_dir(prefix);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

fs::path source_root() {
    return fs::path(PULP_SOURCE_DIR);
}

std::string native_path_string(fs::path path) {
#if defined(_WIN32)
    path.make_preferred();
#endif
    return path.string();
}

std::string read_file(const fs::path& path) {
    std::ifstream f(path);
    std::ostringstream out;
    out << f.rdbuf();
    return out.str();
}

std::string git_query(const fs::path& directory, std::initializer_list<std::string> args) {
    std::vector<std::string> command{"-C", native_path_string(directory)};
    command.insert(command.end(), args.begin(), args.end());
    pulp::platform::ProcessOptions options;
    options.timeout_ms = 30000;
    const auto result = pulp::platform::ChildProcess::run("git", command, options);
    return result.exit_code == 0 ? result.stdout_output : std::string{};
}

void write_file(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream f(path);
    f << text;
}

std::vector<fs::path> pulp_binary_candidates() {
    std::vector<fs::path> candidates;
    if (const char* env = std::getenv("PULP_CLI_PATH"); env && *env) {
        candidates.emplace_back(env);
    }
#if defined(PULP_CLI_BINARY)
    candidates.emplace_back(PULP_CLI_BINARY);
#endif
    auto build_dir = fs::path(PULP_BUILD_DIR);
    candidates.emplace_back(build_dir / "pulp");
    auto cli_dir = build_dir / "tools" / "cli";
#if defined(_WIN32)
    candidates.emplace_back(build_dir / "Release" / "pulp.exe");
    candidates.emplace_back(build_dir / "RelWithDebInfo" / "pulp.exe");
    candidates.emplace_back(build_dir / "Debug" / "pulp.exe");
    candidates.emplace_back(build_dir / "MinSizeRel" / "pulp.exe");
    candidates.emplace_back(cli_dir / "Release" / "pulp.exe");
    candidates.emplace_back(cli_dir / "RelWithDebInfo" / "pulp.exe");
    candidates.emplace_back(cli_dir / "Debug" / "pulp.exe");
    candidates.emplace_back(cli_dir / "MinSizeRel" / "pulp.exe");
    candidates.emplace_back(cli_dir / "pulp.exe");
    candidates.emplace_back(cli_dir / "pulp-cpp.exe");
#else
    candidates.emplace_back(cli_dir / "pulp");
    candidates.emplace_back(cli_dir / "pulp-cpp");
#endif
    return candidates;
}

fs::path pulp_binary() {
    for (const auto& candidate : pulp_binary_candidates()) {
        std::error_code ec;
        if (fs::exists(candidate, ec) && fs::is_regular_file(candidate, ec)) {
            return candidate;
        }
    }
    auto candidates = pulp_binary_candidates();
    return candidates.empty() ? fs::path{} : candidates.front();
}

bool pulp_binary_exists() {
    auto binary = pulp_binary();
    std::error_code ec;
    return fs::exists(binary, ec) && fs::is_regular_file(binary, ec);
}

std::string pulp_binary_diagnostics(const fs::path& selected) {
    std::ostringstream out;
    out << "selected pulp binary: " << native_path_string(selected) << "\n";
    for (const auto& candidate : pulp_binary_candidates()) {
        std::error_code ec;
        out << "candidate: " << native_path_string(candidate)
            << " exists=" << fs::exists(candidate, ec)
            << " regular=" << fs::is_regular_file(candidate, ec) << "\n";
    }
    return out.str();
}

pulp::platform::ProcessResult run_create(const std::vector<std::string>& args,
                                         const fs::path& working_dir, bool skip_bootstrap = true,
                                         const fs::path& binary = pulp_binary()) {
    pulp::platform::ProcessOptions options;
    options.working_directory = native_path_string(working_dir);
    // Generous budget, not a latency assertion. `pulp create` runs in ~1-2 s,
    // but the local-template-kit path shells `pulp` → `pulp-cpp` (two cold
    // binary loads + dylib resolution + file I/O) for byte-for-byte parity.
    // On a freshly-cloned ephemeral CI VM with a cold page cache that double
    // cold-start intermittently blew past a 10 s budget — the create itself
    // succeeded, but `ChildProcess::run` killed it and `timed_out` tripped
    // (only the delegating kit cases, never the single-process reject cases).
    // The shared hang guard tolerates the cold-VM start; see
    // test_cli_shellout_util.hpp for why it is fixed and generous.
    options.timeout_ms = pulp_test_cli::shellout_timeout_ms();

    ScopedEnvVar disable_update("PULP_UPDATE_CHECK_DISABLED", "1");
    // A checkout without external/vst3sdk would otherwise run
    // `./setup.sh --deps-only` from inside `pulp create`, which reads and writes
    // the tree well beyond the fixtures these cases declare. None of them
    // depends on the SDK formats being available.
    ScopedEnvVar no_bootstrap("PULP_SKIP_DEPENDENCY_BOOTSTRAP", skip_bootstrap ? "1" : "0");
    auto result =
        pulp::platform::ChildProcess::run(native_path_string(binary), args, options);
    if (result.exit_code == -1 && result.stderr_output.empty()) {
        result.stderr_output = "failed to start pulp create shell-out\n" +
                               pulp_binary_diagnostics(binary);
    }
    return result;
}

}  // namespace

#ifdef PULP_CLI_BINARY
TEST_CASE("pulp-cpp create rejects invalid flag syntax with a stderr hint",
          "[cli][create][shellout][create-hardening]") {
    TempDir tmp("pulp-create-invalid-flag");
    for (const std::string flag : {"--manufactuer", "--manufacturer=Acme"}) {
        CAPTURE(flag);
        const auto out_dir = tmp.path / "FlagCheck";
        const auto r = run_create({"create", "Flag Check", flag, "--ci", "--no-build", "--output",
                                   native_path_string(out_dir)},
                                  source_root(), true, PULP_CLI_BINARY);
        INFO(r.stderr_output);
        REQUIRE_FALSE(r.timed_out);
        CHECK(r.exit_code == 2);
        CHECK(r.stderr_output.find("unknown flag: " + flag) != std::string::npos);
        CHECK(r.stderr_output.find("did you mean") != std::string::npos);
        CHECK_FALSE(fs::exists(out_dir));
    }
}

TEST_CASE("pulp-cpp create writes manufacturer identity and scaffold provenance",
          "[cli][create][shellout][create-hardening]") {
    TempDir tmp("pulp-create-identity");
    ScopedEnvVar pulp_home("PULP_HOME", native_path_string(tmp.path / "pulp-home").c_str());
    ScopedEnvVar build_sha("PULP_BUILD_INFO_GIT_SHA", "abcd1234");
    struct Case {
        std::string name;
        std::string manufacturer;
        std::string bundle_id;
        std::string code;
    };
    for (const Case& c : {
             Case{"Echo Gain", "Acme", "com.acme.echo_gain", "Acme"},
             Case{"Echo Gain", "CHANGE-ME", "com.change_me.echo_gain", "CHAN"},
             Case{"Echo Gain", "", "com.example.echo_gain", "Echo"},
             Case{"Tape Delay", "", "com.example.tape_delay", "Tape"},
         }) {
        CAPTURE(c.name, c.manufacturer);
        const auto out_dir = tmp.path / c.bundle_id;
        std::vector<std::string> args = {"create",     c.name,     "--ci",
                                         "--no-build", "--output", native_path_string(out_dir)};
        if (!c.manufacturer.empty())
            args.insert(args.end(), {"--manufacturer", c.manufacturer});
        const auto r = run_create(args, source_root(), true, PULP_CLI_BINARY);
        INFO(r.stdout_output << r.stderr_output);
        REQUIRE_FALSE(r.timed_out);
        REQUIRE(r.exit_code == 0);
        const auto cmake = read_file(out_dir / "CMakeLists.txt");
        CHECK(cmake.find("BUNDLE_ID       \"" + c.bundle_id + "\"") != std::string::npos);
        CHECK(cmake.find("MANUFACTURER_CODE \"" + c.code + "\"") != std::string::npos);
        const auto display = c.manufacturer.empty() ? "CHANGE-ME" : c.manufacturer;
        CHECK(cmake.find("MANUFACTURER    \"" + display + "\"") != std::string::npos);
        const auto output = r.stdout_output + r.stderr_output;
        CHECK((output.find("Set --manufacturer before shipping") != std::string::npos) ==
              c.manufacturer.empty());
        const auto toml = read_file(out_dir / "pulp.toml");
        CHECK(toml.find("generated_by = \"pulp " PULP_EXPECTED_SDK_VERSION " (abcd1234)\"\n") !=
              std::string::npos);
    }
}

TEST_CASE("pulp-cpp create emits AAX codes only for AAX formats",
          "[cli][create][shellout][create-hardening]") {
    TempDir tmp("pulp-create-aax-codes");
    ScopedEnvVar pulp_home("PULP_HOME", native_path_string(tmp.path / "pulp-home").c_str());
    const auto sdk = tmp.path / "aax";
    write_file(sdk / "Interfaces" / "AAX.h", "");
    write_file(sdk / "Interfaces" / "AAX_Exports.cpp", "");
    ScopedEnvVar aax_sdk("PULP_AAX_SDK_DIR", native_path_string(sdk).c_str());
    for (const auto& [type, ui] :
         {std::pair{"bare", "none"}, std::pair{"effect", "none"}, std::pair{"effect", "vellum"}}) {
        CAPTURE(type, ui);
        const auto out_dir = tmp.path / (std::string(type) + "-" + ui);
        const auto r =
            run_create({"create", "Echo Gain", "--type", type, "--template", "effect", "--ui", ui,
                        "--ci", "--no-build", "--output", native_path_string(out_dir)},
                       source_root(), true, PULP_CLI_BINARY);
        INFO(r.stdout_output << r.stderr_output);
        REQUIRE_FALSE(r.timed_out);
        REQUIRE(r.exit_code == 0);
        const auto cmake = read_file(out_dir / "CMakeLists.txt");
        std::smatch formats;
        REQUIRE(std::regex_search(cmake, formats, std::regex(R"(FORMATS +([^\r\n]+))")));
#if defined(__APPLE__) || defined(_WIN32)
        const bool has_aax = std::string_view(type) == "effect";
#else
        const bool has_aax = false;
#endif
        CHECK(std::regex_search(formats.str(1), std::regex(R"(\bAAX\b)")) == has_aax);
        CHECK(cmake.find(has_aax ? "AAX_PRODUCT_CODE \"EchP\"" : "AAX_PRODUCT_CODE \"\"") !=
              std::string::npos);
        CHECK(cmake.find(has_aax ? "AAX_NATIVE_CODE \"Echo\"" : "AAX_NATIVE_CODE \"\"") !=
              std::string::npos);
        const auto entry_path = out_dir / "src" / "entry" / "aax_entry.cpp";
        CHECK(fs::exists(entry_path) == has_aax);
        if (has_aax) {
            const auto entry = read_file(entry_path);
            CHECK(entry.find("PULP_AAX_PLUGIN(") != std::string::npos);
            const auto custom_editor =
                entry.find("#if defined(__APPLE__)\nPULP_AAX_PLUGIN_WITH_GUI(");
            CHECK((custom_editor != std::string::npos) == (std::string_view(ui) == "vellum"));
            const auto processor = read_file(out_dir / "src" / "echo_gain.hpp");
            const auto stereo = processor.find(".inputs = {2}, .outputs = {2}");
            const auto mono = processor.find(".inputs = {1}, .outputs = {1}");
            CHECK(stereo < mono);
            CHECK(mono != std::string::npos);
        }
    }
}
#endif

TEST_CASE("pulp create without a name fails before project resolution",
          "[cli][create][shellout][issue-643]") {
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }

    auto r = run_create({"create", "--ci"}, source_root());

    INFO(r.stderr_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE((r.exit_code == 1 || r.exit_code == 2));
    REQUIRE(r.stderr_output.find("Usage: pulp create <name>") != std::string::npos);
}

TEST_CASE("pulp create rejects standalone output paths inside the checkout",
          "[cli][create][shellout][issue-643]") {
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }

    auto out_dir = source_root() / "build" / "pulp-create-standalone-policy-reject";
    std::error_code ec;
    fs::remove_all(out_dir, ec);

    auto r = run_create({"create", "Inside Repo",
                         "--output", out_dir.string(),
                         "--no-build", "--ci"},
                        source_root());

    const bool created = fs::exists(out_dir);
    fs::remove_all(out_dir, ec);

    INFO(r.stderr_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE((r.exit_code == 1 || r.exit_code == 2));
    REQUIRE_FALSE(created);
    REQUIRE(r.stderr_output.find("standalone product projects must live outside the Pulp repo")
            != std::string::npos);
    REQUIRE(r.stderr_output.find("Use --in-tree to scaffold under examples/")
            != std::string::npos);
}

TEST_CASE("pulp create initializes the requested Git object format",
          "[cli][create][shellout][git-object-format]") {
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }
    TempDir tmp("pulp-create-git-format");
    ScopedEnvVar pulp_home("PULP_HOME", native_path_string(tmp.path / "pulp-home").c_str());

    for (const auto& format : {std::string("sha256"), std::string("sha1")}) {
        const auto out_dir = tmp.path / format;
        std::vector<std::string> args{"create",     "Git " + format,
                                      "--output",   native_path_string(out_dir),
                                      "--no-build", "--ci"};
        if (format == "sha1")
            args.insert(args.end(), {"--object-format", format});
        const auto r = run_create(args, source_root());
        INFO(format << "\n" << r.stdout_output << r.stderr_output);
        REQUIRE_FALSE(r.timed_out);
        REQUIRE(r.exit_code == 0);
        CHECK(git_query(out_dir, {"rev-parse", "--show-object-format"}) == format + "\n");
        const auto head = git_query(out_dir, {"rev-parse", "HEAD"});
        REQUIRE(head.size() == (format == "sha256" ? 65u : 41u));
        CHECK(std::all_of(head.begin(), head.end() - 1,
                          [](unsigned char c) { return std::isxdigit(c) != 0; }));
    }
}

TEST_CASE("pulp create's initial commit ignores the user's signing and hook configuration",
          "[cli][create][shellout][git-object-format]") {
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }
    TempDir tmp("pulp-create-hostile-git-config");
    ScopedEnvVar pulp_home("PULP_HOME", native_path_string(tmp.path / "pulp-home").c_str());
    const auto hooks = tmp.path / "hooks";
    fs::create_directories(hooks);
    for (const char* hook : {"pre-commit", "commit-msg", "post-commit"}) {
        std::ofstream script(hooks / hook);
        script << "#!/bin/sh\nexit 1\n";
    }
    for (const char* hook : {"pre-commit", "commit-msg", "post-commit"})
        fs::permissions(hooks / hook, fs::perms::owner_all, fs::perm_options::add);
    const auto global_config = tmp.path / "gitconfig";
    {
        std::ofstream config(global_config);
        config << "[commit]\n\tgpgsign = true\n[gpg]\n\tprogram = false\n"
               << "[core]\n\thooksPath = " << hooks.generic_string() << "\n"
               << "[init]\n\ttemplateDir = " << (tmp.path / "no-templates").generic_string()
               << "\n";
    }
    ScopedEnvVar git_global("GIT_CONFIG_GLOBAL", native_path_string(global_config).c_str());
    const auto out_dir = tmp.path / "hostile";
    const auto r = run_create(
        {"create", "Hostile Git", "--output", native_path_string(out_dir), "--no-build", "--ci"},
        source_root());
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    CHECK(fs::exists(out_dir / ".git"));
    CHECK_FALSE(git_query(out_dir, {"rev-parse", "HEAD"}).empty());
}

TEST_CASE("pulp create Git opt-outs and in-tree examples do not initialize repositories",
          "[cli][create][shellout][git-object-format]") {
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }
    TempDir tmp("pulp-create-no-git");
    ScopedEnvVar pulp_home("PULP_HOME", native_path_string(tmp.path / "pulp-home").c_str());
    const auto standalone = tmp.path / "no-git";
    auto r = run_create({"create", "No Git", "--output", native_path_string(standalone),
                         "--no-build", "--ci", "--no-git"},
                        source_root());
    REQUIRE(r.exit_code == 0);
    CHECK_FALSE(fs::exists(standalone / ".git"));

    // The in-tree half runs against a stand-in checkout: in this one it would
    // edit examples/CMakeLists.txt and walk the whole tree, which no test can
    // declare as an input. `pulp create` takes a directory holding
    // CMakeLists.txt and core/ as the root, and the doctor's "Build configured"
    // gate looks for build/CMakeCache.txt.
    const auto checkout = tmp.path / "checkout";
    write_file(checkout / "CMakeLists.txt", "# stand-in checkout\n");
    write_file(checkout / "build" / "CMakeCache.txt", "");
    write_file(checkout / "examples" / "CMakeLists.txt", "");
    fs::create_directories(checkout / "core");
    fs::create_directories(checkout / "external" / "vst3sdk" / "pluginterfaces");
    fs::create_directories(checkout / "external" / "AudioUnitSDK" / "include");
    // The doctor's "WidgetBridge generated API" gate reads these.
    for (const char* rel : {"tools/scripts/generate_widget_bridge_api.py",
                            "core/view/src/widget_bridge_api_manifest.tsv",
                            "core/runtime/include/pulp/runtime/reload_autocaps.hpp",
                            "core/runtime/include/pulp/runtime/reload_capabilities.hpp",
                            "packages/pulp-react/src/bridge-globals.generated.d.ts",
                            "packages/pulp-react/src/bridge-mock-functions.generated.ts",
                            "packages/pulp-react/src/bridge-mock-safe-functions.generated.ts",
                            "docs/reference/js-bridge.md"}) {
        fs::create_directories((checkout / rel).parent_path());
        fs::copy_file(source_root() / rel, checkout / rel);
    }
    fs::create_directories(checkout / "tools" / "templates");
    for (const char* kit : {"agent-toolkit", "effect", "gain", "instrument", "standalone"}) {
        fs::copy(source_root() / "tools" / "templates" / kit,
                 checkout / "tools" / "templates" / kit, fs::copy_options::recursive);
    }
    const auto in_tree = checkout / "examples" / "GitFlagProbe";
    r = run_create({"create", "Git Flag Probe", "--in-tree", "--output",
                    native_path_string(in_tree), "--no-build", "--ci", "--git"},
                   checkout);
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE(r.exit_code == 0);
    CHECK_FALSE(fs::exists(in_tree / ".git"));
    // Proof that the stand-in was the root the command worked in.
    CHECK(read_file(checkout / "examples" / "CMakeLists.txt").find("add_subdirectory(") !=
          std::string::npos);
}

TEST_CASE("pulp create skips Git setup inside an existing work tree",
          "[cli][create][shellout][git-object-format]") {
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }
    TempDir tmp("pulp-create-existing-worktree");
    ScopedEnvVar pulp_home("PULP_HOME", native_path_string(tmp.path / "pulp-home").c_str());
    const auto parent = tmp.path / "parent-repo";
    fs::create_directories(parent);
    REQUIRE(pulp::platform::ChildProcess::run("git",
                                              {"-C", native_path_string(parent), "init", "-q"}, {})
                .exit_code == 0);
    const auto out_dir = parent / "child";
    const auto r = run_create({"create", "Existing Worktree", "--output",
                               native_path_string(out_dir), "--no-build", "--ci"},
                              source_root());
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE(r.exit_code == 0);
    CHECK_FALSE(fs::exists(out_dir / ".git"));
    CHECK((r.stdout_output + r.stderr_output).find("already inside an existing Git work tree") !=
          std::string::npos);
}

TEST_CASE("pulp create puts the processor body in its own source listed under SOURCES",
          "[cli][create][shellout][template-split]") {
    // process() lives in <name>.cpp and pulp_add_plugin(SOURCES) compiles it
    // once for every format, so a DSP edit recompiles one file instead of
    // every format entry that includes the header.
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }
    for (const std::string type : {"effect", "instrument"}) {
        TempDir tmp("pulp-create-split-" + type);
        ScopedEnvVar pulp_home("PULP_HOME", native_path_string(tmp.path / "pulp-home").c_str());
        const auto out_dir = tmp.path / "Split Gain";
        auto r = run_create({"create", "Split Gain", "--type", type, "--output",
                             native_path_string(out_dir), "--no-build", "--ci"},
                            source_root());
        INFO(type << "\n" << r.stdout_output << r.stderr_output);
        REQUIRE_FALSE(r.timed_out);
        REQUIRE(r.exit_code == 0);
        const auto header = read_file(out_dir / "src" / "split_gain.hpp");
        const auto source = read_file(out_dir / "src" / "split_gain.cpp");
        const auto cmake = read_file(out_dir / "CMakeLists.txt");
        // The header declares process(); the source defines it, once.
        CHECK(header.find(") override;") != std::string::npos);
        CHECK(header.find("::process(") == std::string::npos);
        CHECK(source.find("#include \"split_gain.hpp\"") != std::string::npos);
        CHECK(source.find("::process(") != std::string::npos);
        CHECK(source.find("{{") == std::string::npos);
        CHECK(cmake.find("SOURCES         src/split_gain.cpp") != std::string::npos);
        CHECK(cmake.find("SplitGain_Core") != std::string::npos);
        CHECK(fs::exists(out_dir / "src" / "split_gain.hpp"));
        CHECK(fs::exists(out_dir / "src" / "entry" / "clap_entry.cpp"));
        CHECK(fs::exists(out_dir / "tests" / "test_split_gain.cpp"));
        CHECK(fs::exists(out_dir / ".github" / "workflows" / "ci.yml"));
        const auto toml = read_file(out_dir / "pulp.toml");
        CHECK(toml.find("sdk_path") == std::string::npos);
        CHECK(toml.find("sdk_checkout") == std::string::npos);
    }
}

TEST_CASE("pulp create --in-tree rejects output paths outside examples",
          "[cli][create][shellout][issue-643]") {
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }

    TempDir tmp("pulp-create-in-tree-policy");
    auto out_dir = tmp.path / "OutsideExamples";

    auto r = run_create({"create", "Outside Examples",
                         "--in-tree",
                         "--output", out_dir.string(),
                         "--no-build", "--ci"},
                        source_root());

    INFO(r.stderr_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE((r.exit_code == 1 || r.exit_code == 2));
    REQUIRE_FALSE(fs::exists(out_dir));
    REQUIRE(r.stderr_output.find("--in-tree projects must live under")
            != std::string::npos);
    REQUIRE(r.stderr_output.find(native_path_string(source_root() / "examples"))
            != std::string::npos);
}

TEST_CASE("pulp create is not gated by release-publishing credentials",
          "[cli][create][shellout][doctor-scope]") {
    // `pulp create` used to run the full doctor gate, which includes the
    // RELEASE_BOT_TOKEN secret check. On any machine without that credential —
    // every contributor's, since a repo secret is not theirs to set, and every
    // fleet host that is not the release host — scaffolding a project failed
    // with `Environment issues found. Run \`pulp doctor --fix\` first.` and a
    // walkthrough for minting a PAT.
    //
    // That also quietly broke the sibling test in this file, whose purpose is a
    // SECURITY property (a local kit is consumed without executing packaged
    // code). It reddened for a reason that had nothing to do with sandboxing,
    // and a security assertion that fails environmentally gets dismissed as
    // noise. So this asserts the scoping directly rather than leaving it
    // implied by that test's exit code.
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }

    TempDir tmp("pulp-create-doctor-scope");
    ScopedEnvVar pulp_home("PULP_HOME", native_path_string(tmp.path / "pulp-home").c_str());

    // Stub `gh` so the secret check deterministically reports MISSING. Without
    // this the test is vacuous on any machine that HAS the credential
    // configured — it would pass whether or not the scoping fix is present,
    // which is precisely the machine a maintainer runs it on. The stub answers
    // `repo view` (the guard that decides whether the check runs at all) and
    // returns a well-formed secrets payload with the token absent, which is the
    // shape the real check saw when this regression was found.
#ifndef _WIN32
    const auto stub_dir = tmp.path / "ghstub";
    fs::create_directories(stub_dir);
    {
        std::ofstream gh(stub_dir / "gh");
        gh << "#!/bin/sh\n"
              "case \"$*\" in\n"
              "  *\"repo view\"*) echo \"Generous-Corp/pulp\" ;;\n"
              "  *actions/secrets*) echo '{\"total_count\":0,\"secrets\":[]}' ;;\n"
              "  *) exit 1 ;;\n"
              "esac\n";
    }
    fs::permissions(stub_dir / "gh",
                    fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec,
                    fs::perm_options::replace);
    const std::string patched_path =
        native_path_string(stub_dir) + ":" + (std::getenv("PATH") ? std::getenv("PATH") : "");
    ScopedEnvVar path_with_stub("PATH", patched_path.c_str());
#endif

    const auto out_dir = tmp.path / "GeneratedWithoutReleaseSecret";
    const auto kit_dir = source_root() / "fixtures" / "packages" / "simple-plugin-template";

    auto r = run_create({"create", "Scope Gain",
                         "--template", native_path_string(kit_dir),
                         "--output", native_path_string(out_dir),
                         "--no-build", "--ci"},
                        source_root());

    INFO(r.stderr_output);
    INFO(r.stdout_output);
    REQUIRE_FALSE(r.timed_out);
    // The specific regression: a release credential must never decide whether
    // a project can be scaffolded.
    REQUIRE(r.stderr_output.find("Environment issues found") == std::string::npos);
    REQUIRE(r.exit_code == 0);
    REQUIRE(fs::exists(out_dir / "CMakeLists.txt"));
}

#ifndef _WIN32
TEST_CASE("pulp create configures a standalone project with Ninja when ninja is on PATH",
          "[cli][create][shellout][generator]") {
    // A standalone create used to configure with no -G, so the project got
    // CMake's platform default (Unix Makefiles) unless CMAKE_GENERATOR happened
    // to be set in the caller's environment, while `pulp build` picks Ninja.
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }
    TempDir tmp("pulp-create-ninja");
    const auto home = tmp.path / "pulp-home";

    // The SDK the CLI pins, already cached, so create does not download one.
    auto version = run_create({"version"}, tmp.path);
    std::smatch m;
    // `pulp` prints "pulp vX.Y.Z", `pulp-cpp` prints "Pulp SDK version: X.Y.Z".
    const std::string version_text = version.stdout_output + version.stderr_output;
    INFO(version_text);
    REQUIRE(std::regex_search(version_text, m, std::regex(R"((\d+\.\d+\.\d+))")));
    const std::string sdk_version = m[1].str();
    // Run from inside a checkout the CLI prefers a local SDK built from it;
    // otherwise the downloaded one. Seed both so neither path builds anything.
    std::vector<fs::path> sdks{home / "sdk" / sdk_version};
    for (const auto* platform : {"darwin-arm64", "darwin-x64", "linux-arm64", "linux-x64"}) {
        sdks.push_back(home / "sdk-local" / platform / sdk_version);
    }
    for (const auto& sdk : sdks) {
        fs::create_directories(sdk / "lib" / "cmake" / "Pulp");
        write_file(sdk / "version.txt", sdk_version + "\n");
        write_file(sdk / "lib" / "cmake" / "Pulp" / "PulpConfig.cmake", "\n");
    }

    // Stub cmake: answer probes through the real cmake, record the configure
    // argv and stop there. A stub ninja makes "ninja is on PATH" true.
    std::string real_cmake;
    {
        std::istringstream path_list(std::getenv("PATH") ? std::getenv("PATH") : "");
        for (std::string dir; std::getline(path_list, dir, ':');) {
            if (!dir.empty() && fs::exists(fs::path(dir) / "cmake")) {
                real_cmake = (fs::path(dir) / "cmake").string();
                break;
            }
        }
    }
    if (real_cmake.empty()) {
        SKIP("cmake not on PATH");
    }
    const auto stub_dir = tmp.path / "stubs";
    const auto argv_log = tmp.path / "configure-argv.txt";
    fs::create_directories(stub_dir);
    write_file(stub_dir / "cmake", "#!/bin/sh\n"
                                   "case \" $* \" in\n"
                                   "  *\" -S \"*) printf '%s\\n' \"$@\" > '" +
                                       argv_log.string() +
                                       "'; exit 3 ;;\n"
                                       "esac\n"
                                       "exec '" +
                                       real_cmake + "' \"$@\"\n");
    write_file(stub_dir / "ninja", "#!/bin/sh\nexit 0\n");
    for (const auto* name : {"cmake", "ninja"}) {
        fs::permissions(stub_dir / name, fs::perms::owner_all, fs::perm_options::replace);
    }
    const std::string patched_path =
        stub_dir.string() + ":" + (std::getenv("PATH") ? std::getenv("PATH") : "");
    ScopedEnvVar path_with_stub("PATH", patched_path.c_str());
    ScopedEnvVar pulp_home("PULP_HOME", home.string().c_str());
    ScopedEnvVar no_generator_env("CMAKE_GENERATOR", "");

    const auto out_dir = tmp.path / "NinjaGain";
    auto r = run_create({"create", "NinjaGain", "--output", out_dir.string()}, tmp.path);
    INFO(r.stdout_output);
    INFO(r.stderr_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code != 0); // the stub stops the configure
    REQUIRE(r.stderr_output.find("Configure failed.") != std::string::npos);

    REQUIRE(fs::exists(argv_log));
    std::vector<std::string> argv;
    {
        std::istringstream in(read_file(argv_log));
        for (std::string line; std::getline(in, line);)
            argv.push_back(line);
    }
    auto g = std::find(argv.begin(), argv.end(), "-G");
    REQUIRE(g != argv.end());
    REQUIRE(std::next(g) != argv.end());
    CHECK(*std::next(g) == "Ninja");
    CHECK(std::any_of(sdks.begin(), sdks.end(), [&](const fs::path& sdk) {
        return std::find(argv.begin(), argv.end(), "-DCMAKE_PREFIX_PATH=" + sdk.string()) !=
               argv.end();
    }));
}
#endif

TEST_CASE("pulp create accepts local template kit paths without executing package code",
          "[cli][create][shellout][kit]") {
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }

    TempDir tmp("pulp-create-template-kit");
    ScopedEnvVar pulp_home("PULP_HOME", native_path_string(tmp.path / "pulp-home").c_str());

    const auto out_dir = tmp.path / "GeneratedFromKit";
    const auto kit_dir = source_root() / "fixtures" / "packages" / "simple-plugin-template";

    auto r = run_create({"create", "Kit Gain",
                         "--template", native_path_string(kit_dir),
                         "--output", native_path_string(out_dir),
                         "--no-build", "--ci"},
                        source_root());

    INFO(r.stderr_output);
    INFO(r.stdout_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    REQUIRE(fs::exists(out_dir / "kit_gain.hpp"));
    REQUIRE(fs::exists(out_dir / "CMakeLists.txt"));
    REQUIRE(fs::exists(out_dir / "clap_entry.cpp"));
    REQUIRE_FALSE(fs::exists(out_dir / "vst3_entry.cpp"));
    REQUIRE_FALSE(fs::exists(out_dir / "au_v2_entry.cpp"));
    REQUIRE(fs::exists(out_dir / "test_kit_gain.cpp"));

    const auto golden = read_file(kit_dir / "validation" / "generated-project.diff");
    REQUIRE(golden.find("diff --git a/CMakeLists.txt b/CMakeLists.txt") != std::string::npos);
    REQUIRE(golden.find("diff --git a/kit_gain.hpp b/kit_gain.hpp") != std::string::npos);
    REQUIRE(golden.find("diff --git a/test_kit_gain.cpp b/test_kit_gain.cpp") != std::string::npos);

    auto require_anchor = [&](const fs::path& file, const std::string& plus_line) {
        INFO(file);
        INFO(plus_line);
        REQUIRE(golden.find("+" + plus_line) != std::string::npos);
        REQUIRE(read_file(file).find(plus_line) != std::string::npos);
    };

    require_anchor(out_dir / "CMakeLists.txt", "find_package(Pulp REQUIRED CONFIG)");
    require_anchor(out_dir / "CMakeLists.txt", "add_executable(KitGain-test test_kit_gain.cpp)");
    require_anchor(out_dir / "CMakeLists.txt", "    FORMATS         CLAP Standalone");
    require_anchor(out_dir / "kit_gain.hpp", "class KitGain : public pulp::format::Processor {");
    require_anchor(out_dir / "kit_gain.hpp", "    void prepare(const pulp::format::PrepareContext&) override {}");
    require_anchor(out_dir / "kit_gain.hpp", "inline std::unique_ptr<pulp::format::Processor> create_kit_gain() {");
    REQUIRE(read_file(out_dir / "clap_entry.cpp").find("PULP_CLAP_PLUGIN(kit_gain::create_kit_gain)") != std::string::npos);
    require_anchor(out_dir / "test_kit_gain.cpp", "TEST_CASE(\"KitGain descriptor is generated from template kit\") {");
}

TEST_CASE("pulp create accepts bare relative local template kit directories",
          "[cli][create][shellout][kit]") {
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }

    TempDir tmp("pulp-create-template-kit-relative");
    ScopedEnvVar pulp_home("PULP_HOME", native_path_string(tmp.path / "pulp-home").c_str());

    const auto out_dir = tmp.path / "GeneratedFromRelativeKit";
    auto r = run_create({"create", "Relative Kit Gain",
                         "--template", "simple-plugin-template",
                         "--output", native_path_string(out_dir),
                         "--no-build", "--ci"},
                        source_root() / "fixtures" / "packages");

    INFO(r.stderr_output);
    INFO(r.stdout_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    REQUIRE(fs::exists(out_dir / "relative_kit_gain.hpp"));
    REQUIRE(fs::exists(out_dir / "CMakeLists.txt"));
    REQUIRE(r.stderr_output.find("template directory not found") == std::string::npos);
}

TEST_CASE("pulp create accepts template kits when curated dependencies are installed",
          "[cli][create][shellout][kit]") {
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }

    TempDir tmp("pulp-create-template-kit-deps");
    ScopedEnvVar pulp_home("PULP_HOME", native_path_string(tmp.path / "pulp-home").c_str());

    const auto project = tmp.path / "project";
    const auto kit_dir = tmp.path / "template-kit";
    fs::copy(source_root() / "fixtures" / "packages" / "simple-plugin-template",
             kit_dir,
             fs::copy_options::recursive);
    auto manifest = read_file(kit_dir / "pulp.package.json");
    const auto needle = R"JSON("packages": [])JSON";
    const auto pos = manifest.find(needle);
    REQUIRE(pos != std::string::npos);
    manifest.replace(pos, std::string(needle).size(), R"JSON("packages": ["rubber-band"])JSON");
    write_file(kit_dir / "pulp.package.json", manifest);

    write_file(project / "CMakeLists.txt", "cmake_minimum_required(VERSION 3.22)\nproject(Project)\n");
    fs::create_directories(project / "tools" / "packages");
    fs::copy_file(source_root() / "tools" / "packages" / "registry.json",
                  project / "tools" / "packages" / "registry.json");
    write_file(project / "packages.lock.json", R"JSON({
  "lockfile_version": 1,
  "packages": {
    "rubber-band": {
      "version": "v3.3.0",
      "resolved": "registry:rubber-band",
      "integrity": "",
      "commit": "v3.3.0"
    }
  }
})JSON");

    const auto out_dir = tmp.path / "GeneratedFromDependencyKit";
    auto r = run_create({"create", "Dependency Kit Gain",
                         "--template", native_path_string(kit_dir),
                         "--output", native_path_string(out_dir),
                         "--no-build", "--ci"},
                        project);

    INFO(r.stderr_output);
    INFO(r.stdout_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    REQUIRE(fs::exists(out_dir / "CMakeLists.txt"));
    REQUIRE(fs::exists(out_dir / "dependency_kit_gain.hpp"));
}

TEST_CASE("pulp create rejects template kits missing core scaffold templates",
          "[cli][create][shellout][kit]") {
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }

    TempDir tmp("pulp-create-template-kit-missing-cmake");
    ScopedEnvVar pulp_home("PULP_HOME", native_path_string(tmp.path / "pulp-home").c_str());

    const auto kit_dir = tmp.path / "template-kit";
    fs::copy(source_root() / "fixtures" / "packages" / "simple-plugin-template",
             kit_dir,
             fs::copy_options::recursive);
    fs::remove(kit_dir / "templates" / "basic-plugin" / "CMakeLists.txt.template");

    const auto out_dir = tmp.path / "GeneratedMissingCMake";
    auto r = run_create({"create", "Missing CMake Kit",
                         "--template", native_path_string(kit_dir),
                         "--output", native_path_string(out_dir),
                         "--no-build", "--ci"},
                        source_root());

    INFO(r.stderr_output);
    INFO(r.stdout_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    REQUIRE_FALSE(fs::exists(out_dir));
    REQUIRE(r.stderr_output.find("CMakeLists.txt.template") != std::string::npos);
}

TEST_CASE("pulp create resolves built-in template names before same-named local paths",
          "[cli][create][shellout][kit]") {
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }

    TempDir tmp("pulp-create-template-shadow");
    ScopedEnvVar pulp_home("PULP_HOME", native_path_string(tmp.path / "pulp-home").c_str());

    const auto work_dir = source_root() / "build" / ("pulp-create-template-shadow-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(work_dir);
    write_file(work_dir / "gain", "not a template kit\n");

    const auto out_dir = tmp.path / "GeneratedGain";
    auto r = run_create({"create", "Generated Gain",
                         "--template", "gain",
                         "--output", native_path_string(out_dir),
                         "--no-build", "--ci"},
                        work_dir);
    std::error_code ec;
    fs::remove_all(work_dir, ec);

    INFO(r.stderr_output);
    INFO(r.stdout_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    REQUIRE(fs::exists(out_dir / "CMakeLists.txt"));
    REQUIRE(r.stderr_output.find("template kit manifest is invalid") == std::string::npos);
}

TEST_CASE("pulp create never runs the checkout's setup.sh under this suite",
          "[cli][create][shellout][bootstrap]") {
#ifdef _WIN32
    SKIP("the dependency bootstrap runs the POSIX setup.sh path only off Windows");
#else
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }

    // A minimal checkout: the markers `pulp create` finds a source root by, no
    // external/vst3sdk (so the plugin formats look unprepared), and a setup.sh
    // that records being run and fails.
    TempDir tmp("pulp-create-bootstrap-probe");
    const auto root = tmp.path / "checkout";
    fs::create_directories(root / "core");
    std::ofstream(root / "CMakeLists.txt") << "project(BootstrapProbe)\n";
    const auto marker = tmp.path / "setup-ran";
    {
        std::ofstream setup(root / "setup.sh");
        setup << "#!/bin/sh\nprintf ran > '" << marker.string() << "'\nexit 1\n";
    }
    fs::permissions(root / "setup.sh", fs::perms::owner_all, fs::perm_options::replace);
    const std::vector<std::string> args = {"create", "Bootstrap Probe",
                                           "--output", native_path_string(tmp.path / "out"),
                                           "--no-build", "--ci"};

    auto skipped = run_create(args, root);
    INFO(skipped.stdout_output << skipped.stderr_output);
    REQUIRE_FALSE(skipped.timed_out);
    REQUIRE_FALSE(fs::exists(marker));
    REQUIRE((skipped.stdout_output + skipped.stderr_output)
                .find("Skipping checkout dependency bootstrap") != std::string::npos);

    // The control: the same call without the skip does run the checkout's own
    // setup.sh, so the absence above is the variable's doing.
    auto bootstrapped = run_create(args, root, /*skip_bootstrap=*/false);
    INFO(bootstrapped.stdout_output << bootstrapped.stderr_output);
    REQUIRE_FALSE(bootstrapped.timed_out);
    REQUIRE(fs::exists(marker));
#endif
}

TEST_CASE("pulp create rejects non-template kits passed as template paths",
          "[cli][create][shellout][kit]") {
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }

    TempDir tmp("pulp-create-template-kit-reject");
    const auto out_dir = tmp.path / "Rejected";
    const auto kit_dir = source_root() / "fixtures" / "packages" / "gain-dsp-kit";

    auto r = run_create({"create", "Rejected Kit",
                         "--template", native_path_string(kit_dir),
                         "--output", native_path_string(out_dir),
                         "--no-build", "--ci"},
                        source_root());

    INFO(r.stderr_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    REQUIRE_FALSE(fs::exists(out_dir));
    REQUIRE(r.stderr_output.find("does not declare kind `template`") != std::string::npos);
}

namespace {

// The Rust front end (`<build>/pulp`) owns the native --ci scaffold; the C++
// delegate the other cases launch has its own create path.
// `version_override` sets PULP_RS_CLI_VERSION for the run (null clears it).
[[maybe_unused]] pulp::platform::ProcessResult run_rust_cli(const std::string& binary,
                                                            const std::vector<std::string>& args,
                                                            const fs::path& working_dir,
                                                            const char* version_override) {
    pulp::platform::ProcessOptions options;
    options.working_directory = native_path_string(working_dir);
    options.timeout_ms = pulp_test_cli::shellout_timeout_ms();
    ScopedEnvVar disable_update("PULP_UPDATE_CHECK_DISABLED", "1");
    ScopedEnvVar no_bootstrap("PULP_SKIP_DEPENDENCY_BOOTSTRAP", "1");
    ScopedEnvVar override_version("PULP_RS_CLI_VERSION", version_override);
    return pulp::platform::ChildProcess::run(binary, args, options);
}

TEST_CASE("pulp create --template agent-toolkit scaffolds a controlled Standalone instrument",
          "[cli][create][shellout][agent-toolkit]") {
    // The scaffold registers the tool kit's vendor operations and builds only
    // the Standalone (plus the broker-launched host), whatever --type says.
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }

    TempDir tmp("pulp-create-agent-toolkit");
    ScopedEnvVar pulp_home("PULP_HOME", native_path_string(tmp.path / "pulp-home").c_str());

    const auto out_dir = tmp.path / "Agent Synth";
    auto r = run_create({"create", "Agent Synth", "--template", "agent-toolkit", "--output",
                         native_path_string(out_dir), "--no-build", "--ci"},
                        source_root());
    INFO(r.stderr_output);
    INFO(r.stdout_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);

    for (const char* file :
         {"CMakeLists.txt", "src/agent_synth.hpp", "src/agent_synth.cpp",
          "src/agent_operations.cpp", "tests/test_agent_synth.cpp", "src/main.cpp", "pulp.toml",
          "README.md", ".github/workflows/ci.yml"}) {
        INFO(file);
        REQUIRE(fs::exists(out_dir / file));
    }
    // Only the Standalone format: no plugin entry points are written.
    CHECK_FALSE(fs::exists(out_dir / "src" / "entry" / "vst3_entry.cpp"));
    CHECK_FALSE(fs::exists(out_dir / "src" / "entry" / "clap_entry.cpp"));

    const auto cmake = read_file(out_dir / "CMakeLists.txt");
    CHECK(cmake.find("pulp_control_agent_toolkit_declaration(_agent_toolkit_operations VENDOR "
                     "com.example.agent_synth)") != std::string::npos);
    CHECK(cmake.find("FORMATS         Standalone") != std::string::npos);
    CHECK(cmake.find("PROCESSOR_FACTORY create_agent_synth") != std::string::npos);
    CHECK(cmake.find("CONTROL_VENDOR_OPERATIONS \"${_agent_toolkit_operations}\"") !=
          std::string::npos);
    CHECK(cmake.find("CONTROL_VENDOR_SOURCES src/agent_operations.cpp") != std::string::npos);
    CHECK(cmake.find("dev.pulp.vendor/render@1") != std::string::npos);

    const auto operations = read_file(out_dir / "src" / "agent_operations.cpp");
    CHECK(operations.find("add_control_agent_toolkit") != std::string::npos);
    CHECK(operations.find(".vendor_id = \"com.example.agent_synth\"") != std::string::npos);
    CHECK(operations.find("render_factory = &create_agent_synth") != std::string::npos);
    CHECK(read_file(out_dir / "src" / "main.cpp").find("config.input_channels = 0;") !=
          std::string::npos);

    for (const char* file : {"CMakeLists.txt", "src/agent_synth.hpp", "src/agent_synth.cpp",
                             "src/agent_operations.cpp", "tests/test_agent_synth.cpp"}) {
        INFO(file);
        // Bus initializers legitimately contain `{{`; a placeholder does not.
        CHECK_FALSE(std::regex_search(read_file(out_dir / file),
                                      std::regex(R"(\{\{[A-Z_][A-Z0-9_]*\}\})")));
    }
}

} // namespace

TEST_CASE("pulp create --ci pins the CLI's SDK version and the project configures",
          "[cli][create][shellout][configure]") {
    // The generated `find_package(Pulp <version> REQUIRED)` must carry the SDK
    // version this build is (the root project VERSION, passed in from CMake,
    // not read back from the CLI under test). CMake rejects a non-numeric
    // version, so a placeholder leaves the project unable to configure, and the
    // stub SDK below accepts only the exact build version, so a crate-only or
    // overridden version fails too. `pulp version` runs with PULP_RS_CLI_VERSION
    // cleared and must report the build version; `create` runs with it set to a
    // bogus value, which the scaffold must ignore.
#if !defined(PULP_RUST_CLI_BINARY)
    SKIP("Rust pulp front end is not part of this configure (PULP_RUST_CLI_BINARY unset)");
#elif !defined(PULP_CATCH2_SOURCE_DIR)
    SKIP("no Catch2 source copy in this build to serve the generated project offline");
#else
    const std::string expected = PULP_EXPECTED_SDK_VERSION;
    std::error_code exists_ec;
    if (!fs::is_regular_file(PULP_RUST_CLI_BINARY, exists_ec)) {
        SKIP("Rust pulp front end not built at " PULP_RUST_CLI_BINARY);
    }
    TempDir tmp("pulp-create-ci-configure");

    auto version = run_rust_cli(PULP_RUST_CLI_BINARY, {"version"}, tmp.path, nullptr);
    const std::string version_text = version.stdout_output + version.stderr_output;
    INFO(version_text);
    std::smatch m;
    REQUIRE(std::regex_search(version_text, m, std::regex(R"(pulp v(\S+))")));
    CHECK(m[1].str() == expected);

    const auto sdk = tmp.path / "stub-sdk";
    const auto cfg = sdk / "lib" / "cmake" / "Pulp";
    write_file(cfg / "PulpConfigVersion.cmake",
               "set(PACKAGE_VERSION \"" + expected +
                   "\")\n"
                   "if(PACKAGE_FIND_VERSION VERSION_EQUAL PACKAGE_VERSION)\n"
                   "  set(PACKAGE_VERSION_COMPATIBLE TRUE)\n"
                   "  set(PACKAGE_VERSION_EXACT TRUE)\n"
                   "else()\n"
                   "  set(PACKAGE_VERSION_COMPATIBLE FALSE)\n"
                   "endif()\n");
    write_file(cfg / "PulpConfig.cmake",
               "if(NOT TARGET Pulp::format)\n"
               "  add_library(Pulp::format INTERFACE IMPORTED)\n"
               "endif()\n"
               "function(pulp_add_plugin target)\n"
               "  add_library(${target}_Core INTERFACE)\n"
               "  set_property(GLOBAL APPEND PROPERTY PULP_STUB_PLUGINS \"${target}\")\n"
               "endfunction()\n");

    const auto out_dir = tmp.path / "CiGain";
    auto r = run_rust_cli(PULP_RUST_CLI_BINARY,
                          {"create", "CiGain", "--type", "effect", "--output",
                           native_path_string(out_dir), "--no-build", "--ci"},
                          source_root(), "9.9.9");
    INFO(r.stdout_output);
    INFO(r.stderr_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    CHECK(r.stderr_output.find("built by cargo alone") == std::string::npos);
    const auto cmake_lists = read_file(out_dir / "CMakeLists.txt");
    CHECK(cmake_lists.find("find_package(Pulp " + expected + " REQUIRED)") != std::string::npos);
    CHECK(cmake_lists.find("NO_EDITOR") == std::string::npos);
    CHECK(read_file(out_dir / "pulp.toml").find("sdk_version = \"" + expected + "\"") !=
          std::string::npos);

    const auto rust_vellum_dir = tmp.path / "CiVellum";
    auto rust_vellum =
        run_rust_cli(PULP_RUST_CLI_BINARY,
                     {"create", "CiVellum", "--ui", "vellum", "--type", "effect", "--output",
                      native_path_string(rust_vellum_dir), "--no-build", "--ci"},
                     source_root(), nullptr);
    INFO(rust_vellum.stdout_output);
    INFO(rust_vellum.stderr_output);
    REQUIRE(rust_vellum.exit_code == 0);
    CHECK(fs::exists(rust_vellum_dir / "src" / "civellum_view.hpp"));
    const auto rust_vellum_cmake = read_file(rust_vellum_dir / "CMakeLists.txt");
    CHECK(rust_vellum_cmake.find("pulp_add_vellum_editor_package(CiVellum_VellumEditor") !=
          std::string::npos);
    CHECK(rust_vellum_cmake.find("UI CiVellum_VellumEditor") != std::string::npos);

    pulp::platform::ProcessOptions options;
    options.working_directory = native_path_string(tmp.path);
    options.timeout_ms = pulp_test_cli::shellout_timeout_ms();
    auto configure = pulp::platform::ChildProcess::run(
        PULP_CMAKE_COMMAND,
        {"-S", native_path_string(out_dir), "-B", native_path_string(out_dir / "build"),
         "-DCMAKE_PREFIX_PATH=" + native_path_string(sdk),
         "-DFETCHCONTENT_TRY_FIND_PACKAGE_MODE=NEVER",
         "-DFETCHCONTENT_SOURCE_DIR_CATCH2=" PULP_CATCH2_SOURCE_DIR,
         "-DFETCHCONTENT_FULLY_DISCONNECTED=ON"},
        options);
    INFO(configure.stdout_output);
    INFO(configure.stderr_output);
    REQUIRE_FALSE(configure.timed_out);
    REQUIRE(configure.exit_code == 0);
    CHECK(read_file(out_dir / "build" / "CMakeCache.txt")
              .find("Pulp_DIR:PATH=" + native_path_string(cfg)) != std::string::npos);

    const auto none_dir = tmp.path / "CiGainNone";
    auto none = run_rust_cli(PULP_RUST_CLI_BINARY,
                             {"create", "CiGainNone", "--ui", "none", "--type", "effect",
                              "--output", native_path_string(none_dir), "--no-build", "--ci"},
                             source_root(), nullptr);
    INFO(none.stdout_output);
    INFO(none.stderr_output);
    REQUIRE_FALSE(none.timed_out);
    REQUIRE(none.exit_code == 0);
    const auto none_cmake = read_file(none_dir / "CMakeLists.txt");
    REQUIRE(none_cmake.find("NO_EDITOR") != std::string::npos);
    auto none_configure = pulp::platform::ChildProcess::run(
        PULP_CMAKE_COMMAND,
        {"-S", native_path_string(none_dir), "-B", native_path_string(none_dir / "build"),
         "-DCMAKE_PREFIX_PATH=" + native_path_string(sdk),
         "-DFETCHCONTENT_TRY_FIND_PACKAGE_MODE=NEVER",
         "-DFETCHCONTENT_SOURCE_DIR_CATCH2=" PULP_CATCH2_SOURCE_DIR,
         "-DFETCHCONTENT_FULLY_DISCONNECTED=ON"},
        options);
    INFO(none_configure.stdout_output);
    INFO(none_configure.stderr_output);
    REQUIRE_FALSE(none_configure.timed_out);
    REQUIRE(none_configure.exit_code == 0);
#endif
}

TEST_CASE("pulp-cpp create --ui none scaffolds an audio-only project that configures",
          "[cli][create][shellout][ui-mode][configure]") {
    // Drives the C++ CLI directly (PULP_CLI_BINARY / pulp-cpp), so the --ui
    // parsing and the UI_MODE_LINE substitution are exercised in C++ rather
    // than only through the Rust front end.
#if !defined(PULP_CATCH2_SOURCE_DIR)
    SKIP("no Catch2 source copy in this build to serve the generated project offline");
#else
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }
    TempDir tmp("pulp-create-ui-none");

    const auto sdk = tmp.path / "stub-sdk";
    const auto cfg = sdk / "lib" / "cmake" / "Pulp";
    write_file(cfg / "PulpConfigVersion.cmake",
               "set(PACKAGE_VERSION \"" PULP_EXPECTED_SDK_VERSION "\")\n"
               "set(PACKAGE_VERSION_COMPATIBLE TRUE)\n");
    write_file(cfg / "PulpConfig.cmake",
               "if(NOT TARGET Pulp::format)\n"
               "  add_library(Pulp::format INTERFACE IMPORTED)\n"
               "endif()\n"
               "function(pulp_add_plugin target)\n"
               "  add_library(${target}_Core INTERFACE)\n"
               "  set_property(GLOBAL APPEND PROPERTY PULP_STUB_PLUGINS \"${target}\")\n"
               "endfunction()\n");

    const auto none_dir = tmp.path / "UiNone";
    auto none = run_create({"create", "UiNone", "--ui", "none", "--type", "effect", "--output",
                            native_path_string(none_dir), "--no-build", "--ci"},
                           source_root());
    INFO(none.stdout_output);
    INFO(none.stderr_output);
    REQUIRE_FALSE(none.timed_out);
    REQUIRE(none.exit_code == 0);
    REQUIRE(read_file(none_dir / "CMakeLists.txt").find("NO_EDITOR") != std::string::npos);

    pulp::platform::ProcessOptions options;
    options.working_directory = native_path_string(tmp.path);
    options.timeout_ms = pulp_test_cli::shellout_timeout_ms();
    auto configure = pulp::platform::ChildProcess::run(
        PULP_CMAKE_COMMAND,
        {"-S", native_path_string(none_dir), "-B", native_path_string(none_dir / "build"),
         "-DCMAKE_PREFIX_PATH=" + native_path_string(sdk),
         "-DFETCHCONTENT_TRY_FIND_PACKAGE_MODE=NEVER",
         "-DFETCHCONTENT_SOURCE_DIR_CATCH2=" PULP_CATCH2_SOURCE_DIR,
         "-DFETCHCONTENT_FULLY_DISCONNECTED=ON"},
        options);
    INFO(configure.stdout_output);
    INFO(configure.stderr_output);
    REQUIRE_FALSE(configure.timed_out);
    REQUIRE(configure.exit_code == 0);
#endif
}

TEST_CASE("pulp-cpp create without --ui leaves the editor enabled",
          "[cli][create][shellout][ui-mode]") {
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }
    TempDir tmp("pulp-create-ui-default");
    const auto out_dir = tmp.path / "UiDefault";
    auto r = run_create({"create", "UiDefault", "--type", "effect", "--output",
                         native_path_string(out_dir), "--no-build", "--ci"},
                        source_root());
    INFO(r.stdout_output);
    INFO(r.stderr_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    CHECK(read_file(out_dir / "CMakeLists.txt").find("NO_EDITOR") == std::string::npos);
}

TEST_CASE("pulp-cpp create rejects --ui values other than vellum and none",
          "[cli][create][shellout][ui-mode]") {
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }
    TempDir tmp("pulp-create-ui-reject");

    // rmlui was once advertised by --help; it is not a UI stack Pulp offers.
    for (const char* mode : {"rmlui", "bogus"}) {
        const auto out_dir = tmp.path / (std::string("Ui_") + mode);
        auto r = run_create({"create", "UiReject", "--ui", mode, "--type", "effect", "--output",
                             native_path_string(out_dir), "--no-build", "--ci"},
                            source_root());
        INFO(mode);
        INFO(r.stderr_output);
        REQUIRE_FALSE(r.timed_out);
        REQUIRE(r.exit_code != 0);
        CHECK(r.stderr_output.find(std::string("--ui ") + mode +
                                   " is not a UI stack; use vellum or none") != std::string::npos);
        CHECK_FALSE(fs::exists(out_dir));
    }
}

TEST_CASE("pulp-cpp create --help lists only the UI stacks it accepts",
          "[cli][create][shellout][ui-mode]") {
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto r = run_create({"create", "--help"}, source_root());
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    CHECK(r.stdout_output.find("--ui <vellum|none>") != std::string::npos);
    CHECK(r.stdout_output.find("rmlui") == std::string::npos);
}

TEST_CASE("pulp-cpp create --ui vellum refuses templates that use a script UI",
          "[cli][create][shellout][ui-mode]") {
    if (!pulp_binary_exists()) {
        SKIP("pulp binary not built");
    }
    TempDir tmp("pulp-create-ui-vellum-refuse");
    struct Case {
        const char* label;
        std::vector<std::string> extra;
        const char* template_name;
    };
    const Case cases[] = {
        {"gain", {"--template", "gain"}, "gain"},
    };
    for (const auto& c : cases) {
        const auto out_dir = tmp.path / (std::string("Refuse_") + c.label);
        std::vector<std::string> args = {"create", "VellumRefuse", "--ui", "vellum"};
        args.insert(args.end(), c.extra.begin(), c.extra.end());
        args.insert(args.end(), {"--output", native_path_string(out_dir), "--no-build", "--ci"});
        auto r = run_create(args, source_root());
        INFO(c.label);
        INFO(r.stderr_output);
        REQUIRE_FALSE(r.timed_out);
        REQUIRE(r.exit_code != 0);
        CHECK(r.stderr_output.find(std::string("--ui vellum is not available for the ") +
                                   c.template_name + " template yet; it uses a script UI") !=
              std::string::npos);
        CHECK_FALSE(fs::exists(out_dir));
    }
}

TEST_CASE("pulp-cpp create --ui vellum emits a Vellum editor package and configures",
          "[cli][create][shellout][ui-mode][configure]") {
#if !defined(PULP_CATCH2_SOURCE_DIR)
    SKIP("no Catch2 source copy in this build to serve the generated project offline");
#else
    if (!pulp_binary_exists())
        SKIP("pulp binary not built");
    TempDir tmp("pulp-create-ui-vellum");
    const auto sdk = tmp.path / "sdk";
    const auto cfg = sdk / "lib" / "cmake" / "Pulp";
    const auto vellum_cfg = sdk / "lib" / "cmake" / "Vellum";
    const auto fake_include = sdk / "include";
    const auto source = native_path_string(source_root());
    const auto include = native_path_string(fake_include);
    REQUIRE(fs::exists(fs::path(PULP_CHOC_SOURCE_DIR) / "choc" / "audio" / "choc_MIDI.h"));
    // choc_MIDI.h includes "../platform/choc_Assert.h", so both must be copied
    // with their relative layout preserved.
    REQUIRE(fs::exists(fs::path(PULP_CHOC_SOURCE_DIR) / "choc" / "platform" / "choc_Assert.h"));
    for (const char* rel : {"audio/choc_MIDI.h", "platform/choc_Assert.h"}) {
        fs::create_directories((fake_include / "choc" / rel).parent_path());
        std::error_code choc_copy_ec;
        fs::copy_file(fs::path(PULP_CHOC_SOURCE_DIR) / "choc" / rel, fake_include / "choc" / rel,
                      fs::copy_options::overwrite_existing, choc_copy_ec);
        REQUIRE_FALSE(choc_copy_ec);
    }
    // Stubs carry only the surface the effect template's view uses (the knob
    // and the output meter), so the
    // generated sources compile without a Vellum SDK. They sit in their own
    // include directory, reachable only through the Vellum targets as in a
    // real SDK, so a view compiled outside the editor package fails here too.
    const auto vellum_include = sdk / "vellum-include";
    write_file(vellum_include / "pulp" / "vellum" / "editor_env.hpp", R"(
#pragma once
namespace vellum::value { class ValueFeed; }
namespace pulp::vellum {
struct ParamModel { int resolve(const char*) { return 0; } };
struct EditorEnv { ParamModel params; ::vellum::value::ValueFeed* visuals = nullptr; };
}
)");
    write_file(vellum_include / "pulp" / "vellum" / "editor.hpp", R"(
#pragma once
#include "editor_env.hpp"
namespace pulp::format { class EditorFactory {}; }
namespace pulp::vellum {
template <typename ViewType> format::EditorFactory* editor_factory() { return nullptr; }
}
)");
    write_file(vellum_include / "vellum" / "view" / "view.hpp", R"(
#pragma once
#include <memory>
#include <vellum/canvas/canvas.hpp>
namespace vellum::view {
enum class FlexAlign { center };
enum class FlexJustify { center };
struct Flex { FlexAlign align_items{}; FlexJustify justify_content{}; float preferred_width = 0; float preferred_height = 0; float margin_top = 0; };
struct Rect { float x = 0, y = 0, width = 0, height = 0; };
class View {
public:
    virtual ~View() = default;
    Flex& flex() { return flex_; }
    void add_child(std::unique_ptr<View>) {}
    virtual void paint(::vellum::canvas::Canvas&) {}
    Rect local_bounds() const { return {}; }
    void request_repaint() {}
private:
    Flex flex_;
};
}
)");
    write_file(vellum_include / "vellum" / "canvas" / "canvas.hpp", R"(
#pragma once
#include <cstdint>
namespace vellum::canvas {
struct Color { static Color rgba8(std::uint8_t, std::uint8_t, std::uint8_t, std::uint8_t = 255) { return {}; } };
class Canvas {
public:
    void set_fill_color(Color) {}
    void fill_rect(float, float, float, float) {}
};
}
)");
    write_file(vellum_include / "vellum" / "value" / "value_feed.hpp", R"(
#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
namespace vellum::value {
enum class ChannelShape : std::uint8_t { scalar, meter };
class ValueFeed {
public:
    virtual ~ValueFeed() = default;
    virtual std::size_t read_meter(std::size_t, std::span<float>, std::span<float>) { return 0; }
    std::optional<std::size_t> find(std::string_view, ChannelShape) const { return std::nullopt; }
};
}
)");
    write_file(vellum_include / "vellum" / "view" / "widgets.hpp", R"(
#pragma once
#include <vellum/view/view.hpp>
namespace vellum::view { class Knob : public View { public: void set_label(const char*) {} }; }
)");
    write_file(vellum_include / "vellum" / "view" / "parameter_binding.hpp", R"(
#pragma once
namespace vellum::view {
struct ParameterBinding {};
template <typename W, typename M, typename H> ParameterBinding bind_parameter(W&, M&, H) { return {}; }
}
)");
    write_file(cfg / "PulpConfigVersion.cmake",
               "set(PACKAGE_VERSION \"" PULP_EXPECTED_SDK_VERSION "\")\n"
               "set(PACKAGE_VERSION_COMPATIBLE TRUE)\n");
    const auto pulp_include_dirs = include + ";" + source + "/core/format/include;" + source +
                                   "/core/audio/include;" + source + "/core/runtime/include;" +
                                   source + "/core/state/include;" + source +
                                   "/core/midi/include;" + source + "/core/dataplane/include";
    write_file(cfg / "PulpConfig.cmake",
               "set(PULP_SDK_DIR \"" + native_path_string(sdk) +
                   "\")\n"
                   "add_library(Pulp::format INTERFACE IMPORTED)\n"
                   "add_library(Pulp::format-core INTERFACE IMPORTED)\n"
                   "add_library(Pulp::format-clap-core INTERFACE IMPORTED)\n"
                   "add_library(Pulp::clap INTERFACE IMPORTED)\n"
                   "set(PULP_HAS_CLAP ON)\n"
                   "add_library(Pulp::standalone-contract INTERFACE IMPORTED)\n"
                   "add_library(pulp::vellum INTERFACE IMPORTED)\n"
                   "set(_pulp_test_includes \"" +
                   pulp_include_dirs +
                   "\")\n"
                   "set_target_properties(Pulp::format Pulp::format-core Pulp::format-clap-core "
                   "Pulp::clap Pulp::standalone-contract PROPERTIES "
                   "INTERFACE_INCLUDE_DIRECTORIES \"${_pulp_test_includes}\")\n"
                   "set_target_properties(pulp::vellum PROPERTIES "
                   "INTERFACE_INCLUDE_DIRECTORIES \"" +
                   native_path_string(vellum_include) +
                   "\")\n"
                   "include(\"" +
                   source +
                   "/tools/cmake/PulpUtils.cmake\")\n"
                   "include(\"" +
                   source + "/tools/cmake/PulpRuntimeStaging.cmake\")\n");
    write_file(vellum_cfg / "VellumConfig.cmake",
               "add_library(Vellum::MirrorView_core INTERFACE IMPORTED)\n"
               "set_target_properties(Vellum::MirrorView_core PROPERTIES "
               "INTERFACE_INCLUDE_DIRECTORIES \"" +
                   native_path_string(vellum_include) + "\")\n");
    write_file(vellum_cfg / "VellumConfigVersion.cmake",
               "set(PACKAGE_VERSION \"0.2.0\")\nset(PACKAGE_VERSION_COMPATIBLE TRUE)\n");

    const auto out_dir = tmp.path / "VellumGain";
    auto created = run_create({"create", "VellumGain", "--ui", "vellum", "--type", "effect",
                               "--output", native_path_string(out_dir), "--no-build", "--ci"},
                              source_root());
    INFO(created.stdout_output);
    INFO(created.stderr_output);
    REQUIRE_FALSE(created.timed_out);
    REQUIRE(created.exit_code == 0);
    CHECK(fs::exists(out_dir / "src" / "vellumgain_view.hpp"));
    CHECK(fs::exists(out_dir / "src" / "vellumgain_view.cpp"));
    const auto cmake_lists = read_file(out_dir / "CMakeLists.txt");
    CHECK(cmake_lists.find("pulp_add_vellum_editor_package(VellumGain_VellumEditor") !=
          std::string::npos);
    // The release SDK stages Vellum under <prefix>/share/pulp/vellum-sdk, so the
    // generated find must hint the CMAKE_PREFIX_PATH entries itself.
    CHECK(cmake_lists.find("share/pulp/vellum-sdk/*/sdk") != std::string::npos);
    CHECK(cmake_lists.find("find_package(Vellum CONFIG REQUIRED PATHS ${_pulp_vellum_hints})") !=
          std::string::npos);
    CHECK(cmake_lists.find("VIEW_HEADER \"vellumgain_view.hpp\"") != std::string::npos);
    CHECK(cmake_lists.find("VIEW_TYPE vellumgain::VellumGainView") != std::string::npos);
    CHECK(cmake_lists.find("VIEW_INCLUDE_DIRS \"${CMAKE_CURRENT_SOURCE_DIR}/src\"") !=
          std::string::npos);
    // The view compiles with the editor package, which carries Vellum's
    // include paths; the plug-in's audio core never includes Vellum.
    CHECK(cmake_lists.find("SOURCES         src/vellumgain.cpp\n") != std::string::npos);
    CHECK(cmake_lists.find("    SOURCES \"src/vellumgain_view.cpp\"") != std::string::npos);
    CHECK(cmake_lists.find("UI VellumGain_VellumEditor") != std::string::npos);
    const auto view_header = read_file(out_dir / "src" / "vellumgain_view.hpp");
    CHECK(view_header.find("class VellumGainView") != std::string::npos);
    // The root view ships one real control bound to the template's parameter.
    CHECK(view_header.find("::vellum::view::Knob") != std::string::npos);
    CHECK(view_header.find("bind_parameter(*mix_knob_, env.params") != std::string::npos);
    CHECK(view_header.find("env.params.resolve(\"Mix\")") != std::string::npos);

    // Use the production helper and pulp_add_plugin() from this checkout. The
    // generated factory header and the emitted view.cpp both compile here,
    // proving the source include path and SOURCES closure rather than merely
    // checking that configure accepted no-op stubs.
    auto configured_cmake = cmake_lists;
    // The default format list is host-dependent (macOS adds VST3/AU), so
    // replace the whole FORMATS value rather than matching one spelling.
    const std::string formats_key = "FORMATS         ";
    const auto formats_pos = configured_cmake.find(formats_key);
    REQUIRE(formats_pos != std::string::npos);
    const auto formats_value_pos = formats_pos + formats_key.size();
    auto formats_eol = configured_cmake.find('\n', formats_value_pos);
    if (formats_eol == std::string::npos)
        formats_eol = configured_cmake.size();
    configured_cmake.replace(formats_value_pos, formats_eol - formats_value_pos, "CLAP");
    write_file(out_dir / "CMakeLists.txt",
               configured_cmake +
                   "\nget_target_property(clap_sources VellumGain_CLAP SOURCES)\n"
                   "if(NOT \"${CMAKE_CURRENT_SOURCE_DIR}/src/entry/clap_entry.cpp\" IN_LIST "
                   "clap_sources)\n"
                   "    message(FATAL_ERROR \"CLAP entry source missing from target\")\n"
                   "endif()\n"
                   "file(WRITE \"${CMAKE_CURRENT_BINARY_DIR}/"
                   "factory_compile.cpp\" \"#include <pulp-vellum/"
                   "editor-packages/VellumGain_VellumEditor.hpp>\\n"
                   "int main() { return pulp::vellum::generated::"
                   "VellumGain_VellumEditor() == nullptr; }\\n\")\n"
                   "add_executable(vellum-factory-compile "
                   "\"${CMAKE_CURRENT_BINARY_DIR}/factory_compile.cpp\")\n"
                   "target_link_libraries(vellum-factory-compile "
                   "PRIVATE VellumGain_VellumEditor)\n");

    pulp::platform::ProcessOptions options;
    options.working_directory = native_path_string(tmp.path);
    options.timeout_ms = pulp_test_cli::shellout_timeout_ms();
    auto configure = pulp::platform::ChildProcess::run(
        PULP_CMAKE_COMMAND,
        {"-S", native_path_string(out_dir), "-B", native_path_string(out_dir / "build"),
         "-DCMAKE_PREFIX_PATH=" + native_path_string(sdk),
         "-DPULP_ROOT_DIR=" + native_path_string(source_root()),
         "-DFETCHCONTENT_TRY_FIND_PACKAGE_MODE=NEVER",
         "-DFETCHCONTENT_SOURCE_DIR_CATCH2=" PULP_CATCH2_SOURCE_DIR,
         "-DFETCHCONTENT_FULLY_DISCONNECTED=ON"},
        options);
    INFO(configure.stdout_output);
    INFO(configure.stderr_output);
    REQUIRE_FALSE(configure.timed_out);
    REQUIRE(configure.exit_code == 0);
    auto built = pulp::platform::ChildProcess::run(
        PULP_CMAKE_COMMAND,
        {"--build", native_path_string(out_dir / "build"), "--target", "vellum-factory-compile",
         "VellumGain_Core", "--parallel", "2"},
        options);
    INFO(built.stdout_output);
    INFO(built.stderr_output);
    REQUIRE_FALSE(built.timed_out);
    REQUIRE(built.exit_code == 0);
    // The view source compiled, and only in the target that links the editor
    // package, never in the audio core.
    bool view_in_package = false;
    bool view_in_core = false;
    for (const auto& entry : fs::recursive_directory_iterator(out_dir / "build")) {
        const auto path = entry.path().generic_string();
        if (path.find("vellumgain_view.cpp.o") == std::string::npos)
            continue;
        if (path.find("vellum-factory-compile.dir") != std::string::npos)
            view_in_package = true;
        if (path.find("VellumGain_Core.dir") != std::string::npos)
            view_in_core = true;
    }
    CHECK(view_in_package);
    CHECK_FALSE(view_in_core);

    const auto missing_dir = tmp.path / "VellumMissing";
    auto missing = run_create({"create", "VellumMissing", "--ui", "vellum", "--type", "effect",
                               "--output", native_path_string(missing_dir), "--no-build", "--ci"},
                              source_root());
    REQUIRE(missing.exit_code == 0);
    std::error_code remove_ec;
    fs::remove(vellum_cfg / "VellumConfig.cmake", remove_ec);
    fs::remove(vellum_cfg / "VellumConfigVersion.cmake", remove_ec);
    auto missing_configure = pulp::platform::ChildProcess::run(
        PULP_CMAKE_COMMAND,
        {"-S", native_path_string(missing_dir), "-B", native_path_string(missing_dir / "build"),
         "-DCMAKE_PREFIX_PATH=" + native_path_string(sdk),
         "-DFETCHCONTENT_TRY_FIND_PACKAGE_MODE=NEVER",
         "-DFETCHCONTENT_SOURCE_DIR_CATCH2=" PULP_CATCH2_SOURCE_DIR,
         "-DFETCHCONTENT_FULLY_DISCONNECTED=ON"},
        options);
    REQUIRE(missing_configure.exit_code != 0);
    CHECK((missing_configure.stderr_output + missing_configure.stdout_output).find("Vellum") !=
          std::string::npos);
#endif
}

TEST_CASE("pulp-cpp create --ui vellum rejects an installed SDK without Pulp::vellum",
          "[cli][create][shellout][ui-mode]") {
    if (!pulp_binary_exists())
        SKIP("pulp binary not built");
    TempDir tmp("pulp-create-ui-vellum-missing-bridge");
    const auto sdk = tmp.path / "sdk";
    write_file(sdk / "lib/cmake/Pulp/PulpConfig.cmake", "set(PACKAGE_VERSION \"1.0.0\")\n");
    ScopedEnvVar prefix("CMAKE_PREFIX_PATH", native_path_string(sdk).c_str());
    const auto out_dir = tmp.path / "MissingBridge";
    auto result = run_create({"create", "MissingBridge", "--ui", "vellum", "--output",
                              native_path_string(out_dir), "--no-build", "--ci"},
                             source_root());
    INFO(result.stdout_output);
    INFO(result.stderr_output);
    REQUIRE_FALSE(result.timed_out);
    REQUIRE(result.exit_code != 0);
    CHECK(result.stderr_output.find("Pulp SDK's optional pulp-vellum integration") !=
          std::string::npos);
    CHECK(result.stderr_output.find("Pulp::vellum") != std::string::npos);
    CHECK_FALSE(fs::exists(out_dir));
}

TEST_CASE("pulp-cpp create --ui vellum rejects an SDK exporting only Pulp::vellum-audio",
          "[cli][create][shellout][ui-mode]") {
    if (!pulp_binary_exists())
        SKIP("pulp binary not built");
    TempDir tmp("pulp-create-ui-vellum-audio-only");
    const auto sdk = tmp.path / "sdk";
    write_file(sdk / "lib/cmake/Pulp/PulpTargets.cmake",
               "# Pulp::vellum is not in this SDK\nset(_note \"Pulp::vellum\")\nif(TARGET "
               "Pulp::vellum)\nendif()\nadd_library(Pulp::vellum-audio STATIC IMPORTED)\n");
    ScopedEnvVar prefix("CMAKE_PREFIX_PATH", native_path_string(sdk).c_str());
    const auto out_dir = tmp.path / "AudioOnly";
    auto result = run_create({"create", "AudioOnly", "--ui", "vellum", "--output",
                              native_path_string(out_dir), "--no-build", "--ci"},
                             source_root());
    REQUIRE_FALSE(result.timed_out);
    REQUIRE(result.exit_code != 0);
    CHECK(result.stderr_output.find("Pulp::vellum") != std::string::npos);
    CHECK_FALSE(fs::exists(out_dir));
}
