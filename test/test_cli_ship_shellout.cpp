// Shell-out CLI behavior tests for `pulp ship`.
//
// The silent-empty-signature regression came from the CLI ship path not
// being exercised end-to-end. This file shells to the built binary for
// the non-destructive ship branches that are safe to run in CI without
// real signing material.
//
// Every test in this file goes through `cmd_ship`, which
// resolves signing config via CLI flag → env var → `~/.pulp/config.toml`
// (`tools/cli/cmd_ship.cpp:20-30`). On developer machines with
// `signing.android.keystore`, `signing.apple.identity`, or related
// env vars set, the ship code takes a different branch and the
// asserted error wording (e.g. "No Android keystore") never appears.
// The `ShipShelloutFixture` below isolates every test from user state
// by pointing `PULP_HOME` at a per-test empty directory and clearing
// the ship-related env vars; it restores prior values on teardown.

#include "support/unique_temp_dir.hpp"
#include "support/vellum_provider_fixture.hpp"
#include "test_cli_shellout_util.hpp"

#include <catch2/catch_test_macros.hpp>
#include <pulp/platform/child_process.hpp>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

using namespace pulp::platform;
namespace fs = std::filesystem;

namespace {

inline int pulp_setenv(const char* name, const char* value) {
#ifdef _WIN32
    return _putenv_s(name, value);
#else
    return ::setenv(name, value, 1);
#endif
}

inline int pulp_unsetenv(const char* name) {
#ifdef _WIN32
    return _putenv_s(name, "");
#else
    return ::unsetenv(name);
#endif
}

class ScopedEnvVar {
public:
    explicit ScopedEnvVar(const char* name) : name_(name) {
        if (const char* old = std::getenv(name)) {
            old_value_ = old;
        }
        pulp_unsetenv(name_.c_str());
    }

    ScopedEnvVar(const char* name, const std::string& value) : name_(name) {
        if (const char* old = std::getenv(name)) {
            old_value_ = old;
        }
        pulp_setenv(name_.c_str(), value.c_str());
    }

    // Re-points the variable inside the guard's lifetime, for a case that needs
    // to exercise several values. The captured original is still restored on
    // destruction, so the guarantee is unchanged.
    void set(const std::string& value) { pulp_setenv(name_.c_str(), value.c_str()); }

    ~ScopedEnvVar() {
        if (old_value_) {
            pulp_setenv(name_.c_str(), old_value_->c_str());
        } else {
            pulp_unsetenv(name_.c_str());
        }
    }

    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

private:
    std::string name_;
    std::optional<std::string> old_value_;
};

fs::path pulp_binary() {
    if (const char* env = std::getenv("PULP_CLI_PATH"); env && *env) {
        return fs::path(env);
    }
#ifdef PULP_CLI_BINARY
    // A direct run from the checkout must exercise this build's CLI, too.
    if (fs::exists(PULP_CLI_BINARY)) {
        return fs::path(PULP_CLI_BINARY);
    }
#endif
    auto build_root = fs::current_path() / "..";
    for (const auto& candidate : {
             build_root / "tools" / "cli" / "pulp-cpp",
             build_root / "tools" / "cli" / "pulp",
             build_root / "pulp",
         }) {
        if (fs::exists(candidate)) {
            return candidate;
        }
    }
    return build_root / "tools" / "cli" / "pulp-cpp";
}

bool binary_exists() { return fs::exists(pulp_binary()); }

// Timeout defaults to the shared hang guard — these cases drive codesign-heavy
// branches whose cost is host-dependent. See test_cli_shellout_util.hpp.
ProcessResult run_pulp_in(const fs::path& cwd,
                          const std::vector<std::string>& args,
                          int timeout_ms = pulp_test_cli::shellout_timeout_ms()) {
    auto bin = pulp_binary();
    ProcessOptions opts;
    opts.timeout_ms = timeout_ms;
    opts.working_directory = cwd.string();
    return ChildProcess::run(bin.string(), args, opts);
}

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

void write_signing_doctor_stub(const fs::path& root, int exit_code = 0) {
    auto scripts = root / "tools" / "scripts";
    fs::create_directories(scripts);
    auto stub = scripts / "ensure_signing_ready.sh";
    std::ofstream out(stub);
    out << "#!/usr/bin/env bash\nexit " << exit_code << "\n";
    out.close();
    fs::permissions(stub, fs::perms::owner_all | fs::perms::group_read |
                              fs::perms::others_read);
}

std::string read_text_file(const fs::path& path) {
    std::ifstream in(path);
    REQUIRE(in.good());
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

fs::path make_fake_project(std::string_view name, bool with_build_cache) {
    auto root = pulp::test::make_unique_temp_dir("pulp-ship-" + std::string(name));
    fs::create_directories(root / "core");

    {
        std::ofstream cmake(root / "CMakeLists.txt");
        cmake << "cmake_minimum_required(VERSION 3.22)\n"
              << "project(FakeShipPlugin VERSION 2.3.4)\n";
    }

    if (with_build_cache) {
        fs::create_directories(root / "build");
        std::ofstream cache(root / "build" / "CMakeCache.txt");
        cache << "CMAKE_HOME_DIRECTORY:INTERNAL=" << root.string() << "\n";
    }

    return root;
}

fs::path make_fake_bundle(const fs::path& root,
                          std::string_view format,
                          std::string_view bundle_name) {
    auto bundle = root / "build" / std::string(format) / std::string(bundle_name);
    fs::create_directories(bundle / "Contents");
    std::ofstream marker(bundle / "Contents" / "Info.plist");
    marker << "<plist><dict></dict></plist>\n";
    return bundle;
}

// Stale D15 bundles put the runtime beside the executable. Production
// bundles use the same leaf name under Contents/Frameworks.
void write_stale_vellum_runtime(const fs::path& bundle) {
    const auto runtime = bundle / "Contents" / "MacOS" / "libvellum-gpu.dylib";
    fs::create_directories(runtime.parent_path());
    std::ofstream(runtime) << "stale development runtime\n";
    REQUIRE(fs::is_regular_file(runtime));
}

void make_fake_standalone_app(const fs::path& app,
                              std::string_view executable_name) {
    fs::create_directories(app / "Contents" / "MacOS");
    {
        std::ofstream plist(app / "Contents" / "Info.plist");
        plist << "<plist><dict><key>CFBundleExecutable</key><string>"
              << executable_name << "</string></dict></plist>\n";
    }
    std::ofstream executable(app / "Contents" / "MacOS"
                             / std::string(executable_name));
    executable << "ordinary standalone fixture\n";
}

void write_ship_config(const fs::path& home, std::string_view text) {
    fs::create_directories(home);
    std::ofstream config(home / "config.toml");
    config << text;
}

// Isolate every shell-out from the developer's `~/.pulp/config.toml` and from
// any ship-related env vars they may have exported. `cmd_ship.cpp` reads
// `signing.android.*`, `signing.apple.*`, `PULP_SIGN_IDENTITY`,
// `PULP_APPLE_ID`, `PULP_TEAM_ID`, `ANDROID_STORE_PASS`, `ANDROID_KEY_PASS`
// — any of these will silently flip a test onto a different code path
// and break the asserted error wording.
//
// The fixture points `PULP_HOME` at a per-test empty directory (so
// `read_user_config_value()` finds no `config.toml`) and clears the env
// vars `cmd_ship` consults directly. `ScopedEnvVar`'s destructor
// restores prior values, leaving the developer's environment untouched.
//
// `HOME` is redirected at the same empty directory, which isolates the
// shell-outs from two pieces of host state they never mean to exercise:
//
//   1. The user keychain. `ship sign` runs the real `codesign` once per
//      discovered bundle, and a bare `codesign --sign NAME` resolves the
//      name against the *user* codesigning-identity search list. That
//      lookup is serialized machine-wide through securityd, so its cost
//      grows linearly with the number of identity searches running
//      anywhere on the host — on a shared machine running several jobs at
//      once, three lookups can take longer than a shell-out's whole
//      timeout budget. An empty `HOME` yields an empty search list, so
//      codesign reaches the same "no identity found" verdict without
//      querying securityd at all. The sign attempt, its failure, and the
//      CLI's `FAILED` report are all still exercised for real — only the
//      dependence on the host's keychain contents goes away, which also
//      stops these tests from silently depending on the machine *not*
//      owning an identity whose name matches a fixture string.
//   2. `~/.config/pulp/secrets/notary.env`, which `ship notarize` layers
//      under env/CLI values on a configured signing machine.
fs::path make_isolated_pulp_home() {
    return pulp::test::make_unique_temp_dir("pulp-ship-home");
}

struct ShipShelloutFixture {
    fs::path home_dir;
    ScopedEnvVar pulp_home;
    ScopedEnvVar user_home;
    ScopedEnvVar android_store_pass;
    ScopedEnvVar android_key_pass;
    ScopedEnvVar pulp_sign_identity;
    ScopedEnvVar pulp_apple_id;
    ScopedEnvVar pulp_team_id;
    ScopedEnvVar pulp_notary_env;
    ScopedEnvVar pulp_notary_key_path;
    ScopedEnvVar pulp_notary_key_id;
    ScopedEnvVar pulp_notary_issuer_id;

    ShipShelloutFixture()
        : home_dir(make_isolated_pulp_home()),
          pulp_home("PULP_HOME", home_dir.string()),
          user_home("HOME", home_dir.string()),
          android_store_pass("ANDROID_STORE_PASS"),
          android_key_pass("ANDROID_KEY_PASS"),
          pulp_sign_identity("PULP_SIGN_IDENTITY"),
          pulp_apple_id("PULP_APPLE_ID"),
          pulp_team_id("PULP_TEAM_ID"),
          pulp_notary_env("PULP_NOTARY_ENV"),
          pulp_notary_key_path("PULP_NOTARY_KEY_PATH"),
          pulp_notary_key_id("PULP_NOTARY_KEY_ID"),
          pulp_notary_issuer_id("PULP_NOTARY_ISSUER_ID") {}

    ~ShipShelloutFixture() {
        std::error_code ec;
        fs::remove_all(home_dir, ec);
    }

    ShipShelloutFixture(const ShipShelloutFixture&) = delete;
    ShipShelloutFixture& operator=(const ShipShelloutFixture&) = delete;
};

}  // namespace

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship default help does not require a project directory",
                 "[cli][shellout][ship]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto r = run_pulp_in(fs::temp_directory_path(), {"ship"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    REQUIRE(contains(r.stdout_output, "Subcommands:"));
    REQUIRE(contains(r.stdout_output, "check"));
    REQUIRE_FALSE(contains(r.stderr_output, "Build directory not found"));
    REQUIRE_FALSE(contains(r.stderr_output, "not in a Pulp project"));
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship sign outside a project directory errors cleanly",
                 "[cli][shellout][ship]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto r = run_pulp_in(fs::temp_directory_path(),
                         {"ship", "sign", "--identity", "fake-id"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code != 0);
    // Must not fake-succeed: before #295 was closed, similar silent
    // paths let bad CLI args write empty artifacts.
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "Pulp project"));
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship appcast outside a project errors cleanly",
                 "[cli][shellout][ship]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto r = run_pulp_in(fs::temp_directory_path(),
                         {"ship", "appcast"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code != 0);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship appcast with --output works outside a Pulp project",
                 "[cli][shellout][ship][appcast]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto dir = pulp::test::make_unique_temp_dir("pulp-appcast-consumer");
    auto feed = dir / "appcast.xml";
    auto r = run_pulp_in(dir,
        {"ship", "appcast", "--url", "https://example.com/App-1.0.0.pkg",
         "--version", "1.0.0", "--output", feed.string()});
    REQUIRE_FALSE(r.timed_out);
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE(r.exit_code == 0);
    REQUIRE(contains(read_text_file(feed), "sparkle:installationType=\"package\""));

    // Without --output it still refuses, rather than writing into a guessed root.
    auto bare = run_pulp_in(dir,
        {"ship", "appcast", "--url", "https://example.com/App-1.0.0.pkg"});
    REQUIRE(bare.exit_code != 0);
    fs::remove_all(dir);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship notarize outside a project errors cleanly",
                 "[cli][shellout][ship]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto r = run_pulp_in(fs::temp_directory_path(), {"ship", "notarize"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code != 0);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship check outside a project errors cleanly",
                 "[cli][shellout][ship]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto r = run_pulp_in(fs::temp_directory_path(), {"ship", "check"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code != 0);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship help does not require a project or build directory",
                 "[cli][shellout][ship][help]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }

    auto outside = run_pulp_in(fs::temp_directory_path(), {"ship", "--help"});
    REQUIRE_FALSE(outside.timed_out);
    REQUIRE(outside.exit_code == 0);
    REQUIRE(contains(outside.stdout_output, "Subcommands:"));
    REQUIRE(contains(outside.stdout_output, "check"));
    REQUIRE_FALSE(contains(outside.stderr_output, "Build directory not found"));
    REQUIRE_FALSE(contains(outside.stderr_output, "not in a Pulp project"));

    auto root = make_fake_project("help-no-build", false);
    auto in_project = run_pulp_in(root, {"ship"});
    REQUIRE_FALSE(in_project.timed_out);
    REQUIRE(in_project.exit_code == 0);
    REQUIRE(contains(in_project.stdout_output, "Subcommands:"));
    REQUIRE(contains(in_project.stdout_output, "check"));
    REQUIRE_FALSE(contains(in_project.stderr_output, "Build directory not found"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship package outside a project errors cleanly",
                 "[cli][shellout][ship]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto r = run_pulp_in(fs::temp_directory_path(),
                         {"ship", "package", "--version", "1.0.0"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code != 0);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship help (or default) enumerates every subcommand",
                 "[cli][shellout][ship][help]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("help", true);
    auto r = run_pulp_in(root, {"ship"});
    REQUIRE_FALSE(r.timed_out);

    REQUIRE(r.exit_code == 0);
    // Help branch reached — every shipping subcommand must be listed.
    for (const char* sub : {"sign", "notarize", "package", "appcast",
                            "check", "doctor", "auv3-xcodeproj", "release", "share"}) {
        INFO("ship help missing subcommand: " << sub);
        REQUIRE(contains(r.stdout_output, sub));
    }
    REQUIRE(contains(r.stdout_output, "--path <artifact>"));
    REQUIRE(contains(r.stdout_output, ".pkg is signed by package"));
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship rejects unknown subcommands before side effects",
                 "[cli][shellout][ship][help]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("unknown-subcommand", true);

    auto r = run_pulp_in(root, {"ship", "spaceship", "--identity", "fake-id"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 2);
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "unknown subcommand"));
    REQUIRE(contains(combined, "spaceship"));
    REQUIRE_FALSE(contains(combined, "Subcommands:"));
    REQUIRE_FALSE(contains(combined, "Signing "));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship inside project without build cache reports build guidance",
                 "[cli][shellout][ship][issue-643]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("missing-build", false);

    auto r = run_pulp_in(root, {"ship", "check"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code != 0);

    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "Build directory not found"));
    REQUIRE(contains(combined, "pulp build"));

    fs::remove_all(root);
}

// `pulp ship doctor` makes signing non-interactive. It is dispatched ABOVE the
// build-dir guard (it must work before any build exists) and shells out to
// tools/scripts/ensure_signing_ready.sh. We drop a stub script into the fake
// project so the test exercises the dispatch + arg pass-through without touching
// the real keychain or Apple.
TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship doctor runs without a build dir and shells the readiness script",
                 "[cli][shellout][ship][doctor]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("doctor-no-build", /*with_build_cache=*/false);
    auto scripts = root / "tools" / "scripts";
    fs::create_directories(scripts);
    auto stub = scripts / "ensure_signing_ready.sh";
    {
        std::ofstream out(stub);
        out << "#!/usr/bin/env bash\n"
               "echo \"DOCTOR-STUB-RAN args=$*\"\n"
               "exit 0\n";
    }
    fs::permissions(stub, fs::perms::owner_all | fs::perms::group_read |
                              fs::perms::others_read);

    auto r = run_pulp_in(root, {"ship", "doctor", "--check-online"});
    REQUIRE_FALSE(r.timed_out);
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(r.exit_code == 0);
    REQUIRE(contains(combined, "DOCTOR-STUB-RAN"));
    REQUIRE(contains(combined, "--check-online"));          // arg pass-through
    REQUIRE_FALSE(contains(combined, "Build directory not found"));  // ran above the guard

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship doctor reports a clear error when the readiness script is missing",
                 "[cli][shellout][ship][doctor]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("doctor-missing-script", /*with_build_cache=*/false);

    auto r = run_pulp_in(root, {"ship", "doctor"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    REQUIRE(contains(r.stdout_output + r.stderr_output, "missing"));
    REQUIRE(contains(r.stdout_output + r.stderr_output, "ensure_signing_ready.sh"));

    fs::remove_all(root);
}

// An SDK consumer project has pulp.toml and no core/. `pulp ship` resolves it
// as the project root and takes the signing preflight from the selected SDK's
// share/pulp/ship, since there is no Pulp checkout to take it from.
static fs::path make_fake_consumer_project(std::string_view name, bool with_build_cache) {
    auto root = pulp::test::make_unique_temp_dir("pulp-ship-consumer-" + std::string(name));
    {
        std::ofstream cmake(root / "CMakeLists.txt");
        cmake << "cmake_minimum_required(VERSION 3.24)\n"
              << "project(FakeConsumerPlugin VERSION 1.0.0)\n";
    }
    {
        std::ofstream toml(root / "pulp.toml");
        toml << "sdk_version = \"latest\"\n";
    }
    if (with_build_cache) {
        fs::create_directories(root / "build");
        std::ofstream cache(root / "build" / "CMakeCache.txt");
        cache << "CMAKE_HOME_DIRECTORY:INTERNAL=" << root.string() << "\n";
    }
    return root;
}

// An installed SDK under <pulp_home>/sdk/<version> carrying a stub preflight.
static void make_fake_installed_sdk(const fs::path& pulp_home, std::string_view version) {
    auto sdk = pulp_home / "sdk" / std::string(version);
    fs::create_directories(sdk / "lib" / "cmake" / "Pulp");
    std::ofstream(sdk / "lib" / "cmake" / "Pulp" / "PulpConfig.cmake") << "\n";
    std::ofstream(sdk / "version.txt") << version << "\n";
    auto ship_dir = sdk / "share" / "pulp" / "ship";
    fs::create_directories(ship_dir);
    auto stub = ship_dir / "ensure_signing_ready.sh";
    {
        std::ofstream out(stub);
        out << "#!/usr/bin/env bash\n"
               "echo \"SDK-DOCTOR-STUB-RAN args=$*\"\n"
               "exit 0\n";
    }
    fs::permissions(stub, fs::perms::owner_all | fs::perms::group_read | fs::perms::others_read);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship doctor in an SDK consumer project runs the SDK's preflight",
                 "[cli][shellout][ship][doctor][sdk-consumer]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    make_fake_installed_sdk(home_dir, "0.1.0");
    auto root = make_fake_consumer_project("doctor", /*with_build_cache=*/false);
    REQUIRE_FALSE(fs::exists(root / "core"));

    auto r = run_pulp_in(root, {"ship", "doctor", "--print-env"});
    REQUIRE_FALSE(r.timed_out);
    auto combined = r.stdout_output + r.stderr_output;
    INFO(combined);
    REQUIRE(r.exit_code == 0);
    REQUIRE_FALSE(contains(combined, "not in a Pulp project directory"));
    REQUIRE(contains(combined, "SDK-DOCTOR-STUB-RAN args=--print-env"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship doctor in an SDK consumer project names the SDK path it needs",
                 "[cli][shellout][ship][doctor][sdk-consumer]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    // The SDK is installed but predates the shipped preflight.
    make_fake_installed_sdk(home_dir, "0.1.0");
    fs::remove(home_dir / "sdk" / "0.1.0" / "share" / "pulp" / "ship" / "ensure_signing_ready.sh");
    auto root = make_fake_consumer_project("doctor-old-sdk", false);

    auto r = run_pulp_in(root, {"ship", "doctor"});
    REQUIRE_FALSE(r.timed_out);
    auto combined = r.stdout_output + r.stderr_output;
    INFO(combined);
    REQUIRE(r.exit_code == 1);
    REQUIRE(contains(combined, "missing"));
    REQUIRE(contains(combined,
                     (fs::path("share") / "pulp" / "ship" / "ensure_signing_ready.sh").string()));

    fs::remove_all(root);
}

#if defined(__APPLE__)
TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship package in an SDK consumer project reaches the packager",
                 "[cli][shellout][ship][package][sdk-consumer]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    make_fake_installed_sdk(home_dir, "0.1.0");
    auto root = make_fake_consumer_project("package", /*with_build_cache=*/true);

    auto r = run_pulp_in(root, {"ship", "package", "--version", "1.0.0"});
    REQUIRE_FALSE(r.timed_out);
    auto combined = r.stdout_output + r.stderr_output;
    INFO(combined);
    REQUIRE_FALSE(contains(combined, "not in a Pulp project directory"));
    REQUIRE(r.exit_code == 1);
    REQUIRE(contains(r.stderr_output, "nothing to package"));
    REQUIRE(fs::exists(root / "artifacts"));

    fs::remove_all(root);
}
#endif

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship sign in project without identity reports signing guidance",
                 "[cli][shellout][ship][issue-643][issue-901]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("missing-identity", true);
    write_signing_doctor_stub(root);

    auto r = run_pulp_in(root, {"ship", "sign"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code != 0);

    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "No signing identity specified"));
    REQUIRE(contains(combined, "pulp ship sign --identity"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship sign discovers desktop bundles via env and config identities",
                 "[cli][shellout][ship]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("sign-bundles", true);
    write_signing_doctor_stub(root);
    make_fake_bundle(root, "VST3", "FakeShipPlugin.vst3");
    make_fake_bundle(root, "CLAP", "FakeShipPlugin.clap");
    make_fake_bundle(root, "AU", "FakeShipPlugin.component");

    {
        ScopedEnvVar identity("PULP_SIGN_IDENTITY", "Developer ID Application: Env");
        auto env_sign = run_pulp_in(root, {"ship", "sign"});
        REQUIRE_FALSE(env_sign.timed_out);
        REQUIRE(env_sign.exit_code != 0);
        auto combined = env_sign.stdout_output + env_sign.stderr_output;
        REQUIRE_FALSE(contains(combined, "No signing identity specified"));
        REQUIRE(contains(combined, "Signing FakeShipPlugin.vst3"));
        REQUIRE(contains(combined, "Signing FakeShipPlugin.clap"));
        REQUIRE(contains(combined, "Signing FakeShipPlugin.component"));
        REQUIRE(contains(combined, "FAILED"));
    }

    write_ship_config(home_dir,
        "[signing.apple]\n"
        "identity = \"Developer ID Application: Config\"\n");
    auto config_sign = run_pulp_in(root, {"ship", "sign"});
    REQUIRE_FALSE(config_sign.timed_out);
    REQUIRE(config_sign.exit_code != 0);
    auto config_combined = config_sign.stdout_output + config_sign.stderr_output;
    REQUIRE_FALSE(contains(config_combined, "No signing identity specified"));
    REQUIRE(contains(config_combined, "Signing FakeShipPlugin.vst3"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship sign refuses to continue after unattended preflight failure",
                 "[cli][shellout][ship][doctor]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
#ifndef __APPLE__
    SKIP("unattended signing preflight is macOS-only");
#else
    auto root = make_fake_project("sign-preflight-failure", true);
    make_fake_bundle(root, "VST3", "MustNotSign.vst3");
    write_signing_doctor_stub(root, 23);

    ScopedEnvVar identity("PULP_SIGN_IDENTITY", "Developer ID Application: Test");
    auto result = run_pulp_in(root, {"ship", "sign"});
    REQUIRE_FALSE(result.timed_out);
    REQUIRE(result.exit_code != 0);
    auto combined = result.stdout_output + result.stderr_output;
    REQUIRE(contains(combined, "unattended signing preflight failed"));
    REQUIRE(contains(combined, "refusing to invoke codesign"));
    REQUIRE_FALSE(contains(combined, "Signing MustNotSign.vst3"));

    fs::remove_all(root);
#endif
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship validates option parser errors before side effects",
                 "[cli][shellout][ship]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("parser-errors", true);

    struct ParserCase {
        std::vector<std::string> args;
        const char* message;
    };
    std::vector<ParserCase> cases = {
        {{"ship", "sign", "--identity"}, "--identity requires a value"},
        {{"ship", "sign", "--path"}, "--path requires a value"},
        {{"ship", "sign", "--bogus"}, "unknown argument"},
        {{"ship", "package", "--version"}, "--version requires a value"},
        {{"ship", "package", "--abi"}, "--abi requires a value"},
        {{"ship", "package", "--installer-identity"}, "--installer-identity requires a value"},
        {{"ship", "package", "--bogus"}, "unknown argument"},
        {{"ship", "check", "--target"}, "--target requires a value"},
        {{"ship", "check", "--bogus"}, "unknown argument"},
        {{"ship", "appcast", "--url"}, "--url requires a value"},
        {{"ship", "appcast", "--download-url"}, "--download-url requires a value"},
        {{"ship", "appcast", "--output"}, "--output requires a value"},
        {{"ship", "appcast", "--bogus"}, "unknown argument"},
    };
#ifdef __APPLE__
    cases.insert(cases.end(), {
        {{"ship", "notarize", "--apple-id"}, "--apple-id requires a value"},
        {{"ship", "notarize", "--team-id"}, "--team-id requires a value"},
        {{"ship", "notarize", "--password"}, "--password requires a value"},
        {{"ship", "notarize", "--path"}, "--path requires a value"},
        {{"ship", "notarize", "--bogus"}, "unknown argument"},
        {{"ship", "release", "--target"}, "--target requires a value"},
        {{"ship", "release", "--identity"}, "--identity requires a value"},
        {{"ship", "release", "--apple-id"}, "--apple-id requires a value"},
        {{"ship", "release", "--team-id"}, "--team-id requires a value"},
        {{"ship", "release", "--password"}, "--password requires a value"},
        {{"ship", "release", "--version"}, "--version requires a value"},
        {{"ship", "release", "--installer-identity"}, "--installer-identity requires a value"},
        {{"ship", "share", "--identity"}, "--identity requires a value"},
        {{"ship", "share", "--version"}, "--version requires a value"},
        {{"ship", "share", "--output"}, "--output requires a value"},
        {{"ship", "share", "--entitlements"}, "--entitlements requires a value"},
        {{"ship", "share", "--bogus"}, "unknown argument"},
    });
#endif

    for (const auto& c : cases) {
        INFO("ship args under test");
        auto r = run_pulp_in(root, c.args);
        REQUIRE_FALSE(r.timed_out);
        REQUIRE(r.exit_code == 2);
        REQUIRE(contains(r.stdout_output + r.stderr_output, c.message));
        REQUIRE_FALSE(contains(r.stdout_output + r.stderr_output, "Signing "));
        REQUIRE_FALSE(contains(r.stdout_output + r.stderr_output, "Packaging "));
        REQUIRE_FALSE(contains(r.stdout_output + r.stderr_output, "Appcast written"));
    }

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship check reports desktop bundle signing status without credentials",
                 "[cli][shellout][ship]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("check-desktop", true);
    make_fake_bundle(root, "VST3", "CheckMe.vst3");
    make_fake_bundle(root, "CLAP", "CheckMe.clap");
    make_fake_bundle(root, "AU", "CheckMe.component");
    {
        std::ofstream ignored(root / "build" / "VST3" / "notes.txt");
        ignored << "not a bundle";
    }

    auto r = run_pulp_in(root, {"ship", "check"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    REQUIRE(contains(r.stdout_output, "CheckMe.vst3: unsigned"));
    REQUIRE(contains(r.stdout_output, "CheckMe.clap: unsigned"));
    REQUIRE(contains(r.stdout_output, "CheckMe.component: unsigned"));
    REQUIRE_FALSE(contains(r.stdout_output, "notes.txt"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship Android validation paths fail before external tooling",
                 "[cli][shellout][ship][android][issue-643][issue-901]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("android-validation", true);
    // PULP_HOME / ANDROID_STORE_PASS / ANDROID_KEY_PASS isolation now
    // lives on the fixture; no need to scope them locally.

    auto sign = run_pulp_in(root, {"ship", "sign", "--target", "android"});
    REQUIRE_FALSE(sign.timed_out);
    REQUIRE(sign.exit_code != 0);
    REQUIRE(contains(sign.stdout_output + sign.stderr_output, "No Android keystore"));

    auto check = run_pulp_in(root, {"ship", "check", "--target", "android"});
    REQUIRE_FALSE(check.timed_out);
    REQUIRE(check.exit_code != 0);
    REQUIRE(contains(check.stdout_output + check.stderr_output, "No artifacts/ directory"));

    auto conflicting = run_pulp_in(root,
        {"ship", "package", "--target", "android", "--apk-only", "--aab-only"});
    REQUIRE_FALSE(conflicting.timed_out);
    REQUIRE(conflicting.exit_code != 0);
    REQUIRE(contains(conflicting.stdout_output + conflicting.stderr_output,
                     "mutually exclusive"));

    auto missing_android = run_pulp_in(root, {"ship", "package", "--target", "android"});
    REQUIRE_FALSE(missing_android.timed_out);
    REQUIRE(missing_android.exit_code != 0);
    REQUIRE(contains(missing_android.stdout_output + missing_android.stderr_output,
                     "No android/ project found"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship appcast uses safe defaults and preserves existing invalid feed fallback",
                 "[cli][shellout][ship][appcast]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("appcast-defaults", true);
    auto feed = root / "artifacts" / "defaults.xml";
    fs::create_directories(feed.parent_path());
    {
        std::ofstream existing(feed);
        existing << "<rss><not-an-appcast></rss>";
    }

    auto r = run_pulp_in(root,
        {"ship", "appcast",
         "--url", "https://example.com/FakeShipPlugin-default.pkg",
         "--output", feed.string()});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    REQUIRE(contains(r.stdout_output, "(1 items)"));

    auto xml = read_text_file(feed);
    REQUIRE(contains(xml, "Plugin Updates"));
    REQUIRE(contains(xml, "Version 0.1.0"));
    REQUIRE(contains(xml, "https://example.com/FakeShipPlugin-default.pkg"));
    REQUIRE_FALSE(contains(xml, "not-an-appcast"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship appcast writes local feed and rejects remote signing",
                 "[cli][shellout][ship][appcast][issue-643]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("appcast", true);
    auto feed = root / "artifacts" / "updates.xml";

    auto write = run_pulp_in(root,
        {"ship", "appcast",
         "--url", "https://example.com/FakeShipPlugin-2.3.4.pkg",
         "--version", "2.3.4",
         "--notes", "coverage tranche",
         "--title", "Fake Ship Updates",
         "--output", feed.string()});
    REQUIRE_FALSE(write.timed_out);
    REQUIRE(write.exit_code == 0);
    REQUIRE(fs::exists(feed));

    std::ifstream in(feed);
    std::string xml((std::istreambuf_iterator<char>(in)),
                    std::istreambuf_iterator<char>());
    REQUIRE(contains(xml, "Fake Ship Updates"));
    REQUIRE(contains(xml, "2.3.4"));
    REQUIRE(contains(xml, "https://example.com/FakeShipPlugin-2.3.4.pkg"));

    auto bare_output = run_pulp_in(root,
        {"ship", "appcast",
         "--url", "https://example.com/FakeShipPlugin-2.3.5.pkg",
         "--version", "2.3.5",
         "--output", "appcast.xml"});
    REQUIRE_FALSE(bare_output.timed_out);
    REQUIRE(bare_output.exit_code == 0);
    REQUIRE(fs::exists(root / "appcast.xml"));

    auto remote_sign = run_pulp_in(root,
        {"ship", "appcast",
         "--url", "https://example.com/FakeShipPlugin-2.3.6.pkg",
         "--version", "2.3.6",
         "--sign-key", "not-a-real-key"});
    REQUIRE_FALSE(remote_sign.timed_out);
    REQUIRE(remote_sign.exit_code != 0);
    REQUIRE(contains(remote_sign.stdout_output + remote_sign.stderr_output,
                     "--sign-key requires a local file path"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship appcast appends local artifact metadata",
                 "[cli][shellout][ship][appcast]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("appcast-local", true);
    auto feed = root / "artifacts" / "updates.xml";
    auto artifact = root / "artifacts" / "FakeShipPlugin-3.0.0.pkg";
    fs::create_directories(artifact.parent_path());
    {
        std::ofstream out(artifact, std::ios::binary);
        out << "pkgdata";
    }
    REQUIRE(fs::file_size(artifact) == 7);

    auto first = run_pulp_in(root,
        {"ship", "appcast",
         "--url", artifact.string(),
         "--download-url", "https://example.com/FakeShipPlugin-3.0.0.pkg",
         "--version", "3.0.0",
         "--notes", "local artifact",
         "--title", "Local Feed",
         "--min-os", "14.0",
         "--output", feed.string()});
    REQUIRE_FALSE(first.timed_out);
    REQUIRE(first.exit_code == 0);
    REQUIRE(contains(first.stdout_output, "(1 items)"));
    REQUIRE(fs::exists(feed));

    auto first_xml = read_text_file(feed);
    REQUIRE(contains(first_xml, "Local Feed"));
    REQUIRE(contains(first_xml, "Version 3.0.0"));
    REQUIRE(contains(first_xml, "<sparkle:shortVersionString>3.0.0</sparkle:shortVersionString>"));
    REQUIRE(contains(first_xml, "<p>local artifact</p>"));
    REQUIRE(contains(first_xml, "<sparkle:minimumSystemVersion>14.0</sparkle:minimumSystemVersion>"));
    REQUIRE(contains(first_xml, "length=\"7\""));
    REQUIRE(contains(first_xml, "https://example.com/FakeShipPlugin-3.0.0.pkg"));
    REQUIRE_FALSE(contains(first_xml, artifact.string()));
    REQUIRE_FALSE(contains(first_xml, "sparkle:edSignature"));

    constexpr const char* kZeroSeedB64 =
        "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=";
    auto signed_item = run_pulp_in(root,
        {"ship", "appcast",
         "--url", artifact.string(),
         "--download-url", "https://example.com/FakeShipPlugin-3.0.1.pkg",
         "--version", "3.0.1",
         "--sign-key", kZeroSeedB64,
         "--output", feed.string()});
    REQUIRE_FALSE(signed_item.timed_out);
    REQUIRE(signed_item.exit_code == 0);
    REQUIRE(contains(signed_item.stdout_output, "(2 items)"));

    auto signed_xml = read_text_file(feed);
    auto signed_start = signed_xml.find("Version 3.0.1");
    REQUIRE(signed_start != std::string::npos);
    auto signed_end = signed_xml.find("</item>", signed_start);
    REQUIRE(signed_end != std::string::npos);
    auto signed_block = signed_xml.substr(signed_start,
                                          signed_end - signed_start);
    REQUIRE(contains(signed_block, "https://example.com/FakeShipPlugin-3.0.1.pkg"));
    REQUIRE(contains(signed_block, "length=\"7\""));
    REQUIRE(contains(signed_block, "sparkle:edSignature=\""));
    REQUIRE_FALSE(contains(signed_block, "sparkle:edSignature=\"\""));
    REQUIRE_FALSE(contains(signed_block, artifact.string()));

    auto second = run_pulp_in(root,
        {"ship", "appcast",
         "--url", "https://example.com/FakeShipPlugin-3.1.0.pkg",
         "--version", "3.1.0",
         "--notes", "remote artifact",
         "--output", feed.string()});
    REQUIRE_FALSE(second.timed_out);
    REQUIRE(second.exit_code == 0);
    REQUIRE(contains(second.stdout_output, "(3 items)"));

    auto second_xml = read_text_file(feed);
    REQUIRE(contains(second_xml, "Version 3.1.0"));
    REQUIRE(contains(second_xml, "Version 3.0.1"));
    REQUIRE(contains(second_xml, "Version 3.0.0"));
    REQUIRE(second_xml.find("Version 3.1.0") < second_xml.find("Version 3.0.0"));
    REQUIRE(contains(second_xml, "https://example.com/FakeShipPlugin-3.1.0.pkg"));
    REQUIRE(contains(second_xml, "https://example.com/FakeShipPlugin-3.0.1.pkg"));
    REQUIRE(contains(second_xml, "https://example.com/FakeShipPlugin-3.0.0.pkg"));
    REQUIRE_FALSE(contains(second_xml, artifact.string()));
    REQUIRE(contains(second_xml, "length=\"0\""));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship appcast writes a Sparkle 2 package item from a key file",
                 "[cli][shellout][ship][appcast][sparkle]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("appcast-sparkle2", true);
    auto artifacts = root / "artifacts";
    fs::create_directories(artifacts);
    auto artifact = artifacts / "Fake-1.0.7.pkg";
    { std::ofstream out(artifact, std::ios::binary); out << "pkgdata"; }
    auto notes = artifacts / "notes.html";
    { std::ofstream out(notes); out << "<style>body{color:#eee}</style><h2>What&#39;s new</h2>"; }
    auto key = artifacts / "ed25519.key";
    // Zero seed, with the trailing newline generate_keys -x writes.
    { std::ofstream out(key); out << "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=\n"; }
    auto feed = artifacts / "appcast.xml";

    auto r = run_pulp_in(root,
        {"ship", "appcast",
         "--url", artifact.string(),
         "--download-url", "https://example.com/v1.0.7/Fake-1.0.7.pkg",
         "--version", "1.0.7",
         "--build-number", "1.0.7",
         "--sign-key-file", key.string(),
         "--notes-html-file", notes.string(),
         "--full-release-notes-url", "https://example.com/releases/tag/v1.0.7",
         "--pub-date", "Fri, 02 Oct 2026 12:00:00 +0000",
         "--min-os", "13.0",
         "--output", feed.string()});
    REQUIRE_FALSE(r.timed_out);
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE(r.exit_code == 0);
    auto xml = read_text_file(feed);
    REQUIRE(contains(xml, "sparkle:installationType=\"package\""));
    REQUIRE(contains(xml, "<sparkle:version>1.0.7</sparkle:version>"));
    REQUIRE(contains(xml, "<![CDATA[<style>body{color:#eee}</style><h2>What&#39;s new</h2>]]>"));
    REQUIRE(contains(xml, "<sparkle:fullReleaseNotesLink>https://example.com/releases/tag/v1.0.7"));
    REQUIRE(contains(xml, "<pubDate>Fri, 02 Oct 2026 12:00:00 +0000</pubDate>"));
    REQUIRE(contains(xml, "sparkle:edSignature=\""));
    REQUIRE_FALSE(contains(xml, "sparkle:edSignature=\"\""));
    // The key never leaks into the feed.
    REQUIRE_FALSE(contains(xml, "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA="));

    // Re-running the same version replaces the entry instead of duplicating it.
    auto again = run_pulp_in(root,
        {"ship", "appcast", "--url", artifact.string(),
         "--download-url", "https://example.com/v1.0.7/Fake-1.0.7.pkg",
         "--version", "1.0.7", "--output", feed.string()});
    REQUIRE(again.exit_code == 0);
    REQUIRE(contains(again.stdout_output, "(1 items)"));

    // An older build than one the feed already offers is refused.
    auto older = run_pulp_in(root,
        {"ship", "appcast", "--url", "https://example.com/Fake-1.0.6.pkg",
         "--version", "1.0.6", "--output", feed.string()});
    REQUIRE(older.exit_code != 0);
    REQUIRE(contains(older.stdout_output + older.stderr_output, "is not newer than"));

    // A separate channel orders independently of the default channel.
    auto beta = run_pulp_in(root,
        {"ship", "appcast", "--url", "https://example.com/Fake-1.0.6.1.zip",
         "--version", "1.0.6.1", "--channel", "beta", "--output", feed.string()});
    REQUIRE(beta.exit_code == 0);
    auto beta_xml = read_text_file(feed);
    REQUIRE(contains(beta_xml, "<sparkle:channel>beta</sparkle:channel>"));

    // Mutually exclusive inputs and bad enum values fail fast.
    auto both = run_pulp_in(root,
        {"ship", "appcast", "--url", artifact.string(), "--version", "1.0.8",
         "--sign-key", "x", "--sign-key-file", key.string(), "--output", feed.string()});
    REQUIRE(both.exit_code == 2);
    auto bad_type = run_pulp_in(root,
        {"ship", "appcast", "--url", artifact.string(), "--version", "1.0.8",
         "--installation-type", "interactive", "--output", feed.string()});
    REQUIRE(bad_type.exit_code == 2);
    auto missing_key = run_pulp_in(root,
        {"ship", "appcast", "--url", artifact.string(), "--version", "1.0.8",
         "--sign-key-file", (artifacts / "nope.key").string(), "--output", feed.string()});
    REQUIRE(missing_key.exit_code != 0);
    REQUIRE(contains(missing_key.stdout_output + missing_key.stderr_output,
                     "cannot read --sign-key-file"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship appcast fails closed on invalid local signing keys",
                 "[cli][shellout][ship][appcast]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("appcast-bad-sign", true);
    auto artifact = root / "artifacts" / "FakeShipPlugin-4.0.0.pkg";
    auto feed = root / "artifacts" / "signed.xml";
    fs::create_directories(artifact.parent_path());
    {
        std::ofstream out(artifact, std::ios::binary);
        out << "pkgdata";
    }
    REQUIRE(fs::file_size(artifact) == 7);

    auto bad_sign = run_pulp_in(root,
        {"ship", "appcast",
         "--url", artifact.string(),
         "--version", "4.0.0",
         "--sign-key", "not-base64",
         "--output", feed.string()});
    REQUIRE_FALSE(bad_sign.timed_out);
    REQUIRE(bad_sign.exit_code != 0);
    REQUIRE(contains(bad_sign.stdout_output + bad_sign.stderr_output,
                     "Ed25519 signing failed"));
    REQUIRE_FALSE(fs::exists(feed));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship android check tolerates empty artifacts directory",
                 "[cli][shellout][ship][android]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("android-empty-artifacts", true);
    fs::create_directories(root / "artifacts");
    {
        std::ofstream out(root / "artifacts" / "readme.txt");
        out << "not an Android artifact";
    }

    auto r = run_pulp_in(root, {"ship", "check", "--target", "android"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    REQUIRE(r.stdout_output.find("readme.txt") == std::string::npos);
    REQUIRE(r.stderr_output.empty());

    fs::remove_all(root);
}

#if defined(__APPLE__)
TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship package with no plugin bundles reports zero artifacts",
                 "[cli][shellout][ship][package]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("package-empty", true);

    auto r = run_pulp_in(root, {"ship", "package", "--version", "9.9.9"});
    REQUIRE_FALSE(r.timed_out);
    // Nothing to package is a failed `package`, as on Linux: `release` and
    // scripts read the exit code, not the summary line.
    REQUIRE(r.exit_code == 1);
    REQUIRE(contains(r.stdout_output, "Created 0 .pkg and 0 .dmg artifacts"));
    REQUIRE(contains(r.stderr_output, "nothing to package"));
    REQUIRE(fs::exists(root / "artifacts"));
    REQUIRE(fs::is_empty(root / "artifacts"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship package exits non-zero when the combined installer fails",
                 "[cli][shellout][ship][package]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("package-combined-fails", true);
    make_fake_bundle(root, "VST3", "FakeShipPlugin.vst3");
    make_fake_bundle(root, "CLAP", "FakeShipPlugin.clap");

    // HOME is the fixture's empty directory, so no installer identity by this
    // name can exist and productbuild's signing step must fail.
    auto r = run_pulp_in(root, {"ship", "package", "--version", "9.9.9", "--installer-identity",
                                "Developer ID Installer: Pulp Fixture Nobody (0000000000)"});
    REQUIRE_FALSE(r.timed_out);
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE(r.exit_code == 1);
    REQUIRE(contains(r.stderr_output, "FAILED to create combined installer"));
    REQUIRE(contains(r.stderr_output, "installer(s) failed to build"));
    REQUIRE(contains(r.stdout_output, "Created 0 .pkg and 0 .dmg artifacts"));

    fs::remove_all(root);
}

#if defined(PULP_SHIP_STRIP_FIXTURE)
namespace {

fs::path make_module_bundle(const fs::path& root, std::string_view format, std::string_view name,
                            std::string_view ext) {
    auto bundle = root / "build" / std::string(format) / (std::string(name) + std::string(ext));
    fs::create_directories(bundle / "Contents" / "MacOS");
    {
        std::ofstream plist(bundle / "Contents" / "Info.plist");
        plist << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
              << "<plist version=\"1.0\"><dict>"
              << "<key>CFBundleExecutable</key><string>" << name << "</string>"
              << "<key>CFBundleIdentifier</key><string>com.pulp.test." << name << "</string>"
              << "<key>CFBundlePackageType</key><string>BNDL</string>"
              << "<key>CFBundleVersion</key><string>1.0.0</string>"
              << "</dict></plist>\n";
    }
    fs::copy_file(PULP_SHIP_STRIP_FIXTURE, bundle / "Contents" / "MacOS" / std::string(name),
                  fs::copy_options::overwrite_existing);
    return bundle;
}

// nm lists a local text symbol with a lower-case "t".
bool has_local_fixture_symbol(const fs::path& binary) {
    auto r = ChildProcess::run("/usr/bin/nm", {binary.string()}, ProcessOptions{});
    std::istringstream lines(r.stdout_output);
    for (std::string line; std::getline(lines, line);) {
        if (contains(line, " t ") && contains(line, "pulp_ship_strip_fixture_local"))
            return true;
    }
    return false;
}

fs::path packaged_binary(const fs::path& pkg, const fs::path& out, std::string_view name) {
    auto r = ChildProcess::run("/usr/sbin/pkgutil", {"--expand-full", pkg.string(), out.string()},
                               ProcessOptions{});
    REQUIRE(r.exit_code == 0);
    const auto suffix = fs::path("Contents") / "MacOS" / std::string(name);
    for (const auto& entry : fs::recursive_directory_iterator(out)) {
        const auto& p = entry.path();
        if (p.filename() == std::string(name) && p.parent_path().filename() == "MacOS" &&
            entry.is_regular_file())
            return p;
    }
    FAIL("no packaged " << suffix.string() << " under " << out.string());
    return {};
}

} // namespace

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship package strips local symbols from the shipped copy only",
                 "[cli][shellout][ship][package][strip]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("package-strip", true);
    auto bundle = make_module_bundle(root, "CLAP", "StripMe", ".clap");
    const auto build_binary = bundle / "Contents" / "MacOS" / "StripMe";
    // Control: the fixture really carries the local symbol the case looks for.
    REQUIRE(has_local_fixture_symbol(build_binary));
    // codesign embeds entitlements only in an executable's signature, not in a
    // loadable module's, so a second bundle carries a copy of an executable
    // to tell whether re-signing the stripped copy keeps them.
    auto entitled = make_module_bundle(root, "CLAP", "EntMe", ".clap");
    const auto entitled_binary = entitled / "Contents" / "MacOS" / "EntMe";
    fs::copy_file("/usr/bin/true", entitled_binary, fs::copy_options::overwrite_existing);
    // Sign it with an entitlement, as `pulp ship sign` would.
    const auto entitlements_plist = root / "fixture.entitlements";
    {
        std::ofstream ent(entitlements_plist);
        ent << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            << "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
               "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            << "<plist version=\"1.0\"><dict>"
            << "<key>com.apple.security.cs.disable-library-validation</key><true/>"
            << "</dict></plist>\n";
    }
    REQUIRE(ChildProcess::run("/usr/bin/codesign",
                              {"--force", "--sign", "-", "--entitlements",
                               entitlements_plist.string(), entitled.string()},
                              ProcessOptions{})
                .exit_code == 0);
    auto entitlements_of = [](const fs::path& signed_bundle) {
        auto e = ChildProcess::run("/usr/bin/codesign",
                                   {"-d", "--entitlements", "-", "--xml", signed_bundle.string()},
                                   ProcessOptions{});
        REQUIRE(e.exit_code == 0);
        return e.stdout_output;
    };
    const auto original_entitlements = entitlements_of(entitled);
    REQUIRE(contains(original_entitlements, "disable-library-validation"));

    auto r = run_pulp_in(root, {"ship", "package", "--version", "1.0.0", "--separate"});
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    REQUIRE(contains(r.stdout_output, "stripped local symbols from StripMe.clap"));

    const auto pkg = root / "artifacts" / "StripMe-CLAP-1.0.0.pkg";
    REQUIRE(fs::exists(pkg));
    const auto shipped = packaged_binary(pkg, root / "expanded", "StripMe");
    CHECK_FALSE(has_local_fixture_symbol(shipped));
    // The build output keeps its symbols for debugging and nm-based checks.
    CHECK(has_local_fixture_symbol(build_binary));
    // A dSYM of the unstripped executable is written before stripping: it
    // keeps the local symbol under the UUID the shipped binary carries, so a
    // crash report from the shipped copy still symbolicates.
    const auto dsym = root / "artifacts" / "symbols" / "CLAP" / "StripMe.clap.dSYM";
    const auto dsym_binary = dsym / "Contents" / "Resources" / "DWARF" / "StripMe";
    REQUIRE(fs::is_regular_file(dsym_binary));
    CHECK(has_local_fixture_symbol(dsym_binary));
    auto uuid_of = [](const fs::path& binary) {
        auto u = ChildProcess::run("/usr/bin/xcrun", {"dwarfdump", "--uuid", binary.string()},
                                   ProcessOptions{});
        REQUIRE(u.exit_code == 0);
        const auto at = u.stdout_output.find("UUID: ");
        REQUIRE(at != std::string::npos);
        return u.stdout_output.substr(at + 6, 36);
    };
    CHECK(uuid_of(dsym_binary) == uuid_of(shipped));
    // Re-signing the stripped copy keeps the original's entitlements.
    REQUIRE(contains(r.stdout_output, "stripped local symbols from EntMe.clap"));
    const auto shipped_entitled = packaged_binary(root / "artifacts" / "EntMe-CLAP-1.0.0.pkg",
                                                  root / "expanded-ent", "EntMe");
    CHECK(entitlements_of(shipped_entitled.parent_path().parent_path().parent_path()) ==
          original_entitlements);
    // The stripped copy carries a valid (ad hoc) signature, so it still loads.
    auto verify = ChildProcess::run(
        "/usr/bin/codesign",
        {"--verify", shipped.parent_path().parent_path().parent_path().string()}, ProcessOptions{});
    CHECK(verify.exit_code == 0);

    auto kept = run_pulp_in(
        root, {"ship", "package", "--version", "1.0.1", "--separate", "--keep-symbols"});
    REQUIRE(kept.exit_code == 0);
    const auto kept_binary = packaged_binary(root / "artifacts" / "StripMe-CLAP-1.0.1.pkg",
                                             root / "expanded-kept", "StripMe");
    CHECK(has_local_fixture_symbol(kept_binary));

    fs::remove_all(root);
}
#endif
#elif defined(__linux__)
TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship package on Linux with no plugin bundles reports missing plugins",
                 "[cli][shellout][ship][package][linux-package]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("package-empty-linux", true);

    auto r = run_pulp_in(root, {"ship", "package", "--version", "9.9.9"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    REQUIRE(contains(r.stdout_output + r.stderr_output,
                     "no VST3/CLAP/LV2 plugins found"));
    REQUIRE(fs::exists(root / "artifacts"));
    REQUIRE(fs::is_empty(root / "artifacts"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship package on Linux scans selected plugin bytes before packaging",
                 "[cli][shellout][ship][package][linux-package][artifact-scan]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }

    auto make_scannable_linux_project = [](std::string_view name) {
        auto root = make_fake_project(name, true);
        {
            std::ofstream cache(root / "build" / "CMakeCache.txt", std::ios::app);
            cache << "PULP_TRACING:BOOL=OFF\nPULP_DEV_BUILD:BOOL=OFF\n";
        }
        fs::create_directories(root / "tools" / "cmake");
        for (const char* file :
             {"PulpReleaseArtifactScan.cmake", "release_artifact_forbidden.json"})
            fs::copy_file(fs::path(PULP_SOURCE_DIR) / "tools" / "cmake" / file,
                          root / "tools" / "cmake" / file, fs::copy_options::overwrite_existing);
        return root;
    };
    auto plant_linux_marker = [](const fs::path& bundle, std::string_view marker) {
        const auto executable = bundle / "Contents" / "plugin";
        std::error_code ec;
        fs::copy_file("/bin/true", executable, fs::copy_options::overwrite_existing, ec);
        REQUIRE_FALSE(ec);
        std::ofstream out(executable, std::ios::binary | std::ios::app);
        REQUIRE(out.good());
        out << "\n" << marker << "\n";
    };

    auto dirty = make_scannable_linux_project("package-linux-artifact-scan-dirty");
    auto dirty_bundle = make_fake_bundle(dirty, "VST3", "Leaky.vst3");
    plant_linux_marker(dirty_bundle, "PULP_SKP_CAPTURE_DIR");
    auto refused = run_pulp_in(dirty, {"ship", "package", "--version", "1.0.0"}, 60000);
    INFO(refused.stdout_output << refused.stderr_output);
    REQUIRE_FALSE(refused.timed_out);
    REQUIRE(refused.exit_code == 1);
    REQUIRE(contains(refused.stderr_output, "forbidden release marker"));
    REQUIRE(fs::is_empty(dirty / "artifacts"));
    fs::remove_all(dirty);

    auto clean = make_scannable_linux_project("package-linux-artifact-scan-clean");
    make_fake_bundle(clean, "VST3", "Clean.vst3");
    auto packaged = run_pulp_in(clean, {"ship", "package", "--version", "1.0.0"}, 60000);
    INFO(packaged.stdout_output << packaged.stderr_output);
    REQUIRE_FALSE(packaged.timed_out);
    REQUIRE(packaged.exit_code == 0);
    fs::remove_all(clean);

    auto overridden = make_scannable_linux_project("package-linux-artifact-scan-override");
    auto override_bundle = make_fake_bundle(overridden, "VST3", "Leaky.vst3");
    plant_linux_marker(override_bundle, "PULP_SKP_CAPTURE_DIR");
    auto bypassed = run_pulp_in(
        overridden, {"ship", "package", "--version", "1.0.0", "--skip-artifact-scan"}, 60000);
    INFO(bypassed.stdout_output << bypassed.stderr_output);
    REQUIRE_FALSE(bypassed.timed_out);
    REQUIRE(bypassed.exit_code == 0);
    fs::remove_all(overridden);
}

TEST_CASE_METHOD(
    ShipShelloutFixture,
    "pulp ship package on Linux scans and ships the same bundles with and without --product",
    "[cli][shellout][ship][package][linux-package][artifact-scan][linux-product]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }

    auto make_project = [](std::string_view name) {
        auto root = make_fake_project(name, true);
        {
            std::ofstream cache(root / "build" / "CMakeCache.txt", std::ios::app);
            cache << "PULP_TRACING:BOOL=OFF\nPULP_DEV_BUILD:BOOL=OFF\n";
        }
        fs::create_directories(root / "tools" / "cmake");
        for (const char* file :
             {"PulpReleaseArtifactScan.cmake", "release_artifact_forbidden.json"})
            fs::copy_file(fs::path(PULP_SOURCE_DIR) / "tools" / "cmake" / file,
                          root / "tools" / "cmake" / file, fs::copy_options::overwrite_existing);
        return root;
    };
    auto plant = [](const fs::path& bundle) {
        const auto executable = bundle / "Contents" / "plugin";
        std::error_code ec;
        fs::copy_file("/bin/true", executable, fs::copy_options::overwrite_existing, ec);
        REQUIRE_FALSE(ec);
        std::ofstream out(executable, std::ios::binary | std::ios::app);
        REQUIRE(out.good());
        out << "\nPULP_SKP_CAPTURE_DIR\n";
    };
    // Names of the files inside the produced package, whichever packager ran.
    auto package_listing = [](const fs::path& artifacts) {
        for (const auto& entry : fs::directory_iterator(artifacts)) {
            const auto path = entry.path().string();
            const auto cmd = entry.path().extension() == ".deb" ? "dpkg-deb -c '" + path + "'"
                                                                : "tar tzf '" + path + "'";
            return pulp::platform::exec("/bin/sh", {"-c", cmd}, 60000).stdout_output;
        }
        return std::string{};
    };

    // Filtered: the forbidden marker sits in a bundle --product did NOT select.
    // The package must either be refused or must not carry that bundle.
    auto filtered = make_project("package-linux-product-filter");
    make_fake_bundle(filtered, "VST3", "Chosen.vst3");
    plant(make_fake_bundle(filtered, "VST3", "Leaky.vst3"));
    auto narrowed = run_pulp_in(
        filtered, {"ship", "package", "--version", "1.0.0", "--product", "Chosen"}, 60000);
    INFO(narrowed.stdout_output << narrowed.stderr_output);
    REQUIRE_FALSE(narrowed.timed_out);
    if (narrowed.exit_code == 0) {
        const auto listing = package_listing(filtered / "artifacts");
        REQUIRE(contains(listing, "Chosen.vst3"));
        REQUIRE_FALSE(contains(listing, "Leaky"));
    } else {
        REQUIRE(contains(narrowed.stderr_output, "forbidden release marker"));
        REQUIRE(fs::is_empty(filtered / "artifacts"));
    }
    fs::remove_all(filtered);

    // A --product that matches no bundle is a clear error, not an empty package.
    auto nomatch = make_project("package-linux-product-nomatch");
    make_fake_bundle(nomatch, "VST3", "Chosen.vst3");
    auto missing = run_pulp_in(
        nomatch, {"ship", "package", "--version", "1.0.0", "--product", "Absent"}, 60000);
    INFO(missing.stdout_output << missing.stderr_output);
    REQUIRE_FALSE(missing.timed_out);
    REQUIRE(missing.exit_code == 1);
    REQUIRE(contains(missing.stderr_output, "no VST3/CLAP/LV2 plugins found"));
    REQUIRE(fs::is_empty(nomatch / "artifacts"));
    fs::remove_all(nomatch);

    // Filtered, marker in the selected bundle: refused.
    auto selected = make_project("package-linux-product-selected");
    plant(make_fake_bundle(selected, "VST3", "Chosen.vst3"));
    make_fake_bundle(selected, "VST3", "Other.vst3");
    auto refused = run_pulp_in(
        selected, {"ship", "package", "--version", "1.0.0", "--product", "Chosen"}, 60000);
    INFO(refused.stdout_output << refused.stderr_output);
    REQUIRE_FALSE(refused.timed_out);
    REQUIRE(refused.exit_code == 1);
    REQUIRE(contains(refused.stderr_output, "forbidden release marker"));
    REQUIRE(fs::is_empty(selected / "artifacts"));
    fs::remove_all(selected);

    // Unfiltered: a marker in any one of several bundles is refused.
    auto unfiltered = make_project("package-linux-unfiltered-multi");
    make_fake_bundle(unfiltered, "VST3", "Clean.vst3");
    plant(make_fake_bundle(unfiltered, "VST3", "Leaky.vst3"));
    auto all_refused = run_pulp_in(unfiltered, {"ship", "package", "--version", "1.0.0"}, 60000);
    INFO(all_refused.stdout_output << all_refused.stderr_output);
    REQUIRE_FALSE(all_refused.timed_out);
    REQUIRE(all_refused.exit_code == 1);
    REQUIRE(contains(all_refused.stderr_output, "forbidden release marker"));
    REQUIRE(fs::is_empty(unfiltered / "artifacts"));

    // Override control on the same tree: ships when the scan is explicitly skipped.
    auto bypassed = run_pulp_in(
        unfiltered, {"ship", "package", "--version", "1.0.0", "--skip-artifact-scan"}, 60000);
    INFO(bypassed.stdout_output << bypassed.stderr_output);
    REQUIRE_FALSE(bypassed.timed_out);
    REQUIRE(bypassed.exit_code == 0);
    fs::remove_all(unfiltered);
}
#endif

// macOS authoring item 7.5: per-artifact .pkg / .dmg
// selection. The parser-level checks belong here next to the other
// `ship package` arg cases; real codesign + pkgbuild integration
// runs on the self-hosted Mac runner.
TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship package rejects mutually-exclusive --pkg + --dmg",
                 "[cli][shellout][ship][package][macos-7.5]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("pkg-vs-dmg", true);

    auto r = run_pulp_in(root,
        {"ship", "package", "--version", "1.0.0", "--pkg", "--dmg"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code != 0);
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "mutually exclusive"));

    fs::remove_all(root);
}

// macOS authoring item 7.4: `pulp ship release` orchestrates
// sign → package → notarize → staple as one command. The shellout
// covers argv parsing and the macOS-only guard; the real signing /
// notarization round-trip lives on the self-hosted Mac runner because
// it needs Apple credentials.
TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship release argv parsing surfaces flag errors before side effects",
                 "[cli][shellout][ship][release][macos-7.4]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("release-parse", true);

    // Unknown flag — must fail with exit 2 before any pkgbuild invocation.
    auto bogus = run_pulp_in(root, {"ship", "release", "--bogus"});
    REQUIRE_FALSE(bogus.timed_out);
    REQUIRE(bogus.exit_code != 0);
    auto bogus_combined = bogus.stdout_output + bogus.stderr_output;
    REQUIRE(contains(bogus_combined, "unknown argument"));

    // --pkg and --dmg are mutually exclusive at the release level too.
    auto conflict = run_pulp_in(root,
        {"ship", "release", "--target", "macos", "--pkg", "--dmg"});
    REQUIRE_FALSE(conflict.timed_out);
    REQUIRE(conflict.exit_code != 0);
    REQUIRE(contains(conflict.stdout_output + conflict.stderr_output,
                     "mutually exclusive"));

    // Unsupported --target → fail loudly. Only macos is wired for now.
    auto unsupported = run_pulp_in(root,
        {"ship", "release", "--target", "windows"});
    REQUIRE_FALSE(unsupported.timed_out);
    REQUIRE(unsupported.exit_code != 0);

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship release aborts before later stages when signing fails",
                 "[cli][shellout][ship][release][macos-7.4]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("release-sign-fail", true);

    auto r = run_pulp_in(root,
        {"ship", "release", "--target", "macos",
         "--identity", "Developer ID Application: Missing",
         "--skip-package", "--skip-notarize"});
    REQUIRE_FALSE(r.timed_out);
    auto combined = r.stdout_output + r.stderr_output;
#ifdef __APPLE__
    REQUIRE(r.exit_code != 0);
    REQUIRE(contains(combined, "Stage 1/4"));
    REQUIRE(contains(combined, "No plugin bundles found"));
    REQUIRE(contains(combined, "sign stage failed"));
    REQUIRE_FALSE(contains(combined, "Stage 2/4"));
#else
    REQUIRE(r.exit_code != 0);
    REQUIRE(contains(combined, "macOS"));
#endif

    fs::remove_all(root);
}

// Item 7.4 acceptance: when sign + notarize stages can be skipped, the
// `release` orchestration completes without Apple credentials so CI
// can verify the wiring even on hosts that have no signing identity.
// We don't have built plugin bundles in this fake project, so we use
// --skip-sign and --skip-package as well to confirm the orchestration
// short-circuits cleanly. The real e2e runs on the Mac runner.
TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship release --skip-{sign,package,notarize} runs orchestration to clean exit",
                 "[cli][shellout][ship][release][macos-7.4]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("release-skip-all", true);

    auto r = run_pulp_in(root, {"ship", "release", "--target", "macos",
                                "--skip-sign", "--skip-package",
                                "--skip-notarize"});
    REQUIRE_FALSE(r.timed_out);
    // On macOS this should succeed; on non-Apple the orchestration
    // refuses with a clear error. Either is acceptable here — we just
    // need to confirm the argv was parsed and the stages were reached.
    auto combined = r.stdout_output + r.stderr_output;
#ifdef __APPLE__
    REQUIRE(r.exit_code == 0);
    REQUIRE(contains(combined, "Stage 1/4"));
    REQUIRE(contains(combined, "SKIPPED"));
#else
    REQUIRE(r.exit_code != 0);
    REQUIRE(contains(combined, "macOS"));
#endif

    fs::remove_all(root);
}

// macOS authoring item 7.4b: `pulp build --install` exists
// and rejects invalid flag combinations before touching the filesystem.
// The end-to-end install path is unit-tested via install_paths_mac;
// here we cover the CLI-surface contract.
TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp build --skip-validation without --install is rejected",
                 "[cli][shellout][build][install][macos-7.4b]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("build-skip-no-install", true);

    auto r = run_pulp_in(root, {"build", "--skip-validation"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code != 0);
    REQUIRE(contains(r.stdout_output + r.stderr_output,
                     "--skip-validation only applies with --install"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp build --install + --watch is rejected",
                 "[cli][shellout][build][install][macos-7.4b]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("build-install-watch", true);

    auto r = run_pulp_in(root, {"build", "--install", "--watch"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code != 0);
    REQUIRE(contains(r.stdout_output + r.stderr_output,
                     "--install cannot be combined with --watch"));

    fs::remove_all(root);
}

// ── auv3-xcodeproj (item 3.10 follow-up) ─────────────────────────────────
//
// The Xcode-project flow shells out to `cmake -G Xcode` and so cannot
// actually be exercised end-to-end without Xcode installed. These tests
// pin the argument-parser contract (required target name, --sdk
// validation) and the macOS-only guard. The successful path is covered
// by `--dry-run`, which prints the resolved cmake invocation without
// spawning it — that asserts the SDK + entitlements wiring without
// needing Xcode in CI.

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship auv3-xcodeproj requires a target name",
                 "[cli][shellout][ship][auv3-xcodeproj][macos-3.10]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("auv3-xcodeproj-no-target", true);

    auto r = run_pulp_in(root, {"ship", "auv3-xcodeproj"});
    REQUIRE_FALSE(r.timed_out);
#ifndef __APPLE__
    // Non-Apple platforms short-circuit with a clear OS-gate error
    // before parsing args. Exit non-zero is the contract.
    REQUIRE(r.exit_code != 0);
#else
    REQUIRE(r.exit_code != 0);
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "Usage: pulp ship auv3-xcodeproj"));
#endif
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship auv3-xcodeproj rejects unknown --sdk values",
                 "[cli][shellout][ship][auv3-xcodeproj][macos-3.10]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("auv3-xcodeproj-bad-sdk", true);

    auto r = run_pulp_in(root,
        {"ship", "auv3-xcodeproj", "MyPlugin", "--sdk", "bogus"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code != 0);
#ifdef __APPLE__
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "unknown --sdk value"));
#endif
    fs::remove_all(root);
}

#ifdef __APPLE__
TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship auv3-xcodeproj parser rejects missing values and extra positionals",
                 "[cli][shellout][ship][auv3-xcodeproj][macos-3.10]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("auv3-xcodeproj-parser", true);

    const struct {
        std::vector<std::string> args;
        const char* message;
    } cases[] = {
        {{"ship", "auv3-xcodeproj", "MyPlugin", "--sdk"}, "--sdk requires a value"},
        {{"ship", "auv3-xcodeproj", "MyPlugin", "--output"}, "--output requires a value"},
        {{"ship", "auv3-xcodeproj", "MyPlugin", "OtherPlugin"}, "unknown argument"},
        {{"ship", "auv3-xcodeproj", "MyPlugin", "--bogus"}, "unknown argument"},
    };

    for (const auto& c : cases) {
        auto r = run_pulp_in(root, c.args);
        REQUIRE_FALSE(r.timed_out);
        REQUIRE(r.exit_code == 2);
        REQUIRE(contains(r.stdout_output + r.stderr_output, c.message));
        REQUIRE_FALSE(contains(r.stdout_output + r.stderr_output,
                               "generating Xcode project"));
    }

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship auv3-xcodeproj --dry-run prints the resolved cmake invocation",
                 "[cli][shellout][ship][auv3-xcodeproj][macos-3.10]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("auv3-xcodeproj-dry-run", true);

    auto r = run_pulp_in(root,
        {"ship", "auv3-xcodeproj", "MyPlugin", "--sdk", "iphonesimulator",
         "--dry-run"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    auto combined = r.stdout_output + r.stderr_output;
    // Resolved output must include the Xcode generator, the target build
    // hint, and the simulator toolchain. The target selector is the build
    // target, not a no-op CMake cache variable.
    REQUIRE(contains(combined, "-G Xcode"));
    REQUIRE(contains(combined, "tools/ci/governed-build.sh"));
    REQUIRE(contains(combined, "cmake --build"));
    REQUIRE(contains(combined, "build/xcode/MyPlugin-iphonesimulator"));
    REQUIRE(contains(combined, "--target"));
    REQUIRE(contains(combined, "MyPlugin_AUv3"));
    REQUIRE(contains(combined, "ios.toolchain.cmake"));
    REQUIRE(contains(combined, "SIMULATOR64"));
    REQUIRE_FALSE(contains(combined, "PULP_AUV3_TARGET"));

    fs::remove_all(root);
}

// ── ASC API key notary flow ─────────────────────────────────────────
//
// `pulp ship notarize --dry-run` prints the resolved `xcrun notarytool`
// argv without contacting Apple. These tests pin the resolution
// precedence (CLI > env > file) and verify that the modern
// `--key/--key-id/--issuer` flags appear in the dry-run output when
// ASC credentials are present, falling back to the legacy
// `--apple-id/--team-id/--password` flags when only those are set.
//
// Build-cache fixture is enough — `--dry-run` short-circuits before
// looking for bundles, but the fake CMakeCache.txt is still required
// by the early `find_project_root()` guard.

#ifdef __APPLE__
TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship notarize --dry-run with --api-key flags emits notarytool ASC argv",
                 "[cli][shellout][ship][notarize][asc-key]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("notarize-asc-cli", true);

    auto r = run_pulp_in(root,
        {"ship", "notarize", "--dry-run",
         "--api-key", "/path/to/AuthKey_FAKE.p8",
         "--api-key-id", "FAKEKEYID",
         "--api-issuer", "fake-issuer-uuid"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "App Store Connect API key"));
    REQUIRE(contains(combined, "xcrun notarytool submit"));
    REQUIRE(contains(combined, "--key \"/path/to/AuthKey_FAKE.p8\""));
    REQUIRE(contains(combined, "--key-id \"FAKEKEYID\""));
    REQUIRE(contains(combined, "--issuer \"fake-issuer-uuid\""));
    // Must NOT fall through to the legacy flags
    REQUIRE_FALSE(contains(combined, "--apple-id"));
    // Source diagnostics print the resolution origin
    REQUIRE(contains(combined, "(from cli)"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship notarize --dry-run reads notary.env via --env-file",
                 "[cli][shellout][ship][notarize][asc-key]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("notarize-asc-envfile", true);

    auto env_path = root / "notary.env";
    {
        std::ofstream out(env_path);
        out << "PULP_NOTARY_KEY_ID=\"FILE_KEY_ID\"\n"
            << "PULP_NOTARY_ISSUER_ID=\"file-issuer-uuid\"\n"
            << "PULP_NOTARY_KEY_PATH=\"" << (root / "fake.p8").string() << "\"\n";
    }

    auto r = run_pulp_in(root,
        {"ship", "notarize", "--dry-run",
         "--env-file", env_path.string()});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "Loaded notary credentials from"));
    REQUIRE(contains(combined, "App Store Connect API key"));
    REQUIRE(contains(combined, "--key-id \"FILE_KEY_ID\""));
    REQUIRE(contains(combined, "--issuer \"file-issuer-uuid\""));
    REQUIRE(contains(combined, "(from file)"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship notarize --dry-run CLI flag beats env-file value",
                 "[cli][shellout][ship][notarize][asc-key][precedence]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("notarize-asc-precedence", true);

    auto env_path = root / "notary.env";
    {
        std::ofstream out(env_path);
        out << "PULP_NOTARY_KEY_ID=\"FILE_KEY_ID\"\n"
            << "PULP_NOTARY_ISSUER_ID=\"file-issuer\"\n"
            << "PULP_NOTARY_KEY_PATH=\"" << (root / "fake.p8").string() << "\"\n";
    }

    auto r = run_pulp_in(root,
        {"ship", "notarize", "--dry-run",
         "--env-file", env_path.string(),
         "--api-key-id", "CLI_KEY_ID"});  // overrides file value
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "--key-id \"CLI_KEY_ID\""));
    REQUIRE_FALSE(contains(combined, "--key-id \"FILE_KEY_ID\""));
    // Issuer + key path still come from the file
    REQUIRE(contains(combined, "--issuer \"file-issuer\""));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship notarize with no creds reports both lanes in error",
                 "[cli][shellout][ship][notarize][asc-key]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("notarize-no-creds", true);

    // Point env override at a non-existent file so the resolver finds
    // no notary.env and the user has no env vars set (fixture clears
    // them).
    ScopedEnvVar override("PULP_NOTARY_ENV", (root / "no-such.env").string());

    auto r = run_pulp_in(root, {"ship", "notarize", "--dry-run"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code != 0);
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "no notary credentials resolved"));
    REQUIRE(contains(combined, "App Store Connect API key"));
    REQUIRE(contains(combined, "--api-key"));
    REQUIRE(contains(combined, "--apple-id"));  // legacy lane still documented

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship notarize --dry-run falls back to legacy flags when ASC absent",
                 "[cli][shellout][ship][notarize][legacy]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("notarize-legacy", true);
    ScopedEnvVar override("PULP_NOTARY_ENV", (root / "no-such.env").string());

    auto r = run_pulp_in(root,
        {"ship", "notarize", "--dry-run",
         "--apple-id", "you@example.com",
         "--team-id", "ABCDE12345"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "legacy Apple ID"));
    REQUIRE(contains(combined, "--apple-id \"you@example.com\""));
    REQUIRE(contains(combined, "--team-id \"ABCDE12345\""));
    // Default password fallback should appear
    REQUIRE(contains(combined, "--password \"@keychain:AC_PASSWORD\""));

    fs::remove_all(root);
}
#endif // __APPLE__

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship auv3-xcodeproj --sdk macosx skips iOS toolchain",
                 "[cli][shellout][ship][auv3-xcodeproj][macos-3.10]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("auv3-xcodeproj-macosx", true);

    auto r = run_pulp_in(root,
        {"ship", "auv3-xcodeproj", "MacPlugin", "--sdk", "macosx",
         "--dry-run"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "CMAKE_OSX_SYSROOT=macosx"));
    // Must NOT pull in the iOS toolchain when targetting native macOS.
    REQUIRE_FALSE(contains(combined, "ios.toolchain.cmake"));

    fs::remove_all(root);
}
#endif

// ── one-off signing/notarization primitives (sign --path, notarize --path,
//    release-notarizes-the-dmg, share) ────────────────────────────────────
//
// These cover the "a developer built an app/DMG and wants to hand it to a
// friend, signed + notarized, without the full repo release pipeline" flow.
// The success paths call real `codesign`/`notarytool`/`spctl` and need Apple
// credentials, so the automated coverage exercises the argument plumbing,
// guard rails, and dry-run plans that run without contacting Apple.

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship sign --path rejects a missing artifact",
                 "[cli][shellout][ship][sign][oneoff]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("sign-path-missing", true);

    auto r = run_pulp_in(root,
        {"ship", "sign", "--identity", "Developer ID Application: Fake",
         "--path", (root / "does-not-exist.app").string()});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "--path not found"));
    // Must not have attempted to scan/sign the build dirs.
    REQUIRE_FALSE(contains(combined, "No plugin bundles found"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship sign --path refuses a .pkg with a productsign pointer",
                 "[cli][shellout][ship][sign][oneoff]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("sign-path-pkg", true);
    auto pkg = root / "Installer.pkg";
    { std::ofstream out(pkg); out << "not a real pkg"; }

    auto r = run_pulp_in(root,
        {"ship", "sign", "--identity", "Developer ID Application: Fake",
         "--path", pkg.string()});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, ".pkg installers are signed when created"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship sign rejects an explicit stale Vellum D15 artifact",
                 "[cli][shellout][ship][sign][vellum-d15]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("sign-path-vellum-d15", true);
    auto app = root.parent_path() / (root.filename().string() + "-outside.app");
    write_stale_vellum_runtime(app);

    auto r = run_pulp_in(root, {"ship", "sign", "--identity", "Developer ID Application: Fake",
                                "--path", app.string()});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    const auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "development-only Vellum D15"));
    REQUIRE(contains(combined, "libvellum-gpu.dylib"));
    REQUIRE_FALSE(contains(combined, "Signing " + app.filename().string()));

    fs::remove_all(app);
    fs::remove_all(root);
}

#ifdef __APPLE__
TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship notarize --path targets the explicit artifact in dry-run argv",
                 "[cli][shellout][ship][notarize][oneoff]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("notarize-path", true);
    auto dmg = (root / "PulpDemo-1.2.3.dmg").string();

    auto r = run_pulp_in(root,
        {"ship", "notarize", "--dry-run", "--path", dmg,
         "--api-key", "/path/AuthKey_FAKE.p8",
         "--api-key-id", "FAKEKEYID", "--api-issuer", "fake-issuer"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    auto combined = r.stdout_output + r.stderr_output;
    // The submit argv must point at our explicit artifact, not a scanned bundle.
    REQUIRE(contains(combined, "xcrun notarytool submit \"" + dmg + "\""));
    REQUIRE(contains(combined, "PulpDemo-1.2.3.dmg"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship notarize --path rejects a raw .app bundle",
                 "[cli][shellout][ship][notarize][oneoff]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("notarize-path-app", true);
    auto appp = (root / "Demo.app").string();

    // notarytool can't submit a bare .app (P2). Reject it with a
    // pointer to `share`, before any submission — even in --dry-run.
    auto r = run_pulp_in(root, {"ship", "notarize", "--path", appp, "--dry-run"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 2);
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "cannot submit a raw .app"));
    REQUIRE(contains(combined, "pulp ship share"));
    // Must not have produced a notarytool submit line for the app.
    REQUIRE_FALSE(contains(combined, "notarytool submit \"" + appp));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship notarize rejects inspectable stale Vellum D15 input before stapling",
                 "[cli][shellout][ship][notarize][vellum-d15]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("notarize-vellum-d15", true);
    auto package = root.parent_path() / (root.filename().string() + "-outside.pkg");
    write_stale_vellum_runtime(package / "Payload" / "Stale.app");

    auto r = run_pulp_in(root, {"ship", "notarize", "--path", package.string(), "--staple"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    const auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "development-only Vellum D15"));
    REQUIRE_FALSE(contains(combined, "Stapling "));

    fs::remove_all(package);
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship release --dmg builds the disk image and refuses to notarize it unsigned",
                 "[cli][shellout][ship][release][oneoff][hdiutil]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("release-dmg-notarize", true);
    // A standalone .app under build/Standalone is packaged to a .dmg by the
    // package stage; release collects THAT dmg as the distributable.
    auto app = root / "build" / "Standalone" / "PulpDemo.app";
    make_fake_standalone_app(app, "PulpDemo");

    // --skip-sign leaves the dmg unsigned. The signature guard must skip it
    // rather than submit an unsigned image to notarytool: never route an
    // unsigned .pkg/.dmg to notarization.
    auto r = run_pulp_in(root, {"ship", "release", "--dmg", "--skip-sign"}, 90000);
    REQUIRE_FALSE(r.timed_out);
    auto combined = r.stdout_output + r.stderr_output;
    INFO("release output:\n" << combined);
    REQUIRE(r.exit_code != 0);
    // The dmg WAS built and considered (proving package + collection ran)...
    REQUIRE(contains(combined, "PulpDemo-2.3.4.dmg"));
    // ...but was skipped as unsigned and never submitted.
    REQUIRE(contains(combined, "skipping unsigned artifact"));
    REQUIRE(contains(combined, "no signed distributable to notarize"));
    // It must NOT have fallen through to notarizing loose bundles.
    REQUIRE_FALSE(contains(combined, "No plugin bundles found"));
    REQUIRE_FALSE(contains(combined, "no notary credentials"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship share requires an input artifact",
                 "[cli][shellout][ship][share][oneoff]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("share-usage", true);

    auto r = run_pulp_in(root, {"ship", "share"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 2);
    REQUIRE(contains(r.stdout_output + r.stderr_output,
                     "Usage: pulp ship share"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship share rejects a missing and an unsupported input",
                 "[cli][shellout][ship][share][oneoff]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("share-bad-input", true);

    auto missing = run_pulp_in(root,
        {"ship", "share", (root / "ghost.app").string()});
    REQUIRE_FALSE(missing.timed_out);
    REQUIRE(missing.exit_code == 1);
    REQUIRE(contains(missing.stdout_output + missing.stderr_output, "not found"));

    auto bad = root / "notes.txt";
    { std::ofstream out(bad); out << "x"; }
    auto unsupported = run_pulp_in(root, {"ship", "share", bad.string()});
    REQUIRE_FALSE(unsupported.timed_out);
    REQUIRE(unsupported.exit_code == 2);
    REQUIRE(contains(unsupported.stdout_output + unsupported.stderr_output,
                     "unsupported input"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship share --dry-run prints the full plan for an app",
                 "[cli][shellout][ship][share][oneoff]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("share-dry-app", true);
    auto app = root / "Cube.app";
    make_fake_standalone_app(app, "Cube");

    auto r = run_pulp_in(root,
        {"ship", "share", app.string(), "--dry-run"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "share plan"));
    REQUIRE(contains(combined, "create DMG"));
    REQUIRE(contains(combined, "notarize --path"));
    REQUIRE(contains(combined, "spctl -a -t open"));
    // Version falls back to the project CMakeLists value (2.3.4).
    REQUIRE(contains(combined, "Cube-2.3.4.dmg"));
    // Nothing was actually performed.
    REQUIRE_FALSE(contains(combined, "Wrapping into DMG"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture, "pulp ship share rejects an explicit stale Vellum D15 app",
                 "[cli][shellout][ship][share][vellum-d15]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("share-vellum-d15", true);
    auto app = root.parent_path() / (root.filename().string() + "-outside.app");
    make_fake_standalone_app(app, "Stale");
    write_stale_vellum_runtime(app);

    auto r = run_pulp_in(root, {"ship", "share", app.string(), "--dry-run"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    const auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "development-only Vellum D15"));
    REQUIRE_FALSE(contains(combined, "share plan"));
    REQUIRE_FALSE(contains(combined, "Signing app"));

    const auto provider = app / "Contents" / "Frameworks" / "libvellum-gpu.dylib";
    fs::create_directories(provider.parent_path());
    fs::rename(app / "Contents" / "MacOS" / "libvellum-gpu.dylib", provider);
    auto relocated = run_pulp_in(root, {"ship", "share", app.string(), "--dry-run"});
    REQUIRE_FALSE(relocated.timed_out);
    REQUIRE(relocated.exit_code == 1);
    REQUIRE(contains(relocated.stderr_output, "development-only Vellum D15"));
    REQUIRE_FALSE(contains(relocated.stdout_output + relocated.stderr_output, "share plan"));

    std::ofstream(provider, std::ios::binary) << pulp::test::vellum_provider_macho();
    auto production = run_pulp_in(root, {"ship", "share", app.string(), "--dry-run"});
    REQUIRE_FALSE(production.timed_out);
    REQUIRE(production.exit_code == 0);
    REQUIRE(contains(production.stdout_output + production.stderr_output, "share plan"));

    fs::remove_all(app);
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship share --dry-run notes pkg is already productsigned",
                 "[cli][shellout][ship][share][oneoff]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("share-dry-pkg", true);
    auto pkg = root / "Demo.pkg";
    // A real flat package: share opens it to scan for development-only
    // runtimes, and refuses one that does not open.
    fs::create_directories(root / "pkg-root" / "Demo");
    std::ofstream(root / "pkg-root" / "Demo" / "readme.txt") << "demo\n";
    REQUIRE(ChildProcess::run("/usr/bin/pkgbuild",
                              {"--root", (root / "pkg-root").string(), "--identifier",
                               "com.pulp.test.share", "--version", "1.0.0", "--install-location",
                               "/Applications", pkg.string()},
                              ProcessOptions{})
                .exit_code == 0);

    auto r = run_pulp_in(root, {"ship", "share", pkg.string(), "--dry-run"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "already productsigned"));
    REQUIRE(contains(combined, "spctl --assess --type install"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship share without an identity refuses to sign an app",
                 "[cli][shellout][ship][share][oneoff]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("share-no-identity", true);
    auto app = root / "Cube.app";
    make_fake_standalone_app(app, "Cube");

    // Real run (not --dry-run), no identity resolvable (fixture isolation).
    auto r = run_pulp_in(root, {"ship", "share", app.string()});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "Developer ID Application identity is required"));
    // Must not have created or signed anything.
    REQUIRE_FALSE(contains(combined, "Wrapping into DMG"));

    fs::remove_all(root);
}
#else  // !__APPLE__
TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship share is macOS-only on other platforms",
                 "[cli][shellout][ship][share][oneoff]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("share-non-apple", true);
    auto r = run_pulp_in(root, {"ship", "share", "whatever.app"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    REQUIRE(contains(r.stdout_output + r.stderr_output, "macOS-only"));
    fs::remove_all(root);
}
#endif  // __APPLE__

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship refuses to package a development SDK build",
                 "[cli][shellout][ship][sdk-provenance]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("development-sdk-package", true);
    {
        std::ofstream cache(root / "build" / "CMakeCache.txt", std::ios::app);
        cache << "PULP_SDK_DISTRIBUTION_ELIGIBLE:INTERNAL=FALSE\n";
    }
    auto r = run_pulp_in(root, {"ship", "package"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    const auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "development-only"));
    REQUIRE(contains(combined, "distribution_eligible=false"));
    REQUIRE_FALSE(fs::exists(root / "artifacts"));
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture, "pulp ship refuses to package a Vellum D15 source build",
                 "[cli][shellout][ship][sdk-provenance]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("vellum-d15-package", true);
    {
        std::ofstream cache(root / "build" / "CMakeCache.txt", std::ios::app);
        cache << "PULP_GPU_AUDIO_HAS_VELLUM_D15:INTERNAL=TRUE\n";
    }
    auto r = run_pulp_in(root, {"ship", "package"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    const auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "development-only Vellum D15"));
    REQUIRE_FALSE(fs::exists(root / "artifacts"));
    fs::remove_all(root);
}

#ifdef __APPLE__
TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship package rejects stale Vellum D15 bytes when cache is false",
                 "[cli][shellout][ship][package][vellum-d15]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("stale-vellum-d15-package", true);
    {
        std::ofstream cache(root / "build" / "CMakeCache.txt", std::ios::app);
        cache << "PULP_GPU_AUDIO_HAS_VELLUM_D15:INTERNAL=FALSE\n"
              << "PULP_SDK_DISTRIBUTION_ELIGIBLE:INTERNAL=TRUE\n";
    }
    auto bundle = make_fake_bundle(root, "CLAP", "Stale.clap");
    write_stale_vellum_runtime(bundle);

    auto r = run_pulp_in(root, {"ship", "package", "--product", "Stale"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    const auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "development-only Vellum D15"));
    REQUIRE_FALSE(contains(combined, "Packaging Stale"));
    REQUIRE_FALSE(fs::exists(root / "artifacts" / "Stale-2.3.4.pkg"));
    REQUIRE_FALSE(fs::exists(root / "artifacts" / "Stale-CLAP-2.3.4.dmg"));

    fs::remove_all(root);
}
#endif

// ── PULP_DEV_SHARED_UI: development-only shared runtime ───────────────────
// A dev-shared module loads Pulp from libpulp-dev-shared-ui.<version>.dylib in
// its build tree, so every distribution path refuses the configured cache and
// any artifact that is or references the runtime.

namespace {

// Bytes of a module linked against the shared runtime: its load command names
// the runtime's @rpath install name.
void write_dev_shared_module(const fs::path& file) {
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    out << "\xcf\xfa\xed\xfe" << "fixture LC_LOAD_DYLIB "
        << "@rpath/libpulp-dev-shared-ui.1.11.0.dylib" << '\0';
}

} // namespace

namespace {

// The default entitlements `pulp ship sign` passes to codesign, so a real ad hoc
// signature can be made inside a fake project.
void write_default_entitlements(const fs::path& root) {
    fs::create_directories(root / "ship" / "templates");
    std::ofstream(root / "ship" / "templates" / "entitlements.plist")
        << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        << "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
           "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        << "<plist version=\"1.0\"><dict>"
        << "<key>com.apple.security.cs.disable-library-validation</key><true/>"
        << "</dict></plist>\n";
}

// A project whose build dir links plug-ins against the dev-shared runtime. It
// configures with no languages, so the shippable configure `pulp ship` runs
// for it is a sub-second CMake run.
fs::path make_dev_shared_project(std::string_view name) {
    auto root = make_fake_project(name, true);
    {
        std::ofstream cmake(root / "CMakeLists.txt");
        cmake << "cmake_minimum_required(VERSION 3.22)\n"
              << "project(FakeShipPlugin VERSION 2.3.4 LANGUAGES NONE)\n";
    }
    std::ofstream cache(root / "build" / "CMakeCache.txt", std::ios::app);
    cache << "CMAKE_BUILD_TYPE:STRING=Release\nPULP_DEV_SHARED_UI:BOOL=ON\n";
    return root;
}

} // namespace

TEST_CASE_METHOD(ShipShelloutFixture,
                 "a distribution step ships a dev-shared build from a static build-ship",
                 "[cli][shellout][ship][dev-shared]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    ScopedEnvVar leases("PULP_TARTCI_LEASES", "0");
    const std::vector<std::vector<std::string>> commands = {
        {"ship", "package"},
        // --allow-dev-build keeps a PULP_DEV_BUILD dir, never a dev-shared one.
        {"ship", "package", "--allow-dev-build"},
        {"ship", "release"},
        {"ship", "sign", "--identity", "Developer ID Application: Fake"}};
    for (const auto& command : commands) {
        DYNAMIC_SECTION("pulp ship " << command[1] << " (" << command.size() << " args)") {
            auto root = make_dev_shared_project("dev-shared-ship-" + command[1]);
            auto r = run_pulp_in(root, command);
            REQUIRE_FALSE(r.timed_out);
            const auto combined = r.stdout_output + r.stderr_output;
            INFO(combined);
            REQUIRE(contains(combined, "development-only shared Pulp runtime"));
            REQUIRE(contains(combined, "build-ship"));
            const auto ship_cache = read_text_file(root / "build-ship" / "CMakeCache.txt");
            REQUIRE(contains(ship_cache, "PULP_DEV_SHARED_UI:BOOL=OFF"));
            REQUIRE_FALSE(contains(ship_cache, "PULP_DEV_SHARED_UI:BOOL=ON"));
            // The dev build is left as it is: still dev-shared, not rebuilt.
            REQUIRE(contains(read_text_file(root / "build" / "CMakeCache.txt"),
                             "PULP_DEV_SHARED_UI:BOOL=ON"));
            fs::remove_all(root);
        }
    }
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "notarize and share on a dev-shared build without build-ship ship nothing",
                 "[cli][shellout][ship][dev-shared]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    for (const char* sub : {"notarize", "share"}) {
        DYNAMIC_SECTION("pulp ship " << sub) {
            auto root = make_dev_shared_project(std::string("dev-shared-unbuilt-") + sub);
            auto r = run_pulp_in(root, {"ship", sub, "--allow-dev-build"});
            REQUIRE_FALSE(r.timed_out);
            REQUIRE(r.exit_code == 1);
            INFO(r.stdout_output << r.stderr_output);
            REQUIRE(contains(r.stderr_output, "PULP_DEV_SHARED_UI=ON"));
            REQUIRE(contains(r.stderr_output, "Run `pulp ship package`"));
            REQUIRE_FALSE(fs::exists(root / "build-ship"));
            fs::remove_all(root);
        }
    }
}

#if defined(__APPLE__) && defined(PULP_SHIP_STRIP_FIXTURE)
TEST_CASE_METHOD(ShipShelloutFixture,
                 "a static build still signs and packages and its signature verifies",
                 "[cli][shellout][ship][dev-shared]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("static-sign-package", true);
    {
        std::ofstream cache(root / "build" / "CMakeCache.txt", std::ios::app);
        cache << "PULP_DEV_SHARED_UI:BOOL=OFF\nPULP_SDK_DISTRIBUTION_ELIGIBLE:INTERNAL=TRUE\n";
    }
    auto bundle = make_module_bundle(root, "VST3", "StaticGain", ".vst3");
    write_default_entitlements(root);

    auto signed_run = run_pulp_in(root, {"ship", "sign", "--identity", "-"});
    INFO(signed_run.stdout_output << signed_run.stderr_output);
    REQUIRE_FALSE(signed_run.timed_out);
    REQUIRE(signed_run.exit_code == 0);
    REQUIRE(contains(signed_run.stdout_output, "Signed 1 bundles."));
    auto verify = ChildProcess::run("/usr/bin/codesign", {"--verify", "--strict", bundle.string()},
                                    ProcessOptions{});
    REQUIRE(verify.exit_code == 0);

    auto packaged = run_pulp_in(root, {"ship", "package", "--version", "1.0.0", "--separate"});
    INFO(packaged.stdout_output << packaged.stderr_output);
    REQUIRE_FALSE(packaged.timed_out);
    REQUIRE(packaged.exit_code == 0);
    REQUIRE(fs::exists(root / "artifacts" / "StaticGain-VST3-1.0.0.pkg"));
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "a dev-shared build signs for local loading but is never distributed",
                 "[cli][shellout][ship][dev-shared]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_dev_shared_project("dev-shared-local-sign");
    auto bundle = make_module_bundle(root, "CLAP", "FastGain", ".clap");
    write_default_entitlements(root);
    // The scan flags any file naming the runtime, as a linked module's load
    // commands do; a sealed resource keeps the bundle signable here.
    fs::create_directories(bundle / "Contents" / "Resources");
    std::ofstream(bundle / "Contents" / "Resources" / "runtime.txt")
        << "@rpath/libpulp-dev-shared-ui.1.11.0.dylib\n";
    auto local = run_pulp_in(root, {"ship", "sign", "--identity", "-"});
    INFO(local.stdout_output << local.stderr_output);
    REQUIRE_FALSE(local.timed_out);
    REQUIRE(local.exit_code == 0);
    // Signed in place: no shippable build was made.
    REQUIRE_FALSE(fs::exists(root / "build-ship"));
    REQUIRE(ChildProcess::run("/usr/bin/codesign", {"--verify", "--strict", bundle.string()},
                              ProcessOptions{})
                .exit_code == 0);

    auto path_sign =
        run_pulp_in(root, {"ship", "sign", "--identity", "-", "--path", bundle.string()});
    REQUIRE(path_sign.exit_code == 0);

    // A distribution identity on the same bundle is refused with the one fix.
    auto distribution =
        run_pulp_in(root, {"ship", "sign", "--identity", "Developer ID Application: Fake", "--path",
                           bundle.string()});
    INFO(distribution.stdout_output << distribution.stderr_output);
    REQUIRE(distribution.exit_code == 1);
    REQUIRE(contains(distribution.stderr_output,
                     "PULP_DEV_SHARED_UI=0 pulp build --all && pulp ship sign --identity "
                     "\"Developer ID Application: Fake\" --path"));
    REQUIRE_FALSE(fs::exists(root / "artifacts"));
    fs::remove_all(root);
}
#endif

#ifdef __APPLE__
TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship sign --path rejects a module linked against the dev-shared runtime",
                 "[cli][shellout][ship][sign][dev-shared]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("sign-path-dev-shared", true);
    auto bundle = root.parent_path() / (root.filename().string() + "-outside.vst3");
    write_dev_shared_module(bundle / "Contents" / "MacOS" / "FastGain");

    auto r = run_pulp_in(root, {"ship", "sign", "--identity", "Developer ID Application: Fake",
                                "--path", bundle.string()});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    const auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "development-only dev-shared build"));
    REQUIRE(contains(combined, "FastGain"));
    REQUIRE_FALSE(contains(combined, "Signing " + bundle.filename().string()));

    fs::remove_all(bundle);
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship sign refuses a plug-in built with the editor-automation seam",
                 "[cli][shellout][ship][sign][editor-automation]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("sign-path-editor-automation", true);
    auto bundle = root.parent_path() / (root.filename().string() + "-outside.clap");
    const auto module = bundle / "Contents" / "MacOS" / "Probe";
    fs::create_directories(module.parent_path());
    std::ofstream(module, std::ios::binary)
        << "\xcf\xfa\xed\xfe" << '\0' << "pulp.editor-automation/1" << '\0';

    auto r = run_pulp_in(root, {"ship", "sign", "--identity", "Developer ID Application: Fake",
                                "--path", bundle.string()});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    const auto combined = r.stdout_output + r.stderr_output;
    INFO(combined);
    REQUIRE(contains(combined, "PULP_EDITOR_AUTOMATION_EXTENSION=ON"));
    REQUIRE(contains(combined, "Probe"));
    REQUIRE_FALSE(contains(combined, "Signing " + bundle.filename().string()));
    fs::remove_all(bundle);
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship sign rejects a scanned bundle carrying the dev-shared runtime",
                 "[cli][shellout][ship][sign][dev-shared]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("sign-scan-dev-shared", true);
    auto bundle = make_fake_bundle(root, "CLAP", "FastGain.clap");
    std::ofstream(bundle / "Contents" / "libpulp-dev-shared-ui.1.11.0.dylib") << "copied runtime\n";

    auto r = run_pulp_in(root, {"ship", "sign", "--identity", "Developer ID Application: Fake"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    const auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "development-only dev-shared build"));
    REQUIRE(contains(combined, "libpulp-dev-shared-ui.1.11.0.dylib"));
    REQUIRE_FALSE(contains(combined, "Signing FastGain.clap"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship package rejects a dev-shared module when the cache is off",
                 "[cli][shellout][ship][package][dev-shared]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("package-dev-shared", true);
    {
        std::ofstream cache(root / "build" / "CMakeCache.txt", std::ios::app);
        cache << "PULP_DEV_SHARED_UI:BOOL=OFF\n"
              << "PULP_SDK_DISTRIBUTION_ELIGIBLE:INTERNAL=TRUE\n";
    }
    auto bundle = make_fake_bundle(root, "VST3", "FastGain.vst3");
    write_dev_shared_module(bundle / "Contents" / "MacOS" / "FastGain");

    auto r = run_pulp_in(root, {"ship", "package", "--product", "FastGain"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    const auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "development-only dev-shared build"));
    REQUIRE_FALSE(contains(combined, "Packaging FastGain"));
    REQUIRE_FALSE(fs::exists(root / "artifacts" / "FastGain-2.3.4.pkg"));

    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship notarize rejects a dev-shared module before submitting",
                 "[cli][shellout][ship][notarize][dev-shared]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("notarize-dev-shared", true);
    auto package = root.parent_path() / (root.filename().string() + "-outside.pkg");
    write_dev_shared_module(package / "Payload" / "FastGain.vst3" / "Contents" / "MacOS" /
                            "FastGain");

    auto r = run_pulp_in(root, {"ship", "notarize", "--path", package.string(), "--dry-run",
                                "--api-key", "/path/AuthKey_FAKE.p8", "--api-key-id", "FAKEKEYID",
                                "--api-issuer", "fake-issuer"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    const auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "development-only dev-shared build"));
    REQUIRE_FALSE(contains(combined, "notarytool submit"));

    fs::remove_all(package);
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture, "pulp ship share rejects a dev-shared standalone app",
                 "[cli][shellout][ship][share][dev-shared]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("share-dev-shared", true);
    auto app = root.parent_path() / (root.filename().string() + "-outside.app");
    make_fake_standalone_app(app, "FastGain");
    write_dev_shared_module(app / "Contents" / "MacOS" / "FastGain");

    auto r = run_pulp_in(root, {"ship", "share", app.string(), "--dry-run"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    const auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(contains(combined, "development-only dev-shared build"));
    REQUIRE_FALSE(contains(combined, "share plan"));

    fs::remove_all(app);
    fs::remove_all(root);
}

// Containers another tool built are opened and their contents scanned: a zip
// with ditto, a flat pkg with pkgutil --expand-full, a dmg mounted read-only.
namespace {

// A plug-in bundle staged in `stage`, clean or carrying a dev-shared module.
fs::path stage_container_payload(const fs::path& stage, bool dev_shared) {
    const auto bundle = stage / "FastGain.vst3";
    const auto module = bundle / "Contents" / "MacOS" / "FastGain";
    if (dev_shared) {
        write_dev_shared_module(module);
    } else {
        fs::create_directories(module.parent_path());
        std::ofstream(module, std::ios::binary) << "\xcf\xfa\xed\xfe" << "static module" << '\0';
    }
    return bundle;
}

fs::path make_container(const fs::path& dir, std::string_view kind, bool dev_shared) {
    const auto stage = dir / (std::string(kind) + (dev_shared ? "-dev" : "-clean") + "-stage");
    const auto bundle = stage_container_payload(stage, dev_shared);
    const auto out = dir / ((dev_shared ? "Dev." : "Clean.") + std::string(kind));
    ProcessResult r;
    if (kind == "zip") {
        r = ChildProcess::run("/usr/bin/ditto",
                              {"-c", "-k", "--keepParent", bundle.string(), out.string()},
                              ProcessOptions{});
    } else if (kind == "pkg") {
        r = ChildProcess::run("/usr/bin/pkgbuild",
                              {"--root", stage.string(), "--identifier", "com.pulp.test.container",
                               "--version", "1.0.0", "--install-location",
                               "/Library/Audio/Plug-Ins/VST3", out.string()},
                              ProcessOptions{});
    } else {
        r = ChildProcess::run("/usr/bin/hdiutil",
                              {"create", "-quiet", "-ov", "-format", "UDZO", "-srcfolder",
                               stage.string(), out.string()},
                              ProcessOptions{});
    }
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE(r.exit_code == 0);
    return out;
}

ProcessResult notarize_dry_run(const fs::path& root, const fs::path& artifact) {
    return run_pulp_in(root, {"ship", "notarize", "--dry-run", "--path", artifact.string(),
                              "--api-key", "/path/AuthKey_FAKE.p8", "--api-key-id", "FAKEKEYID",
                              "--api-issuer", "fake-issuer"});
}

void check_container_scan(const fs::path& root, std::string_view kind) {
    const auto dev = make_container(root, kind, true);
    auto refused = notarize_dry_run(root, dev);
    INFO(refused.stdout_output << refused.stderr_output);
    REQUIRE_FALSE(refused.timed_out);
    REQUIRE(refused.exit_code == 1);
    REQUIRE(contains(refused.stderr_output, "development-only dev-shared build"));
    REQUIRE(contains(refused.stderr_output, dev.filename().string()));
    REQUIRE(contains(refused.stderr_output, "FastGain"));
    REQUIRE_FALSE(contains(refused.stdout_output + refused.stderr_output, "notarytool submit"));

    // Control: the same container without the runtime goes on to submission.
    const auto clean = make_container(root, kind, false);
    auto accepted = notarize_dry_run(root, clean);
    INFO(accepted.stdout_output << accepted.stderr_output);
    REQUIRE(accepted.exit_code == 0);
    REQUIRE(contains(accepted.stdout_output + accepted.stderr_output, "notarytool submit"));
}

} // namespace

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship notarize opens a zip and refuses a dev-shared module inside",
                 "[cli][shellout][ship][notarize][dev-shared]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("notarize-zip-dev-shared", true);
    check_container_scan(root, "zip");
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship notarize expands a flat pkg and refuses a dev-shared module inside",
                 "[cli][shellout][ship][notarize][dev-shared]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("notarize-pkg-dev-shared", true);
    check_container_scan(root, "pkg");
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship notarize mounts a dmg and refuses a dev-shared module inside",
                 "[cli][shellout][ship][notarize][dev-shared][hdiutil]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("notarize-dmg-dev-shared", true);
    check_container_scan(root, "dmg");
    // Every scan detached its image: nothing of this test is still mounted.
    auto info = ChildProcess::run("/usr/bin/hdiutil", {"info"}, ProcessOptions{});
    REQUIRE_FALSE(contains(info.stdout_output, "pulp-ship-container-scan"));
    fs::remove_all(root);
}

namespace {

// Zips `item` (a file or directory) into `out` with its own name at the root.
void zip_item(const fs::path& item, const fs::path& out) {
    auto r = ChildProcess::run("/usr/bin/ditto",
                               {"-c", "-k", "--keepParent", item.string(), out.string()},
                               ProcessOptions{});
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE(r.exit_code == 0);
}

// Wraps `item` in `levels` zips, each holding the previous one; returns the
// outermost.
fs::path nest_in_zips(const fs::path& dir, const fs::path& item, int levels) {
    fs::path current = item;
    for (int i = 1; i <= levels; ++i) {
        const auto out = dir / ("level" + std::to_string(i) + ".zip");
        zip_item(current, out);
        current = out;
    }
    return current;
}

} // namespace

TEST_CASE_METHOD(ShipShelloutFixture, "pulp ship notarize opens a container inside a container",
                 "[cli][shellout][ship][notarize][dev-shared]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("notarize-nested-dev-shared", true);
    const auto stage = root / "nested-stage";
    const auto bundle = stage_container_payload(stage, true);
    // A dev-shared module inside a zip inside a zip: the outer bytes are
    // compressed twice over, so only opening both finds it.
    const auto outer = nest_in_zips(root, bundle, 2);
    auto r = notarize_dry_run(root, outer);
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE(r.exit_code == 1);
    REQUIRE(contains(r.stderr_output, "development-only dev-shared build"));
    // The message walks the chain, outermost first.
    REQUIRE(contains(r.stderr_output, "level2.zip > "));
    REQUIRE(contains(r.stderr_output, "/level1.zip: it contains"));
    REQUIRE_FALSE(contains(r.stdout_output + r.stderr_output, "notarytool submit"));

    // Control: the same nesting around a static module goes on to submission.
    const auto clean_stage = root / "nested-clean-stage";
    const auto clean_outer =
        nest_in_zips(clean_stage, stage_container_payload(clean_stage, false), 2);
    auto accepted = notarize_dry_run(root, clean_outer);
    INFO(accepted.stdout_output << accepted.stderr_output);
    REQUIRE(accepted.exit_code == 0);
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture, "containers nested deeper than the scan limit are refused",
                 "[cli][shellout][ship][notarize][dev-shared]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("notarize-nested-too-deep", true);
    const auto stage = root / "deep-stage";
    // Four levels of clean zips: one more than the scan opens.
    const auto outer = nest_in_zips(stage, stage_container_payload(stage, false), 4);
    auto r = notarize_dry_run(root, outer);
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE(r.exit_code == 1);
    REQUIRE(contains(r.stderr_output, "nested more than 3 deep"));
    REQUIRE(contains(r.stderr_output, "fails closed"));
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture, "a container's symlinks are not followed out of it",
                 "[cli][shellout][ship][notarize][dev-shared]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("notarize-symlink-escape", true);
    // Outside the container, a dev-shared module the scan must not reach.
    const auto outside = root / "outside";
    write_dev_shared_module(outside / "Elsewhere.vst3" / "Contents" / "MacOS" / "Elsewhere");
    const auto stage = root / "symlink-stage" / "Payload";
    stage_container_payload(stage, false);
    std::error_code ec;
    fs::create_directory_symlink(outside, stage / "Applications", ec);
    REQUIRE_FALSE(ec);
    const auto zip = root / "WithLink.zip";
    zip_item(stage, zip);
    auto r = notarize_dry_run(root, zip);
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE(r.exit_code == 0);
    REQUIRE(contains(r.stdout_output + r.stderr_output, "notarytool submit"));
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "an encrypted dmg is refused at once rather than waiting for a passphrase",
                 "[cli][shellout][ship][notarize][dev-shared][hdiutil]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("notarize-encrypted-dmg", true);
    const auto stage = root / "encrypted-stage";
    stage_container_payload(stage, false);
    const auto dmg = root / "Locked.dmg";
    auto made = ChildProcess::run(
        "/bin/sh",
        {"-c",
         "printf 'pulp-test-passphrase' | /usr/bin/hdiutil create -quiet -ov -encryption AES-128 "
         "-stdinpass -srcfolder \"$0\" \"$1\"",
         stage.string(), dmg.string()},
        ProcessOptions{});
    INFO(made.stdout_output << made.stderr_output);
    REQUIRE(made.exit_code == 0);

    // stdin stays open and silent, as in a terminal nobody answers: a tool
    // that reads its passphrase from it waits until the timeout.
    ProcessOptions opts;
    opts.timeout_ms = 60000;
    opts.working_directory = root.string();
    std::vector<std::string> args = {"-c",
                                     "exec \"$@\" < <(exec sleep 90 >/dev/null 2>&1)",
                                     "notarize",
                                     pulp_binary().string(),
                                     "ship",
                                     "notarize",
                                     "--dry-run",
                                     "--path",
                                     dmg.string(),
                                     "--api-key",
                                     "/path/AuthKey_FAKE.p8",
                                     "--api-key-id",
                                     "FAKEKEYID",
                                     "--api-issuer",
                                     "fake-issuer"};
    const auto started = std::chrono::steady_clock::now();
    auto r = ChildProcess::run("/bin/bash", args, opts);
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(std::chrono::steady_clock::now() - started < std::chrono::seconds(30));
    REQUIRE(r.exit_code == 1);
    REQUIRE(contains(r.stderr_output, "hdiutil attach failed"));
    REQUIRE(contains(r.stderr_output, "encrypted image"));
    REQUIRE(contains(r.stderr_output, "licence agreement (SLA)"));
    REQUIRE_FALSE(contains(r.stdout_output + r.stderr_output, "notarytool submit"));
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "a signal during a dmg scan detaches the image and removes the temp dir",
                 "[cli][shellout][ship][notarize][dev-shared][hdiutil]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("notarize-dmg-signal", true);
    const auto stage = root / "signal-stage";
    stage_container_payload(stage, false);
    // A zip of 30000 empty files, inside the image: ditto takes seconds to
    // create them, so it is still running in the scan's second level, with
    // the image mounted, when the signal arrives and for a while after.
    const auto filler = root / "filler";
    for (int dir = 0; dir < 30; ++dir) {
        const auto sub = filler / std::to_string(dir);
        fs::create_directories(sub);
        for (int file = 0; file < 1000; ++file)
            std::ofstream(sub / (std::to_string(file) + ".txt"));
    }
    zip_item(filler, stage / "Filler.zip");
    fs::remove_all(filler);
    const auto image = root / "Busy.dmg";
    auto made = ChildProcess::run("/usr/bin/hdiutil",
                                  {"create", "-quiet", "-ov", "-format", "UDZO", "-srcfolder",
                                   stage.string(), image.string()},
                                  ProcessOptions{});
    INFO(made.stdout_output << made.stderr_output);
    REQUIRE(made.exit_code == 0);

    const auto scans = fs::temp_directory_path() / "pulp-ship-container-scan";
    const auto list_scans = [&] {
        std::vector<fs::path> found;
        std::error_code ec;
        for (fs::directory_iterator it(scans, ec), end; !ec && it != end; it.increment(ec))
            found.push_back(it->path());
        return found;
    };
    const auto before = list_scans();

    ChildProcess scan;
    ProcessOptions opts;
    opts.timeout_ms = 120000;
    opts.working_directory = root.string();
    REQUIRE(scan.start(pulp_binary().string(),
                       {"ship", "notarize", "--dry-run", "--path", image.string(), "--api-key",
                        "/path/AuthKey_FAKE.p8", "--api-key-id", "FAKEKEYID", "--api-issuer",
                        "fake-issuer"},
                       opts));
    // Signal as soon as the nested zip starts extracting: the image is
    // mounted at level1/contents and ditto is writing level2/contents.
    fs::path scan_root;
    bool extracting = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!extracting && scan.is_running() && std::chrono::steady_clock::now() < deadline) {
        if (scan_root.empty()) {
            for (const auto& candidate : list_scans())
                if (std::find(before.begin(), before.end(), candidate) == before.end())
                    scan_root = candidate;
            continue;
        }
        std::error_code ec;
        extracting = fs::exists(scan_root / "level2" / "contents", ec);
    }
    REQUIRE(extracting);
    REQUIRE(::kill(scan.process_id(), SIGTERM) == 0);
    auto r = scan.wait(); // unbounded-wait: allow wait() kills the child at opts.timeout_ms
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE_FALSE(contains(r.stdout_output + r.stderr_output, "notarytool submit"));

    // Nothing the scan started is left running.
    auto orphans = ChildProcess::run("/usr/bin/pgrep", {"-f", scan_root.filename().string()},
                                     ProcessOptions{});
    INFO("still running: " << orphans.stdout_output);
    REQUIRE(orphans.exit_code == 1);
    auto mounted = ChildProcess::run("/sbin/mount", {}, ProcessOptions{});
    REQUIRE_FALSE(contains(mounted.stdout_output, scan_root.filename().string()));
    REQUIRE_FALSE(fs::exists(scan_root));
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "a container that cannot be opened is refused, and share scans its input",
                 "[cli][shellout][ship][share][dev-shared]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("container-unopened", true);
    const auto broken = root / "Broken.zip";
    std::ofstream(broken) << "not a zip archive\n";
    auto r = notarize_dry_run(root, broken);
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE(r.exit_code == 1);
    REQUIRE(contains(r.stderr_output, "cannot check"));
    REQUIRE(contains(r.stderr_output, "zipinfo cannot read its size"));
    REQUIRE(contains(r.stderr_output, "fails closed"));

    const auto pkg = make_container(root, "pkg", true);
    auto shared = run_pulp_in(root, {"ship", "share", pkg.string(), "--dry-run"});
    INFO(shared.stdout_output << shared.stderr_output);
    REQUIRE(shared.exit_code == 1);
    REQUIRE(contains(shared.stderr_output, "development-only dev-shared build"));
    REQUIRE_FALSE(contains(shared.stdout_output, "share plan"));
    fs::remove_all(root);
}
#endif

// ── Linux packaging CLI routing ──────────────────────────────────────────
// Regression guard: `pulp ship package` on Linux must invoke the first-party
// .deb/.tar.gz packagers (ship/platform/linux/package_linux.cpp), NOT fall
// through to the macOS `pkgbuild` path — which produced nothing usable
// off-Apple because `pkgbuild` does not exist on Linux.
TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship package on Linux produces a .deb/.tar.gz, not pkgbuild",
                 "[cli][shellout][ship][linux-package][issue-3327]") {
#if defined(__linux__)
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("linux-deb-route", true);
    make_fake_bundle(root, "VST3", "Foo.vst3");

    auto r = run_pulp_in(root, {"ship", "package", "--version", "1.0.0"}, 60000);
    INFO("stdout: " << r.stdout_output);
    INFO("stderr: " << r.stderr_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);

    auto combined = r.stdout_output + r.stderr_output;
    // Took the Linux packager, not the macOS pkgbuild loop.
    REQUIRE(contains(combined, "Linux"));
    REQUIRE_FALSE(contains(combined, "pkgbuild"));
    REQUIRE_FALSE(contains(combined, ".pkg"));

    // A real artifact landed in artifacts/ — `.deb` when dpkg-deb is present,
    // `.tar.gz` fallback otherwise. Either proves the helpers were reached.
    auto artifacts = root / "artifacts";
    bool found = false;
    if (fs::exists(artifacts)) {
        for (auto& e : fs::directory_iterator(artifacts)) {
            auto ext = e.path().extension().string();
            if (ext == ".deb" || ext == ".gz") { found = true; break; }
        }
    }
    REQUIRE(found);

    fs::remove_all(root);
#else
    SUCCEED("Linux-only packaging route");
#endif
}

// ── Shared shell-out timeout policy ─────────────────────────────────────────
//
// These pin the hang guard every CLI shell-out suite spawns its child with.
// The contract matters because the failure it prevents is silent: a value that
// is too tight turns a loaded machine into an opaque in-child `timed_out`
// instead of letting `ctest --timeout` report which test ran long.

TEST_CASE("shellout timeout defaults to the fixed generous hang guard", "[cli][shellout]") {
    ScopedEnvVar override_var("PULP_TEST_SHELLOUT_TIMEOUT_MS");  // unset for this scope

    REQUIRE(pulp_test_cli::shellout_timeout_ms() ==
            pulp_test_cli::kDefaultShelloutTimeoutMs);

    // The guard must stay far looser than any suite's real work, so that a slow
    // host trips the outer ctest guard (which names the test and elapsed time)
    // rather than this one. The old per-file 10s value is what failed the gate.
    REQUIRE(pulp_test_cli::kDefaultShelloutTimeoutMs >= 60000);
}

TEST_CASE("shellout timeout honours the env override", "[cli][shellout]") {
    ScopedEnvVar override_var("PULP_TEST_SHELLOUT_TIMEOUT_MS");

    override_var.set("5000");
    REQUIRE(pulp_test_cli::shellout_timeout_ms() == 5000);

    override_var.set("240000");
    REQUIRE(pulp_test_cli::shellout_timeout_ms() == 240000);
}

TEST_CASE("shellout timeout falls back to the default on unusable overrides",
          "[cli][shellout]") {
    ScopedEnvVar override_var("PULP_TEST_SHELLOUT_TIMEOUT_MS");

    // A partial parse must not silently become a 30ms timeout.
    for (const char* bad : {"", "abc", "30s", "0", "-1", " ", "12.5"}) {
        override_var.set(bad);
        INFO("override value: '" << bad << "'");
        REQUIRE(pulp_test_cli::shellout_timeout_ms() ==
                pulp_test_cli::kDefaultShelloutTimeoutMs);
    }
}

// The hardened-runtime JIT policy `pulp ship sign` / `ship share` apply before
// any codesign or signing preflight runs. allow-jit is the approved JIT
// entitlement. For a V8 / JavaScriptCore build an app must grant it; a plug-in
// bundle runs under its host's entitlements, so the default ship entitlements
// (no JIT) are correct for it. Asking for executable memory any other way
// without allow-jit is refused for every artifact.
namespace {

fs::path write_entitlements(const fs::path& path, std::initializer_list<std::string_view> keys) {
    std::ofstream plist(path);
    plist << "<plist version=\"1.0\"><dict>\n";
    for (auto key : keys)
        plist << "    <key>" << key << "</key>\n    <true/>\n";
    plist << "</dict></plist>\n";
    return path;
}

void set_engine(const fs::path& root, std::string_view engine) {
    std::ofstream cache(root / "build" / "CMakeCache.txt");
    cache << "CMAKE_HOME_DIRECTORY:INTERNAL=" << root.string() << "\n"
          << "PULP_JS_ENGINE:STRING=" << engine << "\n";
}

const std::string kRefusal = "refusing to sign";

} // namespace

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship sign admits a JIT-engine plug-in signed with the default entitlements",
                 "[cli][shellout][ship][entitlements][security]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("jit-plugin-default", /*with_build_cache=*/true);
    set_engine(root, "v8");
    make_fake_bundle(root, "VST3", "JitPlugin.vst3");
    write_signing_doctor_stub(root);

    // No --entitlements: the documented default ship entitlements apply.
    auto r = run_pulp_in(root, {"ship", "sign", "--identity", "fake-id"});
    REQUIRE_FALSE(r.timed_out);
    auto combined = r.stdout_output + r.stderr_output;
    INFO(combined);
    REQUIRE_FALSE(contains(combined, kRefusal));
    REQUIRE(contains(combined, "Signing JitPlugin"));
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship sign refuses executable memory requested without allow-jit",
                 "[cli][shellout][ship][entitlements][security]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("jit-unapproved", /*with_build_cache=*/true);
    make_fake_bundle(root, "VST3", "JitPlugin.vst3");
    write_signing_doctor_stub(root);

    for (auto engine : {"v8", "quickjs"}) {
        set_engine(root, engine);
        for (auto key : {"com.apple.security.cs.allow-unsigned-executable-memory",
                         "com.apple.security.cs.disable-executable-page-protection"}) {
            auto plist = write_entitlements(root / "unapproved.plist", {key});
            auto r = run_pulp_in(
                root, {"ship", "sign", "--identity", "fake-id", "--entitlements", plist.string()});
            REQUIRE_FALSE(r.timed_out);
            auto combined = r.stdout_output + r.stderr_output;
            INFO(engine << " " << key << "\n" << combined);
            REQUIRE(r.exit_code != 0);
            REQUIRE(contains(combined, kRefusal));
            REQUIRE(contains(combined, key));
            REQUIRE_FALSE(contains(combined, "Signing JitPlugin"));
        }
    }

    // Control: the same request alongside allow-jit gets past the policy.
    set_engine(root, "v8");
    auto paired = write_entitlements(root / "paired.plist",
                                     {"com.apple.security.cs.allow-jit",
                                      "com.apple.security.cs.allow-unsigned-executable-memory"});
    auto r = run_pulp_in(
        root, {"ship", "sign", "--identity", "fake-id", "--entitlements", paired.string()});
    REQUIRE_FALSE(r.timed_out);
    INFO(r.stdout_output + r.stderr_output);
    REQUIRE_FALSE(contains(r.stdout_output + r.stderr_output, kRefusal));
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship sign refuses a JIT-engine app whose entitlements lack allow-jit",
                 "[cli][shellout][ship][entitlements][security]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("jit-app", /*with_build_cache=*/true);
    set_engine(root, "v8");
    auto app = root / "JitApp.app";
    make_fake_standalone_app(app, "JitApp");
    write_signing_doctor_stub(root);

    auto no_jit =
        write_entitlements(root / "no-jit.plist", {"com.apple.security.device.audio-input"});
    auto refused = run_pulp_in(root, {"ship", "sign", "--identity", "fake-id", "--path",
                                      app.string(), "--entitlements", no_jit.string()});
    REQUIRE_FALSE(refused.timed_out);
    auto combined = refused.stdout_output + refused.stderr_output;
    INFO(combined);
    REQUIRE(refused.exit_code != 0);
    REQUIRE(contains(combined, "allow-jit"));
    REQUIRE(contains(combined, "PULP_JS_ENGINE=v8"));
    REQUIRE_FALSE(contains(combined, "Signing JitApp"));

    // Control: the same app with allow-jit granted gets past the policy (and
    // then fails on the fake identity, or succeeds, but not on entitlements).
    auto with_jit = write_entitlements(root / "jit.plist", {"com.apple.security.cs.allow-jit"});
    auto admitted = run_pulp_in(root, {"ship", "sign", "--identity", "fake-id", "--path",
                                       app.string(), "--entitlements", with_jit.string()});
    REQUIRE_FALSE(admitted.timed_out);
    INFO(admitted.stdout_output + admitted.stderr_output);
    REQUIRE_FALSE(contains(admitted.stdout_output + admitted.stderr_output, kRefusal));

    // A QuickJS app needs no JIT grant.
    set_engine(root, "quickjs");
    auto quickjs = run_pulp_in(root, {"ship", "sign", "--identity", "fake-id", "--path",
                                      app.string(), "--entitlements", no_jit.string()});
    REQUIRE_FALSE(quickjs.timed_out);
    REQUIRE_FALSE(contains(quickjs.stdout_output + quickjs.stderr_output, kRefusal));
    fs::remove_all(root);
}

#ifdef __APPLE__
TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship share applies the JIT entitlement policy to an app",
                 "[cli][shellout][ship][share][entitlements][security]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("jit-share", /*with_build_cache=*/true);
    set_engine(root, "v8");
    auto app = root / "JitShare.app";
    make_fake_standalone_app(app, "JitShare");

    auto no_jit =
        write_entitlements(root / "no-jit.plist", {"com.apple.security.device.audio-input"});
    auto refused = run_pulp_in(
        root, {"ship", "share", app.string(), "--entitlements", no_jit.string(), "--dry-run"});
    REQUIRE_FALSE(refused.timed_out);
    auto combined = refused.stdout_output + refused.stderr_output;
    INFO(combined);
    REQUIRE(refused.exit_code != 0);
    REQUIRE(contains(combined, "PULP_JS_ENGINE=v8"));
    REQUIRE_FALSE(contains(combined, "share plan"));

    auto with_jit = write_entitlements(root / "jit.plist", {"com.apple.security.cs.allow-jit"});
    auto admitted = run_pulp_in(
        root, {"ship", "share", app.string(), "--entitlements", with_jit.string(), "--dry-run"});
    REQUIRE_FALSE(admitted.timed_out);
    INFO(admitted.stdout_output + admitted.stderr_output);
    REQUIRE(admitted.exit_code == 0);
    REQUIRE(contains(admitted.stdout_output + admitted.stderr_output, "share plan"));
    fs::remove_all(root);
}
#endif

// ── PULP_DEV_BUILD: ship builds build-ship/ instead of refusing ──────────────
//
// A `pulp build` dir is a dev build (PULP_DEV_BUILD=ON records the on-disk
// ui.js hot-reload path). `pulp ship` must neither ship it nor refuse it: the
// artifact-producing subcommands configure and build <root>/build-ship with
// PULP_DEV_BUILD=OFF and ship from there. The fake project configures with no
// languages so the shippable configure is a sub-second CMake run.

namespace {

fs::path make_dev_build_project(std::string_view name) {
    auto root = make_fake_project(name, true);
    {
        std::ofstream cmake(root / "CMakeLists.txt");
        cmake << "cmake_minimum_required(VERSION 3.22)\n"
              << "project(FakeShipPlugin VERSION 2.3.4 LANGUAGES NONE)\n";
    }
    {
        std::ofstream cache(root / "build" / "CMakeCache.txt", std::ios::app);
        cache << "CMAKE_BUILD_TYPE:STRING=Release\n"
              << "PULP_ENABLE_ARA:BOOL=ON\n"
              << "PULP_DEV_BUILD:BOOL=ON\n";
    }
    return root;
}

} // namespace

TEST_CASE_METHOD(
    ShipShelloutFixture,
    "pulp ship package on a dev build configures and builds build-ship instead of refusing",
    "[cli][shellout][ship][dev-build]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_dev_build_project("dev-build-package");
    ScopedEnvVar leases("PULP_TARTCI_LEASES", "0");

    auto r = run_pulp_in(root, {"ship", "package"});
    REQUIRE_FALSE(r.timed_out);
    const auto combined = r.stdout_output + r.stderr_output;
    INFO(combined);
    REQUIRE(contains(combined, "is a dev build"));
    REQUIRE(contains(combined, "build-ship"));
    REQUIRE_FALSE(contains(combined, "refusing"));
    // The shippable build was configured from the dev cache with the option off.
    REQUIRE(fs::exists(root / "build-ship" / "CMakeCache.txt"));
    const auto ship_cache = read_text_file(root / "build-ship" / "CMakeCache.txt");
    REQUIRE(contains(ship_cache, "PULP_DEV_BUILD:BOOL=OFF"));
    REQUIRE_FALSE(contains(ship_cache, "PULP_DEV_BUILD:BOOL=ON"));
    // Every other switch the developer configured came along.
    REQUIRE(contains(ship_cache, "PULP_ENABLE_ARA:BOOL=ON"));
    REQUIRE(fs::exists(root / "build-ship" / "pulp-ship-initial-cache.cmake"));
    // Packaging then ran against build-ship, which holds no plug-ins.
    REQUIRE(r.exit_code != 0);
    REQUIRE(contains(combined, "build-ship"));
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship --allow-dev-build ships the dev build dir and says so",
                 "[cli][shellout][ship][dev-build]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_dev_build_project("dev-build-allowed");
    ScopedEnvVar leases("PULP_TARTCI_LEASES", "0");

    auto r = run_pulp_in(root, {"ship", "package", "--allow-dev-build"});
    REQUIRE_FALSE(r.timed_out);
    const auto combined = r.stdout_output + r.stderr_output;
    INFO(combined);
    REQUIRE(contains(combined, "--allow-dev-build was passed"));
    REQUIRE_FALSE(contains(combined, "Building the shippable build"));
    REQUIRE_FALSE(fs::exists(root / "build-ship"));
    fs::remove_all(root);
}

TEST_CASE_METHOD(
    ShipShelloutFixture,
    "pulp ship sign --path on a dev build signs the named artifact without building build-ship",
    "[cli][shellout][ship][dev-build]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_dev_build_project("dev-build-sign-path");
    ScopedEnvVar leases("PULP_TARTCI_LEASES", "0");

    // The artifact is explicit, so the dev build dir is never a reason to
    // configure and build a second tree; the missing path is reported as such.
    auto r = run_pulp_in(root, {"ship", "sign", "--identity", "Developer ID Application: Fake",
                                "--path", (root / "does-not-exist.app").string()});
    REQUIRE_FALSE(r.timed_out);
    const auto combined = r.stdout_output + r.stderr_output;
    INFO(combined);
    REQUIRE(contains(combined, "--path not found"));
    REQUIRE_FALSE(contains(combined, "Building the shippable build"));
    REQUIRE_FALSE(fs::exists(root / "build-ship"));
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship check names the shippable build dir a dev build will ship from",
                 "[cli][shellout][ship][dev-build]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_dev_build_project("dev-build-check");

    // Not built yet: check reads build/ and says what sign/package will do.
    auto r = run_pulp_in(root, {"ship", "check"});
    REQUIRE_FALSE(r.timed_out);
    auto combined = r.stdout_output + r.stderr_output;
    INFO(combined);
    REQUIRE(contains(combined, "is a dev build"));
    REQUIRE(contains(combined, "build-ship"));
    REQUIRE(contains(combined, "not built yet"));

    // Once build-ship exists, every read-only subcommand reads it.
    fs::create_directories(root / "build-ship");
    std::ofstream(root / "build-ship" / "CMakeCache.txt")
        << "CMAKE_HOME_DIRECTORY:INTERNAL=" << root.string() << "\nPULP_DEV_BUILD:BOOL=OFF\n";
    r = run_pulp_in(root, {"ship", "check"});
    REQUIRE_FALSE(r.timed_out);
    combined = r.stdout_output + r.stderr_output;
    INFO(combined);
    REQUIRE(contains(combined, "reading build-ship/"));
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship notarize on a dev build without build-ship points at package",
                 "[cli][shellout][ship][dev-build]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_dev_build_project("dev-build-notarize");
    auto r = run_pulp_in(root, {"ship", "notarize", "--dry-run"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    const auto combined = r.stdout_output + r.stderr_output;
    INFO(combined);
    REQUIRE(contains(combined, "has not been built yet"));
    REQUIRE(contains(combined, "pulp ship package"));
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship package refuses a shippable build that lacks a dev-build artifact",
                 "[cli][shellout][ship][dev-build]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_dev_build_project("dev-build-artifact-set");
    ScopedEnvVar leases("PULP_TARTCI_LEASES", "0");
    // The dev build holds an AAX bundle the fresh build-ship (no languages, no
    // targets) can never produce.
    fs::create_directories(root / "build" / "AAX" / "Fake.aaxplugin");

    auto r = run_pulp_in(root, {"ship", "package"});
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    const auto combined = r.stdout_output + r.stderr_output;
    INFO(combined);
    REQUIRE(contains(combined, "refusing to ship from"));
    REQUIRE(contains(combined, "AAX/Fake.aaxplugin"));
    REQUIRE_FALSE(fs::exists(root / "artifacts"));
    fs::remove_all(root);
}

// The ship-time release-artifact scan: `pulp ship check` (and sign / package,
// which share the guard) runs tools/cmake/PulpReleaseArtifactScan.cmake over
// the native binaries of the bundles it is about to vouch for, with the gates
// the build's cache proves. The cases plant a real Mach-O fixture, append a
// forbidden marker to it, and drive the CLI; the scanner and its list are the
// real ones, copied from the checkout into the fake project's source tree.
#if defined(__APPLE__) && defined(PULP_SHIP_STRIP_FIXTURE) && defined(PULP_SOURCE_DIR)
namespace {

// A fake project whose build cache records a release-style configure and whose
// source tree carries the real scanner, so `pulp ship` finds both.
fs::path make_scannable_project(std::string_view name, std::string_view dev_build) {
    auto root = make_fake_project(name, true);
    {
        std::ofstream cache(root / "build" / "CMakeCache.txt", std::ios::app);
        cache << "PULP_TRACING:BOOL=OFF\nPULP_DEV_BUILD:BOOL=" << dev_build << "\n";
    }
    fs::create_directories(root / "tools" / "cmake");
    for (const char* file : {"PulpReleaseArtifactScan.cmake", "release_artifact_forbidden.json"})
        fs::copy_file(fs::path(PULP_SOURCE_DIR) / "tools" / "cmake" / file,
                      root / "tools" / "cmake" / file, fs::copy_options::overwrite_existing);
    return root;
}

// Appends a forbidden string marker to the bundle's executable. The image's
// load commands are untouched, so nm still reads it; file(STRINGS) sees the
// marker as one printable run.
void plant_marker(const fs::path& bundle, std::string_view name, std::string_view marker) {
    std::ofstream out(bundle / "Contents" / "MacOS" / std::string(name),
                      std::ios::binary | std::ios::app);
    out << "\n" << marker << "\n";
}

} // namespace

TEST_CASE_METHOD(
    ShipShelloutFixture,
    "pulp ship check rejects a dev profile watcher even when development hooks are off",
    "[cli][shellout][ship][artifact-scan]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    const auto root = make_scannable_project("artifact-scan-watcher", "OFF");
    {
        std::ofstream cache(root / "build" / "CMakeCache.txt", std::ios::app);
        cache << "PULP_PROFILE:STRING=dev\nPULP_DEV_SHARED_UI:BOOL=OFF\n"
              << "PULP_RELOAD_DEV_WATCHER:INTERNAL=1\n";
    }
    const auto bundle = make_module_bundle(root, "VST3", "Watcher", ".vst3");
    const auto clean = run_pulp_in(root, {"ship", "check"});
    INFO(clean.stdout_output << clean.stderr_output);
    REQUIRE_FALSE(clean.timed_out);
    REQUIRE(clean.exit_code == 0);

    plant_marker(bundle, "Watcher", "PULP_RELOAD_DEV_WATCHER_ACTIVE");
    const auto dirty = run_pulp_in(root, {"ship", "check"});
    INFO(dirty.stdout_output << dirty.stderr_output);
    REQUIRE_FALSE(dirty.timed_out);
    REQUIRE(dirty.exit_code == 1);
    CHECK(contains(dirty.stderr_output, "reload.watcher-armed-literal"));
    CHECK(contains(dirty.stderr_output, "reload-ship"));
    fs::remove_all(root);
}

TEST_CASE_METHOD(
    ShipShelloutFixture,
    "pulp ship check refuses a bundle carrying a forbidden release marker and names it",
    "[cli][shellout][ship][artifact-scan]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_scannable_project("artifact-scan-dirty", "OFF");
    auto bundle = make_module_bundle(root, "VST3", "Leaky", ".vst3");
    plant_marker(bundle, "Leaky", "PULP_SKP_CAPTURE_DIR");

    auto r = run_pulp_in(root, {"ship", "check"});
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    REQUIRE(contains(r.stderr_output,
                     "refusing to check an artifact that carries a forbidden release marker"));
    REQUIRE(contains(r.stderr_output, "devenv.skp-capture-dir"));
    REQUIRE(contains(r.stderr_output, "dev-env-off"));
    REQUIRE(contains(r.stderr_output, "--skip-artifact-scan"));
    // The signing report still ran before the verdict.
    REQUIRE(contains(r.stdout_output, "Leaky.vst3: unsigned"));

    // JSON keeps stdout one document and carries the verdict; the report follows on stderr.
    auto json = run_pulp_in(root, {"ship", "check", "--json"});
    REQUIRE(json.exit_code == 1);
    REQUIRE(json.stdout_output.rfind("{\"inspector_capabilities\"", 0) == 0);
    REQUIRE(contains(json.stdout_output, "\"artifact_scan\":\"forbidden-marker\""));
    REQUIRE(contains(json.stderr_output, "devenv.skp-capture-dir"));

    // The deliberate override is loud and succeeds.
    auto skipped = run_pulp_in(root, {"ship", "check", "--skip-artifact-scan"});
    REQUIRE(skipped.exit_code == 0);
    REQUIRE(contains(skipped.stderr_output,
                     "release-artifact scan skipped because --skip-artifact-scan was passed"));
    auto skipped_json = run_pulp_in(root, {"ship", "check", "--skip-artifact-scan", "--json"});
    REQUIRE(skipped_json.exit_code == 0);
    REQUIRE(contains(skipped_json.stdout_output, "\"artifact_scan\":\"overridden\""));
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship check passes a clean bundle and reports the gates it scanned under",
                 "[cli][shellout][ship][artifact-scan]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_scannable_project("artifact-scan-clean", "OFF");
    make_module_bundle(root, "CLAP", "Clean", ".clap");

    auto r = run_pulp_in(root, {"ship", "check"});
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    REQUIRE(contains(r.stdout_output, "release-artifact scan clean over 1 binary"));
    REQUIRE(contains(r.stdout_output, "tracing-off"));
    REQUIRE(contains(r.stdout_output, "dev-env-off"));
    auto json = run_pulp_in(root, {"ship", "check", "--json"});
    REQUIRE(json.exit_code == 0);
    REQUIRE(contains(json.stdout_output, "\"artifact_scan\":\"clean\""));
    fs::remove_all(root);
}

TEST_CASE_METHOD(
    ShipShelloutFixture,
    "pulp ship check scans under the gates the cache proves, so a dev build keeps its hooks",
    "[cli][shellout][ship][artifact-scan]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    // PULP_DEV_BUILD=ON: dev-env-off is not a gate, so the dev-env marker is
    // allowed; tracing-off still is, so the tracing sentinel is not.
    auto root = make_scannable_project("artifact-scan-dev", "ON");
    auto bundle = make_module_bundle(root, "VST3", "DevLoop", ".vst3");
    plant_marker(bundle, "DevLoop", "PULP_SKP_CAPTURE_DIR");

    auto allowed = run_pulp_in(root, {"ship", "check"});
    INFO(allowed.stdout_output << allowed.stderr_output);
    REQUIRE(allowed.exit_code == 0);
    REQUIRE(contains(allowed.stdout_output, "release-artifact scan clean"));
    REQUIRE_FALSE(contains(allowed.stdout_output, "dev-env-off"));

    plant_marker(bundle, "DevLoop", "PULP_TRACING_COMPILED_IN__DO_NOT_SHIP");
    auto refused = run_pulp_in(root, {"ship", "check"});
    INFO(refused.stdout_output << refused.stderr_output);
    REQUIRE(refused.exit_code == 1);
    REQUIRE(contains(refused.stderr_output, "tracing.ship-sentinel"));
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship check skips the scan, and says so, when the build recorded no gate",
                 "[cli][shellout][ship][artifact-scan]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    // The plain fake project: a cache with only CMAKE_HOME_DIRECTORY.
    auto root = make_fake_project("artifact-scan-ungated", true);
    auto bundle = make_module_bundle(root, "VST3", "Ungated", ".vst3");
    plant_marker(bundle, "Ungated", "PULP_SKP_CAPTURE_DIR");

    auto r = run_pulp_in(root, {"ship", "check"});
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE(r.exit_code == 0);
    REQUIRE(contains(r.stdout_output,
                     "release-artifact scan skipped: the build recorded none of the options"));
    auto json = run_pulp_in(root, {"ship", "check", "--json"});
    REQUIRE(json.exit_code == 0);
    REQUIRE(contains(json.stdout_output, "\"artifact_scan\":\"skipped\""));
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship sign refuses to sign a bundle carrying a forbidden release marker",
                 "[cli][shellout][ship][artifact-scan]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_scannable_project("artifact-scan-sign", "OFF");
    auto bundle = make_module_bundle(root, "CLAP", "LeakySign", ".clap");
    write_default_entitlements(root);
    plant_marker(bundle, "LeakySign", "PULP_RELOAD_LOGIC_PATH");

    auto r = run_pulp_in(root, {"ship", "sign", "--identity", "-"});
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    REQUIRE(contains(r.stderr_output,
                     "refusing to sign an artifact that carries a forbidden release marker"));
    REQUIRE(contains(r.stderr_output, "devenv.reload-logic-path"));
    REQUIRE_FALSE(contains(r.stdout_output, "Signed 1 bundles."));

    // --path takes the same guard.
    auto path_sign =
        run_pulp_in(root, {"ship", "sign", "--identity", "-", "--path", bundle.string()});
    REQUIRE(path_sign.exit_code == 1);
    REQUIRE(contains(path_sign.stderr_output, "devenv.reload-logic-path"));

    // The override gets past the scan, loudly; what codesign then makes of a
    // fixture with bytes appended past its segments is its own business, so
    // only the scan's behavior is asserted here (check proves the override's
    // exit code on the same guard).
    auto overridden =
        run_pulp_in(root, {"ship", "sign", "--identity", "-", "--skip-artifact-scan"});
    INFO(overridden.stdout_output << overridden.stderr_output);
    REQUIRE(contains(overridden.stderr_output, "--skip-artifact-scan was passed"));
    REQUIRE_FALSE(contains(overridden.stderr_output, "forbidden release marker"));
    fs::remove_all(root);
}

TEST_CASE_METHOD(ShipShelloutFixture,
                 "a scan that cannot reach a verdict refuses as scan-error, not as a marker hit",
                 "[cli][shellout][ship][artifact-scan]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    // A symlink as the --path artifact: the scan refuses to follow it.
    auto root = make_scannable_project("artifact-scan-error", "OFF");
    auto bundle = make_module_bundle(root, "CLAP", "Linked", ".clap");
    write_default_entitlements(root);
    const auto alias = root / "Alias.clap";
    std::error_code ec;
    fs::create_directory_symlink(bundle, alias, ec);
    REQUIRE_FALSE(ec);
    auto r = run_pulp_in(root, {"ship", "sign", "--identity", "-", "--path", alias.string()});
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    REQUIRE(contains(r.stderr_output, "could not reach a verdict"));
    REQUIRE(contains(r.stderr_output, "a symlink is not scanned"));
    REQUIRE_FALSE(contains(r.stderr_output, "forbidden release marker"));
    fs::remove_all(root);

    // A bundle path carrying the CMake list separator cannot reach the
    // scanner; check reports it as scan-error in JSON, distinct from a hit.
    auto odd = make_scannable_project("artifact;scan", "OFF");
    make_module_bundle(odd, "VST3", "Odd", ".vst3");
    auto json = run_pulp_in(odd, {"ship", "check", "--json"});
    INFO(json.stdout_output << json.stderr_output);
    REQUIRE(json.exit_code == 1);
    REQUIRE(contains(json.stdout_output, "\"artifact_scan\":\"scan-error\""));
    REQUIRE(contains(json.stderr_output, "';'"));
    auto text = run_pulp_in(odd, {"ship", "check"});
    REQUIRE(text.exit_code == 1);
    REQUIRE(contains(text.stderr_output, "could not reach a verdict"));
    fs::remove_all(odd);
}
#endif

#if defined(_WIN32)
// The scanner needs a POSIX shell and nm, so on Windows the scan is skipped
// with a line saying so; it must never refuse a signing there.
TEST_CASE_METHOD(ShipShelloutFixture,
                 "pulp ship check skips the release-artifact scan on Windows and says so",
                 "[cli][shellout][ship][artifact-scan]") {
    if (!binary_exists()) {
        SKIP("pulp binary not built");
    }
    auto root = make_fake_project("artifact-scan-windows", true);
    {
        std::ofstream cache(root / "build" / "CMakeCache.txt", std::ios::app);
        cache << "PULP_TRACING:BOOL=OFF\nPULP_DEV_BUILD:BOOL=OFF\n";
    }
    auto r = run_pulp_in(root, {"ship", "check"});
    INFO(r.stdout_output << r.stderr_output);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    REQUIRE(contains(r.stdout_output, "release-artifact scan skipped: not supported on Windows"));
    REQUIRE_FALSE(contains(r.stderr_output, "forbidden release marker"));
    auto json = run_pulp_in(root, {"ship", "check", "--json"});
    REQUIRE(json.exit_code == 0);
    REQUIRE(contains(json.stdout_output, "\"artifact_scan\":\"skipped\""));
    fs::remove_all(root);
}
#endif
