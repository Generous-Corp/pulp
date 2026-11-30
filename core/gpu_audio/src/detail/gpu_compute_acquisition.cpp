#include "gpu_compute_acquisition.hpp"

#include <pulp/render/gpu_compute.hpp>

namespace pulp::gpu_audio::detail {

ComputeAcquisition acquire_compute(render::GpuCompute* leased) {
    ComputeAcquisition result;
    if (const auto forced = acquisition_blocked(); forced != GpuAudioUnavailableReason::None) {
        result.reason = forced;
        return result;
    }
    if (leased != nullptr) {
        // The lender owns the device's state; a lost or uninitialized lease is
        // reported by the consumer's own device checks, as before.
        result.device = leased;
        result.reason = GpuAudioUnavailableReason::None;
        return result;
    }
    auto owned = render::GpuCompute::create();
    if (!owned) {
        // No device layer in this build at all.
        result.reason = GpuAudioUnavailableReason::NoAdapter;
        return result;
    }
    if (!owned->initialize_standalone()) {
        result.reason = classify_acquisition_failure(probe_adapter_facts());
        return result;
    }
    result.device = owned.get();
    result.owned = std::move(owned);
    result.reason = GpuAudioUnavailableReason::None;
    return result;
}

} // namespace pulp::gpu_audio::detail
