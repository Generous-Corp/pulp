#pragma once

#include <cstdint>
#include <string>

#include <pulp/gpu_audio/gpu_audio_unavailable_reason.hpp>

namespace pulp::gpu_audio {

/// A process-wide instruction to treat the GPU as unavailable for GPU audio.
///
/// Every GPU-audio acquisition (an owned GpuCompute device, an injected or
/// leased one, a shared Dawn provider, and a provider-pool lend) consults it.
/// A forced acquisition fails exactly as it does on a machine without a usable
/// GPU, so the node's real CPU fallback runs and its capability report names
/// the force as the reason.
enum class GpuAudioForce : std::uint8_t {
    None = 0,
    /// Acquire nothing, as on a machine with no adapter.
    Unavailable = 1,
    /// Acquire nothing, as on a machine whose only adapter is a software
    /// rasterizer the GPU-audio providers decline.
    Software = 2,
};

/// The reason in effect for a forced process: ForcedUnavailable,
/// ForcedSoftware, or None when nothing forces the GPU off.
///
/// `PULP_GPU_AUDIO_FORCE=unavailable|software` is read once, at the first
/// call of this function or of any GPU-audio acquisition, and wins over a
/// ScopedGpuAudioForce for the life of the process. Application-owned GPU
/// nodes call this before creating their own device so they honour the same
/// force. Thread-safe and allocation-free after the first call.
GpuAudioUnavailableReason forced_unavailable_reason() noexcept;

/// Test-only: forces the GPU off for GPU audio for this object's lifetime.
///
/// Process-global. One scope at a time: constructing a second while one is
/// live is a programming error that asserts in debug builds and is ignored
/// (the outer scope stays in effect) in release builds. Spawn no threads that
/// acquire GPU-audio devices while a scope begins or ends. When the
/// environment variable is set it takes precedence, and constructing a scope
/// logs a warning and changes nothing.
class ScopedGpuAudioForce {
  public:
    explicit ScopedGpuAudioForce(GpuAudioForce force) noexcept;
    ~ScopedGpuAudioForce();
    ScopedGpuAudioForce(const ScopedGpuAudioForce&) = delete;
    ScopedGpuAudioForce& operator=(const ScopedGpuAudioForce&) = delete;

    /// False when this scope was refused (nested) or overridden by the
    /// environment variable.
    bool engaged() const noexcept {
        return engaged_;
    }

  private:
    bool engaged_ = false;
};

/// Static facts about the WebGPU adapter GPU audio would request, gathered
/// from an instance and an adapter request without creating a device.
///
/// This is not proof that a device will create, nor that a GPU-audio provider
/// will prepare on it: device creation, required features and pipeline
/// compilation can still fail. `queried` is false when this build has no way
/// to ask (the query is implemented where GPU audio links Dawn directly);
/// `adapter_found` is false when the query ran and no adapter was offered.
struct GpuAdapterFacts {
    bool queried = false;
    bool adapter_found = false;
    /// Backend family: "metal", "vulkan", "d3d12", ... Empty when unknown.
    std::string backend;
    /// "discrete-gpu", "integrated-gpu", "cpu", or "unknown".
    std::string adapter_type;
    /// Dawn's fallback (software) adapter, for example SwiftShader or WARP.
    bool is_fallback_adapter = false;
    std::uint64_t max_storage_buffer_binding_size = 0;
    std::uint32_t max_compute_workgroup_size_x = 0;
    std::uint32_t max_compute_invocations_per_workgroup = 0;
};

/// The adapter facts, queried on first call and cached; returned by value,
/// so a later refresh never changes a copy a caller holds.
///
/// The first call (and the first after an invalidation) creates a WebGPU
/// instance and waits up to about two seconds for an adapter request, so call
/// it from the main thread or another host thread, never from an audio or
/// worker thread. Calls are serialized internally. A device-lost notification
/// from a GPU-audio provider invalidates the cache, and the next call queries
/// again. GPU audio also reads these facts, through the same cache, to name
/// the reason a device acquisition failed.
///
/// Side effect: on macOS the query installs Dawn's process-wide proc table
/// (through the gpu-runtime coordinator) if nothing has yet, exactly as the
/// first GPU-audio provider would. Not affected by the force seam: it
/// reports the hardware, not policy.
GpuAdapterFacts adapter_facts();

/// Discard the cached facts and query again, for example after an external
/// GPU is attached. The same threading rule as adapter_facts().
GpuAdapterFacts refresh_adapter_facts();

} // namespace pulp::gpu_audio
