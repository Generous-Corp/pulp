// Unit tests for the update-check core.
//
// Covers:
//   - Cache JSON round-trip
//   - Cache read/write against a tmp dir
//   - is_cache_stale across intervals
//   - Semver parsing / is_newer
//   - Banner composition (exact string)
//   - TOML key writer: replace-in-place, append-to-section,
//     create-missing-section, comment tolerance
//   - Fetcher injection: refresh_cache with a FakeFetcher never
//     touches the network, carries forward previous values on failure

#include <catch2/catch_test_macros.hpp>

#include "tools/cli/update_check.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#ifdef _WIN32
#  include <process.h>
#  define pulp_getpid() _getpid()
#else
#  include <unistd.h>
#  define pulp_getpid() ::getpid()
#endif

namespace uc = pulp::cli::update_check;
namespace fs = std::filesystem;

namespace {

struct FakeFetcher : uc::Fetcher {
    uc::FetchResult canned;
    int call_count = 0;
    std::string last_owner_repo;

    uc::FetchResult fetch_latest_release(const std::string& owner_repo) override {
        ++call_count;
        last_owner_repo = owner_repo;
        return canned;
    }
};

fs::path make_tmpdir(const std::string& tag) {
    auto base = fs::temp_directory_path() /
                ("pulp-test-update-check-" + tag + "-" +
                 std::to_string(pulp_getpid()) + "-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code ec;
    fs::create_directories(base, ec);
    return base;
}

}  // namespace

// ── Cache JSON round-trip ───────────────────────────────────────────────────

TEST_CASE("update-cache JSON round-trips through parse/serialize",
          "[cli][update-check][issue-547]") {
    uc::CacheEntry e;
    e.last_check_epoch_sec = 1'713'638'400;
    e.latest_version = "0.28.0";
    e.release_notes_url = "https://github.com/danielraffel/pulp/releases/tag/v0.28.0";
    e.banner_shown_for_version = "0.27.0";

    auto s = uc::serialize_cache_json(e);
    auto e2 = uc::parse_cache_json(s);

    REQUIRE(e2.schema == uc::kCacheSchemaVersion);
    REQUIRE(e2.last_check_epoch_sec == e.last_check_epoch_sec);
    REQUIRE(e2.latest_version == e.latest_version);
    REQUIRE(e2.release_notes_url == e.release_notes_url);
    REQUIRE(e2.banner_shown_for_version == e.banner_shown_for_version);
}

TEST_CASE("parse_cache_json tolerates missing/unknown fields",
          "[cli][update-check][issue-547]") {
    auto a = uc::parse_cache_json("{}");
    REQUIRE(a.last_check_epoch_sec == 0);
    REQUIRE(a.latest_version.empty());

    // Forward-compat: future schema with extra fields must not reject.
    auto b = uc::parse_cache_json(R"({
        "schema": 2,
        "last_check_epoch_sec": 42,
        "latest_version": "1.2.3",
        "future_field_we_dont_know": "ok"
    })");
    REQUIRE(b.schema == 2);
    REQUIRE(b.last_check_epoch_sec == 42);
    REQUIRE(b.latest_version == "1.2.3");

    // Malformed JSON yields defaults, not an exception.
    auto c = uc::parse_cache_json("not json at all");
    REQUIRE(c.latest_version.empty());
}

TEST_CASE("parse_cache_json keeps defaults for non-positive schema and malformed ints",
          "[cli][update-check]") {
    auto negative_schema = uc::parse_cache_json(R"({
        "schema": -7,
        "last_check_epoch_sec": -42,
        "latest_version": "0.1.0"
    })");
    REQUIRE(negative_schema.schema == uc::kCacheSchemaVersion);
    REQUIRE(negative_schema.last_check_epoch_sec == -42);
    REQUIRE(negative_schema.latest_version == "0.1.0");

    auto huge_int = uc::parse_cache_json(R"({
        "schema": 999999999999999999999999999999,
        "last_check_epoch_sec": 999999999999999999999999999999,
        "latest_version": "0.2.0"
    })");
    REQUIRE(huge_int.schema == uc::kCacheSchemaVersion);
    REQUIRE(huge_int.last_check_epoch_sec == 0);
    REQUIRE(huge_int.latest_version == "0.2.0");
}

TEST_CASE("serialize_cache_json escapes cache string fields",
          "[cli][update-check]") {
    uc::CacheEntry entry;
    entry.latest_version = "1.2.3\nnext";
    entry.release_notes_url = "https://example.invalid/tag/\"quoted\"";
    entry.banner_shown_for_version = std::string("shown\t") + char(0x01);

    auto json = uc::serialize_cache_json(entry);

    REQUIRE(json.find("\"latest_version\": \"1.2.3\\nnext\"") != std::string::npos);
    REQUIRE(json.find("\"release_notes_url\": \"https://example.invalid/tag/\\\"quoted\\\"\"") !=
            std::string::npos);
    REQUIRE(json.find("\"banner_shown_for_version\": \"shown\\t\\u0001\"") !=
            std::string::npos);
}

TEST_CASE("write_cache_file + read_cache_file atomically round-trip",
          "[cli][update-check][issue-547]") {
    auto dir = make_tmpdir("roundtrip");
    auto path = dir / "update-cache.json";

    uc::CacheEntry e;
    e.last_check_epoch_sec = 99'999;
    e.latest_version = "9.9.9";
    REQUIRE(uc::write_cache_file(path, e));
    REQUIRE(fs::exists(path));

    auto back = uc::read_cache_file(path);
    REQUIRE(back.has_value());
    REQUIRE(back->latest_version == "9.9.9");

    fs::remove_all(dir);
}

TEST_CASE("write_cache_file creates parents and reports blocked parent paths",
          "[cli][update-check]") {
    auto dir = make_tmpdir("write-cache-parents");

    uc::CacheEntry entry;
    entry.latest_version = "1.2.3";

    auto nested = dir / "nested" / "cache" / "update-cache.json";
    REQUIRE(uc::write_cache_file(nested, entry));
    REQUIRE(fs::exists(nested));
    REQUIRE(uc::read_cache_file(nested)->latest_version == "1.2.3");

    auto blocker = dir / "blocker";
    std::ofstream(blocker) << "not-a-dir";
    REQUIRE_FALSE(uc::write_cache_file(blocker / "update-cache.json", entry));

    fs::remove_all(dir);
}

TEST_CASE("read_cache_file returns nullopt only for missing files",
          "[cli][update-check][issue-547]") {
    auto dir = make_tmpdir("missing");
    auto path = dir / "nope.json";
    REQUIRE_FALSE(uc::read_cache_file(path).has_value());

    // Malformed → empty entry, not nullopt.
    auto bad = dir / "bad.json";
    for (const auto* text :
         {"}{not valid", R"({"latest_version":"vv1.2.3"})",
          R"({"latest_version":"1.2.3","release_notes_url":"https://x/releases/tag/v1.2.4"})"}) {
        std::ofstream(bad) << text;
        auto result = uc::read_cache_file(bad);
        REQUIRE(result.has_value());
        REQUIRE(result->latest_version.empty());
    }
    fs::remove_all(dir);
}

// ── Age check ───────────────────────────────────────────────────────────────

TEST_CASE("is_cache_stale: never-checked + interval rules",
          "[cli][update-check][issue-547]") {
    uc::CacheEntry never{};   // last_check = 0
    REQUIRE(uc::is_cache_stale(never, 1'000, 24));

    // Fresh: 1h old under a 24h interval -> not stale
    uc::CacheEntry fresh;
    fresh.last_check_epoch_sec = 1'000'000;
    REQUIRE_FALSE(uc::is_cache_stale(fresh, 1'000'000 + 3600, 24));

    // Exactly at interval boundary -> stale.
    REQUIRE(uc::is_cache_stale(fresh, 1'000'000 + 24 * 3600, 24));

    // Clock skew backwards -> defensively refresh.
    REQUIRE(uc::is_cache_stale(fresh, 500'000, 24));

    // interval_hours == 0 -> disabled (never stale).
    REQUIRE_FALSE(uc::is_cache_stale(never, 1'000, 0));
}

// ── Semver ──────────────────────────────────────────────────────────────────

TEST_CASE("parse_semver handles common shapes", "[cli][update-check][issue-547]") {
    auto a = uc::parse_semver("0.27.0");
    REQUIRE(a.ok);
    REQUIRE(a.major == 0);
    REQUIRE(a.minor == 27);
    REQUIRE(a.patch == 0);

    auto b = uc::parse_semver("v1.2.3");
    REQUIRE(b.ok);
    REQUIRE(b.major == 1);

    auto c = uc::parse_semver("1.2.3-rc.1");
    REQUIRE(c.ok);
    REQUIRE(c.patch == 3);

    auto d = uc::parse_semver("not-a-version");
    REQUIRE_FALSE(d.ok);
}

TEST_CASE("parse_semver tolerates release tag boundaries",
          "[cli][update-check][issue-547][issue-643]") {
    auto upper = uc::parse_semver("V2.4.6");
    REQUIRE(upper.ok);
    REQUIRE(upper.major == 2);
    REQUIRE(upper.minor == 4);
    REQUIRE(upper.patch == 6);

    auto build = uc::parse_semver("1.2.3+build.7");
    REQUIRE(build.ok);
    REQUIRE(build.major == 1);
    REQUIRE(build.minor == 2);
    REQUIRE(build.patch == 3);

    auto extra = uc::parse_semver("3.4.5.6");
    REQUIRE(extra.ok);
    REQUIRE(extra.major == 3);
    REQUIRE(extra.minor == 4);
    REQUIRE(extra.patch == 5);

    REQUIRE_FALSE(uc::parse_semver("1.two.3").ok);
    REQUIRE_FALSE(uc::parse_semver("1..3").ok);
}

TEST_CASE("parse_semver accepts short release triples with zero-filled tail",
          "[cli][update-check]") {
    auto major_only = uc::parse_semver("7");
    REQUIRE(major_only.ok);
    REQUIRE(major_only.major == 7);
    REQUIRE(major_only.minor == 0);
    REQUIRE(major_only.patch == 0);

    auto major_minor = uc::parse_semver("7.8");
    REQUIRE(major_minor.ok);
    REQUIRE(major_minor.major == 7);
    REQUIRE(major_minor.minor == 8);
    REQUIRE(major_minor.patch == 0);

    REQUIRE_FALSE(uc::parse_semver(".7.8").ok);
    REQUIRE_FALSE(uc::parse_semver("7.").ok);
}

TEST_CASE("is_newer compares correctly", "[cli][update-check][issue-547]") {
    REQUIRE(uc::is_newer("0.27.0", "0.28.0"));
    REQUIRE(uc::is_newer("0.27.0", "1.0.0"));
    REQUIRE_FALSE(uc::is_newer("0.28.0", "0.28.0"));
    REQUIRE_FALSE(uc::is_newer("0.28.0", "0.27.9"));
    // Unparseable input is never reported newer.
    REQUIRE_FALSE(uc::is_newer("dev-build", "1.0.0"));
    REQUIRE_FALSE(uc::is_newer("1.0.0", "abc"));
}

TEST_CASE("compare_semver orders each component and ignores invalid triples",
          "[cli][update-check]") {
    REQUIRE(uc::compare_semver(uc::parse_semver("1.0.0"),
                               uc::parse_semver("2.0.0")) == -1);
    REQUIRE(uc::compare_semver(uc::parse_semver("2.1.0"),
                               uc::parse_semver("2.0.9")) == 1);
    REQUIRE(uc::compare_semver(uc::parse_semver("2.1.3"),
                               uc::parse_semver("2.1.3")) == 0);
    REQUIRE(uc::compare_semver(uc::parse_semver("bad"),
                               uc::parse_semver("2.1.3")) == 0);
}

// ── Banner ──────────────────────────────────────────────────────────────────

TEST_CASE("compose_banner emits the exact Section A single-line shape",
          "[cli][update-check][issue-547]") {
    auto b = uc::compose_banner("0.27.0", "0.28.0");
    // Locked verbatim — any reviewer can eyeball this against the
    // design doc. If you need to change this line, update the test
    // in the same PR.
    REQUIRE(b ==
            "Pulp v0.28.0 available (you have v0.27.0). "
            "Run `pulp upgrade` or `pulp config set update.mode manual` to silence.");
}

// ── TOML key writer ─────────────────────────────────────────────────────────

TEST_CASE("write_toml_key_in_section creates missing section",
          "[cli][update-check][issue-547]") {
    auto out = uc::write_toml_key_in_section("", "update", "mode", "manual");
    REQUIRE(out.find("[update]") != std::string::npos);
    REQUIRE(out.find("mode = \"manual\"") != std::string::npos);
    REQUIRE(uc::read_toml_key_in_section(out, "update", "mode") == "manual");
}

TEST_CASE("write_toml_key_in_section appends after existing content without trailing newline",
          "[cli][update-check]") {
    std::string src =
        "[create]\n"
        "projects_dir = \"~/dev\"";

    auto out = uc::write_toml_key_in_section(src, "update", "mode", "manual");
    REQUIRE(out.find("projects_dir = \"~/dev\"\n\n[update]\nmode = \"manual\"\n") !=
            std::string::npos);
    REQUIRE(uc::read_toml_key_in_section(out, "update", "mode") == "manual");
}

TEST_CASE("write_toml_key_in_section replaces existing key in-place",
          "[cli][update-check][issue-547]") {
    std::string src =
        "[update]\n"
        "mode = \"prompt\"\n"
        "check_interval_hours = \"24\"\n";
    auto out = uc::write_toml_key_in_section(src, "update", "mode", "off");
    REQUIRE(uc::read_toml_key_in_section(out, "update", "mode") == "off");
    REQUIRE(uc::read_toml_key_in_section(out, "update", "check_interval_hours") == "24");
    // No duplicate key line.
    std::size_t count = 0;
    std::string::size_type p = 0;
    while ((p = out.find("mode =", p)) != std::string::npos) { ++count; ++p; }
    REQUIRE(count == 1);
}

TEST_CASE("write_toml_key_in_section appends key to existing section",
          "[cli][update-check][issue-547]") {
    std::string src =
        "[update]\n"
        "mode = \"prompt\"\n"
        "\n"
        "[create]\n"
        "projects_dir = \"~/dev\"\n";
    auto out = uc::write_toml_key_in_section(src, "update", "check_interval_hours", "12");
    REQUIRE(uc::read_toml_key_in_section(out, "update", "check_interval_hours") == "12");
    REQUIRE(uc::read_toml_key_in_section(out, "update", "mode") == "prompt");
    REQUIRE(uc::read_toml_key_in_section(out, "create", "projects_dir") == "~/dev");
}

TEST_CASE("write_toml_key_in_section respects adjacent sections and inline section comments",
          "[cli][update-check][issue-547][issue-643]") {
    std::string src =
        "[update] # user preferences\n"
        "\n"
        "[create]\n"
        "projects_dir = \"~/dev\"\n";

    auto out = uc::write_toml_key_in_section(src, "update", "mode", "manual");
    REQUIRE(uc::read_toml_key_in_section(out, "update", "mode") == "manual");
    REQUIRE(uc::read_toml_key_in_section(out, "create", "projects_dir") == "~/dev");

    auto update_pos = out.find("[update]");
    auto mode_pos = out.find("mode = \"manual\"");
    auto create_pos = out.find("[create]");
    REQUIRE(update_pos != std::string::npos);
    REQUIRE(mode_pos != std::string::npos);
    REQUIRE(create_pos != std::string::npos);
    REQUIRE(update_pos < mode_pos);
    REQUIRE(mode_pos < create_pos);

    auto replaced = uc::write_toml_key_in_section(out, "update", "mode", "off");
    REQUIRE(uc::read_toml_key_in_section(replaced, "update", "mode") == "off");
    REQUIRE(replaced.find("mode = \"manual\"") == std::string::npos);
}

TEST_CASE("read_toml_key_in_section ignores commented examples",
          "[cli][update-check][issue-547]") {
    std::string src =
        "[update]\n"
        "# mode = \"auto\"   # example\n"
        "mode = \"prompt\"\n";
    REQUIRE(uc::read_toml_key_in_section(src, "update", "mode") == "prompt");
}

TEST_CASE("read_toml_key_in_section trims quoted values before inline comments",
          "[cli][update-check][toml][comments]") {
    std::string src =
        "[update]\n"
        "mode =   \"manual\"   # selected by user\n"
        "channel = beta\n";

    REQUIRE(uc::read_toml_key_in_section(src, "update", "mode") == "manual");
    REQUIRE(uc::read_toml_key_in_section(src, "update", "channel") == "beta");
}

TEST_CASE("write_toml_key_in_section appends into empty section before the next section",
          "[cli][update-check][toml][section-insert]") {
    std::string src =
        "[update]\n"
        "\n"
        "[pr]\n"
        "workflow = \"github\"\n";

    auto out = uc::write_toml_key_in_section(src, "update", "mode", "manual");
    REQUIRE(uc::read_toml_key_in_section(out, "update", "mode") == "manual");
    REQUIRE(uc::read_toml_key_in_section(out, "pr", "workflow") == "github");

    auto update_pos = out.find("[update]");
    auto mode_pos = out.find("mode = \"manual\"");
    auto pr_pos = out.find("[pr]");
    REQUIRE(update_pos != std::string::npos);
    REQUIRE(mode_pos != std::string::npos);
    REQUIRE(pr_pos != std::string::npos);
    REQUIRE(update_pos < mode_pos);
    REQUIRE(mode_pos < pr_pos);
}

TEST_CASE("read_toml_key_in_section handles bare values and section boundaries",
          "[cli][update-check]") {
    std::string src =
        "[update]\n"
        "mode = manual\n"
        "\n"
        "[other]\n"
        "mode = off\n";

    REQUIRE(uc::read_toml_key_in_section(src, "update", "mode") == "manual");
    REQUIRE(uc::read_toml_key_in_section(src, "other", "mode") == "off");
    REQUIRE(uc::read_toml_key_in_section(src, "missing", "mode").empty());
    REQUIRE(uc::read_toml_key_in_section(src, "update", "interval").empty());
}

TEST_CASE("read_toml_key_in_section does not match substring keys",
          "[cli][update-check]") {
    std::string src =
        "[update]\n"
        "mode_name = \"auto\"\n"
        "my_mode = \"off\"\n"
        "mode = \"manual\"\n";

    REQUIRE(uc::read_toml_key_in_section(src, "update", "mode") == "manual");
    REQUIRE(uc::read_toml_key_in_section(src, "update", "mode_name") == "auto");
}

// ── Fetcher injection ───────────────────────────────────────────────────────

TEST_CASE("refresh_cache consumes fake fetcher, no network",
          "[cli][update-check][issue-547]") {
    FakeFetcher fetcher;
    fetcher.canned.ok = true;
    fetcher.canned.latest_version = "1.2.3";
    fetcher.canned.release_notes_url = "https://example/tag/v1.2.3";

    uc::CacheEntry prev;
    auto next = uc::refresh_cache(fetcher, prev, "owner/repo", 1'000);

    REQUIRE(fetcher.call_count == 1);
    REQUIRE(fetcher.last_owner_repo == "owner/repo");
    REQUIRE(next.latest_version == "1.2.3");
    REQUIRE(next.release_notes_url == "https://example/tag/v1.2.3");
    REQUIRE(next.last_check_epoch_sec == 1'000);
}

TEST_CASE("refresh_cache carries forward previous on fetch failure",
          "[cli][update-check][issue-547]") {
    FakeFetcher fetcher;
    fetcher.canned.ok = false;
    fetcher.canned.error = "network down";

    uc::CacheEntry prev;
    prev.latest_version = "0.99.0";
    prev.release_notes_url = "https://example/tag/v0.99.0";
    prev.last_check_epoch_sec = 500;

    auto next = uc::refresh_cache(fetcher, prev, "owner/repo", 2'000);
    // Previous latest preserved — don't clobber a known-good value on
    // a transient network failure. But the timestamp advances so we
    // don't hammer the API on every invocation.
    REQUIRE(next.latest_version == "0.99.0");
    REQUIRE(next.release_notes_url == "https://example/tag/v0.99.0");
    REQUIRE(next.last_check_epoch_sec == 2'000);
}

// ── resolve_latest_with_persist ────────────────────────────────────────
//
// Regression for the "cache permanently stuck at v0.73.0 despite v0.78.2
// being live" trap: pulp_cli.cpp's detached background refresh gets reaped
// at process exit before curl finishes, so the cache never gets updated
// through that path. The upgrade surfaces have to refresh synchronously
// AND persist the result themselves.

TEST_CASE("resolve_latest_with_persist returns fresh-cache value without fetching",
          "[cli][update-check][issue-1599]") {
    auto dir = make_tmpdir("resolve-fresh");
    auto path = dir / "update-cache.json";

    uc::CacheEntry seed;
    seed.last_check_epoch_sec = 1'000;   // 1h ago at "now"=4'600
    seed.latest_version = "0.78.2";
    seed.release_notes_url = "https://example/tag/v0.78.2";
    REQUIRE(uc::write_cache_file(path, seed));

    FakeFetcher fetcher;
    fetcher.canned.ok = true;
    fetcher.canned.latest_version = "9.9.9";   // would be returned if called

    auto resolved = uc::resolve_latest_with_persist(
        fetcher, path, "owner/repo", /*now=*/4'600, /*interval_hours=*/24);

    REQUIRE(resolved.ok);
    REQUIRE_FALSE(resolved.refreshed);
    REQUIRE(resolved.latest_version == "0.78.2");
    REQUIRE(fetcher.call_count == 0);
}

TEST_CASE("resolve_latest_with_persist refreshes + writes when cache is stale",
          "[cli][update-check][issue-1599]") {
    auto dir = make_tmpdir("resolve-stale");
    auto path = dir / "update-cache.json";

    uc::CacheEntry seed;
    seed.last_check_epoch_sec = 1'000;
    seed.latest_version = "0.73.0";   // stuck-stale value
    seed.release_notes_url = "https://example/tag/v0.73.0";
    REQUIRE(uc::write_cache_file(path, seed));

    FakeFetcher fetcher;
    fetcher.canned.ok = true;
    fetcher.canned.latest_version = "0.78.2";
    fetcher.canned.release_notes_url = "https://example/tag/v0.78.2";

    // 25h later → stale
    const std::int64_t now = 1'000 + 25 * 3600;
    auto resolved = uc::resolve_latest_with_persist(
        fetcher, path, "owner/repo", now, 24);

    REQUIRE(resolved.ok);
    REQUIRE(resolved.refreshed);
    REQUIRE(resolved.latest_version == "0.78.2");
    REQUIRE(fetcher.call_count == 1);

    // Persisted to disk so the next invocation doesn't re-fetch.
    auto on_disk = uc::read_cache_file(path);
    REQUIRE(on_disk.has_value());
    REQUIRE(on_disk->latest_version == "0.78.2");
    REQUIRE(on_disk->last_check_epoch_sec == now);
}

TEST_CASE("resolve_latest_with_persist refreshes when no cache file exists",
          "[cli][update-check][issue-1599]") {
    auto dir = make_tmpdir("resolve-empty");
    auto path = dir / "update-cache.json";   // intentionally not created

    FakeFetcher fetcher;
    fetcher.canned.ok = true;
    fetcher.canned.latest_version = "1.2.3";
    fetcher.canned.release_notes_url = "https://example/tag/v1.2.3";

    auto resolved = uc::resolve_latest_with_persist(
        fetcher, path, "owner/repo", /*now=*/5'000, /*interval_hours=*/24);

    REQUIRE(resolved.ok);
    REQUIRE(resolved.refreshed);
    REQUIRE(resolved.latest_version == "1.2.3");

    auto on_disk = uc::read_cache_file(path);
    REQUIRE(on_disk.has_value());
    REQUIRE(on_disk->latest_version == "1.2.3");
}

TEST_CASE("resolve_latest_with_persist leaves disk untouched on fetch failure",
          "[cli][update-check][issue-1599]") {
    auto dir = make_tmpdir("resolve-fail");
    auto path = dir / "update-cache.json";

    uc::CacheEntry seed;
    seed.last_check_epoch_sec = 1'000;
    seed.latest_version = "0.73.0";
    seed.release_notes_url = "https://example/tag/v0.73.0";
    REQUIRE(uc::write_cache_file(path, seed));

    FakeFetcher fetcher;
    fetcher.canned.ok = false;
    fetcher.canned.error = "curl failed";

    const std::int64_t now = 1'000 + 25 * 3600;
    auto resolved = uc::resolve_latest_with_persist(
        fetcher, path, "owner/repo", now, 24);

    REQUIRE_FALSE(resolved.ok);
    REQUIRE(resolved.refreshed);
    REQUIRE(resolved.error == "curl failed");

    // Don't clobber a known-good value with a transient failure.
    auto on_disk = uc::read_cache_file(path);
    REQUIRE(on_disk.has_value());
    REQUIRE(on_disk->latest_version == "0.73.0");
    REQUIRE(on_disk->last_check_epoch_sec == 1'000);
}

TEST_CASE("resolve_latest_with_persist refreshes when cached version is empty",
          "[cli][update-check][issue-1599]") {
    auto dir = make_tmpdir("resolve-empty-version");
    auto path = dir / "update-cache.json";

    uc::CacheEntry seed;
    seed.last_check_epoch_sec = 4'500;   // recent timestamp
    seed.latest_version = "";            // but no version
    REQUIRE(uc::write_cache_file(path, seed));

    FakeFetcher fetcher;
    fetcher.canned.ok = true;
    fetcher.canned.latest_version = "0.80.0";

    auto resolved = uc::resolve_latest_with_persist(
        fetcher, path, "owner/repo", /*now=*/5'000, /*interval_hours=*/24);

    REQUIRE(resolved.ok);
    REQUIRE(resolved.refreshed);
    REQUIRE(resolved.latest_version == "0.80.0");
}

TEST_CASE("resolve_latest_with_persist supports empty cache path without writing",
          "[cli][update-check]") {
    FakeFetcher fetcher;
    fetcher.canned.ok = true;
    fetcher.canned.latest_version = "0.81.0";
    fetcher.canned.release_notes_url = "https://example/tag/v0.81.0";

    auto resolved = uc::resolve_latest_with_persist(
        fetcher, {}, "owner/repo", /*now=*/6'000, /*interval_hours=*/24);

    REQUIRE(resolved.ok);
    REQUIRE(resolved.refreshed);
    REQUIRE(resolved.latest_version == "0.81.0");
    REQUIRE(resolved.release_notes_url == "https://example/tag/v0.81.0");
    REQUIRE(fetcher.call_count == 1);
}

// ── Banner-suppression bookkeeping ──────────────────────────────────────────

TEST_CASE("banner_shown_for_version gates banner reprint",
          "[cli][update-check][issue-547]") {
    // This is a pure-state-machine test. The CLI main loop logic is:
    //   if (latest > installed && banner_shown_for_version != latest) banner();
    // We re-derive that here to pin the semantics: freshly installed
    // user sees the banner once; after cmd_upgrade bumps
    // banner_shown_for_version, the next invocation stays silent.
    uc::CacheEntry cache;
    cache.latest_version = "0.28.0";
    cache.banner_shown_for_version = "";
    auto should_show = [&](const std::string& installed) {
        return uc::is_newer(installed, cache.latest_version) &&
               cache.banner_shown_for_version != cache.latest_version;
    };
    REQUIRE(should_show("0.27.0"));

    // Simulate marking the banner as shown.
    cache.banner_shown_for_version = cache.latest_version;
    REQUIRE_FALSE(should_show("0.27.0"));

    // Simulate a newer release arriving post-refresh.
    cache.latest_version = "0.29.0";
    REQUIRE(should_show("0.27.0"));
}

TEST_CASE("release feed validates the entire tag before caching", "[cli][update-check]") {
    CHECK(uc::parse_release_response(R"({"tag_name":"V1.312.0"})").latest_version == "1.312.0");
    CHECK_FALSE(uc::parse_release_response(R"({"tag_name":"vv1.312.0"})").ok);
    for (std::string tag : {"V1.312.0", "vv1.312.0", "v1.310.0"}) {
        const auto url = "https://x/releases/tag/" + tag;
        const auto body = R"({"tag_name":"v1.312.0","html_url":")" + url + "\"}";
        const auto link = uc::parse_release_response(body).release_notes_url;
        CHECK(link == (tag == "V1.312.0" ? url : ""));
    }
}
