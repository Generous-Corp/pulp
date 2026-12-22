#include "json_detail.hpp"
#include <pulp/bench/bench.hpp>

#include <algorithm>
#include <set>
#include <sstream>
#include <utility>

namespace pulp::bench {
namespace {
using namespace json_detail;
Value gate_value(const GateReading& g) {
    auto v = object();
    v.setMember("load", nullable(g.load));
    v.setMember("idle_seconds", nullable(g.idle_seconds));
    v.setMember("free_bytes", nullable(g.free_bytes));
    v.setMember("ac", nullable(g.ac));
    v.setMember("low_power", nullable(g.low_power));
    v.setMember("thermal_nominal", nullable(g.thermal_nominal));
    return v;
}
GateReading read_gate(const View& v) {
    return {maybe_number(member(v, "load")),       maybe_number(member(v, "idle_seconds")),
            maybe_number(member(v, "free_bytes")), maybe_bool(member(v, "ac")),
            maybe_bool(member(v, "low_power")),    maybe_bool(member(v, "thermal_nominal"))};
}
Value profile_value(const GateProfile& p) {
    auto v = object();
    v.setMember("max_load", p.max_load);
    v.setMember("min_idle_seconds", p.min_idle_seconds);
    v.setMember("min_free_bytes", p.min_free_bytes);
    v.setMember("require_ac", p.require_ac);
    v.setMember("require_low_power_off", p.require_low_power_off);
    v.setMember("require_nominal_thermal", p.require_nominal_thermal);
    return v;
}
GateProfile read_profile(const View& v) {
    GateProfile p{number(member(v, "max_load")),
                  number(member(v, "min_idle_seconds")),
                  number(member(v, "min_free_bytes")),
                  boolean(member(v, "require_ac")),
                  boolean(member(v, "require_low_power_off")),
                  boolean(member(v, "require_nominal_thermal"))};
    if (p.max_load < 0 || p.min_idle_seconds < 0 || p.min_free_bytes < 0)
        throw std::invalid_argument("negative gate threshold");
    return p;
}
Value request_value(const Request& r) {
    auto v = object();
    v.setMember("config", r.config);
    v.setMember("pair", r.pair);
    v.setMember("side", std::string(1, r.side));
    v.setMember("control", r.control);
    v.setMember("timeout_ms", r.timeout_ms);
    return v;
}
Request read_request(const View& v) {
    auto side = text(member(v, "side"));
    if (side != "A" && side != "B")
        throw std::invalid_argument("invalid side");
    return {small_int(member(v, "config")), small_int(member(v, "pair")), side[0],
            text(member(v, "control")), small_int(member(v, "timeout_ms"))};
}
Value worker_value(const WorkerResult& w) {
    auto v = object();
    v.setMember("schema", std::string("pulp.bench.worker.v1"));
    v.setMember("analysis_version", std::string(kAnalysisVersion));
    v.setMember("exit_code", w.exit_code);
    v.setMember("reason", w.reason);
    auto samples = array();
    for (const auto& s : w.samples) {
        auto x = object();
        x.setMember("metric", s.metric);
        x.setMember("value", nullable(s.value));
        x.setMember("calls", static_cast<std::int64_t>(s.calls));
        x.setMember("unavailable_reason", s.unavailable_reason);
        x.setMember("misses", static_cast<std::int64_t>(s.misses));
        x.setMember("planted_stalls", static_cast<std::int64_t>(s.planted_stalls));
        samples.addArrayElement(x);
    }
    v.setMember("samples", samples);
    v.setMember("environment", embedded(w.environment_json));
    v.setMember("fairness", embedded(w.fairness_json));
    v.setMember("memory_series", embedded(w.memory_json, true));
    v.setMember("output_hash", w.output_hash);
    v.setMember("state_hash", w.state_hash);
    v.setMember("content_hashes", embedded(w.content_hashes_json));
    v.setMember("rms", nullable(w.rms));
    v.setMember("null_residual_dbfs", nullable(w.null_residual_dbfs));
    v.setMember("reported_latency", nullable(w.reported_latency));
    v.setMember("equivalent", nullable(w.equivalent));
    v.setMember("visible_throughout", w.visible_throughout);
    v.setMember("input_idle_throughout", w.input_idle_throughout);
    return v;
}
WorkerResult read_worker(const View& v) {
    if (text(member(v, "schema")) != "pulp.bench.worker.v1" ||
        text(member(v, "analysis_version")) != kAnalysisVersion)
        throw std::invalid_argument("worker version mismatch");
    WorkerResult w;
    w.exit_code = small_int(member(v, "exit_code"));
    w.reason = text(member(v, "reason"));
    if (w.exit_code > 3)
        throw std::invalid_argument("invalid worker exit code");
    const auto samples = member(v, "samples");
    require_array(samples, 256);
    std::set<std::string> seen;
    for (const auto x : samples) {
        Sample s;
        s.metric = text(member(x, "metric"));
        s.value = maybe_number(member(x, "value"));
        if (!seen.insert(s.metric).second || (s.value && *s.value < 0))
            throw std::invalid_argument("invalid metric");
        const auto count = [&](const char* key) {
            auto n = integer(member(x, key));
            if (n < 0)
                throw std::invalid_argument("negative count");
            return static_cast<std::uint64_t>(n);
        };
        s.calls = count("calls");
        s.misses = count("misses");
        s.planted_stalls = count("planted_stalls");
        s.unavailable_reason = text(member(x, "unavailable_reason"));
        if (!s.value && s.unavailable_reason.empty())
            throw std::invalid_argument("unavailable metric needs a reason");
        w.samples.push_back(std::move(s));
    }
    const auto document = [&](const char* key, bool arr = false) {
        auto value = member(v, key);
        if (arr ? !value.isArray() : !value.isObject())
            throw std::invalid_argument("wrong evidence type");
        return compact(value);
    };
    w.environment_json = document("environment");
    w.fairness_json = document("fairness");
    w.memory_json = document("memory_series", true);
    w.content_hashes_json = document("content_hashes");
    w.output_hash = text(member(v, "output_hash"));
    w.state_hash = text(member(v, "state_hash"));
    w.rms = maybe_number(member(v, "rms"));
    w.null_residual_dbfs = maybe_number(member(v, "null_residual_dbfs"));
    const auto latency = member(v, "reported_latency");
    if (!latency.isVoid())
        w.reported_latency = small_int(latency);
    w.equivalent = maybe_bool(member(v, "equivalent"));
    w.visible_throughout = boolean(member(v, "visible_throughout"));
    w.input_idle_throughout = boolean(member(v, "input_idle_throughout"));
    return w;
}
Value envelope(const char* kind, int chunk) {
    auto v = object();
    v.setMember("schema", std::string("pulp.bench.row.v1"));
    v.setMember("analysis_version", std::string(kAnalysisVersion));
    v.setMember("kind", std::string(kind));
    v.setMember("chunk", chunk);
    return v;
}
} // namespace

std::optional<std::vector<MemoryPoint>> parse_memory_series(const std::string& s,
                                                            std::string& error) {
    using namespace json_detail;
    try {
        error.clear();
        auto v = parse(s);
        require_array(v, 1'000'000);
        std::vector<MemoryPoint> points;
        for (auto point : v)
            points.push_back({number(member(point, "time_ms")),
                              number(member(point, "footprint_bytes")),
                              boolean(member(point, "editor_open"))});
        return points;
    } catch (const std::exception& e) {
        error = e.what();
        return {};
    }
}

std::string gate_json(const GateReading& g) {
    return json_detail::dump(gate_value(g));
}
std::optional<GateProfile> parse_gate_profile(const std::string& s, std::string& error) {
    try {
        error.clear();
        return read_profile(json_detail::parse(s));
    } catch (const std::exception& e) {
        error = e.what();
        return {};
    }
}
std::string plan_json(const Plan& p) {
    using namespace json_detail;
    auto v = object();
    v.setMember("schema", std::string("pulp.bench.plan.v1"));
    v.setMember("analysis_version", std::string(kAnalysisVersion));
    v.setMember("a", p.a);
    v.setMember("b", p.b);
    v.setMember("format", p.format);
    v.setMember("label_a", p.label_a);
    v.setMember("label_b", p.label_b);
    v.setMember("environment", embedded(p.environment_json));
    v.setMember("stimulus", p.stimulus);
    v.setMember("state_a", p.state_a);
    v.setMember("state_b", p.state_b);
    v.setMember("content_manifest", p.content_manifest);
    v.setMember("gate_command", p.gate_command);
    auto suites = array();
    for (const auto& s : p.suites)
        suites.addArrayElement(s);
    v.setMember("suites", suites);
    auto configs = array();
    for (auto c : p.configs) {
        auto x = object();
        x.setMember("rate", c.rate);
        x.setMember("block", c.block);
        configs.addArrayElement(x);
    }
    v.setMember("configs", configs);
    v.setMember("pairs", p.pairs);
    v.setMember("max_attempts", p.max_attempts);
    v.setMember("worker_timeout_ms", p.worker_timeout_ms);
    v.setMember("chunk_minutes", p.chunk_minutes);
    // Decimal string preserves all 64 seed bits through JSON consumers.
    v.setMember("seed", std::to_string(p.seed));
    v.setMember("margin", p.margin);
    v.setMember("null_dbfs", p.null_dbfs);
    v.setMember("bit_identical", p.bit_identical);
    v.setMember("allow_onscreen", p.allow_onscreen);
    v.setMember("deep", p.deep);
    v.setMember("controls_only", p.controls_only);
    v.setMember("fairness_only", p.fairness_only);
    v.setMember("gate", profile_value(p.gate));
    return dump(v);
}
std::optional<Plan> parse_plan(const std::string& s, std::string& error) {
    using namespace json_detail;
    try {
        error.clear();
        const auto v = parse(s);
        if (text(member(v, "schema")) != "pulp.bench.plan.v1" ||
            text(member(v, "analysis_version")) != kAnalysisVersion)
            throw std::invalid_argument("plan version mismatch");
        Plan p;
        p.a = text(member(v, "a"));
        p.b = text(member(v, "b"));
        p.format = text(member(v, "format"));
        p.label_a = text(member(v, "label_a"));
        p.label_b = text(member(v, "label_b"));
        p.environment_json = compact(embedded(compact(member(v, "environment"))));
        p.stimulus = text(member(v, "stimulus"));
        p.state_a = text(member(v, "state_a"));
        p.state_b = text(member(v, "state_b"));
        p.content_manifest = text(member(v, "content_manifest"));
        p.gate_command = text(member(v, "gate_command"));
        auto suites = member(v, "suites");
        require_array(suites, 10);
        p.suites.clear();
        for (auto item : suites)
            p.suites.push_back(text(item));
        auto configs = member(v, "configs");
        require_array(configs, 128);
        p.configs.clear();
        for (auto c : configs)
            p.configs.push_back({small_int(member(c, "rate")), small_int(member(c, "block"))});
        p.pairs = small_int(member(v, "pairs"));
        p.max_attempts = small_int(member(v, "max_attempts"));
        p.worker_timeout_ms = small_int(member(v, "worker_timeout_ms"));
        p.chunk_minutes = small_int(member(v, "chunk_minutes"));
        auto seed = text(member(v, "seed"));
        if (seed.empty() || seed.find_first_not_of("0123456789") != std::string::npos)
            throw std::invalid_argument("invalid seed");
        p.seed = std::stoull(seed);
        p.margin = number(member(v, "margin"));
        p.null_dbfs = number(member(v, "null_dbfs"));
        p.bit_identical = boolean(member(v, "bit_identical"));
        p.allow_onscreen = boolean(member(v, "allow_onscreen"));
        p.deep = boolean(member(v, "deep"));
        p.controls_only = boolean(member(v, "controls_only"));
        p.fairness_only = boolean(member(v, "fairness_only"));
        p.gate = read_profile(member(v, "gate"));
        if (auto failure = validate_plan(p))
            throw std::invalid_argument(*failure);
        return p;
    } catch (const std::exception& e) {
        error = e.what();
        return {};
    }
}
std::string request_json(const Plan& p, const Request& r) {
    using namespace json_detail;
    auto v = object();
    v.setMember("schema", std::string("pulp.bench.request.v1"));
    v.setMember("plan", parse(plan_json(p)));
    v.setMember("request", request_value(r));
    return dump(v);
}
std::optional<std::pair<Plan, Request>> parse_request(const std::string& input,
                                                      std::string& error) {
    using namespace json_detail;
    try {
        error.clear();
        auto root = parse(input);
        if (text(member(root, "schema")) != "pulp.bench.request.v1")
            throw std::invalid_argument("worker request version mismatch");
        auto plan = parse_plan(dump(member(root, "plan")), error);
        if (!plan)
            return {};
        auto request = read_request(member(root, "request"));
        if (request.config < 0 || request.config >= static_cast<int>(plan->configs.size()) ||
            request.pair < 0 || request.pair >= plan->pairs || request.timeout_ms < 1 ||
            request.timeout_ms > plan->worker_timeout_ms)
            throw std::invalid_argument("worker request out of range");
        const auto controls = required_controls(*plan);
        if (request.control != "comparison" &&
            std::find(controls.begin(), controls.end(), request.control) == controls.end())
            throw std::invalid_argument("unknown worker control");
        return std::pair{std::move(*plan), std::move(request)};
    } catch (const std::exception& e) {
        error = e.what();
        return {};
    }
}
std::string worker_json(const WorkerResult& w) {
    return json_detail::dump(worker_value(w));
}
std::optional<WorkerResult> parse_worker(const std::string& s, std::string& error) {
    try {
        error.clear();
        return read_worker(json_detail::parse(s));
    } catch (const std::exception& e) {
        error = e.what();
        return {};
    }
}
std::string chunk_begin_json(const Chunk& c) {
    auto v = envelope("begin", c.id);
    v.setMember("first_pair", c.first_pair);
    return json_detail::compact(v) + "\n";
}
std::string row_json(int chunk, const Row& r) {
    auto v = envelope("run", chunk);
    v.setMember("request", request_value(r.request));
    v.setMember("attempt", r.attempt);
    v.setMember("before", gate_value(r.before));
    v.setMember("after", gate_value(r.after));
    v.setMember("worker", worker_value(r.worker));
    v.setMember("accepted", r.accepted);
    return json_detail::compact(v) + "\n";
}
std::string chunk_end_json(const Chunk& c) {
    auto v = envelope("end", c.id);
    v.setMember("next_pair", c.next_pair);
    v.setMember("status", c.status);
    v.setMember("reason", c.reason);
    return json_detail::compact(v) + "\n";
}

std::optional<Batch> replay(const Plan& plan, const std::string& data, std::string& error) {
    using namespace json_detail;
    try {
        error.clear();
        if (auto failure = validate_plan(plan))
            throw std::invalid_argument(*failure);
        if (!data.empty() && data.back() != '\n')
            throw std::invalid_argument("torn journal line; preserve and repair before resume");
        Batch batch{plan, {}};
        std::istringstream stream(data);
        std::string line;
        int cursor = 0;
        bool open = false;
        std::set<std::string> accepted;
        std::vector<Request> expected;
        std::size_t position = 0;
        int attempt = 0;
        while (std::getline(stream, line)) {
            if (line.empty() || line.size() > 16 * 1024 * 1024)
                throw std::invalid_argument("invalid journal line");
            auto v = parse(line);
            if (text(member(v, "schema")) != "pulp.bench.row.v1" ||
                text(member(v, "analysis_version")) != kAnalysisVersion)
                throw std::invalid_argument("journal version mismatch");
            auto kind = text(member(v, "kind"));
            auto id = small_int(member(v, "chunk"));
            if (kind == "begin") {
                // A resume begins a new chunk after an interrupted one; the superseded chunk is
                // never sealed, so mark it interrupted explicitly (it contributes no samples).
                if (open && !batch.chunks.empty())
                    batch.chunks.back().status = "interrupted";
                if (id != static_cast<int>(batch.chunks.size()))
                    throw std::invalid_argument("chunk sequence mismatch");
                Chunk c;
                c.id = id;
                c.first_pair = small_int(member(v, "first_pair"));
                c.next_pair = c.first_pair;
                if (c.first_pair != cursor)
                    throw std::invalid_argument("resume cursor mismatch");
                if (cursor >= plan.pairs * static_cast<int>(plan.configs.size()))
                    throw std::invalid_argument("chunk begins beyond completed plan");
                batch.chunks.push_back(c);
                open = true;
                accepted.clear();
                expected.clear();
                position = 0;
                attempt = 0;
                const int config = cursor / plan.pairs;
                if (!plan.fairness_only)
                    for (const auto& control : required_controls(plan))
                        for (int pair = 0; pair < plan.pairs; ++pair) {
                            auto schedule = pair_schedule(config, pair, control);
                            expected.insert(expected.end(), schedule.begin(), schedule.end());
                        }
                if (!plan.controls_only)
                    for (int pair = cursor % plan.pairs; pair < plan.pairs; ++pair) {
                        auto schedule = pair_schedule(config, pair, "comparison");
                        expected.insert(expected.end(), schedule.begin(), schedule.end());
                    }
                continue;
            }
            if (!open || batch.chunks.back().id != id)
                throw std::invalid_argument("record outside open chunk");
            auto& chunk = batch.chunks.back();
            if (kind == "run") {
                Row r;
                r.request = read_request(member(v, "request"));
                r.attempt = small_int(member(v, "attempt"));
                r.before = read_gate(member(v, "before"));
                r.after = read_gate(member(v, "after"));
                r.worker = read_worker(member(v, "worker"));
                r.accepted = boolean(member(v, "accepted"));
                if (r.request.config >= static_cast<int>(plan.configs.size()) ||
                    r.request.pair >= plan.pairs || r.attempt >= plan.max_attempts)
                    throw std::invalid_argument("run outside plan");
                auto controls = required_controls(plan);
                controls.push_back("comparison");
                if (std::find(controls.begin(), controls.end(), r.request.control) ==
                    controls.end())
                    throw std::invalid_argument("unplanned control");
                if (position >= expected.size() || r.request.config != expected[position].config ||
                    r.request.pair != expected[position].pair ||
                    r.request.side != expected[position].side ||
                    r.request.control != expected[position].control || r.attempt != attempt ||
                    r.request.timeout_ms < 1 || r.request.timeout_ms > plan.worker_timeout_ms)
                    throw std::invalid_argument("run order or attempt violates ABBA plan");
                if (r.accepted) {
                    if (!gate_failures(plan.gate, r.before).empty() ||
                        !gate_failures(plan.gate, r.after).empty() || r.worker.exit_code != 0)
                        throw std::invalid_argument("accepted run failed its gate or worker");
                    const bool onscreen =
                        plan.allow_onscreen && (std::find(plan.suites.begin(), plan.suites.end(),
                                                          "editor") != plan.suites.end() ||
                                                std::find(plan.suites.begin(), plan.suites.end(),
                                                          "memory") != plan.suites.end() ||
                                                std::find(plan.suites.begin(), plan.suites.end(),
                                                          "idle") != plan.suites.end());
                    if (onscreen && (!r.worker.input_idle_throughout ||
                                     (!r.worker.visible_throughout &&
                                      !(r.request.control == "occluded" && r.request.side == 'B'))))
                        throw std::invalid_argument("accepted run failed visibility/input gate");
                    ++position;
                    attempt = 0;
                    auto key = std::to_string(r.request.config) + "/" +
                               std::to_string(r.request.pair) + "/" + r.request.control + "/" +
                               r.request.side;
                    if (!accepted.insert(key).second)
                        throw std::invalid_argument("duplicate accepted side");
                }
                if (!r.accepted)
                    ++attempt;
                chunk.rows.push_back(std::move(r));
            } else if (kind == "end") {
                chunk.next_pair = small_int(member(v, "next_pair"));
                chunk.status = text(member(v, "status"));
                chunk.reason = text(member(v, "reason"));
                open = false;
                if (chunk.status != "complete" && chunk.status != "void" &&
                    chunk.status != "error" && chunk.status != "unavailable")
                    throw std::invalid_argument("invalid terminal chunk status");
                if (chunk.next_pair < cursor ||
                    chunk.next_pair > plan.pairs * static_cast<int>(plan.configs.size()))
                    throw std::invalid_argument("invalid chunk cursor");
                if (chunk.status == "complete") {
                    const auto controls = evaluate_controls(plan, chunk);
                    if (!plan.fairness_only &&
                        (controls.empty() ||
                         std::any_of(controls.begin(), controls.end(), [](const auto& c) {
                             return c.status != "pass" && c.status != "unavailable";
                         })))
                        throw std::invalid_argument("sealed chunk has blind controls");
                    if (plan.controls_only &&
                        (position != expected.size() ||
                         chunk.next_pair != (cursor / plan.pairs + 1) * plan.pairs))
                        throw std::invalid_argument("incomplete control-only chunk");
                    if (!plan.controls_only) {
                        std::size_t comparisons = 0;
                        for (const auto& r : chunk.rows)
                            if (r.accepted && r.request.control == "comparison") {
                                const int flat = r.request.config * plan.pairs + r.request.pair;
                                if (flat < cursor || flat >= chunk.next_pair)
                                    throw std::invalid_argument("comparison outside chunk range");
                                ++comparisons;
                            }
                        if (comparisons != static_cast<std::size_t>(chunk.next_pair - cursor) * 2)
                            throw std::invalid_argument("incomplete pair in sealed chunk");
                    }
                    cursor = chunk.next_pair;
                }
            } else
                throw std::invalid_argument("unknown journal record");
        }
        return batch;
    } catch (const std::exception& e) {
        error = e.what();
        return {};
    }
}
} // namespace pulp::bench
