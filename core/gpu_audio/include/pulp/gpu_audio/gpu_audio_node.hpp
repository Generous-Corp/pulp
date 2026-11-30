#pragma once

#include <cstdint>
#include <string>

#include <pulp/audio/buffer.hpp>

namespace pulp::gpu_audio {

/// What the transport does for a block when the GPU result is not ready in
/// time (the worker fell behind, the device was lost, or the node is priming).
enum class MissPolicy {
    /// Output silence for the missed block (+ telemetry). The safe default: a
    /// dropout is obvious, bounded, and does not corrupt the timeline.
    Silence,

    /// Output the dry input for the missed block.
    ///
    /// **Timing-discontinuous — do not use in new nodes.** The transport's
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
    /// latency-aligned via `prime_fallback()` — otherwise the substitute is a
    /// stale block with a torn history.
    CpuFallback,
};

/// Declared, fixed scheduling properties of a GPU audio node. Set at prepare()
/// time and stable for the lifetime of a prepared node — the transport reports
/// `latency_blocks * block_size` to the host as plugin delay compensation.
struct GpuAudioNodeDescriptor {
    std::string name;
    uint32_t input_channels = 0;
    uint32_t output_channels = 0;
    uint32_t block_size = 0;
    uint32_t sample_rate = 0;
    /// Fixed latency in host blocks. The transport delays output by this many
    /// blocks so the audio thread never waits on the GPU.
    uint32_t latency_blocks = 1;

    // Both default to FAILING CLOSED. A node that says nothing about its miss
    // behavior gets a bounded, obvious dropout — not a timeline break, and not a
    // CPU fallback it never implemented. Passing audio through on a miss has to
    // be a deliberate, stated choice, because a node author who never thought
    // about misses is exactly the author who has not made the fallback correct.
    MissPolicy miss_policy = MissPolicy::Silence;
    bool supports_cpu_fallback = false;

    /// Number of blocks the node's worker emits behind its submit (wet(N-D)).
    /// The transport primes `latency_blocks - worker_pipeline_blocks`, which
    /// requires `latency_blocks >= worker_pipeline_blocks + 1`; total latency
    /// stays `latency_blocks`. Appended to keep positional initialization of the
    /// fields above source-compatible.
    std::uint32_t worker_pipeline_blocks = 0;
};

} // namespace pulp::gpu_audio

// After MissPolicy: the status header forward-declares it, and the class below
// needs GpuAudioStatus complete for status_snapshot().
#include <pulp/gpu_audio/gpu_audio_status.hpp>

namespace pulp::gpu_audio {

namespace detail {
struct RealtimeGpuNodeBinding;
} // namespace detail

// Defined in gpu_audio_capability.hpp, which includes this header.
enum class GpuAudioUnavailableReason : std::uint8_t;

/// A unit of audio work the transport schedules onto a non-real-time worker.
///
/// Lifecycle:
/// - descriptor() / prepare() / release(): host thread, audio stopped.
/// - process_block(): the NON-real-time worker thread. May touch the GPU,
///   allocate scratch prepared in prepare(), and block on readback. It must
///   NOT be called from the audio callback.
/// - process_cpu_fallback(): real-time-safe; used by the transport for the
///   CpuFallback miss policy. Required when the descriptor opts into that
///   policy and `cpu_fallback_prepared()` witnesses a prepared fallback.
class GpuAudioNode {
public:
    virtual ~GpuAudioNode() = default;

    virtual GpuAudioNodeDescriptor descriptor() const = 0;

    /// Non-RT. Allocate/compile/upload static data here.
    virtual bool prepare() = 0;

    /// Host-thread witness that the realtime CPU fallback is already built
    /// before prepare() returns. A descriptor's `supports_cpu_fallback` bit is
    /// only a declaration; the transport admits `MissPolicy::CpuFallback`
    /// after both the declaration and this prepared witness are true. Nodes
    /// with no verified fallback remain fail-closed and must use silence on a
    /// miss.
    virtual bool cpu_fallback_prepared() const noexcept {
        return false;
    }

    /// Non-RT worker context. Process exactly one block (n == block_size).
    virtual void process_block(const audio::BufferView<const float>& input,
                               audio::BufferView<float>& output,
                               uint32_t n) = 0;

    /// RT-safe. Called by the transport on EVERY block (not just misses) for a
    /// CpuFallback node, BEFORE the output-ring read, so the node's CPU fallback
    /// can be kept continuously fed and its convolution history is always current
    /// the moment a miss makes it take over. A node whose fallback needs no live
    /// priming (the default) does nothing. MUST NOT allocate, lock, or block.
    virtual void prime_fallback(const audio::BufferView<const float>& /*input*/,
                                uint32_t /*n*/) noexcept {}

    /// RT-safe fallback. MUST NOT allocate, lock, or block — it runs on the
    /// audio thread for the CpuFallback miss policy (hence noexcept). The
    /// default copies the current dry input to the output. The transport's
    /// output is delayed by latency_blocks, so that dry block breaks the
    /// timeline; it is not a safe fallback. A CpuFallback node should override
    /// this with a primed, latency-aligned fallback, or declare Silence. When
    /// paired with prime_fallback(), this emits the latency-aligned block the
    /// continuously-fed fallback has already computed.
    virtual void process_cpu_fallback(const audio::BufferView<const float>& input,
                                      audio::BufferView<float>& output,
                                      uint32_t n) noexcept {
        const uint32_t ch = output.num_channels() < input.num_channels()
                                ? output.num_channels()
                                : input.num_channels();
        for (uint32_t c = 0; c < ch; ++c) {
            const float* src = input.channel_ptr(c);
            float* dst = output.channel_ptr(c);
            for (uint32_t i = 0; i < n; ++i) dst[i] = src[i];
        }
    }

    // Appended virtuals: new hooks go after every existing one so established
    // vtable slots keep their positions (tools/scripts/node_abi_gate.py).

    /// Host/UI thread. Allocation-free health snapshot. The default reports an
    /// uninitialized provider; nodes that track their provider override it.
    virtual GpuAudioStatus status_snapshot() const noexcept {
        return {};
    }

    /// Host thread, audio stopped. Release provider resources within
    /// `budget_ns`, returning false if teardown had to be abandoned to stay in
    /// budget. The default holds nothing to release.
    virtual bool release_bounded(std::uint64_t /*budget_ns*/) noexcept {
        return true;
    }

    /// Private transport hook, not for node authors: a node that the GPU audio
    /// transport drives through a stamped realtime path describes that path
    /// here. Returns false for a node the transport drives through its staged
    /// worker path, which is the default.
    virtual bool bind_realtime_path(detail::RealtimeGpuNodeBinding& /*binding*/) noexcept {
        return false;
    }

    /// Host thread. Why the last prepare() acquired no GPU provider, or None
    /// when it did. The transport copies it into its capability report at
    /// prepare(). The default (None) suits a node with no GPU provider to
    /// explain; a node that falls back to the CPU when acquisition fails
    /// overrides it.
    virtual GpuAudioUnavailableReason gpu_unavailable_reason() const noexcept {
        return GpuAudioUnavailableReason{};
    }
};

} // namespace pulp::gpu_audio
