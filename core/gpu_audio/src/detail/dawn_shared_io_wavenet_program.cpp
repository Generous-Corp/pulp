#include "dawn_shared_io_wavenet_program.hpp"
#include "dawn_shared_io_provider.hpp"

#include <limits>
#include <new>
#include <optional>
#include <utility>

namespace pulp::gpu_audio::detail {

namespace {
std::optional<std::size_t> history_size(const WavenetProgramSpec& spec) noexcept {
    std::uint64_t samples = 0;
    for (const auto& layer : spec.arrays) {
        for (const auto dilation : layer.dilations)
            samples += static_cast<std::uint64_t>(wavenet_causal_pad(layer.kernel, dilation)) *
                       layer.channels;
        if (samples > std::numeric_limits<std::size_t>::max())
            return std::nullopt;
        // The final pointwise output has no causal history.
    }
    samples *= spec.stream_instances;
    if (samples > std::numeric_limits<std::size_t>::max() / sizeof(float))
        return std::nullopt;
    return static_cast<std::size_t>(samples) * sizeof(float);
}
} // namespace

DawnSharedIoWavenetProgram::DawnSharedIoWavenetProgram(DawnSharedIoProvider* provider,
                                                       const WavenetProgramSpec& spec)
    : provider_(provider), alive_(provider ? provider->alive() : nullptr),
      block_size_(spec.block_size), stream_instances_(spec.stream_instances),
      weights_(spec.weights.begin(), spec.weights.end()), head_scale_(spec.head_scale),
      nam_manifest_(spec.nam_manifest) {
    arrays_.reserve(spec.arrays.size());
    dilations_.reserve(spec.arrays.size());
    for (const auto& array : spec.arrays) {
        dilations_.emplace_back(array.dilations.begin(), array.dilations.end());
        auto copy = array;
        copy.dilations = dilations_.back();
        arrays_.push_back(copy);
    }
    if (const auto bytes = history_size(spec))
        history_.resize(*bytes);
}

std::unique_ptr<DawnSharedIoWavenetProgram>
DawnSharedIoWavenetProgram::create(DawnSharedIoProvider& provider, const WavenetProgramSpec& spec) {
    if (!validate_wavenet_spec(spec).accepted())
        return nullptr;
    const auto bytes = history_size(spec);
    if (!bytes)
        return nullptr;
    try {
        (void)bytes;
        return std::unique_ptr<DawnSharedIoWavenetProgram>(
            new DawnSharedIoWavenetProgram(&provider, spec));
    } catch (...) {
        return nullptr;
    }
}

std::unique_ptr<DawnSharedIoWavenetProgram>
DawnSharedIoWavenetProgram::create(const WavenetProgramSpec& spec) {
    if (!validate_wavenet_spec(spec).accepted())
        return nullptr;
    try {
        return std::unique_ptr<DawnSharedIoWavenetProgram>(
            new DawnSharedIoWavenetProgram(nullptr, spec));
    } catch (...) {
        return nullptr;
    }
}

bool DawnSharedIoWavenetProgram::prepare(SharedIoArenaProvider& provider,
                                         std::span<const SlotBufferHandle> slots) noexcept {
    if (prepared_ || slots.empty() || live_provider() != &provider)
        return false;
    for (const auto& slot : slots)
        if (!provider.validate_slot_buffers(slot))
            return false;
    prepared_ = provider_->prepare_wavenet_program({.block_size = block_size_,
                                                    .head_scale = head_scale_,
                                                    .stream_instances = stream_instances_,
                                                    .arrays = arrays_,
                                                    .weights = weights_,
                                                    .nam_manifest = nam_manifest_},
                                                   slots);
    return prepared_;
}

bool DawnSharedIoWavenetProgram::submit(
    SharedIoArenaProvider& provider, const SlotResources& resources, SlotToken token,
    std::shared_ptr<SharedIoTerminalInbox> terminal_inbox) noexcept {
    return prepared_ && live_provider() == &provider &&
           provider_->submit_wavenet_program(resources, token, std::move(terminal_inbox));
}

bool DawnSharedIoWavenetProgram::reprime_when_quiescent() noexcept {
    return reset_history();
}

bool DawnSharedIoWavenetProgram::recycle_when_quiescent() noexcept {
    return prepared_ && live_provider() && provider_->restart_wavenet_sequence();
}

bool DawnSharedIoWavenetProgram::reset_history(std::uint32_t next_position) noexcept {
    return prepared_ && live_provider() && provider_->reset_wavenet_history(next_position);
}

bool DawnSharedIoWavenetProgram::read_stream_position(std::uint32_t& position) noexcept {
    return prepared_ && live_provider() && provider_->read_wavenet_stream_position(position);
}

bool DawnSharedIoWavenetProgram::release() noexcept {
    if (prepared_ && live_provider() && !provider_->release_wavenet_program())
        return false;
    prepared_ = false;
    provider_ = nullptr;
    alive_.reset();
    history_.clear();
    weights_.clear();
    return true;
}

} // namespace pulp::gpu_audio::detail
