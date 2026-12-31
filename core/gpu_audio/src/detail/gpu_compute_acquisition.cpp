#include "gpu_compute_acquisition.hpp"

#include <pulp/render/gpu_compute.hpp>

namespace pulp::gpu_audio::detail {

namespace {

// A software renderer passes every device check, but runs on the CPU that GPU
// audio is meant to relieve.
bool runs_on_the_cpu(const render::GpuCompute& device) {
    return device.capabilities().adapter_type == "cpu";
}

} // namespace

ComputeAcquisition acquire_compute(render::GpuCompute* leased) {
    ComputeAcquisition result;
    if (const auto forced = acquisition_blocked(); forced != GpuAudioUnavailableReason::None) {
        result.reason = forced;
        return result;
    }
    if (leased != nullptr) {
        if (runs_on_the_cpu(*leased)) {
            result.reason = GpuAudioUnavailableReason::SoftwareAdapterOnly;
            return result;
        }
        // The lender owns the device's state; a lost or uninitialized lease is
        // reported by the consumer's own device checks, as before.
        result.device = leased;
        result.reason = GpuAudioUnavailableReason::None;
        return result;
    }
    auto owned = render::GpuCompute::create();
    if (!owned) {
        // No device layer in this build at all.
        result.reason = GpuAudioUnavailableReason::NoDeviceLayer;
        return result;
    }
    if (!owned->initialize_standalone()) {
        result.reason = classify_failed_acquisition();
        return result;
    }
    if (runs_on_the_cpu(*owned)) {
        result.reason = GpuAudioUnavailableReason::SoftwareAdapterOnly;
        return result;
    }
    result.device = owned.get();
    result.owned = std::move(owned);
    result.reason = GpuAudioUnavailableReason::None;
    return result;
}

} // namespace pulp::gpu_audio::detail
