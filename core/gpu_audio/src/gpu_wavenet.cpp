#include <pulp/gpu_audio/gpu_wavenet.hpp>

#include "detail/gpu_audio_provider_pool_test_access.hpp"
#include "detail/neural_input_sanitizer.hpp"
#include "detail/provider_pool_key.hpp"
#include "detail/wavenet_realtime_channel.hpp"

#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
#include "detail/dawn_wavenet_factory.hpp"
#include "detail/shared_io_program_session.hpp"
#endif

#include <chrono>
#include <cstring>
#include <utility>
#include <vector>

namespace pulp::gpu_audio {

struct GpuWaveNetSession::Impl {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    std::unique_ptr<detail::SharedIoProgramSession> session;
#endif
    std::uint32_t block_size = 0;
    std::uint64_t outstanding = 0;
    bool lost_for_testing = false;
    GpuWaveNetCompletionPolicy completion_policy = GpuWaveNetCompletionPolicy::ProcessEvents;
    bool completion_policy_supported = true;
};

GpuWaveNetSession::GpuWaveNetSession(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

GpuWaveNetSession::~GpuWaveNetSession() {
    (void)release();
}

GpuWaveNetSession::CreateResult GpuWaveNetSession::create(const Config& config) noexcept {
    return detail::GpuWaveNetSessionAccess::create(config, false);
}

GpuWaveNetSession::CreateResult
detail::GpuWaveNetSessionAccess::create(const GpuWaveNetSession::Config& config,
                                        [[maybe_unused]] bool nam_manifest) noexcept {
    GpuWaveNetSession::CreateResult result;
    const auto validation = validate_gpu_wavenet_descriptor(config.descriptor);
    if (!validation.accepted()) {
        result.error = GpuWaveNetSessionError::InvalidDescriptor;
        return result;
    }
    if (config.weights.size() != config.descriptor.weight_count) {
        result.error = GpuWaveNetSessionError::InvalidWeights;
        return result;
    }
    if (config.slots < 2) {
        result.error = GpuWaveNetSessionError::PreparationFailed;
        return result;
    }

#if !defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    result.error = GpuWaveNetSessionError::ProviderUnavailable;
    return result;
#else
    try {
        std::vector<std::vector<std::uint32_t>> dilations;
        std::vector<detail::WavenetLayerSpec> arrays;
        dilations.reserve(config.descriptor.layers.size());
        arrays.reserve(config.descriptor.layers.size());
        for (const auto& layer : config.descriptor.layers) {
            if (layer.dilations.empty())
                dilations.push_back({layer.dilation});
            else
                dilations.emplace_back(layer.dilations.begin(), layer.dilations.end());
            arrays.push_back({.input_size = layer.input_size,
                              .condition_size = layer.condition_size,
                              .channels = layer.channels,
                              .kernel = layer.kernel,
                              .head_size = layer.head_size,
                              .gated = layer.gated ? 1u : 0u,
                              .head_bias = layer.head_bias ? 1u : 0u,
                              .dilations = dilations.back()});
        }

        const detail::WavenetProgramSpec spec{
            .block_size = config.descriptor.block_size,
            .head_scale = config.descriptor.head_scale,
            .stream_instances = config.descriptor.stream_instances,
            .arrays = arrays,
            .weights = config.weights,
            .nam_manifest = nam_manifest,
        };
        if (!detail::validate_wavenet_spec(spec).accepted()) {
            result.error = GpuWaveNetSessionError::InvalidDescriptor;
            return result;
        }

        auto created =
            detail::create_dawn_wavenet(spec, {.completion_policy = config.completion_policy,
                                               .completion_wait_ns = config.completion_wait_ns});
        if (!created.provider) {
            result.error = GpuWaveNetSessionError::ProviderUnavailable;
            return result;
        }
        if (!created.program) {
            result.error = GpuWaveNetSessionError::ProgramUnavailable;
            return result;
        }

        auto impl = std::make_unique<GpuWaveNetSession::Impl>();
        impl->block_size = config.descriptor.block_size;
        // Preserve both sides of the capability contract: callers can inspect
        // what they requested, while support reports the provider's actual
        // policy after any backend fallback.
        impl->completion_policy = config.completion_policy;
        impl->completion_policy_supported = created.effective_policy == created.requested_policy;
        impl->session = std::make_unique<detail::SharedIoProgramSession>();
        const auto bytes = static_cast<std::size_t>(config.descriptor.block_size) * sizeof(float);
        auto provider_pair = created.take_provider_pair();
        if (!impl->session->prepare(std::move(provider_pair), {.slots = config.slots,
                                                               .input_bytes_per_slot = bytes,
                                                               .output_bytes_per_slot = bytes})) {
            result.error = GpuWaveNetSessionError::PreparationFailed;
            // Keep the owner alive so its provider can retry a physical drain
            // barrier if preparation had already allocated shared resources.
            result.session =
                std::unique_ptr<GpuWaveNetSession>(new GpuWaveNetSession(std::move(impl)));
            return result;
        }
        result.session = std::unique_ptr<GpuWaveNetSession>(new GpuWaveNetSession(std::move(impl)));
        result.error = GpuWaveNetSessionError::None;
        return result;
    } catch (...) {
        result.error = GpuWaveNetSessionError::PreparationFailed;
        return result;
    }
#endif
}

bool GpuWaveNetSession::prepared() const noexcept {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    return impl_ && impl_->session && impl_->session->prepared();
#else
    return false;
#endif
}

std::uint32_t GpuWaveNetSession::block_size() const noexcept {
    return impl_ ? impl_->block_size : 0;
}

GpuWaveNetCompletionPolicy GpuWaveNetSession::completion_policy() const noexcept {
    return impl_ ? impl_->completion_policy : GpuWaveNetCompletionPolicy::ProcessEvents;
}

bool GpuWaveNetSession::completion_policy_supported() const noexcept {
    return impl_ && impl_->completion_policy_supported;
}

bool GpuWaveNetSession::submit_block(std::span<const float> input, std::uint64_t sequence,
                                     std::uint64_t deadline_ns) noexcept {
#if !defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    (void)input;
    (void)sequence;
    (void)deadline_ns;
    return false;
#else
    if (!prepared() || input.size() != block_size())
        return false;
    auto lease = impl_->session->acquire_input(sequence, deadline_ns);
    if (!lease || lease->bytes.size() != input.size() * sizeof(float))
        return false;
    std::memcpy(lease->bytes.data(), input.data(), lease->bytes.size());
    const auto token =
        detail::SharedIoProgramSession::SubmitToken::admit(lease->token, deadline_ns);
    if (impl_->session->submit(token)) {
        ++impl_->outstanding;
        return true;
    }
    (void)impl_->session->cancel(token);
    return false;
#endif
}

std::size_t GpuWaveNetSession::service(std::uint64_t now_ns) noexcept {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    if (prepared())
        return impl_->session->service(now_ns);
#else
    (void)now_ns;
#endif
    return 0;
}

bool detail::GpuWaveNetSessionAccess::set_completion_notifier(
    GpuWaveNetSession& session, SharedIoCompletionNotifier notifier) noexcept {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    return session.impl_ && session.impl_->session &&
           session.impl_->session->set_completion_notifier(notifier);
#else
    (void)session;
    (void)notifier;
    return false;
#endif
}

std::size_t GpuWaveNetSession::service_until(std::uint64_t deadline_ns) noexcept {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    if (prepared()) {
        const auto now =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now().time_since_epoch())
                                           .count());
        return impl_->session->service_until(now, deadline_ns);
    }
#else
    (void)deadline_ns;
#endif
    return 0;
}

std::optional<GpuWaveNetBlockResult> GpuWaveNetSession::receive(std::span<float> output) noexcept {
#if !defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    (void)output;
    return std::nullopt;
#else
    if (!prepared() || output.size() < block_size())
        return std::nullopt;
    const auto completion = impl_->session->pop_completion();
    if (!completion)
        return std::nullopt;
    if (impl_->outstanding != 0)
        --impl_->outstanding;

    GpuWaveNetBlockResult result{
        .sequence = completion->token.slot.stream_sequence,
        .status = GpuWaveNetBlockStatus::ProviderFailed,
        .late = completion->late,
    };
    // A block can finish before the device is lost and still wait here.
    if (device_lost() ||
        completion->status != detail::SharedIoArena::CompletionStatus::RetiredSuccess) {
        (void)impl_->session->discard_completion(*completion);
        return result;
    }

    auto lease = impl_->session->acquire_output(*completion);
    const auto output_bytes = static_cast<std::size_t>(block_size()) * sizeof(float);
    // Finite weights can still overflow; such a block is a provider failure.
    if (!lease || !lease->bytes.data() || lease->bytes.size() < output_bytes ||
        detail::count_nonfinite(reinterpret_cast<const float*>(lease->bytes.data()),
                                block_size()) != 0) {
        if (lease)
            (void)impl_->session->release_output({lease->token});
        return result;
    }
    std::memcpy(output.data(), lease->bytes.data(), output_bytes);
    const bool released = impl_->session->release_output({lease->token});
    if (released)
        result.status = GpuWaveNetBlockStatus::GpuDelivered;
    return result;
#endif
}

bool GpuWaveNetSession::release() noexcept {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    if (!impl_ || !impl_->session)
        return true;
    if (!impl_->session->release())
        return false;
    // Physical drain retired every admitted slot; nothing remains to receive.
    impl_->outstanding = 0;
    return true;
#else
    return true;
#endif
}

bool GpuWaveNetSession::release_bounded(std::uint64_t budget_ns) noexcept {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    if (!impl_ || !impl_->session)
        return true;
    if (auto* provider = impl_->session->owned_provider())
        provider->set_drain_budget_ns(budget_ns);
    if (release())
        return true;
    // Still owned: later releases use the provider's default budget.
    if (auto* provider = impl_->session->owned_provider())
        provider->set_drain_budget_ns(0);
    return false;
#else
    (void)budget_ns;
    return true;
#endif
}

bool GpuWaveNetSession::recycle(std::uint64_t budget_ns) noexcept {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    if (!prepared())
        return false;
    auto& session = *impl_->session;
    auto* provider = session.owned_provider();
    if (provider == nullptr || provider->device_lost())
        return false;
    provider->set_drain_budget_ns(budget_ns);
    const bool drained = provider->drain();
    provider->set_drain_budget_ns(0);
    if (!drained)
        return false;
    // Retire whatever the drain made terminal; nothing will receive it.
    const auto now =
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count());
    (void)session.service(now);
    while (const auto completion = session.pop_completion())
        (void)session.discard_completion(*completion);
    if (!provider->can_resume_after_drain() ||
        !session.reprime_when_quiescent(detail::SharedIoHistoryPolicy::KeepForPool))
        return false;
    impl_->outstanding = 0;
    return true;
#else
    (void)budget_ns;
    return false;
#endif
}

std::string GpuWaveNetSession::provider_key() const {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    if (impl_ && impl_->session)
        if (const auto* provider = impl_->session->owned_provider()) {
            return detail::provider_pool_key(provider->provider_identity());
        }
#endif
    return {};
}

std::string GpuWaveNetSession::requested_provider_key() {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    // The Dawn WaveNet factory admits only an authenticated Metal adapter at
    // the build's pinned revision (empty when the build pins none).
    detail::SharedIoProviderIdentity requested;
    requested.provider = GpuAudioProvider::Dawn;
    requested.authenticated = true;
    requested.adapter_backend = "metal";
    requested.provider_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA;
    return detail::provider_pool_key(requested);
#else
    return {};
#endif
}

bool GpuWaveNetSession::device_lost() const noexcept {
    if (impl_ && impl_->lost_for_testing)
        return true;
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    if (impl_ && impl_->session)
        if (const auto* provider = impl_->session->owned_provider())
            return provider->device_lost();
#endif
    return false;
}

detail::SharedIoProviderIdentity
detail::GpuWaveNetSessionAccess::provider_identity(const GpuWaveNetSession& session) noexcept {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    if (session.impl_ && session.impl_->session)
        if (const auto* provider = session.impl_->session->owned_provider())
            return provider->provider_identity();
#else
    (void)session;
#endif
    return {};
}

std::uint64_t GpuWaveNetSession::outstanding_blocks() const noexcept {
    return impl_ ? impl_->outstanding : 0;
}

void detail::GpuWaveNetSessionTestAccess::mark_device_lost(GpuWaveNetSession& session) noexcept {
    if (session.impl_)
        session.impl_->lost_for_testing = true;
}

bool detail::GpuWaveNetSessionPoolAccess::recycle(GpuWaveNetSession& session,
                                                  std::uint64_t budget_ns) noexcept {
    return !session.device_lost() && session.recycle(budget_ns);
}
std::string detail::GpuWaveNetSessionPoolAccess::provider_key(const GpuWaveNetSession& session) {
    return session.provider_key();
}
std::string detail::GpuWaveNetSessionPoolAccess::requested_provider_key() {
    return GpuWaveNetSession::requested_provider_key();
}

} // namespace pulp::gpu_audio
