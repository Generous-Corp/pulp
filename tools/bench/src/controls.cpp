#include "analysis_detail.hpp"
#include <pulp/bench/bench.hpp>

#include <algorithm>
#include <sstream>

namespace pulp::bench {
std::vector<ControlResult> evaluate_controls(const Plan& p, const Chunk& chunk) {
    std::vector<ControlResult> results;
    if (p.fairness_only)
        return results;
    const auto metrics = metric_catalog(p.suites);
    const int config = chunk.first_pair / p.pairs;
    {
        for (const auto& control : required_controls(p)) {
            for (const auto& metric : metrics) {
                if (metric.tail)
                    continue;
                const bool target =
                    control == "aa" || (control == "cpu" && metric.id == "cpu.call_median") ||
                    (control == "memory" &&
                     (metric.id == "memory.peak" || metric.id == "memory.settled")) ||
                    (control == "stall" && metric.id == "deadline.miss") ||
                    (control == "startup-delay" && metric.id.ends_with(".instantiate")) ||
                    (control == "editor-delay" && metric.id == "editor.first_frame") ||
                    (control == "occluded" && metric.id == "editor.cpu");
                if (!target)
                    continue;
                ControlResult out{chunk.id, config, control, metric.id, "blind", "", ""};
                out.expected = control == "aa"       ? "CI inside margin; events exact p >= 0.05"
                               : control == "cpu"    ? "worse at 2 x margin plant"
                               : control == "memory" ? "delta CI inside 45000000..55000000 bytes"
                               : control == "stall"
                                   ? "all B runs miss, misses >= plants; A <= A/A baseline"
                               : control == "occluded" ? "nonzero cost delta and B occluded"
                                                       : "20 ms inside positive delta CI";
                if (detail::onscreen_metric(metric) && !p.allow_onscreen) {
                    out.status = "unavailable";
                    out.observed = "requires --allow-onscreen";
                    results.push_back(out);
                    continue;
                }
                auto data = detail::collect(chunk, config, control, metric.id);
                if (data.unavailable && !data.missing) {
                    out.status = "unavailable";
                    out.observed = "worker instrument unavailable";
                } else if (data.missing ||
                           data.values.size() != static_cast<std::size_t>(p.pairs)) {
                    out.observed = "missing control pairs";
                } else if (control == "aa" && metric.event) {
                    auto estimate = exact_events(data.values);
                    if (estimate) {
                        out.observed = "exact p=" + std::to_string(estimate->p);
                        if (estimate->p >= .05)
                            out.status = "pass";
                    }
                } else if (control == "aa" || control == "cpu") {
                    auto estimate = paired_bootstrap(data.values, p.seed, metric.lower_is_better);
                    if (estimate) {
                        out.observed = "ratio CI=" + std::to_string(estimate->ci.lower) + ".." +
                                       std::to_string(estimate->ci.upper);
                        const bool pass =
                            control == "aa" ? estimate->ci.lower >= 1 - p.margin &&
                                                  estimate->ci.upper <= 1 + p.margin
                                            : verdict(*estimate, estimate->p, p.margin) == "worse";
                        if (pass)
                            out.status = "pass";
                    }
                } else if (control == "stall") {
                    const auto baseline = detail::collect(chunk, config, "aa", metric.id);
                    bool pass = !baseline.missing && !baseline.unavailable &&
                                baseline.rows.size() == data.rows.size();
                    for (std::size_t i = 0; i < data.rows.size() && pass; ++i) {
                        auto a = detail::sample(*data.rows[i].first, metric.id);
                        auto b = detail::sample(*data.rows[i].second, metric.id);
                        auto base = detail::sample(*baseline.rows[i].first, metric.id);
                        pass = *b->value == 1 && b->planted_stalls > 0 &&
                               b->misses >= b->planted_stalls && a->misses <= base->misses;
                    }
                    out.observed =
                        pass ? "every planted stall detected" : "stall count or baseline mismatch";
                    if (pass)
                        out.status = "pass";
                } else {
                    auto ci = delta_bootstrap(data.values, p.seed);
                    if (ci) {
                        out.observed = "delta CI=" + std::to_string(ci->lower) + ".." +
                                       std::to_string(ci->upper);
                        bool pass = control == "memory"
                                        ? ci->lower >= 45'000'000 && ci->upper <= 55'000'000
                                    : control == "occluded"
                                        ? ci->upper < 0 || ci->lower > 0
                                        : ci->lower > 0 && ci->lower <= 20 && ci->upper >= 20;
                        if (control == "occluded")
                            for (auto [a, b] : data.rows)
                                pass = pass && a->worker.visible_throughout &&
                                       !b->worker.visible_throughout;
                        if (pass)
                            out.status = "pass";
                    }
                }
                results.push_back(std::move(out));
            }
        }
    }
    return results;
}
} // namespace pulp::bench
