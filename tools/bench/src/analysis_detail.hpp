#pragma once
#include <algorithm>
#include <map>
#include <pulp/bench/bench.hpp>

namespace pulp::bench::detail {
inline const Sample* sample(const Row& r, const std::string& id) {
    const auto it = std::find_if(r.worker.samples.begin(), r.worker.samples.end(),
                                 [&](const auto& s) { return s.metric == id; });
    return it == r.worker.samples.end() ? nullptr : &*it;
}
inline bool onscreen_metric(const Metric& m) {
    return m.suite == "editor" || m.suite == "memory" || m.id.starts_with("idle.visible");
}
struct Pairs {
    std::vector<Pair> values;
    std::vector<std::pair<const Row*, const Row*>> rows;
    bool missing = false;
    bool unavailable = false;
    std::uint64_t min_calls = UINT64_MAX;
};
inline Pairs collect(const Chunk& chunk, int config, const std::string& control,
                     const std::string& metric) {
    std::map<int, std::pair<const Row*, const Row*>> pairs;
    for (const auto& r : chunk.rows) {
        if (!r.accepted || r.request.config != config || r.request.control != control)
            continue;
        auto& pair = pairs[r.request.pair];
        (r.request.side == 'A' ? pair.first : pair.second) = &r;
    }
    Pairs result;
    for (auto [id, pair] : pairs) {
        (void)id;
        if (!pair.first || !pair.second) {
            result.missing = true;
            continue;
        }
        auto a = sample(*pair.first, metric), b = sample(*pair.second, metric);
        if (!a || !b) {
            result.missing = true;
            continue;
        }
        const bool memory = metric.starts_with("memory.");
        // Memory summaries are derived by the coordinator from the raw series,
        // so the worker's scalar sample is legitimately null for them.
        if (!memory && (!a->value || !b->value)) {
            result.unavailable = true;
            continue;
        }
        double av = memory ? 0.0 : *a->value, bv = memory ? 0.0 : *b->value;
        if (memory) {
            std::string error;
            auto ap = parse_memory_series(pair.first->worker.memory_json, error);
            auto bp = parse_memory_series(pair.second->worker.memory_json, error);
            auto am = ap ? summarize_memory(*ap) : std::nullopt;
            auto bm = bp ? summarize_memory(*bp) : std::nullopt;
            if (!am || !bm) {
                if (!a->value || !b->value)
                    result.unavailable = true;
                else
                    result.missing = true;
                continue;
            }
            const auto value = [&](const MemorySummary& m) {
                if (metric == "memory.peak")
                    return m.peak;
                if (metric == "memory.settled")
                    return m.settled;
                if (metric == "memory.settle_time")
                    return m.settle_time_ms;
                return m.released;
            };
            av = value(*am);
            bv = value(*bm);
        }
        result.values.push_back({av, bv});
        result.rows.push_back(pair);
        result.min_calls = std::min({result.min_calls, a->calls, b->calls});
    }
    if (pairs.empty())
        result.missing = true;
    return result;
}
} // namespace pulp::bench::detail
