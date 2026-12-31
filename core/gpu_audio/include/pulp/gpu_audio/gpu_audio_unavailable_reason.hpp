#pragma once

#include <cstdint>

// Kept in its own dependency-free header so the force-seam API and the node
// base class can name it without pulling in the audio buffer types.

namespace pulp::gpu_audio {

/// Why a node has no usable GPU provider. A live state, set when the node
/// prepares and updated from the transport's health sample afterwards: device
/// initialization and device loss are only knowable there. None means a GPU
/// provider was acquired, or that a CPU-only family never needed one.
enum class GpuAudioUnavailableReason : std::uint8_t {
    None = 0,
    /// No WebGPU adapter was offered at all.
    NoAdapter = 1,
    /// The only adapter is a software rasterizer the provider declined.
    SoftwareAdapterOnly = 2,
    /// Reserved for a host-level environment switch other than the force
    /// seam. No in-tree producer emits it.
    DisabledByEnv = 3,
    /// `PULP_GPU_AUDIO_FORCE=unavailable` or a ScopedGpuAudioForce.
    ForcedUnavailable = 4,
    /// `PULP_GPU_AUDIO_FORCE=software` or a ScopedGpuAudioForce.
    ForcedSoftware = 5,
    /// The device or its pipelines did not initialize on an adapter that
    /// exists, or that this build cannot rule out.
    DeviceInitFailed = 6,
    /// The provider's device was lost after preparation.
    DeviceLost = 7,
    /// The node has not been prepared. The default.
    NotPrepared = 8,
    /// Appended: this build has no GPU device layer at all (a GPU-off
    /// configuration), so no adapter could be asked for.
    NoDeviceLayer = 9,
    /// Appended: no calibration proves that the model meets its deadlines here,
    /// or a block had no known or no sufficient time, so the GPU is not used.
    /// `GpuNeuralRealtimeNode::a2_status()` names the exact cause.
    NotCalibrated = 10,
};

} // namespace pulp::gpu_audio
