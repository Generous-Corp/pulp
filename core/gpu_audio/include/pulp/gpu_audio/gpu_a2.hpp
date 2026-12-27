#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>

namespace pulp::gpu_audio {

namespace detail {
struct GpuA2SessionAccess;
}

/// The two provider-owned A2 model layouts. The session keeps the topology
/// private so callers cannot accidentally request grouped or unsupported paths.
enum class GpuA2Kind : std::uint8_t {
    Lite = 0,
    Full,
};

constexpr bool valid_gpu_a2_kind(GpuA2Kind kind) noexcept {
    return kind == GpuA2Kind::Lite || kind == GpuA2Kind::Full;
}

/// Number of dense weights required by the provider-owned template.
constexpr std::size_t gpu_a2_weight_count(GpuA2Kind kind) noexcept {
    const auto channels = kind == GpuA2Kind::Lite ? 3u : 8u;
    return 179u * channels * channels + 86u * channels + 2u;
}

enum class GpuA2SessionError : std::uint8_t {
    None = 0,
    InvalidConfig,
    ProviderUnavailable,
    ProgramUnavailable,
    PreparationFailed,
};

enum class GpuA2BlockStatus : std::uint8_t {
    GpuDelivered = 0,
    ProviderFailed,
};

struct GpuA2BlockResult {
    std::uint64_t epoch = 0;
    std::uint64_t sequence = 0;
    GpuA2BlockStatus status = GpuA2BlockStatus::ProviderFailed;
    bool late = false;
};

/// DIAGNOSTIC AND UNCALIBRATED. Nothing here shows that A2 meets a realtime
/// deadline on this machine, and no product may select it on that basis.
///
/// A serialized, non-realtime, one-stream A2 session over the authenticated
/// shared-I/O provider. The provider, model buffers, history, and slot tokens
/// remain private. Callers must service and receive from one non-realtime
/// dispatcher, then release at a quiescent host boundary. All spans must
/// denote live, contiguous storage for the call. Weights and input are copied.
class GpuA2Session {
  public:
    struct Config {
        GpuA2Kind kind = GpuA2Kind::Lite;
        std::uint32_t sample_rate = 48'000;
        std::uint32_t block_size = 128;
        std::span<const float> weights{};
        // Multiple physical slots pipeline one causal stream. This is not
        // grouped or multi-instance execution.
        std::uint32_t slots = 2;
    };

    struct CreateResult {
        std::unique_ptr<GpuA2Session> session;
        GpuA2SessionError error = GpuA2SessionError::None;

        explicit operator bool() const noexcept {
            return session != nullptr && error == GpuA2SessionError::None;
        }
    };

    /// Check the complete result. An error may retain a cleanup-only session.
    /// The caller supplies CPU fallback for unavailable or failed GPU work
    /// and must preserve or replay the stream's causal history.
    static CreateResult create(const Config&) noexcept;
    ~GpuA2Session();

    GpuA2Session(const GpuA2Session&) = delete;
    GpuA2Session& operator=(const GpuA2Session&) = delete;

    bool prepared() const noexcept;
    bool failed() const noexcept;
    /// True when the provider has reported an unrecoverable device loss.
    bool device_lost() const noexcept;
    GpuA2Kind kind() const noexcept;
    std::uint32_t block_size() const noexcept;
    /// Preparation identity used to reject stale completions after reset.
    std::uint64_t epoch() const noexcept;
    std::uint64_t outstanding_blocks() const noexcept;

    /// Copies exactly block_size() mono samples before returning and queues
    /// the work asynchronously. A full session can retry the same sequence
    /// after receiving a record, provided failed() remains false.
    /// Sequences must be contiguous within an epoch. This is serialized
    /// non-realtime work and never performs a blocking readback.
    /// `deadline_ns` is the steady_clock time by which the block must be
    /// complete; a later one is reported as late. Zero means that the caller
    /// does not know it, and the block is refused. Pass kNoDeadline for work
    /// that nobody waits for.
    bool submit_block(std::span<const float> input, std::uint64_t sequence,
                      std::uint64_t deadline_ns) noexcept;
    static constexpr std::uint64_t kNoDeadline = std::numeric_limits<std::uint64_t>::max();

    /// Services provider callbacks that are already eligible to complete.
    std::size_t service(std::uint64_t now_ns) noexcept;
    /// Services completions until the supplied non-realtime deadline.
    std::size_t service_until(std::uint64_t now_ns, std::uint64_t deadline_ns) noexcept;

    /// Output must hold at least block_size() samples. A short or empty span
    /// leaves the next record pending. Only the first block is written.
    /// Returns one terminal record in submission order. A block with a NaN or
    /// infinite sample is a failure of the session. After a failure all
    /// remaining records report ProviderFailed and leave output untouched.
    /// A failed provider may hold records until physical drain. Check failed()
    /// after service and release instead of waiting for those records.
    std::optional<GpuA2BlockResult> receive(std::span<float> output) noexcept;

    /// Clears provider-owned causal history at quiescence and starts a fresh
    /// preparation epoch. No submissions may be outstanding. `next_sequence`
    /// names the first public sequence and `next_position` seeds the provider's
    /// internal sample counter.
    bool reset(std::uint64_t next_sequence = 0, std::uint32_t next_position = 0) noexcept;

    /// Host/quiescent-only cleanup. A false result retains ownership so the
    /// caller can retry the provider's physical drain barrier.
    bool release() noexcept;
    /// Bounds each provider drain (zero selects the 15 s default and maximum).
    /// A timeout retains the owner exclusively for a later release attempt.
    bool release_bounded(std::uint64_t budget_ns) noexcept;

  private:
    friend struct detail::GpuA2SessionAccess;
    struct Impl;
    explicit GpuA2Session(std::unique_ptr<Impl>) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace pulp::gpu_audio
