#pragma once

#include <pulp/bench/statistics.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace pulp::bench {

inline constexpr const char* kAnalysisVersion = "pulp.bench.analysis.v1";
inline constexpr const char* kReportSchema = "pulp.bench.ab.v1";

struct GateProfile {
    double max_load = 1;
    double min_idle_seconds = 60;
    double min_free_bytes = 5'000'000'000;
    bool require_ac = true;
    bool require_low_power_off = true;
    bool require_nominal_thermal = true;
};
struct GateReading {
    std::optional<double> load, idle_seconds, free_bytes;
    std::optional<bool> ac, low_power, thermal_nominal;
};
// Missing or non-finite required observations fail closed.
std::vector<std::string> gate_failures(const GateProfile&, const GateReading&);

struct Config {
    int rate = 48000;
    int block = 128;
    bool operator==(const Config&) const = default;
};
struct Metric {
    std::string id, suite, unit;
    bool event = false;
    bool tail = false;
    bool lower_is_better = true;
};
std::vector<Metric> metric_catalog(const std::vector<std::string>& suites);

struct Plan {
    std::string a, b, format, label_a, label_b;
    // Hashes and signing/OS/thread facts are supplied by the platform worker.
    // Unknown facts remain explicit nulls in the environment document.
    std::string environment_json = "{}";
    std::string stimulus, state_a, state_b, content_manifest;
    std::string gate_command;
    std::vector<std::string> suites{"cpu",  "deadline", "startup", "memory", "state",
                                    "scan", "latency",  "editor",  "idle",   "instances"};
    std::vector<Config> configs{{44100, 64},  {44100, 128}, {44100, 512}, {48000, 64}, {48000, 128},
                                {48000, 512}, {96000, 64},  {96000, 128}, {96000, 512}};
    int pairs = 30;
    int max_attempts = 3;
    int worker_timeout_ms = 60'000;
    int chunk_minutes = 120;
    std::uint64_t seed = 1;
    double margin = .05;
    double null_dbfs = -90;
    bool bit_identical = false;
    bool allow_onscreen = false;
    bool deep = false;
    bool controls_only = false;
    bool fairness_only = false;
    GateProfile gate;
};
std::optional<std::string> validate_plan(const Plan&);

struct Request {
    int config = 0;
    int pair = 0;
    char side = 'A';
    // comparison, aa, cpu, memory, stall, startup-delay, editor-delay, occluded.
    std::string control = "comparison";
    int timeout_ms = 0;
};
std::vector<Request> pair_schedule(int config, int pair, const std::string& control);
std::vector<std::string> required_controls(const Plan&);

struct MemoryPoint {
    double time_ms = 0, footprint_bytes = 0;
    bool editor_open = false;
};
struct MemorySummary {
    double peak = 0, settled = 0, settle_time_ms = 0, released = 0;
};
// Requires >=10 s open and >=10 s closed at a nominal 100 ms cadence.
std::optional<MemorySummary> summarize_memory(std::span<const MemoryPoint>);
std::optional<std::vector<MemoryPoint>> parse_memory_series(const std::string&, std::string& error);

struct Sample {
    std::string metric;
    std::optional<double> value;
    std::uint64_t calls = 0;
    std::string unavailable_reason;
    // Stalls are observations within this run, NOT independent event trials.
    std::uint64_t misses = 0, planted_stalls = 0;
};
struct WorkerResult {
    int exit_code = 2;
    std::string reason = "worker missing";
    std::vector<Sample> samples;
    std::string environment_json = "{}";
    std::string fairness_json = "{}";
    std::string memory_json = "[]";
    std::string output_hash, state_hash;
    std::string content_hashes_json = "{}";
    std::optional<double> rms, null_residual_dbfs;
    std::optional<int> reported_latency;
    std::optional<bool> equivalent;
    bool visible_throughout = false;
    bool input_idle_throughout = false;
};
struct Row {
    Request request;
    int attempt = 0;
    GateReading before, after;
    WorkerResult worker;
    bool accepted = false;
};
struct Chunk {
    int id = 0;
    int first_pair = 0; // Flattened config x pairs cursor, advanced only by a sealed chunk.
    int next_pair = 0;
    std::string status = "interrupted"; // complete, void, unavailable, error, interrupted
    std::string reason;
    std::vector<Row> rows;
};
struct Batch {
    Plan plan;
    std::vector<Chunk> chunks;
};
struct ControlResult {
    int chunk = 0, config = 0;
    std::string control, metric, status, expected, observed;
};
std::vector<ControlResult> evaluate_controls(const Plan&, const Chunk&);

struct Hooks {
    // acquire/release operate once per chunk; no per-run lock nesting.
    std::function<bool()> acquire;
    std::function<bool()> release;
    std::function<GateReading()> gate;
    std::function<WorkerResult(const Plan&, const Request&)> worker;
    std::function<std::int64_t()> monotonic_ms;
    // Called with a begin, each appended row, and the final sealed chunk.
    // A persistence error aborts and releases the lease.
    std::function<bool(const std::string&)> append;
};
struct RunResult {
    int exit_code = 2;
    bool finished = false;
    std::string reason;
};
// Execute one bounded chunk. Only sealed, control-passing chunks advance resume.
RunResult run_chunk(Batch&, const Hooks&);

struct Report {
    std::string json, markdown;
    int exit_code = 2;
};
Report make_report(const Batch&);

// Strict versioned interchange; malformed input returns nullopt plus a reason.
std::string plan_json(const Plan&);
std::optional<Plan> parse_plan(const std::string&, std::string& error);
std::string request_json(const Plan&, const Request&);
std::optional<std::pair<Plan, Request>> parse_request(const std::string&, std::string& error);
std::string worker_json(const WorkerResult&);
std::optional<WorkerResult> parse_worker(const std::string&, std::string& error);
std::string chunk_begin_json(const Chunk&);
std::string row_json(int chunk_id, const Row&);
std::string chunk_end_json(const Chunk&);
std::optional<Batch> replay(const Plan&, const std::string& rows_jsonl, std::string& error);
std::string gate_json(const GateReading&);
std::optional<GateProfile> parse_gate_profile(const std::string&, std::string& error);

} // namespace pulp::bench
