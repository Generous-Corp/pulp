#pragma once
#include <pulp/bench/bench.hpp>
#include <optional>
#include <string>
#include <vector>

namespace pulp::cli {
struct BenchOptions {
    bench::Plan plan;
    std::string command, output = "bench-ab", resume, gate_profile;
    bool json = false, help = false;
};
std::optional<BenchOptions> parse_bench_args(const std::vector<std::string>&, std::string& error);
}
int cmd_bench(const std::vector<std::string>& args);
