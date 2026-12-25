// SPDX-License-Identifier: MIT
//
// pulp #1814 — unit tests for the version-pinned SDK tarball filename
// helper. Pins the back-compat contract on the legacy unversioned
// filename so `pulp cache fetch skia` can clean it up best-effort
// without ambiguity, and asserts the new versioned shape so a future
// edit can't accidentally drop the version pin and reintroduce the
// stale-cache bug.

#include "../tools/cli/move_directory.hpp"
#include "../tools/cli/sdk_cache_paths.hpp"
#include "support/unique_temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <fstream>
#include <string>

using pulp::cli::sdk_tarball_filename;
using pulp::cli::legacy_unversioned_sdk_tarball_filename;

TEST_CASE("sdk_tarball_filename: encodes the SDK version + platform",
          "[cli][cache][issue-1814]") {
    REQUIRE(sdk_tarball_filename("0.92.0", "darwin-arm64") ==
            "pulp-sdk-v0.92.0-darwin-arm64.tar.gz");
    REQUIRE(sdk_tarball_filename("1.0.0", "linux-x64") ==
            "pulp-sdk-v1.0.0-linux-x64.tar.gz");
    REQUIRE(sdk_tarball_filename("0.78.3", "windows-arm64") ==
            "pulp-sdk-v0.78.3-windows-arm64.tar.gz");
}

TEST_CASE("an unpacked SDK is moved into its cache folder, not written twice", "[cli][cache]") {
    namespace fs = std::filesystem;
    const fs::path root = pulp::test::make_unique_temp_dir("pulp-sdk-move");
    const auto write = [](const fs::path& file, const std::string& text) {
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << text;
    };
    const auto read = [](const fs::path& file) {
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    const auto from = root / "from", to = root / "to";
    write(from / "version.txt", "1.2.3");
    write(from / "lib/cmake/Pulp.cmake", "new");
    write(from / "include/a.hpp", "a");
    // Left by an interrupted install: this directory cannot be renamed over.
    write(to / "lib/cmake/Pulp.cmake", "old");

    pulp::cli::move_directory_contents(from, to);

    CHECK(read(to / "version.txt") == "1.2.3");
    CHECK(read(to / "lib/cmake/Pulp.cmake") == "new");
    CHECK(read(to / "include/a.hpp") == "a");
    // Moved, where that is possible.
    CHECK_FALSE(fs::exists(from / "include"));
    CHECK_FALSE(fs::exists(from / "version.txt"));
    fs::remove_all(root);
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
    REQUIRE(legacy_unversioned_sdk_tarball_filename("linux-x64") ==
            "pulp-sdk-linux-x64.tar.gz");
    REQUIRE(legacy_unversioned_sdk_tarball_filename("windows-x64") ==
            "pulp-sdk-windows-x64.tar.gz");
}

TEST_CASE("sdk_tarball_filename and legacy form disagree on every supported "
          "platform — guarantees the cleanup pass deletes legacy files only",
          "[cli][cache][issue-1814]") {
    // If the legacy file ever happens to equal a versioned file, the
    // cleanup pass would delete a fresh cache hit. Guard against
    // accidental shape convergence.
    for (const auto& platform : {"darwin-arm64", "darwin-x64",
                                  "linux-arm64", "linux-x64",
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

TEST_CASE("sdk_tarball_filename: platform strings are not normalized",
          "[cli][cache]") {
    REQUIRE(sdk_tarball_filename("0.92.0", "Darwin-ARM64") ==
            "pulp-sdk-v0.92.0-Darwin-ARM64.tar.gz");
}

TEST_CASE("legacy_unversioned_sdk_tarball_filename: empty platform keeps legacy prefix",
          "[cli][cache]") {
    REQUIRE(legacy_unversioned_sdk_tarball_filename("") == "pulp-sdk-.tar.gz");
}

TEST_CASE("sdk_tarball_filename: empty version keeps the version slot visible",
          "[cli][cache]") {
    REQUIRE(sdk_tarball_filename("", "linux-x64") ==
            "pulp-sdk-v-linux-x64.tar.gz");
    REQUIRE(sdk_tarball_filename("", "darwin-arm64") ==
            "pulp-sdk-v-darwin-arm64.tar.gz");
}

TEST_CASE("sdk_tarball_filename: empty platform keeps the trailing platform slot",
          "[cli][cache]") {
    REQUIRE(sdk_tarball_filename("0.92.0", "") ==
            "pulp-sdk-v0.92.0-.tar.gz");
}

TEST_CASE("sdk_tarball_filename: literal input is preserved for cache-key transparency",
          "[cli][cache]") {
    REQUIRE(sdk_tarball_filename(" 0.92.0 ", "linux x64") ==
            "pulp-sdk-v 0.92.0 -linux x64.tar.gz");
    REQUIRE(legacy_unversioned_sdk_tarball_filename("linux x64") ==
            "pulp-sdk-linux x64.tar.gz");
}
