#include "../tools/cli/json_parser.hpp"
#include "support/unique_temp_dir.hpp"
#include "test_cli_migrated_binary.hpp"

using namespace pulp_test_cli;

#ifndef PULP_CLI_BINARY
#error The upgrade shellout tests require the configured CLI.
#endif

TEST_CASE("pulp build refuses unsatisfied or invalid project pins", "[cli][upgrade-guards]") {
    require_migrated_cli();
    const pulp::test::ScopedTempDir temp("pulp-build-pins");
    ScopedEnvVar home("HOME"), user("USERPROFILE"), pulp_home("PULP_HOME"),
        disabled("PULP_UPDATE_CHECK_DISABLED"), path("PATH");
    home.set(temp.path.string());
    user.set(temp.path.string());
    pulp_home.set(temp.path.string());
    disabled.set("1");
    path.set(temp.path.string());
    for (const auto& [pins, expected] :
         {std::pair{R"(sdk_version = "v99.2.3")", "--to 99.2.3"},
          std::pair{R"(cli_min_version = "V99.2.3")", "--to 99.2.3"},
          std::pair{R"(sdk_version = "99.2.3")", "--to 99.2.3"},
          std::pair{"sdk_version = \"v99.2.3\"\ncli_min_version = \"V99.3.0\"", "--to 99.3.0"},
          std::pair{"sdk_version = \"V99.3.0\"\ncli_min_version = \"v99.2.3\"", "--to 99.3.0"},
          std::pair{R"(sdk_version = "vv99.2.3")", "invalid sdk_version"},
          std::pair{R"(cli_min_version = "bad")", "invalid cli_min_version"},
          std::pair{R"(sdk_version = "4294967296.0.0")", "invalid sdk_version"},
          std::pair{R"(cli_min_version = "4294967296.0.0")", "invalid cli_min_version"},
          std::pair{R"(sdk_version = "0.4294967296.0")", "invalid sdk_version"},
          std::pair{R"(cli_min_version = "0.0.4294967296")", "invalid cli_min_version"}}) {
        CAPTURE(pins);
        write_text(temp.path / "pulp.toml", std::string("[pulp]\n") + pins + "\n");
        const auto result = run_migrated_cli_in_directory(temp.path, {"build"});
        INFO(result.stderr_output);
        REQUIRE_FALSE(result.timed_out);
        CHECK(result.exit_code == 1);
        CHECK(result.stderr_output.find(expected) != std::string::npos);
    }
}

TEST_CASE("pulp build allows explicit unsupported SDK bypass", "[cli][upgrade-guards]") {
    require_migrated_cli();
    const pulp::test::ScopedTempDir temp("pulp-build-bypass");
    const auto tmp = temp.path / "project";
    write_text(tmp / "pulp.toml", "[pulp]\nsdk_version = \"V99.0.0\"\n");

    const auto home = temp.path / "home";
    write_text(home / "sdk" / "99.0.0" / "lib" / "cmake" / "Pulp" / "PulpConfig.cmake", "");
    ScopedEnvVar user_home("HOME"), user_profile("USERPROFILE"), pulp_home("PULP_HOME"),
        disabled("PULP_UPDATE_CHECK_DISABLED");
    user_home.set(home.string());
    user_profile.set(home.string());
    pulp_home.set(home.string());
    disabled.set("1");
    SECTION("a cached SDK is used without a download") {}
#ifndef _WIN32
    SECTION("the SDK address contains one tag prefix") {
        fs::remove_all(home / "sdk");
        ScopedEnvVar path("PATH");
        path.set(home.string());
        const auto result =
            run_migrated_cli_in_directory(tmp, {"build", "--allow-unsupported-sdk"});
        REQUIRE_FALSE(result.timed_out);
        CHECK(result.exit_code != 0);
        CHECK(result.stderr_output.find("/releases/download/v99.0.0/pulp-sdk-") !=
              std::string::npos);
        return;
    }
#endif
    const auto r = run_migrated_cli_in_directory(tmp, {"build", "--allow-unsupported-sdk"});

    REQUIRE_FALSE(r.timed_out);
    REQUIRE(r.exit_code != 0);
    auto combined = r.stdout_output + r.stderr_output;
    REQUIRE(combined.find("requires a newer Pulp CLI") == std::string::npos);
    REQUIRE(combined.find("pulp upgrade --install --to 99.0.0") == std::string::npos);
    // Control: the run got past the gate to configure, and fetched nothing.
    REQUIRE(combined.find("CMakeLists.txt") != std::string::npos);
    REQUIRE(combined.find("Downloading") == std::string::npos);
}

#ifndef _WIN32
TEST_CASE("native upgrade reports cached versions and leaves pending upgrades alone",
          "[cli][upgrade-guards]") {
    require_migrated_cli();
    const pulp::test::ScopedTempDir temp("native-upgrade-cache");
    const auto native = temp.path / "pulp-cpp";
    REQUIRE(fs::copy_file(pulp_binary(), native));
    ScopedEnvVar home("HOME"), pulp_home("PULP_HOME"), path("PATH"),
        disabled("PULP_UPDATE_CHECK_DISABLED");
    home.set(temp.path.string());
    pulp_home.set(temp.path.string());
    path.set(temp.path.string());
    disabled.set("1");
    const auto identity = run_migrated_cli_in_directory(temp.path, {"version"});
    constexpr std::string_view prefix = "Pulp SDK version: ";
    REQUIRE(identity.stdout_output.starts_with(prefix));
    const auto sdk = identity.stdout_output.substr(
        prefix.size(), identity.stdout_output.find_first_of("\r\n") - prefix.size());
    // The only curl on PATH records an attempted download.
    const auto curl = temp.path / "curl";
    write_text(curl, "#!/bin/sh\n: > \"$HOME/downloads\"\nexit 87\n");
    fs::permissions(curl, fs::perms::owner_all);
    const auto marker = temp.path / "pending-upgrade";
    const auto backup = temp.path / "pulp-cpp.pulp.old";
    const auto cache_path = temp.path / "update-cache.json";
    const auto cache = "{\"schema\":1,\"latest_version\":\"" + sdk +
                       "\",\"last_check_epoch_sec\":1,\"release_notes_url\":\"\"}";
    const auto pending = "{\"version\":\"" + sdk + "\",\"staged_at\":1,\"binary\":\"\"}";
    write_text(cache_path, cache);
    write_text(marker, pending);
    write_text(backup, "untouched");
    ScopedCurrentPath cwd(temp.path);
    const auto inspect = [&](std::vector<std::string> args, const std::string& source,
                             const std::string& latest) {
        args.insert(args.begin(), {"--no-color", "--no-color", "upgrade", "--json"});
        args.emplace_back("--no-color");
        const auto result = exec(native.string(), args, 30000);
        REQUIRE(result.exit_code == 0);
        CHECK(result.stderr_output.empty());
        const auto doc = pulp::cli::pkg::JsonParser{result.stdout_output, 0}.parse();
        REQUIRE((doc.get("installed") && doc.get("latest") && doc.get("source")));
        CHECK(doc.get("installed")->as_string() == sdk);
        CHECK(doc.get("latest")->as_string() == latest);
        CHECK(doc.get("source")->as_string() == source);
    };
    inspect({}, "disabled", "");
    disabled.unset();
    inspect({"--check-only"}, "cache", sdk);
    inspect({"--to", "V0.77.0"}, "override", "0.77.0");
    for (const auto& [from, to, newer] : {std::tuple{"v1.311.0-rc.1", "V1.311.0", true},
                                          std::tuple{"1.311.0-rc.2", "1.311.0-rc.10", true},
                                          std::tuple{"1.311.0", "1.311.0-rc.1", false}}) {
        const auto r =
            exec(native.string(), {"upgrade", "--json", "--from", from, "--to", to}, 30000);
        CHECK(r.exit_code == 0);
        CHECK(r.stdout_output.find(newer ? "\"is_newer\":true" : "\"is_newer\":false") !=
              std::string::npos);
    }
    CHECK(exec(native.string(), {"upgrade", "--notes", "--to", "vv1.2.3"}, 30000).exit_code == 2);
    CHECK(exec(native.string(),
               {"upgrade", "--notes", "--json", "--from", "0.27.0", "--to", "0.30.0"}, 30000)
              .stdout_output.find("breaking_count") != std::string::npos);
    CHECK(read_file(cache_path) == cache);
    for (const auto& [from, message] :
         {std::pair{"1.311.0-dev", "A newer release is available."},
          std::pair{"1.312.0", "You're on the latest release."},
          std::pair{"1.313.0", "You're ahead of the latest release."}}) {
        const auto report =
            exec(native.string(), {"upgrade", "--from", from, "--to", "1.312.0"}, 30000);
        CHECK(report.stdout_output.find(message) != std::string::npos);
    }
    write_text(
        cache_path,
        R"({"latest_version":"v1.312.0","release_notes_url":"https://example.test/releases/tag/vv1.312.0"})");
    inspect({}, "empty", "");
    const auto invalid = exec(native.string(), {"upgrade"}, 30000).stdout_output;
    CHECK(invalid.find("Cannot compare release versions.") != std::string::npos);
    CHECK(invalid.find("vv1.312.0") == std::string::npos);
    fs::remove(cache_path);
    inspect({}, "empty", "");
    CHECK_FALSE(fs::exists(cache_path));
    CHECK_FALSE(fs::exists(temp.path / "downloads"));
    CHECK(read_file(marker) == pending);
    CHECK(read_file(backup) == "untouched");
    disabled.set("1");
    const auto cleanup = exec(native.string(), {"version", "check"}, 30000);
    CHECK(cleanup.exit_code == 1);
    CHECK(cleanup.stderr_output.find(sdk) != std::string::npos);
    CHECK_FALSE(fs::exists(marker));
    CHECK_FALSE(fs::exists(backup));
}
#endif

TEST_CASE("latest SDK with an empty cache is a valid floating pin", "[cli][upgrade-guards]") {
    require_migrated_cli();
    const pulp::test::ScopedTempDir temp("pulp-latest-pin");
    ScopedEnvVar home("HOME"), pulp_home("PULP_HOME"), disabled("PULP_UPDATE_CHECK_DISABLED"),
        path("PATH");
    home.set(temp.path.string());
    pulp_home.set(temp.path.string());
    disabled.set("1");
    path.set(temp.path.string());
    write_text(temp.path / "pulp.toml", "[pulp]\nsdk_version = \"latest\"\n");
    const auto result = run_migrated_cli_in_directory(temp.path, {"build"});
    CHECK(result.stderr_output.find("invalid sdk_version") == std::string::npos);
    CHECK(result.stdout_output.find("Downloading Pulp SDK v") != std::string::npos);
}
