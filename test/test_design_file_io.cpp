// SPDX-License-Identifier: MIT
//
// File IO and ledger-shape checks behind `pulp design lint-adherence` and
// `pulp design record`.

#include <catch2/catch_test_macros.hpp>

#include "support/unique_temp_dir.hpp"
#include "tools/cli/design_file_io.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace pulp::cli::design;

namespace {

struct Scratch {
    fs::path path = pulp::test::make_unique_temp_dir("pulp-design-file-io");
    ~Scratch() {
        std::error_code ec;
        fs::permissions(path, fs::perms::owner_all, ec);
        fs::remove_all(path, ec);
    }
};

void write_raw(const fs::path& p, const std::string& text) {
    std::ofstream f(p, std::ios::binary);
    f << text;
}

std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

} // namespace

TEST_CASE("checked read reports every failure it can see", "[cli][design-file-io]") {
    Scratch s;
    std::string out = "stale";

    SECTION("missing path") {
        CHECK_FALSE(read_text_file_checked(s.path / "none.js", out));
        CHECK(out.empty());
    }
    SECTION("a directory is not a readable file") {
        fs::create_directories(s.path / "dir.js");
        CHECK_FALSE(read_text_file_checked(s.path / "dir.js", out));
    }
    SECTION("files of several sizes read completely") {
        for (std::size_t size : {std::size_t{0}, std::size_t{5}, std::size_t{20000}}) {
            const auto f = s.path / ("f" + std::to_string(size));
            const std::string body(size, 'x');
            write_raw(f, body);
            REQUIRE(read_text_file_checked(f, out));
            CHECK(out == body);
        }
    }
#if !defined(_WIN32)
    SECTION("an unreadable file fails instead of reading as empty") {
        const auto f = s.path / "hidden.js";
        write_raw(f, "el.style.color = \"#ff0000\";\n");
        fs::permissions(f, fs::perms::none);
        if (::access(f.c_str(), R_OK) == 0)
            SKIP("permission bits do not restrict this user");
        CHECK_FALSE(read_text_file_checked(f, out));
        CHECK(out.empty());
    }
    SECTION("a stream read error is a failure, not empty content") {
        // A directory opened through stdio opens but fails on read with EISDIR.
        std::FILE* fp = std::fopen(s.path.c_str(), "rb");
        if (!fp)
            SKIP("directories cannot be opened for reading here");
        CHECK_FALSE(read_stream_checked(fp, out));
        CHECK(out.empty());
        std::fclose(fp);
    }
#endif
    SECTION("a null stream fails") {
        CHECK_FALSE(read_stream_checked(nullptr, out));
    }
}

TEST_CASE("atomic write replaces content and keeps the destination mode", "[cli][design-file-io]") {
    Scratch s;
    const auto dest = s.path / "ledger.json";

    REQUIRE(write_text_file_atomic(dest, "one"));
    CHECK(slurp(dest) == "one");
    REQUIRE(write_text_file_atomic(dest, "two"));
    CHECK(slurp(dest) == "two");

    // No temp file is left behind.
    int entries = 0;
    for (const auto& e : fs::directory_iterator(s.path)) {
        (void)e;
        ++entries;
    }
    CHECK(entries == 1);

#if !defined(_WIN32)
    // A new file is 0644; an existing one keeps its mode.
    struct stat st;
    REQUIRE(::stat(dest.c_str(), &st) == 0);
    CHECK((st.st_mode & 07777) == 0644);
    fs::permissions(dest, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read |
                              fs::perms::group_write);
    REQUIRE(write_text_file_atomic(dest, "three"));
    REQUIRE(::stat(dest.c_str(), &st) == 0);
    CHECK((st.st_mode & 07777) == 0660);
#endif
}

#if !defined(_WIN32)
TEST_CASE("atomic write does not follow a pre-created temp symlink", "[cli][design-file-io]") {
    Scratch s;
    const auto victim = s.path / "victim.txt";
    write_raw(victim, "KEEP");
    const auto dest = s.path / "out.json";
    // Links at the names an older fixed-suffix scheme would have used.
    for (const char* suffix : {".pulp-tmp", ".pulp-tweak.tmp", ".pulp-tmp.XXXXXX"})
        fs::create_symlink(victim, s.path / ("out.json" + std::string(suffix)));

    REQUIRE(write_text_file_atomic(dest, "payload"));
    CHECK(slurp(victim) == "KEEP");
    CHECK(fs::is_regular_file(dest));
    CHECK_FALSE(fs::is_symlink(dest));
    CHECK(slurp(dest) == "payload");
}

TEST_CASE("atomic write fails cleanly when the directory cannot be written",
          "[cli][design-file-io]") {
    Scratch s;
    fs::permissions(s.path, fs::perms::owner_read | fs::perms::owner_exec);
    if (::access(s.path.c_str(), W_OK) == 0)
        SKIP("permission bits do not restrict this user");
    CHECK_FALSE(write_text_file_atomic(s.path / "x.json", "data"));
}
#endif

TEST_CASE("JSON documents are read whole, never as a valid prefix", "[cli][design-file-io]") {
    CHECK(parse_json_document(R"({"assets": []})").has_value());
    CHECK(parse_json_document("  [1, 2]\n").has_value());
    CHECK(parse_json_document(R"({"s": "a } b \" ]"})").has_value());

    CHECK_FALSE(parse_json_document(R"({"assets": []} trailing)").has_value());
    CHECK_FALSE(parse_json_document(R"({"a": 1}{"b": 2})").has_value());
    CHECK_FALSE(parse_json_document(R"({"assets": [)").has_value());
    CHECK_FALSE(parse_json_document(R"({"a": "unterminated)").has_value());
    CHECK_FALSE(parse_json_document("").has_value());
    CHECK_FALSE(parse_json_document("42").has_value());
    CHECK_FALSE(parse_json_document(R"({"a" 1})").has_value());
}

TEST_CASE("a ledger is intact only when nothing in it would be dropped", "[cli][design-file-io]") {
    CHECK(ledger_json_is_intact("{}"));
    CHECK(ledger_json_is_intact(R"({"assets": []})"));
    CHECK(ledger_json_is_intact(R"({"assets": [{"name": "panel", "version": "v1"}]})"));

    CHECK_FALSE(ledger_json_is_intact(""));
    CHECK_FALSE(ledger_json_is_intact("not json"));
    CHECK_FALSE(ledger_json_is_intact("[]"));
    CHECK_FALSE(ledger_json_is_intact(R"({"assets": "corrupt"})"));
    CHECK_FALSE(ledger_json_is_intact(R"({"assets": [1]})"));
    CHECK_FALSE(ledger_json_is_intact(R"({"assets": [{"version": "v1"}]})"));
    CHECK_FALSE(ledger_json_is_intact(R"({"assets": [{"name": ""}]})"));
    CHECK_FALSE(ledger_json_is_intact(R"({"assets": [{"name": 7}]})"));
    CHECK_FALSE(ledger_json_is_intact(R"({"assets": []} trailing)"));
    CHECK_FALSE(ledger_json_is_intact(R"({"assets": [{"name": "panel"})"));
}
