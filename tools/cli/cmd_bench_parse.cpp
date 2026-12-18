#include "cmd_bench.hpp"
#include <charconv>
#include <cmath>
#include <locale>
#include <set>
#include <sstream>

namespace pulp::cli {
namespace {
std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> result;
    std::istringstream input(s);
    std::string part;
    while (std::getline(input, part, ','))
        result.push_back(part);
    if (s.empty() || s.back() == ',')
        result.emplace_back();
    return result;
}
bool positive_int(const std::string& s, int& out) {
    auto [end, err] = std::from_chars(s.data(), s.data() + s.size(), out);
    return err == std::errc{} && end == s.data() + s.size() && out > 0;
}
} // namespace
std::optional<BenchOptions> parse_bench_args(const std::vector<std::string>& args,
                                             std::string& error) {
    error.clear();
    BenchOptions o;
    if (args.empty() || args[0] == "--help" || args[0] == "-h") {
        o.help = true;
        return o;
    }
    o.command = args[0];
    if (o.command != "ab" && o.command != "fairness" && o.command != "report" &&
        o.command != "env" && o.command != "controls") {
        error = "unknown bench command: " + o.command;
        return {};
    }
    std::set<std::string> seen;
    std::vector<int> rates{44100, 48000, 96000}, blocks{64, 128, 512};
    bool report_dir = false;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const auto& flag = args[i];
        if (flag == "--help" || flag == "-h") {
            o.help = true;
            return o;
        }
        if (o.command == "report" && !flag.starts_with("-")) {
            if (report_dir) {
                error = "report takes one directory";
                return {};
            }
            o.output = flag;
            report_dir = true;
            continue;
        }
        if (!seen.insert(flag).second) {
            error = "duplicate option: " + flag;
            return {};
        }
        if (flag == "--json") {
            o.json = true;
            continue;
        }
        if (o.command == "report" || o.command == "env") {
            error = "unexpected option: " + flag;
            return {};
        }
        if (flag == "--allow-onscreen") {
            o.plan.allow_onscreen = true;
            continue;
        }
        if (flag == "--bit-identical") {
            o.plan.bit_identical = true;
            continue;
        }
        if (flag == "--deep") {
            o.plan.deep = true;
            continue;
        }
        if (i + 1 == args.size() || args[i + 1].starts_with("--")) {
            error = "missing value for " + flag;
            return {};
        }
        const auto& value = args[++i];
        if (flag == "--a")
            o.plan.a = value;
        else if (flag == "--b")
            o.plan.b = value;
        else if (flag == "--label-a")
            o.plan.label_a = value;
        else if (flag == "--label-b")
            o.plan.label_b = value;
        else if (flag == "--format")
            o.plan.format = value;
        else if (flag == "--out")
            o.output = value;
        else if (flag == "--resume")
            o.resume = value;
        else if (flag == "--suite")
            o.plan.suites = split(value);
        else if (flag == "--stimulus")
            o.plan.stimulus = value;
        else if (flag == "--state-a")
            o.plan.state_a = value;
        else if (flag == "--state-b")
            o.plan.state_b = value;
        else if (flag == "--content-manifest")
            o.plan.content_manifest = value;
        else if (flag == "--gate-profile")
            o.gate_profile = value;
        else if (flag == "--gate-cmd")
            o.plan.gate_command = value;
        else if (flag == "--margin") {
            std::istringstream input(value);
            input.imbue(std::locale::classic());
            if (!(input >> o.plan.margin) || !input.eof() || !std::isfinite(o.plan.margin)) {
                error = "invalid margin";
                return {};
            }
        } else if (flag == "--pairs" || flag == "--chunk-minutes" || flag == "--max-attempts" ||
                   flag == "--worker-timeout-ms") {
            int n;
            if (!positive_int(value, n)) {
                error = "invalid positive integer for " + flag;
                return {};
            }
            if (flag == "--pairs")
                o.plan.pairs = n;
            else if (flag == "--chunk-minutes")
                o.plan.chunk_minutes = n;
            else if (flag == "--max-attempts")
                o.plan.max_attempts = n;
            else
                o.plan.worker_timeout_ms = n;
        } else if (flag == "--rates" || flag == "--blocks") {
            auto& list = flag == "--rates" ? rates : blocks;
            list.clear();
            for (const auto& part : split(value)) {
                int n;
                if (!positive_int(part, n)) {
                    error = "invalid list for " + flag;
                    return {};
                }
                list.push_back(n);
            }
        } else {
            error = "unknown option: " + flag;
            return {};
        }
    }
    if (o.command == "report") {
        if (!report_dir) {
            error = "report requires a directory";
            return {};
        }
        return o;
    }
    if (o.command == "env")
        return o;
    if (!o.resume.empty()) {
        for (const auto& f : seen)
            if (f != "--json" && f != "--resume") {
                error = "resume uses the immutable saved plan; only --json may accompany --resume";
                return {};
            }
        o.output = o.resume;
        return o;
    }
    o.plan.controls_only = o.command == "controls";
    o.plan.fairness_only = o.command == "fairness";
    if (o.plan.controls_only) {
        if (o.plan.a.empty()) {
            error = "controls require --a <fixture bundle>; no fixture worker is installed";
            return {};
        }
        if (o.plan.b.empty())
            o.plan.b = o.plan.a;
    }
    o.plan.configs.clear();
    if (rates.size() > 128 || blocks.size() > 128 || rates.size() * blocks.size() > 128) {
        error = "too many configurations";
        return {};
    }
    for (int rate : rates)
        for (int block : blocks)
            o.plan.configs.push_back({rate, block});
    if (auto failure = bench::validate_plan(o.plan)) {
        error = *failure;
        return {};
    }
    return o;
}
} // namespace pulp::cli
