#pragma once
#include <algorithm>
#include <pulp/bench/bench.hpp>

namespace bench_fixture {
inline pulp::bench::Plan plan() {
    pulp::bench::Plan p;
    p.a = "fixture-a.clap";
    p.b = "fixture-b.clap";
    p.label_a = "Fixture A";
    p.label_b = "Fixture B";
    p.suites = {"cpu"};
    p.configs = {{48000, 128}};
    return p;
}
inline pulp::bench::GateReading quiet() {
    return {0.2, 100.0, 10'000'000'000.0, true, false, true};
}
inline pulp::bench::WorkerResult worker(const pulp::bench::Plan& p, const pulp::bench::Request& r,
                                        bool plant = true) {
    pulp::bench::WorkerResult w;
    w.exit_code = 0;
    w.reason.clear();
    w.output_hash = "identical-output";
    w.state_hash = "default-state";
    w.rms = .1;
    w.reported_latency = 0;
    w.equivalent = true;
    w.fairness_json =
        R"({"bus_layout":"stereo","channel_layout":"stereo","plugin_type":"effect","sample_rate":48000,"block_size":128,"latency":0,"tail":0,"parameter_count":1,"state":"default-state","content":{},"signing":"unsigned","hardened_runtime":false})";
    for (const auto& metric : pulp::bench::metric_catalog(p.suites)) {
        double value = 100.0 + r.pair;
        if (r.side == 'B' && (r.control == "comparison" || (r.control == "cpu" && plant)))
            value *= metric.lower_is_better ? 1.1 : 1 / 1.1;
        w.samples.push_back({metric.id, value, 10'000, "", 0, 0});
    }
    return w;
}
struct Harness {
    pulp::bench::Batch batch{plan(), {}};
    std::string journal;
    int acquires = 0, releases = 0, runs = 0;
    std::int64_t time = 0;
    pulp::bench::Hooks hooks() {
        return {[this] {
                    ++acquires;
                    return true;
                },
                [this] {
                    ++releases;
                    return true;
                },
                [] { return quiet(); },
                [this](const auto& p, const auto& r) {
                    ++runs;
                    return worker(p, r);
                },
                [this] { return time; },
                [this](const auto& line) {
                    journal += line;
                    return true;
                }};
    }
};
} // namespace bench_fixture
