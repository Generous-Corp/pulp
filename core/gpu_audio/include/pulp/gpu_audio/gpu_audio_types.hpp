#pragma once

#include <cstdint>

// Kept in their own dependency-free header so code that only names a provider
// or a miss policy does not pull in the audio buffer types.

namespace pulp::gpu_audio {

/// Provider identity when the selected path can establish it without exposing
/// backend handles. Unknown is honest for a generic staged node.
enum class GpuAudioProvider : std::uint8_t {
    Unknown = 0,
    Dawn = 1,
    Metal = 2,
    /// A CPU implementation with no GPU provider. Appended to preserve the
    /// established numeric values above.
    Cpu = 3,
};

/// What the transport does for a block when the GPU result is not ready in
/// time (the worker fell behind, the device was lost, or the node is priming).
enum class MissPolicy {
    /// Output silence for the missed block (+ telemetry). The safe default: a
    /// dropout is obvious, bounded, and does not corrupt the timeline.
    Silence,

    /// Output the dry input for the missed block.
    ///
    /// **Timing-discontinuous: do not use in new nodes.** The transport's
    /// output is delayed by `latency_blocks * block_size`, so at output time `t`
    /// the correct sample is the wet result for `t - latency`. This policy
    /// substitutes the dry sample for `t` instead, which jumps the stream
    /// FORWARD by the whole latency for one block and then jumps back. That is
    /// audible as a glitch and, worse, it is a timeline break rather than an
    /// honest dropout.
    ///
    /// A correct dry substitute would be the dry input *delayed by the same
    /// latency*. Nothing here holds that history, so there is no correct dry
    /// substitute to give. Prefer `Silence`, or `CpuFallback` with a
    /// continuously-primed, latency-aligned fallback (see `prime_fallback`).
    PassthroughDry,

    /// Run the node's CPU fallback for the missed block. Requires
    /// `supports_cpu_fallback`, a true `cpu_fallback_prepared()` witness after
    /// host preparation, and a fallback that is kept continuously fed and
    /// latency-aligned via `prime_fallback()`. Otherwise the substitute is a
    /// stale block with a torn history.
    CpuFallback,
};

} // namespace pulp::gpu_audio
