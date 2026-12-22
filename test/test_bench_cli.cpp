#include "tools/cli/cmd_bench.hpp"
#include "tools/cli/cmd_bench_hash.hpp"
#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <fstream>
#include <pulp/platform/child_process.hpp>

TEST_CASE("Bench command parser preserves a bounded immutable resume", "[bench-cli]") {
    std::string error;
    auto options = pulp::cli::parse_bench_args(
        {"ab", "--a", "A.clap", "--b", "B.clap", "--rates", "48000", "--blocks", "128"}, error);
    INFO(error);
    REQUIRE(options);
    REQUIRE(options->plan.configs.size() == 1);
    REQUIRE(options->plan.pairs == 30);
    REQUIRE_FALSE(
        pulp::cli::parse_bench_args({"ab", "--a", "A", "--b", "B", "--margin", "nan"}, error));
    REQUIRE_FALSE(
        pulp::cli::parse_bench_args({"ab", "--a", "A", "--b", "B", "--pairs", "30x"}, error));
    REQUIRE_FALSE(
        pulp::cli::parse_bench_args({"ab", "--resume", "somewhere", "--pairs", "40"}, error));
    REQUIRE_FALSE(pulp::cli::parse_bench_args({"report"}, error));
    REQUIRE_FALSE(pulp::cli::parse_bench_args({"env", "--a", "bundle"}, error));
    REQUIRE(pulp::cli::parse_bench_args({"report", "a path with spaces", "--json"}, error));
}
#ifdef PULP_BENCH_CLI
TEST_CASE("Bench shell command preserves help and failure exits", "[bench-cli]") {
    auto help = pulp::platform::exec(PULP_BENCH_CLI, {"bench", "--help"});
    REQUIRE(help.exit_code == 0);
    REQUIRE(help.stdout_output.find("ab|fairness|report|env|controls") != std::string::npos);
    auto bad = pulp::platform::exec(PULP_BENCH_CLI, {"bench", "ab"});
    REQUIRE(bad.exit_code == 2);
    REQUIRE(bad.stderr_output.find("both --a and --b are required") != std::string::npos);
    auto environment = pulp::platform::exec(PULP_BENCH_CLI, {"bench", "env", "--json"});
    REQUIRE(
        (environment.exit_code == 0 || environment.exit_code == 1 || environment.exit_code == 3));
    REQUIRE(environment.stdout_output.find("\"gate_passed\"") != std::string::npos);
    REQUIRE(environment.stdout_output.find("\"gate_failures\"") != std::string::npos);
}
#endif

TEST_CASE("Bench bundle identity covers bytes behind a directory symlink", "[bench-cli]") {
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() / "pulp-bench-hash-symlink";
    fs::remove_all(root);
    fs::create_directories(root / "real");
    fs::create_directories(root / "bundle" / "Versions" / "A");
    const auto write = [](const fs::path& p, const char* text) { std::ofstream(p) << text; };
    write(root / "bundle" / "Versions" / "A" / "bin", "one");
    fs::create_directory_symlink("A", root / "bundle" / "Versions" / "Current");
    const auto before = pulp::cli::bench_hash_path(root / "bundle");
    REQUIRE(before);
    write(root / "bundle" / "Versions" / "A" / "bin", "two");
    const auto after = pulp::cli::bench_hash_path(root / "bundle");
    REQUIRE(after);
    CHECK(*before != *after);
    // A link back to an ancestor or out of the bundle is refused.
    fs::create_directory_symlink("..", root / "bundle" / "Versions" / "Loop");
    CHECK_FALSE(pulp::cli::bench_hash_path(root / "bundle"));
    fs::remove(root / "bundle" / "Versions" / "Loop");
    fs::create_directory_symlink(root / "real", root / "bundle" / "Outside");
    CHECK_FALSE(pulp::cli::bench_hash_path(root / "bundle"));
    fs::remove_all(root);
}
