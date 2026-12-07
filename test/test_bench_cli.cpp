#include "tools/cli/cmd_bench.hpp"
#include <catch2/catch_test_macros.hpp>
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
    REQUIRE(environment.exit_code == 3);
    REQUIRE(environment.stdout_output.find("unavailable") != std::string::npos);
}
#endif
