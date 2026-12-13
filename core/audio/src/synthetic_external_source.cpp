#include <pulp/audio/synthetic_external_source.hpp>

#include <algorithm>
#include <cmath>
#include <utility>

namespace pulp::audio {

namespace {

class SyntheticReader final : public ExternalSourceReader {
  public:
    explicit SyntheticReader(ExternalSourceFormat format) : format_(format) {}

    ExternalSourceFormat format() const noexcept override {
        return format_;
    }

    ExternalSourceReadResult pull(BufferView<float> destination,
                                  ExternalSourceBlockMetadata& metadata) noexcept override {
        const auto frames =
            std::min<std::uint64_t>(static_cast<std::uint64_t>(destination.num_samples()),
                                    static_cast<std::uint64_t>(format_.max_block_frames));
        const bool underrun = frames < destination.num_samples();
        for (std::size_t channel = 0; channel < destination.num_channels(); ++channel) {
            auto* samples = destination.channel_ptr(channel);
            for (std::uint64_t frame = 0; frame < frames; ++frame) {
                samples[frame] = static_cast<float>((source_frame_ + frame) % 1024u) / 1024.0f;
            }
            if (frames < destination.num_samples()) {
                std::fill(samples + frames, samples + destination.num_samples(), 0.0f);
            }
        }

        metadata.source_frame = source_frame_;
        metadata.host_time_ns = 0;
        metadata.flags = static_cast<std::uint32_t>(
            underrun ? ExternalSourceBlockFlag::underrun_filled : ExternalSourceBlockFlag::none);
        source_frame_ += frames;
        stats_.source_frames += frames;
        stats_.delivered_frames += frames;
        if (underrun)
            stats_.underrun_frames += destination.num_samples() - frames;
        return {static_cast<std::uint64_t>(destination.num_samples()), frames, metadata.flags};
    }

    ExternalSourceStats stats() const noexcept override {
        return stats_;
    }

  private:
    ExternalSourceFormat format_;
    std::uint64_t source_frame_ = 0;
    ExternalSourceStats stats_;
};

class SyntheticSession final : public ExternalSourceSession {
  public:
    SyntheticSession(ExternalSourceDescriptor descriptor, ExternalSourceFormat format)
        : descriptor_(std::move(descriptor)), format_(format), reader_(format) {}

    const ExternalSourceDescriptor& descriptor() const noexcept override {
        return descriptor_;
    }

    ExternalSourceStatus status() const noexcept override {
        return status_;
    }

    ExternalSourceFormat format() const noexcept override {
        return format_;
    }

    runtime::Result<void, ExternalSourceError> start() override {
        if (status_.state == ExternalSourceState::running) {
            return runtime::Err(ExternalSourceError{ExternalSourceErrorCode::already_open,
                                                    "synthetic source is already running"});
        }
        status_.state = ExternalSourceState::running;
        ++status_.generation;
        if (callback_)
            callback_(status_);
        return {};
    }

    void stop() noexcept override {
        status_.state = ExternalSourceState::stopped;
        ++status_.generation;
        if (callback_)
            callback_(status_);
    }

    ExternalSourceReader& reader() noexcept override {
        return reader_;
    }

    void set_event_callback(ExternalSourceEventCallback callback) override {
        callback_ = std::move(callback);
    }

  private:
    ExternalSourceDescriptor descriptor_;
    ExternalSourceFormat format_;
    SyntheticReader reader_;
    ExternalSourceStatus status_{ExternalSourceState::ready, ExternalSourcePermission::granted, 0};
    ExternalSourceEventCallback callback_;
};

} // namespace

SyntheticExternalSourceProvider::SyntheticExternalSourceProvider(std::string provider_id)
    : provider_id_(std::move(provider_id)) {}

SyntheticExternalSourceProvider::~SyntheticExternalSourceProvider() = default;

std::string_view SyntheticExternalSourceProvider::provider_id() const noexcept {
    return provider_id_;
}

std::vector<ExternalSourceDescriptor> SyntheticExternalSourceProvider::enumerate() {
    return {ExternalSourceDescriptor{
        .id = "synthetic-source",
        .persistent_id = "synthetic-source",
        .display_name = "Synthetic external source",
        .provider_id = provider_id_,
        .application_id = std::nullopt,
        .kind = ExternalSourceKind::virtual_device,
        .capabilities =
            ExternalSourceCapability::capture | ExternalSourceCapability::timestamped_capture,
        .delivery_class = ExternalSourceDeliveryClass::realtime_callback,
        .clock_relation = ExternalSourceClockRelation::shared,
        .sample_rates = {48000.0},
        .max_channels = 2,
    }};
}

runtime::Result<std::unique_ptr<ExternalSourceSession>, ExternalSourceError>
SyntheticExternalSourceProvider::open(const ExternalSourceSelector& selector,
                                      const ExternalSourceOpenOptions& options) {
    const auto descriptors = enumerate();
    const auto matches = [&](const ExternalSourceDescriptor& descriptor) {
        if (selector.id && *selector.id != descriptor.id)
            return false;
        if (selector.persistent_id && *selector.persistent_id != descriptor.persistent_id)
            return false;
        if (selector.kind && *selector.kind != descriptor.kind)
            return false;
        if (selector.application_id &&
            (!descriptor.application_id || *selector.application_id != *descriptor.application_id))
            return false;
        return true;
    };
    if (!matches(descriptors.front())) {
        return runtime::Err(ExternalSourceError{ExternalSourceErrorCode::invalid_selector,
                                                "synthetic source selector did not match"});
    }
    if (!std::isfinite(options.requested_sample_rate) || options.requested_sample_rate <= 0.0 ||
        options.requested_channels == 0 || options.max_block_frames == 0) {
        return runtime::Err(ExternalSourceError{ExternalSourceErrorCode::invalid_configuration,
                                                "invalid synthetic source options"});
    }
    const ExternalSourceFormat format{
        options.requested_sample_rate,
        options.requested_channels,
        options.max_block_frames,
    };
    return runtime::Ok(
        std::unique_ptr<ExternalSourceSession>(new SyntheticSession(descriptors.front(), format)));
}

} // namespace pulp::audio
