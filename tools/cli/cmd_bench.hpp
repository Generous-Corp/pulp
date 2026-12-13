#pragma once
#include <optional>
#include <pulp/bench/bench.hpp>
#include <string>
#include <vector>

namespace pulp::cli {
struct BenchOptions {
    bench::Plan plan;
    std::string command, output = "bench-ab", resume, gate_profile;
    bool json = false, help = false;
};
std::optional<BenchOptions> parse_bench_args(const std::vector<std::string>&, std::string& error);
} // namespace pulp::cli
int cmd_bench(const std::vector<std::string>& args);
