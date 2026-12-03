// The GPU compute probe, the health check's result rules and its report. None
// of it renders, so it needs only the GPU device layer and builds wherever the
// GPU is on, including an SDK whose UI comes from Vellum, where
// run_compute_health_check() is the whole of `pulp doctor gpu`'s own check.
#include "health_support.hpp"

#include <pulp_tooling/gpu_health/health_provider.hpp>

#include <pulp/render/gpu_compute.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <iomanip>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

namespace pulp::tooling::gpu_health {
using namespace detail;
namespace {

std::string measurement_time_utc() {
    const auto now = std::chrono::system_clock::now();
    const auto value = std::chrono::system_clock::to_time_t(now);
    std::tm utc{};
#if defined(_WIN32)
    gmtime_s(&utc, &value);
#else
    gmtime_r(&value, &utc);
#endif
    std::ostringstream out;
    out << std::put_time(&utc, "%Y-%m-%dT%H:%M:%SZ");
    return out.str();
}

AdapterClass compute_adapter_class(std::string_view adapter_type) {
    if (adapter_type == "discrete-gpu" || adapter_type == "integrated-gpu")
        return AdapterClass::hardware;
    if (adapter_type == "cpu")
        return AdapterClass::software;
    return AdapterClass::unknown;
}

std::optional<std::string>
numeric_device_identity(const render::GpuCompute::CapabilityReport& capabilities) {
    if (capabilities.vendor_id == 0 && capabilities.device_id == 0)
        return std::nullopt;
    std::ostringstream out;
    out << "vendor=0x" << std::hex << capabilities.vendor_id << ",device=0x"
        << capabilities.device_id;
    return out.str();
}

AdapterIdentity compute_identity(const render::GpuCompute::CapabilityReport& capabilities) {
    AdapterIdentity identity;
    identity.status =
        capabilities.adapter_info_authentic
            ? IdentityStatus::authentic
            : (capabilities.available ? IdentityStatus::unverified : IdentityStatus::unavailable);
    identity.classification = capabilities.adapter_info_authentic
                                  ? compute_adapter_class(capabilities.adapter_type)
                                  : AdapterClass::unknown;
    identity.backend = bounded_identity(capabilities.backend);
    identity.name = bounded_identity(capabilities.name);
    identity.vendor = bounded_identity(capabilities.vendor);
    identity.architecture = bounded_identity(capabilities.architecture);
    identity.device = numeric_device_identity(capabilities);
    return identity;
}

int verdict_rank(Verdict verdict) {
    switch (verdict) {
    case Verdict::fail:
        return 3;
    case Verdict::unavailable:
        return 2;
    case Verdict::unverified:
        return 1;
    case Verdict::pass:
        return 0;
    }
    return 3;
}

void add_recommendation(HealthResult& result, std::string_view code) {
    std::string recommendation;
    if (code == "renderer3d_not_compiled") {
        recommendation = "Reconfigure Pulp with -DPULP_ENABLE_SCENE3D=ON to include the "
                         "direct-Dawn Renderer3D probe.";
    } else if (code.find("adapter_unavailable") != std::string_view::npos ||
               code.find("initialization_unavailable") != std::string_view::npos ||
               code == "skia_graphite_unavailable") {
        recommendation = "Verify the installed Pulp GPU build, adapter availability, and Dawn/Skia "
                         "runtime libraries.";
    } else if (code == "renderer3d_setup_failed") {
        recommendation =
            "Enable Dawn validation logging and inspect the first pipeline or device error.";
    } else if (code.find("readback") != std::string_view::npos) {
        recommendation =
            "Verify that the selected adapter supports bounded texture and buffer readback.";
    } else if (code.find("content") != std::string_view::npos ||
               code.find("blank_output") != std::string_view::npos) {
        recommendation =
            "Inspect render-target clears, pass inputs, and final content before presentation.";
    } else if (code.find("device_lost") != std::string_view::npos) {
        recommendation =
            "Recreate the device and dependent GPU resources, then rerun the diagnostic.";
    } else if (code.find("oracle") != std::string_view::npos ||
               code.find("dispatch") != std::string_view::npos) {
        recommendation =
            "Compare the compute inputs and output buffer against the independent CPU oracle.";
    }
    if (!recommendation.empty() &&
        std::find(result.recommendations.begin(), result.recommendations.end(), recommendation) ==
            result.recommendations.end())
        result.recommendations.push_back(std::move(recommendation));
}

// The provider of an SDK whose UI comes from Vellum: the compute probe is
// Pulp's, and rendering health belongs to `vellum diagnose-gpu`. The two
// renderer probes stay required and are recorded unavailable, saying so: a
// health result passes only on render, readback and content proof, which this
// check cannot give, so its verdict is at best unavailable and the caller reads
// the compute probe's own verdict (compute_probe_verdict()).
class ComputeOnlyHealthProvider final : public HealthProvider {
  public:
    ProbeEvidence probe_renderer3d() override {
        return elsewhere("renderer3d", "renderer3d_not_compiled",
                         "Renderer3D is not part of an SDK whose UI comes from Vellum; check "
                         "rendering health with `vellum diagnose-gpu`");
    }
    ProbeEvidence probe_headless_surface() override {
        return elsewhere("skia-graphite-headless", "skia_graphite_unavailable",
                         "This SDK renders through Vellum; check rendering health with "
                         "`vellum diagnose-gpu`");
    }
    ProbeEvidence probe_compute() override {
        return probe_gpu_compute();
    }

  private:
    static ProbeEvidence elsewhere(std::string id, std::string code, std::string detail) {
        ProbeEvidence probe;
        probe.probe_id = std::move(id);
        probe.required = true;
        probe.verdict = Verdict::unavailable;
        probe.adapter.status = IdentityStatus::unavailable;
        probe.adapter.classification = AdapterClass::unknown;
        probe.events.push_back(
            event(Stage::configuration, Verdict::unavailable, std::move(code), std::move(detail)));
        return probe;
    }
};

} // namespace

ProbeEvidence probe_gpu_compute() {
    ProbeEvidence probe;
    probe.probe_id = std::string(kComputeProbeId);
    probe.adapter.status = IdentityStatus::unavailable;
    probe.adapter.classification = AdapterClass::unknown;

#if !defined(PULP_HAS_DAWN)
    probe.verdict = Verdict::unavailable;
    probe.measurements.compute_initialized = false;
    probe.events.push_back(event(Stage::configuration, Verdict::unavailable,
                                 "gpu_compute_not_built",
                                 "This Pulp build does not include Dawn GPU compute"));
    return probe;
#else
    auto compute = render::GpuCompute::create();
    if (!compute || !compute->initialize_standalone()) {
        probe.verdict = Verdict::unavailable;
        probe.measurements.compute_initialized = false;
        probe.events.push_back(
            event(Stage::adapter, Verdict::unavailable, "gpu_compute_initialization_unavailable",
                  "GpuCompute could not acquire and initialize a standalone device"));
        return probe;
    }

    const auto capabilities = compute->capabilities();
    probe.adapter = compute_identity(capabilities);
    probe.measurements.compute_initialized = true;
    probe.measurements.device_lost = compute->device_lost();
    if (compute->device_lost()) {
        probe.verdict = Verdict::fail;
        probe.events.push_back(event(Stage::device_state, Verdict::fail, "gpu_compute_device_lost",
                                     "The compute device was lost before the oracle ran"));
        return probe;
    }

    constexpr std::uint32_t bins = 64;
    std::array<float, bins * 2> input{};
    std::array<float, bins> output{};
    for (std::uint32_t i = 0; i < bins; ++i) {
        input[i * 2] = 3.0f;
        input[i * 2 + 1] = 4.0f;
    }
    const bool dispatched = compute->compute_magnitude(input.data(), output.data(), bins);
    const bool oracle_passed =
        dispatched && std::all_of(output.begin(), output.end(),
                                  [](float value) { return std::abs(value - 5.0f) < 1.0e-4f; });
    probe.measurements.compute_oracle_passed = oracle_passed;
    probe.measurements.device_lost = compute->device_lost();

    if (!dispatched || compute->device_lost()) {
        probe.verdict = Verdict::fail;
        probe.events.push_back(event(
            compute->device_lost() ? Stage::device_state : Stage::compute, Verdict::fail,
            compute->device_lost() ? "gpu_compute_device_lost" : "gpu_compute_execution_failed",
            compute->device_lost() ? "The compute device was lost during the oracle"
                                   : "The magnitude dispatch or blocking readback failed"));
        return probe;
    }
    if (!oracle_passed) {
        probe.verdict = Verdict::fail;
        probe.events.push_back(
            event(Stage::compute, Verdict::fail, "gpu_compute_oracle_mismatch",
                  "The GPU magnitude output did not match the independent 3-4-5 oracle"));
        return probe;
    }

    const bool authentic_identity = probe.adapter.status == IdentityStatus::authentic;
    probe.verdict = authentic_identity ? Verdict::pass : Verdict::unverified;
    probe.events.push_back(event(
        Stage::adapter, authentic_identity ? Verdict::pass : Verdict::unverified,
        authentic_identity ? "gpu_compute_adapter_acquired"
                           : "gpu_compute_adapter_identity_unverified",
        authentic_identity
            ? "GpuCompute acquired a standalone Dawn adapter and device with authentic GetInfo "
              "identity"
            : "GpuCompute completed work, but Dawn did not provide authentic adapter identity"));
    probe.events.push_back(event(Stage::compute, Verdict::pass, "gpu_compute_oracle_passed",
                                 "The GPU magnitude output matched the independent 3-4-5 oracle"));
    return probe;
#endif
}

HealthResult run_health_check(HealthProvider& provider, bool render_requested) {
    HealthResult result;
    result.run_id = "pulp-doctor-gpu-v1";
    result.measured_at_utc = measurement_time_utc();
    result.render_requested = render_requested;

    if (!render_requested) {
        ProbeEvidence probe;
        probe.probe_id = "gpu-build-preflight";
        probe.verdict = Verdict::unverified;
        probe.adapter.status = IdentityStatus::unavailable;
        probe.adapter.classification = AdapterClass::unknown;
        probe.events.push_back(
            event(Stage::configuration, Verdict::unverified, "render_not_requested",
                  "GPU device acquisition, rendering, compute, and readback were not requested"));
        result.probes.push_back(std::move(probe));
        result.verdict = Verdict::unverified;
        result.health_state = HealthState::unverified;
    } else {
        result.probes.push_back(provider.probe_renderer3d());
        result.probes.push_back(provider.probe_headless_surface());
        result.probes.push_back(provider.probe_compute());

        result.verdict = Verdict::pass;
        for (const auto& probe : result.probes) {
            if (!probe.required)
                continue;
            if (verdict_rank(probe.verdict) > verdict_rank(result.verdict))
                result.verdict = probe.verdict;
        }
        bool lost = false;
        for (const auto& probe : result.probes)
            lost = lost || (probe.required && probe.measurements.device_lost.value_or(false));
        if (lost)
            result.health_state = HealthState::lost;
        else if (result.verdict == Verdict::pass)
            result.health_state = HealthState::healthy;
        else if (result.verdict == Verdict::fail)
            result.health_state = HealthState::failed;
        else if (result.verdict == Verdict::unavailable)
            result.health_state = HealthState::unavailable;
        else
            result.health_state = HealthState::unverified;
    }

    std::uint32_t sequence = 0;
    for (auto& probe : result.probes) {
        for (auto& evidence : probe.events) {
            evidence.sequence = sequence++;
            if (evidence.verdict != Verdict::pass)
                add_recommendation(result, evidence.code);
        }
    }
    return result;
}

int exit_code(const HealthResult& result) {
    switch (result.verdict) {
    case Verdict::pass:
        return 0;
    case Verdict::fail:
        return 1;
    case Verdict::unavailable:
    case Verdict::unverified:
        return 2;
    }
    return 1;
}

std::string render_human(const HealthResult& result) {
    std::ostringstream out;
    out << "Pulp Doctor — GPU\n"
        << "=================\n\n"
        << "Verdict: " << to_string(result.verdict) << " (" << to_string(result.health_state)
        << ")\n";
    for (const auto& probe : result.probes) {
        out << "\n[" << to_string(probe.verdict) << "] " << probe.probe_id << "\n";
        out << "  adapter: " << to_string(probe.adapter.classification) << " (identity "
            << to_string(probe.adapter.status) << ")\n";
        if (probe.adapter.name)
            out << "  name: " << *probe.adapter.name << "\n";
        if (probe.adapter.backend)
            out << "  backend: " << *probe.adapter.backend << "\n";
        for (const auto& evidence : probe.events)
            out << "  - " << to_string(evidence.stage) << ": " << evidence.code << " — "
                << evidence.detail << "\n";
    }
    if (!result.recommendations.empty()) {
        out << "\nNext actions:\n";
        for (const auto& recommendation : result.recommendations)
            out << "  - " << recommendation << "\n";
    }
    return out.str();
}

std::optional<Verdict> compute_probe_verdict(const HealthResult& result) {
    for (const auto& probe : result.probes)
        if (probe.probe_id == kComputeProbeId)
            return probe.verdict;
    return std::nullopt;
}

HealthResult run_compute_health_check(bool render_requested) {
    ComputeOnlyHealthProvider provider;
    auto result = run_health_check(provider, render_requested);
    // Advice comes from the compute probe only: the renderer probes' "not
    // compiled" advice (reconfigure with Scene3D) does not apply here.
    result.recommendations.clear();
    for (const auto& probe : result.probes) {
        if (probe.probe_id != kComputeProbeId)
            continue;
        for (const auto& evidence : probe.events)
            if (evidence.verdict != Verdict::pass)
                add_recommendation(result, evidence.code);
    }
    if (render_requested)
        result.recommendations.push_back("Check rendering health with `vellum diagnose-gpu`.");
    return result;
}

} // namespace pulp::tooling::gpu_health
