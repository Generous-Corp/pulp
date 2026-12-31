#pragma once

#include <pulp/gpu_audio/gpu_audio_availability.hpp>

#include <pulp/platform/gpu_fwd.hpp>

#include <memory>

namespace pulp::gpu_audio::detail {

/// The one place GPU audio obtains a render::GpuCompute device.
///
/// With `leased` null it creates and initializes an owned standalone device.
/// With `leased` non-null it borrows that device (a surface's or an
/// application's) as given; the consumer's own device checks still apply. Either
/// way a forced process gets no device, exactly as on a machine without one, and
/// a device known to run on the CPU is refused; `reason` says why. A leased
/// surface device does not say what it runs on, so it is taken. On success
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

/// The reason a node reports after preparing with up to two providers: a
/// shared provider it may have attached (and may have retained unprepared, to
/// drain it), and a staged device. A prepared shared provider or a staged
/// device leaves nothing to explain; a retained but unprepared shared provider
/// failed to initialize; otherwise the staged acquisition's own reason stands.
constexpr GpuAudioUnavailableReason
resolve_provider_unavailable_reason(bool shared_attached, bool shared_prepared, bool staged_device,
                                    GpuAudioUnavailableReason acquisition) noexcept {
    if (shared_prepared || staged_device)
        return GpuAudioUnavailableReason::None;
    if (shared_attached)
        return GpuAudioUnavailableReason::DeviceInitFailed;
    return acquisition;
}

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

/// Name the reason a device acquisition failed, from the cached adapter
/// facts: one adapter probe per process (until a device loss invalidates it),
/// not one per failed acquisition. Host thread.
GpuAudioUnavailableReason classify_failed_acquisition();

/// How many adapter probes the facts cache has run; a test seam for the cache.
std::uint64_t adapter_probe_count() noexcept;

/// Query the adapter without creating a device. Implemented where GPU audio
/// links Dawn directly; elsewhere it returns `queried == false`.
GpuAdapterFacts probe_adapter_facts();

/// Tests only: let acquire_compute() take a device that runs on the CPU, so the
/// kernels are also tested where no machine has a GPU. Off unless a test calls
/// it; this header is not installed.
void allow_software_device_for_test(bool allowed) noexcept;
bool software_device_allowed_for_test() noexcept;

/// The guard behind ScopedGpuAudioForce: false, changing nothing, when a scope
/// is already live. leave_force_scope() ends the live scope.
bool try_enter_force_scope(GpuAudioForce force) noexcept;
void leave_force_scope() noexcept;

/// A GPU-audio provider observed device loss. Safe from any thread and from a
/// Dawn callback: it only marks the cached adapter facts stale.
void note_device_lost() noexcept;

} // namespace pulp::gpu_audio::detail
