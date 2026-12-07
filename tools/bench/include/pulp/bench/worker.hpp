#pragma once
#include <pulp/bench/bench.hpp>

namespace pulp::bench {
// Platform suites implement this seam in the matched CLI binary. No plugin is
// ever loaded by the coordinator. Worker input is a pulp.bench.request.v1 file.
bool worker_available();
WorkerResult execute_worker(const std::string& request_document);
GateReading capture_gate(const std::filesystem::path& output_volume);
std::string capture_environment();
} // namespace pulp::bench
