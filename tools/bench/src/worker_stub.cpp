#include "json_detail.hpp"
#include <pulp/bench/worker.hpp>
#include <system_error>
#include <thread>

namespace pulp::bench {
bool worker_available() {
    return false;
}
WorkerResult execute_worker(const std::string&) {
    return {}; // Explicit exit 2, never a fabricated measurement or control.
}
GateReading capture_gate(const std::filesystem::path& volume) {
    GateReading reading;
    std::error_code error;
    const auto space = std::filesystem::space(volume, error);
    if (!error)
        reading.free_bytes = static_cast<double>(space.available);
    return reading;
}
std::string capture_environment() {
    using namespace json_detail;
    auto v = object();
    v.setMember("os_build", Value{});
    v.setMember("hardware_model", Value{});
    const auto cores = std::thread::hardware_concurrency();
    v.setMember("logical_cores", cores ? Value(static_cast<int>(cores)) : Value{});
    v.setMember("physical_cores", Value{});
    v.setMember("thermal", Value{});
    v.setMember("power_source", Value{});
    v.setMember("low_power", Value{});
    v.setMember("analysis_version", std::string(kAnalysisVersion));
    v.setMember("platform_probes", std::string("unavailable"));
    v.setMember("worker_available", false);
    return dump(v);
}
} // namespace pulp::bench
