#pragma once

#include "streaming_model.hpp"
#include "wavenet_realtime_channel.hpp"

#include <pulp/gpu_audio/gpu_wavenet.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace pulp::gpu_audio::detail {

// The neural model factory copies manifest.runtime into runtime_hash.
// WaveNet currently leaves the receptive field unspecified. If supplied,
// it must count the current sample and both arrays' 2046 previous samples.
constexpr bool is_nam_a1_manifest(const StreamingModelSpec& model) noexcept {
    return model.input_channels == 1 && model.output_channels == 1 && model.sample_rate == 48'000 &&
           model.architecture == "nam.wavenet" && model.runtime_hash == "nam" &&
           (model.receptive_field_samples == 0 || model.receptive_field_samples == 4093);
}

/// Creates one session and appends it to `channels`. A partially prepared
/// session is appended too, so release() can retry its physical drain.
/// Returns whether creation succeeded. Host thread; may throw on allocation.
template <class Session, bool Nam = false>
bool create_session_channel(const GpuWaveNetSession::Config& config,
                            std::vector<std::unique_ptr<WaveNetRealtimeChannel>>& channels) {
    auto result = [&] {
        if constexpr (Nam)
            return GpuWaveNetSessionAccess::create(config, true);
        else
            return Session::create(config);
    }();
    // Read the outcome before the session moves out: the result's
    // operator bool also requires the session pointer.
    const bool created = static_cast<bool>(result);
    if (result.session)
        channels.push_back(std::make_unique<GpuWaveNetSessionChannel<Session>>(
            std::move(result.session), config.slots));
    return created;
}

/// StreamingBackend over one GpuWaveNetSession per audio channel. Every
/// method is serialized worker or host work; nothing here is callback-safe.
///
/// The generic neural node retains each admitted block's input and output
/// spans until receive() publishes that block's terminal. Channel results
/// are collated by sequence, so a block completes only when every channel
/// has returned, and terminals are published in admission order.
class WaveNetStreamingBackend final : public StreamingBackend {
  public:
    struct Config {
        GpuWaveNetSession::Config session{};
        std::uint32_t channels = 1;
        /// Blocks the backend holds at once; at most the session's slots.
        /// Zero selects two when the session has at least two slots, else one.
        std::uint32_t max_inflight = 0;
    };
    /// Builds one provider channel. Returning null fails prepare(); the
    /// production factory wraps GpuWaveNetSession::create().
    using ChannelFactory = std::function<std::unique_ptr<WaveNetRealtimeChannel>(std::uint32_t)>;
    /// Creates one session channel; see create_session_channel().
    using SessionCreator = bool (*)(const GpuWaveNetSession::Config&,
                                    std::vector<std::unique_ptr<WaveNetRealtimeChannel>>&);

    /// Copies descriptors, dilation arrays and weights. Host thread only.
    /// An empty factory selects the authenticated GpuWaveNetSession provider.
    /// Tests may substitute `creator` to run the session path without a GPU;
    /// the backend is then not an authenticated provider.
    explicit WaveNetStreamingBackend(const Config& config, ChannelFactory factory = {},
                                     SessionCreator creator = nullptr);
    ~WaveNetStreamingBackend() override;
    WaveNetStreamingBackend(const WaveNetStreamingBackend&) = delete;
    WaveNetStreamingBackend& operator=(const WaveNetStreamingBackend&) = delete;

    bool prepare(const StreamingPrepareContext& context) noexcept override;
    std::size_t service_until(std::uint64_t deadline_ns) noexcept override;
    bool receive(StreamingTerminal& terminal) noexcept override;
    bool begin_epoch(std::uint64_t epoch, StreamingResetReason reason) noexcept override;
    // Device-loss reprepare belongs to the recovery steward; until then a
    // lost backend stays released and the node continues on its CPU shadow.
    bool reprepare_after_device_loss(std::uint64_t) noexcept override {
        return false;
    }
    bool quiesce() noexcept override;
    bool release() noexcept override;
    bool device_lost() const noexcept override {
        return lost_;
    }
    SharedIoProviderIdentity provider_identity() const noexcept override {
        if (provider_identity_revoked() || channels_.empty())
            return {};
        return channels_.front()->provider_identity();
    }

    /// True when the channels are authenticated GpuWaveNetSession providers
    /// rather than an injected test seam.
    bool production_provider() const noexcept override {
        return production_ && prepared_ && !provider_identity_revoked();
    }
    bool prepared() const noexcept {
        return prepared_;
    }
    /// Provider channels currently held, prepared or retained for a drain.
    std::size_t channel_count() const noexcept {
        return channels_.size();
    }
    std::uint32_t max_inflight() const noexcept override {
        return config_.max_inflight;
    }
    std::uint32_t slots() const noexcept {
        return config_.session.slots;
    }

  protected:
    StreamingAdmission enqueue_validated(const StreamingBlock& block) noexcept override;

  private:
    struct Slot {
        StreamingBlockStamp stamp{};
        // Captured at admission; a completion must carry the same ticket.
        SharedIoSubmissionTicket ticket{};
        std::span<float> output{};
        std::uint32_t output_channel_stride = 0;
        std::uint32_t output_frame_stride = 1;
        std::uint64_t completed_mask = 0;
        bool occupied = false;
        bool failed = false;
        bool late = false;
    };
    Slot* find(std::uint64_t sequence) noexcept;
    bool any_channel_lost() const noexcept;
    void fail_all_pending() noexcept;
    bool release_channels() noexcept;

    Config config_;
    ChannelFactory factory_;
    SessionCreator creator_ = nullptr;
    bool production_ = false;
    std::vector<GpuWaveNetLayerDescriptor> layers_;
    std::vector<std::vector<std::uint32_t>> dilations_;
    std::vector<float> weights_;
    std::vector<std::unique_ptr<WaveNetRealtimeChannel>> channels_;
    std::vector<Slot> slots_;
    std::vector<float> scratch_;
    std::size_t head_ = 0, count_ = 0;
    std::uint64_t epoch_ = 0;
    std::uint64_t all_channels_mask_ = 0;
    std::uint32_t block_size_ = 0;
    bool prepared_ = false;
    bool lost_ = false; // worker only; latched until release()
};

} // namespace pulp::gpu_audio::detail
