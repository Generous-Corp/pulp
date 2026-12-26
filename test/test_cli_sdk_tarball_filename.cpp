// SPDX-License-Identifier: MIT
//
// pulp #1814 — unit tests for the version-pinned SDK tarball filename
// helper. Pins the back-compat contract on the legacy unversioned
// filename so `pulp cache fetch skia` can clean it up best-effort
// without ambiguity, and asserts the new versioned shape so a future
// edit can't accidentally drop the version pin and reintroduce the
// stale-cache bug.

#include "../tools/cli/sdk_cache_paths.hpp"
#include "../tools/cli/shell_quote.hpp"
#include "../tools/cli/tar_program.hpp"
#include "support/unique_temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>

using pulp::cli::legacy_unversioned_sdk_tarball_filename;
using pulp::cli::sdk_tarball_filename;

TEST_CASE("sdk_tarball_filename: encodes the SDK version + platform", "[cli][cache][issue-1814]") {
    REQUIRE(sdk_tarball_filename("0.92.0", "darwin-arm64") ==
            "pulp-sdk-v0.92.0-darwin-arm64.tar.gz");
    REQUIRE(sdk_tarball_filename("1.0.0", "linux-x64") == "pulp-sdk-v1.0.0-linux-x64.tar.gz");
    REQUIRE(sdk_tarball_filename("0.78.3", "windows-arm64") ==
            "pulp-sdk-v0.78.3-windows-arm64.tar.gz");
}

TEST_CASE("sdk_tarball_filename: different versions produce different filenames "
          "so cache lookup misses on stale tarballs",
          "[cli][cache][issue-1814]") {
    // The pulp #1814 bug was that v0.85 and v0.92 shared the same
    // cache key. The structural fix here is to make the cache key
    // include the version so a v0.92 install cannot find a v0.85
    // tarball even by accident.
    const std::string v_old = sdk_tarball_filename("0.85.0", "darwin-arm64");
    const std::string v_new = sdk_tarball_filename("0.92.0", "darwin-arm64");
    REQUIRE_FALSE(v_old == v_new);
}

TEST_CASE("legacy_unversioned_sdk_tarball_filename: matches the pre-#1814 shape",
          "[cli][cache][issue-1814]") {
    // The legacy name is the public contract between the pre-#1814 CLI
    // and the post-#1814 cleanup path; locking it in unit tests keeps
    // a future rename from breaking the cleanup of stale tarballs.
    REQUIRE(legacy_unversioned_sdk_tarball_filename("darwin-arm64") ==
            "pulp-sdk-darwin-arm64.tar.gz");
    REQUIRE(legacy_unversioned_sdk_tarball_filename("linux-x64") == "pulp-sdk-linux-x64.tar.gz");
    REQUIRE(legacy_unversioned_sdk_tarball_filename("windows-x64") ==
            "pulp-sdk-windows-x64.tar.gz");
}

TEST_CASE("sdk_tarball_filename and legacy form disagree on every supported "
          "platform — guarantees the cleanup pass deletes legacy files only",
          "[cli][cache][issue-1814]") {
    // If the legacy file ever happens to equal a versioned file, the
    // cleanup pass would delete a fresh cache hit. Guard against
    // accidental shape convergence.
    for (const auto& platform : {"darwin-arm64", "darwin-x64", "linux-arm64", "linux-x64",
                                 "windows-arm64", "windows-x64"}) {
        const std::string legacy = legacy_unversioned_sdk_tarball_filename(platform);
        const std::string versioned = sdk_tarball_filename("0.92.0", platform);
        REQUIRE_FALSE(legacy == versioned);
    }
}

TEST_CASE("sdk_tarball_filename: prerelease versions remain literal in cache keys",
          "[cli][cache]") {
    REQUIRE(sdk_tarball_filename("1.2.3-rc.1", "darwin-arm64") ==
            "pulp-sdk-v1.2.3-rc.1-darwin-arm64.tar.gz");
}

TEST_CASE("sdk_tarball_filename: platform strings are not normalized", "[cli][cache]") {
    REQUIRE(sdk_tarball_filename("0.92.0", "Darwin-ARM64") ==
            "pulp-sdk-v0.92.0-Darwin-ARM64.tar.gz");
}

TEST_CASE("legacy_unversioned_sdk_tarball_filename: empty platform keeps legacy prefix",
          "[cli][cache]") {
    REQUIRE(legacy_unversioned_sdk_tarball_filename("") == "pulp-sdk-.tar.gz");
}

TEST_CASE("sdk_tarball_filename: empty version keeps the version slot visible", "[cli][cache]") {
    REQUIRE(sdk_tarball_filename("", "linux-x64") == "pulp-sdk-v-linux-x64.tar.gz");
    REQUIRE(sdk_tarball_filename("", "darwin-arm64") == "pulp-sdk-v-darwin-arm64.tar.gz");
}

TEST_CASE("sdk_tarball_filename: empty platform keeps the trailing platform slot", "[cli][cache]") {
    REQUIRE(sdk_tarball_filename("0.92.0", "") == "pulp-sdk-v0.92.0-.tar.gz");
}

TEST_CASE("sdk_tarball_filename: literal input is preserved for cache-key transparency",
          "[cli][cache]") {
    REQUIRE(sdk_tarball_filename(" 0.92.0 ", "linux x64") == "pulp-sdk-v 0.92.0 -linux x64.tar.gz");
    REQUIRE(legacy_unversioned_sdk_tarball_filename("linux x64") == "pulp-sdk-linux x64.tar.gz");
}

TEST_CASE("windows_tar_executable: Windows uses its own tar, not the first one on PATH",
          "[cli][cache]") {
    namespace fs = std::filesystem;
    const pulp::test::ScopedTempDir dir("pulp-tar-");
    // Keep the positive fixture's input path space-free so the fallback case
    // remains independent of the user's profile directory.
    const auto parent = fs::path{"pulp-tar-fixture-" + dir.path.filename().string()};
    std::error_code ec;
    REQUIRE(fs::create_directory(parent, ec));
    const auto root = parent / "system-root";
    fs::create_directories(root / "System32");
    CHECK(pulp::cli::windows_tar_executable(root.string()) == "tar");

    const auto tar = root / "System32" / "tar.exe";
    std::ofstream(tar) << "";
    CHECK(pulp::cli::windows_tar_executable(root.string()) == tar.string());

    CHECK(pulp::cli::windows_tar_executable("") == "tar");
    // A valid Windows installation commonly has a spaced SystemRoot.
    const auto spaced = root / "with space";
    fs::create_directories(spaced / "System32");
    const auto spaced_tar = spaced / "System32" / "tar.exe";
    std::ofstream(spaced_tar) << "";
    CHECK(pulp::cli::windows_tar_executable(spaced.string()) == spaced_tar.string());
    CHECK(pulp::cli::windows_tar_program(spaced.string()) == shell_quote(spaced_tar.string()));
    fs::remove_all(parent);
}

TEST_CASE("windows_tar_program: shell command form quotes metacharacter paths",
          "[cli][cache][shell-quote]") {
    namespace fs = std::filesystem;
    const pulp::test::ScopedTempDir dir("pulp-tar-shell-");
    const auto parent = fs::path{"pulp-tar-shell-fixture-" + dir.path.filename().string()};
    const auto root = parent / "system&root";
    std::error_code ec;
    REQUIRE(fs::create_directories(root / "System32", ec));
    const auto tar = root / "System32" / "tar.exe";
    std::ofstream(tar) << "";

    CHECK(pulp::cli::windows_tar_program(root.string()) == shell_quote(tar.string()));
    fs::remove_all(parent);
}

TEST_CASE("tar extraction arguments keep metacharacter paths atomic", "[cli][cache][process]") {
    namespace fs = std::filesystem;
    const auto archive = fs::path{"system&root"} / "sdk.tar.gz";
    const auto destination = fs::path{"output&dir"};
    const auto args = pulp::cli::tar_extract_arguments(archive, destination);
    REQUIRE(args.size() == 4);
    CHECK(args[0] == "-xzf");
    CHECK(args[1] == archive.string());
    CHECK(args[2] == "-C");
    CHECK(args[3] == destination.string());
}

TEST_CASE("tar extraction arguments are UTF-8", "[cli][cache][process]") {
    // A Windows ANSI code page holds the first character at most.
    const std::string home = "Zo\xC3\xAB\xF0\x9F\x98\x80";
    const auto dir = std::filesystem::path{u8"Zo\u00EB\U0001F600"};
    const auto args = pulp::cli::tar_extract_arguments(dir / "sdk.tar.gz", dir);
    REQUIRE(args.size() == 4);
    CHECK(args[1].substr(0, home.size()) == home);
    CHECK(args[3] == home);
}
