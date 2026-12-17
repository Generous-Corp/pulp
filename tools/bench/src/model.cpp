#include <pulp/bench/bench.hpp>

#include <algorithm>
#include <cmath>
#include <set>

namespace pulp::bench {
std::vector<std::string> gate_failures(const GateProfile& p, const GateReading& r) {
    std::vector<std::string> failures;
    if (!std::isfinite(p.max_load) || p.max_load < 0 || !std::isfinite(p.min_idle_seconds) ||
        p.min_idle_seconds < 0 || !std::isfinite(p.min_free_bytes) || p.min_free_bytes < 0)
        return {"invalid gate profile"};
    const auto number = [](auto v) { return v && std::isfinite(*v) && *v >= 0; };
    if (!number(r.load) || *r.load > p.max_load)
        failures.emplace_back("load");
    if (p.min_idle_seconds > 0 &&
        (!number(r.idle_seconds) || *r.idle_seconds < p.min_idle_seconds))
        failures.emplace_back("input-idle");
    if (p.min_free_bytes > 0 &&
        (!number(r.free_bytes) || *r.free_bytes < p.min_free_bytes))
        failures.emplace_back("free-disk");
    if (p.require_ac && r.ac != true)
        failures.emplace_back("AC power");
    if (p.require_low_power_off && r.low_power != false)
        failures.emplace_back("Low Power Mode");
    if (p.require_nominal_thermal && r.thermal_nominal != true)
        failures.emplace_back("thermal");
    return failures;
}

std::vector<Metric> metric_catalog(const std::vector<std::string>& suites) {
    const std::vector<Metric> all{
        {"cpu.call_median", "cpu", "ns"},
        {"cpu.call_p99", "cpu", "ns", false, true},
        {"cpu.instructions", "cpu", "instructions/block"},
        {"cpu.cycles", "cpu", "cycles/block"},
        {"cpu.process", "cpu", "CPU-s/audio-s"},
        {"cpu.rtf", "cpu", "audio-s/wall-s", false, false, false},
        {"deadline.miss", "deadline", "runs", true},
        {"deadline.dropout", "deadline", "runs", true},
        {"deadline.call", "deadline", "ns"},
        {"startup.warm.load", "startup", "ms"},
        {"startup.warm.instantiate", "startup", "ms"},
        {"startup.warm.first_output", "startup", "ms"},
        {"startup.fresh.load", "startup", "ms"},
        {"startup.fresh.instantiate", "startup", "ms"},
        {"startup.fresh.first_output", "startup", "ms"},
        {"editor.first_frame", "editor", "ms"},
        {"editor.cpu", "editor", "CPU-s"},
        {"memory.peak", "memory", "bytes"},
        {"memory.settled", "memory", "bytes"},
        {"memory.settle_time", "memory", "ms"},
        {"memory.released", "memory", "bytes"},
        {"idle.closed.cpu", "idle", "CPU-s/s"},
        {"idle.closed.wakeups", "idle", "wakeups/s"},
        {"idle.visible.cpu", "idle", "CPU-s/s"},
        {"idle.visible.wakeups", "idle", "wakeups/s"},
        {"state.save", "state", "ms"},
        {"state.restore", "state", "ms"},
        {"state.size", "state", "bytes"},
        {"state.preset", "state", "ms"},
        {"state.roundtrip_failure", "state", "runs", true},
        {"scan.load", "scan", "ms"},
        {"latency.reported", "latency", "samples"},
        {"latency.measured", "latency", "samples"},
        {"instances.1.cpu", "instances", "CPU-s/instance/audio-s"},
        {"instances.4.cpu", "instances", "CPU-s/instance/audio-s"},
        {"instances.8.cpu", "instances", "CPU-s/instance/audio-s"},
        {"instances.16.cpu", "instances", "CPU-s/instance/audio-s"},
        {"instances.4.memory", "instances", "bytes/added-instance"},
        {"instances.8.memory", "instances", "bytes/added-instance"},
        {"instances.16.memory", "instances", "bytes/added-instance"},
    };
    std::vector<Metric> selected;
    for (const auto& m : all)
        if (std::find(suites.begin(), suites.end(), m.suite) != suites.end())
            selected.push_back(m);
    return selected;
}

std::optional<std::string> validate_plan(const Plan& p) {
    if (p.a.empty() || p.b.empty())
        return "both --a and --b are required";
    if (p.format != "" && p.format != "au" && p.format != "vst3" && p.format != "clap")
        return "unsupported format";
    if (p.pairs < 30 || p.pairs > 10'000)
        return "pairs must be between 30 and 10000";
    if (!std::isfinite(p.margin) || p.margin <= 0 || p.margin >= 1)
        return "margin must be finite and between 0 and 1";
    if (!std::isfinite(p.null_dbfs) || p.null_dbfs >= 0)
        return "null threshold must be finite and negative";
    if (p.max_attempts < 1 || p.max_attempts > 100 || p.chunk_minutes < 1 || p.chunk_minutes > 120)
        return "invalid retry or chunk limit (maximum chunk is 120 minutes)";
    if (p.worker_timeout_ms < 1 || p.worker_timeout_ms > (p.chunk_minutes * 60'000 - 10'000) / 2)
        return "two worker timeouts must fit inside a chunk";
    if (p.configs.empty() || p.configs.size() > 128)
        return "configuration count must be 1..128";
    std::set<std::pair<int, int>> configs;
    for (auto c : p.configs) {
        if (c.rate < 8000 || c.rate > 768000 || c.block < 1 || c.block > 65536 ||
            !configs.emplace(c.rate, c.block).second)
            return "invalid or duplicate rate/block configuration";
    }
    std::set<std::string> suites;
    for (const auto& s : p.suites)
        if (metric_catalog({s}).empty() || !suites.insert(s).second)
            return "unknown or duplicate suite";
    if (suites.empty())
        return "at least one suite is required";
    if (!std::isfinite(p.gate.max_load) || p.gate.max_load < 0 ||
        !std::isfinite(p.gate.min_idle_seconds) || p.gate.min_idle_seconds < 0 ||
        !std::isfinite(p.gate.min_free_bytes) || p.gate.min_free_bytes < 0)
        return "invalid gate profile";
    return std::nullopt;
}

std::optional<MemorySummary> summarize_memory(std::span<const MemoryPoint> points) {
    if (points.size() < 202 || points.size() > 1'000'000 || !points.front().editor_open)
        return {};
    std::size_t close = points.size();
    MemorySummary result;
    for (std::size_t i = 0; i < points.size(); ++i) {
        const auto& point = points[i];
        if (!std::isfinite(point.time_ms) || point.time_ms < 0 ||
            !std::isfinite(point.footprint_bytes) || point.footprint_bytes < 0)
            return {};
        if (i > 0 && (point.time_ms - points[i - 1].time_ms < 50 ||
                      point.time_ms - points[i - 1].time_ms > 150))
            return {};
        if (!point.editor_open && close == points.size())
            close = i;
        if (point.editor_open && close != points.size())
            return {};
        result.peak = std::max(result.peak, point.footprint_bytes);
    }
    if (close == 0 || close == points.size() ||
        points[close - 1].time_ms - points.front().time_ms < 10'000 ||
        points.back().time_ms - points[close].time_ms < 10'000)
        return {};
    const auto settled = [&](std::size_t first, std::size_t last) {
        std::vector<double> values;
        for (std::size_t i = first; i <= last; ++i)
            if (points[i].time_ms >= points[last].time_ms - 2000)
                values.push_back(points[i].footprint_bytes);
        std::sort(values.begin(), values.end());
        const auto n = values.size();
        return n % 2 ? values[n / 2] : values[n / 2 - 1] / 2 + values[n / 2] / 2;
    };
    result.settled = settled(0, close - 1);
    result.released = settled(close, points.size() - 1);
    bool found = false;
    for (std::size_t i = 0; i < close; ++i)
        if (std::abs(points[i].footprint_bytes - result.settled) <= .05 * result.settled) {
            result.settle_time_ms = points[i].time_ms - points.front().time_ms;
            found = true;
            break;
        }
    if (!found)
        return {};
    return result;
}

std::vector<Request> pair_schedule(int config, int pair, const std::string& control) {
    return {{config, pair, pair % 2 == 0 ? 'A' : 'B', control, 0},
            {config, pair, pair % 2 == 0 ? 'B' : 'A', control, 0}};
}
std::vector<std::string> required_controls(const Plan& p) {
    std::vector<std::string> result{"aa"};
    const auto has = [&](const char* s) {
        return std::find(p.suites.begin(), p.suites.end(), s) != p.suites.end();
    };
    if (has("cpu"))
        result.emplace_back("cpu");
    if (has("memory"))
        result.emplace_back("memory");
    if (has("deadline"))
        result.emplace_back("stall");
    if (has("startup"))
        result.emplace_back("startup-delay");
    if (has("editor") && p.allow_onscreen) {
        result.emplace_back("editor-delay");
        result.emplace_back("occluded");
    }
    return result;
}
} // namespace pulp::bench
