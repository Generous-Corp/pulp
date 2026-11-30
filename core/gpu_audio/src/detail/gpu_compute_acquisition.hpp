#pragma once

#include <pulp/gpu_audio/gpu_audio_availability.hpp>
#include <pulp/gpu_audio/gpu_audio_capability.hpp>

#include <pulp/platform/gpu_fwd.hpp>

#include <memory>

namespace pulp::gpu_audio::detail {

/// The one place GPU audio obtains a render::GpuCompute device.
///
/// With `leased` null it creates and initializes an owned standalone device.
/// With `leased` non-null it borrows that device (a surface's or an
/// application's) as given; the consumer's own device checks still apply. Either way a forced process gets no device,
/// exactly as on a machine without one, and `reason` says why. On success
/// `device` is the usable device, `owned` holds it when it was created here,
/// and `reason` is None. Host thread; may block on adapter and device
/// requests. Every gpu_audio source that needs a GpuCompute calls this rather
/// than GpuCompute::create(); `gpu-audio-acquisition-seam` checks that.
struct ComputeAcquisition {
    std::unique_ptr<render::GpuCompute> owned;
    render::GpuCompute* device = nullptr;
    GpuAudioUnavailableReason reason = GpuAudioUnavailableReason::NotPrepared;
};
ComputeAcquisition acquire_compute(render::GpuCompute* leased = nullptr);

/// The force reason for a provider path that creates its own Dawn device (the
/// shared-I/O provider, the WaveNet provider-pool lend and miss paths), or
/// None when acquisition may proceed. Same source as acquire_compute().
inline GpuAudioUnavailableReason acquisition_blocked() noexcept {
    return forced_unavailable_reason();
}

/// Classify a failed standalone acquisition from the adapter alone: no
/// adapter, only a software adapter, or an adapter whose device did not
/// initialize. Host thread; uncached.
GpuAudioUnavailableReason classify_acquisition_failure(const GpuAdapterFacts& facts) noexcept;

/// Query the adapter without creating a device. Implemented where GPU audio
/// links Dawn directly; elsewhere it returns `queried == false`.
GpuAdapterFacts probe_adapter_facts();

/// The guard behind ScopedGpuAudioForce: false, changing nothing, when a scope
/// is already live. leave_force_scope() ends the live scope.
bool try_enter_force_scope(GpuAudioForce force) noexcept;
void leave_force_scope() noexcept;

/// A GPU-audio provider observed device loss. Safe from any thread and from a
/// Dawn callback: it only marks the cached adapter facts stale.
void note_device_lost() noexcept;

} // namespace pulp::gpu_audio::detail
