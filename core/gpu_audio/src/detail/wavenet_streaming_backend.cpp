#include "wavenet_streaming_backend.hpp"

#include "a2_streaming_backend.hpp"

#include <algorithm>
#include <chrono>

namespace pulp::gpu_audio::detail {
namespace {

std::uint64_t now_ns() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

} // namespace

WaveNetStreamingBackend::WaveNetStreamingBackend(const Config& config, ChannelFactory factory,
                                                 SessionCreator creator)
    : config_(config), factory_(std::move(factory)),
      creator_(creator != nullptr ? creator : &create_session_channel<GpuWaveNetSession>),
      production_(!factory_ && creator == nullptr),
      layers_(config.session.descriptor.layers.begin(), config.session.descriptor.layers.end()),
      weights_(config.session.weights.begin(), config.session.weights.end()) {
    dilations_.reserve(layers_.size());
    for (auto& layer : layers_) {
        dilations_.emplace_back(layer.dilations.begin(), layer.dilations.end());
        layer.dilations = dilations_.back();
    }
    config_.session.descriptor.layers = layers_;
    config_.session.weights = weights_;
    if (config_.max_inflight == 0)
        config_.max_inflight = config_.session.slots >= 2 ? 2 : 1;
}

WaveNetStreamingBackend::~WaveNetStreamingBackend() {
    (void)release();
}

bool WaveNetStreamingBackend::prepare(const StreamingPrepareContext& context) noexcept {
    const auto& c = config_;
    const auto& descriptor = c.session.descriptor;
    if (prepared_ || !channels_.empty() || !valid_streaming_prepare_context(context) ||
        c.channels == 0 || c.channels > 64 || c.max_inflight == 0 ||
        c.max_inflight > c.session.slots || c.session.slots < 2 ||
        !validate_gpu_wavenet_descriptor(descriptor).accepted() ||
        weights_.size() != descriptor.weight_count ||
        context.spec->block_size != descriptor.block_size ||
        context.spec->sample_rate != descriptor.sample_rate ||
        context.spec->input_channels != c.channels || context.spec->output_channels != c.channels)
        return false;
    try {
        // A WaveNet descriptor alone cannot identify the consumer's arithmetic.
        // Keep injected creators on their original path. The provider separately
        // checks the complete A1 layout, dilation history and serialized weights.
        const bool nam = production_ && is_nam_a1_manifest(*context.spec);
        const auto create = nam ? &create_session_channel<GpuWaveNetSession, true> : creator_;
        for (std::uint32_t ch = 0; ch < c.channels; ++ch) {
            std::unique_ptr<WaveNetRealtimeChannel> channel;
            if (factory_) {
                channel = factory_(ch);
            } else {
                if (!create(c.session, channels_)) {
                    (void)release();
                    return false;
                }
                continue;
            }
            if (!channel) {
                (void)release();
                return false;
            }
            channels_.push_back(std::move(channel));
        }
        slots_.assign(c.max_inflight, {});
        scratch_.assign(descriptor.block_size, 0.0f);
    } catch (...) {
        (void)release();
        return false;
    }
    block_size_ = descriptor.block_size;
    all_channels_mask_ = c.channels == 64 ? UINT64_MAX : (UINT64_C(1) << c.channels) - 1;
    head_ = count_ = 0;
    epoch_ = 0;
    lost_ = false;
    restore_provider_identity();
    prepared_ = true;
    return true;
}

StreamingAdmission
WaveNetStreamingBackend::enqueue_validated(const StreamingBlock& block) noexcept {
    if (!prepared_ || provider_identity_revoked() || count_ == slots_.size() ||
        block.stamp.epoch == 0 || block.stamp.epoch != epoch_ ||
        block.input_channels != config_.channels || block.output_channels != config_.channels ||
        block.frames != block_size_)
        return StreamingAdmission::Rejected;
    auto& slot = slots_[(head_ + count_) % slots_.size()];
    slot = {};
    slot.stamp = block.stamp;
    slot.ticket = admit_submission(block.stamp.epoch, block.stamp.sequence);
    slot.output = block.output;
    slot.output_channel_stride = block.output_channel_stride;
    slot.output_frame_stride = block.output_frame_stride;
    slot.occupied = true;
    std::uint32_t submitted = 0;
    for (std::uint32_t ch = 0; ch < config_.channels; ++ch) {
        std::span<const float> samples;
        const auto base = static_cast<std::size_t>(ch) * block.input_channel_stride;
        if (block.input_frame_stride == 1) {
            samples = block.input.subspan(base, block.frames);
        } else {
            for (std::uint32_t i = 0; i < block.frames; ++i)
                scratch_[i] =
                    block.input[base + static_cast<std::size_t>(i) * block.input_frame_stride];
            samples = {scratch_.data(), block.frames};
        }
        if (channels_[ch]->submit(samples, slot.ticket)) {
            ++submitted;
        } else {
            lost_ = lost_ || channels_[ch]->lost();
            if (lost_)
                revoke_provider_identity();
            // The channel holds no work for this sequence; account for it now
            // so the remaining channels still retire the block as a failure.
            slot.completed_mask |= UINT64_C(1) << ch;
            slot.failed = true;
        }
    }
    if (submitted == 0) {
        slot = {};
        return StreamingAdmission::Rejected;
    }
    ++count_;
    return StreamingAdmission::Accepted;
}

WaveNetStreamingBackend::Slot* WaveNetStreamingBackend::find(std::uint64_t sequence) noexcept {
    for (std::size_t offset = 0; offset < count_; ++offset) {
        auto& slot = slots_[(head_ + offset) % slots_.size()];
        if (slot.occupied && slot.stamp.sequence == sequence)
            return &slot;
    }
    return nullptr;
}

bool WaveNetStreamingBackend::any_channel_lost() const noexcept {
    for (const auto& channel : channels_)
        if (channel->lost())
            return true;
    return false;
}

void WaveNetStreamingBackend::fail_all_pending() noexcept {
    for (std::size_t offset = 0; offset < count_; ++offset)
        slots_[(head_ + offset) % slots_.size()].failed = true;
}

std::size_t WaveNetStreamingBackend::service_until(std::uint64_t deadline_ns) noexcept {
    if (!prepared_)
        return 0;
    const auto now = now_ns();
    for (auto& channel : channels_) {
        if (deadline_ns > now)
            channel->service_until(now, deadline_ns);
        else
            channel->service(now);
    }
    // Device loss outranks the failed completions it causes, so it is
    // latched before any of this pass's results are attributed.
    lost_ = lost_ || any_channel_lost();
    if (lost_)
        revoke_provider_identity();
    std::size_t completions = 0;
    for (std::uint32_t ch = 0; ch < channels_.size(); ++ch) {
        for (std::size_t received = 0; received < count_; ++received) {
            auto completion = channels_[ch]->receive(scratch_);
            if (!completion)
                break;
            ++completions;
            const auto* result = &completion->result;
            auto* slot = find(result->sequence);
            if (slot != nullptr &&
                !completion->ticket.admits(slot->ticket.generation, slot->ticket.sequence)) {
                // A ticket from another generation never completes this
                // admission; drop it rather than fail the stream.
                if (completion->ticket.accepted() &&
                    completion->ticket.generation != slot->ticket.generation)
                    continue;
                slot = nullptr;
            }
            if (slot == nullptr) {
                // An unattributable completion means this provider stream is
                // no longer trustworthy; nothing pending may be delivered.
                fail_all_pending();
                continue;
            }
            const auto bit = UINT64_C(1) << ch;
            if ((slot->completed_mask & bit) != 0) {
                slot->failed = true;
                continue;
            }
            slot->completed_mask |= bit;
            slot->late = slot->late || result->late;
            if (result->status != GpuWaveNetBlockStatus::GpuDelivered) {
                slot->failed = true;
                continue;
            }
            const auto base = static_cast<std::size_t>(ch) * slot->output_channel_stride;
            for (std::uint32_t i = 0; i < block_size_; ++i)
                slot->output[base + static_cast<std::size_t>(i) * slot->output_frame_stride] =
                    scratch_[i];
        }
    }
    return completions;
}

bool WaveNetStreamingBackend::receive(StreamingTerminal& terminal) noexcept {
    if (!prepared_ || count_ == 0)
        return false;
    auto& slot = slots_[head_];
    if (slot.completed_mask != all_channels_mask_)
        return false;
    terminal.stamp = slot.stamp;
    // A failure caused by a lost device is reported as the loss.
    if (slot.failed)
        terminal.disposition = lost_ ? StreamingBackendTerminalDisposition::DeviceLost
                                     : StreamingBackendTerminalDisposition::ProviderFailed;
    else if (slot.stamp.epoch != epoch_ || slot.late)
        terminal.disposition = StreamingBackendTerminalDisposition::Stale;
    else
        terminal.disposition = StreamingBackendTerminalDisposition::Completed;
    slot = {};
    head_ = (head_ + 1) % slots_.size();
    --count_;
    return true;
}

bool WaveNetStreamingBackend::begin_epoch(std::uint64_t epoch, StreamingResetReason) noexcept {
    // Sessions cannot cancel submitted work, so an epoch boundary requires
    // the owner to have retired every admitted block first.
    if (!prepared_ || count_ != 0 || epoch <= epoch_)
        return false;
    epoch_ = epoch;
    return true;
}

bool WaveNetStreamingBackend::release_channels() noexcept {
    bool drained = true;
    for (auto& channel : channels_)
        if (!channel->release())
            drained = false;
    return drained;
}

bool WaveNetStreamingBackend::quiesce() noexcept {
    // Physical drain: the provider retires or abandons all submitted slots.
    // A failed drain keeps the channel owners for a later retry.
    revoke_provider_identity();
    prepared_ = false;
    if (!release_channels())
        return false;
    for (auto& slot : slots_)
        slot = {};
    head_ = count_ = 0;
    return true;
}

bool WaveNetStreamingBackend::release() noexcept {
    if (!quiesce())
        return false;
    channels_.clear();
    slots_.clear();
    scratch_.clear();
    epoch_ = 0;
    lost_ = false;
    return true;
}

// The A2 backend lives here because this source already uses the streaming
// interface and its audio buffer types.
A2StreamingBackend::A2StreamingBackend(const Config& config) : config_(config) {
    if (GpuA2SessionAccess::valid_weight_storage(config.session.kind, config.session.weights.data(),
                                                 config.session.weights.size()))
        weights_.assign(config.session.weights.begin(), config.session.weights.end());
    config_.session.weights = weights_;
    if (config_.max_inflight == 0)
        config_.max_inflight = 2;
}

A2StreamingBackend::~A2StreamingBackend() {
    (void)release();
}

bool A2StreamingBackend::prepare(const StreamingPrepareContext& context) noexcept {
    if (!admitted() || prepared_ || session_ || !valid_streaming_prepare_context(context) ||
        config_.model_id.empty() || config_.architecture.empty() || config_.model_version.empty() ||
        config_.artifact_sha256.empty() || context.spec->model_id != config_.model_id ||
        context.spec->architecture != config_.architecture ||
        context.spec->model_version != config_.model_version ||
        context.spec->weights_hash != config_.artifact_sha256 ||
        !valid_gpu_a2_kind(config_.session.kind) ||
        config_.session.sample_rate != context.spec->sample_rate ||
        config_.session.block_size != context.spec->block_size ||
        config_.session.weights.size() != gpu_a2_weight_count(config_.session.kind) ||
        config_.session.slots < 2 || config_.session.slots > 64 || config_.max_inflight == 0 ||
        config_.max_inflight > config_.session.slots || context.spec->input_channels != 1 ||
        context.spec->output_channels != 1)
        return false;
    try {
#if !defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
        (void)context;
        return false;
#else
        auto created = GpuA2SessionAccess::create(config_.session, config_.fault, nullptr);
        const bool created_ok = static_cast<bool>(created);
        if (created.session)
            session_ = std::move(created.session);
        if (!created_ok || !session_)
            return false;
        identity_ = GpuA2SessionAccess::provider_identity(*session_);
        if (!identity_ || !GpuA2SessionAccess::identity_current(*session_, *identity_))
            return false;
        block_size_ = config_.session.block_size;
        scratch_.assign(block_size_, 0.0f);
        slots_.assign(config_.max_inflight, {});
        for (auto& slot : slots_)
            slot.input.assign(block_size_, 0.0f);
        head_ = count_ = 0;
        epoch_ = 0;
        session_epoch_ = identity_->epoch;
        device_lost_ = false;
        restore_provider_identity();
        prepared_ = session_->prepared() && session_epoch_ != 0;
        return prepared_;
#endif
    } catch (...) {
        return false;
    }
}

void A2StreamingBackend::observe_terminal_failure() noexcept {
    if (!session_)
        return;
    device_lost_ = device_lost_ || session_->device_lost();
    if (device_lost_ || session_->failed())
        revoke_provider_identity();
}

StreamingAdmission A2StreamingBackend::enqueue_validated(const StreamingBlock& block) noexcept {
    if (!prepared_ || provider_identity_revoked() || epoch_ == 0 || count_ == slots_.size() ||
        block.stamp.epoch != epoch_ || block.input_channels != 1 || block.output_channels != 1 ||
        block.frames != block_size_ || block.input_frame_stride != 1 ||
        block.output_frame_stride != 1)
        return StreamingAdmission::Rejected;
    if (block.deadline_ns == 0) {
        // Unknown, so nothing could tell whether the result is late.
        close_delivery();
        return StreamingAdmission::Rejected;
    }
    auto& slot = slots_[(head_ + count_) % slots_.size()];
    slot.reset();
    slot.stamp = block.stamp;
    slot.deadline_ns = block.deadline_ns;
    slot.output = block.output;
    std::copy_n(block.input.data(), block_size_, slot.input.data());
    if (!session_->submit_block(slot.input, block.stamp.sequence, block.deadline_ns)) {
        // A full slot ring is retryable backpressure. A failed session is a
        // terminal provider decision and must revoke cached authentication now.
        observe_terminal_failure();
        return StreamingAdmission::Rejected;
    }
    slot.occupied = true;
    ++count_;
    return StreamingAdmission::Accepted;
}

std::size_t A2StreamingBackend::service_until(std::uint64_t deadline_ns) noexcept {
    if (!prepared_ || !session_)
        return 0;
    const auto start = now_ns();
    // A later physical completion can wait behind the oldest sequence.
    // Report progress once, when observed, regardless of ordered delivery.
    const auto progress = deadline_ns > start ? session_->service_until(start, deadline_ns)
                                              : session_->service(start);
    observe_terminal_failure();
    while (count_ != 0) {
        auto result = session_->receive(scratch_);
        if (!result)
            break;
        Slot* slot = nullptr;
        for (std::size_t i = 0; i < count_; ++i) {
            auto& candidate = slots_[(head_ + i) % slots_.size()];
            if (candidate.occupied && candidate.stamp.sequence == result->sequence) {
                slot = &candidate;
                break;
            }
        }
        if (slot == nullptr || result->epoch != session_epoch_) {
            if (slot != nullptr) {
                slot->done = true;
                slot->disposition = device_lost_
                                        ? StreamingBackendTerminalDisposition::DeviceLost
                                        : StreamingBackendTerminalDisposition::ProviderFailed;
            }
            continue;
        }
        slot->done = true;
        if (result->status != GpuA2BlockStatus::GpuDelivered) {
            revoke_provider_identity();
            slot->disposition = device_lost_ ? StreamingBackendTerminalDisposition::DeviceLost
                                             : StreamingBackendTerminalDisposition::ProviderFailed;
        } else if (result->late || now_ns() > slot->deadline_ns) {
            // The session compares with the time this service began, so look at
            // the clock again. A2 needs every block in order, so one late block
            // ends GPU delivery, also of the blocks already on their way.
            close_delivery();
            slot->disposition = StreamingBackendTerminalDisposition::ProviderFailed;
        } else {
            std::copy_n(scratch_.data(), block_size_, slot->output.data());
            slot->disposition = StreamingBackendTerminalDisposition::Completed;
        }
    }
    if (session_->failed()) {
        revoke_provider_identity();
        for (std::size_t i = 0; i < count_; ++i) {
            auto& slot = slots_[(head_ + i) % slots_.size()];
            slot.done = true;
            slot.disposition = device_lost_ ? StreamingBackendTerminalDisposition::DeviceLost
                                            : StreamingBackendTerminalDisposition::ProviderFailed;
        }
    }
    return progress;
}

bool A2StreamingBackend::receive(StreamingTerminal& terminal) noexcept {
    if (count_ == 0 || !slots_[head_].done)
        return false;
    auto& slot = slots_[head_];
    terminal = {.stamp = slot.stamp, .disposition = slot.disposition};
    slot.reset();
    head_ = (head_ + 1) % slots_.size();
    --count_;
    return true;
}

bool A2StreamingBackend::begin_epoch(std::uint64_t epoch, StreamingResetReason) noexcept {
    // Each preparation owns one causal history. A new epoch requires a
    // fresh session, even after the last record has been received.
    if (!prepared_ || epoch == 0 || epoch_ != 0)
        return false;
    epoch_ = epoch;
    return true;
}

bool A2StreamingBackend::quiesce() noexcept {
    if (!session_)
        return true;
    // A failed drain leaves a cleanup-only session. Revoke the proof and
    // close admission before attempting the barrier.
    revoke_provider_identity();
    prepared_ = false;
    identity_.reset();
    if (!session_->release())
        return false;
    for (auto& slot : slots_) {
        if (slot.occupied && !slot.done) {
            slot.done = true;
            slot.disposition = StreamingBackendTerminalDisposition::Cancelled;
        }
        slot.output = {};
    }
    return true;
}

bool A2StreamingBackend::release() noexcept {
    if (!quiesce())
        return false;
    session_.reset();
    count_ = head_ = 0;
    device_lost_ = false;
    slots_.clear();
    scratch_.clear();
    epoch_ = session_epoch_ = 0;
    block_size_ = 0;
    return true;
}

bool A2StreamingBackend::production_provider() const noexcept {
    return prepared_ && !provider_identity_revoked() && !device_lost_ && session_ && identity_ &&
           GpuA2SessionAccess::identity_current(*session_, *identity_);
}

SharedIoProviderIdentity A2StreamingBackend::provider_identity() const noexcept {
    // The interface returns an owning copy on the control thread.
    if (production_provider()) {
        try {
            return identity_->provider;
        } catch (...) {
            return {};
        }
    }
    return {};
}

} // namespace pulp::gpu_audio::detail
