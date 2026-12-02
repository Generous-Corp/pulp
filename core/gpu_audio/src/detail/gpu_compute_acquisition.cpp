#include "gpu_compute_acquisition.hpp"
#include "provider_dawn_bootstrap.hpp"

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
    // On Vellum's provider library nothing has bootstrapped Dawn when no
    // editor is open; a refused bootstrap leaves the device uninitialized below.
    ensure_provider_dawn_bootstrap();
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
    result.device = owned.get();
    result.owned = std::move(owned);
    result.reason = GpuAudioUnavailableReason::None;
    return result;
}

} // namespace pulp::gpu_audio::detail
