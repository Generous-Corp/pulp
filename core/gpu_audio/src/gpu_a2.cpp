#include <pulp/gpu_audio/gpu_a2.hpp>

#include "detail/a2_running_facts.hpp"
#include "detail/gpu_a2_session_access.hpp"
#include "detail/shared_io_a2_spec.hpp"

#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
#include "detail/dawn_shared_io_a2_program.hpp"
#include "detail/dawn_shared_io_provider.hpp"
#include "detail/neural_input_sanitizer.hpp"
#include "detail/shared_io_program_session.hpp"
#include <pulp/gpu_audio/gpu_audio_types.hpp>
#endif

#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <string_view>
#include <utility>
#include <vector>

#ifndef PULP_GPU_AUDIO_EXPECTED_DAWN_SHA
#define PULP_GPU_AUDIO_EXPECTED_DAWN_SHA ""
#endif

namespace pulp::gpu_audio {

namespace {
constexpr std::array<std::uint32_t, 23> kA2Kernels{6, 6, 6,  6,  6, 6, 6, 6, 6, 6, 6, 6,
                                                   6, 6, 15, 15, 6, 6, 6, 6, 6, 6, 6};
constexpr std::array<std::uint32_t, 23> kA2Dilations{
    1, 3, 7, 17, 41, 101, 239, 1, 3, 7, 17, 41, 101, 239, 1, 13, 1, 3, 7, 17, 41, 101, 239};
using A2Offsets = std::array<std::uint32_t, 23>;

// `offsets` must outlive the returned spec, which refers to it.
detail::A2ProgramSpec a2_spec(const GpuA2Session::Config& config, A2Offsets& offsets) noexcept {
    const auto channels = config.kind == GpuA2Kind::Lite ? 3u : 8u;
    std::uint32_t offset = channels;
    for (std::size_t layer = 0; layer < offsets.size(); ++layer) {
        offsets[layer] = offset;
        offset += channels * channels * kA2Kernels[layer] + channels * channels + 3u * channels;
    }
    return {.kind = config.kind == GpuA2Kind::Lite ? detail::A2Kind::kLite : detail::A2Kind::kFull,
            .sample_rate = config.sample_rate,
            .block_size = config.block_size,
            .kernels = kA2Kernels,
            .dilations = kA2Dilations,
            .weights = config.weights,
            .offsets = {.layers = offsets, .head = offset, .scale = offset + 16u * channels + 1u}};
}
} // namespace

struct GpuA2Session::Impl {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    std::unique_ptr<detail::SharedIoProgramSession> session;
    detail::DawnSharedIoA2Program* program = nullptr;
    // A successful later slot may retire before a quarantined predecessor.
    // Each record still owns its physical slot until receive or release.
    std::vector<std::optional<detail::SharedIoProgramSession::Completion>> ready;
#endif
    GpuA2Kind kind = GpuA2Kind::Lite;
    std::uint32_t block_size = 0;
    std::uint64_t next_sequence = 0;
    std::uint64_t outstanding = 0;
    bool has_submitted = false;
    bool failed = false;
};

GpuA2Session::GpuA2Session(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

GpuA2Session::~GpuA2Session() {
    (void)release();
}

GpuA2Session::CreateResult GpuA2Session::create(const Config& config) noexcept {
    return detail::GpuA2SessionAccess::create(config, detail::DawnSharedIoProvider::Fault::None,
                                              nullptr);
}

GpuA2Session::CreateResult
detail::GpuA2SessionAccess::create(const GpuA2Session::Config& config,
                                   DawnSharedIoProvider::Fault fault,
                                   DawnSharedIoProvider** observer, bool probe_position,
                                   DawnSharedIoProvider::StorageKind storage) noexcept {
    if (observer)
        *observer = nullptr;
    GpuA2Session::CreateResult result;
    if (config.sample_rate != 48'000 || config.block_size == 0 || config.slots < 2 ||
        config.slots > 64 ||
        !valid_weight_storage(config.kind, config.weights.data(), config.weights.size())) {
        result.error = GpuA2SessionError::InvalidConfig;
        return result;
    }
    for (const float weight : config.weights) {
        if (!std::isfinite(weight)) {
            result.error = GpuA2SessionError::InvalidConfig;
            return result;
        }
    }
    for (std::size_t layer = 0; layer < kA2Kernels.size(); ++layer) {
        const auto reach = static_cast<std::uint64_t>(kA2Kernels[layer] - 1u) * kA2Dilations[layer];
        if (reach + config.block_size >= (std::uint64_t{1} << 20)) {
            result.error = GpuA2SessionError::InvalidConfig;
            return result;
        }
    }

#if !defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    (void)fault;
    (void)probe_position;
    (void)storage;
    result.error = GpuA2SessionError::ProviderUnavailable;
    return result;
#else
    try {
        A2Offsets offsets{};
        const auto spec = a2_spec(config, offsets);
        if (!detail::validate_a2_spec(spec).accepted()) {
            result.error = GpuA2SessionError::InvalidConfig;
            return result;
        }

        auto created = detail::DawnSharedIoProvider::create(
            {.expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
             .fault = fault,
             .storage_kind = storage,
             .enable_a2_position_probe_for_testing = probe_position});
        if (!created.provider) {
            result.error = GpuA2SessionError::ProviderUnavailable;
            return result;
        }
        auto program = detail::DawnSharedIoA2Program::create(*created.provider, spec);
        if (!program) {
            result.error = GpuA2SessionError::ProgramUnavailable;
            return result;
        }

        auto* provider = created.provider.get();
        auto impl = std::make_unique<GpuA2Session::Impl>();
        impl->kind = config.kind;
        impl->block_size = config.block_size;
        impl->session = std::make_unique<detail::SharedIoProgramSession>();
        impl->program = program.get();
        impl->ready.resize(config.slots);
        const auto bytes = static_cast<std::size_t>(config.block_size) * sizeof(float);
        if (!impl->session->prepare({std::move(created.provider), std::move(program)},
                                    {.slots = config.slots,
                                     .input_bytes_per_slot = bytes,
                                     .output_bytes_per_slot = bytes,
                                     .storage_kind = storage})) {
            impl->program = nullptr;
            impl->failed = true;
            result.error = GpuA2SessionError::PreparationFailed;
            result.session = std::unique_ptr<GpuA2Session>(new GpuA2Session(std::move(impl)));
            return result;
        }
        result.session = std::unique_ptr<GpuA2Session>(new GpuA2Session(std::move(impl)));
        if (observer)
            *observer = provider;
        return result;
    } catch (...) {
        result.error = GpuA2SessionError::PreparationFailed;
        return result;
    }
#endif
}

std::optional<detail::GpuA2SessionAccess::Identity>
detail::GpuA2SessionAccess::provider_identity(const GpuA2Session& session) noexcept {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    // A failed prepare or drain can retain an owner exclusively for cleanup.
    if (!session.prepared() || session.failed())
        return std::nullopt;
    const auto* owner =
        static_cast<const DawnSharedIoProvider*>(session.impl_->session->owned_provider());
    if (!owner || owner->a2_failed() || owner->device_lost() ||
        owner->device_owner_generation() == 0 || session.epoch() == 0)
        return std::nullopt;
    auto identity = owner->provider_identity();
    if (identity.provider != GpuAudioProvider::Dawn ||
        gate_shared_io_provider_identity(identity) != SharedIoProviderIdentityGate::Authenticated)
        return std::nullopt;
    constexpr std::string_view expected = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA;
    if (!expected.empty() && identity.provider_revision != expected)
        return std::nullopt;
    return Identity{.provider = std::move(identity),
                    .device_owner_generation = owner->device_owner_generation(),
                    .epoch = session.epoch(),
                    .configured_revision_verified = !expected.empty(),
                    .imported_memory = owner->storage_kind() ==
                                       DawnSharedIoProvider::StorageKind::ImportedHostPointer};
#else
    (void)session;
    return std::nullopt;
#endif
}

std::string detail::GpuA2SessionAccess::program_sha256(const GpuA2Session::Config& config) {
    A2Offsets offsets{};
    return a2_program_sha256(a2_spec(config, offsets));
}

std::string detail::GpuA2SessionAccess::dawn_revision() {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    return DawnSharedIoProvider::linked_dawn_revision();
#else
    return {};
#endif
}

bool detail::GpuA2SessionAccess::identity_current(const GpuA2Session& session,
                                                  const Identity& proof) noexcept {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    if (!session.prepared() || session.failed() || !proof.epoch || proof.epoch != session.epoch() ||
        !proof.device_owner_generation || proof.provider.provider != GpuAudioProvider::Dawn ||
        gate_shared_io_provider_identity(proof.provider) !=
            SharedIoProviderIdentityGate::Authenticated)
        return false;
    const auto* owner =
        static_cast<const DawnSharedIoProvider*>(session.impl_->session->owned_provider());
    return owner && !owner->device_lost() && !owner->a2_failed() &&
           owner->device_owner_generation() == proof.device_owner_generation;
#else
    (void)session;
    (void)proof;
    return false;
#endif
}

bool GpuA2Session::prepared() const noexcept {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    return impl_ && impl_->program && impl_->session && impl_->session->prepared();
#else
    return false;
#endif
}

bool GpuA2Session::failed() const noexcept {
    return !impl_ || impl_->failed;
}

bool GpuA2Session::device_lost() const noexcept {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    if (!impl_ || !impl_->session || !impl_->session->owned_provider())
        return false;
    return static_cast<const detail::DawnSharedIoProvider*>(impl_->session->owned_provider())
        ->device_lost();
#else
    return false;
#endif
}

GpuA2Kind GpuA2Session::kind() const noexcept {
    return impl_ ? impl_->kind : GpuA2Kind::Lite;
}

std::uint32_t GpuA2Session::block_size() const noexcept {
    return impl_ ? impl_->block_size : 0;
}

std::uint64_t GpuA2Session::epoch() const noexcept {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    return impl_ && impl_->session ? impl_->session->preparation_epoch() : 0;
#else
    return 0;
#endif
}

std::uint64_t GpuA2Session::outstanding_blocks() const noexcept {
    return impl_ ? impl_->outstanding : 0;
}

bool GpuA2Session::submit_block(std::span<const float> input, std::uint64_t sequence,
                                std::uint64_t deadline_ns) noexcept {
#if !defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    (void)input;
    (void)sequence;
    (void)deadline_ns;
    return false;
#else
    if (!prepared() || impl_->failed || input.data() == nullptr || input.size() != block_size() ||
        deadline_ns == 0 || sequence == std::numeric_limits<std::uint64_t>::max() ||
        (impl_->has_submitted && sequence != impl_->next_sequence))
        return false;
    auto lease = impl_->session->acquire_input(sequence, deadline_ns);
    if (!lease)
        return false;
    const auto token =
        detail::SharedIoProgramSession::SubmitToken::admit(lease->token, deadline_ns);
    if (!lease->bytes.data() || lease->bytes.size() != input.size_bytes()) {
        (void)impl_->session->cancel(token);
        impl_->failed = true;
        return false;
    }
    std::memcpy(lease->bytes.data(), input.data(), input.size_bytes());
    if (!impl_->session->submit(token)) {
        (void)impl_->session->cancel(token);
        // Once the provider rejects an admitted A2 token, preserve the
        // stream's causal state by refusing later admissions until release.
        impl_->failed = true;
        return false;
    }
    impl_->has_submitted = true;
    impl_->next_sequence = sequence + 1;
    ++impl_->outstanding;
    return true;
#endif
}

std::size_t GpuA2Session::service(std::uint64_t now_ns) noexcept {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    if (prepared()) {
        const auto count = impl_->session->service(now_ns);
        const auto* provider =
            static_cast<const detail::DawnSharedIoProvider*>(impl_->session->owned_provider());
        if (provider->a2_failed())
            impl_->failed = true;
        return count;
    }
#else
    (void)now_ns;
#endif
    return 0;
}

std::size_t GpuA2Session::service_until(std::uint64_t now_ns, std::uint64_t deadline_ns) noexcept {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    if (prepared()) {
        const auto count = impl_->session->service_until(now_ns, deadline_ns);
        const auto* provider =
            static_cast<const detail::DawnSharedIoProvider*>(impl_->session->owned_provider());
        if (provider->device_lost() || provider->a2_failed())
            impl_->failed = true;
        return count;
    }
#else
    (void)now_ns;
    (void)deadline_ns;
#endif
    return 0;
}

std::optional<GpuA2BlockResult> GpuA2Session::receive(std::span<float> output) noexcept {
#if !defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    (void)output;
    return std::nullopt;
#else
    if (!prepared() || !output.data() || output.size() < block_size() || impl_->outstanding == 0)
        return std::nullopt;
    // Contiguous admissions occupy at most one record per physical slot.
    // Their positions modulo the slot count are therefore distinct.
    const auto expected = impl_->next_sequence - impl_->outstanding;
    auto& next = impl_->ready[expected % impl_->ready.size()];
    while (!next) {
        auto record = impl_->session->pop_completion();
        if (!record)
            return std::nullopt;
        impl_->ready[record->token.slot.stream_sequence % impl_->ready.size()] = *record;
    }
    const auto completion = std::exchange(next, std::nullopt);
    --impl_->outstanding;
    GpuA2BlockResult result{.epoch = completion->token.slot.preparation_epoch,
                            .sequence = completion->token.slot.stream_sequence,
                            .status = GpuA2BlockStatus::ProviderFailed,
                            .late = completion->late};
    // A block can finish before the device is lost and still wait here.
    if (impl_->failed || device_lost() ||
        completion->status != detail::SharedIoArena::CompletionStatus::RetiredSuccess) {
        impl_->failed = true;
        (void)impl_->session->discard_completion(*completion);
        return result;
    }
    auto lease = impl_->session->acquire_output(*completion);
    const auto output_bytes = static_cast<std::size_t>(block_size()) * sizeof(float);
    // A finite model can still overflow. The CPU model never saw the state that
    // produced such a block, so the whole stream ends here.
    if (!lease || !lease->bytes.data() || lease->bytes.size() < output_bytes ||
        detail::count_nonfinite(reinterpret_cast<const float*>(lease->bytes.data()),
                                block_size()) != 0) {
        if (lease)
            (void)impl_->session->release_output({lease->token});
        impl_->failed = true;
        return result;
    }
    std::memcpy(output.data(), lease->bytes.data(), output_bytes);
    if (impl_->session->release_output({lease->token}))
        result.status = GpuA2BlockStatus::GpuDelivered;
    else
        impl_->failed = true;
    return result;
#endif
}

bool GpuA2Session::reset(std::uint64_t next_sequence, std::uint32_t next_position) noexcept {
#if !defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    (void)next_sequence;
    (void)next_position;
    return false;
#else
    if (!prepared() || impl_->failed || impl_->outstanding != 0 ||
        next_sequence == std::numeric_limits<std::uint64_t>::max())
        return false;
    // Repriming the arena also clears the program's position. Apply the caller's
    // nonzero offset only after that barrier has completed.
    if (!impl_->session->reprime_when_quiescent() ||
        (next_position != 0 && !impl_->program->reset_history(next_position))) {
        impl_->failed = true;
        return false;
    }
    impl_->next_sequence = next_sequence;
    // A reset names the only sequence admitted at the new epoch.
    impl_->has_submitted = true;
    return true;
#endif
}

bool GpuA2Session::release() noexcept {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    if (!impl_ || !impl_->session)
        return true;
    // The program may already be gone if the second (disposal) drain fails.
    // From this point only release retries may use the retained owner.
    impl_->program = nullptr;
    if (!impl_->session->release()) {
        impl_->failed = true;
        return false;
    }
    impl_->outstanding = 0;
    impl_->has_submitted = false;
    return true;
#else
    return true;
#endif
}

bool GpuA2Session::release_bounded(std::uint64_t budget_ns) noexcept {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    if (!impl_ || !impl_->session)
        return true;
    if (auto* provider = impl_->session->owned_provider())
        provider->set_drain_budget_ns(budget_ns);
    if (release())
        return true;
    if (auto* provider = impl_->session->owned_provider())
        provider->set_drain_budget_ns(0);
    return false;
#else
    (void)budget_ns;
    return true;
#endif
}

} // namespace pulp::gpu_audio
