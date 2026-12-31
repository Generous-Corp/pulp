// CLI lifecycle-command shell-out tests — pulp doctor, pulp dev,
// pulp design, pulp sdk, pulp upgrade. All five commands sit in the
// "lifecycle / diagnostics" surface of the CLI: they help users
// inspect and maintain their dev environment rather than building or
// shipping a plugin. They share the shell-out contract: PULP_HOME
// tmpdir, binary_exists guard, and ProcessResult stdout/exit_code
// assertions.

#include "support/unique_temp_dir.hpp"
#include "test_cli_shellout_helpers.hpp"

#ifndef PULP_TEST_CONTROL_HEALTH_ENABLED
#define PULP_TEST_CONTROL_HEALTH_ENABLED 0
#endif

#if PULP_TEST_CONTROL_HEALTH_ENABLED
#include <pulp/events/interprocess_connection.hpp>
#endif

#include <condition_variable>
#include <mutex>

using namespace pulp::platform;
namespace fs = std::filesystem;
using namespace pulp_test_cli;

namespace {

fs::path control_runtime_directory_for(const fs::path& runtime_root) {
#ifdef _WIN32
    return runtime_root / "Pulp-Control";
#else
    return runtime_root / ("pulp-control-" + std::to_string(::geteuid()));
#endif
}

} // namespace

TEST_CASE("native version probes preserve a pending upgrade for the next command",
          "[cli][shellout][version][passive]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    const auto home = unique_temp_dir("pulp-passive-version");
    fs::create_directories(home);
    ScopedEnvVar pulp_home("PULP_HOME");
    pulp_home.set(home.string());
    ScopedEnvVar updates("PULP_UPDATE_CHECK_DISABLED");
    updates.set("1");
    // Read the version from the compiled CLI itself. This keeps the test
    // independent of undeclared checkout files and out-of-tree working dirs.
    const auto version_probe = exec(pulp_binary().string(), {"version"}, 30000);
    REQUIRE_FALSE(version_probe.timed_out);
    REQUIRE(version_probe.exit_code == 0);
    constexpr std::string_view sdk_prefix = "Pulp SDK version: ";
    const auto sdk_start = version_probe.stdout_output.find(sdk_prefix);
    REQUIRE(sdk_start != std::string::npos);
    const auto sdk_value_start = sdk_start + sdk_prefix.size();
    const auto sdk_end = version_probe.stdout_output.find_first_of("\r\n", sdk_value_start);
    REQUIRE(sdk_end != std::string::npos);
    const auto sdk =
        version_probe.stdout_output.substr(sdk_value_start, sdk_end - sdk_value_start);
    const auto marker = home / "pending-upgrade";
    const auto pending = "{\"version\":\"" + sdk + "\",\"staged_at\":1,\"binary\":\"\"}\n";
    const auto binary = home / pulp_binary().filename();
    const auto tombstone = fs::path(binary.string() + ".pulp.old");
    REQUIRE(fs::copy_file(pulp_binary(), binary));
    write_text(marker, pending);
    write_text(tombstone, "old binary");
    {
        ScopedCurrentPath cwd(home);
        const auto probe = exec(binary.string(), {"version"}, 30000);
        REQUIRE_FALSE(probe.timed_out);
        REQUIRE(probe.exit_code == 0);
        CHECK(probe.stdout_output.find("Pulp SDK version: " + sdk) != std::string::npos);
        CHECK(probe.stderr_output.empty());
        CHECK(read_file(marker) == pending);
        CHECK(read_file(tombstone) == "old binary");

        // Outside a project this explicit command must still process both files.
        const auto check = exec(binary.string(), {"version", "check"}, 30000);
        REQUIRE_FALSE(check.timed_out);
        CHECK(check.exit_code == 1);
        CHECK(check.stderr_output.find("not in a Pulp project directory") != std::string::npos);
        CHECK(check.stderr_output.find("upgraded to v" + sdk) != std::string::npos);
        CHECK_FALSE(fs::exists(marker));
        CHECK_FALSE(fs::exists(tombstone));
    }
    fs::remove_all(home);
}

// #682 — PULP_DEBUG=1 must emit timestamped phase markers to stderr so
// future "pulp hung at 0% CPU" reports pin themselves. Unset by default
// it must stay silent so scripts that parse stderr aren't affected.
TEST_CASE("PULP_DEBUG=1 surfaces phase markers to stderr (#682)", "[cli][shellout][issue-682]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    // Disable the update-check network path so the test stays offline
    // and deterministic — we're testing the instrumentation hook, not
    // the network dependency.
    ScopedEnvVar update_disabled("PULP_UPDATE_CHECK_DISABLED");
    update_disabled.set("1");

    SECTION("unset: stderr stays free of phase markers") {
        pulp_unsetenv("PULP_DEBUG");
        auto r = run_pulp({"doctor", "--versions"});
        REQUIRE(r.exit_code == 0);
        REQUIRE(r.stderr_output.find("[pulp-debug") == std::string::npos);
    }

    SECTION("PULP_DEBUG=1: emits markers on stderr, not stdout") {
        pulp_setenv("PULP_DEBUG", "1", 1);
        auto r = run_pulp({"doctor", "--versions"});
        REQUIRE(r.exit_code == 0);
        REQUIRE(r.stderr_output.find("[pulp-debug") != std::string::npos);
        REQUIRE(r.stderr_output.find("update-banner") != std::string::npos);
        REQUIRE(r.stdout_output.find("[pulp-debug") == std::string::npos);
        pulp_unsetenv("PULP_DEBUG");
    }

    SECTION("PULP_DEBUG=0: treated as off, no markers") {
        pulp_setenv("PULP_DEBUG", "0", 1);
        auto r = run_pulp({"doctor", "--versions"});
        REQUIRE(r.exit_code == 0);
        REQUIRE(r.stderr_output.find("[pulp-debug") == std::string::npos);
        pulp_unsetenv("PULP_DEBUG");
    }

}

TEST_CASE("status and doctor observe an absent control broker without side effects",
          "[cli][shellout][doctor][control][observational]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    auto temp_root = unique_temp_dir("pulp-cli-control-health-absent");
    auto project = temp_root / "project";
    auto fake_bin = temp_root / "fake-bin";
    auto sentinel = temp_root / "broker-launched";
    fs::create_directories(project);
    fs::create_directories(fake_bin);
    {
        std::ofstream file(project / "pulp.toml");
        file << "[pulp]\nsdk_version = \"latest\"\n";
    }
#ifndef _WIN32
    auto fake_broker = fake_bin / "pulp-control-broker";
    {
        std::ofstream file(fake_broker);
        file << "#!/bin/sh\nprintf launched > \"$PULP_CONTROL_BROKER_SENTINEL\"\n";
    }
    fs::permissions(fake_broker, fs::perms::owner_all, fs::perm_options::replace);
#endif

    ScopedEnvVar temp_dir("TMPDIR");
    ScopedEnvVar path("PATH");
    ScopedEnvVar sentinel_env("PULP_CONTROL_BROKER_SENTINEL");
    ScopedEnvVar updates("PULP_UPDATE_CHECK_DISABLED");
    temp_dir.set(temp_root.string());
    path.set(fake_bin.string());
    sentinel_env.set(sentinel.string());
    updates.set("1");

    const auto runtime_dir = control_runtime_directory_for(temp_root);
    REQUIRE_FALSE(fs::exists(runtime_dir));

    const auto status = run_pulp_in_directory(project, {"status"});
    INFO("status stdout: " << status.stdout_output);
    INFO("status stderr: " << status.stderr_output);
    REQUIRE_FALSE(status.timed_out);
    REQUIRE(status.exit_code == 0);
    REQUIRE(status.stdout_output.find("Control broker: unavailable") != std::string::npos);
    REQUIRE_FALSE(fs::exists(runtime_dir));
    REQUIRE_FALSE(fs::exists(sentinel));

    const auto doctor = run_pulp_in_directory(project, {"doctor", "--only", "Control broker"});
    INFO("doctor stdout: " << doctor.stdout_output);
    INFO("doctor stderr: " << doctor.stderr_output);
    REQUIRE_FALSE(doctor.timed_out);
    REQUIRE(doctor.exit_code == 0);
    REQUIRE(doctor.stdout_output.find("Control broker") != std::string::npos);
    REQUIRE(doctor.stdout_output.find("unavailable") != std::string::npos);
    REQUIRE(doctor.stdout_output.find("optional skipped") != std::string::npos);
    REQUIRE(doctor.stdout_output.find("Installed SDK") == std::string::npos);
    REQUIRE_FALSE(fs::exists(runtime_dir));
    REQUIRE_FALSE(fs::exists(sentinel));

    std::error_code ignored;
    fs::remove_all(temp_root, ignored);
}

TEST_CASE("status and doctor describe an accepting untrusted carrier as reachable-unverified",
          "[cli][shellout][doctor][control][identity]") {
#if PULP_TEST_CONTROL_HEALTH_ENABLED && !defined(_WIN32)
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    const auto temp_root =
        fs::path{"/tmp"} /
        ("pulp-ctl-" + std::to_string(::getpid()) + "-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    auto project = temp_root / "project";
    auto runtime_dir = control_runtime_directory_for(temp_root);
    auto endpoint = runtime_dir / "broker.sock";
    fs::create_directories(project);
    fs::create_directories(runtime_dir);
    fs::permissions(runtime_dir, fs::perms::owner_all, fs::perm_options::replace);
    {
        std::ofstream file(project / "pulp.toml");
        file << "[pulp]\nsdk_version = \"latest\"\n";
    }

    std::mutex connections_mutex;
    std::condition_variable connection_accepted;
    std::vector<std::unique_ptr<pulp::events::InterprocessConnection>> connections;
    unsigned accepted_connections = 0;
    std::atomic<unsigned> messages{0};
    pulp::events::InterprocessConnectionServer server;
    server.on_client_connected = [&](std::unique_ptr<pulp::events::InterprocessConnection> c) {
        c->set_on_message([&](const void*, std::size_t) { ++messages; });
        std::lock_guard lock(connections_mutex);
        connections.push_back(std::move(c));
        ++accepted_connections;
        connection_accepted.notify_all();
    };
    REQUIRE(server.start(endpoint.string(), pulp::events::IpcTransport::LocalSocket));

    ScopedEnvVar temp_dir("TMPDIR");
    ScopedEnvVar updates("PULP_UPDATE_CHECK_DISABLED");
    temp_dir.set(temp_root.string());
    updates.set("1");

    const auto status = run_pulp_in_directory(project, {"status"});
    INFO("status stdout: " << status.stdout_output);
    INFO("status stderr: " << status.stderr_output);
    REQUIRE_FALSE(status.timed_out);
    REQUIRE(status.exit_code == 0);
    REQUIRE(status.stdout_output.find("Control broker: reachable-unverified") != std::string::npos);
    REQUIRE(status.stdout_output.find("broker identity was not verified") != std::string::npos);
    REQUIRE(status.stdout_output.find("healthy-verified") == std::string::npos);
    {
        std::unique_lock lock(connections_mutex);
        REQUIRE(connection_accepted.wait_for(lock, std::chrono::seconds(1),
                                             [&] { return accepted_connections >= 1; }));
        connections.clear();
    }

    const auto doctor = run_pulp_in_directory(project, {"doctor", "--only", "Control broker"});
    INFO("doctor stdout: " << doctor.stdout_output);
    INFO("doctor stderr: " << doctor.stderr_output);
    REQUIRE_FALSE(doctor.timed_out);
    REQUIRE(doctor.exit_code == 0);
    REQUIRE(doctor.stdout_output.find("reachable-unverified") != std::string::npos);
    REQUIRE(doctor.stdout_output.find("healthy-verified") == std::string::npos);
    REQUIRE(doctor.stdout_output.find("Installed SDK") == std::string::npos);
    {
        std::unique_lock lock(connections_mutex);
        REQUIRE(connection_accepted.wait_for(lock, std::chrono::seconds(1),
                                             [&] { return accepted_connections >= 2; }));
    }
    REQUIRE(messages.load() == 0);

    server.stop();
    {
        std::lock_guard lock(connections_mutex);
        connections.clear();
    }
    std::error_code ignored;
    fs::remove_all(temp_root, ignored);
#else
    SUCCEED("local control health carrier is unavailable in this build");
#endif
}

TEST_CASE("pulp doctor android|ios are recognized subcommands",
          "[cli][shellout][doctor][issue-355]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    const auto bin = fs::absolute(pulp_binary());

    // Use --versions so the parser still has to accept the mobile
    // subcommand before the diagnostic short-circuit, without running the
    // slow host SDK probes that can hang on saturated CI runners.
    auto android = exec(bin.string(), {"doctor", "android", "--versions"}, 10000);
    auto ios     = exec(bin.string(), {"doctor", "ios", "--versions"},     10000);
    auto bogus   = exec(bin.string(), {"doctor", "potato", "--versions"},  10000);
    auto missing_only = exec(bin.string(), {"doctor", "--only"}, 10000);
    auto flag_only = exec(bin.string(), {"doctor", "--only", "--versions"}, 10000);
    auto extra_positional = exec(bin.string(), {"doctor", "android", "extra"}, 10000);

    REQUIRE_FALSE(android.timed_out);
    REQUIRE_FALSE(ios.timed_out);
    REQUIRE_FALSE(bogus.timed_out);
    REQUIRE_FALSE(missing_only.timed_out);
    REQUIRE_FALSE(flag_only.timed_out);
    REQUIRE_FALSE(extra_positional.timed_out);

    REQUIRE(android.exit_code == 0);
    REQUIRE(ios.exit_code == 0);
    REQUIRE(android.stdout_output.find("Pulp Version Diagnostics") != std::string::npos);
    REQUIRE(ios.stdout_output.find("Pulp Version Diagnostics") != std::string::npos);

    // bogus subcommand: rejected at the parser with a helpful Usage line.
    REQUIRE(bogus.exit_code == 2);
    REQUIRE(bogus.stderr_output.find("unknown subcommand") != std::string::npos);
    REQUIRE(bogus.stderr_output.find("Usage:") != std::string::npos);

    REQUIRE(missing_only.exit_code == 2);
    REQUIRE(missing_only.stderr_output.find("--only requires a value") !=
            std::string::npos);
    REQUIRE(flag_only.exit_code == 2);
    REQUIRE(flag_only.stderr_output.find("--only requires a value") != std::string::npos);
    REQUIRE(extra_positional.exit_code == 2);
    REQUIRE(extra_positional.stderr_output.find("unexpected argument") !=
            std::string::npos);
}

// Issue #743: `pulp doctor --validators` is a recognized flag and
// produces a per-validator OK/FAIL/WARN report. We don't assert the
// per-tool verdicts (they depend on host install state) — just that
// the parser accepts the flag, the section header renders, and the
// exit code is in the documented set (0 = all healthy, 1 = at least
// one validator missing or broken). An exit code of 2 would mean the
// flag parser rejected --validators, which is exactly the regression
// this test guards against.
TEST_CASE("pulp doctor --validators is a recognized flag",
          "[cli][shellout][doctor][issue-743]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    const auto bin = fs::absolute(pulp_binary());
    auto r = exec(bin.string(), {"doctor", "--validators"}, 30000);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code != 2);  // parser accepted the flag
    REQUIRE(r.stdout_output.find("Pulp Doctor") != std::string::npos);
    REQUIRE(r.stdout_output.find("Validators") != std::string::npos);

    // --fix --dry-run is the safest flag combo to exercise: no fs
    // mutation, but the heal pipeline still runs end-to-end. Also
    // verifies that --fix combined with --validators is accepted.
    auto dry = exec(bin.string(),
                    {"doctor", "--validators", "--fix", "--dry-run"}, 30000);
    REQUIRE_FALSE(dry.timed_out);
    REQUIRE(dry.exit_code != 2);
    REQUIRE(dry.stdout_output.find("Pulp Doctor") != std::string::npos);
}

TEST_CASE("pulp dev fails fast when standalone SDK is ahead of the installed CLI",
          "[cli][shellout][dev][issue-682]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    auto tmp = pulp::test::make_unique_temp_dir("pulp-shellout-dev-skew");
    {
        std::ofstream f(tmp / "pulp.toml");
        f << "[pulp]\n"
          << "sdk_version = \"99.0.0\"\n"
          << "cli_min_version = \"99.0.0\"\n";
    }

    const auto bin = fs::absolute(pulp_binary());
    auto cwd_saver = fs::current_path();
    fs::current_path(tmp);
    auto r = exec(bin.string(), {"dev"}, 10000);
    fs::current_path(cwd_saver);
    fs::remove_all(tmp);

    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 1);
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(combined.find("requires a newer Pulp CLI") != std::string::npos);
    REQUIRE(combined.find("pulp upgrade 99.0.0") != std::string::npos);
    REQUIRE(combined.find("--allow-unsupported-sdk") != std::string::npos);
}

TEST_CASE("pulp design validates owned option values before autobind",
          "[cli][shellout][design]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    struct Case {
        std::vector<std::string> args;
        std::string needle;
    };
    const std::vector<Case> cases = {
        {{"design", "--build-dir"}, "--build-dir requires a value"},
        {{"design", "--build-dir", "--script", "tool.js"}, "--build-dir requires a value"},
        {{"design", "--script"}, "--script requires a value"},
        {{"design", "--script", "--watch"}, "--script requires a value"},
    };

    for (const auto& c : cases) {
        auto r = run_pulp(c.args, 10000);
        INFO("stderr: " << r.stderr_output);
        REQUIRE_FALSE(r.timed_out);
        REQUIRE(r.exit_code == 2);
#if defined(PULP_TEST_CLI_DESIGN_FROM_VELLUM)
        // A CLI whose UI comes from Vellum has no live design tool: a call that
        // names none of the offline verbs it forwards to `vellum design` is
        // refused before any option is read, naming `vellum dev` and the verbs.
        REQUIRE(r.stderr_output.find("the live design tool is retired in this SDK") !=
                std::string::npos);
        REQUIRE(r.stderr_output.find("vellum dev") != std::string::npos);
        REQUIRE(r.stderr_output.find("forward to `vellum design`") != std::string::npos);
        REQUIRE(r.stderr_output.find(c.needle) == std::string::npos);
        continue;
#endif
        REQUIRE(r.stderr_output.find(c.needle) != std::string::npos);
        REQUIRE(r.stderr_output.find("Cannot infer design binding") == std::string::npos);
    }
}

TEST_CASE("pulp dev validates value options before build or watch",
          "[cli][shellout][dev]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    auto tmp = pulp::test::make_unique_temp_dir("pulp-shellout-dev-parser");
    fs::create_directories(tmp / "build");
    {
        std::ofstream f(tmp / "pulp.toml");
        f << "[pulp]\n"
          << "sdk_version = \"latest\"\n";
    }
    {
        std::ofstream cache(tmp / "build" / "CMakeCache.txt");
        cache << "# fake cache; parser errors should return before build\n";
    }

    struct Case {
        std::vector<std::string> args;
        std::string needle;
    };
    const std::vector<Case> cases = {
        {{"dev", "--run"}, "--run requires a value"},
        {{"dev", "--run", "--test"}, "--run requires a value"},
        {{"dev", "--design"}, "--design requires a value"},
        {{"dev", "--design", "--validate"}, "--design requires a value"},
        {{"dev", "--target"}, "--target requires a value"},
        {{"dev", "--target", "--run", "app"}, "--target requires a value"},
        {{"dev", "--hot-dsp"}, "--hot-dsp requires --run"},
    };

    const auto bin = fs::absolute(pulp_binary());
    auto cwd_saver = fs::current_path();
    fs::current_path(tmp);
    for (const auto& c : cases) {
        auto r = exec(bin.string(), c.args, 10000);
        INFO("stderr: " << r.stderr_output);
        REQUIRE_FALSE(r.timed_out);
        REQUIRE(r.exit_code == 2);
        REQUIRE(r.stderr_output.find(c.needle) != std::string::npos);
        REQUIRE(r.stdout_output.find("Building") == std::string::npos);
    }
    fs::current_path(cwd_saver);
    fs::remove_all(tmp);
}

// `pulp doctor --versions` is the foundation of the release-discovery
// UX. Verify the subcommand is wired, always exits 0 (skew findings
// are advisory), and surfaces the diagnostic header + CLI version line
// on stdout. This catches the class of silent-failure bug described in
// #295: an --versions flag that is parsed but routes to a no-op would
// pass CI green without this test.
TEST_CASE("pulp doctor --versions prints diagnostics and exits 0",
          "[cli][shellout][doctor][issue-499]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    auto r = run_pulp({"doctor", "--versions"}, 30000);
    REQUIRE_FALSE(r.timed_out);
    // Exit code is always 0 — skew is advisory, not a hard failure.
    REQUIRE(r.exit_code == 0);
    // The report header must be on stdout so scripts can distinguish
    // this output from the default `pulp doctor` pipeline.
    REQUIRE(r.stdout_output.find("Pulp Version Diagnostics") != std::string::npos);
    // We always print the CLI line, even when no project is active.
    REQUIRE(r.stdout_output.find("CLI:") != std::string::npos);
}

// `pulp doctor --au-cache` refreshes the macOS AU registrar. We test
// --dry-run for determinism because running real killall in CI would
// race with other tests on the same runner.
TEST_CASE("pulp doctor --au-cache --dry-run reports the command and exits 0",
          "[cli][shellout][doctor][au-cache]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    auto r = run_pulp({"doctor", "--au-cache", "--dry-run"}, 10000);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
#if defined(__APPLE__)
    REQUIRE(r.stdout_output.find("AudioComponentRegistrar")
            != std::string::npos);
    REQUIRE(r.stdout_output.find("would run") != std::string::npos);
#else
    // Off-macOS, the flag is a documented no-op.
    REQUIRE(r.stdout_output.find("non-macOS") != std::string::npos);
#endif
}

// `pulp upgrade --notes` prints migration notes for the hop without
// downloading anything. `--from`/`--to` overrides let us exercise the
// filter deterministically regardless of the installed CLI version on
// the test host.
TEST_CASE("pulp upgrade --notes --from A --to B prints migration header",
          "[cli][shellout][upgrade][issue-548]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    // Use an env override to neutralise the network-facing update
    // banner so its stderr noise doesn't interfere.
    auto r = run_pulp({"upgrade", "--notes", "--from", "0.23.0", "--to", "0.29.0"}, 15000);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    REQUIRE(r.stdout_output.find("Pulp migration notes: 0.23.0 -> 0.29.0")
            != std::string::npos);
    // At least one of the seeded migration docs must surface between
    // 0.23.0 and 0.29.0 — otherwise the embedded index was not
    // regenerated from docs/migrations/.
    REQUIRE(r.stdout_output.find("v0.") != std::string::npos);
}

TEST_CASE("pulp upgrade --notes --json emits stable-shape JSON keys",
          "[cli][shellout][upgrade][issue-548]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    auto r = run_pulp({"upgrade", "--notes", "--json",
                       "--from", "0.23.0", "--to", "0.29.0"}, 15000);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    // These keys are a stable public surface.
    REQUIRE(r.stdout_output.find("\"from\":")       != std::string::npos);
    REQUIRE(r.stdout_output.find("\"to\":")         != std::string::npos);
    REQUIRE(r.stdout_output.find("\"entries\":")    != std::string::npos);
    REQUIRE(r.stdout_output.find("\"version\":")    != std::string::npos);
    REQUIRE(r.stdout_output.find("\"breaking\":")   != std::string::npos);
    REQUIRE(r.stdout_output.find("\"summary\":")    != std::string::npos);
    REQUIRE(r.stdout_output.find("\"applies_if\":") != std::string::npos);
    REQUIRE(r.stdout_output.find("\"body\":")       != std::string::npos);
}

TEST_CASE("pulp upgrade validates parser errors before network access",
          "[cli][shellout][upgrade]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    struct Case {
        std::vector<std::string> args;
        std::string needle;
    };
    const std::vector<Case> cases = {
        {{"upgrade", "--from"}, "--from requires a value"},
        {{"upgrade", "--from", "--to", "0.29.0"}, "--from requires a value"},
        {{"upgrade", "--to"}, "--to requires a value"},
        {{"upgrade", "--to", "--notes"}, "--to requires a value"},
        {{"upgrade", "--definitely-not-upgrade"}, "unknown flag"},
    };

    for (const auto& c : cases) {
        auto r = run_pulp(c.args, 10000);
        INFO("stderr: " << r.stderr_output);
        REQUIRE_FALSE(r.timed_out);
        REQUIRE(r.exit_code == 2);
        REQUIRE(r.stderr_output.find(c.needle) != std::string::npos);
        REQUIRE(r.stdout_output.find("Downloading") == std::string::npos);
    }
}

TEST_CASE("pulp sdk install validates parser errors before side effects",
          "[cli][shellout][sdk]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    auto home = unique_temp_dir("pulp-sdk-parser-home");

    struct Case {
        std::vector<std::string> args;
        std::string needle;
    };
    const std::vector<Case> cases = {
        {{"sdk", "install", "--version"}, "--version requires a value"},
        {{"sdk", "install", "--version", "--local"}, "--version requires a value"},
        {{"sdk", "install", "--definitely-not-sdk"}, "unknown flag"},
        {{"sdk", "install", "extra"}, "unknown argument"},
    };

    pulp_setenv("PULP_HOME", home.string().c_str(), 1);
    for (const auto& c : cases) {
        auto r = run_pulp(c.args, 10000);
        INFO("stderr: " << r.stderr_output);
        REQUIRE_FALSE(r.timed_out);
        REQUIRE(r.exit_code == 2);
        REQUIRE(r.stderr_output.find(c.needle) != std::string::npos);
        REQUIRE(r.stdout_output.find("Downloading SDK") == std::string::npos);
        REQUIRE(r.stdout_output.find("Building SDK") == std::string::npos);
    }
    pulp_unsetenv("PULP_HOME");

    REQUIRE_FALSE(fs::exists(home / "sdk"));
    REQUIRE_FALSE(fs::exists(home / "sdk-local"));
    fs::remove_all(home);
}

TEST_CASE("pulp sdk status and clean report cache state deterministically",
          "[cli][shellout][sdk]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    auto home = unique_temp_dir("pulp-sdk-status-home");
    ScopedEnvVar scoped_pulp_home("PULP_HOME");
    scoped_pulp_home.set(home.string());

    auto empty_status = run_pulp({"sdk", "status"}, 10000);
    REQUIRE_FALSE(empty_status.timed_out);
    REQUIRE(empty_status.exit_code == 0);
    REQUIRE(empty_status.stderr_output.empty());
    REQUIRE(empty_status.stdout_output.find("Pulp SDK Status") != std::string::npos);
    REQUIRE(empty_status.stdout_output.find("No SDK versions installed") != std::string::npos);
    REQUIRE(empty_status.stdout_output.find("Run: pulp sdk install") != std::string::npos);

    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    write_text(home / "cache" / "latest_release.txt",
               "0.0.1\n" + std::to_string(now) + "\n");
    write_text(home / "sdk" / "1.2.3" / "version.txt", "1.2.3\n");
    write_text(home / "sdk-local" / "macos-arm64" / "2.0.0" / "lib" / "cmake" /
                   "Pulp" / "PulpConfig.cmake",
               "# fixture\n");
    write_text(home / "sdk-build" / "transient" / "marker.txt", "build cache\n");

    auto populated_status = run_pulp({"sdk", "status"}, 10000);
    REQUIRE_FALSE(populated_status.timed_out);
    REQUIRE(populated_status.exit_code == 0);
    REQUIRE(populated_status.stderr_output.empty());
    REQUIRE(populated_status.stdout_output.find("v1.2.3 (downloaded)") != std::string::npos);
    REQUIRE(populated_status.stdout_output.find("v2.0.0 (local build, macos-arm64)") !=
            std::string::npos);
    REQUIRE(populated_status.stdout_output.find("No SDK versions installed") ==
            std::string::npos);

    auto clean = run_pulp({"sdk", "clean"}, 10000);
    REQUIRE_FALSE(clean.timed_out);
    REQUIRE(clean.exit_code == 0);
    REQUIRE(clean.stderr_output.empty());
    REQUIRE(clean.stdout_output.find("Removed 3 SDK cache directories.") != std::string::npos);
    REQUIRE_FALSE(fs::exists(home / "sdk"));
    REQUIRE_FALSE(fs::exists(home / "sdk-local"));
    REQUIRE_FALSE(fs::exists(home / "sdk-build"));

    auto clean_again = run_pulp({"sdk", "clean"}, 10000);
    REQUIRE_FALSE(clean_again.timed_out);
    REQUIRE(clean_again.exit_code == 0);
    REQUIRE(clean_again.stderr_output.empty());
    REQUIRE(clean_again.stdout_output.find("Removed 0 SDK cache directories.") !=
            std::string::npos);

    fs::remove_all(home);
}

TEST_CASE("pulp status quotes source checkout paths before reading Git metadata",
          "[cli][shellout][status]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    auto root = unique_temp_dir("pulp status path with spaces and quote ' fixture");
    fs::create_directories(root / "core");
    fs::create_directories(root / "test");
    fs::create_directories(root / "examples" / "ExampleOne");
    write_text(root / "CMakeLists.txt",
               "cmake_minimum_required(VERSION 3.24)\n"
               "project(StatusFixture VERSION 1.0.0)\n");
    write_text(root / "test" / "status_fixture.cpp", "int status_fixture = 0;\n");

    auto init = exec("git", {"init", "-b", "status-fixture", root.string()}, 10000);
    REQUIRE_FALSE(init.timed_out);
    REQUIRE(init.exit_code == 0);

    const auto bin = fs::absolute(pulp_binary());
    REQUIRE(fs::exists(bin));
    auto previous = fs::current_path();
    fs::current_path(root);
    auto status = exec(bin.string(), {"status"}, 10000);
    fs::current_path(previous);

    REQUIRE_FALSE(status.timed_out);
    INFO("stdout: " << status.stdout_output);
    INFO("stderr: " << status.stderr_output);
    REQUIRE(status.exit_code == 0);
    REQUIRE(status.stderr_output.empty());
    REQUIRE(status.stdout_output.find("Pulp Project Status") != std::string::npos);
    const auto reported_root = fs::weakly_canonical(root);
    REQUIRE(status.stdout_output.find("Root: " + reported_root.string()) !=
            std::string::npos);
    REQUIRE(status.stdout_output.find("Mode: source-tree mode") != std::string::npos);
    REQUIRE(status.stdout_output.find("Branch: status-fixture") != std::string::npos);
    REQUIRE(status.stdout_output.find("Build: not configured") != std::string::npos);
    REQUIRE(status.stdout_output.find("Source files: 0 impl, 0 headers") != std::string::npos);
    REQUIRE(status.stdout_output.find("Test files: 1") != std::string::npos);
    REQUIRE(status.stdout_output.find("Examples: 1") != std::string::npos);

    fs::remove_all(root);
}

TEST_CASE("pulp upgrade --check-only honors disabled update checks with an empty cache",
          "[cli][shellout][upgrade]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    auto tmp = pulp::test::make_unique_temp_dir("pulp-shellout-upgrade-disabled");

    pulp_setenv("PULP_HOME", tmp.string().c_str(), 1);
    pulp_setenv("PULP_UPDATE_CHECK_DISABLED", "1", 1);
    auto r = run_pulp({"upgrade", "--check-only"}, 10000);
    pulp_unsetenv("PULP_UPDATE_CHECK_DISABLED");
    pulp_unsetenv("PULP_HOME");
    fs::remove_all(tmp);

    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    REQUIRE(r.stdout_output.find("Installed:  v") != std::string::npos);
    REQUIRE(r.stdout_output.find("Latest:     update check disabled; not queried")
            != std::string::npos);
    REQUIRE(r.stdout_output.find("Cache empty; querying GitHub Releases")
            == std::string::npos);
}

TEST_CASE("pulp upgrade --notes with no hop prints the empty-notes line",
          "[cli][shellout][upgrade][issue-548]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    // from == to → degenerate hop with zero applicable notes.
    auto r = run_pulp({"upgrade", "--notes", "--from", "0.29.0", "--to", "0.29.0"}, 15000);
    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code == 0);
    REQUIRE(r.stdout_output.find("No migration notes apply") != std::string::npos);
}

// The `/upgrade` Claude Code slash command shells out to
// `pulp upgrade --notes --json` and parses the resulting document.
// The slash command hardcodes the JSON key names as part of its parsing
// step (.claude/commands/upgrade.md) — if the CLI renames any of them
// without updating the skill, the slash command silently falls back to
// empty context. Guard the exact keys the slash command reads.
//
// Separate from the general upgrade-notes JSON test because the slash
// command also needs the document to be parseable when entries is empty,
// and it relies on every key listed here: `summary`, `body`, and
// `applies_if` included.
TEST_CASE("pulp upgrade --notes --json is slash-command-parseable",
          "[cli][shellout][upgrade][issue-549]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    // Real hop over the seeded migration docs — we expect >=1 entry so
    // the JSON document isn't a degenerate "entries": [] case.
    auto hop = run_pulp({"upgrade", "--notes", "--json",
                        "--from", "0.23.0", "--to", "0.29.0"}, 15000);
    REQUIRE_FALSE(hop.timed_out);
    REQUIRE(hop.exit_code == 0);

    // Every key the `/upgrade` slash command reads must be present. The
    // slash command's parsing step in .claude/commands/upgrade.md
    // treats these as a stable public surface.
    for (const char* key : {"\"from\":", "\"to\":", "\"entries\":",
                            "\"version\":", "\"breaking\":",
                            "\"summary\":", "\"applies_if\":",
                            "\"body\":"}) {
        INFO("missing slash-command-required key: " << key);
        REQUIRE(hop.stdout_output.find(key) != std::string::npos);
    }

    // Degenerate hop: the slash command still needs to see a
    // well-formed document so its JSON parser doesn't choke on empty
    // output — `entries: []` is the contract, not an empty string.
    auto noop = run_pulp({"upgrade", "--notes", "--json",
                         "--from", "0.29.0", "--to", "0.29.0"}, 15000);
    REQUIRE_FALSE(noop.timed_out);
    REQUIRE(noop.exit_code == 0);
    REQUIRE(noop.stdout_output.find("\"from\":")    != std::string::npos);
    REQUIRE(noop.stdout_output.find("\"to\":")      != std::string::npos);
    REQUIRE(noop.stdout_output.find("\"entries\":") != std::string::npos);
}
